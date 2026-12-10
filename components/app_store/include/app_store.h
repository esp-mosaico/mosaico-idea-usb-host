// SPDX-License-Identifier: Apache-2.0
// USB Host's library on the board's NAND. The LittleFS volume at /nand belongs to
// Vibe Mode as well: USB Host mounts it without growing or formatting it and
// writes only under /nand/usb_host/.
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"
#include "app_types.h"

#ifdef __cplusplus
extern "C" {
#endif

#define APP_STORE_ROOT "/nand/usb_host"

esp_err_t app_store_mount(void);
bool app_store_ok(void);
/* Both 0 (unknown) until app_store_measure() has run. It walks every block of
 * every file with the volume locked (seconds once it fills up), so it runs once
 * at boot; whoever writes or deletes under /nand/usb_host reports it to
 * app_store_grew() (bytes, negative for freed). */
void app_store_info(uint32_t *total_kb, uint32_t *free_kb);
void app_store_measure(void);
void app_store_grew(int64_t bytes);
const char *app_store_dir(app_media_t kind);
/* Newest first. Returns the number written. Sizes and dates come from a cache
 * (the first listing of a folder stats every item). */
int app_store_list(app_media_t kind, app_file_t *out, int max, int offset);
int app_store_count(app_media_t kind);
uint16_t app_store_gen(void);
/* Whoever adds, rewrites or removes an item under /nand/usb_host names it here. */
void app_store_changed(app_media_t kind, const char *name);
/* Full path of an item. */
void app_store_path(app_media_t kind, const char *name, char *out, int cap);
/* Reserve the next free name ("P0007.jpg", "R0012.opus", "N0003.txt", "L0002").
 * Recording numbers span WAV, Opus/Ogg and MP3 files; listed names are kept as stored. */
bool app_store_new_name(app_media_t kind, char *out, int cap);
bool app_store_delete(app_media_t kind, const char *name);

#ifdef __cplusplus
}
#endif
