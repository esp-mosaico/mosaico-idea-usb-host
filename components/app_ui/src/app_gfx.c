// SPDX-License-Identifier: Apache-2.0
#include "app_gfx.h"

#include <math.h>
#include <stddef.h>
#include <string.h>

static pg_overflow_hook_t s_overflow_hook;

void pg_set_overflow_hook(pg_overflow_hook_t hook)
{
    s_overflow_hook = hook;
}

/* ---- rectangles ----------------------------------------------------------- */
bool prect_empty(prect_t r)
{
    return r.w <= 0 || r.h <= 0;
}

prect_t prect_union(prect_t a, prect_t b)
{
    if (prect_empty(a)) {
        return b;
    }
    if (prect_empty(b)) {
        return a;
    }
    int x0 = a.x < b.x ? a.x : b.x, y0 = a.y < b.y ? a.y : b.y;
    int x1 = a.x + a.w > b.x + b.w ? a.x + a.w : b.x + b.w;
    int y1 = a.y + a.h > b.y + b.h ? a.y + a.h : b.y + b.h;
    return prect(x0, y0, x1 - x0, y1 - y0);
}

prect_t prect_intersect(prect_t a, prect_t b)
{
    int x0 = a.x > b.x ? a.x : b.x, y0 = a.y > b.y ? a.y : b.y;
    int x1 = a.x + a.w < b.x + b.w ? a.x + a.w : b.x + b.w;
    int y1 = a.y + a.h < b.y + b.h ? a.y + a.h : b.y + b.h;
    if (x1 <= x0 || y1 <= y0) {
        return prect(0, 0, 0, 0);
    }
    return prect(x0, y0, x1 - x0, y1 - y0);
}

bool prect_hits(prect_t r, int x, int y)
{
    return x >= r.x && y >= r.y && x < r.x + r.w && y < r.y + r.h;
}

/* ---- pixels --------------------------------------------------------------- */
static inline uint16_t to565(uint32_t rgb)
{
    return (uint16_t)(((rgb >> 8) & 0xF800) | ((rgb >> 5) & 0x07E0) | ((rgb >> 3) & 0x001F));
}

static inline void blend(uint16_t *d, uint32_t argb, unsigned cov /* 0..255 */)
{
    unsigned a = ((argb >> 24) * cov + 127) / 255;
    if (a == 0) {
        return;
    }
    if (a >= 255) {
        *d = to565(argb);
        return;
    }
    unsigned p = *d;
    unsigned dr = (p >> 11) & 31, dg = (p >> 5) & 63, db = p & 31;
    dr = (dr << 3) | (dr >> 2);
    dg = (dg << 2) | (dg >> 4);
    db = (db << 3) | (db >> 2);
    unsigned sr = (argb >> 16) & 255, sg = (argb >> 8) & 255, sb = argb & 255;
    unsigned r = (dr * (255 - a) + sr * a + 127) / 255;
    unsigned gg = (dg * (255 - a) + sg * a + 127) / 255;
    unsigned b = (db * (255 - a) + sb * a + 127) / 255;
    *d = (uint16_t)(((r & 0xF8) << 8) | ((gg & 0xFC) << 3) | (b >> 3));
}

static inline bool clip_box(const pg_t *g, int x, int y, int w, int h, int *x0, int *y0, int *x1, int *y1)
{
    *x0 = x > g->clip.x ? x : g->clip.x;
    *y0 = y > g->clip.y ? y : g->clip.y;
    *x1 = x + w < g->clip.x + g->clip.w ? x + w : g->clip.x + g->clip.w;
    *y1 = y + h < g->clip.y + g->clip.h ? y + h : g->clip.y + g->clip.h;
    return *x1 > *x0 && *y1 > *y0;
}

void pg_fill(pg_t *g, int x, int y, int w, int h, uint32_t argb)
{
    int x0, y0, x1, y1;
    if ((argb >> 24) == 0 || !clip_box(g, x, y, w, h, &x0, &y0, &x1, &y1)) {
        return;
    }
    if ((argb >> 24) == 255) {
        uint16_t c = to565(argb);
        for (int yy = y0; yy < y1; yy++) {
            uint16_t *row = g->px + (size_t)yy * g->stride;
            for (int xx = x0; xx < x1; xx++) {
                row[xx] = c;
            }
        }
        return;
    }
    for (int yy = y0; yy < y1; yy++) {
        uint16_t *row = g->px + (size_t)yy * g->stride;
        for (int xx = x0; xx < x1; xx++) {
            blend(&row[xx], argb, 255);
        }
    }
}

static inline unsigned cov255(float c)
{
    if (c <= 0.f) {
        return 0;
    }
    if (c >= 1.f) {
        return 255;
    }
    return (unsigned)(c * 255.f + 0.5f);
}

static inline float rr_dist(float px, float py, float cx, float cy, float hw, float hh, float r)
{
    float qx = fabsf(px - cx) - (hw - r);
    float qy = fabsf(py - cy) - (hh - r);
    float ox = qx > 0 ? qx : 0, oy = qy > 0 ? qy : 0;
    float inside = qx > qy ? qx : qy;
    return sqrtf(ox * ox + oy * oy) + (inside < 0 ? inside : 0) - r;
}

void pg_rrect(pg_t *g, int x, int y, int w, int h, float r, uint32_t fill, uint32_t stroke, float sw)
{
    int x0, y0, x1, y1;
    if (w <= 0 || h <= 0 || !clip_box(g, x, y, w, h, &x0, &y0, &x1, &y1)) {
        return;
    }
    if ((stroke >> 24) == 0) {
        sw = 0;
    }
    float hw = w * 0.5f, hh = h * 0.5f;
    if (r > hw) {
        r = hw;
    }
    if (r > hh) {
        r = hh;
    }
    float cx = x + hw, cy = y + hh;
    int edge = (int)ceilf(sw) + 1;
    for (int yy = y0; yy < y1; yy++) {
        uint16_t *row = g->px + (size_t)yy * g->stride;
        float py = yy + 0.5f;
        bool band = py > y + r + 1 && py < y + h - r - 1;
        int in0 = x + edge, in1 = x + w - edge;
        for (int xx = x0; xx < x1; xx++) {
            if (band && xx >= in0 && xx < in1 && (yy >= y + edge && yy < y + h - edge)) {
                blend(&row[xx], fill, 255);
                continue;
            }
            float d = rr_dist(xx + 0.5f, py, cx, cy, hw, hh, r);
            unsigned cf = cov255(0.5f - d);
            if (cf == 0) {
                continue;
            }
            blend(&row[xx], fill, cf);
            if (sw > 0) {
                /* Border = outer shape minus the shape inset by sw. */
                float outer = 0.5f - d < 1 ? 0.5f - d : 1;
                float inner = 0.5f - (d + sw);
                inner = inner < 0 ? 0 : inner > 1 ? 1 : inner;
                blend(&row[xx], stroke, cov255(outer - inner));
            }
        }
    }
}

void pg_circle(pg_t *g, float cx, float cy, float r, uint32_t argb)
{
    int x0, y0, x1, y1;
    if (!clip_box(g, (int)floorf(cx - r - 1), (int)floorf(cy - r - 1), (int)ceilf(2 * r + 3), (int)ceilf(2 * r + 3),
                  &x0, &y0, &x1, &y1)) {
        return;
    }
    for (int yy = y0; yy < y1; yy++) {
        uint16_t *row = g->px + (size_t)yy * g->stride;
        for (int xx = x0; xx < x1; xx++) {
            float d = hypotf(xx + 0.5f - cx, yy + 0.5f - cy) - r;
            blend(&row[xx], argb, cov255(0.5f - d));
        }
    }
}

void pg_ring(pg_t *g, float cx, float cy, float r, float width, uint32_t argb)
{
    int x0, y0, x1, y1;
    float ro = r + width * 0.5f;
    if (!clip_box(g, (int)floorf(cx - ro - 1), (int)floorf(cy - ro - 1), (int)ceilf(2 * ro + 3), (int)ceilf(2 * ro + 3),
                  &x0, &y0, &x1, &y1)) {
        return;
    }
    for (int yy = y0; yy < y1; yy++) {
        uint16_t *row = g->px + (size_t)yy * g->stride;
        for (int xx = x0; xx < x1; xx++) {
            float d = fabsf(hypotf(xx + 0.5f - cx, yy + 0.5f - cy) - r) - width * 0.5f;
            blend(&row[xx], argb, cov255(0.5f - d));
        }
    }
}

void pg_capsule(pg_t *g, float ax, float ay, float bx, float by, float hw, uint32_t argb)
{
    float minx = (ax < bx ? ax : bx) - hw - 1, miny = (ay < by ? ay : by) - hw - 1;
    float maxx = (ax > bx ? ax : bx) + hw + 1, maxy = (ay > by ? ay : by) + hw + 1;
    int x0, y0, x1, y1;
    if (!clip_box(g, (int)floorf(minx), (int)floorf(miny), (int)ceilf(maxx - minx) + 1, (int)ceilf(maxy - miny) + 1,
                  &x0, &y0, &x1, &y1)) {
        return;
    }
    float vx = bx - ax, vy = by - ay, len2 = vx * vx + vy * vy;
    for (int yy = y0; yy < y1; yy++) {
        uint16_t *row = g->px + (size_t)yy * g->stride;
        for (int xx = x0; xx < x1; xx++) {
            float px = xx + 0.5f - ax, py = yy + 0.5f - ay;
            float t = len2 > 0 ? (px * vx + py * vy) / len2 : 0;
            t = t < 0 ? 0 : t > 1 ? 1 : t;
            float d = hypotf(px - t * vx, py - t * vy) - hw;
            blend(&row[xx], argb, cov255(0.5f - d));
        }
    }
}

int pg_matrix_size(app_glyph_id_t glyph, int pitch, int cell, bool tile)
{
    return (app_glyphs[glyph].n - 1) * pitch + cell + (tile ? 6 : 0);
}

void pg_matrix(pg_t *g, app_glyph_id_t glyph, int x, int y, int pitch, int cell,
               uint32_t on, uint32_t accent, uint32_t off, bool tile)
{
    const app_glyph_t15 *gl = &app_glyphs[glyph];
    int n = gl->n;
    int size = pg_matrix_size(glyph, pitch, cell, tile);
    if (prect_empty(prect_intersect(prect(x, y, size, size), g->clip))) {
        return;
    }
    int pad = 0;
    if (tile) {
        pad = 3;
        pg_rrect(g, x, y, size, size, (float)((size + 3) / 6), OPQ(0x0C0C0D), OPQ(0x2A2B2E), 1.f);
    }
    for (int r = 0; r < n; r++) {
        const char *row = gl->rows[r];
        for (int c = 0; c < n; c++) {
            int er = r < n - 1 - r ? r : n - 1 - r, ec = c < n - 1 - c ? c : n - 1 - c;
            if (tile && row[c] == '.' && n >= 11 && er + ec < 2) {
                continue;
            }
            uint32_t col = row[c] == '#' ? on : row[c] == 'o' ? accent : off;
            pg_fill(g, x + pad + c * pitch, y + pad + r * pitch, cell, cell, col);
        }
    }
}

/* ---- text ----------------------------------------------------------------- */
static uint32_t utf8_next_bounded(const char **p, const char *end)
{
    const unsigned char *s = (const unsigned char *)*p;
    if (!s || (end && (const char *)s >= end) || s[0] == 0) {
        return 0;
    }
    unsigned char b0 = s[0];
    if (b0 < 0x80) {
        *p += 1;
        return b0;
    }
    uint32_t cp = 0, min_cp = 0;
    int n = 0;
    if (b0 >= 0xC2 && b0 <= 0xDF) {
        cp = b0 & 0x1F;
        min_cp = 0x80;
        n = 2;
    } else if (b0 >= 0xE0 && b0 <= 0xEF) {
        cp = b0 & 0x0F;
        min_cp = 0x800;
        n = 3;
    } else if (b0 >= 0xF0 && b0 <= 0xF4) {
        cp = b0 & 0x07;
        min_cp = 0x10000;
        n = 4;
    } else {
        *p += 1;
        return 0xFFFD;
    }
    for (int i = 1; i < n; i++) {
        if ((end && (const char *)(s + i) >= end) || (s[i] & 0xC0) != 0x80) {
            *p += i;
            return 0xFFFD;
        }
        cp = (cp << 6) | (s[i] & 0x3F);
    }
    *p += n;
    if (cp < min_cp || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) {
        return 0xFFFD;
    }
    return cp;
}

static uint32_t utf8_next(const char **p)
{
    return utf8_next_bounded(p, NULL);
}

static const app_glyph_t *find_glyph(const app_font_t *f, uint32_t cp)
{
    int lo = 0, hi = f->count - 1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        if (f->glyphs[mid].cp == cp) {
            return &f->glyphs[mid];
        }
        if (f->glyphs[mid].cp < cp) {
            lo = mid + 1;
        } else {
            hi = mid - 1;
        }
    }
    return NULL;
}

static float kern(const app_font_t *f, uint32_t a, uint32_t b)
{
    if (!f->kern_count || a > 0xFFFF || b > 0xFFFF || !a) {
        return 0;
    }
    uint32_t key = (a << 16) | b;
    int lo = 0, hi = f->kern_count - 1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        if (f->kern[mid].pair == key) {
            return f->kern[mid].kern_x16 / 16.f;
        }
        if (f->kern[mid].pair < key) {
            lo = mid + 1;
        } else {
            hi = mid - 1;
        }
    }
    return 0;
}

static float ls_px(const prun_t *r)
{
    return r->ls_milli * (float)app_fonts[r->font].size / 1000.f;
}

static float text_width(const prun_t *r, const char *s, const char *end)
{
    if (!s) {
        return 0;
    }
    const app_font_t *f = &app_fonts[r->font];
    float w = 0, ls = ls_px(r);
    uint32_t prev = 0;
    while (*s && (!end || s < end)) {
        uint32_t cp = utf8_next_bounded(&s, end);
        const app_glyph_t *gl = find_glyph(f, cp);
        if (!gl) {
            gl = find_glyph(f, '?');
        }
        w += kern(f, prev, cp) + (gl ? gl->adv_x16 / 16.f : f->size * 0.5f) + ls;
        prev = cp;
    }
    return w;
}

/* PR_NUM geometry: decimal-cell size and gap. */
static void num_metrics(const prun_t *r, int *dot, int *gap)
{
    int size = app_fonts[r->font].size;
    *dot = (int)lroundf(size * 0.13f);
    if (*dot < 4) {
        *dot = 4;
    }
    *gap = (int)lroundf(size * 0.08f);
}

static float run_width(const prun_t *r)
{
    switch (r->kind) {
    case PR_TEXT:
        return text_width(r, r->s, NULL);
    case PR_NUM: {
        if (!r->s) {
            return 0;
        }
        int dot, gap;
        num_metrics(r, &dot, &gap);
        float w = 0;
        const char *s = r->s;
        while (*s) {
            const char *p = s;
            while (*p && *p != '.') {
                p++;
            }
            w += text_width(r, s, p);
            if (*p == '.') {
                w += gap + dot + gap;
                p++;
            }
            s = p;
        }
        return w;
    }
    case PR_SQ:
        return r->size;
    }
    return 0;
}

uint32_t pg_utf8_next(const char **p)
{
    return utf8_next(p);
}

float pg_char_advance(uint8_t font, uint32_t prev, uint32_t cp)
{
    const app_font_t *f = &app_fonts[font];
    const app_glyph_t *gl = find_glyph(f, cp);
    if (!gl) {
        gl = find_glyph(f, '?');
    }
    return kern(f, prev, cp) + (gl ? gl->adv_x16 / 16.f : f->size * 0.5f);
}

const char *pg_wrap(const char *s, const char *end, uint8_t font, float width)
{
    if (!s || !end || s >= end) {
        return s;
    }
    const char *q = s, *brk = NULL;
    float w = 0;
    uint32_t prev = 0;
    while (q < end && *q && *q != '\n') {
        const char *c0 = q;
        uint32_t cp = utf8_next_bounded(&q, end);
        bool cjk = cp >= 0x2E80;
        if (cjk && c0 > s) {
            brk = c0;
        }
        w += pg_char_advance(font, prev, cp);
        if (w > width && c0 > s) {
            return cp == ' ' ? q : brk ? brk : c0;
        }
        if (cp == ' ' || cjk) {
            brk = q;
        }
        prev = cp;
    }
    return q;
}

void pg_blit(pg_t *g, const uint16_t *src, int src_stride, int x, int y, int w, int h)
{
    int x0, y0, x1, y1;
    if (!src || !clip_box(g, x, y, w, h, &x0, &y0, &x1, &y1)) {
        return;
    }
    for (int yy = y0; yy < y1; yy++) {
        memcpy(g->px + (size_t)yy * g->stride + x0, src + (size_t)(yy - y) * src_stride + (x0 - x),
               (size_t)(x1 - x0) * 2);
    }
}

float pg_runs_width(const prun_t *runs, int n)
{
    float w = 0;
    for (int i = 0; i < n; i++) {
        w += runs[i].ml + run_width(&runs[i]);
    }
    return w;
}

static void draw_glyph(pg_t *g, const app_font_t *f, const app_glyph_t *gl, int pen_x, int base_y, uint32_t color)
{
    int gx = pen_x + gl->left, gy = base_y + gl->top;
    int x0, y0, x1, y1;
    if (!gl->w || !clip_box(g, gx, gy, gl->w, gl->h, &x0, &y0, &x1, &y1)) {
        return;
    }
    const uint8_t *bits = f->bitmap + gl->offset;
    for (int yy = y0; yy < y1; yy++) {
        uint16_t *row = g->px + (size_t)yy * g->stride;
        const uint8_t *src = bits + (size_t)(yy - gy) * gl->w;
        for (int xx = x0; xx < x1; xx++) {
            unsigned c = src[xx - gx];
            if (c) {
                blend(&row[xx], color, c);
            }
        }
    }
}

static float draw_string(pg_t *g, const prun_t *r, const char *s, const char *end, float pen, int base_y)
{
    if (!s) {
        return pen;
    }
    const app_font_t *f = &app_fonts[r->font];
    float ls = ls_px(r);
    uint32_t prev = 0;
    while (*s && (!end || s < end)) {
        uint32_t cp = utf8_next_bounded(&s, end);
        const app_glyph_t *gl = find_glyph(f, cp);
        if (!gl) {
            gl = find_glyph(f, '?');
        }
        pen += kern(f, prev, cp);
        prev = cp;
        if (gl) {
            draw_glyph(g, f, gl, (int)lroundf(pen), base_y, r->color);
            pen += gl->adv_x16 / 16.f;
        } else {
            pen += f->size * 0.5f;
        }
        pen += ls;
    }
    return pen;
}

void pg_text(pg_t *g, int x, int y, int w, int h, const prun_t *runs, int n, palign_t align)
{
    if (prect_empty(prect_intersect(prect(x, y, w, h), g->clip))) {
        return;
    }
    /* Chromium layout of the design: an inline-flex row of runs, baseline
     * aligned, each text run a 1.15em line box; square cells centred unless
     * they sit on the baseline. The row is centred vertically in the box. */
    float bmax = 0, below = 0, centred = 0;
    for (int i = 0; i < n; i++) {
        const prun_t *r = &runs[i];
        if (r->kind == PR_TEXT || r->kind == PR_NUM) {
            const app_font_t *f = &app_fonts[r->font];
            float lh = 1.15f * f->size;
            float b = (lh - (f->ascent + f->descent)) * 0.5f + f->ascent;
            bmax = b > bmax ? b : bmax;
            below = lh - b > below ? lh - b : below;
        } else if (r->kind == PR_SQ && r->arg) {
            bmax = r->size > bmax ? r->size : bmax;
        } else {
            float hgt = (float)r->size;
            centred = hgt > centred ? hgt : centred;
        }
    }
    float rowh = bmax + below > centred ? bmax + below : centred;
    float top = y + (h - rowh) * 0.5f;
    int base_y = (int)lroundf(top) + (int)floorf(bmax); // Chromium snaps the row, then the baseline
    float total = pg_runs_width(runs, n);
    if (s_overflow_hook && total > w + 0.5f) {
        const char *first = "";
        for (int i = 0; i < n; i++) {
            if (runs[i].s) {
                first = runs[i].s;
                break;
            }
        }
        s_overflow_hook(x, y, w, total, first);
    }
    float pen = align == PA_LEFT ? x : align == PA_CENTER ? x + (w - total) * 0.5f : x + w - total;

    pg_t clipped = *g;
    clipped.clip = prect_intersect(g->clip, prect(x, y, w, h));
    for (int i = 0; i < n; i++) {
        const prun_t *r = &runs[i];
        pen += r->ml;
        switch (r->kind) {
        case PR_TEXT:
            pen = draw_string(&clipped, r, r->s, NULL, pen, base_y);
            break;
        case PR_NUM: {
            if (!r->s) {
                break;
            }
            int dot, gap;
            num_metrics(r, &dot, &gap);
            const char *s = r->s;
            while (*s) {
                const char *p = s;
                while (*p && *p != '.') {
                    p++;
                }
                pen = draw_string(&clipped, r, s, p, pen, base_y);
                if (*p == '.') {
                    pen += gap;
                    pg_fill(&clipped, (int)lroundf(pen), base_y - dot, dot, dot, r->color);
                    pen += dot + gap;
                    p++;
                }
                s = p;
            }
            break;
        }
        case PR_SQ: {
            int sx = (int)lroundf(pen);
            int sy = r->arg ? base_y - r->size : (int)lroundf(top + (rowh - r->size) * 0.5f);
            if (r->ring >> 24) {
                pg_fill(&clipped, sx - 4, sy - 4, r->size + 8, r->size + 8, r->ring);
                pg_fill(&clipped, sx - 2, sy - 2, r->size + 4, r->size + 4, OPQ(0x000000));
            }
            pg_fill(&clipped, sx, sy, r->size, r->size, r->color);
            pen += r->size;
            break;
        }
        }
    }
}
