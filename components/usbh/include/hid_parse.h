// SPDX-License-Identifier: Apache-2.0
// Generic HID report-descriptor parser and report decoder (portable C, also
// built on the host). Handles Report IDs, composite interfaces (keyboard +
// mouse + media keys on one interface), 6KRO arrays and NKRO bitmaps,
// consumer controls, dials and gamepads.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define HID_MAX_FIELDS 96
#define HID_MAX_KEYS 16
#define HID_MAX_MEDIA 4

enum {
    HID_APP_KEYBOARD = 1 << 0,
    HID_APP_MOUSE = 1 << 1,
    HID_APP_GAMEPAD = 1 << 2,
    HID_APP_CONSUMER = 1 << 3,
    HID_APP_DIAL = 1 << 4,
    HID_APP_TOUCH = 1 << 5,
    HID_APP_SYSTEM = 1 << 6,
};

typedef struct {
    uint8_t report_id;
    uint8_t app;      /* HID_APP_* of its application collection (one bit) */
    uint8_t flags;    /* HF_* */
    uint8_t bit_size;
    uint8_t count;    /* > 1 only for arrays and bitmaps */
    uint16_t page;
    uint16_t usage;   /* variable: its usage; array, bitmap: first usage */
    uint16_t usage_max;
    uint16_t bit_pos; /* after the Report ID byte */
    int32_t lmin, lmax;
} hid_field_t;

/* HF_BITMAP: `count` 1-bit variables, usage..usage_max (NKRO keys, buttons) */
enum { HF_VARIABLE = 1, HF_RELATIVE = 2, HF_BITMAP = 4 };

typedef struct {
    hid_field_t f[HID_MAX_FIELDS];
    uint8_t n;
    bool has_ids;
    bool truncated;
    uint8_t apps; /* HID_APP_* found */
    /* keyboard LEDs (output report) */
    bool leds;
    uint8_t led_report_id;
    uint16_t led_bit_pos[3]; /* num, caps, scroll; 0xFFFF absent */
    uint16_t led_report_bits;
    uint8_t buttons; /* gamepad buttons declared */
} hid_desc_t;

enum { HS_KEYS = 1, HS_MOUSE = 2, HS_PAD = 4, HS_MEDIA = 8, HS_DIAL = 16 };
enum { HA_X = 0, HA_Y, HA_Z, HA_RX, HA_RY, HA_RZ, HA__COUNT };

typedef struct {
    /* keyboard */
    uint8_t mods;
    uint8_t nkeys;
    uint8_t keys[HID_MAX_KEYS];
    /* mouse (relative) */
    uint8_t mbuttons;
    int16_t dx, dy;
    int8_t wheel, pan;
    /* gamepad */
    uint32_t buttons; /* bit n-1 = Button n */
    int8_t axis[HA__COUNT];
    uint8_t axis_mask;
    uint8_t hat;      /* 0..7 clockwise from up, 8 centred */
    uint8_t slider[2];
    uint8_t nsliders;
    /* consumer */
    uint8_t nmedia;
    uint16_t media[HID_MAX_MEDIA];
    /* dial */
    int16_t dial;
    bool dial_button;
} hid_state_t;

/* Returns false when the descriptor has no usable input. */
bool hid_parse(const uint8_t *desc, size_t len, hid_desc_t *out);
/* Decodes one input report (with its Report ID byte when has_ids) into st.
 * Returns the HS_* sections the report carried; those are fully rewritten,
 * others keep their previous values. */
unsigned hid_decode(const hid_desc_t *d, const uint8_t *report, size_t len, hid_state_t *st);
/* Output report bytes (Report ID first when used) setting the keyboard LEDs.
 * Returns its length, 0 when the device has no LEDs. */
size_t hid_led_report(const hid_desc_t *d, uint8_t leds, uint8_t *out, size_t cap);
/* The character a key types on a US layout (0 none). */
uint32_t hid_key_char(uint8_t usage, uint8_t mods, bool caps);

#ifdef __cplusplus
}
#endif
