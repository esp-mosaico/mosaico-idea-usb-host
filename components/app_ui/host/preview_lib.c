// SPDX-License-Identifier: Apache-2.0
// Host preview library: the device UI core plus the fake platform behind a
// flat C ABI for Python (ctypes). The framebuffer is exactly what the GSP
// canvas shows.
#include <stdio.h>
#include <string.h>

#include "app_ui.h"
#include "app_ui_priv.h"

static uint16_t s_fb[PG_W * PG_H];
static app_fake_t *s_fake;
static app_ui_t *s_app;
static char s_overflow[2048];
static int s_overflow_len;

static int json_escape(char *dst, int cap, const char *src, int max_bytes)
{
    if (!dst || cap <= 0) {
        return 0;
    }
    const unsigned char *s = (const unsigned char *)(src ? src : "");
    size_t slen = strlen((const char *)s);
    if (max_bytes >= 0 && slen > (size_t)max_bytes) {
        slen = (size_t)max_bytes;
        while (slen > 0 && (s[slen] & 0xC0) == 0x80) {
            slen--;
        }
    }
    int n = 0;
    for (size_t i = 0; i < slen && n < cap - 1; i++) {
        unsigned char c = s[i];
        const char *esc = c == '"' ? "\\\"" : c == '\\' ? "\\\\" : c == '\n' ? "\\n" : c == '\r' ? "\\r" : c == '\t' ? "\\t" : NULL;
        if (esc) {
            if (n + 2 >= cap) {
                break;
            }
            dst[n++] = esc[0];
            dst[n++] = esc[1];
        } else if (c < 0x20) {
            if (n + 6 >= cap) {
                break;
            }
            n += snprintf(dst + n, (size_t)(cap - n), "\\u%04x", c);
        } else {
            dst[n++] = (char)c;
        }
    }
    dst[n] = 0;
    return n;
}

static void on_overflow(int x, int y, int w, float need, const char *first)
{
    if (s_overflow_len < (int)sizeof(s_overflow) - 160) {
        char esc[96];
        json_escape(esc, sizeof(esc), first, 40);
        int added = snprintf(s_overflow + s_overflow_len, sizeof(s_overflow) - (size_t)s_overflow_len,
                             "%s{\"x\":%d,\"y\":%d,\"w\":%d,\"need\":%.1f,\"text\":\"%s\"}",
                             s_overflow_len ? "," : "", x, y, w, need, esc);
        if (added > 0) {
            int rem = (int)sizeof(s_overflow) - 1 - s_overflow_len;
            s_overflow_len += added < rem ? added : rem;
        }
    }
}

int pv_create(int lang)
{
    app_ui_destroy(s_app);
    app_fake_destroy(s_fake);
    s_app = NULL;
    s_fake = app_fake_create();
    if (!s_fake) {
        return -1;
    }
    app_platform_t pf;
    app_fake_platform(s_fake, &pf);
    s_app = app_ui_create(&pf, lang ? APP_LANG_ZH : APP_LANG_EN, s_fb, PG_W);
    if (!s_app) {
        app_fake_destroy(s_fake);
        s_fake = NULL;
        return -1;
    }
    s_overflow_len = 0;
    s_overflow[0] = 0;
    pg_set_overflow_hook(on_overflow);
    return 0;
}

void pv_tick(uint32_t now)
{
    if (!s_app || !s_fake) {
        return;
    }
    app_fake_tick(s_fake, now);
    app_ui_tick(s_app, now);
}

void pv_pointer(int x, int y, int pressed, uint32_t now)
{
    if (!s_app) {
        return;
    }
    app_ui_pointer(s_app, x, y, pressed != 0, now);
}

void pv_key_ai(uint32_t now)
{
    if (!s_app) {
        return;
    }
    app_ui_key_ai(s_app, now);
}

static uint8_t first_addr(app_kind_t kind)
{
    if (!s_app) {
        return 0;
    }
    for (int i = 0; i < s_app->snap.ndev && i < APP_DEVS; i++) {
        if (s_app->snap.dev[i].kind == kind) {
            return s_app->snap.dev[i].addr;
        }
    }
    return 0;
}

void pv_key(int usage, int mods, int down, unsigned cp, uint32_t now)
{
    if (!s_app) {
        return;
    }
    app_input_t ev = {.kind = PI_KEY, .dev = first_addr(PK_KEYBOARD)};
    ev.key.usage = (uint8_t)usage;
    ev.key.mods = (uint8_t)mods;
    ev.key.down = down != 0;
    ev.key.cp = cp;
    app_ui_input(s_app, &ev, now);
}

void pv_mouse(int dx, int dy, int wheel, int buttons, uint32_t now)
{
    if (!s_app) {
        return;
    }
    app_input_t ev = {.kind = PI_MOUSE, .dev = first_addr(PK_MOUSE)};
    ev.mouse.dx = (int16_t)dx;
    ev.mouse.dy = (int16_t)dy;
    ev.mouse.wheel = (int8_t)wheel;
    ev.mouse.buttons = (uint8_t)buttons;
    app_ui_input(s_app, &ev, now);
}

void pv_pad(unsigned buttons, int lx, int ly, int rx, int ry, int lt, int rt, uint32_t now)
{
    if (!s_app) {
        return;
    }
    app_input_t ev = {.kind = PI_PAD, .dev = first_addr(PK_GAMEPAD)};
    ev.pad.buttons = buttons;
    ev.pad.lx = (int8_t)lx;
    ev.pad.ly = (int8_t)ly;
    ev.pad.rx = (int8_t)rx;
    ev.pad.ry = (int8_t)ry;
    ev.pad.lt = (uint8_t)lt;
    ev.pad.rt = (uint8_t)rt;
    ev.pad.raw_count = 16;
    ev.pad.raw = buttons & 0xFFFF;
    app_ui_input(s_app, &ev, now);
}

void pv_midi(int status, int d1, int d2, uint32_t now)
{
    if (!s_app) {
        return;
    }
    app_input_t ev = {.kind = PI_MIDI, .dev = first_addr(PK_MIDI)};
    ev.midi.status = (uint8_t)status;
    ev.midi.d1 = (uint8_t)d1;
    ev.midi.d2 = (uint8_t)d2;
    app_ui_input(s_app, &ev, now);
}

void pv_media(int usage, int down, uint32_t now)
{
    if (!s_app) {
        return;
    }
    app_input_t ev = {.kind = PI_MEDIA, .dev = first_addr(PK_KEYBOARD)};
    ev.media.usage = (uint16_t)usage;
    ev.media.down = down != 0;
    app_ui_input(s_app, &ev, now);
}

/* Renders pending regions; returns 1 when the framebuffer changed. */
int pv_render(void)
{
    if (!s_app) {
        return 0;
    }
    return prect_empty(app_ui_render(s_app)) ? 0 : 1;
}

const uint16_t *pv_fb(void)
{
    return s_fb;
}

/* Redraws the whole screen and counts the pixels that differ from what the
 * partial redraws had left (stale regions); box gets their x0, y0, x1, y1. */
int pv_stale(int *box)
{
    if (!s_app || !box) {
        return 0;
    }
    static uint16_t before[PG_W * PG_H];
    memcpy(before, s_fb, sizeof(s_fb));
    pg_set_overflow_hook(NULL);
    app_ui_invalidate(s_app);
    app_ui_render(s_app);
    pg_set_overflow_hook(on_overflow);
    int n = 0, x0 = PG_W, y0 = PG_H, x1 = -1, y1 = -1;
    for (int y = 0; y < PG_H; y++) {
        for (int x = 0; x < PG_W; x++) {
            if (before[y * PG_W + x] != s_fb[y * PG_W + x]) {
                n++;
                x0 = x < x0 ? x : x0;
                y0 = y < y0 ? y : y0;
                x1 = x > x1 ? x : x1;
                y1 = y > y1 ? y : y1;
            }
        }
    }
    box[0] = x0;
    box[1] = y0;
    box[2] = x1;
    box[3] = y1;
    return n;
}

/* Device setups ("empty", "keyboard", "desk", ...) live in the fake; pages
 * ("typewriter", "kind:2", "card", ...) in the app. A name may be both. */
int pv_scenario(const char *name, uint32_t now)
{
    if (!s_app || !s_fake || !name) {
        return -1;
    }
    bool ok = app_fake_scenario(s_fake, name, now);
    app_fake_tick(s_fake, now);
    app_ui_tick(s_app, now);
    if (app_ui_scenario(s_app, name, now)) {
        ok = true;
    }
    return ok ? 0 : -1;
}

int pv_page(const char *name, uint32_t now)
{
    return (s_app && name && app_ui_scenario(s_app, name, now)) ? 0 : -1;
}

int pv_set(const char *key, const char *value, uint32_t now)
{
    return (s_fake && key && value && app_fake_set(s_fake, key, value, now)) ? 0 : -1;
}

typedef struct {
    const char *name;
    unsigned value;
} named_action_t;

int pv_actions(char *out, int cap)
{
    if (!out || cap <= 0) {
        return 0;
    }
    static const named_action_t actions[] = {
        {"scrim", A_SCRIM},     {"back", A_BACK},           {"gear", A_GEAR},
        {"sh_ok", A_SH_OK},     {"sh_cancel", A_SH_CANCEL}, {"card_inspect", A_CARD_INSPECT},
        {"card_app0", A_CARD_APP0}, {"surface", A_SURFACE}, {"row0", A_ROW0},
        {"btn0", A_BTN0},       {"key0", A_KEY0},
    };
    int n = snprintf(out, (size_t)cap, "{");
    if (n < 0 || n >= cap) {
        out[0] = 0;
        return 0;
    }
    for (unsigned i = 0; i < sizeof(actions) / sizeof(actions[0]) && n < cap - 1; i++) {
        int w = snprintf(out + n, (size_t)(cap - n), "%s\"%s\":%u", i ? "," : "", actions[i].name, actions[i].value);
        if (w < 0 || w >= cap - n) {
            n = cap - 1;
            break;
        }
        n += w;
    }
    if (n < cap - 1) {
        int w = snprintf(out + n, (size_t)(cap - n), "}");
        if (w > 0 && w < cap - n) {
            n += w;
        }
    }
    return n;
}

/* JSON: page, sheet, focus, devices and any text overflow seen since the last call. */
int pv_state(char *out, int cap)
{
    if (!s_app || !out || cap <= 0) {
        return 0;
    }
    char hits[8192];
    hits[0] = 0;
    app_ui_hit_list(s_app, hits, sizeof(hits));
    /* hits as a JSON array of [act,x,y,w,h,kind,radius] */
    char arr[12288];
    int an = snprintf(arr, sizeof(arr), "[");
    const char *p = hits;
    while (*p && an < (int)sizeof(arr) - 64) {
        unsigned act, kind;
        int x, y, w, h, r, used = 0;
        if (sscanf(p, "%u %d %d %d %d %u %d\n%n", &act, &x, &y, &w, &h, &kind, &r, &used) != 7 || used == 0) {
            break;
        }
        int added = snprintf(arr + an, sizeof(arr) - (size_t)an, "%s[%u,%d,%d,%d,%d,%u,%d]", an > 1 ? "," : "", act, x,
                             y, w, h, kind, r);
        if (added < 0 || added >= (int)sizeof(arr) - an) {
            break;
        }
        an += added;
        p += used;
    }
    snprintf(arr + an, sizeof(arr) - (size_t)an, "]");
    char toast_esc[160];
    json_escape(toast_esc, sizeof(toast_esc), s_app->toast, -1);
    int n = snprintf(out, (size_t)cap,
                     "{\"page\":\"%s\",\"sheet\":%u,\"confirm\":%u,\"focus\":%d,\"ndev\":%u,\"bus\":%u,"
                     "\"audio\":{\"recording\":%u,\"playing\":%u,\"monitoring\":%u,\"tuning\":%u},"
                     "\"toast\":\"%s\",\"list\":[%d,%d,%d],\"hits\":%s,\"overflow\":[%s]}",
                     app_ui_page_name(s_app), (unsigned)s_app->sheet, (unsigned)s_app->confirm,
                     (int)s_app->focus, (unsigned)s_app->snap.ndev, (unsigned)s_app->snap.bus,
                     (unsigned)s_app->snap.recording, (unsigned)s_app->snap.playing,
                     (unsigned)s_app->snap.monitoring, (unsigned)s_app->snap.tuning, toast_esc,
                     s_app->list_top, s_app->list_h, s_app->content_h, arr, s_overflow);
    s_overflow_len = 0;
    s_overflow[0] = 0;
    return n < 0 ? 0 : n >= cap ? cap - 1 : n;
}
