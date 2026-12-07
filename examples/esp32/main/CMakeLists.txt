idf_component_register(
    SRCS "main.c" "app_registry.c" "tools_builtin.c" "chan_http.c" "chan_mqtt.c"
    INCLUDE_DIRS "."
    REQUIRES hermes_core driver esp_wifi nvs_flash esp_event esp_netif spiffs esp_timer esp_http_server mqtt
)
