// SPDX-License-Identifier: Apache-2.0
// UVC cameras: tracks every stream of every attached camera and runs at
// most one open stream, preferring 640x480 MJPEG (the frame can be saved as
// a photo as-is). YUY2 is the fallback for cameras without MJPEG.
#include <stdatomic.h>
#include <stdlib.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "usb/uvc_host.h"
#include "usbh_priv.h"

static const char *TAG = "usbh_uvc";
void usbh_uvc_bulk_reset(void);

#define STREAMS 4
#define FRAMES_MAX 24

typedef struct {
    uint8_t addr, index;
    bool usable;
} cam_stream_t;

typedef enum { EV_CONNECTED, EV_DISCONNECTED } ev_type_t;
typedef struct {
    ev_type_t type;
    uint8_t addr, index;
    uvc_host_stream_hdl_t hdl;
    uint32_t epoch;
} ev_t;

static struct {
    SemaphoreHandle_t lock;
    SemaphoreHandle_t op_lock; /* serializes slow stream open/start/stop without blocking mon_task */
    QueueHandle_t q;
    cam_stream_t streams[STREAMS];
    uint8_t n;
    uvc_host_stream_hdl_t hdl;
    int cur;
    uint16_t w, h;
    uint8_t fps;
    bool jpeg, live, closing, stopped;
    bool suspended, resume_pending;
    uint8_t resume_tries;
    uint32_t pm_seq;
    uint8_t addr;
    uint32_t epoch;
    usbh_frame_cb_t cb;
    void *ctx;
    atomic_int held;
    atomic_uint conn_seq;
    uint32_t addr_gone_seq[128];
    portMUX_TYPE frame_mux;
    /* what usbh_cam_info() reports: opening a stream holds `lock` for
     * seconds, and the UI reads this every frame */
    portMUX_TYPE info_mux;
    usbh_cam_info_t info;
} s = {.cur = -1, .info_mux = portMUX_INITIALIZER_UNLOCKED, .frame_mux = portMUX_INITIALIZER_UNLOCKED};

static void publish_locked(void)
{
    usbh_cam_info_t i = {0};
    int first_usable = -1;
    uint8_t cur_usable = 0;
    for (int k = 0; k < s.n; k++) {
        if (s.streams[k].usable) {
            if (first_usable < 0) {
                first_usable = k;
            }
            if (k == s.cur) {
                cur_usable = i.streams;
            }
            i.streams++;
        }
    }
    i.present = i.streams > 0;
    if (i.present) {
        int sel = (s.cur >= 0 && s.cur < s.n && s.streams[s.cur].usable) ? s.cur : first_usable;
        i.addr = s.streams[sel].addr;
    }
    i.stream = (s.cur >= 0 && s.cur < s.n && s.streams[s.cur].usable) ? cur_usable : 0;
    i.live = s.live;
    i.w = s.w;
    i.h = s.h;
    i.fps = s.fps;
    i.jpeg = s.jpeg;
    portENTER_CRITICAL(&s.info_mux);
    s.info = i;
    portEXIT_CRITICAL(&s.info_mux);
}

static bool pick_format(uint8_t addr, uint8_t index, uvc_host_stream_format_t *out)
{
    size_t n = FRAMES_MAX;
    uvc_host_frame_info_t *list = heap_caps_calloc(FRAMES_MAX, sizeof(uvc_host_frame_info_t), MALLOC_CAP_SPIRAM);
    if (!list) {
        return false;
    }
    bool ok = false;
    if (uvc_host_get_frame_list(addr, index, (uvc_host_frame_info_t (*)[])list, &n) == ESP_OK) {
        int best = -1;
        int64_t best_score = 0;
        for (size_t i = 0; i < n && i < FRAMES_MAX; i++) {
            const uvc_host_frame_info_t *f = &list[i];
            if (!f->h_res || !f->v_res || (uint64_t)f->h_res * (uint64_t)f->v_res > 2048ULL * 1600ULL) {
                continue;
            }
            int64_t area = (int64_t)f->h_res * (int64_t)f->v_res;
            int64_t score;
            if (f->format == UVC_VS_FORMAT_MJPEG) {
                score = (f->h_res == 640 && f->v_res == 480) ? 0 : f->v_res >= 480 ? 1000 + area / 1000 : 100000 - area / 100;
            } else if (f->format == UVC_VS_FORMAT_YUY2) {
                int64_t diff = area - 320LL * 240LL;
                score = 500000 + (diff < 0 ? -diff : diff) / 100;
            } else {
                continue;
            }
            if (best < 0 || score < best_score) {
                best = (int)i;
                best_score = score;
            }
        }
        if (best >= 0) {
            const uvc_host_frame_info_t *f = &list[best];
            out->h_res = f->h_res;
            out->v_res = f->v_res;
            out->format = f->format;
            out->fps = f->default_interval ? 10000000.0f / (float)f->default_interval : 0;
            ok = true;
        }
    }
    free(list);
    return ok;
}

static void stream_cb(const uvc_host_stream_event_data_t *event, void *user_ctx)
{
    if (event->type == UVC_HOST_DEVICE_DISCONNECTED) {
        ev_t ev = {.type = EV_DISCONNECTED, .hdl = event->device_disconnected.stream_hdl,
                   .epoch = (uint32_t)(uintptr_t)user_ctx};
        xQueueSend(s.q, &ev, 0);
    } else if (event->type == UVC_HOST_DEVICE_SUSPENDED || event->type == UVC_HOST_DEVICE_RESUMED) {
        /* The driver has already paused the stream. Keep the logical owner
         * alive: an application can stop it while the bus is suspended.
         * Record PM state without waiting for the owner mutex or USB I/O;
         * the existing worker also polls it when its event queue is full. */
        portENTER_CRITICAL(&s.frame_mux);
        if (s.hdl == event->device_suspended_resumed.stream_hdl &&
            s.epoch == (uint32_t)(uintptr_t)user_ctx && s.live) {
            s.pm_seq++;
            if (event->type == UVC_HOST_DEVICE_SUSPENDED) {
                s.suspended = true;
                s.resume_pending = false;
                s.resume_tries = 0;
            } else if (s.suspended) {
                s.suspended = false;
                s.resume_pending = true;
            }
        }
        portEXIT_CRITICAL(&s.frame_mux);
    } else if (event->type == UVC_HOST_TRANSFER_ERROR) {
        ESP_LOGW(TAG, "transfer error: %s", esp_err_to_name(event->transfer_error.error));
    }
}

static bool frame_cb(const uvc_host_frame_t *frame, void *user_ctx)
{
    portENTER_CRITICAL(&s.frame_mux);
    usbh_frame_cb_t cb = s.cb;
    void *ctx = s.ctx;
    if (!cb || !s.live || s.suspended || s.resume_pending || !s.hdl ||
        s.epoch != (uint32_t)(uintptr_t)user_ctx) {
        portEXIT_CRITICAL(&s.frame_mux);
        return true;
    }
    atomic_fetch_add(&s.held, 1);
    portEXIT_CRITICAL(&s.frame_mux);
    usbh_frame_t f = {
        .data = frame->data,
        .len = frame->data_len,
        .w = (uint16_t)frame->vs_format.h_res,
        .h = (uint16_t)frame->vs_format.v_res,
        .jpeg = frame->vs_format.format == UVC_VS_FORMAT_MJPEG,
        .token = (void *)frame,
    };
    if (cb(&f, ctx)) {
        return false;
    }
    atomic_fetch_sub(&s.held, 1);
    return true;
}

static void driver_cb(const uvc_host_driver_event_data_t *event, void *user_ctx)
{
    (void)user_ctx;
    if (event->type == UVC_HOST_DRIVER_EVENT_DEVICE_CONNECTED) {
        uint32_t seq = atomic_fetch_add(&s.conn_seq, 1) + 1;
        ev_t ev = {.type = EV_CONNECTED, .addr = event->device_connected.dev_addr,
                   .index = event->device_connected.uvc_stream_index, .epoch = seq};
        xQueueSend(s.q, &ev, 0);
    }
}

static esp_err_t close_locked(void)
{
    if (!s.hdl) {
        s.closing = false;
        return ESP_OK;
    }
    portENTER_CRITICAL(&s.frame_mux);
    s.live = false;
    s.resume_pending = false;
    const bool suspended = s.suspended;
    portEXIT_CRITICAL(&s.frame_mux);
    s.closing = true;
    /* Publish before any driver operation. The camera task must see !live
     * and drain a pending frame even when close has to wait for its loan. */
    publish_locked();
    if (!s.stopped) {
        s.stopped = true;
        /* A suspended endpoint is already halted/flushed by the host stack.
         * Do not issue control transfers until the bus has resumed. */
        if (!suspended) {
            const esp_err_t err = uvc_host_stream_stop(s.hdl);
            if (err != ESP_OK) {
                ESP_LOGW(TAG, "stream stop: %s; retaining owner until closed", esp_err_to_name(err));
            }
        }
    }
    if (atomic_load(&s.held) > 0) {
        return ESP_ERR_INVALID_STATE;
    }
    const esp_err_t err = uvc_host_stream_close(s.hdl);
    if (err != ESP_OK) {
        return err;
    }
    portENTER_CRITICAL(&s.frame_mux);
    s.hdl = NULL;
    s.cb = NULL;
    s.suspended = s.resume_pending = false;
    portEXIT_CRITICAL(&s.frame_mux);
    s.closing = s.stopped = false;
    s.cur = -1;
    publish_locked();
    return ESP_OK;
}

/* Runs only on the owner worker, under s.lock. Starting the existing handle
 * commits the same negotiated format and submits fresh URBs after root resume. */
static void resume_locked(void)
{
    portENTER_CRITICAL(&s.frame_mux);
    const bool resume = s.hdl && s.live && !s.suspended && s.resume_pending;
    const uint32_t pm_seq = s.pm_seq;
    portEXIT_CRITICAL(&s.frame_mux);
    if (!resume || s.closing) {
        return;
    }
    const esp_err_t err = uvc_host_stream_start(s.hdl);
    portENTER_CRITICAL(&s.frame_mux);
    if (s.pm_seq != pm_seq) {
        /* A newer bus cycle owns the flags even if this start completed. */
    } else if (err == ESP_OK) {
        s.resume_pending = false;
        s.stopped = false;
    } else if (++s.resume_tries >= 3) {
        /* Expose failure to the owner after bounded retries. It can reopen
         * normally, including returning any frame it still holds. */
        s.resume_pending = false;
        s.live = false;
    }
    portEXIT_CRITICAL(&s.frame_mux);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "stream resume: %s", esp_err_to_name(err));
    } else {
        ESP_LOGI(TAG, "camera resumed on existing stream");
    }
    publish_locked();
}

static void uvc_task(void *arg)
{
    (void)arg;
    for (;;) {
        ev_t ev;
        if (!xQueueReceive(s.q, &ev, pdMS_TO_TICKS(100))) {
            xSemaphoreTake(s.lock, portMAX_DELAY);
            if (s.closing) {
                (void)close_locked();
            } else {
                resume_locked();
            }
            xSemaphoreGive(s.lock);
            continue;
        }
        if (ev.type == EV_CONNECTED) {
            uvc_host_stream_format_t fmt;
            bool usable = pick_format(ev.addr, ev.index, &fmt);
            xSemaphoreTake(s.lock, portMAX_DELAY);
            bool stale = ev.epoch && ev.epoch <= s.addr_gone_seq[ev.addr & 127];
            bool dup = false;
            for (int i = 0; i < s.n; i++) {
                if (s.streams[i].addr == ev.addr && s.streams[i].index == ev.index) {
                    dup = true;
                }
            }
            if (!stale && !dup && s.n < STREAMS) {
                s.streams[s.n++] = (cam_stream_t){.addr = ev.addr, .index = ev.index, .usable = usable};
            }
            publish_locked();
            xSemaphoreGive(s.lock);
            if (!stale) {
                ESP_LOGI(TAG, "camera addr %u stream %u: %s", ev.addr, ev.index,
                         usable ? "ok" : "no MJPEG/YUY2 format");
                usbh_dev_update(ev.addr, PCAP_CAM, usable ? PDS_READY : PDS_UNSUPPORTED,
                                usable ? PDR_NONE : PDR_NO_MJPEG);
            }
        } else if (ev.type == EV_DISCONNECTED) {
            xSemaphoreTake(s.lock, portMAX_DELAY);
            if (s.hdl == ev.hdl && s.epoch == ev.epoch) {
                portENTER_CRITICAL(&s.frame_mux);
                s.live = false;
                portEXIT_CRITICAL(&s.frame_mux);
                /* The UVC driver already paused this disconnected stream. */
                s.stopped = true;
                (void)close_locked();
            }
            publish_locked();
            xSemaphoreGive(s.lock);
            usbh_changed();
        }
    }
}

static void driver_task(void *arg)
{
    while (uvc_host_handle_events(portMAX_DELAY) != ESP_FAIL) {
    }
    vTaskDeleteWithCaps(NULL);
}

esp_err_t usbh_uvc_start(void)
{
    s.lock = xSemaphoreCreateMutex();
    s.op_lock = xSemaphoreCreateMutex();
    s.q = xQueueCreate(8, sizeof(ev_t));
    if (!s.lock || !s.op_lock || !s.q || !usbh_task(uvc_task, "usbh_uvc", 4096, NULL, USBH_PRIO_CLASS, NULL)) {
        return ESP_ERR_NO_MEM;
    }
    const uvc_host_driver_config_t cfg = {
        .create_background_task = false,
        .event_cb = driver_cb,
        .user_ctx = NULL,
    };
    esp_err_t err = uvc_host_install(&cfg);
    if (err == ESP_OK && !usbh_task(driver_task, "uvc_drv", 5 * 1024, NULL, USBH_PRIO_CLASS, NULL)) {
        err = ESP_ERR_NO_MEM;
    }
    return err;
}

void usbh_uvc_gone(uint8_t addr)
{
    xSemaphoreTake(s.lock, portMAX_DELAY);
    s.addr_gone_seq[addr & 127] = atomic_load(&s.conn_seq);
    int o = 0, selected = -1;
    for (int i = 0; i < s.n; i++) {
        if (s.streams[i].addr != addr) {
            if (s.cur == i) {
                selected = o;
            }
            s.streams[o++] = s.streams[i];
        }
    }
    s.n = (uint8_t)o;
    s.cur = selected;
    if (s.hdl && s.addr == addr) {
        portENTER_CRITICAL(&s.frame_mux);
        s.live = false;
        portEXIT_CRITICAL(&s.frame_mux);
        s.closing = true;
    }
    publish_locked();
    xSemaphoreGive(s.lock);
}

void usbh_cam_info(usbh_cam_info_t *out)
{
    portENTER_CRITICAL(&s.info_mux);
    *out = s.info;
    portEXIT_CRITICAL(&s.info_mux);
}

esp_err_t usbh_cam_start(int index, usbh_frame_cb_t cb, void *ctx)
{
    if (!s.lock) {
        return ESP_ERR_INVALID_STATE;
    }
    if (s.op_lock) {
        xSemaphoreTake(s.op_lock, portMAX_DELAY);
    }
    xSemaphoreTake(s.lock, portMAX_DELAY);
    const esp_err_t close_err = close_locked();
    if (close_err != ESP_OK) {
        xSemaphoreGive(s.lock);
        if (s.op_lock) {
            xSemaphoreGive(s.op_lock);
        }
        return close_err;
    }
    int usable = -1, seen = 0;
    for (int i = 0; i < s.n; i++) {
        if (s.streams[i].usable && seen++ == index) {
            usable = i;
        }
    }
    if (usable < 0) {
        for (int i = 0; i < s.n && usable < 0; i++) {
            if (s.streams[i].usable) {
                usable = i;
            }
        }
    }
    if (usable < 0) {
        xSemaphoreGive(s.lock);
        if (s.op_lock) {
            xSemaphoreGive(s.op_lock);
        }
        return ESP_ERR_NOT_FOUND;
    }
    cam_stream_t cs = s.streams[usable];
    const uint32_t gone_seq = s.addr_gone_seq[cs.addr & 127];
    /* Release s.lock across blocking USB negotiation so mon_task (usbh_uvc_gone)
     * is never stalled for up to 5 s during uvc_host_stream_open(). */
    xSemaphoreGive(s.lock);

    uvc_host_stream_format_t fmt;
    if (!pick_format(cs.addr, cs.index, &fmt)) {
        if (s.op_lock) {
            xSemaphoreGive(s.op_lock);
        }
        return ESP_ERR_NOT_SUPPORTED;
    }
    const uint64_t pixels = (uint64_t)fmt.h_res * (uint64_t)fmt.v_res;
    if (!pixels || pixels > 2048ULL * 1600ULL) {
        if (s.op_lock) {
            xSemaphoreGive(s.op_lock);
        }
        return ESP_ERR_NOT_SUPPORTED;
    }
    bool jpeg = fmt.format == UVC_VS_FORMAT_MJPEG;
    size_t raw = (size_t)(pixels * 2ULL);
    /* sharp, high-quality MJPEG reaches raw/3; a frame that overflows is dropped */
    size_t frame = jpeg ? (raw / 2 > 64 * 1024 ? raw / 2 : 64 * 1024) : raw;
    portENTER_CRITICAL(&s.frame_mux);
    if (++s.epoch == 0) {
        s.epoch = 1;
    }
    const uint32_t epoch = s.epoch;
    portEXIT_CRITICAL(&s.frame_mux);
    const uvc_host_stream_config_t sc = {
        .event_cb = stream_cb,
        .frame_cb = frame_cb,
        .user_ctx = (void *)(uintptr_t)epoch,
        .usb = {.dev_addr = cs.addr, .vid = UVC_HOST_ANY_VID, .pid = UVC_HOST_ANY_PID, .uvc_stream_index = cs.index},
        .vs_format = fmt,
        .advanced = {
            .number_of_frame_buffers = 3,
            .frame_size = frame,
            .frame_heap_caps = MALLOC_CAP_SPIRAM,
            .number_of_urbs = 4,
            .urb_size = 10 * 1024,
        },
    };
    usbh_uvc_bulk_reset();
    uvc_host_stream_hdl_t opened = NULL;
    esp_err_t err = uvc_host_stream_open(&sc, pdMS_TO_TICKS(5000), &opened);

    xSemaphoreTake(s.lock, portMAX_DELAY);
    int cur_idx = -1;
    if (s.addr_gone_seq[cs.addr & 127] == gone_seq) {
        for (int i = 0; i < s.n; i++) {
            if (s.streams[i].addr == cs.addr && s.streams[i].index == cs.index && s.streams[i].usable) {
                cur_idx = i;
                break;
            }
        }
    }
    if (err == ESP_OK && cur_idx < 0) {
        /* Device detached while uvc_host_stream_open() was running. */
        xSemaphoreGive(s.lock);
        (void)uvc_host_stream_close(opened);
        if (s.op_lock) {
            xSemaphoreGive(s.op_lock);
        }
        return ESP_ERR_NOT_FOUND;
    }
    if (err == ESP_OK) {
        portENTER_CRITICAL(&s.frame_mux);
        s.hdl = opened;
        s.cb = cb;
        s.ctx = ctx;
        s.live = true;
        s.suspended = s.resume_pending = false;
        s.resume_tries = 0;
        portEXIT_CRITICAL(&s.frame_mux);
        s.addr = cs.addr;
        err = uvc_host_stream_start(s.hdl);
        if (err != ESP_OK) {
            (void)close_locked();
        }
    }
    if (err == ESP_OK) {
        float fps_clamped = fmt.fps < 0.0f ? 0.0f : (fmt.fps > 255.0f ? 255.0f : fmt.fps);
        s.cur = cur_idx;
        s.w = (uint16_t)fmt.h_res;
        s.h = (uint16_t)fmt.v_res;
        s.fps = (uint8_t)(fps_clamped + 0.5f);
        s.jpeg = jpeg;
    }
    publish_locked();
    xSemaphoreGive(s.lock);
    if (s.op_lock) {
        xSemaphoreGive(s.op_lock);
    }
    ESP_LOGI(TAG, "stream %d %ux%u %s @%.0f: %s", index, fmt.h_res, fmt.v_res, jpeg ? "MJPEG" : "YUY2", fmt.fps,
             esp_err_to_name(err));
    usbh_changed();
    return err;
}

void usbh_cam_stop(void)
{
    if (!s.lock) {
        return;
    }
    if (s.op_lock) {
        xSemaphoreTake(s.op_lock, portMAX_DELAY);
    }
    xSemaphoreTake(s.lock, portMAX_DELAY);
    (void)close_locked();
    publish_locked();
    xSemaphoreGive(s.lock);
    if (s.op_lock) {
        xSemaphoreGive(s.op_lock);
    }
    usbh_changed();
}

void usbh_cam_frame_return(void *token)
{
    if (!token) {
        return;
    }
    portENTER_CRITICAL(&s.frame_mux);
    uvc_host_stream_hdl_t h = s.hdl;
    portEXIT_CRITICAL(&s.frame_mux);
    if (!h) {
        ESP_LOGE(TAG, "frame owner unavailable; loan retained");
        return;
    }
    const esp_err_t err = uvc_host_frame_return(h, (uvc_host_frame_t *)token);
    if (err == ESP_OK) {
        atomic_fetch_sub(&s.held, 1);
    } else {
        ESP_LOGE(TAG, "frame return: %s; loan retained", esp_err_to_name(err));
    }
}
