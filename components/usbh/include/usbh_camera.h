// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* MJPEG (jpeg == true) or packed YUY2. The descriptor itself is borrowed only
 * during the callback. Return false to release the frame immediately. Return
 * true to retain data/token, copy this descriptor, and return token exactly
 * once with usbh_cam_frame_return() when finished, including after unplug.
 * Retained frames stall the stream and defer stream teardown until returned. */
typedef struct {
    const uint8_t *data;
    size_t len;
    uint16_t w, h;
    bool jpeg;
    void *token;
} usbh_frame_t;
/* Runs in the UVC driver task. Do not block, write flash, or start/stop a
 * stream here. Hand retained frames to an application worker without waiting. */
typedef bool (*usbh_frame_cb_t)(const usbh_frame_t *frame, void *ctx);

typedef struct {
    bool present;
    uint8_t addr, streams, stream;
    uint16_t w, h;
    uint8_t fps;
    bool live, jpeg;
} usbh_cam_info_t;

/* out is required. A copied, nonblocking snapshot; safe before start. */
void usbh_cam_info(usbh_cam_info_t *out);
/* One application owner controls the single active stream. Blocks for USB
 * negotiation (open timeout 5 s); frames arrive asynchronously. index selects
 * a usable stream, falling back to the first if absent. Replaces the old
 * stream; ESP_ERR_INVALID_STATE can mean its retained frames/close are pending.
 * cb may be NULL to discard frames. ctx must outlive callbacks and stop. */
esp_err_t usbh_cam_start(int index, usbh_frame_cb_t cb, void *ctx);
/* Stops new frame delivery. Returns before retained frames/failed close are
 * fully released; the worker retries teardown. Return all loans even after
 * this call or disconnect. A callback already in progress can still finish. */
void usbh_cam_stop(void);
/* Application-task call; NULL is a no-op. Never return the same loan twice. */
void usbh_cam_frame_return(void *token);

#ifdef __cplusplus
}
#endif
