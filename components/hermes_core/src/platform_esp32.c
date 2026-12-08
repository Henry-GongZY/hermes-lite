#include "hermes_lite.h"

#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <dirent.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_http_client.h"
#include "esp_timer.h"
#include "esp_crt_bundle.h"

/* ESP-IDF backend: esp_http_client (esp-tls with the built-in certificate
 * bundle, HTTP Keep-Alive, and RFC 5077 TLS session tickets) + VFS
 * filesystem (SPIFFS is mounted at /spiffs by the app). */

typedef struct {
    char *buf;
    size_t cap, len;
    int overflow;
} rx_t;

/* ---- SSE streaming (line-buffered dispatch off esp_http_client events) ---- */

#define STREAM_LINE_CAP 4096

typedef struct {
    char line[STREAM_LINE_CAP];
    size_t len;
    int status;
    int aborted;
    int overflow;
    hl_line_fn on_line;
    void *ud;
    char *errbuf;
    size_t errcap, errlen;
} esctx_t;

typedef struct {
    int is_stream;
    int got_data;
    rx_t *rx;
    esctx_t *es;
} req_ctx_t;

static void sctx_dispatch(esctx_t *s)
{
    s->line[s->len] = 0;
    if (s->len > 0 && s->line[s->len - 1] == '\r')
        s->line[s->len - 1] = 0;
    s->len = 0;
    if (strncmp(s->line, "data:", 5) != 0)
        return;
    const char *payload = s->line + 5;
    if (*payload == ' ')
        payload++;
    if (!*payload)
        return;
    if (s->on_line(s->ud, payload))
        s->aborted = 1;
}

static void sctx_feed(esctx_t *s, const char *data, int len)
{
    if (s->aborted || s->overflow)
        return;
    for (int i = 0; i < len; i++) {
        char ch = data[i];
        if (ch == '\n') {
            sctx_dispatch(s);
            if (s->aborted)
                return;
            continue;
        }
        if (s->len + 1 >= STREAM_LINE_CAP) {
            s->overflow = 1;
            return;
        }
        s->line[s->len++] = ch;
    }
}

static esp_err_t unified_evh(esp_http_client_event_t *evt)
{
    req_ctx_t *ctx = evt->user_data;
    if (!ctx)
        return ESP_OK;
    if (evt->event_id == HTTP_EVENT_ON_DATA && evt->data_len > 0) {
        ctx->got_data = 1;
        if (!ctx->is_stream) {
            rx_t *rx = ctx->rx;
            if (!rx)
                return ESP_OK;
            size_t n = (size_t)evt->data_len;
            size_t room = rx->cap > rx->len ? rx->cap - rx->len : 0;
            if (n > room) {
                n = room;
                rx->overflow = 1;
            }
            memcpy(rx->buf + rx->len, evt->data, n);
            rx->len += n;
        } else {
            esctx_t *s = ctx->es;
            if (!s)
                return ESP_OK;
            /* status line is always parsed before the first body byte */
            if (s->status == 0)
                s->status = esp_http_client_get_status_code(evt->client);
            if (s->status != 200) {
                if (s->errbuf && s->errcap > 0) {
                    size_t avail = s->errcap - 1 > s->errlen ? s->errcap - 1 - s->errlen : 0;
                    size_t n = (size_t)evt->data_len > avail ? avail : (size_t)evt->data_len;
                    if (n > 0) {
                        memcpy(s->errbuf + s->errlen, evt->data, n);
                        s->errlen += n;
                    }
                    s->errbuf[s->errlen] = 0;
                }
            } else {
                sctx_feed(s, evt->data, evt->data_len);
            }
        }
    }
    return ESP_OK;
}

/* Persistent client for LLM POST requests: keeps TCP/TLS socket alive across
 * turns and caches the TLS session ticket when the server closes idle sockets. */
static esp_http_client_handle_t s_client;
static char s_origin[160];

static void extract_origin(const char *url, char *out, size_t cap)
{
    if (!url || !cap) {
        if (cap)
            out[0] = 0;
        return;
    }
    const char *scheme_end = strstr(url, "://");
    const char *host = scheme_end ? scheme_end + 3 : url;
    const char *path = strchr(host, '/');
    size_t len = path ? (size_t)(path - url) : strlen(url);
    if (len >= cap)
        len = cap - 1;
    memcpy(out, url, len);
    out[len] = 0;
}

static esp_http_client_handle_t client_acquire(const char *url, int timeout_ms, int *reused)
{
    char origin[160];
    extract_origin(url, origin, sizeof origin);

    if (s_client && strcmp(s_origin, origin) != 0) {
        esp_http_client_cleanup(s_client);
        s_client = NULL;
        s_origin[0] = 0;
    }

    if (s_client) {
        if (esp_http_client_set_url(s_client, url) == ESP_OK &&
            esp_http_client_set_method(s_client, HTTP_METHOD_POST) == ESP_OK &&
            esp_http_client_set_timeout_ms(s_client, timeout_ms) == ESP_OK) {
            *reused = 1;
            return s_client;
        }
        esp_http_client_cleanup(s_client);
        s_client = NULL;
        s_origin[0] = 0;
    }

    esp_http_client_config_t hc = {
        .url = url,
        .method = HTTP_METHOD_POST,
        .event_handler = unified_evh,
        .timeout_ms = timeout_ms,
        .buffer_size = 2048,
        .buffer_size_tx = 1024,
        .keep_alive_enable = true,
        .keep_alive_idle = 10,
        .keep_alive_interval = 5,
        .keep_alive_count = 3,
#if CONFIG_ESP_TLS_CLIENT_SESSION_TICKETS
        .save_client_session = true,
#endif
#if CONFIG_HL_TLS_INSECURE
        .crt_bundle_attach = NULL,
        .skip_cert_common_name_check = true,
#else
        .crt_bundle_attach = esp_crt_bundle_attach,
#endif
    };
    s_client = esp_http_client_init(&hc);
    if (!s_client)
        return NULL;
    snprintf(s_origin, sizeof s_origin, "%s", origin);
    *reused = 0;
    return s_client;
}

static void client_prepare_post(esp_http_client_handle_t h, const char *auth_bearer,
                                const char *body, size_t body_len, int is_stream)
{
    esp_http_client_set_header(h, "Content-Type", "application/json");
    if (is_stream)
        esp_http_client_set_header(h, "Accept", "text/event-stream");
    else
        esp_http_client_delete_header(h, "Accept");
    if (auth_bearer && auth_bearer[0]) {
        char auth[512];
        snprintf(auth, sizeof auth, "Bearer %s", auth_bearer);
        esp_http_client_set_header(h, "Authorization", auth);
    } else {
        esp_http_client_delete_header(h, "Authorization");
    }
    esp_http_client_set_post_field(h, body, (int)body_len);
}

static int http_post(const char *url, const char *auth_bearer,
                     const char *body, size_t body_len,
                     char *resp, size_t resp_cap, size_t *resp_len)
{
    int reused = 0;
    esp_http_client_handle_t h = client_acquire(url, 90000, &reused);
    if (!h)
        return -1;

    rx_t rx = { resp, resp_cap, 0, 0 };
    req_ctx_t ctx = { .is_stream = 0, .got_data = 0, .rx = &rx, .es = NULL };
    client_prepare_post(h, auth_bearer, body, body_len, 0);
    esp_http_client_set_user_data(h, &ctx);

    esp_err_t err = esp_http_client_perform(h);
    if (err != ESP_OK && reused && !ctx.got_data) {
        /* Stale keep-alive socket: close socket and retry once (keeps session ticket). */
        esp_http_client_close(h);
        rx.len = 0;
        rx.overflow = 0;
        ctx.got_data = 0;
        err = esp_http_client_perform(h);
    }
    int status = esp_http_client_get_status_code(h);
    esp_http_client_set_user_data(h, NULL);
    if (err != ESP_OK || rx.overflow)
        esp_http_client_close(h);

    if (err != ESP_OK) {
        printf("[hl:E] http transport: %s\n", esp_err_to_name(err));
        return -1;
    }
    if (rx.overflow)
        return -2;
    *resp_len = rx.len;
    return status;
}

static int http_post_stream(const char *url, const char *auth_bearer,
                            const char *body, size_t body_len,
                            hl_line_fn on_line, void *ud,
                            char *errbuf, size_t errcap)
{
    esctx_t *s = calloc(1, sizeof *s);
    if (!s)
        return -1;
    s->on_line = on_line;
    s->ud = ud;
    s->errbuf = errbuf;
    s->errcap = errcap;
    if (errbuf && errcap > 0)
        errbuf[0] = 0;

    int reused = 0;
    esp_http_client_handle_t h = client_acquire(url, 120000, &reused);
    if (!h) {
        free(s);
        return -1;
    }

    req_ctx_t ctx = { .is_stream = 1, .got_data = 0, .rx = NULL, .es = s };
    client_prepare_post(h, auth_bearer, body, body_len, 1);
    esp_http_client_set_user_data(h, &ctx);

    esp_err_t err = esp_http_client_perform(h);
    if (err != ESP_OK && reused && !ctx.got_data && s->status == 0) {
        /* Stale keep-alive socket: close socket and retry once (keeps session ticket). */
        esp_http_client_close(h);
        s->len = 0;
        s->status = 0;
        s->aborted = 0;
        s->overflow = 0;
        s->errlen = 0;
        if (errbuf && errcap > 0)
            errbuf[0] = 0;
        ctx.got_data = 0;
        err = esp_http_client_perform(h);
    }
    int status = s->status ? s->status : esp_http_client_get_status_code(h);
    int overflow = s->overflow;
    int aborted = s->aborted;
    esp_http_client_set_user_data(h, NULL);
    if (err != ESP_OK || overflow || aborted)
        esp_http_client_close(h);
    free(s);

    if (overflow)
        return -2;
    if (aborted)
        return -3;
    if (err != ESP_OK && status == 0) {
        printf("[hl:E] http stream transport: %s\n", esp_err_to_name(err));
        return -1;
    }
    return status;
}

static int http_get(const char *url, const char *auth_bearer,
                    char *resp, size_t resp_cap, size_t *resp_len)
{
    rx_t rx = { resp, resp_cap, 0, 0 };
    req_ctx_t ctx = { .is_stream = 0, .got_data = 0, .rx = &rx, .es = NULL };
    esp_http_client_config_t hc = {
        .url = url,
        .method = HTTP_METHOD_GET,
        .event_handler = unified_evh,
        .user_data = &ctx,
        .timeout_ms = 60000,
        .buffer_size = 2048,
#if CONFIG_HL_TLS_INSECURE
        .crt_bundle_attach = NULL,
        .skip_cert_common_name_check = true,
#else
        .crt_bundle_attach = esp_crt_bundle_attach,
#endif
    };
    esp_http_client_handle_t h = esp_http_client_init(&hc);
    if (!h)
        return -1;
    if (auth_bearer && auth_bearer[0]) {
        char auth[512];
        snprintf(auth, sizeof auth, "Bearer %s", auth_bearer);
        esp_http_client_set_header(h, "Authorization", auth);
    }

    esp_err_t err = esp_http_client_perform(h);
    int status = esp_http_client_get_status_code(h);
    esp_http_client_cleanup(h);

    if (rx.overflow)
        return -2;
    if (err != ESP_OK && status == 0) {
        printf("[hl:E] http get transport: %s\n", esp_err_to_name(err));
        return -1;
    }
    *resp_len = rx.len;
    return status;
}

static int fs_read(const char *path, char *buf, size_t cap, size_t *len)
{
    FILE *f = fopen(path, "rb");
    if (!f)
        return -1;
    *len = fread(buf, 1, cap, f);
    fclose(f);
    return 0;
}

static int fs_write(const char *path, const char *data, size_t len)
{
    FILE *f = fopen(path, "wb");
    if (!f)
        return -1;
    size_t n = fwrite(data, 1, len, f);
    fclose(f);
    return n == len ? 0 : -1;
}

static int fs_append(const char *path, const char *data, size_t len)
{
    FILE *f = fopen(path, "ab");
    if (!f)
        return -1;
    size_t n = fwrite(data, 1, len, f);
    fclose(f);
    return n == len ? 0 : -1;
}

typedef struct {
    int (*cb)(void *, const char *);
    void *ud;
} list_t;

static int fs_list(const char *dir, int (*cb)(void *, const char *), void *ud)
{
    DIR *d = opendir(dir);
    if (!d)
        return -1;
    struct dirent *e;
    while ((e = readdir(d)))
        if (cb(ud, e->d_name))
            break;
    closedir(d);
    return 0;
}

static void delay_ms(unsigned long ms)
{
    vTaskDelay(pdMS_TO_TICKS(ms));
}

static unsigned long time_ms(void)
{
    return (unsigned long)(esp_timer_get_time() / 1000LL);
}

static void log_fn(int level, const char *msg)
{
    printf("[hl:%c] %s\n", level == HL_LOG_ERROR ? 'E' : level == HL_LOG_DEBUG ? 'D' : 'I',
           msg);
}

static const hl_platform_t g_platform = {
    .http_post = http_post,
    .http_post_stream = http_post_stream,
    .fs_read = fs_read,
    .fs_write = fs_write,
    .fs_append = fs_append,
    .fs_list = fs_list,
    .time_ms = time_ms,
    .delay_ms = delay_ms,
    .http_get = http_get,
    .log = log_fn,
};

const hl_platform_t *hl_platform_esp32(void)
{
    return &g_platform;
}
