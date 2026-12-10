// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Application-task outputs for HID/XInput devices. Input events are configured
 * through usbh_core.h. Requests are asynchronous and delivery is best effort:
 * disconnect can race a request. No driver buffer is borrowed from the caller. */
/* Rumble strength 0..255 for ms. false: no supported motor, or queue full. */
bool usbh_rumble(uint8_t addr, uint8_t strength, uint16_t ms);
/* Standard HID LED bitmap (bit 0 Num Lock, bit 1 Caps Lock, bit 2 Scroll Lock). */
void usbh_kbd_leds(uint8_t addr, uint8_t leds);

#ifdef __cplusplus
}
#endif
