// SPDX-License-Identifier: Apache-2.0
// The USB Host UI on the GSP canvas: binds app_ui to the USB host and the board
// services, feeds it touch, the AI key and USB input, and renders it.
#pragma once

#include <stdint.h>

#include "esp_err.h"
#include "esp_gsp.h"

esp_err_t app_gsp_start(esp_gsp_handle_t ui);
/* Records the free heap after a boot step; the state RPC lists the steps. */
void app_gsp_boot_mark(const char *step);
/* Copies the frame the panel shows (480 x 480 RGB565) on the render task. */
esp_err_t app_gsp_snapshot(uint16_t *dst, uint32_t timeout_ms);
