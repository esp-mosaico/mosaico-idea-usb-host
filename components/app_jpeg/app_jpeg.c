// SPDX-License-Identifier: Apache-2.0
#include "app_jpeg.h"

#include <math.h>

#include "driver/jpeg_decode.h"
#include "driver/jpeg_encode.h"
#include "driver/ppa.h"
#include "esp_check.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

static const char *TAG = "app_jpeg";

static struct {
    jpeg_encoder_handle_t enc;
    jpeg_decoder_handle_t dec;
    ppa_client_handle_t srm;
    SemaphoreHandle_t enc_lock, dec_lock, ppa_lock;
    bool ready;
} j;

static void jpeg_cleanup_partial(void)
{
    if (j.srm) {
        ppa_unregister_client(j.srm);
        j.srm = NULL;
    }
    if (j.dec) {
        jpeg_del_decoder_engine(j.dec);
        j.dec = NULL;
    }
    if (j.enc) {
        jpeg_del_encoder_engine(j.enc);
        j.enc = NULL;
    }
    if (j.ppa_lock) {
        vSemaphoreDelete(j.ppa_lock);
        j.ppa_lock = NULL;
    }
    if (j.dec_lock) {
        vSemaphoreDelete(j.dec_lock);
        j.dec_lock = NULL;
    }
    if (j.enc_lock) {
        vSemaphoreDelete(j.enc_lock);
        j.enc_lock = NULL;
    }
    j.ready = false;
}

esp_err_t app_jpeg_init(void)
{
    if (j.ready) {
        return ESP_OK;
    }
    j.enc_lock = xSemaphoreCreateMutex();
    j.dec_lock = xSemaphoreCreateMutex();
    j.ppa_lock = xSemaphoreCreateMutex();
    if (!j.enc_lock || !j.dec_lock || !j.ppa_lock) {
        jpeg_cleanup_partial();
        return ESP_ERR_NO_MEM;
    }
    const jpeg_encode_engine_cfg_t ecfg = {.timeout_ms = 200};
    esp_err_t err = jpeg_new_encoder_engine(&ecfg, &j.enc);
    if (err != ESP_OK) {
        jpeg_cleanup_partial();
        return err;
    }
    const jpeg_decode_engine_cfg_t dcfg = {.timeout_ms = 200};
    err = jpeg_new_decoder_engine(&dcfg, &j.dec);
    if (err != ESP_OK) {
        jpeg_cleanup_partial();
        return err;
    }
    const ppa_client_config_t pcfg = {.oper_type = PPA_OPERATION_SRM, .max_pending_trans_num = 1};
    err = ppa_register_client(&pcfg, &j.srm);
    if (err != ESP_OK) {
        jpeg_cleanup_partial();
        return err;
    }
    j.ready = true;
    return ESP_OK;
}

void *app_jpeg_alloc(size_t size, bool output, size_t *allocated)
{
    const jpeg_encode_memory_alloc_cfg_t cfg = {
        .buffer_direction = output ? JPEG_ENC_ALLOC_OUTPUT_BUFFER : JPEG_ENC_ALLOC_INPUT_BUFFER,
    };
    size_t got = 0;
    void *p = jpeg_alloc_encoder_mem(size, &cfg, &got);
    if (allocated) {
        *allocated = p ? got : 0;
    }
    return p;
}

esp_err_t app_jpeg_encode_rgb565(const uint16_t *px, int w, int h, int quality, bool full_chroma,
                                  uint8_t *out, size_t cap, size_t *size)
{
    if (size) {
        *size = 0;
    }
    ESP_RETURN_ON_FALSE(j.enc && px && out && size && w > 0 && h > 0 && quality >= 1 && quality <= 100,
                        ESP_ERR_INVALID_ARG, TAG, "args");
    const uint32_t required = (uint32_t)w * (uint32_t)h * 2U;
    /* The encoder emits its header before checking payload capacity. */
    ESP_RETURN_ON_FALSE(cap >= 1024U, ESP_ERR_INVALID_SIZE, TAG, "buffer size");
    const jpeg_encode_cfg_t cfg = {
        .width = (uint32_t)w,
        .height = (uint32_t)h,
        .src_type = JPEG_ENCODE_IN_FORMAT_RGB565,
        .sub_sample = full_chroma ? JPEG_DOWN_SAMPLING_YUV444 : JPEG_DOWN_SAMPLING_YUV422,
        .image_quality = (uint32_t)quality,
    };
    uint32_t n = 0;
    xSemaphoreTake(j.enc_lock, portMAX_DELAY);
    esp_err_t err = jpeg_encoder_process(j.enc, &cfg, (const uint8_t *)px, required, out, (uint32_t)cap, &n);
    xSemaphoreGive(j.enc_lock);
    if (err == ESP_OK) {
        if (!n || n > cap) {
            return ESP_ERR_INVALID_SIZE;
        }
        *size = n;
    }
    return err;
}

void *app_jpeg_alloc_decoded(size_t size, size_t *allocated)
{
    const jpeg_decode_memory_alloc_cfg_t cfg = {.buffer_direction = JPEG_DEC_ALLOC_OUTPUT_BUFFER};
    size_t got = 0;
    void *p = jpeg_alloc_decoder_mem(size, &cfg, &got);
    if (allocated) {
        *allocated = p ? got : 0;
    }
    return p;
}

/* Walk JPEG markers properly (skipping APPn/EXIF thumbnails, COM, DQT, DHT) to
 * locate the primary baseline SOF0 header and its MCU alignment. */
static esp_err_t parse_sof0(const uint8_t *jpg, size_t len, int *w, int *h, int *bw, int *bh)
{
    if (!jpg || len < 4 || jpg[0] != 0xFF || jpg[1] != 0xD8) {
        return ESP_ERR_INVALID_ARG;
    }
    size_t i = 2;
    while (i < len) {
        if (jpg[i] != 0xFF) {
            return ESP_ERR_INVALID_ARG;
        }
        while (i < len && jpg[i] == 0xFF) {
            i++;
        }
        if (i >= len) {
            return ESP_ERR_INVALID_ARG;
        }
        const uint8_t m = jpg[i++];
        if (m == 0x00 || m == 0x01 || (m >= 0xD0 && m <= 0xD8)) {
            continue;
        }
        if (m == 0xD9 || m == 0xDA) {
            return ESP_ERR_NOT_SUPPORTED;
        }
        if (i + 2 > len) {
            return ESP_ERR_INVALID_ARG;
        }
        const size_t seg = ((size_t)jpg[i] << 8) | jpg[i + 1];
        if (seg < 2 || i + seg > len) {
            return ESP_ERR_INVALID_ARG;
        }
        if (m == 0xC0) {
            if (seg < 8) {
                return ESP_ERR_INVALID_ARG;
            }
            const uint8_t prec = jpg[i + 2];
            const int ph = (jpg[i + 3] << 8) | jpg[i + 4];
            const int pw = (jpg[i + 5] << 8) | jpg[i + 6];
            const uint8_t nf = jpg[i + 7];
            if (prec != 8 || pw <= 0 || ph <= 0 || pw > 8192 || ph > 8192 ||
                (nf != 1 && nf != 3) || seg < (size_t)(8 + nf * 3)) {
                return ESP_ERR_NOT_SUPPORTED;
            }
            int mbw = 8, mbh = 8;
            if (nf == 3) {
                const uint8_t hv0 = jpg[i + 9];
                const uint8_t h0 = hv0 >> 4, v0 = hv0 & 0x0F;
                if (h0 < 1 || h0 > 2 || v0 < 1 || v0 > 2 || jpg[i + 12] != 0x11 || jpg[i + 15] != 0x11) {
                    return ESP_ERR_NOT_SUPPORTED;
                }
                mbw = h0 * 8;
                mbh = v0 * 8;
            }
            *w = pw;
            *h = ph;
            if (bw) {
                *bw = mbw;
            }
            if (bh) {
                *bh = mbh;
            }
            return ESP_OK;
        }
        if (m == 0xC1 || m == 0xC2 || m == 0xC3) {
            return ESP_ERR_NOT_SUPPORTED;
        }
        i += seg;
    }
    return ESP_ERR_NOT_SUPPORTED;
}

esp_err_t app_jpeg_info(const uint8_t *jpg, size_t len, int *w, int *h)
{
    ESP_RETURN_ON_FALSE(jpg && len > 4 && w && h, ESP_ERR_INVALID_ARG, TAG, "args");
    return parse_sof0(jpg, len, w, h, NULL, NULL);
}

esp_err_t app_jpeg_decode_rgb565(const uint8_t *jpg, size_t len, uint16_t *out, size_t cap, int *w, int *h,
                                  int *stride, int *rows)
{
    ESP_RETURN_ON_FALSE(j.dec && jpg && len > 4 && out && w && h && stride && rows, ESP_ERR_INVALID_ARG, TAG,
                        "args");
    int iw = 0, ih = 0, bw = 8, bh = 8;
    esp_err_t err = parse_sof0(jpg, len, &iw, &ih, &bw, &bh);
    if (err != ESP_OK) {
        return err;
    }
    const uint64_t pw = ((uint64_t)iw + (uint64_t)bw - 1ULL) / (uint64_t)bw * (uint64_t)bw;
    const uint64_t ph = ((uint64_t)ih + (uint64_t)bh - 1ULL) / (uint64_t)bh * (uint64_t)bh;
    const uint64_t expect = pw * ph * 2ULL;
    ESP_RETURN_ON_FALSE(expect <= (uint64_t)cap, ESP_ERR_INVALID_SIZE, TAG, "%dx%d does not fit", iw, ih);
    const jpeg_decode_cfg_t cfg = {
        .output_format = JPEG_DECODE_OUT_FORMAT_RGB565,
        .rgb_order = JPEG_DEC_RGB_ELEMENT_ORDER_BGR,
        .conv_std = JPEG_YUV_RGB_CONV_STD_BT601,
    };
    uint32_t n = 0;
    xSemaphoreTake(j.dec_lock, portMAX_DELAY);
    err = jpeg_decoder_process(j.dec, &cfg, jpg, (uint32_t)len, (uint8_t *)out, (uint32_t)cap, &n);
    xSemaphoreGive(j.dec_lock);
    if (err != ESP_OK) {
        return err;
    }
    if ((uint64_t)n != expect) {
        return ESP_ERR_INVALID_SIZE;
    }
    *w = iw;
    *h = ih;
    *stride = (int)pw;
    *rows = (int)ph;
    return ESP_OK;
}

esp_err_t app_ppa_fit(const uint16_t *src, int src_stride, int src_rows, int bx, int by, int bw, int bh,
                       uint16_t *dst, size_t dst_cap, int dst_stride, int dst_rows, int dx, int dy, float scale,
                       bool mirror)
{
    ESP_RETURN_ON_FALSE(j.srm && src && dst && src_stride > 0 && src_rows > 0 && dst_stride > 0 && dst_rows > 0 &&
                        bx >= 0 && by >= 0 && bw > 0 && bh > 0 && dx >= 0 && dy >= 0 &&
                        dx < dst_stride && dy < dst_rows &&
                        bx <= src_stride - bw && by <= src_rows - bh &&
                        isfinite(scale) && scale >= (1.0f / 16.0f) && scale < 16.0f &&
                        (uint64_t)dst_stride * (uint64_t)dst_rows * 2ULL <= (uint64_t)dst_cap,
                        ESP_ERR_INVALID_ARG, TAG, "args");
    const ppa_srm_oper_config_t op = {
        .in = {
            .buffer = src,
            .pic_w = (uint32_t)src_stride,
            .pic_h = (uint32_t)src_rows,
            .block_w = (uint32_t)bw,
            .block_h = (uint32_t)bh,
            .block_offset_x = (uint32_t)bx,
            .block_offset_y = (uint32_t)by,
            .srm_cm = PPA_SRM_COLOR_MODE_RGB565,
        },
        .out = {
            .buffer = dst,
            .buffer_size = (uint32_t)dst_cap,
            .pic_w = (uint32_t)dst_stride,
            .pic_h = (uint32_t)dst_rows,
            .block_offset_x = (uint32_t)dx,
            .block_offset_y = (uint32_t)dy,
            .srm_cm = PPA_SRM_COLOR_MODE_RGB565,
        },
        .rotation_angle = PPA_SRM_ROTATION_ANGLE_0,
        .scale_x = scale,
        .scale_y = scale,
        .mirror_x = mirror,
        .mode = PPA_TRANS_MODE_BLOCKING,
    };
    xSemaphoreTake(j.ppa_lock, portMAX_DELAY);
    esp_err_t err = ppa_do_scale_rotate_mirror(j.srm, &op);
    xSemaphoreGive(j.ppa_lock);
    return err;
}
