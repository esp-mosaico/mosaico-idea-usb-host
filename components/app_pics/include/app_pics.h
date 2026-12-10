// SPDX-License-Identifier: Apache-2.0
// Pictures from files (NAND photos, time-lapse frames, drive JPEGs), decoded
// by the hardware JPEG engine on a worker and kept fitted to the size the UI
// asked for. The render task never waits for a file.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"
#include "app_gfx.h"

#ifdef __cplusplus
extern "C" {
#endif

esp_err_t app_pics_start(void);
/* Paints the picture at path fitted into r: small boxes are filled (centre
 * crop), large ones letterboxed. Until it is decoded a placeholder is painted
 * and app_pics_gen() changes once it is ready. False: unreadable. */
bool app_pics_paint(const char *path, pg_t *g, prect_t r);
void app_pics_forget(const char *path);
uint16_t app_pics_gen(void);

/* Scales an RGB565 picture (w x h inside a stride x rows buffer) into dst
 * (dw x dh, cache-aligned, cap bytes): cover fills dst cropping the picture,
 * otherwise it is letterboxed on black. Shared with the camera. */
esp_err_t app_pics_fit(const uint16_t *src, int stride, int rows, int w, int h, uint16_t *dst, size_t cap, int dw,
                        int dh, bool cover, bool mirror);

#ifdef __cplusplus
}
#endif
