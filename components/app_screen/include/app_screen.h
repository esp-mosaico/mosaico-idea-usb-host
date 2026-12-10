// SPDX-License-Identifier: Apache-2.0
// ESP-Iris hardware-JPEG screenshot backend. Decoupled from the UI/render layer
// via a caller-supplied RGB565 frame-capture callback so any ESP-Mosaico app
// (GSP, LVGL, or direct framebuffer) can reuse it verbatim.
#pragma once

#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef esp_err_t (*app_screen_capture_fn_t)(uint16_t *dst_rgb565, uint32_t timeout_ms, void *ctx);

typedef struct {
    uint16_t width;            /* Frame width in pixels; 0 defaults to 480. */
    uint16_t height;           /* Frame height in pixels; 0 defaults to 480. */
    uint8_t default_quality;   /* 1..100; 0 defaults to 92. */
    app_screen_capture_fn_t capture;
    void *ctx;
} app_screen_config_t;

esp_err_t app_screen_start(const app_screen_config_t *cfg);

#ifdef __cplusplus
}
#endif
