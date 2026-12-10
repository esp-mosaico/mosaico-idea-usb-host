// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

#include "app_types.h"

#ifdef __cplusplus
extern "C" {
#endif

#define USBH_DRIVE_PATH "/usb"

typedef struct {
    uint8_t state; /* app_drive_state_t */
    char name[24];
    uint32_t total_mb, free_mb;
    uint16_t gen;
} usbh_drive_info_t;

/* out is required. Safe before start. One FAT drive is mounted read/write
 * automatically; an unreadable filesystem is reported, never formatted. */
void usbh_drive_info(usbh_drive_info_t *out);
/* Application tasks only. Pair EVERY begin with end in the same task, even
 * when begin returns false. The recursive bracket prevents VFS teardown while
 * file calls run; it cannot prevent a physical unplug or transfer failure.
 * Keep it short. On false, only close handles still owned by the caller.
 * Prefer open/use/close in one bracket; never leave a bracket held while
 * waiting for another task or device event. */
bool usbh_drive_begin(void);
void usbh_drive_end(void);
/* Build an absolute path under USBH_DRIVE_PATH from a drive-relative path. */
static inline void usbh_drive_path(const char *rel, char *out, int cap)
{
    if (!out || cap <= 0) {
        return;
    }
    snprintf(out, (size_t)cap, USBH_DRIVE_PATH "/%s", rel ? rel : "");
}

#ifdef __cplusplus
}
#endif
