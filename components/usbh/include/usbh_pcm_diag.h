// SPDX-License-Identifier: Apache-2.0
// Project-private bounded diagnostics; no USB class or wire API changes.
#pragma once
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif
typedef struct { uint32_t seq, ticket; } usbh_txpcm_token_t;
uint32_t usbh_txpcm_new_epoch(void);
void usbh_txpcm_stream_end(const void *owner, uint32_t epoch);
usbh_txpcm_token_t usbh_txpcm_before_submit(const void *owner, uint32_t epoch, const void *transfer,
    uint32_t rate, uint16_t format, uint8_t bits, uint8_t channels, uint8_t subframe,
    uint8_t address, uint8_t interface_number);
void usbh_txpcm_submit_result(usbh_txpcm_token_t token, int result);
void usbh_txpcm_complete(const void *owner, uint32_t epoch, const void *transfer);
int usbh_txpcm_command(const char *command, char *out, size_t cap);

#ifdef __cplusplus
}
#endif
