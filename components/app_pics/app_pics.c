// SPDX-License-Identifier: Apache-2.0
#include "app_pics.h"

#include <math.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

#include "esp_cache.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "app_jpeg.h"
#include "app_types.h"
#include "usbh_msc.h"

static const char *TAG = "app_pics";

#define ENTRIES 24
#define CACHE_BYTES (4u * 1024u * 1024u)
#define FILE_MAX (6u * 1024u * 1024u)
/* The hardware decoder writes the whole picture; bigger ones would need a
 * scaling software decoder. */
#define PIXELS_MAX (2048u * 1600u)
#define COVER_MAX 200
#define PLACEHOLDER 0x161616

typedef enum { E_FREE = 0, E_QUEUED, E_READY, E_FAILED } estate_t;

typedef struct {
    char path[APP_PATH_MAX + sizeof(USBH_DRIVE_PATH)];
    int16_t w, h;
    uint8_t state;
    uint32_t seq;
    uint32_t used; /* last asked, for eviction and the queue order */
    uint16_t *px;
    size_t bytes;
} entry_t;

static struct {
    entry_t e[ENTRIES];
    SemaphoreHandle_t lock;
    TaskHandle_t task;
    atomic_ushort gen;
    size_t bytes;
    uint32_t clock;
    uint32_t seq;
    uint16_t drive_gen;
} s;

/* ---- fitting --------------------------------------------------------------------- */
static void soft_fit(const uint16_t *src, int stride, int w, int h, uint16_t *dst, int dw, int dh, bool cover,
                     bool mirror)
{
    float t = cover ? fmaxf((float)dw / w, (float)dh / h) : fminf((float)dw / w, (float)dh / h);
    int ow = cover ? dw : (int)(w * t), oh = cover ? dh : (int)(h * t);
    int ox = (dw - ow) / 2, oy = (dh - oh) / 2;
    float inv = 1.f / t;
    float sx0 = cover ? (w - dw * inv) / 2 : 0, sy0 = cover ? (h - dh * inv) / 2 : 0;
    for (int y = 0; y < oh; y++) {
        int sy = (int)(sy0 + (y + 0.5f) * inv);
        sy = sy < 0 ? 0 : sy >= h ? h - 1 : sy;
        uint16_t *row = dst + (size_t)(oy + y) * dw + ox;
        for (int x = 0; x < ow; x++) {
            int sx = (int)(sx0 + (x + 0.5f) * inv);
            sx = sx < 0 ? 0 : sx >= w ? w - 1 : sx;
            row[mirror ? ow - 1 - x : x] = src[(size_t)sy * stride + sx];
        }
    }
}

esp_err_t app_pics_fit(const uint16_t *src, int stride, int rows, int w, int h, uint16_t *dst, size_t cap, int dw,
                        int dh, bool cover, bool mirror)
{
    if (!src || !dst || stride <= 0 || rows <= 0 || w <= 0 || h <= 0 || dw <= 0 || dh <= 0 ||
        w > stride || h > rows || (uint64_t)dw * (uint64_t)dh * 2ULL > (uint64_t)cap) {
        return ESP_ERR_INVALID_ARG;
    }
    const size_t dst_bytes = (size_t)dw * (size_t)dh * 2U;
    float t = cover ? fmaxf((float)dw / w, (float)dh / h) : fminf((float)dw / w, (float)dh / h);
    /* the PPA scales in 1/16 steps from 1/16 to 15 15/16 */
    int q = cover ? (int)ceilf(t * 16.f - 0.001f) : (int)floorf(t * 16.f + 0.001f);
    if (q < 1 || q > 255) {
        if (!cover) {
            memset(dst, 0, dst_bytes);
        }
        soft_fit(src, stride, w, h, dst, dw, dh, cover, mirror);
        return ESP_OK;
    }
    float sc = q / 16.f;
    int bw = w, bh = h;
    if (cover) {
        bw = (int)(dw / sc);
        bh = (int)(dh / sc);
        bw = bw > w ? w : bw;
        bh = bh > h ? h : bh;
    }
    int ow = (int)(bw * sc), oh = (int)(bh * sc);
    while (ow > dw && bw > 1) {
        ow = (int)(--bw * sc);
    }
    while (oh > dh && bh > 1) {
        oh = (int)(--bh * sc);
    }
    if (bw < 1 || bh < 1 || ow > dw || oh > dh) {
        if (!cover) {
            memset(dst, 0, dst_bytes);
        }
        soft_fit(src, stride, w, h, dst, dw, dh, cover, mirror);
        return ESP_OK;
    }
    if (!cover || ow < dw || oh < dh) {
        /* PPA SRM invalidates (M2C) full output rows; flush CPU zeroes to PSRAM first
         * so pillarbox/letterbox borders (or 1/16-quantized cover edges) are not
         * discarded back to stale PSRAM bytes. */
        memset(dst, 0, dst_bytes);
        esp_cache_msync(dst, dst_bytes, ESP_CACHE_MSYNC_FLAG_DIR_C2M | ESP_CACHE_MSYNC_FLAG_UNALIGNED);
    }
    return app_ppa_fit(src, stride, rows, (w - bw) / 2, (h - bh) / 2, bw, bh, dst, cap, dw, dh, (dw - ow) / 2,
                        (dh - oh) / 2, sc, mirror);
}

/* ---- cache ------------------------------------------------------------------------- */
static entry_t *find(const char *path, int w, int h)
{
    for (int i = 0; i < ENTRIES; i++) {
        entry_t *e = &s.e[i];
        if (e->state != E_FREE && e->w == w && e->h == h && strcmp(e->path, path) == 0) {
            return e;
        }
    }
    return NULL;
}

static void drop(entry_t *e)
{
    heap_caps_free(e->px);
    s.bytes -= e->bytes;
    memset(e, 0, sizeof(*e));
}

/* Least recently asked entry that is not queued. */
static entry_t *victim(void)
{
    entry_t *v = NULL;
    for (int i = 0; i < ENTRIES; i++) {
        entry_t *e = &s.e[i];
        if (e->state == E_FREE) {
            return e;
        }
        if (e->state != E_QUEUED && (!v || e->used < v->used)) {
            v = e;
        }
    }
    return v;
}

static bool is_drive_path(const char *path)
{
    return path && strncmp(path, USBH_DRIVE_PATH "/", sizeof(USBH_DRIVE_PATH)) == 0;
}

static void drop_drive_locked(void)
{
    for (int i = 0; i < ENTRIES; i++) {
        if (s.e[i].state != E_FREE && is_drive_path(s.e[i].path)) {
            drop(&s.e[i]);
        }
    }
}

bool app_pics_paint(const char *path, pg_t *g, prect_t r)
{
    if (!s.lock || !path || !path[0] || r.w <= 0 || r.h <= 0) {
        return false;
    }
    usbh_drive_info_t di = {0};
    if (is_drive_path(path)) {
        usbh_drive_info(&di);
    }
    xSemaphoreTake(s.lock, portMAX_DELAY);
    if (is_drive_path(path) && di.gen != s.drive_gen) {
        drop_drive_locked();
        s.drive_gen = di.gen;
    }
    entry_t *e = find(path, r.w, r.h);
    bool ok = true;
    if (!e) {
        e = victim();
        if (e) {
            if (e->state != E_FREE) {
                drop(e);
            }
            snprintf(e->path, sizeof(e->path), "%s", path);
            e->w = r.w;
            e->h = r.h;
            e->seq = ++s.seq;
            e->state = E_QUEUED;
            xTaskNotifyGive(s.task);
        }
    }
    if (e) {
        e->used = ++s.clock;
    }
    if (e && e->state == E_READY) {
        pg_blit(g, e->px, r.w, r.x, r.y, r.w, r.h);
    } else if (e && e->state == E_FAILED) {
        ok = false;
    } else {
        pg_fill(g, r.x, r.y, r.w, r.h, OPQ(PLACEHOLDER));
    }
    xSemaphoreGive(s.lock);
    return ok;
}

void app_pics_forget(const char *path)
{
    if (!s.lock || !path || !path[0]) {
        return;
    }
    size_t len = strlen(path);
    xSemaphoreTake(s.lock, portMAX_DELAY);
    for (int i = 0; i < ENTRIES; i++) {
        if (s.e[i].state != E_FREE && strncmp(s.e[i].path, path, len) == 0 &&
            (s.e[i].path[len] == '\0' || s.e[i].path[len] == '/')) {
            drop(&s.e[i]);
        }
    }
    xSemaphoreGive(s.lock);
}

uint16_t app_pics_gen(void)
{
    return s.gen;
}

/* ---- worker ------------------------------------------------------------------------ */
/* Drive files in bracketed chunks, so browsing the drive meanwhile waits for
 * one chunk at most. */
#define DRIVE_CHUNK (32 * 1024)

static uint8_t *read_file(const char *path, size_t *len)
{
    bool drive = is_drive_path(path);
    struct stat st = {0};
    usbh_drive_info_t di = {0};
    bool ok = !drive || usbh_drive_begin();
    if (drive && ok) {
        usbh_drive_info(&di);
    }
    ok = ok && stat(path, &st) == 0 && st.st_size > 4 && (size_t)st.st_size <= FILE_MAX;
    uint8_t *buf = ok ? heap_caps_malloc((size_t)st.st_size, MALLOC_CAP_SPIRAM) : NULL;
    if (drive) {
        usbh_drive_end();
    }
    if (!buf) {
        return NULL;
    }
    size_t got = 0, size = (size_t)st.st_size;
    if (!drive) {
        FILE *f = fopen(path, "rb");
        if (f) {
            got = fread(buf, 1, size, f);
            if (ferror(f)) {
                got = 0;
            }
            fclose(f);
        }
    } else {
        /* Never keep a drive FILE* open across usbh_drive_end(): an unplug can
         * unregister the VFS between chunks and let another subsystem reuse the fd. */
        while (got < size) {
            size_t want = size - got > DRIVE_CHUNK ? DRIVE_CHUNK : size - got;
            size_t n = 0;
            bool mounted = usbh_drive_begin();
            usbh_drive_info_t cur = {0};
            if (mounted) {
                usbh_drive_info(&cur);
            }
            if (mounted && cur.gen == di.gen) {
                FILE *f = fopen(path, "rb");
                if (f) {
                    if (fseek(f, (long)got, SEEK_SET) == 0) {
                        n = fread(buf + got, 1, want, f);
                        if (ferror(f)) {
                            n = 0;
                        }
                    }
                    fclose(f);
                }
            }
            usbh_drive_end();
            got += n;
            if (n < want) {
                break;
            }
        }
    }
    if (got != size) {
        heap_caps_free(buf);
        return NULL;
    }
    *len = got;
    return buf;
}

/* Decodes path fitted into w x h; returns the pixels or NULL. */
static uint16_t *decode(const char *path, int w, int h, size_t *bytes)
{
    size_t len = 0;
    uint8_t *jpg = read_file(path, &len);
    if (!jpg) {
        return NULL;
    }
    uint16_t *out = NULL, *dec = NULL;
    int pw = 0, ph = 0, stride = 0, rows = 0;
    if (app_jpeg_info(jpg, len, &pw, &ph) == ESP_OK && pw > 0 && ph > 0 && (uint64_t)pw * (uint64_t)ph <= PIXELS_MAX) {
        size_t cap = 0;
        dec = app_jpeg_alloc_decoded((size_t)(pw + 16) * (size_t)(ph + 16) * 2U, &cap);
        if (dec && app_jpeg_decode_rgb565(jpg, len, dec, cap, &pw, &ph, &stride, &rows) == ESP_OK) {
            out = app_jpeg_alloc_decoded((size_t)w * (size_t)h * 2U, bytes);
            bool cover = w <= COVER_MAX && h <= COVER_MAX;
            if (out && app_pics_fit(dec, stride, rows, pw, ph, out, *bytes, w, h, cover, false) != ESP_OK) {
                heap_caps_free(out);
                out = NULL;
            }
        }
    }
    heap_caps_free(dec);
    heap_caps_free(jpg);
    return out;
}

static void pics_task(void *arg)
{
    for (;;) {
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(1000));
        for (;;) {
            /* the newest request first: the one on screen now */
            char path[APP_PATH_MAX + sizeof(USBH_DRIVE_PATH)];
            int w = 0, h = 0;
            uint32_t seq = 0;
            xSemaphoreTake(s.lock, portMAX_DELAY);
            entry_t *job = NULL;
            for (int i = 0; i < ENTRIES; i++) {
                if (s.e[i].state == E_QUEUED && (!job || s.e[i].used > job->used)) {
                    job = &s.e[i];
                }
            }
            if (job) {
                snprintf(path, sizeof(path), "%s", job->path);
                w = job->w;
                h = job->h;
                seq = job->seq;
            }
            xSemaphoreGive(s.lock);
            if (!job) {
                break;
            }
            int64_t t0 = esp_timer_get_time();
            size_t bytes = 0;
            uint16_t *px = decode(path, w, h, &bytes);
            xSemaphoreTake(s.lock, portMAX_DELAY);
            if (job->state == E_QUEUED && job->seq == seq && strcmp(job->path, path) == 0) {
                /* evict until it fits */
                while (px && s.bytes + bytes > CACHE_BYTES) {
                    entry_t *v = NULL;
                    for (int i = 0; i < ENTRIES; i++) {
                        if (s.e[i].state == E_READY && (!v || s.e[i].used < v->used)) {
                            v = &s.e[i];
                        }
                    }
                    if (!v) {
                        break;
                    }
                    drop(v);
                }
                job->px = px;
                job->bytes = px ? bytes : 0;
                job->state = px ? E_READY : E_FAILED;
                s.bytes += job->bytes;
                px = NULL;
            }
            xSemaphoreGive(s.lock);
            heap_caps_free(px);
            s.gen++;
            ESP_LOGD(TAG, "%s %dx%d in %d ms", path, w, h, (int)((esp_timer_get_time() - t0) / 1000));
        }
    }
}

esp_err_t app_pics_start(void)
{
    ESP_RETURN_ON_ERROR(app_jpeg_init(), TAG, "jpeg");
    s.lock = xSemaphoreCreateMutex();
    ESP_RETURN_ON_FALSE(s.lock, ESP_ERR_NO_MEM, TAG, "lock");
    /* PSRAM stack: this task must never write flash (NVS) or DMA from its stack. */
    ESP_RETURN_ON_FALSE(xTaskCreatePinnedToCoreWithCaps(pics_task, "app_pics", 8192, NULL, 3, &s.task, 1,
                                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) == pdPASS,
                        ESP_ERR_NO_MEM, TAG, "task");
    return ESP_OK;
}
