#include "app.h"

#include <stdio.h>
#include <string.h>

#include "esp_event.h"
#include "mqtt_client.h"

static esp_mqtt_client_handle_t s_mqtt;
static int s_mqtt_connected;
static char s_mqtt_uri[160];
static char s_mqtt_prefix[64] = "hermes-lite";

int chan_mqtt_connected(void)
{
    return s_mqtt_connected;
}

void chan_mqtt_publish(const char *suffix, const char *payload)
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
    } else if (event_id == MQTT_EVENT_DATA && e->data_len > 0) {
        char buf[256];
        int n = e->data_len < (int)sizeof(buf) - 1 ? e->data_len
                                                   : (int)sizeof(buf) - 1;
        memcpy(buf, e->data, (size_t)n);
        buf[n] = 0;
        app_emit_event(EVT_MQTT_MSG, 0, 0, buf);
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

static int cmd_mqtt(const char *args)
{
    if (!args || !args[0]) {
        printf("[app] mqtt uri='%s' prefix='%s' connected=%d\n",
               s_mqtt_uri[0] ? s_mqtt_uri : "(off)", s_mqtt_prefix,
               s_mqtt_connected);
        return 0;
    }
    if (!strcmp(args, "off")) {
        s_mqtt_uri[0] = 0;
        app_cfg_save_str("mqtt_uri", "");
        mqtt_stop();
        printf("[app] mqtt disabled\n");
        return 0;
    }
    char copy[240];
    strlcpy(copy, args, sizeof copy);
    char *sp = strchr(copy, ' ');
    if (sp) {
        *sp++ = 0;
        while (*sp == ' ')
            sp++;
        if (*sp) {
            strlcpy(s_mqtt_prefix, sp, sizeof s_mqtt_prefix);
            app_cfg_save_str("mqtt_pfx", s_mqtt_prefix);
        }
    }
    strlcpy(s_mqtt_uri, copy, sizeof s_mqtt_uri);
    app_cfg_save_str("mqtt_uri", s_mqtt_uri);
    mqtt_start_cfg();
    printf("[app] mqtt connecting: %s (prefix=%s)\n", s_mqtt_uri, s_mqtt_prefix);
    return 0;
}

void chan_mqtt_init(void)
{
    app_cfg_load_str("mqtt_uri", s_mqtt_uri, sizeof s_mqtt_uri);
    app_cfg_load_str("mqtt_pfx", s_mqtt_prefix, sizeof s_mqtt_prefix);
    if (s_mqtt_uri[0])
        mqtt_start_cfg();

    static const app_cmd_t c_mqtt = {
        .name = "mqtt", .usage = "mqtt [uri|off [prefix]]",
        .desc = "configure MQTT remote channel (NVS)", .fn = cmd_mqtt
    };
    app_register_cmd(&c_mqtt);
}
