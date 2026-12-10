// SPDX-License-Identifier: Apache-2.0
// USB Host painter: RGB565 software rasteriser for the 480x480 UI.
// Colours are 0xAARRGGBB; alpha 0 means "none". Every primitive is clipped to
// pg_t.clip, so a page can be redrawn for any dirty rectangle.
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "app_fonts.h"
#include "app_glyphs.h"

#ifdef __cplusplus
extern "C" {
#endif

#define PG_W 480
#define PG_H 480
#define OPQ(rgb) (0xFF000000u | (uint32_t)(rgb))
#define ARGB(a, rgb) (((uint32_t)(a) << 24) | ((uint32_t)(rgb) & 0xFFFFFFu))

typedef struct {
    int16_t x, y, w, h;
} prect_t;

typedef struct {
    uint16_t *px;   /* native-endian RGB565 */
    int stride;     /* in pixels */
    prect_t clip;
} pg_t;

static inline prect_t prect(int x, int y, int w, int h)
{
    return (prect_t){(int16_t)x, (int16_t)y, (int16_t)w, (int16_t)h};
}
bool prect_empty(prect_t r);
prect_t prect_union(prect_t a, prect_t b);
prect_t prect_intersect(prect_t a, prect_t b);
bool prect_hits(prect_t r, int x, int y);

void pg_fill(pg_t *g, int x, int y, int w, int h, uint32_t argb);
/* Rounded rectangle; fill and/or stroke (stroke drawn inside the edge, like
 * CSS border with box-sizing: border-box). */
void pg_rrect(pg_t *g, int x, int y, int w, int h, float r, uint32_t fill, uint32_t stroke, float sw);
void pg_circle(pg_t *g, float cx, float cy, float r, uint32_t argb);
void pg_ring(pg_t *g, float cx, float cy, float r, float width, uint32_t argb);
/* Round-capped segment of the given half-width. */
void pg_capsule(pg_t *g, float x0, float y0, float x1, float y1, float half_w, uint32_t argb);
/* n x n pictogram with square cells; tile=true draws the dark rounded tile
 * behind it (3 px padding) and trims its unlit corner cells, like Vibe Mode's
 * draw_matrix. */
void pg_matrix(pg_t *g, app_glyph_id_t glyph, int x, int y, int pitch, int cell,
               uint32_t on, uint32_t accent, uint32_t off, bool tile);
int pg_matrix_size(app_glyph_id_t glyph, int pitch, int cell, bool tile);

/* ---- text ---------------------------------------------------------------- */
typedef enum {
    PR_TEXT = 0,   /* s in font, optional letter spacing */
    PR_NUM,        /* Doto number: '.' drawn as a square cell on the baseline */
    PR_SQ,         /* square status cell, centred (base=1: sits on baseline) */
} prun_kind_t;

typedef struct {
    uint8_t kind;
    uint8_t font;      /* app_font_id_t */
    uint8_t size;      /* PR_SQ: cell size */
    uint8_t arg;       /* PR_SQ: base */
    int16_t ml;        /* margin-left in px */
    uint16_t ls_milli; /* letter spacing in 1/1000 em */
    uint32_t color;
    uint32_t ring;     /* PR_SQ: outer ring colour (0 = none) */
    const char *s;
} prun_t;

typedef enum { PA_LEFT = 0, PA_CENTER, PA_RIGHT } palign_t;

void pg_text(pg_t *g, int x, int y, int w, int h, const prun_t *runs, int n, palign_t align);
/* Width the runs occupy (px), for layout decisions. */
float pg_runs_width(const prun_t *runs, int n);

/* Next code point of a UTF-8 string; advances *p. */
uint32_t pg_utf8_next(const char **p);
/* Advance of cp after prev (kerning included) in a font, px. */
float pg_char_advance(uint8_t font, uint32_t prev, uint32_t cp);
/* End of the line starting at s that fits width px in font: breaks after the
 * last space, or anywhere in a word that is wider than the line (CJK). The
 * line stops before '\n'. Returns s + 1 code point at least. */
const char *pg_wrap(const char *s, const char *end, uint8_t font, float width);
/* Copies a w x h RGB565 block (src_stride px per row) to (x, y), clipped. */
void pg_blit(pg_t *g, const uint16_t *src, int src_stride, int x, int y, int w, int h);

/* Optional overflow hook (host checks): text wider than its box. */
typedef void (*pg_overflow_hook_t)(int x, int y, int w, float need, const char *first_text);
void pg_set_overflow_hook(pg_overflow_hook_t hook);

#ifdef __cplusplus
}
#endif
