#include "app.h"
#include "json.h"

#include <stdio.h>
#include <string.h>

#include "esp_wifi.h"
#include "esp_netif.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_http_server.h"

static httpd_handle_t s_httpd;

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
                 app_guard_mode() ? "ro" : "normal", app_patrol_sec(),
                 app_watch_pin(), chan_mqtt_connected() ? "true" : "false");
    hl_sb_json_str(&sb, app_last_patrol());
    hl_sb_puts(&sb, ",\"last_event\":");
    hl_sb_json_str(&sb, app_last_event());
    hl_sb_putc(&sb, '}');

    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, sb.buf, (ssize_t)sb.len);
}

static esp_err_t http_chat_handler(httpd_req_t *req)
{
    hl_agent_t *agent = app_agent();
    if (!agent)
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

    if (app_agent_lock(10000) != 0)
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "agent busy");
    size_t rcap = 0;
    char *reply = app_reply_buf(&rcap);
    int rc = hl_agent_chat_stream(agent, prompt, NULL, NULL, reply, rcap);
    static char resp_copy[1024];
    strlcpy(resp_copy,
            reply[0] ? reply : (rc == 0 ? "" : "agent error"),
            sizeof resp_copy);
    app_agent_unlock();

    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    if (rc != 0)
        httpd_resp_set_status(req, "500 Internal Server Error");
    return httpd_resp_sendstr(req, resp_copy);
}

static esp_err_t http_reset_handler(httpd_req_t *req)
{
    hl_agent_t *agent = app_agent();
    if (!agent)
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "no agent");
    if (app_agent_lock(5000) != 0)
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "agent busy");
    int rc = hl_agent_reset(agent);
    app_agent_unlock();
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, rc == 0 ? "{\"ok\":true}" : "{\"ok\":false}");
}

static int cmd_http(const char *args)
{
    (void)args;
    esp_netif_ip_info_t ip = { 0 };
    esp_netif_t *netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    if (netif && esp_netif_get_ip_info(netif, &ip) == ESP_OK && ip.ip.addr != 0)
        printf("[app] http://" IPSTR " (/status, /chat, /reset)\n", IP2STR(&ip.ip));
    else
        printf("[app] http server %s (no IP yet)\n", s_httpd ? "ready" : "off");
    return 0;
}

void chan_http_start(void)
{
    static const app_cmd_t c_http = {
        .name = "http", .usage = "http",
        .desc = "show LAN HTTP API endpoints", .fn = cmd_http
    };
    app_register_cmd(&c_http);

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
