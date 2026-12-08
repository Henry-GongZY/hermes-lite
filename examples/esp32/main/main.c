#include "app.h"

#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"
#include "nvs_flash.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_spiffs.h"
#include "driver/gpio.h"
#include "sdkconfig.h"

/* Hermes-Lite on the AI-Thinker ESP32-S.
 * Type 'help' in the serial REPL to list all registered commands. */

static hl_config_t s_cfg;
static char s_session_path[160];

static const char *session_path(const char *name)
{
    snprintf(s_session_path, sizeof s_session_path, "%s/%s.jsonl",
             APP_SESSIONS_DIR, name);
    return s_session_path;
}

static int valid_session_name(const char *name)
{
    if (!name || !name[0] || name[0] == '.')
        return 0;
    if (!strcmp(name, "..") || strchr(name, '/') || strchr(name, '\\'))
        return 0;
    return 1;
}

static int s_n_list;
static int list_file_cb(void *ud, const char *name)
{
    (void)ud;
    if (name[0] != '.') {
        printf("  %s\n", name);
        s_n_list++;
    }
    return 0;
}

/* ---------------- wifi ---------------- */

static EventGroupHandle_t s_wifi_events;
#define WIFI_CONNECTED_BIT BIT0
static int s_wifi_started;
static int s_disc_count;
static esp_timer_handle_t s_reconnect_timer;

int app_wifi_connected(void)
{
    return s_wifi_events &&
           (xEventGroupGetBits(s_wifi_events) & WIFI_CONNECTED_BIT) != 0;
}

static void reconnect_cb(void *arg)
{
    (void)arg;
    esp_wifi_connect();
}

static void schedule_reconnect(void)
{
    s_disc_count++;
    long delay_ms = 1000L << (s_disc_count > 5 ? 5 : s_disc_count);
    if (delay_ms > 30000L)
        delay_ms = 30000L;
    if (!s_reconnect_timer) {
        const esp_timer_create_args_t targs = {
            .callback = reconnect_cb,
            .name = "wifi_reconnect",
        };
        esp_timer_create(&targs, &s_reconnect_timer);
    }
    esp_timer_start_once(s_reconnect_timer, (uint64_t)delay_ms * 1000);
    printf("[app] wifi down; reconnect in %lds\n", delay_ms / 1000);
}

static void wifi_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    (void)data;
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        xEventGroupClearBits(s_wifi_events, WIFI_CONNECTED_BIT);
        schedule_reconnect();
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        s_disc_count = 0;
        xEventGroupSetBits(s_wifi_events, WIFI_CONNECTED_BIT);
    }
}

static int wifi_connect(const char *ssid, const char *pass, int timeout_ms)
{
    wifi_config_t wc = { 0 };
    strlcpy((char *)wc.sta.ssid, ssid, sizeof wc.sta.ssid);
    strlcpy((char *)wc.sta.password, pass, sizeof wc.sta.password);
    esp_wifi_set_config(WIFI_IF_STA, &wc);

    if (s_wifi_started) {
        esp_wifi_disconnect();
        esp_wifi_connect();
    } else {
        esp_wifi_start();
        s_wifi_started = 1;
    }
    EventBits_t bits = xEventGroupWaitBits(s_wifi_events, WIFI_CONNECTED_BIT,
                                           pdFALSE, pdFALSE,
                                           pdMS_TO_TICKS(timeout_ms));
    return (bits & WIFI_CONNECTED_BIT) ? 0 : -1;
}

static void mask_secret(const char *s, char *out, size_t cap)
{
    if (strlen(s) <= 10)
        snprintf(out, cap, "***");
    else
        snprintf(out, cap, "%.10s***", s);
}

/* ---------------- GPIO watch trigger ---------------- */

static int s_watch_pin = -1;
static char s_watch_prompt[256] =
    "Hardware event triggered on watched GPIO. Inspect gpio_read/sys_info and report briefly.";
static int64_t s_last_isr_ms;

int app_watch_pin(void) { return s_watch_pin; }
const char *app_watch_prompt(void) { return s_watch_prompt; }
void app_set_watch_prompt(const char *prompt)
{
    if (prompt && prompt[0])
        strlcpy(s_watch_prompt, prompt, sizeof s_watch_prompt);
}

static void IRAM_ATTR watch_isr(void *arg)
{
    int pin = (int)(intptr_t)arg;
    int64_t now = esp_timer_get_time() / 1000LL;
    if (now - s_last_isr_ms < 3000)
        return;
    s_last_isr_ms = now;
    app_emit_event_from_isr(EVT_GPIO, pin, gpio_get_level(pin));
}

int app_configure_watch_gpio(int pin, char *err, size_t err_cap)
{
    if (s_watch_pin >= 0) {
        gpio_isr_handler_remove((gpio_num_t)s_watch_pin);
        gpio_intr_disable((gpio_num_t)s_watch_pin);
        s_watch_pin = -1;
    }
    if (pin < 0)
        return 0;
    if (!app_gpio_pin_usable(pin, 0, err, err_cap))
        return -1;
    esp_err_t ir = gpio_install_isr_service(0);
    if (ir != ESP_OK && ir != ESP_ERR_INVALID_STATE) {
        snprintf(err, err_cap, "error: isr service (%s)", esp_err_to_name(ir));
        return -1;
    }
    gpio_config_t gc = {
        .pin_bit_mask = 1ULL << pin,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .intr_type = GPIO_INTR_ANYEDGE,
    };
    gpio_config(&gc);
    gpio_isr_handler_add((gpio_num_t)pin, watch_isr, (void *)(intptr_t)pin);
    s_watch_pin = pin;
    return 0;
}

/* ---------------- REPL commands ---------------- */

static int cmd_wifi(const char *args)
{
    char copy[140];
    strlcpy(copy, args, sizeof copy);
    char *sp = strchr(copy, ' ');
    if (!sp) {
        printf("usage: wifi <ssid> <pass>\n");
        return 1;
    }
    *sp++ = 0;
    app_cfg_save_str("ssid", copy);
    app_cfg_save_str("pass", sp);
    printf("[app] connecting to '%s'...\n", copy);
    printf("[app] %s\n",
           wifi_connect(copy, sp, 15000) == 0 ? "wifi connected" : "connect failed");
    return 0;
}

static int cmd_key(const char *args)
{
    if (!args[0]) {
        printf("usage: key <api-key>\n");
        return 1;
    }
    static char s_key[512];
    app_cfg_save_str("apikey", args);
    strlcpy(s_key, args, sizeof s_key);
    s_cfg.api_key = s_key;
    app_agent_lock(-1);
    hl_agent_set_config(app_agent(), &s_cfg);
    app_agent_unlock();
    char masked[32];
    mask_secret(args, masked, sizeof masked);
    printf("[app] api key set (%s) and applied\n", masked);
    return 0;
}

static int cmd_url(const char *args)
{
    if (!args[0]) {
        printf("usage: url <endpoint>\n");
        return 1;
    }
    static char s_url[512];
    app_cfg_save_str("apiurl", args);
    strlcpy(s_url, args, sizeof s_url);
    s_cfg.api_url = s_url;
    app_agent_lock(-1);
    hl_agent_set_config(app_agent(), &s_cfg);
    app_agent_unlock();
    printf("[app] endpoint set and applied: %s\n", s_url);
    return 0;
}

static int cmd_model(const char *args)
{
    if (!args[0]) {
        printf("usage: model <name>\n");
        return 1;
    }
    static char s_model[128];
    app_cfg_save_str("model", args);
    strlcpy(s_model, args, sizeof s_model);
    s_cfg.model = s_model;
    app_agent_lock(-1);
    hl_agent_set_config(app_agent(), &s_cfg);
    app_agent_unlock();
    printf("[app] model set and applied: %s\n", s_model);
    return 0;
}

static int cmd_guard(const char *args)
{
    if (!args[0]) {
        printf("[app] guard=%s\n", app_guard_mode() ? "ro" : "normal");
        return 0;
    }
    if (!strcmp(args, "ro")) {
        app_set_guard_mode(1);
        app_cfg_save_str("guard", "ro");
        printf("[app] guard=ro (write tools blocked)\n");
    } else if (!strcmp(args, "normal")) {
        app_set_guard_mode(0);
        app_cfg_save_str("guard", "normal");
        printf("[app] guard=normal\n");
    } else {
        printf("usage: guard [normal|ro]\n");
        return 1;
    }
    return 0;
}

static int cmd_patrol(const char *args)
{
    if (!args[0]) {
        printf("[app] patrol_sec=%d prompt='%s'\n[app] last_patrol=%s\n",
               app_patrol_sec(), app_patrol_prompt(), app_last_patrol());
        return 0;
    }
    int sec = atoi(args);
    if (sec > 0 && sec < 10) {
        printf("usage: patrol <0 or >=10> [prompt]\n");
        return 1;
    }
    char sbuf_n[16];
    snprintf(sbuf_n, sizeof sbuf_n, "%d", sec);
    app_cfg_save_str("patrol_s", sbuf_n);
    const char *sp = strchr(args, ' ');
    while (sp && *sp == ' ')
        sp++;
    app_set_patrol(sec, sp);
    if (sp && *sp)
        app_cfg_save_str("patrol_p", app_patrol_prompt());
    printf("[app] patrol=%ds (%s)\n", app_patrol_sec(),
           app_patrol_sec() ? app_patrol_prompt() : "disabled");
    return 0;
}

static int cmd_watch(const char *args)
{
    if (!args[0]) {
        printf("[app] watch_pin=%d prompt='%s'\n[app] last_event=%s\n",
               s_watch_pin, s_watch_prompt, app_last_event());
        return 0;
    }
    if (!strcmp(args, "off")) {
        app_configure_watch_gpio(-1, NULL, 0);
        app_cfg_save_str("watch_pin", "-1");
        printf("[app] watch disabled\n");
        return 0;
    }
    int pin = atoi(args);
    char err[96];
    if (app_configure_watch_gpio(pin, err, sizeof err) != 0) {
        printf("[app] %s\n", err);
        return 1;
    }
    char pbuf[16];
    snprintf(pbuf, sizeof pbuf, "%d", pin);
    app_cfg_save_str("watch_pin", pbuf);
    const char *sp = strchr(args, ' ');
    while (sp && *sp == ' ')
        sp++;
    if (sp && *sp) {
        app_set_watch_prompt(sp);
        app_cfg_save_str("watch_p", s_watch_prompt);
    }
    printf("[app] watch GPIO%d armed (%s)\n", s_watch_pin, s_watch_prompt);
    return 0;
}

static int cmd_sync(const char *args)
{
    static char s_sync_url[512];
    if (args[0]) {
        app_cfg_save_str("syncurl", args);
        strlcpy(s_sync_url, args, sizeof s_sync_url);
    } else if (app_cfg_load_str("syncurl", s_sync_url, sizeof s_sync_url) != 0 ||
               !s_sync_url[0]) {
        printf("[app] no sync url saved; use 'sync <base-url>'\n");
        return 1;
    }
    static char s_sync_scratch[4096];
    int r = hl_skills_sync(app_platform(), s_sync_url, "", APP_SKILLS_DIR,
                           s_sync_scratch, sizeof s_sync_scratch);
    if (r >= 0)
        printf("[app] sync done: %d skills\n", r);
    else
        printf("[app] sync failed (%d)\n", r);
    return 0;
}

static int cmd_skills(const char *args)
{
    (void)args;
    printf("skills in " APP_SKILLS_DIR ":\n");
    s_n_list = 0;
    app_platform()->fs_list(APP_SKILLS_DIR, list_file_cb, NULL);
    if (!s_n_list)
        printf("  (none)\n");
    return 0;
}

static int cmd_sessions(const char *args)
{
    (void)args;
    printf("sessions in " APP_SESSIONS_DIR ":\n");
    s_n_list = 0;
    app_platform()->fs_list(APP_SESSIONS_DIR, list_file_cb, NULL);
    if (!s_n_list)
        printf("  (none yet)\n");
    return 0;
}

static int cmd_session(const char *args)
{
    if (!valid_session_name(args)) {
        printf("usage: session <name> (plain name, no '/', '..' or leading '.')\n");
        return 1;
    }
    s_cfg.history_path = session_path(args);
    app_agent_lock(-1);
    hl_agent_set_config(app_agent(), &s_cfg);
    app_agent_unlock();
    printf("[app] session '%s' active (%s)\n", args, s_session_path);
    return 0;
}

static int cmd_reload(const char *args)
{
    (void)args;
    app_agent_lock(-1);
    hl_agent_set_config(app_agent(), &s_cfg);
    app_agent_unlock();
    printf("[app] agent reloaded (history preserved: %s)\n", s_session_path);
    return 0;
}

static int cmd_reset(const char *args)
{
    (void)args;
    app_agent_lock(-1);
    hl_agent_reset(app_agent());
    app_agent_unlock();
    printf("[app] history wiped (%s)\n", s_session_path);
    return 0;
}

static int cmd_free(const char *args)
{
    (void)args;
    printf("free_heap=%lu min_free=%lu\n",
           (unsigned long)heap_caps_get_free_size(MALLOC_CAP_8BIT),
           (unsigned long)esp_get_minimum_free_heap_size());
    return 0;
}

static void register_base_commands(void)
{
    static const app_cmd_t cmds[] = {
        { "wifi",     "wifi <ssid> <pass>",        "connect WiFi (NVS)",         cmd_wifi },
        { "key",      "key <api-key>",             "set LLM API key (NVS)",      cmd_key },
        { "url",      "url <endpoint>",            "set LLM endpoint (NVS)",     cmd_url },
        { "model",    "model <name>",              "set LLM model (NVS)",        cmd_model },
        { "guard",    "guard [normal|ro]",         "tool safety policy (NVS)",   cmd_guard },
        { "patrol",   "patrol [sec [prompt]]",     "periodic patrol (0=off)",    cmd_patrol },
        { "watch",    "watch [pin|off [prompt]]",  "GPIO interrupt wakeup",      cmd_watch },
        { "sync",     "sync [base-url]",           "OTA skill sync",             cmd_sync },
        { "skills",   "skills",                    "list SPIFFS skills",         cmd_skills },
        { "sessions", "sessions",                  "list saved sessions",        cmd_sessions },
        { "session",  "session <name>",            "switch active session",      cmd_session },
        { "reload",   "reload",                    "reload config/skills",       cmd_reload },
        { "reset",    "reset",                     "wipe current session",       cmd_reset },
        { "free",     "free",                      "show free/min heap",         cmd_free },
    };
    for (size_t i = 0; i < sizeof cmds / sizeof cmds[0]; i++)
        app_register_cmd(&cmds[i]);
}

/* ---------------- app_main ---------------- */

static void mount_spiffs(void)
{
    esp_vfs_spiffs_conf_t conf = {
        .base_path = APP_SPIFFS_BASE,
        .partition_label = "storage",
        .max_files = 4,
        .format_if_mount_failed = true,
    };
    esp_err_t r = esp_vfs_spiffs_register(&conf);
    printf("[app] spiffs: %s\n", r == ESP_OK ? "mounted" : esp_err_to_name(r));
}

static void on_fragment(void *ud, const char *frag)
{
    (void)ud;
    fputs(frag, stdout);
    fflush(stdout);
}

static void read_serial_line(char *buf, size_t cap)
{
    static int64_t last_submit_us;
    static int s_pending = EOF;
    size_t pos = 0;
    int esc = 0; /* 0=normal, 1=ESC, 2=CSI ('\x1b['), 3=SS3 ('\x1bO') */
    for (;;) {
        int c;
        if (s_pending != EOF) {
            c = s_pending;
            s_pending = EOF;
        } else {
            c = getchar();
        }
        if (c == EOF) {
            clearerr(stdin);
            vTaskDelay(pdMS_TO_TICKS(20));
            continue;
        }
        if (c == 0x1b) {
            esc = 1;
            continue;
        }
        if (esc) {
            if (esc == 1) {
                if (c == '[') { esc = 2; continue; }
                if (c == 'O') { esc = 3; continue; }
                esc = 0;
                if (c != '\r' && c != '\n')
                    continue;
            } else if (esc == 2) {
                if (c >= 0x40 && c <= 0x7e)
                    esc = 0;
                continue;
            } else {
                esc = 0;
                continue;
            }
        }
        if (c == '\r' || c == '\n') {
            int64_t now = esp_timer_get_time();
            if (pos == 0 && (now - last_submit_us) < 50000)
                continue; /* swallow delayed second byte of CRLF */
            last_submit_us = now;
            /* Drain the trailing LF of CRLF (or CR->LF) before returning so
             * it doesn't sit in stdin during a multi-second LLM turn and fire
             * a duplicate prompt afterward. */
            vTaskDelay(pdMS_TO_TICKS(5));
            int nxt = getchar();
            if (nxt == EOF) {
                clearerr(stdin);
            } else if (nxt != '\n') {
                s_pending = nxt;
            }
            putchar('\n');
            fflush(stdout);
            buf[pos] = 0;
            size_t lead = 0;
            while (buf[lead] == ' ' || buf[lead] == '\t')
                lead++;
            if (lead > 0)
                memmove(buf, buf + lead, pos - lead + 1);
            return;
        }
        if (c == '\b' || c == 0x7f) {
            if (pos > 0) {
                while (pos > 0 && ((unsigned char)buf[pos - 1] & 0xC0) == 0x80)
                    pos--;
                unsigned char lead = pos > 0 ? (unsigned char)buf[pos - 1] : 0;
                if (pos > 0)
                    pos--;
                fputs(lead >= 0xE0 ? "\b\b  \b\b" : "\b \b", stdout);
                fflush(stdout);
            }
            continue;
        }
        if ((unsigned char)c >= 0x20 && pos + 1 < cap) {
            buf[pos++] = (char)c;
            putchar(c);
            fflush(stdout);
        }
    }
}

void app_main(void)
{
    printf("\n=== Hermes-Lite ESP32 (AI-Thinker ESP32-S) ===\n");

    esp_err_t nvs_r = nvs_flash_init();
    if (nvs_r == ESP_ERR_NVS_NO_FREE_PAGES || nvs_r == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        nvs_flash_erase();
        nvs_flash_init();
    }
    mount_spiffs();

    s_wifi_events = xEventGroupCreate();
    esp_netif_init();
    esp_event_loop_create_default();
    esp_netif_create_default_wifi_sta();
    wifi_init_config_t wicfg = WIFI_INIT_CONFIG_DEFAULT();
    esp_wifi_init(&wicfg);
    esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_event, NULL);
    esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, wifi_event, NULL);
    esp_wifi_set_mode(WIFI_MODE_STA);

    char ssid[65] = "", pass[65] = "";
    if (app_cfg_load_str("ssid", ssid, sizeof ssid) == 0 &&
        app_cfg_load_str("pass", pass, sizeof pass) == 0) {
        printf("[app] connecting to '%s'...\n", ssid);
        printf("[app] %s\n",
               wifi_connect(ssid, pass, 15000) == 0 ? "wifi connected"
                                                    : "wifi connect failed; use 'wifi <ssid> <pass>'");
    } else {
        printf("[app] no wifi credentials; send 'wifi <ssid> <pass>' over serial\n");
    }

    app_registry_init();
    tools_builtin_register();
    register_base_commands();

    static const hl_hooks_t s_hooks = {
        .on_tool_start = app_guard_on_tool_start,
    };

    s_cfg = (hl_config_t){
        .api_url = CONFIG_HL_API_URL,
        .api_key = CONFIG_HL_API_KEY,
        .model = CONFIG_HL_MODEL,
        .system_prompt =
            "You are Hermes Lite running on an ESP32 microcontroller. "
            "Answer briefly in the user's language. Use tools for hardware state.",
        .skills_dir = APP_SKILLS_DIR,
        .history_path = session_path(APP_DEFAULT_SESSION),
        .hooks = &s_hooks,
        .max_ctx_chars = 8000,
        .buf_req = 16384,
        .buf_resp = 16384,
        .buf_arena = 16384,
        .buf_hist = 8192,
        .buf_skill = 4096,
    };

    static char ovr_key[192], ovr_url[160], ovr_model[64];
    if (app_cfg_load_str("apikey", ovr_key, sizeof ovr_key) == 0 && ovr_key[0])
        s_cfg.api_key = ovr_key;
    if (app_cfg_load_str("apiurl", ovr_url, sizeof ovr_url) == 0 && ovr_url[0])
        s_cfg.api_url = ovr_url;
    if (app_cfg_load_str("model", ovr_model, sizeof ovr_model) == 0 && ovr_model[0])
        s_cfg.model = ovr_model;

    {
        char gbuf[16];
        if (app_cfg_load_str("guard", gbuf, sizeof gbuf) == 0 && !strcmp(gbuf, "ro"))
            app_set_guard_mode(1);
        char pbuf[16];
        int psec = 0;
        if (app_cfg_load_str("patrol_s", pbuf, sizeof pbuf) == 0)
            psec = atoi(pbuf);
        char pprompt[256] = "";
        app_cfg_load_str("patrol_p", pprompt, sizeof pprompt);
        app_set_patrol(psec, pprompt);
        if (app_cfg_load_str("watch_pin", pbuf, sizeof pbuf) == 0) {
            int wp = atoi(pbuf);
            if (wp >= 0) {
                char werr[96];
                if (app_configure_watch_gpio(wp, werr, sizeof werr) == 0)
                    printf("[app] watch GPIO%d armed\n", wp);
            }
        }
        app_cfg_load_str("watch_p", s_watch_prompt, sizeof s_watch_prompt);
    }

    size_t n_tools = 0;
    const hl_tool_t *tools = app_tools(&n_tools);
    hl_agent_t *agent = hl_agent_new(&s_cfg, app_platform(), tools, n_tools);
    if (!agent) {
        printf("[app] agent init failed (heap too low?) free=%lu\n",
               (unsigned long)heap_caps_get_free_size(MALLOC_CAP_8BIT));
        return;
    }

    app_worker_start(agent, &s_cfg);
    chan_http_start();
    chan_mqtt_init();

    printf("ready. type 'help' for commands, or chat directly.\n");
    char line[512];
    for (;;) {
        printf("\nhermes> ");
        fflush(stdout);
        read_serial_line(line, sizeof line);
        if (!line[0])
            continue;
        if (app_dispatch_cmd(line))
            continue;

        size_t rcap = 0;
        char *reply = app_reply_buf(&rcap);
        app_agent_lock(-1);
        long t0 = (long)app_platform()->time_ms();
        int r = hl_agent_chat_stream(agent, line, on_fragment, NULL, reply, rcap);
        long dt = (long)app_platform()->time_ms() - t0;
        app_agent_unlock();
        if (r == 0)
            printf("\n(%ld ms)\n", dt);
        else
            printf("\nerror: %s\n", reply[0] ? reply : "see log above");
    }
}
