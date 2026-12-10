// SPDX-License-Identifier: Apache-2.0
// The chip's hardware JPEG codec and PPA, shared by screenshots, the camera
// picture and the photo viewer. Calls are serialized per engine; each blocks
// until its picture is done.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

esp_err_t app_jpeg_init(void);

/* Buffers the encoder can read (raw pictures) or write (JPEG): aligned PSRAM. */
void *app_jpeg_alloc(size_t size, bool output, size_t *allocated);

/* Little-endian RGB565, w x h, no padding. full_chroma keeps text edges clean
 * (4:4:4); otherwise 4:2:2. cap >= 1024; quality 1..100; size 0 on failure. */
esp_err_t app_jpeg_encode_rgb565(const uint16_t *px, int w, int h, int quality, bool full_chroma,
                                  uint8_t *out, size_t cap, size_t *size);

/* Decoder output buffer (cache-line aligned PSRAM). */
void *app_jpeg_alloc_decoded(size_t size, size_t *allocated);

/* Visible size of a baseline JPEG. */
esp_err_t app_jpeg_info(const uint8_t *jpg, size_t len, int *w, int *h);

/* Decodes to RGB565. The decoder pads 4:2:0/4:2:2 pictures to 16 px blocks:
 * *stride and *rows give the padded layout of out, *w and *h the picture. The
 * input may live anywhere (it is written back before DMA); out comes from
 * app_jpeg_alloc_decoded. */
esp_err_t app_jpeg_decode_rgb565(const uint8_t *jpg, size_t len, uint16_t *out, size_t cap, int *w, int *h,
                                  int *stride, int *rows);

/* PPA scale/crop/mirror of an RGB565 block: the src block (bx, by, bw, bh) of a
 * picture src_stride x src_rows is scaled by `scale` and written at (dx, dy) of
 * dst (dst_stride x dst_rows, dst_cap bytes, cache aligned). Scale steps are
 * 1/16; the scaled block must fit inside dst. */
esp_err_t app_ppa_fit(const uint16_t *src, int src_stride, int src_rows, int bx, int by, int bw, int bh,
                       uint16_t *dst, size_t dst_cap, int dst_stride, int dst_rows, int dx, int dy, float scale,
                       bool mirror);

#ifdef __cplusplus
}
#endif
