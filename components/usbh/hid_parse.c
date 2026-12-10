// SPDX-License-Identifier: Apache-2.0
#include "hid_parse.h"

#include <string.h>

#define PAGE_DESKTOP 0x01
#define PAGE_SIM 0x02
#define PAGE_KEYS 0x07
#define PAGE_LEDS 0x08
#define PAGE_BUTTON 0x09
#define PAGE_CONSUMER 0x0C
#define PAGE_DIGITIZER 0x0D

#define MAX_IDS 16
#define MAX_LOCAL 24

typedef struct {
    uint16_t page;
    int32_t lmin, lmax;
    uint32_t size, count;
    uint8_t id;
    bool lmin_neg;
    uint32_t lmax_raw;
    unsigned lmax_bytes;
} globals_t;

static uint8_t app_of(uint16_t page, uint16_t usage)
{
    if (page == PAGE_DESKTOP) {
        switch (usage) {
        case 0x01:
        case 0x02:
            return HID_APP_MOUSE;
        case 0x04:
        case 0x05:
        case 0x08:
            return HID_APP_GAMEPAD;
        case 0x06:
        case 0x07:
            return HID_APP_KEYBOARD;
        case 0x0E:
            return HID_APP_DIAL;
        case 0x80:
            return HID_APP_SYSTEM;
        }
    } else if (page == PAGE_CONSUMER && usage == 0x01) {
        return HID_APP_CONSUMER;
    } else if (page == PAGE_DIGITIZER && (usage == 0x04 || usage == 0x05)) {
        return HID_APP_TOUCH;
    }
    return 0;
}

static int id_slot(uint8_t *ids, uint8_t *n, uint8_t id)
{
    for (int i = 0; i < *n; i++) {
        if (ids[i] == id) {
            return i;
        }
    }
    if (*n >= MAX_IDS) {
        return -1;
    }
    ids[*n] = id;
    return (*n)++;
}

static int32_t sext(uint32_t v, unsigned bytes)
{
    if (bytes == 1) {
        return (int8_t)v;
    }
    if (bytes == 2) {
        return (int16_t)v;
    }
    return (int32_t)v;
}

bool hid_parse(const uint8_t *desc, size_t len, hid_desc_t *out)
{
    memset(out, 0, sizeof(*out));
    out->led_bit_pos[0] = out->led_bit_pos[1] = out->led_bit_pos[2] = 0xFFFF;
    globals_t g = {0}, stack[4];
    int sp = 0;
    uint32_t usages[MAX_LOCAL];
    int n_usages = 0;
    uint32_t umin = 0, umax = 0;
    bool have_min = false, have_max = false;
    uint8_t ids[MAX_IDS], n_ids = 0;
    uint16_t in_pos[MAX_IDS] = {0}, out_pos[MAX_IDS] = {0};
    int depth = 0;
    uint8_t app = 0;

    size_t i = 0;
    while (i < len) {
        uint8_t prefix = desc[i++];
        if (prefix == 0xFE) { /* long item */
            if (i + 1 >= len) {
                break;
            }
            i += 2 + desc[i];
            continue;
        }
        unsigned bytes = prefix & 3;
        bytes = bytes == 3 ? 4 : bytes;
        if (i + bytes > len) {
            break;
        }
        uint32_t v = 0;
        for (unsigned b = 0; b < bytes; b++) {
            v |= (uint32_t)desc[i + b] << (8 * b);
        }
        i += bytes;
        unsigned type = (prefix >> 2) & 3, tag = prefix >> 4;
        if (type == 1) { /* global */
            switch (tag) {
            case 0x0:
                g.page = (uint16_t)v;
                break;
            case 0x1:
                g.lmin = sext(v, bytes);
                g.lmin_neg = g.lmin < 0;
                g.lmax = g.lmin_neg ? sext(g.lmax_raw, g.lmax_bytes) : (int32_t)g.lmax_raw;
                break;
            case 0x2:
                g.lmax_raw = v;
                g.lmax_bytes = bytes;
                g.lmax = g.lmin_neg ? sext(v, bytes) : (int32_t)v;
                break;
            case 0x7:
                g.size = v;
                break;
            case 0x8:
                g.id = (uint8_t)v;
                out->has_ids = true;
                break;
            case 0x9:
                g.count = v;
                break;
            case 0xA:
                if (sp < 4) {
                    stack[sp++] = g;
                }
                break;
            case 0xB:
                if (sp > 0) {
                    g = stack[--sp];
                }
                break;
            }
            continue;
        }
        if (type == 2) { /* local */
            uint32_t full = bytes == 4 ? v : ((uint32_t)g.page << 16) | v;
            if (tag == 0x0 && n_usages < MAX_LOCAL) {
                usages[n_usages++] = full;
            } else if (tag == 0x1) {
                umin = full;
                have_min = true;
            } else if (tag == 0x2) {
                umax = full;
                have_max = true;
            }
            continue;
        }
        if (type != 0) {
            continue;
        }
        /* main */
        if (tag == 0xA) { /* collection */
            if (depth == 0 && v == 1) {
                uint32_t u = n_usages ? usages[0] : umin;
                app = app_of((uint16_t)(u >> 16), (uint16_t)u);
                out->apps |= app;
            }
            depth++;
        } else if (tag == 0xC) { /* end collection */
            if (depth > 0 && --depth == 0) {
                app = 0;
            }
        } else if (tag == 0x8 || tag == 0x9) { /* input / output */
            int slot = id_slot(ids, &n_ids, g.id);
            if (slot < 0 || g.size == 0) {
                goto reset;
            }
            uint16_t *pos = tag == 0x8 ? &in_pos[slot] : &out_pos[slot];
            uint64_t total_bits = (uint64_t)g.size * (uint64_t)g.count;
            if (g.size > 32) {
                *pos = total_bits <= (uint64_t)(UINT16_MAX - *pos) ? (uint16_t)(*pos + total_bits) : UINT16_MAX;
                if (tag == 0x9 && out->leds && out->led_report_id == g.id) {
                    out->led_report_bits = *pos;
                }
                goto reset;
            }
            bool constant = v & 1, variable = v & 2, relative = v & 4;
            if (tag == 0x9) {
                /* Only LED usages 1..3 matter. Explicit usages are visited once each (a repeated last usage
                 * keeps its first position); a Usage Minimum reaches usage 3 within four steps. This keeps
                 * a huge Report Count from stalling the parser. */
                uint32_t scan = n_usages ? (uint32_t)n_usages : 4;
                scan = g.count < scan ? g.count : scan;
                for (uint32_t k = 0; k < scan; k++) {
                    uint32_t u;
                    if (n_usages) {
                        u = usages[k];
                    } else if (have_min) {
                        uint32_t page = umin >> 16;
                        uint32_t lo = (umin & 0xFFFF) + k;
                        if (lo > 0xFFFF) {
                            lo = 0xFFFF;
                        }
                        if (have_max && (umax >> 16) == page && lo > (umax & 0xFFFF)) {
                            /* Repeated last usage keeps its first bit position. */
                            break;
                        }
                        u = (page << 16) | lo;
                    } else {
                        u = 0;
                    }
                    uint64_t at = (uint64_t)*pos + (uint64_t)k * (uint64_t)g.size;
                    if (!constant && (u >> 16) == PAGE_LEDS && (u & 0xFFFF) >= 1 && (u & 0xFFFF) <= 3 &&
                        at < 0xFFFF) {
                        if (!out->leds || out->led_report_id != g.id) {
                            /* LEDs move to this report: positions from another report do not apply. */
                            out->led_bit_pos[0] = out->led_bit_pos[1] = out->led_bit_pos[2] = 0xFFFF;
                        }
                        out->leds = true;
                        out->led_report_id = g.id;
                        out->led_bit_pos[(u & 0xFFFF) - 1] = (uint16_t)at;
                    }
                }
                *pos = total_bits <= (uint64_t)(UINT16_MAX - *pos) ? (uint16_t)(*pos + total_bits) : UINT16_MAX;
                if (out->leds && out->led_report_id == g.id) {
                    out->led_report_bits = *pos;
                }
                goto reset;
            }
            if (constant || *pos == UINT16_MAX) {
                *pos = total_bits <= (uint64_t)(UINT16_MAX - *pos) ? (uint16_t)(*pos + total_bits) : UINT16_MAX;
                goto reset;
            }
            if (variable && g.size == 1 && g.count > 1 && !n_usages && have_min) {
                if (out->n >= HID_MAX_FIELDS) {
                    out->truncated = true;
                } else {
                    uint32_t count = g.count > 255 ? 255 : g.count;
                    uint32_t page = umin >> 16;
                    uint32_t lo = umin & 0xFFFF;
                    uint32_t hi = lo + count - 1;
                    if (hi > 0xFFFF) {
                        hi = 0xFFFF;
                    }
                    if (have_max && (umax >> 16) == page) {
                        uint32_t max_lo = umax & 0xFFFF;
                        if (max_lo < lo) {
                            hi = lo;
                        } else if (max_lo < hi) {
                            hi = max_lo;
                        }
                    }
                    hid_field_t *f = &out->f[out->n++];
                    *f = (hid_field_t){.report_id = g.id, .app = app,
                                       .flags = HF_VARIABLE | HF_BITMAP | (relative ? HF_RELATIVE : 0),
                                       .bit_size = 1, .count = (uint8_t)count, .page = (uint16_t)page,
                                       .usage = (uint16_t)lo, .usage_max = (uint16_t)hi, .bit_pos = *pos,
                                       .lmin = g.lmin, .lmax = g.lmax};
                    if (f->page == PAGE_BUTTON && app == HID_APP_GAMEPAD && f->usage_max > out->buttons) {
                        out->buttons = (uint8_t)(f->usage_max > 32 ? 32 : f->usage_max);
                    }
                }
            } else if (variable) {
                for (uint32_t k = 0; k < g.count; k++) {
                    uint64_t bit_at = (uint64_t)*pos + (uint64_t)k * (uint64_t)g.size;
                    if (bit_at > UINT16_MAX) {
                        out->truncated = true;
                        break;
                    }
                    uint32_t u;
                    if (n_usages) {
                        u = usages[k < (uint32_t)n_usages ? k : (uint32_t)n_usages - 1];
                    } else if (have_min) {
                        uint32_t page = umin >> 16;
                        uint32_t lo = (umin & 0xFFFF) + k;
                        if (lo > 0xFFFF) {
                            lo = 0xFFFF;
                        }
                        if (have_max && (umax >> 16) == page && lo > (umax & 0xFFFF)) {
                            lo = umax & 0xFFFF;
                        }
                        u = (page << 16) | lo;
                    } else {
                        u = 0;
                    }
                    if (out->n >= HID_MAX_FIELDS) {
                        out->truncated = true;
                        break;
                    }
                    hid_field_t *f = &out->f[out->n++];
                    *f = (hid_field_t){.report_id = g.id, .app = app, .flags = HF_VARIABLE | (relative ? HF_RELATIVE : 0),
                                       .bit_size = (uint8_t)g.size, .count = 1, .page = (uint16_t)(u >> 16),
                                       .usage = (uint16_t)u, .usage_max = (uint16_t)u,
                                       .bit_pos = (uint16_t)bit_at, .lmin = g.lmin, .lmax = g.lmax};
                    if (f->page == PAGE_BUTTON && app == HID_APP_GAMEPAD && f->usage > out->buttons) {
                        out->buttons = (uint8_t)(f->usage > 32 ? 32 : f->usage);
                    }
                }
            } else if (out->n < HID_MAX_FIELDS) {
                uint32_t first = have_min ? umin : n_usages ? usages[0] : 0;
                uint32_t last = have_max ? umax : n_usages ? usages[n_usages - 1] : first;
                if ((last >> 16) != (first >> 16) || (last & 0xFFFF) < (first & 0xFFFF)) {
                    last = first;
                }
                hid_field_t *f = &out->f[out->n++];
                *f = (hid_field_t){.report_id = g.id, .app = app, .flags = 0, .bit_size = (uint8_t)g.size,
                                   .count = (uint8_t)(g.count > 255 ? 255 : g.count), .page = (uint16_t)(first >> 16),
                                   .usage = (uint16_t)first, .usage_max = (uint16_t)last, .bit_pos = *pos,
                                   .lmin = g.lmin, .lmax = g.lmax};
            } else {
                out->truncated = true;
            }
            *pos = total_bits <= (uint64_t)(UINT16_MAX - *pos) ? (uint16_t)(*pos + total_bits) : UINT16_MAX;
        }
    reset:
        n_usages = 0;
        have_min = have_max = false;
        umin = umax = 0;
    }
    return out->n > 0;
}

static uint32_t bits(const uint8_t *p, size_t len, unsigned pos, unsigned size)
{
    uint32_t v = 0;
    for (unsigned b = 0; b < size; b++) {
        unsigned at = pos + b;
        if (at / 8 >= len) {
            break;
        }
        v |= (uint32_t)((p[at / 8] >> (at % 8)) & 1) << b;
    }
    return v;
}

static int32_t value(const hid_field_t *f, const uint8_t *p, size_t len, unsigned pos)
{
    uint32_t v = bits(p, len, pos, f->bit_size);
    if (f->lmin < 0 && f->bit_size < 32 && (v & (1u << (f->bit_size - 1)))) {
        v |= ~0u << f->bit_size;
    }
    return (int32_t)v;
}

static int8_t axis(int32_t v, int32_t lmin, int32_t lmax)
{
    if (lmax <= lmin) {
        return 0;
    }
    int64_t c = ((int64_t)v - lmin) * 254 / ((int64_t)lmax - lmin) - 127;
    return (int8_t)(c < -127 ? -127 : c > 127 ? 127 : c);
}

static void add_key(hid_state_t *st, uint16_t usage)
{
    if (usage >= 0xE0 && usage <= 0xE7) {
        st->mods |= (uint8_t)(1u << (usage - 0xE0));
    } else if (usage > 3 && usage <= 0xFF && st->nkeys < HID_MAX_KEYS) {
        for (int i = 0; i < st->nkeys; i++) {
            if (st->keys[i] == (uint8_t)usage) {
                return;
            }
        }
        st->keys[st->nkeys++] = (uint8_t)usage;
    }
}

static void add_media(hid_state_t *st, uint16_t usage)
{
    if (usage && st->nmedia < HID_MAX_MEDIA) {
        st->media[st->nmedia++] = usage;
    }
}

/* One variable usage of field f with value v. */
static void apply(hid_state_t *st, const hid_field_t *f, uint16_t usage, int32_t v)
{
    bool rel = f->flags & HF_RELATIVE;
    switch (f->page) {
    case PAGE_KEYS:
        if (v) {
            add_key(st, usage);
        }
        break;
    case PAGE_BUTTON:
        if (!v || usage < 1 || usage > 32) {
            break;
        }
        if (f->app == HID_APP_MOUSE) {
            if (usage <= 8) {
                st->mbuttons |= (uint8_t)(1u << (usage - 1));
            }
        } else if (f->app == HID_APP_DIAL) {
            st->dial_button = true;
        } else if (f->app == HID_APP_GAMEPAD) {
            st->buttons |= 1u << (usage - 1);
        }
        break;
    case PAGE_DESKTOP:
        if (f->app == HID_APP_MOUSE && rel) {
            if (usage == 0x30) {
                st->dx = (int16_t)(v < -32768 ? -32768 : v > 32767 ? 32767 : v);
            } else if (usage == 0x31) {
                st->dy = (int16_t)(v < -32768 ? -32768 : v > 32767 ? 32767 : v);
            } else if (usage == 0x38) {
                st->wheel = (int8_t)(v < -127 ? -127 : v > 127 ? 127 : v);
            }
        } else if (f->app == HID_APP_DIAL && (usage == 0x37 || usage == 0x38)) {
            st->dial = (int16_t)v;
        } else if (f->app == HID_APP_GAMEPAD) {
            if (usage >= 0x30 && usage <= 0x35) {
                st->axis[usage - 0x30] = axis(v, f->lmin, f->lmax);
                st->axis_mask |= (uint8_t)(1u << (usage - 0x30));
            } else if (usage == 0x39) {
                int64_t span = (int64_t)f->lmax - f->lmin + 1;
                int64_t h = (int64_t)v - f->lmin;
                st->hat = (span == 8 && h >= 0 && h < 8) ? (uint8_t)h
                          : (span == 4 && h >= 0 && h < 4) ? (uint8_t)(h * 2) : 8;
            } else if ((usage == 0x36 || usage == 0x37) && st->nsliders < 2) {
                st->slider[st->nsliders++] = (uint8_t)(axis(v, f->lmin, f->lmax) + 127);
            }
        }
        break;
    case PAGE_SIM:
        if (f->app == HID_APP_GAMEPAD && (usage == 0xC4 || usage == 0xC5) && st->nsliders < 2) {
            st->slider[st->nsliders++] = (uint8_t)(axis(v, f->lmin, f->lmax) + 127);
        }
        break;
    case PAGE_CONSUMER:
        if (usage == 0x238 && rel) {
            st->pan = (int8_t)(v < -127 ? -127 : v > 127 ? 127 : v);
        } else if (v && !rel) {
            add_media(st, usage);
        }
        break;
    }
}

unsigned hid_decode(const hid_desc_t *d, const uint8_t *report, size_t len, hid_state_t *st)
{
    uint8_t id = 0;
    if (d->has_ids) {
        if (!len) {
            return 0;
        }
        id = report[0];
        report++;
        len--;
    }
    unsigned seen = 0;
    for (int i = 0; i < d->n; i++) {
        const hid_field_t *f = &d->f[i];
        if (f->report_id != id) {
            continue;
        }
        if (f->page == PAGE_KEYS) {
            seen |= HS_KEYS;
        } else if (f->app == HID_APP_MOUSE) {
            seen |= HS_MOUSE;
        } else if (f->app == HID_APP_GAMEPAD) {
            seen |= HS_PAD;
        } else if (f->app == HID_APP_CONSUMER || f->page == PAGE_CONSUMER) {
            seen |= HS_MEDIA;
        } else if (f->app == HID_APP_DIAL) {
            seen |= HS_DIAL;
        }
    }
    if (seen & HS_KEYS) {
        st->mods = 0;
        st->nkeys = 0;
    }
    if (seen & HS_MOUSE) {
        st->mbuttons = 0;
        st->dx = st->dy = 0;
        st->wheel = st->pan = 0;
    }
    if (seen & HS_PAD) {
        st->buttons = 0;
        st->hat = 8;
        st->axis_mask = 0;
        st->nsliders = 0;
    }
    if (seen & HS_MEDIA) {
        st->nmedia = 0;
    }
    if (seen & HS_DIAL) {
        st->dial = 0;
        st->dial_button = false;
    }
    for (int i = 0; i < d->n; i++) {
        const hid_field_t *f = &d->f[i];
        if (f->report_id != id) {
            continue;
        }
        if (!(f->flags & HF_VARIABLE)) { /* array: each element names a usage */
            for (unsigned k = 0; k < f->count; k++) {
                int32_t v = value(f, report, len, f->bit_pos + k * f->bit_size);
                if (v < f->lmin || v > f->lmax) {
                    continue;
                }
                int64_t usage = (int64_t)f->usage + ((uint32_t)v - (uint32_t)f->lmin);
                if (f->usage_max < f->usage || usage > f->usage_max || usage > 0xFFFF) {
                    continue;
                }
                if (f->page == PAGE_KEYS) {
                    add_key(st, (uint16_t)usage);
                } else if (f->page == PAGE_CONSUMER && v) {
                    add_media(st, (uint16_t)usage);
                } else if (f->page == PAGE_BUTTON && f->app == HID_APP_GAMEPAD && usage >= 1 && usage <= 32) {
                    st->buttons |= 1u << (usage - 1);
                }
            }
            continue;
        }
        if (f->flags & HF_BITMAP) {
            for (unsigned k = 0; k < f->count && f->usage + k <= f->usage_max; k++) {
                if (bits(report, len, f->bit_pos + k, 1)) {
                    apply(st, f, (uint16_t)(f->usage + k), 1);
                }
            }
            continue;
        }
        apply(st, f, f->usage, value(f, report, len, f->bit_pos));
    }
    return seen;
}

size_t hid_led_report(const hid_desc_t *d, uint8_t leds, uint8_t *out, size_t cap)
{
    if (!d->leds) {
        return 0;
    }
    size_t head = d->led_report_id ? 1 : 0;
    size_t n = head + (d->led_report_bits + 7) / 8;
    if (n > cap || n == head) {
        return 0;
    }
    memset(out, 0, n);
    if (head) {
        out[0] = d->led_report_id;
    }
    for (int i = 0; i < 3; i++) {
        uint16_t p = d->led_bit_pos[i];
        /* A position outside the report (wrapped or malformed descriptor) is never written. */
        if (p != 0xFFFF && head + p / 8 < n && (leds & (1u << i))) {
            out[head + p / 8] |= (uint8_t)(1u << (p % 8));
        }
    }
    return n;
}

uint32_t hid_key_char(uint8_t usage, uint8_t mods, bool caps)
{
    static const char lower[] = "abcdefghijklmnopqrstuvwxyz1234567890\n\x1b\b\t -=[]\\#;'`,./";
    static const char upper[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZ!@#$%^&*()\n\x1b\b\t _+{}|~:\"~<>?";
    bool shift = mods & 0x22;
    if (usage >= 0x04 && usage <= 0x38) {
        unsigned i = usage - 0x04;
        char c = (shift ? upper : lower)[i];
        if (usage <= 0x1D && caps) {
            c = (char)(shift ? lower[i] : upper[i]);
        }
        if (c == '\n' || c == '\x1b' || c == '\b' || c == '\t') {
            return 0;
        }
        return (uint8_t)c;
    }
    if (usage >= 0x54 && usage <= 0x63) { /* keypad */
        static const char pad[] = "/*-+\n1234567890.";
        char c = pad[usage - 0x54];
        return c == '\n' ? 0 : (uint8_t)c;
    }
    return 0;
}
