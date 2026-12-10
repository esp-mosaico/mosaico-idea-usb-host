// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct app_audio_encoder app_audio_encoder_t;
typedef struct app_audio_decoder app_audio_decoder_t;

typedef struct {
    uint32_t rate;
    uint8_t channels;
    uint8_t bits;
    uint32_t duration_ms; // Zero when the duration is unknown.
} app_audio_info_t;

// All operations on a handle and its borrowed FILE must have one IO owner.
// These functions never fclose the FILE. Open failure leaves *out NULL.

// Record Ogg Opus: 16 kHz, mono PCM16, 24 kbps, 20 ms, complexity 0.
esp_err_t app_audio_encoder_open(FILE *file, app_audio_encoder_t **out);
esp_err_t app_audio_encoder_write(app_audio_encoder_t *encoder, const int16_t *pcm, size_t samples);
// Flush the partial final frame, finish Ogg EOS, and release the handle.
// The handle is released even when finalization fails.
esp_err_t app_audio_encoder_close(app_audio_encoder_t *encoder);

// Read from the start of a seekable MP3, PCM WAV, or Ogg Opus file.
// Open probes and retains the first PCM frame. Output is PCM16, 1-2 channels.
// Unsupported or changing stream parameters are rejected.
esp_err_t app_audio_decoder_open(FILE *file, const char *filename, app_audio_decoder_t **out,
                                 app_audio_info_t *info);
// byte_capacity must hold at least one complete interleaved PCM sample.
// ESP_OK with *got == 0 means EOF; failures never return partial PCM.
esp_err_t app_audio_decoder_read(app_audio_decoder_t *decoder, int16_t *pcm, size_t byte_capacity, size_t *got);
void app_audio_decoder_close(app_audio_decoder_t *decoder);

// Inspect WAV/Ogg Opus without decoding the file. MP3 duration may be unknown.
// Save and restore the FILE position on both success and failure.
esp_err_t app_audio_file_info(FILE *file, const char *filename, app_audio_info_t *info);

#ifdef __cplusplus
}
#endif
