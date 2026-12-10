// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "esp_err.h"
#include "app_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Runs in USB class/monitor tasks, possibly concurrently and before start()
 * returns. ev is borrowed until this callback returns: copy it to a queue
 * without waiting. Do not block, write flash, or call USB control APIs here. */
typedef void (*usbh_input_cb_t)(const app_input_t *ev, void *ctx);

typedef struct {
    usbh_input_cb_t on_input;
    void *ctx;
} usbh_config_t;

/* Call from one application task after board VBUS/power preparation. The
 * component installs the USB host library, which owns PHY setup.
 * cfg is required and copied; ctx must remain valid for the host's lifetime.
 * Installation blocks; device enumeration and input delivery are asynchronous.
 * The host is a boot-lifetime singleton, with no whole-host stop or rollback.
 * After USB installation, a startup failure requires reset before retry;
 * repeated startup returns ESP_ERR_INVALID_STATE. Use feature APIs only after
 * ESP_OK. A failure may leave already installed class tasks running. */
esp_err_t usbh_start(const usbh_config_t *cfg);

/* out is required. Updates only bus, ndev, dev[0..ndev), dev_gen and
 * overcurrent; other application snapshot fields remain unchanged. Safe before
 * start (PB_OFF, no devices). Device addresses are valid only while attached. */
void usbh_snapshot(app_snapshot_t *out);
const char *usbh_bus_name(app_bus_t bus);

#ifdef __cplusplus
}
#endif
