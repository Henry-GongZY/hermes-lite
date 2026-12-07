#ifndef HL_ESP32_APP_H
#define HL_ESP32_APP_H

#include <stddef.h>
#include "hermes_lite.h"

#define APP_SPIFFS_BASE "/spiffs"
#define APP_SESSIONS_DIR APP_SPIFFS_BASE "/sessions"
#define APP_SKILLS_DIR APP_SPIFFS_BASE "/skills"
#define APP_DEFAULT_SESSION "default"

#define APP_MAX_TOOLS 24
#define APP_MAX_CMDS 24

typedef int (*app_cmd_fn)(const char *args);

typedef struct {
    const char *name;
    const char *usage;
    const char *desc;
    app_cmd_fn fn;
} app_cmd_t;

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

/* ---- Tool & Command Registry ---- */
int app_register_tool(const hl_tool_t *tool);
const hl_tool_t *app_tools(size_t *count);
int app_tool_risk(const char *name);

int app_register_cmd(const app_cmd_t *cmd);
int app_dispatch_cmd(char *line); /* returns 1 if handled, 0 if chat input */
void app_print_help(void);

/* ---- Shared Agent State & Concurrency ---- */
void app_registry_init(void);
void app_worker_start(hl_agent_t *agent, hl_config_t *cfg);
hl_agent_t *app_agent(void);
hl_config_t *app_config(void);
int app_agent_lock(unsigned long timeout_ms);
void app_agent_unlock(void);
char *app_reply_buf(size_t *cap);
const hl_platform_t *app_platform(void);

/* ---- Event Bus (thread/ISR-safe) ---- */
int app_emit_event(hl_evt_type_t type, int pin, int level, const char *prompt);
void app_emit_event_from_isr(hl_evt_type_t type, int pin, int level);

/* ---- NVS & Runtime Controls ---- */
int app_cfg_save_str(const char *key, const char *val);
int app_cfg_load_str(const char *key, char *buf, size_t cap);
int app_wifi_connected(void);

int app_log_level(void);
void app_set_log_level(int level);

int app_guard_mode(void);
void app_set_guard_mode(int ro);
int app_guard_on_tool_start(void *ud, const char *name, const char *args_json);

int app_patrol_sec(void);
const char *app_patrol_prompt(void);
const char *app_last_patrol(void);
const char *app_last_event(void);
void app_set_patrol(int sec, const char *prompt);

int app_watch_pin(void);
const char *app_watch_prompt(void);
int app_configure_watch_gpio(int pin, char *err, size_t err_cap);
void app_set_watch_prompt(const char *prompt);

/* ---- Hardware Safety Helper ---- */
int app_gpio_pin_usable(int p, int for_output, char *out, size_t cap);

/* ---- Built-in Modules ---- */
void tools_builtin_register(void);
void chan_http_start(void);
void chan_mqtt_init(void);
void chan_mqtt_publish(const char *suffix, const char *payload);
int chan_mqtt_connected(void);

#endif
