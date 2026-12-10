// SPDX-License-Identifier: Apache-2.0
// The audio engine: the board's ES8311 (speaker, microphone) and a USB Audio
// 1.0 headset, mixed at 48 kHz. Ogg Opus recorder on NAND, monitor, tuner,
// MP3/WAV/Ogg Opus playback from NAND or a drive, synth and UI tones.
#pragma once

#include "esp_err.h"
#include "app_ui.h"

#ifdef __cplusplus
extern "C" {
#endif

esp_err_t app_audio_start(void);
void app_audio_bind(app_platform_t *pf);
void app_audio_snapshot(app_snapshot_t *out);
/* Engine loop count and the step it is in, for remote diagnosis. */
void app_audio_debug(uint32_t *loops, const char **step);
/* Board self-test while the tuner runs: the strongest frequency (60-1200 Hz,
 * 2 Hz steps) in its newest input and that input's RMS (full scale 1). */
void app_audio_probe(float *peak_hz, float *rms);

/* Bounded read-only one-shot YIN evidence over the existing test RPC6.
 * Responses are JSON metadata or a self-describing YIN1 binary chunk (<=512B). */
int app_audio_yin_diag(const char *command, char *out, size_t cap);

/* Idle-engine, PM_REC basename-only WAV evidence over the same test RPC.
 * JSON info/errors or a self-describing WAV1 chunk (<=512B). */
int app_audio_wav_diag(const char *command, char *out, size_t cap);

/* Idle-engine PM_REC basename-only audio_info/audio_read evidence. Raw file
 * bytes, never decoded PCM. AUD1: magic, then LE u32 file_bytes, offset,
 * bytes, format_id (WAV=1, Ogg Opus=2, MP3=3), version=1, header_bytes=32,
 * reserved=0. At most 480 payload bytes / 512 response bytes. */
int app_audio_file_diag(const char *command, char *out, size_t cap);

/* Bounded AUI1 import over the existing Iris binary RPC. LE u32 op after
 * magic: begin(1) format_id,total,IEEE CRC32; append(2) token,offset,data<=480;
 * finish(3), status(4), abort(5): token (status accepts 0). Replies are JSON.
 * A pending response requires status before retrying. The IO worker owns the
 * copied request and all file work; an idle transaction expires after 30 s. */
int app_audio_import_diag(const uint8_t *request, size_t bytes, char *out, size_t cap);

#ifdef __cplusplus
}
#endif

