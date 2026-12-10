// SPDX-License-Identifier: Apache-2.0
// The library on the board's NAND (photos, recordings, notes, time-lapses)
// and the USB drive (browsing, text, copying the library across).
#pragma once

#include <stddef.h>
#include "esp_err.h"
#include "app_ui.h"

#ifdef __cplusplus
extern "C" {
#endif

/* After app_store_mount(); starts the background task (free space, copy). */
esp_err_t app_lib_start(void);
void app_lib_bind(app_platform_t *pf);
/* NAND library, drive and copy fields. */
void app_lib_snapshot(app_snapshot_t *out);
/* Existing diagnostic RPC: "drive_probe 8192|32768" queues one idle-audio,
 * exclusive-create/write/fsync/reopen/verify/unlink operation on the library
 * worker. "drive_hash RELATIVE_PATH" reads at most 2 MiB without mutation.
 * "drive_probe" polls either result as JSON. A collision is never changed or
 * removed. Timings cover worker I/O, not queue delay; cleanup failure is explicit. */
int app_lib_drive_probe(const char *command, char *out, size_t cap);

#ifdef __cplusplus
}
#endif
