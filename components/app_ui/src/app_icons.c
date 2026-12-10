// SPDX-License-Identifier: Apache-2.0
#include "app_icons.h"

#include <stddef.h>
#include <string.h>

#include "app_icons_data.h"

/* All shipped UI icons are 48px masks; two source scanlines keep transient
 * stack use bounded to 96 bytes. */
#define MAX_ICON_WIDTH 48

static const app_icon_asset_t *find_asset(const char *name)
{
    if (!name) {
        return NULL;
    }
    for (unsigned i = 0; i < app_icon_asset_count; i++) {
        if (strcmp(name, app_icon_assets[i].name) == 0) {
            return &app_icon_assets[i];
        }
    }
    return NULL;
}

static void decode_row(const app_icon_asset_t *asset, unsigned y, uint8_t *out)
{
    const uint8_t *p = asset->rle + asset->rows[y];
    const uint8_t *end = asset->rle + asset->rows[y + 1];
    unsigned x = 0;
    while (p < end) {
        unsigned length = *p++;
        uint8_t value = *p++;
        memset(out + x, value, length);
        x += length;
    }
}

static void blend_pixel(uint16_t *dst, uint32_t rgb, unsigned alpha)
{
    if (!alpha)
        return;
    if (alpha == 255) {
        *dst = (uint16_t)(((rgb >> 8) & 0xf800) | ((rgb >> 5) & 0x07e0) | ((rgb >> 3) & 0x001f));
        return;
    }
    unsigned p = *dst, r = (p >> 11) & 31, g = (p >> 5) & 63, b = p & 31;
    r = (r << 3) | (r >> 2);
    g = (g << 2) | (g >> 4);
    b = (b << 3) | (b >> 2);
    r = (r * (255 - alpha) + ((rgb >> 16) & 255) * alpha + 127) / 255;
    g = (g * (255 - alpha) + ((rgb >> 8) & 255) * alpha + 127) / 255;
    b = (b * (255 - alpha) + (rgb & 255) * alpha + 127) / 255;
    *dst = (uint16_t)(((r & 0xf8) << 8) | ((g & 0xfc) << 3) | (b >> 3));
}

static void draw_mask(pg_t *g, const app_icon_asset_t *asset, int x, int y, int size, uint32_t rgb, unsigned opacity)
{
    if (!g || !asset || size <= 0 || asset->width > MAX_ICON_WIDTH)
        return;
    prect_t clip = prect_intersect(g->clip, prect(x, y, size, size));
    if (prect_empty(clip))
        return;
    uint8_t first[MAX_ICON_WIDTH], second[MAX_ICON_WIDTH];
    for (int yy = clip.y; yy < clip.y + clip.h; yy++) {
        int sy = ((2 * (yy - y) + 1) * asset->height * 128) / size - 128;
        sy = sy < 0 ? 0 : sy;
        int max_y = (asset->height - 1) * 256;
        sy = sy > max_y ? max_y : sy;
        int row = sy >> 8, fy = sy & 255;
        decode_row(asset, (unsigned)row, first);
        decode_row(asset, (unsigned)(row + 1 < asset->height ? row + 1 : row), second);
        uint16_t *dst = g->px + (size_t)yy * g->stride;
        for (int xx = clip.x; xx < clip.x + clip.w; xx++) {
            int sx = ((2 * (xx - x) + 1) * asset->width * 128) / size - 128;
            sx = sx < 0 ? 0 : sx;
            int max_x = (asset->width - 1) * 256;
            sx = sx > max_x ? max_x : sx;
            int col = sx >> 8, fx = sx & 255;
            int next = col + 1 < asset->width ? col + 1 : col;
            unsigned a = first[col] * (256 - fx) + first[next] * fx;
            unsigned b = second[col] * (256 - fx) + second[next] * fx;
            unsigned cov = (a * (256 - fy) + b * fy + 32768) >> 16;
            blend_pixel(dst + xx, rgb, (cov * opacity + 127) / 255);
        }
    }
}

void app_icon(pg_t *g, const char *name, int x, int y, int size, uint32_t rgb)
{
    const app_icon_asset_t *asset = find_asset(name);
    if (!asset)
        asset = find_asset("info");
    draw_mask(g, asset, x, y, size, rgb, 255);
}
