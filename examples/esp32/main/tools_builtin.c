#include "app.h"
#include "json.h"

#include <stdio.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_wifi.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "driver/gpio.h"
#include "driver/adc.h"
#include "driver/ledc.h"
#include "driver/i2c.h"

static jval_t *jnum(jval_t *v, const char *k)
{
    jval_t *x = hl_jobj_get(v, k);
    return (x && x->type == J_NUM) ? x : NULL;
}

int app_gpio_pin_usable(int p, int for_output, char *out, size_t cap)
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
    if (!app_gpio_pin_usable(p, 1, out, cap))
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
    if (!app_gpio_pin_usable(p, 0, out, cap))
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
    if (!app_gpio_pin_usable(p, 1, out, cap))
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

static int spiffs_path_ok(const char *path, char *out, size_t cap)
{
    if (strncmp(path, APP_SPIFFS_BASE "/", strlen(APP_SPIFFS_BASE "/")) != 0) {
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
static char s_file_buf[FILE_TOOL_CAP + 1];
static char s_file_arena[4096];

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

void tools_builtin_register(void)
{
    static const hl_tool_t builtin[] = {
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
    for (size_t i = 0; i < sizeof builtin / sizeof builtin[0]; i++)
        app_register_tool(&builtin[i]);
}
