// SPDX-License-Identifier: Apache-2.0
// Non-blocking Wi-Fi station manager: joins the network picked on the board
// (SETTINGS > Wi-Fi) or inherits Vibe Mode's saved credentials read-only from
// sysmeta/shared, syncs the clock via SNTP, and advertises _esp-iris._tcp over
// mDNS when CONFIG_ESP_IRIS_TRANSPORT_TCP is enabled.
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"
#include "app_types.h"

#ifdef __cplusplus
extern "C" {
#endif

esp_err_t app_net_start(void);
/* A network joined on the board is saved in USB Host's NVS once its handshake
 * succeeds; a join that fails within 20 s goes back to the saved network.
 * Forgetting keeps USB Host offline until another network is joined. None of
 * these block. */
void app_net_scan(void);
int app_net_list(app_ap_t *out, int max);
void app_net_join(const char *ssid, const char *password);
void app_net_forget(void);
void app_net_cancel(void);
/* Local "HH:MM" once SNTP has set the clock, else "". */
void app_net_clock(char *out, int cap);
/* Wi-Fi page facts. */
void app_net_snapshot(app_snapshot_t *out);

#ifdef __cplusplus
}
#endif
