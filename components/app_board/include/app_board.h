// SPDX-License-Identifier: Apache-2.0
// Board services: settings in NVS ("usb_host"), haptics, brightness, language,
// the AI and Boot keys, and the battery gauge.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"
#include "app_types.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef void (*app_board_key_cb_t)(void *ctx);

esp_err_t app_board_init(app_board_key_cb_t ai_short_press, app_board_key_cb_t boot_press, void *ctx);
void app_board_haptic(void);
/* The board's vibration motor at a strength (0..255) for ms. */
void app_board_motor(uint8_t strength, uint16_t ms);
void app_board_set_brightness(uint8_t percent);
uint8_t app_board_brightness(void);
app_lang_t app_board_lang(void);
void app_board_save_lang(app_lang_t lang);
void app_board_device_name(char *out, size_t cap);
/* Battery percent (0xFF unknown), charging, and the current in mA
 * (negative while discharging). */
void app_board_battery(uint8_t *percent, bool *charging, int16_t *current_ma);

#ifdef __cplusplus
}
#endif
