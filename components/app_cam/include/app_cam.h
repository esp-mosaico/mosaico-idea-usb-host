// SPDX-License-Identifier: Apache-2.0
// The USB camera: frames from usbh decoded (hardware JPEG, or YUY2 in
// software) and scaled by the PPA to the box the UI shows; photos and
// time-lapse frames go to the NAND library.
#pragma once

#include "esp_err.h"
#include "app_ui.h"

#ifdef __cplusplus
extern "C" {
#endif

/* After app_store_mount() and app_pics_start(). */
esp_err_t app_cam_start(void);
void app_cam_bind(app_platform_t *pf);
void app_cam_snapshot(app_snapshot_t *out);
/* Read-only counters for actual received/decoded frames and completed writes. */
int app_cam_diagnostics(char *out, size_t capacity);

#ifdef __cplusplus
}
#endif
