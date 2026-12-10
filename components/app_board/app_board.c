// SPDX-License-Identifier: Apache-2.0
#include "app_board.h"

#include <stdio.h>
#include <string.h>

#include "bsp/battery.h"
#include "bsp/esp_mosaico.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "mosaico_shared.h"
#include "nvs.h"
#include "nvs_flash.h"

static const char *TAG = "app_board";

#define NVS_NS "usb_host"
#define HAPTIC_MS 10
#define BATTERY_EVERY_US (5 * 1000 * 1000)

static struct {
    esp_timer_handle_t motor_off;
    SemaphoreHandle_t motor_lock;
    int64_t motor_until_us;
    bool motor_ok, haptics_on, battery_ok;
    uint8_t brightness;
    app_lang_t lang;
    app_board_key_cb_t ai_cb, boot_cb;
    void *key_ctx;
    int64_t battery_at;
    uint8_t soc;
    bool charging;
    int16_t current;
} s = {.soc = 0xFF};

static void motor_off(void *arg)
{
    (void)arg;
    if (!s.motor_lock || xSemaphoreTake(s.motor_lock, portMAX_DELAY) != pdTRUE) {
        return;
    }
    if (s.motor_until_us && esp_timer_get_time() >= s.motor_until_us) {
        s.motor_until_us = 0;
        bsp_motor_set(false);
    }
    xSemaphoreGive(s.motor_lock);
}

void app_board_haptic(void)
{
    if (!s.motor_ok || !s.haptics_on || !s.motor_lock) {
        return;
    }
    xSemaphoreTake(s.motor_lock, portMAX_DELAY);
    esp_timer_stop(s.motor_off);
    s.motor_until_us = esp_timer_get_time() + HAPTIC_MS * 1000LL;
    bsp_motor_set(true);
    esp_timer_start_once(s.motor_off, HAPTIC_MS * 1000ULL);
    xSemaphoreGive(s.motor_lock);
}

void app_board_motor(uint8_t strength, uint16_t ms)
{
    if (!s.motor_ok || !s.motor_lock) {
        return;
    }
    xSemaphoreTake(s.motor_lock, portMAX_DELAY);
    esp_timer_stop(s.motor_off);
    if (!strength || !ms) {
        s.motor_until_us = 0;
        bsp_motor_set(false);
        xSemaphoreGive(s.motor_lock);
        return;
    }
    /* bsp_motor_set_strength() sets the PWM duty directly; calling bsp_motor_set(true)
     * afterwards would overwrite the duty back to 100%. */
    s.motor_until_us = esp_timer_get_time() + (int64_t)ms * 1000LL;
    bsp_motor_set_strength((uint8_t)((strength * 100U + 254U) / 255U));
    esp_timer_start_once(s.motor_off, (uint64_t)ms * 1000ULL);
    xSemaphoreGive(s.motor_lock);
}

static uint8_t app_board_get_u8(const char *key, uint8_t fallback)
{
    nvs_handle_t h;
    uint8_t v = fallback;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        if (nvs_get_u8(h, key, &v) != ESP_OK) {
            v = fallback;
        }
        nvs_close(h);
    }
    return v;
}

static void app_board_put_u8(const char *key, uint8_t v)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
        uint8_t old;
        if (nvs_get_u8(h, key, &old) != ESP_OK || old != v) {
            nvs_set_u8(h, key, v);
            nvs_commit(h);
        }
        nvs_close(h);
    }
}

void app_board_set_brightness(uint8_t percent)
{
    if (percent > 100) {
        percent = 100;
    }
    if (bsp_display_brightness_set(percent) == ESP_OK) {
        s.brightness = percent;
        app_board_put_u8("bright", percent);
    }
}

uint8_t app_board_brightness(void)
{
    return s.brightness;
}

app_lang_t app_board_lang(void)
{
    return s.lang;
}

void app_board_save_lang(app_lang_t lang)
{
    s.lang = lang;
    app_board_put_u8("lang", (uint8_t)lang);
}

void app_board_device_name(char *out, size_t cap)
{
    uint8_t mac[6] = {0};
    esp_read_mac(mac, ESP_MAC_BASE);
    snprintf(out, cap, "USBH-%02X%02X", mac[4], mac[5]);
}

void app_board_battery(uint8_t *percent, bool *charging, int16_t *current_ma)
{
    int64_t now = esp_timer_get_time();
    if (s.battery_ok && (s.battery_at == 0 || now - s.battery_at > BATTERY_EVERY_US)) {
        s.battery_at = now;
        bsp_battery_status_t st;
        if (bsp_battery_read(&st) == ESP_OK) {
            s.soc = st.state_of_charge > 100 ? 100 : st.state_of_charge;
            s.current = st.current_ma;
            s.charging = st.current_ma > 20;
        }
    }
    if (percent) {
        *percent = s.soc;
    }
    if (charging) {
        *charging = s.charging;
    }
    if (current_ma) {
        *current_ma = s.current;
    }
}

static void ai_click(void *button, void *ctx)
{
    (void)button;
    (void)ctx;
    if (s.ai_cb) {
        s.ai_cb(s.key_ctx);
    }
}

static void boot_click(void *button, void *ctx)
{
    (void)button;
    (void)ctx;
    if (s.boot_cb) {
        s.boot_cb(s.key_ctx);
    }
}

/* The BSP's button set has the AI key only; Boot (GPIO61, left of the USB-C
 * port) is a strapping pin that is free once the app runs. */
static void boot_key_init(void)
{
    const button_config_t cfg = {0};
    const button_gpio_config_t gpio = {
        .gpio_num = BSP_BUTTON_BOOT_GPIO, .active_level = BSP_BUTTON_ACTIVE_LEVEL, .enable_power_save = true};
    button_handle_t b = NULL;
    esp_err_t err = iot_button_new_gpio_device(&cfg, &gpio, &b);
    if (err == ESP_OK) {
        err = iot_button_register_cb(b, BUTTON_SINGLE_CLICK, NULL, boot_click, NULL);
        if (err != ESP_OK) {
            iot_button_delete(b);
        }
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Boot key unavailable (%s)", esp_err_to_name(err));
    }
}

/* Vibe Mode keeps system preferences in sysmeta/vibe_prefs (u32: lang 1=en/2=zh,
 * haptics 0/1, brightness 20..100). Read-only; never erase sysmeta on error.
 * Legacy shared/ string keys remain a fallback when vibe_prefs has no entry. */
static void read_vibe_defaults(app_lang_t *lang, bool *haptics, uint8_t *brightness)
{
    *lang = APP_LANG_ZH;
    *haptics = true;
    *brightness = 70;
    bool got_lang = false, got_haptics = false;

    if (nvs_flash_init_partition("sysmeta") == ESP_OK) {
        nvs_handle_t h;
        if (nvs_open_from_partition("sysmeta", "vibe_prefs", NVS_READONLY, &h) == ESP_OK) {
            uint32_t u = 0;
            if (nvs_get_u32(h, "lang", &u) == ESP_OK && (u == 1 || u == 2)) {
                *lang = u == 1 ? APP_LANG_EN : APP_LANG_ZH;
                got_lang = true;
            }
            if (nvs_get_u32(h, "haptics", &u) == ESP_OK) {
                *haptics = u != 0;
                got_haptics = true;
            }
            if (nvs_get_u32(h, "brightness", &u) == ESP_OK && u >= 20 && u <= 100) {
                *brightness = (uint8_t)u;
            }
            nvs_close(h);
        }
    }

    char v[16];
    if (!got_lang && mosaico_shared_get("system_language", v, sizeof(v)) == ESP_OK) {
        *lang = strncmp(v, "en", 2) == 0 ? APP_LANG_EN : APP_LANG_ZH;
    }
    if (!got_haptics && mosaico_shared_get("haptics", v, sizeof(v)) == ESP_OK) {
        *haptics = v[0] != '0';
    }
}

esp_err_t app_board_init(app_board_key_cb_t ai_short_press, app_board_key_cb_t boot_press, void *ctx)
{
    s.ai_cb = ai_short_press;
    s.boot_cb = boot_press;
    s.key_ctx = ctx;

    app_lang_t vibe_lang;
    uint8_t vibe_bright;
    read_vibe_defaults(&vibe_lang, &s.haptics_on, &vibe_bright);
    uint8_t v = app_board_get_u8("lang", 0xFF);
    s.lang = v <= APP_LANG_ZH ? (app_lang_t)v : vibe_lang;
    uint8_t b = app_board_get_u8("bright", 0xFF);
    s.brightness = (b >= 10 && b <= 100) ? b : vibe_bright;
    bsp_display_brightness_set(s.brightness);

    s.motor_lock = xSemaphoreCreateMutex();
    s.motor_ok = s.motor_lock != NULL && bsp_motor_init() == ESP_OK;
    if (s.motor_ok) {
        const esp_timer_create_args_t args = {.callback = motor_off, .name = "haptic"};
        s.motor_ok = esp_timer_create(&args, &s.motor_off) == ESP_OK;
    }
    s.battery_ok = bsp_battery_init() == ESP_OK;

    /* AI key: a short press is "back" (Vibe Mode rule). Holding it at power-on
     * still enters Vibe Mode; the bootloader reads it before this runs. */
    button_handle_t buttons[BSP_BUTTON_NUM] = {0};
    int count = 0;
    esp_err_t err = bsp_iot_button_create(buttons, &count, BSP_BUTTON_NUM);
    if (err == ESP_OK && count > BSP_BUTTON_AI && buttons[BSP_BUTTON_AI]) {
        iot_button_register_cb(buttons[BSP_BUTTON_AI], BUTTON_SINGLE_CLICK, NULL, ai_click, NULL);
    } else {
        ESP_LOGW(TAG, "AI key unavailable (%s)", esp_err_to_name(err));
    }
    boot_key_init();
    ESP_LOGI(TAG, "lang=%s brightness=%u haptics=%d motor=%d battery=%d", s.lang == APP_LANG_ZH ? "zh" : "en",
             (unsigned)s.brightness, s.haptics_on, s.motor_ok, s.battery_ok);
    return ESP_OK;
}
