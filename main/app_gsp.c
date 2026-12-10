// SPDX-License-Identifier: Apache-2.0
#include "app_gsp.h"

#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

#include "esp_app_desc.h"
#include "esp_attr.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_iris.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "iris_ota_support.h"
#include "main_binds.h" /* Generated from ui/main.json. */
#include "app_audio.h"
#include "app_board.h"
#include "app_cam.h"
#include "app_lib.h"
#include "app_net.h"
#include "app_pics.h"
#include "app_ui.h"
#include "usbh_core.h"
#include "usbh_hid.h"
#include "usbh_pcm_diag.h"
#include "usb/usb_host.h"

static const char *TAG = "app_gsp";

/* ESP-Iris RPCs on service 0x1001: 1 pointer (12-byte message, the Gateway's
 * POST /v1/devices/{id}/input), 2 a USB input event (a packed app_input_t,
 * for tests without the device), 3 the page, bus and heap as JSON, 4 the
 * UI's latest snapshot (battery, devices, camera, audio, drive) as JSON,
 * 5 task states and the audio engine's step, 6 a platform call run on the
 * render task as the UI would make it (a text command, for tests). */
#define RPC_SERVICE_ID 0x1001U
#define POINTER_MESSAGE_SIZE 12U
#define TICK_MS 16
#define INPUT_QUEUE 64
#define INPUTS_PER_TICK 32

typedef struct {
    int16_t x, y;
    bool pressed;
} pointer_sample_t;

static struct {
    esp_gsp_handle_t ui;
    uint16_t *fb;
    app_ui_t *app;
    QueueHandle_t remote, input;
    atomic_bool ai_pending;
    char device[20], firmware[32];
    _Atomic(uint16_t *) snap_dst;
    SemaphoreHandle_t snap_lock, snap_done;
    SemaphoreHandle_t last_lock;
    char last_page[24];
    bool last_sheet;
    UBaseType_t stack_free_min;
    atomic_uint dropped;
    app_platform_t pf;
    /* method 6: one command at a time, run by tick() */
    SemaphoreHandle_t test_lock, test_done;
    _Atomic(bool) test_pending;
    char test_cmd[64];
    char *test_out;
    size_t test_cap;
    int test_len;
    uint8_t fake_kind, fake_gen; /* method 6 "fake KIND": a device for UI tests */
} s = {.stack_free_min = UINT32_MAX};

#define FAKE_ADDR 99

#define TEST_TIMEOUT_MS 2500 /* under the Gateway's 3 s RPC deadline */
static int run_test(const char *cmd, char *out, size_t cap);
static EXT_RAM_BSS_ATTR app_snapshot_t s_last;
static struct {
    portMUX_TYPE lock;
    uint32_t counts[PI_DIAL + 1];
    app_input_t last;
} s_usb_inputs = {.lock = portMUX_INITIALIZER_UNLOCKED};

static uint32_t now_ms(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000);
}

/* ---- platform ------------------------------------------------------------------ */
static void pf_snapshot(void *ctx, app_snapshot_t *out)
{
    memset(out, 0, sizeof(*out));
    usbh_snapshot(out);
    out->dev_gen = (uint16_t)(out->dev_gen + s.fake_gen);
    if (s.fake_kind && out->ndev < APP_DEVS) {
        static const uint32_t caps[PK__COUNT] = {
            [PK_KEYBOARD] = PCAP_KEYS, [PK_MOUSE] = PCAP_POINTER | PCAP_WHEEL, [PK_GAMEPAD] = PCAP_PAD,
            [PK_AUDIO] = PCAP_MIC, [PK_MIDI] = PCAP_MIDI,
        };
        app_dev_t *d = &out->dev[out->ndev++];
        *d = (app_dev_t){.addr = FAKE_ADDR, .kind = s.fake_kind, .speed = PSP_FULL, .status = PDS_READY,
                          .caps = caps[s.fake_kind], .vid = 0x303A, .pid = 0xFFFF};
        snprintf(d->name, sizeof(d->name), "TEST");
    }
    snprintf(out->device, sizeof(out->device), "%s", s.device);
    snprintf(out->firmware, sizeof(out->firmware), "%s", s.firmware);
    app_net_clock(out->clock, sizeof(out->clock));
    out->brightness = app_board_brightness();
    app_board_battery(&out->battery, &out->charging, &out->battery_ma);
    app_net_snapshot(out);
    app_lib_snapshot(out);
    app_cam_snapshot(out);
    app_audio_snapshot(out);
    if (s.fake_kind == PK_AUDIO) {
        out->usb_mic = true; /* the engine records from the board's microphone */
    }
    out->pic_gen = app_pics_gen();
    if (s.last_lock && xSemaphoreTake(s.last_lock, 0) == pdTRUE) {
        s_last = *out;
        xSemaphoreGive(s.last_lock);
    }
}

static void pf_haptic(void *ctx)
{
    app_board_haptic();
}

static void pf_rumble(void *ctx, uint8_t dev, uint8_t strength, uint16_t ms)
{
    if (dev == 0) {
        app_board_motor(strength, ms);
    } else {
        usbh_rumble(dev, strength, ms);
    }
}

static void pf_brightness(void *ctx, uint8_t pct)
{
    app_board_set_brightness(pct);
}

static void pf_lang(void *ctx, app_lang_t lang)
{
    app_board_save_lang(lang);
}

static void pf_enter_vibe(void *ctx)
{
    /* Same path as the Gateway's enter-Recovery RPC. */
    esp_err_t err = iris_ota_support_enter_recovery();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "enter Vibe Mode failed (%s)", esp_err_to_name(err));
    }
}

static void pf_wifi_scan(void *ctx)
{
    app_net_scan();
}

static int pf_wifi_list(void *ctx, app_ap_t *out, int max)
{
    return app_net_list(out, max);
}

static void pf_wifi_join(void *ctx, const char *ssid, const char *password)
{
    app_net_join(ssid, password);
}

static void pf_wifi_forget(void *ctx)
{
    app_net_forget();
}

/* USB task: input waits for the render task in a queue. */
static void on_input(const app_input_t *ev, void *ctx)
{
    /* Count only real USB callbacks. RPC method 2 deliberately bypasses this
     * path, so a test cannot mistake an injected event for bus traffic. */
    portENTER_CRITICAL(&s_usb_inputs.lock);
    if (ev->kind <= PI_DIAL) {
        s_usb_inputs.counts[ev->kind]++;
    }
    s_usb_inputs.last = *ev;
    portEXIT_CRITICAL(&s_usb_inputs.lock);
    if (xQueueSend(s.input, ev, 0) != pdTRUE) {
        atomic_fetch_add(&s.dropped, 1);
    }
}

/* ---- GSP callbacks (render task) ------------------------------------------------ */
static void flush(void)
{
    prect_t d = app_ui_render(s.app);
    if (prect_empty(d)) {
        return;
    }
    int32_t x1 = d.x < 0 ? 0 : d.x;
    int32_t y1 = d.y < 0 ? 0 : d.y;
    int32_t x2 = d.x + d.w > PG_W ? PG_W : d.x + d.w;
    int32_t y2 = d.y + d.h > PG_H ? PG_H : d.y + d.h;
    if (x2 <= x1 || y2 <= y1) {
        return;
    }
    gsp_rect_t r = {x1, y1, x2, y2};
    esp_gsp_err_t err = esp_gsp_canvas_invalidate_dirty(s.ui, GSP_BIND_SURFACE, r);
    if (err != ESP_GSP_OK) {
        ESP_LOGW(TAG, "invalidate failed (%d)", err);
    }
}

static void draw(const esp_gsp_canvas_surface_t *sf, void *ctx)
{
    if (!sf || !sf->pixels || sf->pixel_format != ESP_GSP_CANVAS_PIXEL_RGB565) {
        return;
    }
    if (sf->x >= PG_W || sf->y >= PG_H || sf->width > PG_W - sf->x || sf->height > PG_H - sf->y ||
        sf->stride_bytes < sf->width * 2U) {
        return;
    }
    for (unsigned y = 0; y < sf->height; y++) {
        memcpy((uint8_t *)sf->pixels + (size_t)y * sf->stride_bytes, s.fb + (size_t)(sf->y + y) * PG_W + sf->x,
               (size_t)sf->width * 2);
    }
}

static bool intercept(esp_gsp_handle_t ui, int32_t x, int32_t y, bool pressed, void *ctx)
{
    app_ui_pointer(s.app, (int)x, (int)y, pressed, now_ms());
    flush();
    return true;
}

static void tick(esp_gsp_handle_t ui, void *ctx)
{
    uint32_t now = now_ms();
    static uint32_t last_tick;
    if (last_tick && now - last_tick > 250) {
        ESP_LOGW(TAG, "render task stalled %lu ms", (unsigned long)(now - last_tick));
    }
    last_tick = now;
    pointer_sample_t p;
    /* One remote sample per tick so a quick press and release stay two events. */
    if (s.remote && xQueueReceive(s.remote, &p, 0) == pdTRUE) {
        app_ui_pointer(s.app, p.x, p.y, p.pressed, now);
    }
    if (atomic_exchange(&s.ai_pending, false)) {
        app_ui_key_ai(s.app, now);
    }
    app_input_t ev;
    for (int i = 0; i < INPUTS_PER_TICK && xQueueReceive(s.input, &ev, 0) == pdTRUE; i++) {
        app_ui_input(s.app, &ev, now);
    }
    unsigned lost = atomic_exchange(&s.dropped, 0);
    if (lost) {
        ESP_LOGW(TAG, "%u input events dropped", lost);
    }
    const uint32_t t_in = now_ms();
    char tested[sizeof(s.test_cmd)] = "";
    if (atomic_exchange(&s.test_pending, false)) {
        snprintf(tested, sizeof(tested), "%s", s.test_cmd);
        s.test_len = run_test(s.test_cmd, s.test_out, s.test_cap);
        xSemaphoreGive(s.test_done);
    }
    const uint32_t t_test = now_ms();
    app_ui_tick(s.app, now);
    if (s.last_lock && xSemaphoreTake(s.last_lock, 0) == pdTRUE) {
        snprintf(s.last_page, sizeof(s.last_page), "%s", app_ui_page_name(s.app));
        s.last_sheet = app_ui_sheet_open(s.app);
        xSemaphoreGive(s.last_lock);
    }
    const uint32_t t_app = now_ms();
    flush();
    const uint32_t t_end = now_ms();
    if (t_end - now > 250) {
        ESP_LOGW(TAG, "tick took %lu ms: input %lu, test \"%s\" %lu, app %lu, draw %lu", (unsigned long)(t_end - now),
                 (unsigned long)(t_in - now), tested, (unsigned long)(t_test - t_in), (unsigned long)(t_app - t_test),
                 (unsigned long)(t_end - t_app));
    }
    UBaseType_t stack_free = uxTaskGetStackHighWaterMark(NULL);
    if (stack_free < s.stack_free_min) {
        s.stack_free_min = stack_free;
        ESP_LOGI(TAG, "render task stack: %u bytes never used", (unsigned)stack_free);
    }
    uint16_t *dst = atomic_exchange(&s.snap_dst, NULL);
    if (dst) {
        memcpy(dst, s.fb, (size_t)PG_W * PG_H * sizeof(uint16_t));
        xSemaphoreGive(s.snap_done);
    }
}

esp_err_t app_gsp_snapshot(uint16_t *dst, uint32_t timeout_ms)
{
    ESP_RETURN_ON_FALSE(dst && s.snap_lock && s.snap_done, ESP_ERR_INVALID_STATE, TAG, "snapshot");
    if (xSemaphoreTake(s.snap_lock, pdMS_TO_TICKS(timeout_ms)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }
    xSemaphoreTake(s.snap_done, 0);
    atomic_store(&s.snap_dst, dst);
    esp_err_t err = ESP_OK;
    if (xSemaphoreTake(s.snap_done, pdMS_TO_TICKS(timeout_ms)) != pdTRUE) {
        if (atomic_exchange(&s.snap_dst, NULL)) {
            err = ESP_ERR_TIMEOUT;
        } else {
            /* The render task took the request just now: let it finish writing dst. */
            xSemaphoreTake(s.snap_done, portMAX_DELAY);
        }
    }
    xSemaphoreGive(s.snap_lock);
    return err;
}

static void on_ai(void *ctx)
{
    atomic_store(&s.ai_pending, true);
}

/* ---- ESP-Iris RPCs ------------------------------------------------------------- */
static int16_t clamp_axis(int16_t v)
{
    return v < 0 ? 0 : v > 479 ? 479 : v;
}

static esp_err_t pointer_rpc(const esp_iris_rpc_request_t *req, uint8_t *resp, size_t cap, size_t *size, void *ctx)
{
    if (!req || !req->payload || !resp || !size) {
        return ESP_ERR_INVALID_ARG;
    }
    if (req->payload_size != POINTER_MESSAGE_SIZE || cap < POINTER_MESSAGE_SIZE || req->payload[0] > 2) {
        return ESP_ERR_INVALID_SIZE;
    }
    const pointer_sample_t p = {
        .x = clamp_axis((int16_t)(req->payload[2] | req->payload[3] << 8)),
        .y = clamp_axis((int16_t)(req->payload[4] | req->payload[5] << 8)),
        .pressed = req->payload[0] != 2,
    };
    if (!s.remote || xQueueSend(s.remote, &p, 0) != pdTRUE) {
        return ESP_FAIL;
    }
    memcpy(resp, req->payload, POINTER_MESSAGE_SIZE);
    *size = POINTER_MESSAGE_SIZE;
    return ESP_OK;
}

static esp_err_t input_rpc(const esp_iris_rpc_request_t *req, uint8_t *resp, size_t cap, size_t *size, void *ctx)
{
    if (!req || !req->payload || !resp || !size || req->payload_size != sizeof(app_input_t) || cap < 1) {
        return ESP_ERR_INVALID_ARG;
    }
    app_input_t ev;
    memcpy(&ev, req->payload, sizeof(ev));
    if (ev.kind < PI_KEY || ev.kind > PI_DIAL) {
        return ESP_ERR_INVALID_ARG;
    }
    resp[0] = xQueueSend(s.input, &ev, 0) == pdTRUE;
    *size = 1;
    return resp[0] ? ESP_OK : ESP_FAIL;
}

#define BOOT_MARKS 16
#define DMA_CAPS (MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL)
static struct {
    const char *step;
    uint32_t internal, dma, dma_big;
} s_marks[BOOT_MARKS];
static atomic_int s_nmarks;

void app_gsp_boot_mark(const char *step)
{
    int idx = atomic_load_explicit(&s_nmarks, memory_order_relaxed);
    if (idx < BOOT_MARKS) {
        s_marks[idx].step = step;
        s_marks[idx].internal = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
        s_marks[idx].dma = heap_caps_get_free_size(DMA_CAPS);
        s_marks[idx].dma_big = heap_caps_get_largest_free_block(DMA_CAPS);
        atomic_store_explicit(&s_nmarks, idx + 1, memory_order_release);
    }
}

static esp_err_t state_rpc(const esp_iris_rpc_request_t *req, uint8_t *resp, size_t cap, size_t *size, void *ctx)
{
    if (!req || !resp || !size) {
        return ESP_ERR_INVALID_ARG;
    }
    app_snapshot_t *snap = heap_caps_calloc(1, sizeof(*snap), MALLOC_CAP_SPIRAM);
    if (!snap) {
        return ESP_ERR_NO_MEM;
    }
    usbh_snapshot(snap);
    const app_bus_t bus = (app_bus_t)snap->bus;
    const uint8_t ndev = snap->ndev;
    heap_caps_free(snap);
    char page[24] = "";
    bool sheet = false;
    if (s.last_lock && xSemaphoreTake(s.last_lock, pdMS_TO_TICKS(50)) == pdTRUE) {
        snprintf(page, sizeof(page), "%s", s.last_page);
        sheet = s.last_sheet;
        xSemaphoreGive(s.last_lock);
    }
    int n = snprintf((char *)resp, cap,
                     "{\"page\":\"%s\",\"sheet\":%s,\"bus\":\"%s\",\"ndev\":%u,\"input_size\":%u,"
                     "\"heap\":{\"internal\":%u,\"internal_big\":%u,\"dma\":%u,\"dma_big\":%u,\"dma_min\":%u,"
                     "\"psram\":%u},\"boot\":[",
                     page, sheet ? "true" : "false",
                     usbh_bus_name(bus), (unsigned)ndev,
                     (unsigned)sizeof(app_input_t), (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                     (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
                     (unsigned)heap_caps_get_free_size(DMA_CAPS), (unsigned)heap_caps_get_largest_free_block(DMA_CAPS),
                     (unsigned)heap_caps_get_minimum_free_size(DMA_CAPS),
                     (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    const int nmarks = atomic_load_explicit(&s_nmarks, memory_order_acquire);
    for (int i = 0; i < nmarks && n > 0 && (size_t)n < cap; i++) {
        int add = snprintf((char *)resp + n, cap - (size_t)n, "%s[\"%s\",%u,%u,%u]", i ? "," : "", s_marks[i].step,
                           (unsigned)s_marks[i].internal, (unsigned)s_marks[i].dma, (unsigned)s_marks[i].dma_big);
        if (add < 0) {
            return ESP_ERR_INVALID_SIZE;
        }
        n += add;
    }
    if (n > 0 && (size_t)n < cap) {
        int add = snprintf((char *)resp + n, cap - (size_t)n, "]}");
        if (add < 0) {
            return ESP_ERR_INVALID_SIZE;
        }
        n += add;
    }
    if (n < 0 || (size_t)n >= cap) {
        return ESP_ERR_INVALID_SIZE;
    }
    *size = (size_t)n;
    return ESP_OK;
}

/* Appends to buf at *n; on overflow leaves *n unchanged and returns false. */
static bool json_add(char *buf, size_t cap, int *n, const char *fmt, ...)
{
    if (!buf || !n || *n < 0 || (size_t)*n >= cap) {
        return false;
    }
    const size_t avail = cap - (size_t)*n;
    va_list ap;
    va_start(ap, fmt);
    const int add = vsnprintf(buf + *n, avail, fmt, ap);
    va_end(ap);
    if (add < 0 || (size_t)add >= avail) {
        buf[*n] = '\0';
        return false;
    }
    *n += add;
    return true;
}

/* Device names come from descriptors: keep them short and JSON-safe. */
static void json_name(char *dst, size_t cap, const char *src)
{
    size_t i = 0;
    for (; src[i] && i + 1 < cap; i++) {
        const unsigned char c = (unsigned char)src[i];
        dst[i] = (c < 0x20 || c == '"' || c == '\\' || c >= 0x7F) ? '?' : (char)c;
    }
    dst[i] = '\0';
}

/* Arrays, to fit eight devices in one RPC body:
 * bat [percent, charging, mA], cam [state, w, h, fps, stream, streams],
 * aud [usb_mic, usb_spk, level, source, sink, recording, playing, monitoring, tune_hz10],
 * drv [state, total_mb, free_mb],
 * lib [nand_ok, total_kb, free_kb, photos, recordings, notes, time-lapses],
 * dev [addr, "vid:pid", kind, speed, status, reason, hub_port, mA, caps, name]. */
static esp_err_t live_rpc(const esp_iris_rpc_request_t *req, uint8_t *resp, size_t cap, size_t *size, void *ctx)
{
    if (!resp || !size || cap < 64) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!s.last_lock || xSemaphoreTake(s.last_lock, pdMS_TO_TICKS(100)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }
    const app_snapshot_t *p = &s_last;
    char *out = (char *)resp;
    int n = 0;
    bool ok = json_add(out, cap, &n,
                       "{\"bus\":\"%s\",\"oc\":%d,\"gen\":%u,\"bat\":[%u,%d,%d],\"cam\":[%u,%u,%u,%u,%u,%u],"
                       "\"aud\":[%d,%d,%u,%u,%u,%d,%d,%d,%u],\"drv\":[%u,%lu,%lu],"
                       "\"lib\":[%d,%lu,%lu,%u,%u,%u,%u],\"dev\":[",
                       usbh_bus_name((app_bus_t)p->bus), p->overcurrent, p->dev_gen, p->battery, p->charging,
                       p->battery_ma, p->cam, p->cam_w, p->cam_h, p->cam_fps, p->cam_stream, p->cam_streams,
                       p->usb_mic, p->usb_spk, p->level, p->source, p->sink, p->recording, p->playing,
                       p->monitoring, p->tune_hz10, p->drive, (unsigned long)p->drive_total_mb,
                       (unsigned long)p->drive_free_mb, p->nand_ok, (unsigned long)p->nand_total_kb,
                       (unsigned long)p->nand_free_kb, p->n_media[PM_PHOTO], p->n_media[PM_REC],
                       p->n_media[PM_NOTE], p->n_media[PM_LAPSE]);
    if (!ok) {
        xSemaphoreGive(s.last_lock);
        return ESP_ERR_INVALID_SIZE;
    }
    int listed = 0;
    for (int i = 0; ok && i < p->ndev && i < APP_DEVS; i++) {
        const app_dev_t *d = &p->dev[i];
        char name[21];
        json_name(name, sizeof(name), d->name);
        ok = json_add(out, cap, &n, "%s[%u,\"%04x:%04x\",%u,%u,%u,%u,%u,%u,%lu,\"%s\"]", i ? "," : "", d->addr,
                      d->vid, d->pid, d->kind, d->speed, d->status, d->reason, d->hub_port, d->ma,
                      (unsigned long)d->caps, name);
        listed += ok;
    }
    ok = json_add(out, cap, &n, "],\"more\":%d}", p->ndev - listed);
    xSemaphoreGive(s.last_lock);
    if (!ok) {
        return ESP_ERR_INVALID_SIZE;
    }
    *size = (size_t)n;
    return ESP_OK;
}

/* {"audio":[loops,"step"],"tasks":[[name, eTaskState or -1 when absent, free stack bytes]]} */
static esp_err_t tasks_rpc(const esp_iris_rpc_request_t *req, uint8_t *resp, size_t cap, size_t *size, void *ctx)
{
    static const char *const names[] = {
        "app_audio", "app_aio", "app_cam", "app_lib", "app_pics", "usbh_lib", "usbh_mon", "usbh_hid",
        "hid_drv",    "usbh_uvc", "uvc_drv",  "usbh_uac", "uac_drv",   "usbh_msc", "msc_drv",
    };
    if (!resp || !size || cap < 64) {
        return ESP_ERR_INVALID_ARG;
    }
    char *out = (char *)resp;
    int n = 0;
    uint32_t loops;
    const char *step;
    app_audio_debug(&loops, &step);
    bool ok = json_add(out, cap, &n, "{\"audio\":[%lu,\"%s\"],\"tasks\":[", (unsigned long)loops, step);
    for (size_t i = 0; ok && i < sizeof(names) / sizeof(names[0]); i++) {
        TaskHandle_t t = xTaskGetHandle(names[i]);
        ok = json_add(out, cap, &n, "%s[\"%s\",%d,%u]", i ? "," : "", names[i], t ? (int)eTaskGetState(t) : -1,
                      t ? (unsigned)uxTaskGetStackHighWaterMark(t) : 0U);
    }
    if (!ok || !json_add(out, cap, &n, "]}")) {
        return ESP_ERR_INVALID_SIZE;
    }
    *size = (size_t)n;
    return ESP_OK;
}

static bool run_step(const char *cmd)
{
    const app_platform_t *pf = &s.pf;
    char name[APP_FILE_NAME];
    unsigned a = 0, b = 0, c = 0;
    bool ok = false;
    if (!strcmp(cmd, "rec_start")) {
        ok = pf->rec_start(pf->ctx);
    } else if (!strcmp(cmd, "rec_stop")) {
        pf->rec_stop(pf->ctx);
        ok = true;
    } else if (!strcmp(cmd, "play_stop")) {
        pf->play_stop(pf->ctx);
        ok = true;
    } else if (!strncmp(cmd, "play ", 5) && sscanf(cmd + 5, "%63s", name) == 1) {
        ok = pf->play_start(pf->ctx, PM_REC, name);
    } else if (sscanf(cmd, "delete %63s", name) == 1) {
        ok = pf->media_delete(pf->ctx, PM_REC, name);
    } else if (sscanf(cmd, "tuner %u", &a) == 1) {
        pf->tuner(pf->ctx, a != 0);
        ok = true;
    } else if (sscanf(cmd, "note %u %u", &a, &b) == 2 && a < 128 && b < 128) {
        pf->synth_note(pf->ctx, (uint8_t)a, (uint8_t)b, b != 0);
        ok = true;
    } else if (sscanf(cmd, "tone %u %u %u", &a, &b, &c) == 3 && a < 20000 && b <= 10000 && c <= 100) {
        pf->tone(pf->ctx, (uint16_t)a, (uint16_t)b, (uint8_t)c);
        ok = true;
    } else if (sscanf(cmd, "fake %u", &a) == 1 && a < PK__COUNT) {
        s.fake_kind = (uint8_t)a;
        s.fake_gen++;
        ok = true;
    } else if (sscanf(cmd, "camera %u", &a) == 1 && a < 4 && pf->camera_stream && pf->camera_run) {
        pf->camera_stream(pf->ctx, (int)a);
        pf->camera_run(pf->ctx, true);
        ok = true;
    } else if (!strcmp(cmd, "camera_stop") && pf->camera_run) {
        pf->camera_run(pf->ctx, false);
        ok = true;
    }
    return ok;
}

/* Render task. "rec_start", "rec_stop", "play NAME", "play_stop", "delete NAME", "tuner 0|1",
 * "note NOTE VELOCITY" (0 releases), "tone HZ MS VOLUME", "fake KIND" (a app_kind_t device
 * at address 99 for the UI, 0 removes it); several joined by ';' run in one
 * tick. Answers {"ok":bool}. "list" answers "rec":[[name, ms]] for the newest eight recordings;
 * "state" the audio engine (rec_ms stays the last take's after it stops); "probe" what the
 * tuner hears (needs "tuner 1"). "camera N" and "camera_stop" use the same
 * platform operations as the UI; "camera_probe" reports received, decoded and
 * saved frame counters. "inputs" counts only real USB input, never RPC injection. */
static int run_test(const char *cmd, char *out, size_t cap)
{
    int n = 0;
    if (!strncmp(cmd, "usb_", 4)) {
        /* Native bus operations are asynchronous; usb_bus reads their result.
         * This exercises the physical link, not synthetic device callbacks. */
        bool status = !strcmp(cmd, "usb_bus");
        esp_err_t err = ESP_ERR_INVALID_ARG;
        if (status) {
            err = ESP_OK;
        } else if (!strcmp(cmd, "usb_suspend")) {
            err = usb_host_lib_root_port_suspend();
        } else if (!strcmp(cmd, "usb_resume")) {
            err = usb_host_lib_root_port_resume();
        } else if (!strcmp(cmd, "usb_power 0") || !strcmp(cmd, "usb_power 1")) {
            err = usb_host_lib_set_root_port_power(cmd[10] == '1');
        }
        usb_host_lib_info_t info = {0};
        esp_err_t info_err = usb_host_lib_info(&info);
        return json_add(out, cap, &n,
                        "{\"ok\":%s,\"result\":\"%s\",\"pending\":%s,\"suspended\":%s,"
                        "\"devices\":%d,\"clients\":%d}",
                        err == ESP_OK && info_err == ESP_OK ? "true" : "false",
                        esp_err_to_name(err == ESP_OK ? info_err : err),
                        !status && err == ESP_OK ? "true" : "false",
                        info.root_port_suspended ? "true" : "false", info.num_devices, info.num_clients)
                   ? n : 0;
    }
    if (!strncmp(cmd, "drive_probe", 11) || !strncmp(cmd, "drive_hash", 10)) {
        return app_lib_drive_probe(cmd, out, cap);
    }
    if (!strncmp(cmd, "txpcm_", 6)) {
        return usbh_txpcm_command(cmd, out, cap);
    }
    if (!strncmp(cmd, "yin_", 4)) {
        return app_audio_yin_diag(cmd, out, cap);
    }
    if (!strncmp(cmd, "wav_", 4)) {
        return app_audio_wav_diag(cmd, out, cap);
    }
    if (!strncmp(cmd, "audio_", 6)) {
        return app_audio_file_diag(cmd, out, cap);
    }
    if (!strcmp(cmd, "camera_probe")) {
        int length = app_cam_diagnostics(out, cap);
        return length >= 0 && (size_t)length < cap ? length : 0;
    }
    if (!strcmp(cmd, "inputs")) {
        uint32_t counts[PI_DIAL + 1];
        app_input_t last;
        portENTER_CRITICAL(&s_usb_inputs.lock);
        memcpy(counts, s_usb_inputs.counts, sizeof(counts));
        last = s_usb_inputs.last;
        portEXIT_CRITICAL(&s_usb_inputs.lock);
        return json_add(out, cap, &n,
                        "{\"counts\":[%lu,%lu,%lu,%lu,%lu,%lu],\"kind\":%u,\"dev\":%u,"
                        "\"key\":[%u,%u,%u],\"mouse\":[%d,%d,%d,%u],\"media\":[%u,%u]}",
                        (unsigned long)counts[PI_KEY], (unsigned long)counts[PI_MOUSE],
                        (unsigned long)counts[PI_PAD], (unsigned long)counts[PI_MEDIA],
                        (unsigned long)counts[PI_MIDI], (unsigned long)counts[PI_DIAL], last.kind, last.dev,
                        last.kind == PI_KEY ? last.key.usage : 0, last.kind == PI_KEY ? last.key.mods : 0,
                        last.kind == PI_KEY ? last.key.down : 0, last.kind == PI_MOUSE ? last.mouse.dx : 0,
                        last.kind == PI_MOUSE ? last.mouse.dy : 0, last.kind == PI_MOUSE ? last.mouse.wheel : 0,
                        last.kind == PI_MOUSE ? last.mouse.buttons : 0,
                        last.kind == PI_MEDIA ? last.media.usage : 0, last.kind == PI_MEDIA ? last.media.down : 0)
                   ? n : 0;
    }
    if (!strcmp(cmd, "state") || !strcmp(cmd, "probe")) {
        static EXT_RAM_BSS_ATTR app_snapshot_t snap;
        if (!strcmp(cmd, "state")) {
            app_audio_snapshot(&snap);
            return json_add(out, cap, &n,
                            "{\"ok\":true,\"rec\":%d,\"play\":%d,\"rec_ms\":%lu,\"play_ms\":%lu,\"total_ms\":%lu,"
                            "\"level\":%u,\"source\":%u,\"sink\":%u,\"usb_mic\":%d,\"usb_spk\":%d}",
                            snap.recording, snap.playing, (unsigned long)snap.rec_ms, (unsigned long)snap.play_ms,
                            (unsigned long)snap.play_total_ms, snap.level, snap.source, snap.sink, snap.usb_mic,
                            snap.usb_spk)
                       ? n
                       : 0;
        }
        float peak, rms;
        app_audio_probe(&peak, &rms);
        app_audio_snapshot(&snap);
        return json_add(out, cap, &n, "{\"ok\":true,\"peak\":%.0f,\"rms\":%.4f,\"yin\":%.1f}", (double)peak,
                        (double)rms, snap.tune_hz10 / 10.0)
                   ? n
                   : 0;
    }
    if (!strcmp(cmd, "list")) {
        enum { LISTED = 8 };
        char name[APP_FILE_NAME];
        app_file_t *files = heap_caps_malloc(sizeof(app_file_t) * LISTED, MALLOC_CAP_SPIRAM);
        const int k = files ? s.pf.media_list(s.pf.ctx, PM_REC, files, LISTED, 0) : -1;
        bool fit = json_add(out, cap, &n, "{\"ok\":%s,\"rec\":[", k >= 0 ? "true" : "false");
        for (int i = 0; fit && i < k; i++) {
            json_name(name, sizeof(name), files[i].name);
            fit = json_add(out, cap, &n, "%s[\"%s\",%lu]", i ? "," : "", name, (unsigned long)files[i].size);
        }
        heap_caps_free(files);
        return fit && json_add(out, cap, &n, "]}") ? n : 0;
    }
    char steps[sizeof(s.test_cmd)], *save = NULL;
    snprintf(steps, sizeof(steps), "%s", cmd);
    bool ok = true, any = false;
    for (char *step = strtok_r(steps, ";", &save); step; step = strtok_r(NULL, ";", &save)) {
        any = true;
        ok &= run_step(step);
    }
    ok &= any;
    return json_add(out, cap, &n, "{\"ok\":%s}", ok ? "true" : "false") ? n : 0;
}

static esp_err_t audio_import_rpc(const esp_iris_rpc_request_t *req, uint8_t *resp, size_t cap,
                                  size_t *size, void *ctx)
{
    (void)ctx;
    if (!req || !req->payload || !resp || !size) {
        return ESP_ERR_INVALID_ARG;
    }
    const int n = app_audio_import_diag(req->payload, req->payload_size, (char *)resp, cap);
    if (n <= 0 || (size_t)n >= cap) {
        return ESP_ERR_INVALID_SIZE;
    }
    *size = (size_t)n;
    return ESP_OK;
}

static esp_err_t test_rpc(const esp_iris_rpc_request_t *req, uint8_t *resp, size_t cap, size_t *size, void *ctx)
{
    if (!req || !req->payload || !resp || !size || !req->payload_size || req->payload_size >= sizeof(s.test_cmd) ||
        cap < 64) {
        return ESP_ERR_INVALID_ARG;
    }
    if (xSemaphoreTake(s.test_lock, pdMS_TO_TICKS(100)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }
    memcpy(s.test_cmd, req->payload, req->payload_size);
    s.test_cmd[req->payload_size] = '\0';
    s.test_out = (char *)resp;
    s.test_cap = cap;
    s.test_len = 0;
    xSemaphoreTake(s.test_done, 0);
    atomic_store(&s.test_pending, true);
    bool done = xSemaphoreTake(s.test_done, pdMS_TO_TICKS(TEST_TIMEOUT_MS)) == pdTRUE;
    if (!done && !atomic_exchange(&s.test_pending, false)) {
        /* The render task took the command: it still writes resp. */
        xSemaphoreTake(s.test_done, portMAX_DELAY);
        done = true;
    }
    const int len = s.test_len;
    xSemaphoreGive(s.test_lock);
    if (!done) {
        return ESP_ERR_TIMEOUT;
    }
    if (len <= 0 || (size_t)len > cap) {
        return ESP_ERR_INVALID_SIZE;
    }
    *size = (size_t)len;
    return ESP_OK;
}

esp_err_t app_gsp_start(esp_gsp_handle_t ui)
{
    esp_err_t err = ESP_OK;
    s.ui = ui;
    s.fb = heap_caps_calloc(PG_W * PG_H, sizeof(uint16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s.fb) {
        return ESP_ERR_NO_MEM;
    }
    app_board_device_name(s.device, sizeof(s.device));
    snprintf(s.firmware, sizeof(s.firmware), "%s", esp_app_get_description()->version);
    s.input = xQueueCreate(INPUT_QUEUE, sizeof(app_input_t));
    s.remote = xQueueCreate(32, sizeof(pointer_sample_t));
    s.snap_lock = xSemaphoreCreateMutex();
    s.snap_done = xSemaphoreCreateBinary();
    s.last_lock = xSemaphoreCreateMutex();
    s.test_lock = xSemaphoreCreateMutex();
    s.test_done = xSemaphoreCreateBinary();
    if (!s.input || !s.remote || !s.snap_lock || !s.snap_done || !s.last_lock || !s.test_lock || !s.test_done) {
        err = ESP_ERR_NO_MEM;
        goto fail;
    }
    /* Load the saved language and brightness before the UI reads them.
     * Boot key (left of USB-C) also maps to back for one-handed use. */
    if ((err = app_board_init(on_ai, on_ai, NULL)) != ESP_OK) {
        goto fail;
    }
    app_gsp_boot_mark("board");

    app_platform_t pf = {0};
    pf.snapshot = pf_snapshot;
    pf.haptic = pf_haptic;
    pf.rumble = pf_rumble;
    pf.set_brightness = pf_brightness;
    pf.save_lang = pf_lang;
    pf.enter_vibe = pf_enter_vibe;
    pf.wifi_scan = pf_wifi_scan;
    pf.wifi_list = pf_wifi_list;
    pf.wifi_join = pf_wifi_join;
    pf.wifi_forget = pf_wifi_forget;
    app_lib_bind(&pf);
    app_cam_bind(&pf);
    app_audio_bind(&pf);
    s.pf = pf;

    const usbh_config_t cfg = {.on_input = on_input};
    /* Without the host the UI still runs, so Wi-Fi and Vibe Mode stay reachable. */
    const esp_err_t usb_err = usbh_start(&cfg);
    if (usb_err != ESP_OK) {
        ESP_LOGE(TAG, "USB host unavailable (%s)", esp_err_to_name(usb_err));
    }
    app_gsp_boot_mark("usb");

    s.app = app_ui_create(&pf, app_board_lang(), s.fb, PG_W);
    if (!s.app) {
        err = ESP_ERR_NO_MEM;
        goto fail;
    }
    app_ui_tick(s.app, now_ms());
    app_ui_render(s.app);
    snprintf(s.last_page, sizeof(s.last_page), "%s", app_ui_page_name(s.app));
    s.last_sheet = app_ui_sheet_open(s.app);

    static const esp_iris_rpc_handler_t rpcs[] = {
        pointer_rpc, input_rpc, state_rpc, live_rpc, tasks_rpc, test_rpc, audio_import_rpc,
    };
    for (unsigned i = 0; i < sizeof(rpcs) / sizeof(rpcs[0]); i++) {
        if (esp_iris_rpc_register(RPC_SERVICE_ID, i + 1U, rpcs[i], NULL) != ESP_OK) {
            ESP_LOGW(TAG, "remote RPC %u unavailable", i + 1U);
        }
    }
    if (esp_gsp_canvas_set_draw_cb(ui, GSP_BIND_SURFACE, draw, NULL) != ESP_GSP_OK ||
        esp_gsp_set_input_interceptor(ui, intercept, NULL) != ESP_GSP_OK ||
        esp_gsp_timer_create(ui, TICK_MS, tick, NULL) == NULL) {
        err = ESP_FAIL;
        goto fail;
    }
    ESP_LOGI(TAG, "USB Host UI ready (%s)", s.firmware);
    return ESP_OK;

fail:
    if (s.app) { app_ui_destroy(s.app); s.app = NULL; }
    if (s.test_done) { vSemaphoreDelete(s.test_done); s.test_done = NULL; }
    if (s.test_lock) { vSemaphoreDelete(s.test_lock); s.test_lock = NULL; }
    if (s.last_lock) { vSemaphoreDelete(s.last_lock); s.last_lock = NULL; }
    if (s.snap_done) { vSemaphoreDelete(s.snap_done); s.snap_done = NULL; }
    if (s.snap_lock) { vSemaphoreDelete(s.snap_lock); s.snap_lock = NULL; }
    if (s.remote) { vQueueDelete(s.remote); s.remote = NULL; }
    if (s.input) { vQueueDelete(s.input); s.input = NULL; }
    free(s.fb);
    s.fb = NULL;
    return err;
}
