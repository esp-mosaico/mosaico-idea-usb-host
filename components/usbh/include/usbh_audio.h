// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    bool mic, spk;
    uint8_t addr;
    uint32_t mic_rate, spk_rate; /* opened rate; 0 when closed */
    uint8_t mic_ch, spk_ch;     /* opened channels; 0 when closed */
    bool spk_volume;
} usbh_audio_info_t;

/* out is required. Nonblocking copied snapshot, safe before start. addr is
 * the speaker address when present, otherwise the microphone address. */
void usbh_audio_info(usbh_audio_info_t *out);

/* UAC1 only. Use one application owner per direction for open/I/O/close;
 * microphone and speaker can run concurrently. Calls are for tasks, not ISRs
 * or USB callbacks. Open/close/control and internal locking may block.
 * Open restarts an existing stream. It tries rate, then 48000/44100/32000/
 * 24000/16000/8000 Hz, preferring 16-bit wire formats. Wider formats are
 * converted; there is no resampling. Optional outputs are zero on failure. */
esp_err_t usbh_spk_open(uint32_t rate, uint32_t *rate_out, uint8_t *ch_out);
/* Signed 16-bit interleaved PCM at the opened rate/channels. pcm is required;
 * bytes must contain whole nonempty frames. Data is copied before return;
 * ESP_OK means queued, with device playback asynchronous. On error a prefix
 * may already be queued. timeout_ms applies per ring-buffer write, including
 * each wide-format conversion chunk, and excludes mutex/control waits. */
esp_err_t usbh_spk_write(const int16_t *pcm, size_t bytes, uint32_t timeout_ms);
/* 0..100 percent; unsupported controls are ignored. */
void usbh_spk_volume(uint8_t vol, bool muted);
/* Repeated close is safe; leaves the class interface available until unplug. */
void usbh_spk_close(void);

esp_err_t usbh_mic_open(uint32_t rate, uint32_t *rate_out, uint8_t *ch_out);
/* pcm and got are required; cap is a nonzero whole-frame byte capacity.
 * Copies up to cap bytes of signed 16-bit interleaved PCM; *got is zero on
 * entry and can remain zero on timeout/error. A wide-format read is bounded
 * by internal conversion space. timeout_ms covers the ring-buffer wait only.
 * After unplug I/O can fail; close remains safe and open must await a device. */
esp_err_t usbh_mic_read(int16_t *pcm, size_t cap, size_t *got, uint32_t timeout_ms);
void usbh_mic_close(void);

#ifdef __cplusplus
}
#endif
