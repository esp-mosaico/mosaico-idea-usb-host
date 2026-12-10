// SPDX-License-Identifier: Apache-2.0
// Run builders and drawing helpers shared by the page files. Every helper
// draws only when u->g is set; hit() registers touch targets in the hit pass.
#pragma once

#include <stdio.h>
#include <string.h>

#include "app_ui_priv.h"
#include "app_icons.h"

#define LEN(a) ((int)(sizeof(a) / sizeof((a)[0])))
#define HEADER_H 80

/* ---- run builders ---------------------------------------------------------- */
static inline app_font_id_t fd(int size)
{
    switch (size) {
    case 20:
        return PF_D20;
    case 22:
        return PF_D22;
    case 24:
        return PF_D24;
    case 26:
        return PF_D26;
    case 40:
        return PF_D40;
    case 64:
        return PF_D64;
    default:
        return PF_D28;
    }
}

static inline app_font_id_t fm(int size)
{
    switch (size) {
    case 24:
        return PF_M24;
    case 28:
        return PF_M28;
    case 32:
        return PF_M32;
    default:
        return PF_M44;
    }
}

static inline prun_t rt(app_font_id_t f, uint32_t rgb, const char *s, int ml)
{
    return (prun_t){.kind = PR_TEXT, .font = (uint8_t)f, .ml = (int16_t)ml, .color = OPQ(rgb), .s = s};
}

static inline prun_t title(int size, uint32_t rgb, const char *s, int ml)
{
    return rt(fd(size), rgb, s, ml);
}

static inline prun_t num(int size, uint32_t rgb, const char *s, int ml)
{
    prun_t r = rt(fm(size), rgb, s, ml);
    r.kind = PR_NUM;
    return r;
}

static inline prun_t body(uint32_t rgb, const char *s, int ml)
{
    return rt(PF_T20, rgb, s, ml);
}

/* Micro label: 20 px; English caps get 0.05 em tracking. */
static inline prun_t label(const ui_t *u, uint32_t rgb, const char *s, int ml)
{
    prun_t r = rt(PF_T20, rgb, s, ml);
    r.ls_milli = u->a->lang == APP_LANG_ZH ? 0 : 50;
    return r;
}

static inline prun_t sq(uint32_t argb, int size, int ml)
{
    return (prun_t){.kind = PR_SQ, .size = (uint8_t)size, .ml = (int16_t)ml, .color = argb};
}

/* r with its text cut to fit w px, ending in "…". buf holds the cut copy. */
static inline prun_t fit(prun_t r, int w, char *buf, int cap)
{
    if (!r.s || !buf || cap < 5 || pg_runs_width(&r, 1) <= w) {
        return r;
    }
    int n = snprintf(buf, (size_t)cap, "%s", r.s);
    if (n < 0) {
        n = 0;
    }
    n = n < cap - 4 ? n : cap - 4;
    r.s = buf;
    while (n > 0) {
        do {
            n--;
        } while (n > 0 && ((uint8_t)buf[n] & 0xC0) == 0x80);
        memcpy(buf + n, "\xe2\x80\xa6", 4);
        if (pg_runs_width(&r, 1) <= w) {
            break;
        }
    }
    return r;
}

/* ---- drawing helpers ------------------------------------------------------ */
static inline void ui_icon(ui_t *u, const char *name, int x, int y, int size, uint32_t rgb)
{
    if (u->g) {
        app_icon(u->g, name, x, y, size, rgb);
    }
}

static inline void rr(ui_t *u, int x, int y, int w, int h, float r, uint32_t fill, uint32_t stroke, float sw)
{
    if (u->g) {
        pg_rrect(u->g, x, y, w, h, r, fill, stroke, sw);
    }
}

static inline void fill(ui_t *u, int x, int y, int w, int h, uint32_t argb)
{
    if (u->g) {
        pg_fill(u->g, x, y, w, h, argb);
    }
}

static inline void text(ui_t *u, int x, int y, int w, int h, palign_t al, const prun_t *runs, int n)
{
    if (u->g) {
        pg_text(u->g, x, y, w, h, runs, n, al);
    }
}
#define TX(u, x, y, w, h, al, ...)                                                                                     \
    text((u), (x), (y), (w), (h), (al), (const prun_t[]){__VA_ARGS__},                                                 \
         (int)(sizeof((prun_t[]){__VA_ARGS__}) / sizeof(prun_t)))

/* One run cut to w. */
static inline void text1(ui_t *u, int x, int y, int w, int h, palign_t al, prun_t r)
{
    if (u->g) {
        char cut[160];
        r = fit(r, w, cut, sizeof(cut));
        pg_text(u->g, x, y, w, h, &r, 1, al);
    }
}

static inline void matrix(ui_t *u, int gl, int x, int y, int pitch, int cell, bool lit)
{
    if (u->g) {
        pg_matrix(u->g, (app_glyph_id_t)gl, x, y, pitch, cell, OPQ(lit ? C_INK : C_FAINT),
                  OPQ(lit ? C_BRAND : C_FAINT), OPQ(C_DOT_OFF), false);
    }
}

/* Glyph on the dark rounded tile, centred in a size x size box. */
static inline void tile(ui_t *u, int gl, int x, int y, int size, bool lit)
{
    rr(u, x, y, size, size, size * 0.28f, OPQ(lit ? C_LANE_ON_BG : C_PAD_BG), 0, 0);
    int pitch = size >= 56 ? 5 : 4, cell = pitch - 1;
    int n = pg_matrix_size((app_glyph_id_t)gl, pitch, cell, false);
    matrix(u, gl, x + (size - n) / 2, y + (size - n) / 2, pitch, cell, lit);
}

/* ">" pointing right, x..x+7 wide, centred on cy. */
static inline void chevron(ui_t *u, int x, int cy, uint32_t rgb)
{
    if (u->g) {
        pg_capsule(u->g, x, cy - 7, x + 7, cy, 1.3f, OPQ(rgb));
        pg_capsule(u->g, x + 7, cy, x, cy + 7, 1.3f, OPQ(rgb));
    }
}

/* Touch target; while pressed it gets Vibe Mode's same-shape overlay. */
static inline void hit(ui_t *u, int x, int y, int w, int h, float r, hit_kind_t kind, uint16_t act)
{
    app_ui_t *a = u->a;
    if ((act == A_NONE && kind != K_SCRIM) || w <= 0 || h <= 0) {
        return;
    }
    if (!u->g) {
        if (a->nhits < MAX_HITS) {
            a->hits[a->nhits++] = (hit_t){prect(x, y, w, h), r, (uint8_t)kind, act};
        }
        return;
    }
    if (a->pressed == act && kind != K_SURFACE && kind != K_SCRIM && kind != K_KEY) {
        uint32_t ov = kind == K_PRIMARY ? ARGB(46, 0x000000) : ARGB(28, 0xFFFFFF);
        pg_rrect(u->g, x, y, w, h, r, ov, 0, 0);
    }
}

typedef enum { B_OUTLINE = 0, B_PRIMARY, B_DANGER, B_ON } bstyle_t;

static inline void button(ui_t *u, int x, int y, int w, int h, const char *label_s, int size, bstyle_t st,
                          uint16_t act)
{
    uint32_t color = st == B_PRIMARY ? C_BLACK : st == B_DANGER || st == B_ON ? C_BRAND : C_INK;
    float r = h / 2.f < 17 ? h / 2.f : 17;
    if (st == B_PRIMARY) {
        rr(u, x, y, w, h, r, OPQ(C_BRAND), 0, 0);
    } else if (st == B_ON) {
        rr(u, x, y, w, h, r, OPQ(C_LANE_ON_BG), OPQ(C_BRAND), 1.5f);
    } else {
        rr(u, x, y, w, h, r, 0, OPQ(st == B_DANGER ? C_BRAND : C_LANE_BORDER), 1);
    }
    text1(u, x + 6, y, w - 12, h, PA_CENTER, title(size, color, label_s, 0));
    hit(u, x, y, w, h, r, st == B_PRIMARY ? K_PRIMARY : K_BUTTON, act);
}

/* Round icon button (48 px). */
static inline void icon_button(ui_t *u, int cx, int cy, const char *icon, uint32_t bg, uint32_t fg, uint16_t act)
{
    if (u->g) {
        pg_circle(u->g, cx, cy, 24, OPQ(bg));
    }
    ui_icon(u, icon, cx - 13, cy - 13, 26, fg);
    hit(u, cx - 24, cy - 24, 48, 48, 24, K_HEADER, act);
}

static inline void header(ui_t *u, const char *heading, const char *right_icon, uint16_t right)
{
    icon_button(u, 44, 40, "back", C_BACK_BG, C_INK, A_BACK);
    if (heading) {
        text1(u, 80, 16, 320, 48, PA_CENTER, title(26, C_INK, heading, 0));
    }
    if (right_icon) {
        ui_icon(u, right_icon, 423, 27, 26, C_INK);
        hit(u, 412, 16, 48, 48, 24, K_HEADER, right);
    }
}

/* Scrolling lists stop here, above the bottom corner arcs (usb-port does the same). */
#define LIST_BOTTOM 442

/* Clips drawing to the list viewport (set by ui_set_list) until list_end(). */
static inline pg_t *list_begin(ui_t *u, pg_t *clipped)
{
    pg_t *g = u->g;
    if (g) {
        *clipped = *g;
        clipped->clip = prect_intersect(g->clip, prect(0, u->a->list_top, PG_W, u->a->list_h));
        u->g = clipped;
    }
    return g;
}

static inline void list_end(ui_t *u, pg_t *g)
{
    u->g = g;
}

/* Lane-style row in a scrolling list: drawn and hit-tested only inside the
 * list's viewport. The touch area is inset so neighbouring rows 8 px apart
 * keep 12 px between their targets. Returns false when the row is off screen. */
static inline bool lane(ui_t *u, int x, int y, int w, int h, bool on, uint16_t act)
{
    app_ui_t *a = u->a;
    if (y + h <= a->list_top || y >= a->list_top + a->list_h) {
        return false;
    }
    rr(u, x, y, w, h, 18, OPQ(on ? C_LANE_ON_BG : C_LANE_BG), OPQ(on ? C_BRAND : C_LANE_BORDER), on ? 1.5f : 1);
    if (act != A_NONE) {
        int in = h > 60 ? (h - 60) / 2 : 0;
        in = in > 4 ? 4 : in;
        if (!u->g) {
            int top = y + in < a->list_top ? a->list_top : y + in;
            int bot = y + h - in > a->list_top + a->list_h ? a->list_top + a->list_h : y + h - in;
            if (bot > top) {
                hit(u, x, top, w, bot - top, 18, K_ROW, act);
            }
        } else {
            hit(u, x, y, w, h, 18, K_ROW, act);
        }
    }
    return true;
}

/* "01".."99" index in the dot face. */
static inline void index_num(ui_t *u, int x, int y, int h, int i, uint32_t rgb)
{
    char n[4];
    snprintf(n, sizeof(n), "%02d", i % 100);
    TX(u, x, y, 40, h, PA_LEFT, num(24, rgb, n, 0));
}

/* Level bar of n square cells, lit up to pct. */
static inline void cells(ui_t *u, int x, int y, int n, int cell, int gap, int pct, uint32_t on)
{
    int lit = (pct * n + 50) / 100;
    for (int i = 0; i < n; i++) {
        fill(u, x + i * (cell + gap), y, cell, cell, OPQ(i < lit ? on : C_DOT_OFF));
    }
}
