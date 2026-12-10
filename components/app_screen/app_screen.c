// SPDX-License-Identifier: Apache-2.0
#include "app_screen.h"

#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#include "esp_check.h"
#include "esp_iris.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "app_jpeg.h"

static const char *TAG = "app_screen";

#define DEFAULT_W 480U
#define DEFAULT_H 480U
#define MAX_DIM 4096U
#define DEFAULT_QUALITY 92U
#define JPEG_CAP (320U * 1024U)

static struct {
    SemaphoreHandle_t lock;
    uint16_t width, height;
    uint8_t default_quality;
    app_screen_capture_fn_t capture;
    void *ctx;
    uint16_t *snap;
    uint8_t *jpg;
    size_t jpg_cap, jpg_size;
    bool busy;
} c;

static esp_err_t screen_begin(const esp_iris_media_desc_t *requested, esp_iris_media_desc_t *actual,
                              uint32_t *total_size, void *ctx)
{
    (void)ctx;
    ESP_RETURN_ON_FALSE(actual && total_size, ESP_ERR_INVALID_ARG, TAG, "args");
    ESP_RETURN_ON_FALSE(c.lock && c.capture && c.snap && c.jpg, ESP_ERR_INVALID_STATE, TAG, "not started");
    const int quality = requested && requested->quality ? requested->quality : (int)c.default_quality;
    ESP_RETURN_ON_FALSE(quality >= 1 && quality <= 100, ESP_ERR_INVALID_ARG, TAG, "quality");

    xSemaphoreTake(c.lock, portMAX_DELAY);
    if (c.busy) {
        xSemaphoreGive(c.lock);
        return ESP_ERR_INVALID_STATE;
    }
    c.busy = true;
    c.jpg_size = 0;
    xSemaphoreGive(c.lock);

    const int64_t t0 = esp_timer_get_time();
    esp_err_t err = c.capture(c.snap, 1000, c.ctx);
    const int64_t t1 = esp_timer_get_time();
    int used_quality = quality;
    size_t encoded = 0;
    if (err == ESP_OK) {
        err = app_jpeg_encode_rgb565(c.snap, c.width, c.height, used_quality, true,
                                      c.jpg, c.jpg_cap, &encoded);
        if (err != ESP_OK) {
            /* Complex scenes at high quality with YUV444 can exceed JPEG_CAP; fall back to YUV422. */
            err = app_jpeg_encode_rgb565(c.snap, c.width, c.height, used_quality, false,
                                          c.jpg, c.jpg_cap, &encoded);
        }
        if (err != ESP_OK && used_quality > 85) {
            used_quality = 85;
            err = app_jpeg_encode_rgb565(c.snap, c.width, c.height, used_quality, false,
                                          c.jpg, c.jpg_cap, &encoded);
        }
    }
    if (err != ESP_OK) {
        xSemaphoreTake(c.lock, portMAX_DELAY);
        c.busy = false;
        c.jpg_size = 0;
        xSemaphoreGive(c.lock);
        return err;
    }

    xSemaphoreTake(c.lock, portMAX_DELAY);
    c.jpg_size = encoded;
    xSemaphoreGive(c.lock);
    ESP_LOGI(TAG, "screenshot %u bytes q%d (snapshot %d ms, encode %d ms)", (unsigned)encoded, used_quality,
             (int)((t1 - t0) / 1000), (int)((esp_timer_get_time() - t1) / 1000));
    *actual = (esp_iris_media_desc_t){
        .width = c.width,
        .height = c.height,
        .format = ESP_IRIS_PIXEL_FORMAT_JPEG,
        .quality = (uint16_t)used_quality,
    };
    *total_size = (uint32_t)encoded;
    return ESP_OK;
}

static esp_err_t screen_read(uint32_t offset, uint8_t *out, size_t capacity, size_t *out_size, void *ctx)
{
    (void)ctx;
    if (!c.lock || !out || !out_size || capacity == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    xSemaphoreTake(c.lock, portMAX_DELAY);
    if (!c.busy || offset >= c.jpg_size) {
        xSemaphoreGive(c.lock);
        return ESP_ERR_INVALID_ARG;
    }
    size_t n = c.jpg_size - offset;
    if (n > capacity) {
        n = capacity;
    }
    memcpy(out, c.jpg + offset, n);
    xSemaphoreGive(c.lock);
    *out_size = n;
    return ESP_OK;
}

static void screen_end(void *ctx)
{
    (void)ctx;
    if (!c.lock) {
        return;
    }
    xSemaphoreTake(c.lock, portMAX_DELAY);
    c.busy = false;
    c.jpg_size = 0;
    xSemaphoreGive(c.lock);
}

esp_err_t app_screen_start(const app_screen_config_t *cfg)
{
    ESP_RETURN_ON_FALSE(cfg && cfg->capture, ESP_ERR_INVALID_ARG, TAG, "config");
    ESP_RETURN_ON_FALSE(!c.capture, ESP_ERR_INVALID_STATE, TAG, "already started");
    const uint16_t w = cfg->width ? cfg->width : DEFAULT_W;
    const uint16_t h = cfg->height ? cfg->height : DEFAULT_H;
    const uint8_t q = cfg->default_quality ? cfg->default_quality : DEFAULT_QUALITY;
    ESP_RETURN_ON_FALSE(w <= MAX_DIM && h <= MAX_DIM && q >= 1 && q <= 100, ESP_ERR_INVALID_ARG, TAG, "dims/quality");

    ESP_RETURN_ON_ERROR(app_jpeg_init(), TAG, "jpeg");
    SemaphoreHandle_t lock = xSemaphoreCreateMutex();
    uint16_t *snap = app_jpeg_alloc((size_t)w * (size_t)h * 2U, false, NULL);
    size_t jpg_cap = 0;
    uint8_t *jpg = app_jpeg_alloc(JPEG_CAP, true, &jpg_cap);
    if (!lock || !snap || !jpg) {
        if (lock) {
            vSemaphoreDelete(lock);
        }
        free(snap);
        free(jpg);
        return ESP_ERR_NO_MEM;
    }
    c.lock = lock;
    c.width = w;
    c.height = h;
    c.default_quality = q;
    c.capture = cfg->capture;
    c.ctx = cfg->ctx;
    c.snap = snap;
    c.jpg = jpg;
    c.jpg_cap = jpg_cap;

    const esp_iris_screen_backend_t backend = {
        .begin = screen_begin,
        .read = screen_read,
        .end = screen_end,
    };
    esp_err_t err = esp_iris_screen_register(&backend);
    if (err != ESP_OK) {
        vSemaphoreDelete(c.lock);
        free(c.snap);
        free(c.jpg);
        memset(&c, 0, sizeof(c));
        return err;
    }
    ESP_LOGI(TAG, "Iris screenshots: %ux%u JPEG q%u", (unsigned)w, (unsigned)h, (unsigned)q);
    return ESP_OK;
}
