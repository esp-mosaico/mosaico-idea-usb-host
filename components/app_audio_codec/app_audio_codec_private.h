// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "app_audio_codec.h"

typedef enum { PAC_WAV, PAC_MP3, PAC_OPUS } pac_format_t;

typedef struct {
    app_audio_info_t info;
    pac_format_t format;
    long file_size;
    long data_offset;
    uint32_t data_bytes;
    uint32_t serial;
    uint16_t pre_skip;
    int16_t gain_q8;
    bool end_known;
    uint64_t pcm_samples;
} pac_probe_t;

// Internal probe does not preserve the FILE position.
esp_err_t pac_probe(FILE *file, const char *filename, pac_probe_t *probe);
void *pac_alloc(size_t bytes);
uint32_t pac_ogg_crc_update(uint32_t crc, const uint8_t *p, size_t bytes);
uint32_t pac_ogg_crc(const uint8_t *page, size_t bytes);

static inline uint16_t pac_le16(const uint8_t *p)
{
    return (uint16_t)p[0] | (uint16_t)((uint16_t)p[1] << 8);
}

static inline uint32_t pac_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline uint64_t pac_le64(const uint8_t *p)
{
    return pac_le32(p) | ((uint64_t)pac_le32(p + 4) << 32);
}

static inline void pac_put_le32(uint8_t *p, uint32_t value)
{
    for (int i = 0; i < 4; i++) {
        p[i] = (uint8_t)(value >> (8 * i));
    }
}

static inline void pac_put_le64(uint8_t *p, uint64_t value)
{
    pac_put_le32(p, (uint32_t)value);
    pac_put_le32(p + 4, (uint32_t)(value >> 32));
}
