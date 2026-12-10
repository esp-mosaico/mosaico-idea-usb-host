// SPDX-License-Identifier: Apache-2.0
#include "app_cam.h"

#include <errno.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "app_jpeg.h"
#include "app_pics.h"
#include "app_store.h"
#include "usbh_camera.h"

static const char *TAG = "app_cam";

#define VIEW_MAX (PG_W * PG_H)
#define CAM_PIXELS_MAX (2048ULL * 1600ULL)
#define LIVE_US (1500 * 1000)
#define YUY2_QUALITY 90
#define JPEG_OUT_CAP (512 * 1024)
#define DHT_SIZE 420

static struct {
    TaskHandle_t task;
    portMUX_TYPE mux;
    usbh_frame_t pending;
    bool has_pending;
    atomic_bool want, streaming;
    atomic_int want_stream;
    atomic_bool started, err;
    int started_stream;
    /* decoded picture */
    uint16_t *dec;
    size_t dec_cap;
    uint8_t *fixed; /* a frame with the standard Huffman tables put in */
    size_t fixed_cap;
    uint8_t *jpg;   /* YUY2 photos */
    size_t jpg_cap;
    /* the picture for the UI, double buffered */
    SemaphoreHandle_t view_lock;
    uint16_t *view[2];
    size_t view_cap;
    int16_t view_w[2], view_h[2];
    int ready;
    atomic_int req_w, req_h;
    atomic_bool req_mirror;
    atomic_uint gen;
    atomic_uint received, decode_failed, saved, save_failed, frame_bytes;
    atomic_bool frame_eoi;
    atomic_llong last_frame_us;
    int64_t fps_since;
    unsigned fps_frames;
    atomic_uchar fps;
    /* photos and time-lapse */
    atomic_bool shoot, shoot_mirror;
    atomic_bool lapse_on;
    atomic_uchar lapse_every;
    atomic_ushort lapse_frames;
    char lapse_name[APP_FILE_NAME];
    int64_t lapse_next;
    atomic_bool lapse_open;
} c = {.mux = portMUX_INITIALIZER_UNLOCKED, .ready = -1};

/* ---- MJPEG without Huffman tables (JPEG Annex K.3) ----------------------------- */
static const uint8_t k_bits_dc[16] = {0, 1, 5, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0, 0, 0};
static const uint8_t k_bits_dc_c[16] = {0, 3, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0};
static const uint8_t k_vals_dc[12] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11};
static const uint8_t k_bits_ac[16] = {0, 2, 1, 3, 3, 2, 4, 3, 5, 5, 4, 4, 0, 0, 1, 0x7d};
static const uint8_t k_vals_ac[162] = {
    0x01, 0x02, 0x03, 0x00, 0x04, 0x11, 0x05, 0x12, 0x21, 0x31, 0x41, 0x06, 0x13, 0x51, 0x61, 0x07, 0x22, 0x71,
    0x14, 0x32, 0x81, 0x91, 0xa1, 0x08, 0x23, 0x42, 0xb1, 0xc1, 0x15, 0x52, 0xd1, 0xf0, 0x24, 0x33, 0x62, 0x72,
    0x82, 0x09, 0x0a, 0x16, 0x17, 0x18, 0x19, 0x1a, 0x25, 0x26, 0x27, 0x28, 0x29, 0x2a, 0x34, 0x35, 0x36, 0x37,
    0x38, 0x39, 0x3a, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48, 0x49, 0x4a, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59,
    0x5a, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68, 0x69, 0x6a, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7a, 0x83,
    0x84, 0x85, 0x86, 0x87, 0x88, 0x89, 0x8a, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99, 0x9a, 0xa2, 0xa3,
    0xa4, 0xa5, 0xa6, 0xa7, 0xa8, 0xa9, 0xaa, 0xb2, 0xb3, 0xb4, 0xb5, 0xb6, 0xb7, 0xb8, 0xb9, 0xba, 0xc2, 0xc3,
    0xc4, 0xc5, 0xc6, 0xc7, 0xc8, 0xc9, 0xca, 0xd2, 0xd3, 0xd4, 0xd5, 0xd6, 0xd7, 0xd8, 0xd9, 0xda, 0xe1, 0xe2,
    0xe3, 0xe4, 0xe5, 0xe6, 0xe7, 0xe8, 0xe9, 0xea, 0xf1, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8, 0xf9, 0xfa,
};
static const uint8_t k_bits_ac_c[16] = {0, 2, 1, 2, 4, 4, 3, 4, 7, 5, 4, 4, 0, 1, 2, 0x77};
static const uint8_t k_vals_ac_c[162] = {
    0x00, 0x01, 0x02, 0x03, 0x11, 0x04, 0x05, 0x21, 0x31, 0x06, 0x12, 0x41, 0x51, 0x07, 0x61, 0x71, 0x13, 0x22,
    0x32, 0x81, 0x08, 0x14, 0x42, 0x91, 0xa1, 0xb1, 0xc1, 0x09, 0x23, 0x33, 0x52, 0xf0, 0x15, 0x62, 0x72, 0xd1,
    0x0a, 0x16, 0x24, 0x34, 0xe1, 0x25, 0xf1, 0x17, 0x18, 0x19, 0x1a, 0x26, 0x27, 0x28, 0x29, 0x2a, 0x35, 0x36,
    0x37, 0x38, 0x39, 0x3a, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48, 0x49, 0x4a, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58,
    0x59, 0x5a, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68, 0x69, 0x6a, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7a,
    0x82, 0x83, 0x84, 0x85, 0x86, 0x87, 0x88, 0x89, 0x8a, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99, 0x9a,
    0xa2, 0xa3, 0xa4, 0xa5, 0xa6, 0xa7, 0xa8, 0xa9, 0xaa, 0xb2, 0xb3, 0xb4, 0xb5, 0xb6, 0xb7, 0xb8, 0xb9, 0xba,
    0xc2, 0xc3, 0xc4, 0xc5, 0xc6, 0xc7, 0xc8, 0xc9, 0xca, 0xd2, 0xd3, 0xd4, 0xd5, 0xd6, 0xd7, 0xd8, 0xd9, 0xda,
    0xe2, 0xe3, 0xe4, 0xe5, 0xe6, 0xe7, 0xe8, 0xe9, 0xea, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8, 0xf9, 0xfa,
};

static size_t put_table(uint8_t *p, uint8_t id, const uint8_t bits[16], const uint8_t *vals, size_t n)
{
    p[0] = id;
    memcpy(p + 1, bits, 16);
    memcpy(p + 17, vals, n);
    return 17 + n;
}

static size_t make_dht(uint8_t *p)
{
    size_t n = 4;
    n += put_table(p + n, 0x00, k_bits_dc, k_vals_dc, sizeof(k_vals_dc));
    n += put_table(p + n, 0x10, k_bits_ac, k_vals_ac, sizeof(k_vals_ac));
    n += put_table(p + n, 0x01, k_bits_dc_c, k_vals_dc, sizeof(k_vals_dc));
    n += put_table(p + n, 0x11, k_bits_ac_c, k_vals_ac_c, sizeof(k_vals_ac_c));
    p[0] = 0xFF;
    p[1] = 0xC4;
    p[2] = (uint8_t)((n - 2) >> 8);
    p[3] = (uint8_t)(n - 2);
    return n;
}

/* Offset of SOS when the frame has no DHT before it; 0 when it has one (or
 * is not a JPEG USB Host understands). */
static size_t dht_missing(const uint8_t *j, size_t len)
{
    size_t i = 2;
    while (i + 2 <= len) {
        if (j[i] != 0xFF) {
            return 0;
        }
        size_t marker_pos = i;
        while (i < len && j[i] == 0xFF) {
            i++;
        }
        if (i >= len) {
            return 0;
        }
        uint8_t m = j[i++];
        if (m == 0xC4) {
            return 0;
        }
        if (m == 0xDA) {
            return marker_pos;
        }
        if (m == 0x00 || m == 0x01 || (m >= 0xD0 && m <= 0xD9)) {
            continue;
        }
        if (i + 2 > len) {
            return 0;
        }
        size_t seg = ((size_t)j[i] << 8) | j[i + 1];
        if (seg < 2 || seg > len - i) {
            return 0;
        }
        i += seg;
    }
    return 0;
}

/* The frame as a complete JPEG: itself, or a copy with the tables put in. */
static const uint8_t *complete_jpeg(const uint8_t *j, size_t len, size_t *out_len)
{
    if (!j || len <= 4) {
        *out_len = 0;
        return NULL;
    }
    size_t sos = j[0] == 0xFF && j[1] == 0xD8 ? dht_missing(j, len) : 0;
    if (!sos) {
        *out_len = len;
        return j;
    }
    if (c.fixed_cap < len + DHT_SIZE) {
        heap_caps_free(c.fixed);
        c.fixed_cap = len + DHT_SIZE + 64 * 1024;
        c.fixed = heap_caps_malloc(c.fixed_cap, MALLOC_CAP_SPIRAM);
        if (!c.fixed) {
            c.fixed_cap = 0;
            *out_len = 0;
            return NULL;
        }
    }
    memcpy(c.fixed, j, sos);
    size_t n = make_dht(c.fixed + sos);
    memcpy(c.fixed + sos + n, j + sos, len - sos);
    *out_len = len + n;
    return c.fixed;
}

/* ---- pictures ------------------------------------------------------------------ */
static inline uint16_t yuv565(int y, int u, int v)
{
    int cc = y - 16, d = u - 128, e = v - 128;
    int r = (298 * cc + 409 * e + 128) >> 8;
    int g = (298 * cc - 100 * d - 208 * e + 128) >> 8;
    int b = (298 * cc + 516 * d + 128) >> 8;
    r = r < 0 ? 0 : r > 255 ? 255 : r;
    g = g < 0 ? 0 : g > 255 ? 255 : g;
    b = b < 0 ? 0 : b > 255 ? 255 : b;
    return (uint16_t)(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3));
}

static void yuy2_to_rgb565(const uint8_t *src, int w, int h, uint16_t *dst)
{
    for (int i = 0, n = w * h / 2; i < n; i++, src += 4) {
        dst[2 * i] = yuv565(src[0], src[1], src[3]);
        dst[2 * i + 1] = yuv565(src[2], src[1], src[3]);
    }
}

static bool ensure(uint16_t **buf, size_t *cap, size_t need)
{
    if (!need) {
        return false;
    }
    if (*cap >= need && *buf) {
        return true;
    }
    heap_caps_free(*buf);
    *buf = app_jpeg_alloc_decoded(need, cap);
    if (!*buf) {
        *cap = 0;
    }
    return *buf != NULL;
}

static void flip_rgb565_x(uint16_t *px, int stride, int w, int h)
{
    for (int y = 0; y < h; y++) {
        uint16_t *row = px + (size_t)y * (size_t)stride;
        for (int l = 0, r = w - 1; l < r; l++, r--) {
            uint16_t tmp = row[l];
            row[l] = row[r];
            row[r] = tmp;
        }
    }
}

static bool save(const char *path, const uint8_t *data, size_t len)
{
    FILE *f = fopen(path, "wb");
    if (!f) {
        return false;
    }
    bool ok = fwrite(data, 1, len, f) == len;
    ok &= fclose(f) == 0;
    if (!ok) {
        unlink(path);
    } else {
        app_store_grew((int64_t)len);
    }
    return ok;
}

/* The frame as a JPEG file: MJPEG as sent (tables put in), YUY2 or mirrored encoded. */
static bool save_frame(const char *path, const usbh_frame_t *f, const uint8_t *j, size_t jlen, bool decoded, int w,
                       int h, int stride, bool mirror)
{
    if (!decoded) {
        return false;
    }
    if (f->jpeg && !mirror) {
        return j && jlen > 4 && save(path, j, jlen);
    }
    size_t size = 0;
    if (!c.dec || w <= 0 || h <= 0 || stride < w) {
        return false;
    }
    if (!c.jpg) {
        c.jpg = app_jpeg_alloc(JPEG_OUT_CAP, true, &c.jpg_cap);
    }
    if (!c.jpg) {
        return false;
    }
    uint16_t *src = c.dec;
    uint16_t *packed = NULL;
    if (stride != w) {
        size_t got = 0;
        packed = app_jpeg_alloc((size_t)w * (size_t)h * 2U, false, &got);
        if (!packed) {
            return false;
        }
        for (int y = 0; y < h; y++) {
            uint16_t *dst_row = packed + (size_t)y * (size_t)w;
            const uint16_t *src_row = c.dec + (size_t)y * (size_t)stride;
            if (mirror) {
                for (int x = 0; x < w; x++) {
                    dst_row[x] = src_row[w - 1 - x];
                }
            } else {
                memcpy(dst_row, src_row, (size_t)w * 2U);
            }
        }
        src = packed;
    } else if (mirror) {
        flip_rgb565_x(c.dec, stride, w, h);
    }
    bool ok = app_jpeg_encode_rgb565(src, w, h, YUY2_QUALITY, false, c.jpg, c.jpg_cap, &size) == ESP_OK &&
              size && save(path, c.jpg, size);
    if (packed) {
        heap_caps_free(packed);
    } else if (mirror) {
        flip_rgb565_x(c.dec, stride, w, h);
    }
    return ok;
}

static void shoot(const usbh_frame_t *f, const uint8_t *j, size_t jlen, bool decoded, int w, int h, int stride,
                  bool mirror)
{
    char name[APP_FILE_NAME], path[APP_PATH_MAX];
    if (!app_store_new_name(PM_PHOTO, name, sizeof(name))) {
        atomic_fetch_add(&c.save_failed, 1);
        return;
    }
    app_store_path(PM_PHOTO, name, path, sizeof(path));
    if (save_frame(path, f, j, jlen, decoded, w, h, stride, mirror)) {
        atomic_fetch_add(&c.saved, 1);
        ESP_LOGI(TAG, "photo %s (%ux%u)", name, f->w, f->h);
        app_store_changed(PM_PHOTO, name);
    } else {
        atomic_fetch_add(&c.save_failed, 1);
        ESP_LOGW(TAG, "photo not saved");
    }
}

static void lapse_frame(const usbh_frame_t *f, const uint8_t *j, size_t jlen, bool decoded, int w, int h, int stride)
{
    char dir[APP_PATH_MAX], path[APP_PATH_MAX + 16];
    app_store_path(PM_LAPSE, c.lapse_name, dir, sizeof(dir));
    snprintf(path, sizeof(path), "%s/F%04u.jpg", dir, (unsigned)c.lapse_frames + 1);
    if (save_frame(path, f, j, jlen, decoded, w, h, stride, false)) {
        c.lapse_frames++;
    }
}

static void lapse_update(void)
{
    bool on = c.lapse_on && c.started;
    if (on && !c.lapse_open) {
        char dir[APP_PATH_MAX];
        if (!app_store_new_name(PM_LAPSE, c.lapse_name, sizeof(c.lapse_name))) {
            c.lapse_on = false;
            return;
        }
        app_store_path(PM_LAPSE, c.lapse_name, dir, sizeof(dir));
        if (mkdir(dir, 0775) != 0 && errno != EEXIST) {
            ESP_LOGW(TAG, "time-lapse mkdir %s failed (errno %d)", dir, errno);
            c.lapse_on = false;
            return;
        }
        c.lapse_frames = 0;
        c.lapse_next = esp_timer_get_time();
        c.lapse_open = true;
        app_store_changed(PM_LAPSE, c.lapse_name);
        ESP_LOGI(TAG, "time-lapse %s every %u s", c.lapse_name, c.lapse_every);
    } else if (!on && c.lapse_open) {
        c.lapse_open = false;
        c.lapse_on = false;
        app_store_changed(PM_LAPSE, c.lapse_name);
        ESP_LOGI(TAG, "time-lapse %s: %u frames", c.lapse_name, c.lapse_frames);
    }
}

static void process(const usbh_frame_t *f)
{
    atomic_fetch_add(&c.received, 1);
    atomic_store(&c.frame_bytes, (unsigned)f->len);
    bool eoi = false;
    for (size_t at = f->len > 16 ? f->len - 16 : 0; f->data && at + 1 < f->len; at++) {
        eoi |= f->data[at] == 0xff && f->data[at + 1] == 0xd9;
    }
    atomic_store(&c.frame_eoi, eoi);
    int w = f->w, h = f->h, stride = f->w, rows = f->h;
    bool ok = false;
    const uint8_t *j = NULL;
    size_t jlen = 0;
    if (f->jpeg) {
        j = complete_jpeg(f->data, f->len, &jlen);
        int pw = 0, ph = 0;
        ok = j && app_jpeg_info(j, jlen, &pw, &ph) == ESP_OK && pw > 0 && ph > 0 &&
             (uint64_t)pw * (uint64_t)ph <= CAM_PIXELS_MAX &&
             ensure(&c.dec, &c.dec_cap, (size_t)(pw + 16) * (size_t)(ph + 16) * 2U) &&
             app_jpeg_decode_rgb565(j, jlen, c.dec, c.dec_cap, &w, &h, &stride, &rows) == ESP_OK;
    } else if (w > 0 && h > 0 && ((uint64_t)w * (uint64_t)h) <= CAM_PIXELS_MAX &&
               (((uint64_t)w * (uint64_t)h) % 2ULL) == 0 && f->data &&
               f->len >= (uint64_t)w * (uint64_t)h * 2ULL &&
               ensure(&c.dec, &c.dec_cap, (size_t)w * (size_t)h * 2U)) {
        yuy2_to_rgb565(f->data, w, h, c.dec);
        ok = true;
    }
    if (!ok) {
        usbh_cam_frame_return(f->token);
        atomic_fetch_add(&c.decode_failed, 1);
        return;
    }
    if (atomic_exchange(&c.shoot, false)) {
        shoot(f, j, jlen, true, w, h, stride, atomic_load(&c.shoot_mirror));
    }
    int64_t now = esp_timer_get_time();
    if (c.lapse_open && now >= c.lapse_next) {
        c.lapse_next = now + (int64_t)c.lapse_every * 1000000;
        lapse_frame(f, j, jlen, true, w, h, stride);
    }
    usbh_cam_frame_return(f->token);
    int rw = c.req_w, rh = c.req_h;
    if (rw <= 0 || rh <= 0 || rw * rh > VIEW_MAX) {
        rw = PG_W;
        rh = PG_H;
    }
    int back = c.ready == 0 ? 1 : 0;
    if (app_pics_fit(c.dec, stride, rows, w, h, c.view[back], c.view_cap, rw, rh, true, c.req_mirror) != ESP_OK) {
        return;
    }
    xSemaphoreTake(c.view_lock, portMAX_DELAY);
    c.view_w[back] = (int16_t)rw;
    c.view_h[back] = (int16_t)rh;
    c.ready = back;
    xSemaphoreGive(c.view_lock);
    c.gen++;
    atomic_store(&c.last_frame_us, now);
    c.fps_frames++;
    if (now - c.fps_since >= 1000000) {
        c.fps = (uint8_t)(c.fps_frames * 1000000LL / (now - c.fps_since));
        c.fps_frames = 0;
        c.fps_since = now;
    }
}

/* USB task: keeps the newest frame; the one waiting before it goes back. */
static bool on_frame(const usbh_frame_t *f, void *ctx)
{
    usbh_frame_t old = {0};
    portENTER_CRITICAL(&c.mux);
    if (!c.streaming) {
        portEXIT_CRITICAL(&c.mux);
        return false;
    }
    if (c.has_pending) {
        old = c.pending;
    }
    c.pending = *f;
    c.has_pending = true;
    portEXIT_CRITICAL(&c.mux);
    if (old.token) {
        usbh_cam_frame_return(old.token);
    }
    xTaskNotifyGive(c.task);
    return true;
}

static bool take(usbh_frame_t *f)
{
    portENTER_CRITICAL(&c.mux);
    bool got = c.has_pending;
    if (got) {
        *f = c.pending;
        c.has_pending = false;
    }
    portEXIT_CRITICAL(&c.mux);
    return got;
}

static void stop_stream(void)
{
    /* Closing the gate and taking the final pending loan are one operation:
     * a USB callback cannot publish a late frame after the drain. */
    usbh_frame_t f = {0};
    portENTER_CRITICAL(&c.mux);
    c.streaming = false;
    if (c.has_pending) {
        f = c.pending;
        c.has_pending = false;
    }
    portEXIT_CRITICAL(&c.mux);
    if (f.token) {
        usbh_cam_frame_return(f.token);
    }
    usbh_cam_stop();
    c.started = false;
    xSemaphoreTake(c.view_lock, portMAX_DELAY);
    c.ready = -1;
    xSemaphoreGive(c.view_lock);
}

static void cam_task(void *arg)
{
    for (;;) {
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(100));
        usbh_cam_info_t info;
        usbh_cam_info(&info);
        bool want = c.want && info.present;
        int stream = c.want_stream;
        int target = (stream >= 0 && stream < info.streams) ? stream : 0;
        /* !info.live: the open camera was unplugged while another stayed */
        if (want && (!c.started || c.started_stream != target || !info.live)) {
            if (c.started) {
                stop_stream();
            }
            c.streaming = true;
            esp_err_t err = usbh_cam_start(target, on_frame, NULL);
            if (err == ESP_OK) {
                c.started = true;
                c.started_stream = target;
                c.err = false;
                c.fps_since = esp_timer_get_time();
                c.fps_frames = 0;
                atomic_store(&c.fps, 0);
                atomic_store(&c.last_frame_us, 0);
            } else {
                /* A partially started driver can already have lent a frame.
                 * Drain it before retrying, including failed stream closes. */
                stop_stream();
                atomic_store(&c.fps, 0);
                atomic_store(&c.last_frame_us, 0);
                c.err = true;
                ESP_LOGW(TAG, "stream %d did not start (%s)", target, esp_err_to_name(err));
                vTaskDelay(pdMS_TO_TICKS(1000));
            }
        } else if (!want && c.started) {
            stop_stream();
            atomic_store(&c.fps, 0);
            atomic_store(&c.last_frame_us, 0);
        }
        if (!info.present) {
            c.err = false;
        }
        lapse_update();
        usbh_frame_t f;
        if (c.started && take(&f)) {
            process(&f);
        }
    }
}

/* ---- platform -------------------------------------------------------------------- */
static void f_camera_run(void *ctx, bool on)
{
    c.want = on;
    if (!on) {
        c.lapse_on = false;
    }
    xTaskNotifyGive(c.task);
}

static void f_camera_stream(void *ctx, int index)
{
    c.want_stream = index;
    xTaskNotifyGive(c.task);
}

static bool f_camera_picture(void *ctx, pg_t *g, prect_t r, bool mirror)
{
    c.req_w = r.w;
    c.req_h = r.h;
    c.req_mirror = mirror;
    bool ok = false;
    xSemaphoreTake(c.view_lock, portMAX_DELAY);
    int i = c.ready;
    if (i >= 0 && c.view_w[i] == r.w && c.view_h[i] == r.h) {
        pg_blit(g, c.view[i], r.w, r.x, r.y, r.w, r.h);
        ok = true;
    }
    xSemaphoreGive(c.view_lock);
    return ok;
}

static bool f_camera_shoot(void *ctx, bool mirror)
{
    if (!c.started || !app_store_ok()) {
        return false;
    }
    atomic_store(&c.shoot_mirror, mirror);
    c.shoot = true;
    return true;
}

static void f_camera_lapse(void *ctx, bool on, uint8_t every_s)
{
    c.lapse_every = every_s ? every_s : 5;
    c.lapse_on = on;
    xTaskNotifyGive(c.task);
}

void app_cam_bind(app_platform_t *pf)
{
    pf->camera_run = f_camera_run;
    pf->camera_stream = f_camera_stream;
    pf->camera_picture = f_camera_picture;
    pf->camera_shoot = f_camera_shoot;
    pf->camera_lapse = f_camera_lapse;
}

void app_cam_snapshot(app_snapshot_t *out)
{
    usbh_cam_info_t i;
    usbh_cam_info(&i);
    int64_t last_us = atomic_load(&c.last_frame_us);
    bool live = c.started && c.gen && esp_timer_get_time() - last_us < LIVE_US;
    out->cam = !i.present ? PCAM_NONE : c.err ? PCAM_ERROR : live ? PCAM_LIVE : c.want ? PCAM_STARTING : PCAM_NONE;
    out->cam_w = i.w;
    out->cam_h = i.h;
    out->cam_fps = live && c.fps ? c.fps : i.fps;
    out->cam_streams = i.streams;
    out->cam_stream = i.stream;
    out->lapse_on = c.lapse_open;
    out->lapse_frames = c.lapse_frames;
    out->cam_gen = c.gen;
}

int app_cam_diagnostics(char *out, size_t capacity)
{
    return snprintf(out, capacity,
                    "{\"received\":%u,\"decoded\":%u,\"decode_failed\":%u,\"bytes\":%u,"
                    "\"jpeg_eoi\":%s,\"saved\":%u,\"save_failed\":%u}",
                    atomic_load(&c.received), atomic_load(&c.gen), atomic_load(&c.decode_failed),
                    atomic_load(&c.frame_bytes), atomic_load(&c.frame_eoi) ? "true" : "false",
                    atomic_load(&c.saved), atomic_load(&c.save_failed));
}

esp_err_t app_cam_start(void)
{
    c.view_lock = xSemaphoreCreateMutex();
    ESP_RETURN_ON_FALSE(c.view_lock, ESP_ERR_NO_MEM, TAG, "lock");
    for (int i = 0; i < 2; i++) {
        c.view[i] = app_jpeg_alloc_decoded(VIEW_MAX * 2, &c.view_cap);
        ESP_RETURN_ON_FALSE(c.view[i], ESP_ERR_NO_MEM, TAG, "view");
    }
    c.lapse_every = 5;
    /* PSRAM stack: this task must never write flash (NVS) or DMA from its stack.
     * Saving a photo can run LittleFS compaction down to a NAND erase. */
    ESP_RETURN_ON_FALSE(xTaskCreatePinnedToCoreWithCaps(cam_task, "app_cam", 8192, NULL, 4, &c.task, 1,
                                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) == pdPASS,
                        ESP_ERR_NO_MEM, TAG, "task");
    return ESP_OK;
}
