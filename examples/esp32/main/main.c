#include "hermes_lite.h"

#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"
#include "freertos/semphr.h"
#include "freertos/queue.h"
#include "nvs_flash.h"
#include "nvs.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_spiffs.h"
#include "esp_http_server.h"
#include "mqtt_client.h"
#include "driver/gpio.h"
#include "driver/adc.h"
#include "driver/ledc.h"
#include "driver/i2c.h"
#include "sdkconfig.h"
#include "json.h"

/* Hermes-Lite on the AI-Thinker ESP32-S (plain ESP32, 4MB flash).
 *
 * Serial commands:
 *   wifi <ssid> <password>   provision + connect (stored in NVS)
 *   key <api-key>            override API key (persisted in NVS)
 *   url <endpoint>           override endpoint URL (persisted in NVS)
 *   model <name>             override model name (persisted in NVS)
 *   guard [normal|ro]        tool safety policy (ro blocks write/output tools)
 *   patrol [sec [prompt]]    autonomous periodic check (0 = off, >=10s = on)
 *   watch [pin|off [prompt]] GPIO edge interrupt wakeup trigger
 *   mqtt [uri|off [prefix]]  MQTT remote channel (<prefix>/in, /out, /event)
 *   http                     show LAN HTTP API endpoints (/status, /chat, /reset)
 *   sync [base-url]          OTA skill sync from <base-url>/index.json
 *   skills                   list skill files on SPIFFS
 *   sessions                 list session history files
 *   session <name>           switch to another session (restarts the agent)
 *   reload                   reload agent config/skills without wiping history
 *   reset                    wipe the CURRENT session and restart the agent
 *   free                     show heap usage
 *   anything else            goes to the agent */

#define SPIFFS_BASE "/spiffs"
#define SESSIONS_DIR SPIFFS_BASE "/sessions"
#define DEFAULT_SESSION "default"
#define SKILLS_DIR SPIFFS_BASE "/skills"

static char s_reply[2048];

/* ---------------- sessions ---------------- */

/* Sessions are per-name JSONL history files under /spiffs/sessions/. */

/* Resolved path must live in static storage: hl_config_t.history_path is a
 * borrowed string that must outlive the agent, and the REPL's `line` buffer
 * is reused every command (same pattern as s_key/s_url below). */
static char s_session_path[160];

static const char *session_path(const char *name)
{
    snprintf(s_session_path, sizeof s_session_path, "%s/%s.jsonl", SESSIONS_DIR, name);
    return s_session_path;
}

/* Session names must be plain single path components (no separators,
 * no traversal, not hidden). */
static int valid_session_name(const char *name)
{
    if (!name || !name[0] || name[0] == '.')
        return 0;
    if (!strcmp(name, ".."))
        return 0;
    if (strchr(name, '/') || strchr(name, '\\'))
        return 0;
    return 1;
}

static int s_n_sessions;

static int sessions_file_cb(void *ud, const char *name)
{
    (void)ud;
    if (name[0] != '.') {
        printf("  %s\n", name);
        s_n_sessions++;
    }
    return 0;
}

/* ---------------- wifi ---------------- */

static EventGroupHandle_t s_wifi_events;
#define WIFI_CONNECTED_BIT BIT0
static int s_wifi_started;
static int s_disc_count; /* consecutive disconnects -> backoff */
static esp_timer_handle_t s_reconnect_timer;

static void reconnect_cb(void *arg)
{
    (void)arg;
    esp_wifi_connect();
}

/* exponential backoff: 1s, 2s, 4s ... capped at 30s */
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
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START)
        esp_wifi_connect();
    else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        xEventGroupClearBits(s_wifi_events, WIFI_CONNECTED_BIT);
        schedule_reconnect(); /* agent fails fast offline; we keep retrying */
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

static int wifi_save(const char *ssid, const char *pass)
{
    nvs_handle_t h;
    if (nvs_open("hl", NVS_READWRITE, &h) != ESP_OK)
        return -1;
    nvs_set_str(h, "ssid", ssid);
    nvs_set_str(h, "pass", pass);
    nvs_commit(h);
    nvs_close(h);
    return 0;
}

static int wifi_load(char *ssid, size_t scap, char *pass, size_t pcap)
{
    nvs_handle_t h;
    if (nvs_open("hl", NVS_READONLY, &h) != ESP_OK)
        return -1;
    size_t l1 = scap, l2 = pcap;
    esp_err_t e1 = nvs_get_str(h, "ssid", ssid, &l1);
    esp_err_t e2 = nvs_get_str(h, "pass", pass, &l2);
    nvs_close(h);
    return (e1 == ESP_OK && e2 == ESP_OK) ? 0 : -1;
}

/* runtime-configurable LLM settings (NVS, namespace "hl") */
static int cfg_save_str(const char *key, const char *val)
{
    nvs_handle_t h;
    if (nvs_open("hl", NVS_READWRITE, &h) != ESP_OK)
        return -1;
    nvs_set_str(h, key, val);
    nvs_commit(h);
    nvs_close(h);
    return 0;
}

static int cfg_load_str(const char *key, char *buf, size_t cap)
{
    nvs_handle_t h;
    if (nvs_open("hl", NVS_READONLY, &h) != ESP_OK)
        return -1;
    size_t len = cap;
    esp_err_t e = nvs_get_str(h, key, buf, &len);
    nvs_close(h);
    return e == ESP_OK ? 0 : -1;
}

static void mask_secret(const char *s, char *out, size_t cap)
{
    if (strlen(s) <= 10)
        snprintf(out, cap, "***");
    else
        snprintf(out, cap, "%.10s***", s);
}

/* ---------------- tools ---------------- */

static jval_t *jnum(jval_t *v, const char *k)
{
    jval_t *x = hl_jobj_get(v, k);
    return (x && x->type == J_NUM) ? x : NULL;
}

static int gpio_pin_usable(int p, int for_output, char *out, size_t cap)
{
    if (p < 0 || p > 39) {
        snprintf(out, cap, "error: pin %d out of range (0-39)", p);
        return 0;
    }
    if (p >= 6 && p <= 17) {
        snprintf(out, cap, "error: pin %d not usable (flash/PSRAM/SPI pins 6-17)", p);
        return 0;
    }
    if (for_output && p >= 34 && p <= 39) {
        snprintf(out, cap, "error: pin %d is input-only (GPIO34-39)", p);
        return 0;
    }
    return 1;
}

static int tool_gpio_write(void *ud, const char *args, char *out, size_t cap)
{
    (void)ud;
    char arena[512];
    jval_t *v = hl_json_parse(arena, sizeof arena, args && *args ? args : "{}", NULL);
    jval_t *pin = jnum(v, "pin");
    jval_t *lvl = jnum(v, "level");
    if (!pin || !lvl) {
        snprintf(out, cap, "error: need pin (int) and level (0/1)");
        return 1;
    }
    int p = (int)pin->num;
    if (!gpio_pin_usable(p, 1, out, cap))
        return 1;
    gpio_reset_pin(p);
    gpio_set_direction(p, GPIO_MODE_OUTPUT);
    gpio_set_level(p, lvl->num != 0);
    snprintf(out, cap, "ok: GPIO%d = %d", p, lvl->num != 0);
    return 0;
}

static int tool_gpio_read(void *ud, const char *args, char *out, size_t cap)
{
    (void)ud;
    char arena[512];
    jval_t *v = hl_json_parse(arena, sizeof arena, args && *args ? args : "{}", NULL);
    jval_t *pin = jnum(v, "pin");
    if (!pin) {
        snprintf(out, cap, "error: need pin (int)");
        return 1;
    }
    int p = (int)pin->num;
    if (!gpio_pin_usable(p, 0, out, cap))
        return 1;
    gpio_config_t gc = {
        .pin_bit_mask = 1ULL << p,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
    };
    gpio_config(&gc);
    snprintf(out, cap, "GPIO%d reads %d", p, gpio_get_level(p));
    return 0;
}

static int tool_adc_read(void *ud, const char *args, char *out, size_t cap)
{
    (void)ud;
    static int width_set;
    if (!width_set) {
        adc1_config_width(ADC_WIDTH_BIT_12);
        width_set = 1;
    }
    char arena[512];
    jval_t *v = hl_json_parse(arena, sizeof arena, args && *args ? args : "{}", NULL);
    jval_t *ch = jnum(v, "channel");
    if (!ch || ch->num < 0 || ch->num > 7) {
        snprintf(out, cap, "error: need channel 0-7 (ADC1, GPIO32-39)");
        return 1;
    }
    adc1_channel_t chan = (adc1_channel_t)(ADC1_CHANNEL_0 + (int)ch->num);
    adc1_config_channel_atten(chan, ADC_ATTEN_DB_11);
    int raw = adc1_get_raw(chan);
    /* ~11dB atten: 150mV..2450mV range over 0..4095, rough linear estimate */
    int mv = raw * 2450 / 4095;
    snprintf(out, cap, "ADC1 ch%d raw=%d (~%d mV)", (int)ch->num, raw, mv);
    return 0;
}

static int tool_pwm_write(void *ud, const char *args, char *out, size_t cap)
{
    (void)ud;
    char arena[512];
    jval_t *v = hl_json_parse(arena, sizeof arena, args && *args ? args : "{}", NULL);
    jval_t *pin = jnum(v, "pin");
    jval_t *duty = jnum(v, "duty");
    if (!pin || !duty) {
        snprintf(out, cap, "error: need pin (int) and duty (0-1023)");
        return 1;
    }
    int p = (int)pin->num;
    if (!gpio_pin_usable(p, 1, out, cap))
        return 1;
    int d = (int)duty->num;
    if (d < 0 || d > 1023) {
        snprintf(out, cap, "error: duty must be 0-1023");
        return 1;
    }
    ledc_timer_config_t tc = {
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .duty_resolution = LEDC_TIMER_10_BIT,
        .timer_num = LEDC_TIMER_0,
        .freq_hz = 5000,
        .clk_cfg = LEDC_AUTO_CLK,
    };
    ledc_timer_config(&tc);
    ledc_channel_config_t cc = {
        .gpio_num = p,
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .channel = LEDC_CHANNEL_0,
        .intr_type = LEDC_INTR_DISABLE,
        .timer_sel = LEDC_TIMER_0,
        .duty = d,
        .hpoint = 0,
    };
    ledc_channel_config(&cc);
    snprintf(out, cap, "ok: GPIO%d PWM duty %d/1023 (5 kHz, LEDC ch0)", p, d);
    return 0;
}

static int i2c_ensure_init(char *out, size_t cap)
{
    /* lazy one-time bus init on the common devkit pins (SDA=21, SCL=22) */
    static int bus_ready;
    if (bus_ready)
        return 0;
    i2c_config_t conf = {
        .mode = I2C_MODE_MASTER,
        .sda_io_num = 21,
        .scl_io_num = 22,
        .sda_pullup_en = true,
        .scl_pullup_en = true,
        .master.clk_speed = 100000,
    };
    if (i2c_param_config(I2C_NUM_0, &conf) != ESP_OK ||
        i2c_driver_install(I2C_NUM_0, I2C_MODE_MASTER, 0, 0, 0) != ESP_OK) {
        snprintf(out, cap, "error: i2c init failed (SDA=21, SCL=22)");
        return -1;
    }
    bus_ready = 1;
    return 0;
}

static int tool_i2c_scan(void *ud, const char *args, char *out, size_t cap)
{
    (void)ud;
    (void)args;
    if (i2c_ensure_init(out, cap) != 0)
        return 1;
    int n_found = 0, off = 0;
    for (uint8_t addr = 0x03; addr <= 0x77; addr++) {
        /* 1-byte probe: an ACK of the address means a device responded */
        const uint8_t dummy = 0x00;
        esp_err_t r = i2c_master_write_to_device(I2C_NUM_0, addr, &dummy, 1,
                                                 pdMS_TO_TICKS(100));
        if (r == ESP_OK) {
            if (n_found == 0)
                off += snprintf(out + off, cap - off,
                                "found device(s) on SDA=21/SCL=22: ");
            else
                off += snprintf(out + off, cap - off, ", ");
            off += snprintf(out + off, cap - off, "0x%02X", addr);
            n_found++;
        }
    }
    if (n_found == 0)
        snprintf(out, cap, "no I2C devices found (SDA=21, SCL=22)");
    return 0;
}

static int tool_i2c_read(void *ud, const char *args, char *out, size_t cap)
{
    (void)ud;
    if (i2c_ensure_init(out, cap) != 0)
        return 1;
    char arena[512];
    jval_t *v = hl_json_parse(arena, sizeof arena, args && *args ? args : "{}", NULL);
    jval_t *addr_v = jnum(v, "addr");
    jval_t *reg_v = jnum(v, "reg");
    jval_t *len_v = jnum(v, "len");
    if (!addr_v || addr_v->num < 0x03 || addr_v->num > 0x77) {
        snprintf(out, cap, "error: need addr (3..119)");
        return 1;
    }
    int n = len_v ? (int)len_v->num : 1;
    if (n < 1 || n > 32) {
        snprintf(out, cap, "error: len must be 1..32");
        return 1;
    }
    uint8_t buf[32];
    uint8_t addr = (uint8_t)addr_v->num;
    esp_err_t r;
    if (reg_v) {
        uint8_t reg = (uint8_t)reg_v->num;
        r = i2c_master_write_read_device(I2C_NUM_0, addr, &reg, 1, buf, (size_t)n,
                                         pdMS_TO_TICKS(200));
    } else {
        r = i2c_master_read_from_device(I2C_NUM_0, addr, buf, (size_t)n,
                                        pdMS_TO_TICKS(200));
    }
    if (r != ESP_OK) {
        snprintf(out, cap, "error: i2c read 0x%02X failed (%s)", addr, esp_err_to_name(r));
        return 1;
    }
    int off = snprintf(out, cap, "i2c 0x%02X:", addr);
    for (int i = 0; i < n && (size_t)off + 4 < cap; i++)
        off += snprintf(out + off, cap - (size_t)off, " %02X", buf[i]);
    return 0;
}

static int tool_i2c_write(void *ud, const char *args, char *out, size_t cap)
{
    (void)ud;
    if (i2c_ensure_init(out, cap) != 0)
        return 1;
    char arena[768];
    jval_t *v = hl_json_parse(arena, sizeof arena, args && *args ? args : "{}", NULL);
    jval_t *addr_v = jnum(v, "addr");
    jval_t *data_v = v ? hl_jobj_get(v, "data") : NULL;
    if (!addr_v || addr_v->num < 0x03 || addr_v->num > 0x77 ||
        !data_v || data_v->type != J_ARR) {
        snprintf(out, cap, "error: need addr (3..119) and data (byte array, max 32)");
        return 1;
    }
    int n = hl_jarr_len(data_v);
    if (n < 1 || n > 32) {
        snprintf(out, cap, "error: data length must be 1..32");
        return 1;
    }
    uint8_t buf[32];
    for (int i = 0; i < n; i++) {
        jval_t *b = hl_jarr_get(data_v, i);
        if (!b || b->type != J_NUM || b->num < 0 || b->num > 255) {
            snprintf(out, cap, "error: data[%d] must be 0..255", i);
            return 1;
        }
        buf[i] = (uint8_t)b->num;
    }
    uint8_t addr = (uint8_t)addr_v->num;
    esp_err_t r = i2c_master_write_to_device(I2C_NUM_0, addr, buf, (size_t)n,
                                             pdMS_TO_TICKS(200));
    if (r != ESP_OK) {
        snprintf(out, cap, "error: i2c write 0x%02X failed (%s)", addr, esp_err_to_name(r));
        return 1;
    }
    snprintf(out, cap, "ok: wrote %d byte(s) to i2c 0x%02X", n, addr);
    return 0;
}

static int tool_sleep_ms(void *ud, const char *args, char *out, size_t cap)
{
    (void)ud;
    char arena[256];
    jval_t *v = hl_json_parse(arena, sizeof arena, args && *args ? args : "{}", NULL);
    jval_t *ms_v = jnum(v, "ms");
    if (!ms_v || ms_v->num < 10 || ms_v->num > 5000) {
        snprintf(out, cap, "error: need ms (10..5000)");
        return 1;
    }
    int ms = (int)ms_v->num;
    vTaskDelay(pdMS_TO_TICKS(ms));
    snprintf(out, cap, "ok: slept %d ms", ms);
    return 0;
}

/* file_read/file_write paths must stay inside SPIFFS */
static int spiffs_path_ok(const char *path, char *out, size_t cap)
{
    if (strncmp(path, SPIFFS_BASE "/", strlen(SPIFFS_BASE "/")) != 0) {
        snprintf(out, cap, "error: path must be under /spiffs/");
        return 0;
    }
    for (const char *p = path; (p = strstr(p, "..")) != NULL; p += 2) {
        if ((p == path || p[-1] == '/') && (p[2] == '/' || p[2] == 0)) {
            snprintf(out, cap, "error: path must not contain '..'");
            return 0;
        }
    }
    return 1;
}

#define FILE_TOOL_CAP 2048
/* large scratch lives in static storage, not on the task stack */
static char s_file_buf[FILE_TOOL_CAP + 1]; /* file_read contents */
static char s_file_arena[4096];            /* file_write JSON parse arena */

static int tool_file_read(void *ud, const char *args, char *out, size_t cap)
{
    (void)ud;
    char arena[512];
    jval_t *v = hl_json_parse(arena, sizeof arena, args && *args ? args : "{}", NULL);
    jval_t *path = hl_jobj_get(v, "path");
    if (!path || path->type != J_STR || !path->str[0]) {
        snprintf(out, cap, "error: need path (string)");
        return 1;
    }
    if (!spiffs_path_ok(path->str, out, cap))
        return 1;
    size_t len = 0;
    if (hl_platform_esp32()->fs_read(path->str, s_file_buf, FILE_TOOL_CAP, &len) != 0) {
        snprintf(out, cap, "error: cannot read %s", path->str);
        return 1;
    }
    s_file_buf[len] = 0;
    if (len == 0)
        snprintf(out, cap, "%s: (empty)", path->str);
    else
        snprintf(out, cap, "%s", s_file_buf);
    return 0;
}

static int tool_file_write(void *ud, const char *args, char *out, size_t cap)
{
    (void)ud;
    jval_t *v = hl_json_parse(s_file_arena, sizeof s_file_arena,
                              args && *args ? args : "{}", NULL);
    jval_t *path = v ? hl_jobj_get(v, "path") : NULL;
    jval_t *content = v ? hl_jobj_get(v, "content") : NULL;
    if (!path || path->type != J_STR || !path->str[0] ||
        !content || content->type != J_STR) {
        snprintf(out, cap, "error: need path (string) and content (string, max 2048)");
        return 1;
    }
    if (!spiffs_path_ok(path->str, out, cap))
        return 1;
    size_t clen = strlen(content->str);
    if (clen > FILE_TOOL_CAP) {
        snprintf(out, cap, "error: content too large (max 2048 bytes)");
        return 1;
    }
    if (hl_platform_esp32()->fs_write(path->str, content->str, clen) != 0) {
        snprintf(out, cap, "error: cannot write %s", path->str);
        return 1;
    }
    snprintf(out, cap, "ok: wrote %u bytes to %s", (unsigned)clen, path->str);
    return 0;
}

static int tool_sys_info(void *ud, const char *args, char *out, size_t cap)
{
    (void)ud;
    (void)args;
    uint32_t free_heap = heap_caps_get_free_size(MALLOC_CAP_8BIT);
    uint32_t min_heap = esp_get_minimum_free_heap_size();
    long up = (long)(esp_timer_get_time() / 1000000LL);
    int rssi = 0;
    wifi_ap_record_t ap;
    if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK)
        rssi = ap.rssi;
    snprintf(out, cap,
             "free_heap=%lu min_free=%lu uptime=%lds idf=%s wifi_rssi=%d",
             (unsigned long)free_heap, (unsigned long)min_heap, up,
             esp_get_idf_version(), rssi);
    return 0;
}

/* ---------------- safety guard hook ---------------- */

static int s_guard_mode; /* 0 = normal, 1 = read-only (blocks HL_RISK_WRITE+) */

typedef struct {
    const hl_tool_t *tools;
    size_t n_tools;
} guard_ctx_t;

static int guard_on_tool_start(void *ud, const char *name, const char *args_json)
{
    (void)args_json;
    const guard_ctx_t *g = ud;
    if (!s_guard_mode || !g)
        return 0;
    for (size_t i = 0; i < g->n_tools; i++) {
        if (!strcmp(g->tools[i].name, name))
            return g->tools[i].risk >= HL_RISK_WRITE ? 1 : 0;
    }
    return 0;
}

/* ---------------- agent lock, event worker, GPIO watch & MQTT ----------- */

static hl_agent_t *s_agent;
static SemaphoreHandle_t s_agent_mtx;
static int s_patrol_sec;
static char s_patrol_prompt[256] =
    "Check sys_info and i2c_scan; report any anomalies in 1-2 short lines.";
static char s_last_patrol[512] = "(none)";
static char s_last_event[256] = "(none)";
static httpd_handle_t s_httpd;

typedef enum {
    EVT_GPIO = 1,
    EVT_MQTT_MSG = 2,
} hl_evt_type_t;

typedef struct {
    hl_evt_type_t type;
    int pin;
    int level;
    char prompt[256];
} hl_evt_t;

static QueueHandle_t s_evt_queue;

/* ---- MQTT remote channel ---- */
static esp_mqtt_client_handle_t s_mqtt;
static int s_mqtt_connected;
static char s_mqtt_uri[160];
static char s_mqtt_prefix[64] = "hermes-lite";

static void mqtt_publish(const char *suffix, const char *payload)
{
    if (!s_mqtt || !s_mqtt_connected || !payload)
        return;
    char topic[128];
    snprintf(topic, sizeof topic, "%s/%s", s_mqtt_prefix, suffix);
    esp_mqtt_client_publish(s_mqtt, topic, payload, 0, 0, 0);
}

static void mqtt_event_handler(void *arg, esp_event_base_t base, int32_t event_id,
                               void *event_data)
{
    (void)arg;
    (void)base;
    esp_mqtt_event_handle_t e = event_data;
    if (event_id == MQTT_EVENT_CONNECTED) {
        s_mqtt_connected = 1;
        char topic[128];
        snprintf(topic, sizeof topic, "%s/in", s_mqtt_prefix);
        esp_mqtt_client_subscribe(s_mqtt, topic, 0);
        printf("[mqtt] connected; subscribed %s\n", topic);
    } else if (event_id == MQTT_EVENT_DISCONNECTED) {
        s_mqtt_connected = 0;
    } else if (event_id == MQTT_EVENT_DATA && e->data_len > 0 && s_evt_queue) {
        hl_evt_t ev = { .type = EVT_MQTT_MSG };
        int n = e->data_len < (int)sizeof(ev.prompt) - 1 ? e->data_len
                                                         : (int)sizeof(ev.prompt) - 1;
        memcpy(ev.prompt, e->data, (size_t)n);
        ev.prompt[n] = 0;
        xQueueSend(s_evt_queue, &ev, 0);
    }
}

static void mqtt_stop(void)
{
    if (s_mqtt) {
        esp_mqtt_client_stop(s_mqtt);
        esp_mqtt_client_destroy(s_mqtt);
        s_mqtt = NULL;
    }
    s_mqtt_connected = 0;
}

static void mqtt_start_cfg(void)
{
    mqtt_stop();
    if (!s_mqtt_uri[0])
        return;
    esp_mqtt_client_config_t mc = {
        .broker.address.uri = s_mqtt_uri,
    };
    s_mqtt = esp_mqtt_client_init(&mc);
    if (!s_mqtt) {
        printf("[mqtt] init failed\n");
        return;
    }
    esp_mqtt_client_register_event(s_mqtt, ESP_EVENT_ANY_ID, mqtt_event_handler, NULL);
    esp_mqtt_client_start(s_mqtt);
}

/* ---- GPIO interrupt watch trigger ---- */
static int s_watch_pin = -1;
static char s_watch_prompt[256] =
    "Hardware event triggered on watched GPIO. Inspect gpio_read/sys_info and report briefly.";
static int64_t s_last_isr_ms;

static void IRAM_ATTR watch_isr(void *arg)
{
    int pin = (int)(intptr_t)arg;
    int64_t now = esp_timer_get_time() / 1000LL;
    if (now - s_last_isr_ms < 3000)
        return;
    s_last_isr_ms = now;
    if (!s_evt_queue)
        return;
    hl_evt_t ev = {
        .type = EVT_GPIO,
        .pin = pin,
        .level = gpio_get_level(pin),
    };
    BaseType_t hpw = pdFALSE;
    xQueueSendFromISR(s_evt_queue, &ev, &hpw);
    if (hpw)
        portYIELD_FROM_ISR();
}

static int configure_watch_gpio(int pin, char *err, size_t err_cap)
{
    if (s_watch_pin >= 0) {
        gpio_isr_handler_remove((gpio_num_t)s_watch_pin);
        gpio_intr_disable((gpio_num_t)s_watch_pin);
        s_watch_pin = -1;
    }
    if (pin < 0)
        return 0;
    if (!gpio_pin_usable(pin, 0, err, err_cap))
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

/* ---- unified background worker (patrol + GPIO events + MQTT) ---- */
static void agent_worker_task(void *arg)
{
    (void)arg;
    int elapsed = 0;
    hl_evt_t ev;
    for (;;) {
        if (xQueueReceive(s_evt_queue, &ev, pdMS_TO_TICKS(1000)) == pdTRUE) {
            if (!s_agent || !(xEventGroupGetBits(s_wifi_events) & WIFI_CONNECTED_BIT))
                continue;
            char prompt_buf[320];
            if (ev.type == EVT_GPIO) {
                snprintf(prompt_buf, sizeof prompt_buf,
                         "[GPIO%d edge -> level=%d] %s", ev.pin, ev.level, s_watch_prompt);
            } else {
                strlcpy(prompt_buf, ev.prompt, sizeof prompt_buf);
            }
            if (xSemaphoreTake(s_agent_mtx, pdMS_TO_TICKS(10000)) != pdTRUE)
                continue;
            int r = hl_agent_chat_stream(s_agent, prompt_buf, NULL, NULL,
                                         s_reply, sizeof s_reply);
            const char *msg = r == 0 ? s_reply : (s_reply[0] ? s_reply : "agent error");
            if (ev.type == EVT_GPIO) {
                strlcpy(s_last_event, msg, sizeof s_last_event);
                printf("\n[watch GPIO%d] %s\n", ev.pin, s_last_event);
                mqtt_publish("event", s_last_event);
            } else {
                printf("\n[mqtt] %s\n", msg);
                mqtt_publish("out", msg);
            }
            xSemaphoreGive(s_agent_mtx);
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
        if (!(xEventGroupGetBits(s_wifi_events) & WIFI_CONNECTED_BIT))
            continue;
        if (xSemaphoreTake(s_agent_mtx, pdMS_TO_TICKS(5000)) != pdTRUE)
            continue;
        int r = hl_agent_chat_stream(s_agent, s_patrol_prompt, NULL, NULL,
                                     s_reply, sizeof s_reply);
        strlcpy(s_last_patrol,
                r == 0 ? s_reply : (s_reply[0] ? s_reply : "patrol error"),
                sizeof s_last_patrol);
        xSemaphoreGive(s_agent_mtx);
        printf("\n[patrol] %s\n", s_last_patrol);
        mqtt_publish("event", s_last_patrol);
    }
}

static esp_err_t http_status_handler(httpd_req_t *req)
{
    uint32_t free_heap = heap_caps_get_free_size(MALLOC_CAP_8BIT);
    uint32_t min_heap = esp_get_minimum_free_heap_size();
    long up = (long)(esp_timer_get_time() / 1000000LL);
    int rssi = 0;
    wifi_ap_record_t ap;
    if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK)
        rssi = ap.rssi;

    char buf[1280];
    sbuf_t sb;
    hl_sb_init(&sb, buf, sizeof buf);
    hl_sb_printf(&sb,
                 "{\"free_heap\":%lu,\"min_free\":%lu,\"uptime_s\":%ld,"
                 "\"wifi_rssi\":%d,\"guard\":\"%s\",\"patrol_sec\":%d,"
                 "\"watch_pin\":%d,\"mqtt\":%s,\"last_patrol\":",
                 (unsigned long)free_heap, (unsigned long)min_heap, up, rssi,
                 s_guard_mode ? "ro" : "normal", s_patrol_sec, s_watch_pin,
                 s_mqtt_connected ? "true" : "false");
    hl_sb_json_str(&sb, s_last_patrol);
    hl_sb_puts(&sb, ",\"last_event\":");
    hl_sb_json_str(&sb, s_last_event);
    hl_sb_putc(&sb, '}');

    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, sb.buf, (ssize_t)sb.len);
}

static esp_err_t http_chat_handler(httpd_req_t *req)
{
    if (!s_agent)
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "no agent");
    int total = req->content_len;
    if (total <= 0 || total >= 1024)
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "body must be 1..1023 bytes");
    static char body[1024];
    int got = 0;
    while (got < total) {
        int r = httpd_req_recv(req, body + got, (size_t)(total - got));
        if (r <= 0)
            return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "recv failed");
        got += r;
    }
    body[got] = 0;

    const char *prompt = body;
    static char arena[1536];
    if (body[0] == '{') {
        jval_t *v = hl_json_parse(arena, sizeof arena, body, NULL);
        jval_t *p = v ? hl_jobj_get(v, "prompt") : NULL;
        if (p && p->type == J_STR && p->str[0])
            prompt = p->str;
    }

    if (xSemaphoreTake(s_agent_mtx, pdMS_TO_TICKS(10000)) != pdTRUE)
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "agent busy");
    int rc = hl_agent_chat_stream(s_agent, prompt, NULL, NULL, s_reply, sizeof s_reply);
    static char resp_copy[1024];
    strlcpy(resp_copy,
            s_reply[0] ? s_reply : (rc == 0 ? "" : "agent error"),
            sizeof resp_copy);
    xSemaphoreGive(s_agent_mtx);

    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    if (rc != 0)
        httpd_resp_set_status(req, "500 Internal Server Error");
    return httpd_resp_sendstr(req, resp_copy);
}

static esp_err_t http_reset_handler(httpd_req_t *req)
{
    if (!s_agent)
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "no agent");
    if (xSemaphoreTake(s_agent_mtx, pdMS_TO_TICKS(5000)) != pdTRUE)
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "agent busy");
    int rc = hl_agent_reset(s_agent);
    xSemaphoreGive(s_agent_mtx);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, rc == 0 ? "{\"ok\":true}" : "{\"ok\":false}");
}

static void start_http_server(void)
{
    if (s_httpd)
        return;
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.stack_size = 10240;
    if (httpd_start(&s_httpd, &config) != ESP_OK) {
        printf("[app] http server start failed\n");
        return;
    }
    static const httpd_uri_t u_status = {
        .uri = "/status", .method = HTTP_GET, .handler = http_status_handler
    };
    static const httpd_uri_t u_chat = {
        .uri = "/chat", .method = HTTP_POST, .handler = http_chat_handler
    };
    static const httpd_uri_t u_reset = {
        .uri = "/reset", .method = HTTP_POST, .handler = http_reset_handler
    };
    httpd_register_uri_handler(s_httpd, &u_status);
    httpd_register_uri_handler(s_httpd, &u_chat);
    httpd_register_uri_handler(s_httpd, &u_reset);
    printf("[app] http server ready (/status, /chat, /reset)\n");
}

/* ---------------- app ---------------- */

static void mount_spiffs(void)
{
    esp_vfs_spiffs_conf_t conf = {
        .base_path = SPIFFS_BASE,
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

static int skills_file_cb(void *ud, const char *name)
{
    if (name[0] != '.')
        printf("  %s\n", name);
    return 0;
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
    if (wifi_load(ssid, sizeof ssid, pass, sizeof pass) == 0) {
        printf("[app] connecting to '%s'...\n", ssid);
        if (wifi_connect(ssid, pass, 15000) == 0)
            printf("[app] wifi connected\n");
        else
            printf("[app] wifi connect failed; use 'wifi <ssid> <pass>'\n");
    } else {
        printf("[app] no wifi credentials; send 'wifi <ssid> <pass>' over serial\n");
    }

    hl_config_t cfg = {
        .api_url = CONFIG_HL_API_URL,
        .api_key = CONFIG_HL_API_KEY,
        .model = CONFIG_HL_MODEL,
        .system_prompt =
            "You are Hermes Lite running on an ESP32 microcontroller. "
            "Answer briefly in the user's language. Use tools for hardware state.",
        .skills_dir = SKILLS_DIR,
        /* sessions/<name>.jsonl; the pointer is borrowed by the agent and
         * must stay valid for the agent's lifetime (static s_session_path) */
        .history_path = session_path(DEFAULT_SESSION),
        .max_ctx_chars = 8000,
        .buf_req = 16384,
        .buf_resp = 16384,
        .buf_arena = 16384,
        .buf_hist = 8192,
        .buf_skill = 4096,
    };

    /* runtime overrides (serial-provisioned, persisted in NVS) */
    {
        static char ovr[192];
        if (cfg_load_str("apikey", ovr, sizeof ovr) == 0 && ovr[0])
            cfg.api_key = ovr;
        static char ovr_url[160];
        if (cfg_load_str("apiurl", ovr_url, sizeof ovr_url) == 0 && ovr_url[0])
            cfg.api_url = ovr_url;
        static char ovr_model[64];
        if (cfg_load_str("model", ovr_model, sizeof ovr_model) == 0 && ovr_model[0])
            cfg.model = ovr_model;
    }

    hl_tool_t tools[] = {
        { .name = "gpio_write",
          .description = "Set an output GPIO level. Args: pin (0-33, not 6-17; 34-39 input-only), level (0/1).",
          .parameters_json =
              "{\"type\":\"object\",\"properties\":{\"pin\":{\"type\":\"integer\"},"
              "\"level\":{\"type\":\"integer\"}},\"required\":[\"pin\",\"level\"]}",
          .fn = tool_gpio_write,
          .risk = HL_RISK_WRITE },
        { .name = "gpio_read",
          .description = "Read a GPIO as input (pull-up enabled). Args: pin (0-39, not 6-17).",
          .parameters_json =
              "{\"type\":\"object\",\"properties\":{\"pin\":{\"type\":\"integer\"}},"
              "\"required\":[\"pin\"]}",
          .fn = tool_gpio_read,
          .risk = HL_RISK_READ },
        { .name = "adc_read",
          .description = "Read ADC1 channel 0-7 (GPIO32-39), 12-bit with 11dB atten.",
          .parameters_json =
              "{\"type\":\"object\",\"properties\":{\"channel\":{\"type\":\"integer\"}},"
              "\"required\":[\"channel\"]}",
          .fn = tool_adc_read,
          .risk = HL_RISK_READ },
        { .name = "sys_info",
          .description = "Device status: free heap, minimum heap, uptime, IDF version, wifi RSSI.",
          .parameters_json = "{\"type\":\"object\",\"properties\":{}}",
          .fn = tool_sys_info,
          .risk = HL_RISK_READ },
        { .name = "pwm_write",
          .description = "Write a PWM duty cycle to a pin via LEDC timer0/channel0 "
                         "(5 kHz, 10-bit). Args: pin (0-33, not 6-17; 34-39 input-only), duty (0-1023).",
          .parameters_json =
              "{\"type\":\"object\",\"properties\":{\"pin\":{\"type\":\"integer\"},"
              "\"duty\":{\"type\":\"integer\"}},\"required\":[\"pin\",\"duty\"]}",
          .fn = tool_pwm_write,
          .risk = HL_RISK_WRITE },
        { .name = "i2c_scan",
          .description = "Scan the I2C bus (SDA=21, SCL=22) and list found device addresses.",
          .parameters_json = "{\"type\":\"object\",\"properties\":{}}",
          .fn = tool_i2c_scan,
          .risk = HL_RISK_READ },
        { .name = "i2c_read",
          .description = "Read 1-32 bytes from an I2C device (SDA=21, SCL=22). "
                         "Args: addr (3-119), optional reg (0-255), optional len (1-32).",
          .parameters_json =
              "{\"type\":\"object\",\"properties\":{\"addr\":{\"type\":\"integer\"},"
              "\"reg\":{\"type\":\"integer\"},\"len\":{\"type\":\"integer\"}},"
              "\"required\":[\"addr\"]}",
          .fn = tool_i2c_read,
          .risk = HL_RISK_READ },
        { .name = "i2c_write",
          .description = "Write 1-32 bytes to an I2C device (SDA=21, SCL=22). "
                         "Args: addr (3-119), data (array of ints 0-255).",
          .parameters_json =
              "{\"type\":\"object\",\"properties\":{\"addr\":{\"type\":\"integer\"},"
              "\"data\":{\"type\":\"array\",\"items\":{\"type\":\"integer\"}}},"
              "\"required\":[\"addr\",\"data\"]}",
          .fn = tool_i2c_write,
          .risk = HL_RISK_WRITE },
        { .name = "sleep_ms",
          .description = "Pause execution for 10-5000 ms (useful between GPIO/sensor steps).",
          .parameters_json =
              "{\"type\":\"object\",\"properties\":{\"ms\":{\"type\":\"integer\"}},"
              "\"required\":[\"ms\"]}",
          .fn = tool_sleep_ms,
          .risk = HL_RISK_READ },
        { .name = "file_read",
          .description = "Read a text file from SPIFFS (max 2 KB). Args: path (under /spiffs/).",
          .parameters_json =
              "{\"type\":\"object\",\"properties\":{\"path\":{\"type\":\"string\"}},"
              "\"required\":[\"path\"]}",
          .fn = tool_file_read,
          .risk = HL_RISK_READ },
        { .name = "file_write",
          .description = "Write text to a file on SPIFFS (max 2 KB, overwrites). "
                         "Args: path (under /spiffs/), content.",
          .parameters_json =
              "{\"type\":\"object\",\"properties\":{\"path\":{\"type\":\"string\"},"
              "\"content\":{\"type\":\"string\"}},\"required\":[\"path\",\"content\"]}",
          .fn = tool_file_write,
          .risk = HL_RISK_WRITE },
    };
    const size_t n_tools = sizeof tools / sizeof tools[0];
    static guard_ctx_t s_guard_ctx;
    s_guard_ctx.tools = tools;
    s_guard_ctx.n_tools = n_tools;
    static const hl_hooks_t s_hooks = {
        .on_tool_start = guard_on_tool_start,
        .ud = &s_guard_ctx,
    };
    cfg.hooks = &s_hooks;
    {
        char gbuf[16];
        if (cfg_load_str("guard", gbuf, sizeof gbuf) == 0 && !strcmp(gbuf, "ro"))
            s_guard_mode = 1;
    }

    hl_agent_t *agent = hl_agent_new(&cfg, hl_platform_esp32(), tools, n_tools);
    if (!agent) {
        printf("[app] agent init failed (heap too low?) free=%lu\n",
               (unsigned long)heap_caps_get_free_size(MALLOC_CAP_8BIT));
        return;
    }
    s_agent = agent;
    s_agent_mtx = xSemaphoreCreateMutex();
    s_evt_queue = xQueueCreate(8, sizeof(hl_evt_t));
    {
        char pbuf[16];
        if (cfg_load_str("patrol_s", pbuf, sizeof pbuf) == 0)
            s_patrol_sec = atoi(pbuf);
        cfg_load_str("patrol_p", s_patrol_prompt, sizeof s_patrol_prompt);
        if (cfg_load_str("watch_pin", pbuf, sizeof pbuf) == 0) {
            int wp = atoi(pbuf);
            if (wp >= 0) {
                char werr[96];
                if (configure_watch_gpio(wp, werr, sizeof werr) == 0)
                    printf("[app] watch GPIO%d armed\n", wp);
            }
        }
        cfg_load_str("watch_p", s_watch_prompt, sizeof s_watch_prompt);
        cfg_load_str("mqtt_uri", s_mqtt_uri, sizeof s_mqtt_uri);
        cfg_load_str("mqtt_pfx", s_mqtt_prefix, sizeof s_mqtt_prefix);
    }
    xTaskCreate(agent_worker_task, "worker", 8192, NULL, 4, NULL);
    start_http_server();
    if (s_mqtt_uri[0])
        mqtt_start_cfg();

    printf("commands: 'wifi <ssid> <pass>' | 'key <api-key>' | 'url <endpoint>' | "
           "'model <name>' | 'guard [normal|ro]' | 'patrol [sec [prompt]]' | "
           "'watch [pin|off [prompt]]' | 'mqtt [uri|off [prefix]]' | 'http' | "
           "'sync [url]' | 'skills' | 'sessions' | 'session <name>' | "
           "'reload' | 'reset' | 'free'\n");
    char line[512];
    for (;;) {
        printf("\nhermes> ");
        fflush(stdout);
        if (!fgets(line, sizeof line, stdin)) {
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }
        line[strcspn(line, "\r\n")] = 0;
        if (!line[0])
            continue;

        if (!strncmp(line, "wifi ", 5)) {
            char *sp = strchr(line + 5, ' ');
            if (!sp) {
                printf("usage: wifi <ssid> <pass>\n");
                continue;
            }
            *sp = 0;
            const char *ssid_in = line + 5, *pass_in = sp + 1;
            wifi_save(ssid_in, pass_in);
            printf("[app] connecting to '%s'...\n", ssid_in);
            printf("[app] %s\n",
                   wifi_connect(ssid_in, pass_in, 15000) == 0 ? "wifi connected"
                                                              : "connect failed");
        } else if (!strncmp(line, "key ", 4)) {
            static char s_key[512];
            const char *key = line + 4;
            while (*key == ' ')
                key++;
            cfg_save_str("apikey", key);
            snprintf(s_key, sizeof s_key, "%s", key);
            static char masked[32];
            mask_secret(key, masked, sizeof masked);
            cfg.api_key = s_key;
            xSemaphoreTake(s_agent_mtx, portMAX_DELAY);
            hl_agent_set_config(agent, &cfg);
            xSemaphoreGive(s_agent_mtx);
            printf("[app] api key set (%s) and applied\n", masked);
        } else if (!strncmp(line, "url ", 4)) {
            static char s_url[512];
            const char *u = line + 4;
            while (*u == ' ')
                u++;
            cfg_save_str("apiurl", u);
            snprintf(s_url, sizeof s_url, "%s", u);
            cfg.api_url = s_url;
            xSemaphoreTake(s_agent_mtx, portMAX_DELAY);
            hl_agent_set_config(agent, &cfg);
            xSemaphoreGive(s_agent_mtx);
            printf("[app] endpoint set and applied: %s\n", u);
        } else if (!strncmp(line, "model ", 6)) {
            static char s_model[512];
            const char *m = line + 6;
            while (*m == ' ')
                m++;
            cfg_save_str("model", m);
            snprintf(s_model, sizeof s_model, "%s", m);
            cfg.model = s_model;
            xSemaphoreTake(s_agent_mtx, portMAX_DELAY);
            hl_agent_set_config(agent, &cfg);
            xSemaphoreGive(s_agent_mtx);
            printf("[app] model set and applied: %s\n", m);
        } else if (!strcmp(line, "guard")) {
            printf("[app] guard=%s\n", s_guard_mode ? "ro" : "normal");
        } else if (!strncmp(line, "guard ", 6)) {
            const char *m = line + 6;
            while (*m == ' ')
                m++;
            if (!strcmp(m, "ro")) {
                s_guard_mode = 1;
                cfg_save_str("guard", "ro");
                printf("[app] guard=ro (write tools blocked)\n");
            } else if (!strcmp(m, "normal")) {
                s_guard_mode = 0;
                cfg_save_str("guard", "normal");
                printf("[app] guard=normal\n");
            } else {
                printf("usage: guard [normal|ro]\n");
            }
        } else if (!strcmp(line, "patrol")) {
            printf("[app] patrol_sec=%d prompt='%s'\n[app] last_patrol=%s\n",
                   s_patrol_sec, s_patrol_prompt, s_last_patrol);
        } else if (!strncmp(line, "patrol ", 7)) {
            char *p = line + 7;
            while (*p == ' ')
                p++;
            int sec = atoi(p);
            if (sec > 0 && sec < 10) {
                printf("usage: patrol <0 or >=10> [prompt]\n");
            } else {
                s_patrol_sec = sec;
                char sbuf_n[16];
                snprintf(sbuf_n, sizeof sbuf_n, "%d", sec);
                cfg_save_str("patrol_s", sbuf_n);
                char *sp = strchr(p, ' ');
                if (sp) {
                    while (*sp == ' ')
                        sp++;
                    if (*sp) {
                        snprintf(s_patrol_prompt, sizeof s_patrol_prompt, "%s", sp);
                        cfg_save_str("patrol_p", s_patrol_prompt);
                    }
                }
                printf("[app] patrol=%ds (%s)\n", s_patrol_sec,
                       s_patrol_sec ? s_patrol_prompt : "disabled");
            }
        } else if (!strcmp(line, "watch")) {
            printf("[app] watch_pin=%d prompt='%s'\n[app] last_event=%s\n",
                   s_watch_pin, s_watch_prompt, s_last_event);
        } else if (!strncmp(line, "watch ", 6)) {
            char *p = line + 6;
            while (*p == ' ')
                p++;
            if (!strcmp(p, "off")) {
                configure_watch_gpio(-1, NULL, 0);
                cfg_save_str("watch_pin", "-1");
                printf("[app] watch disabled\n");
            } else {
                int pin = atoi(p);
                char err[96];
                if (configure_watch_gpio(pin, err, sizeof err) != 0) {
                    printf("[app] %s\n", err);
                } else {
                    char pbuf[16];
                    snprintf(pbuf, sizeof pbuf, "%d", pin);
                    cfg_save_str("watch_pin", pbuf);
                    char *sp = strchr(p, ' ');
                    if (sp) {
                        while (*sp == ' ')
                            sp++;
                        if (*sp) {
                            strlcpy(s_watch_prompt, sp, sizeof s_watch_prompt);
                            cfg_save_str("watch_p", s_watch_prompt);
                        }
                    }
                    printf("[app] watch GPIO%d armed (%s)\n", s_watch_pin, s_watch_prompt);
                }
            }
        } else if (!strcmp(line, "mqtt")) {
            printf("[app] mqtt uri='%s' prefix='%s' connected=%d\n",
                   s_mqtt_uri[0] ? s_mqtt_uri : "(off)", s_mqtt_prefix,
                   s_mqtt_connected);
        } else if (!strncmp(line, "mqtt ", 5)) {
            char *p = line + 5;
            while (*p == ' ')
                p++;
            if (!strcmp(p, "off")) {
                s_mqtt_uri[0] = 0;
                cfg_save_str("mqtt_uri", "");
                mqtt_stop();
                printf("[app] mqtt disabled\n");
            } else {
                char *sp = strchr(p, ' ');
                if (sp) {
                    *sp = 0;
                    sp++;
                    while (*sp == ' ')
                        sp++;
                    if (*sp) {
                        strlcpy(s_mqtt_prefix, sp, sizeof s_mqtt_prefix);
                        cfg_save_str("mqtt_pfx", s_mqtt_prefix);
                    }
                }
                strlcpy(s_mqtt_uri, p, sizeof s_mqtt_uri);
                cfg_save_str("mqtt_uri", s_mqtt_uri);
                mqtt_start_cfg();
                printf("[app] mqtt connecting: %s (prefix=%s)\n",
                       s_mqtt_uri, s_mqtt_prefix);
            }
        } else if (!strcmp(line, "http")) {
            esp_netif_ip_info_t ip = { 0 };
            esp_netif_t *netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
            if (netif && esp_netif_get_ip_info(netif, &ip) == ESP_OK && ip.ip.addr != 0)
                printf("[app] http://" IPSTR " (/status, /chat, /reset)\n", IP2STR(&ip.ip));
            else
                printf("[app] http server %s (no IP yet)\n", s_httpd ? "ready" : "off");
        } else if (!strncmp(line, "sync", 4) &&
                   (line[4] == ' ' || line[4] == '\0')) {
            static char s_sync_url[512];
            if (line[4] == ' ') {
                const char *u = line + 5;
                while (*u == ' ')
                    u++;
                if (*u) {
                    cfg_save_str("syncurl", u);
                    snprintf(s_sync_url, sizeof s_sync_url, "%s", u);
                }
            } else if (cfg_load_str("syncurl", s_sync_url, sizeof s_sync_url) != 0 ||
                       !s_sync_url[0]) {
                printf("[app] no sync url saved; use 'sync <base-url>'\n");
                continue;
            }
            static char s_sync_scratch[4096];
            int r = hl_skills_sync(hl_platform_esp32(), s_sync_url, "", SKILLS_DIR,
                                   s_sync_scratch, sizeof s_sync_scratch);
            if (r >= 0)
                printf("[app] sync done: %d skills\n", r);
            else
                printf("[app] sync failed (%d)\n", r);
        } else if (!strcmp(line, "skills")) {
            printf("skills in " SKILLS_DIR ":\n");
            hl_platform_esp32()->fs_list(SKILLS_DIR, skills_file_cb, NULL);
        } else if (!strcmp(line, "sessions")) {
            printf("sessions in " SESSIONS_DIR ":\n");
            s_n_sessions = 0;
            hl_platform_esp32()->fs_list(SESSIONS_DIR, sessions_file_cb, NULL);
            if (!s_n_sessions)
                printf("  (none yet)\n");
        } else if (!strcmp(line, "session")) {
            printf("usage: session <name>\n");
        } else if (!strncmp(line, "session ", 8)) {
            const char *name = line + 8;
            while (*name == ' ')
                name++;
            if (!valid_session_name(name)) {
                printf("usage: session <name> (plain name, no '/', '..' or leading '.')\n");
            } else {
                /* s_session_path (static) keeps the borrowed string alive */
                cfg.history_path = session_path(name);
                xSemaphoreTake(s_agent_mtx, portMAX_DELAY);
                hl_agent_set_config(agent, &cfg);
                xSemaphoreGive(s_agent_mtx);
                printf("[app] session '%s' active (%s)\n", name, s_session_path);
            }
        } else if (!strcmp(line, "reload")) {
            xSemaphoreTake(s_agent_mtx, portMAX_DELAY);
            hl_agent_set_config(agent, &cfg);
            xSemaphoreGive(s_agent_mtx);
            printf("[app] agent reloaded (history preserved: %s)\n", s_session_path);
        } else if (!strcmp(line, "reset")) {
            xSemaphoreTake(s_agent_mtx, portMAX_DELAY);
            hl_agent_reset(agent);
            xSemaphoreGive(s_agent_mtx);
            printf("[app] history wiped (%s)\n", s_session_path);
        } else if (!strcmp(line, "free")) {
            printf("free_heap=%lu min_free=%lu\n",
                   (unsigned long)heap_caps_get_free_size(MALLOC_CAP_8BIT),
                   (unsigned long)esp_get_minimum_free_heap_size());
        } else {
            xSemaphoreTake(s_agent_mtx, portMAX_DELAY);
            long t0 = (long)hl_platform_esp32()->time_ms();
            int r = hl_agent_chat_stream(agent, line, on_fragment, NULL, s_reply,
                                         sizeof s_reply);
            long dt = (long)hl_platform_esp32()->time_ms() - t0;
            xSemaphoreGive(s_agent_mtx);
            if (r == 0)
                printf("\n(%ld ms)\n", dt);
            else
                printf("\nerror: %s\n", s_reply[0] ? s_reply : "see log above");
        }
    }
}
