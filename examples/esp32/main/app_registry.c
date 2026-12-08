#include "app.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "freertos/queue.h"
#include "nvs.h"

static hl_tool_t s_tools[APP_MAX_TOOLS];
static size_t s_n_tools;

static app_cmd_t s_cmds[APP_MAX_CMDS];
static size_t s_n_cmds;

static hl_agent_t *s_agent;
static hl_config_t *s_cfg;
static SemaphoreHandle_t s_agent_mtx;
static QueueHandle_t s_evt_queue;

static char s_reply[2048];
static int s_log_level = HL_LOG_INFO;
static int s_guard_mode;
static int s_patrol_sec;
static char s_patrol_prompt[256] =
    "Check sys_info and i2c_scan; report any anomalies in 1-2 short lines.";
static char s_last_patrol[512] = "(none)";
static char s_last_event[256] = "(none)";

/* ---------------- filtered platform wrapper ---------------- */

static void filtered_log(int level, const char *msg)
{
    if (level <= s_log_level && hl_platform_esp32()->log)
        hl_platform_esp32()->log(level, msg);
}

static hl_platform_t s_plat_wrapped;

const hl_platform_t *app_platform(void)
{
    return &s_plat_wrapped;
}

/* ---------------- tool & command registry ---------------- */

int app_register_tool(const hl_tool_t *tool)
{
    if (!tool || !tool->name || !tool->fn || s_n_tools >= APP_MAX_TOOLS)
        return -1;
    s_tools[s_n_tools++] = *tool;
    return 0;
}

const hl_tool_t *app_tools(size_t *count)
{
    if (count)
        *count = s_n_tools;
    return s_tools;
}

int app_tool_risk(const char *name)
{
    for (size_t i = 0; i < s_n_tools; i++) {
        if (!strcmp(s_tools[i].name, name))
            return s_tools[i].risk;
    }
    return HL_RISK_READ;
}

int app_register_cmd(const app_cmd_t *cmd)
{
    if (!cmd || !cmd->name || !cmd->fn || s_n_cmds >= APP_MAX_CMDS)
        return -1;
    s_cmds[s_n_cmds++] = *cmd;
    return 0;
}

int app_dispatch_cmd(char *line)
{
    if (!line)
        return 1;
    while (*line == ' ' || *line == '\t')
        line++;
    if (!line[0])
        return 1;
    char *sp = strchr(line, ' ');
    size_t nlen = sp ? (size_t)(sp - line) : strlen(line);
    const char *args = sp ? sp + 1 : "";
    while (*args == ' ')
        args++;

    for (size_t i = 0; i < s_n_cmds; i++) {
        if (strlen(s_cmds[i].name) == nlen &&
            strncmp(s_cmds[i].name, line, nlen) == 0) {
            s_cmds[i].fn(args);
            return 1;
        }
    }
    return 0;
}

void app_print_help(void)
{
    printf("registered commands (%u):\n", (unsigned)s_n_cmds);
    for (size_t i = 0; i < s_n_cmds; i++) {
        printf("  %-26s %s\n",
               s_cmds[i].usage ? s_cmds[i].usage : s_cmds[i].name,
               s_cmds[i].desc ? s_cmds[i].desc : "");
    }
}

/* ---------------- NVS helpers ---------------- */

int app_cfg_save_str(const char *key, const char *val)
{
    nvs_handle_t h;
    if (nvs_open("hl", NVS_READWRITE, &h) != ESP_OK)
        return -1;
    nvs_set_str(h, key, val);
    nvs_commit(h);
    nvs_close(h);
    return 0;
}

int app_cfg_load_str(const char *key, char *buf, size_t cap)
{
    nvs_handle_t h;
    if (nvs_open("hl", NVS_READONLY, &h) != ESP_OK)
        return -1;
    size_t len = cap;
    esp_err_t e = nvs_get_str(h, key, buf, &len);
    nvs_close(h);
    return e == ESP_OK ? 0 : -1;
}

/* ---------------- state accessors ---------------- */

hl_agent_t *app_agent(void) { return s_agent; }
hl_config_t *app_config(void) { return s_cfg; }

int app_agent_lock(unsigned long timeout_ms)
{
    if (!s_agent_mtx)
        return 0;
    TickType_t ticks = timeout_ms == (unsigned long)-1
                           ? portMAX_DELAY
                           : pdMS_TO_TICKS(timeout_ms);
    return xSemaphoreTake(s_agent_mtx, ticks) == pdTRUE ? 0 : -1;
}

void app_agent_unlock(void)
{
    if (s_agent_mtx)
        xSemaphoreGive(s_agent_mtx);
}

char *app_reply_buf(size_t *cap)
{
    if (cap)
        *cap = sizeof s_reply;
    return s_reply;
}

int app_log_level(void) { return s_log_level; }
void app_set_log_level(int level) { s_log_level = level; }

int app_guard_mode(void) { return s_guard_mode; }
void app_set_guard_mode(int ro) { s_guard_mode = ro ? 1 : 0; }

int app_guard_on_tool_start(void *ud, const char *name, const char *args_json)
{
    (void)ud;
    (void)args_json;
    if (!s_guard_mode)
        return 0;
    return app_tool_risk(name) >= HL_RISK_WRITE ? 1 : 0;
}

int app_patrol_sec(void) { return s_patrol_sec; }
const char *app_patrol_prompt(void) { return s_patrol_prompt; }
const char *app_last_patrol(void) { return s_last_patrol; }
const char *app_last_event(void) { return s_last_event; }

void app_set_patrol(int sec, const char *prompt)
{
    s_patrol_sec = sec;
    if (prompt && prompt[0])
        strlcpy(s_patrol_prompt, prompt, sizeof s_patrol_prompt);
}

/* ---------------- event bus & worker ---------------- */

int app_emit_event(hl_evt_type_t type, int pin, int level, const char *prompt)
{
    if (!s_evt_queue)
        return -1;
    hl_evt_t ev = { .type = type, .pin = pin, .level = level };
    if (prompt)
        strlcpy(ev.prompt, prompt, sizeof ev.prompt);
    return xQueueSend(s_evt_queue, &ev, 0) == pdTRUE ? 0 : -1;
}

void app_emit_event_from_isr(hl_evt_type_t type, int pin, int level)
{
    if (!s_evt_queue)
        return;
    hl_evt_t ev = { .type = type, .pin = pin, .level = level };
    BaseType_t hpw = pdFALSE;
    xQueueSendFromISR(s_evt_queue, &ev, &hpw);
    if (hpw)
        portYIELD_FROM_ISR();
}

static void agent_worker_task(void *arg)
{
    (void)arg;
    int elapsed = 0;
    hl_evt_t ev;
    for (;;) {
        if (xQueueReceive(s_evt_queue, &ev, pdMS_TO_TICKS(1000)) == pdTRUE) {
            if (!s_agent || !app_wifi_connected())
                continue;
            char prompt_buf[320];
            if (ev.type == EVT_GPIO) {
                snprintf(prompt_buf, sizeof prompt_buf,
                         "[GPIO%d edge -> level=%d] %s",
                         ev.pin, ev.level, app_watch_prompt());
            } else {
                strlcpy(prompt_buf, ev.prompt, sizeof prompt_buf);
            }
            if (app_agent_lock(10000) != 0)
                continue;
            int r = hl_agent_chat_stream(s_agent, prompt_buf, NULL, NULL,
                                         s_reply, sizeof s_reply);
            const char *msg = r == 0 ? s_reply : (s_reply[0] ? s_reply : "agent error");
            if (ev.type == EVT_GPIO) {
                strlcpy(s_last_event, msg, sizeof s_last_event);
                printf("\n[watch GPIO%d] %s\n", ev.pin, s_last_event);
                chan_mqtt_publish("event", s_last_event);
            } else {
                printf("\n[mqtt] %s\n", msg);
                chan_mqtt_publish("out", msg);
            }
            app_agent_unlock();
            continue;
        }

        int interval = s_patrol_sec;
        if (interval <= 0 || !s_agent) {
            elapsed = 0;
            continue;
        }
        elapsed++;
        if (elapsed < interval)
            continue;
        elapsed = 0;
        if (!app_wifi_connected())
            continue;
        if (app_agent_lock(5000) != 0)
            continue;
        int r = hl_agent_chat_stream(s_agent, s_patrol_prompt, NULL, NULL,
                                     s_reply, sizeof s_reply);
        strlcpy(s_last_patrol,
                r == 0 ? s_reply : (s_reply[0] ? s_reply : "patrol error"),
                sizeof s_last_patrol);
        app_agent_unlock();
        printf("\n[patrol] %s\n", s_last_patrol);
        chan_mqtt_publish("event", s_last_patrol);
    }
}

/* ---------------- built-in help & log commands ---------------- */

static int cmd_help(const char *args)
{
    (void)args;
    app_print_help();
    return 0;
}

static int cmd_log(const char *args)
{
    if (!args || !args[0]) {
        const char *name = s_log_level == HL_LOG_ERROR ? "error"
                         : s_log_level == HL_LOG_DEBUG ? "debug"
                                                       : "info";
        printf("[app] log=%s\n", name);
        return 0;
    }
    if (!strcmp(args, "error")) {
        s_log_level = HL_LOG_ERROR;
    } else if (!strcmp(args, "info")) {
        s_log_level = HL_LOG_INFO;
    } else if (!strcmp(args, "debug")) {
        s_log_level = HL_LOG_DEBUG;
    } else {
        printf("usage: log [error|info|debug]\n");
        return 1;
    }
    app_cfg_save_str("loglvl", args);
    printf("[app] log=%s\n", args);
    return 0;
}

void app_registry_init(void)
{
    s_plat_wrapped = *hl_platform_esp32();
    s_plat_wrapped.log = filtered_log;
    s_agent_mtx = xSemaphoreCreateMutex();
    s_evt_queue = xQueueCreate(8, sizeof(hl_evt_t));

    char lbuf[16];
    if (app_cfg_load_str("loglvl", lbuf, sizeof lbuf) == 0) {
        if (!strcmp(lbuf, "error"))
            s_log_level = HL_LOG_ERROR;
        else if (!strcmp(lbuf, "debug"))
            s_log_level = HL_LOG_DEBUG;
        else
            s_log_level = HL_LOG_INFO;
    }

    static const app_cmd_t c_help = {
        .name = "help", .usage = "help",
        .desc = "list all registered commands", .fn = cmd_help
    };
    static const app_cmd_t c_log = {
        .name = "log", .usage = "log [error|info|debug]",
        .desc = "get/set runtime log verbosity (NVS)", .fn = cmd_log
    };
    app_register_cmd(&c_help);
    app_register_cmd(&c_log);
}

void app_worker_start(hl_agent_t *agent, hl_config_t *cfg)
{
    s_agent = agent;
    s_cfg = cfg;
    xTaskCreate(agent_worker_task, "worker", 8192, NULL, 4, NULL);
}
