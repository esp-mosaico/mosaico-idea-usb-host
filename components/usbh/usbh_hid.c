// SPDX-License-Identifier: Apache-2.0
// HID class: every interface is parsed from its report descriptor, decoded
// into a common state and turned into USB Host input events. Output (keyboard
// LEDs, Sony rumble) uses blocking control transfers, so it runs on USB Host's
// own task, never inside the driver callback.
#include <stdlib.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "hid_parse.h"
#include "usb/hid_host.h"
#include "usbh_priv.h"

static const char *TAG = "usbh_hid";

#define IFACES 8
#define REPORT_MAX 128
#define REPORT_TYPE_OUTPUT 0x02
#define BOOT_SUBCLASS 0x01

typedef enum { MAP_GENERIC, MAP_SONY } pad_map_t;
typedef enum { PAD_RUMBLE_NONE, PAD_RUMBLE_DS4, PAD_RUMBLE_DS5 } pad_rumble_t;

typedef struct {
    bool used, gone;
    hid_host_device_handle_t h;
    uint8_t addr;
    hid_desc_t *desc;
    hid_state_t st;
    app_input_t pad_prev;
    bool pad_sent;
    bool caps_lock;
    uint8_t leds;
    pad_map_t map;
    pad_rumble_t rumble_kind;
    uint8_t rumble;
    int64_t rumble_until;
} iface_t;

typedef enum { EV_CONNECT, EV_GONE, EV_LEDS, EV_RUMBLE } ev_type_t;
typedef struct {
    ev_type_t type;
    hid_host_device_handle_t h;
    uint8_t addr, value;
    uint16_t ms;
} ev_t;

static iface_t s_if[IFACES];
static QueueHandle_t s_q;
static SemaphoreHandle_t s_lock;

static const uint8_t BOOT_KBD[] = {
    0x05, 0x01, 0x09, 0x06, 0xA1, 0x01, 0x05, 0x07, 0x19, 0xE0, 0x29, 0xE7, 0x15, 0x00, 0x25, 0x01, 0x75, 0x01,
    0x95, 0x08, 0x81, 0x02, 0x95, 0x01, 0x75, 0x08, 0x81, 0x01, 0x95, 0x05, 0x75, 0x01, 0x05, 0x08, 0x19, 0x01,
    0x29, 0x05, 0x91, 0x02, 0x95, 0x01, 0x75, 0x03, 0x91, 0x01, 0x95, 0x06, 0x75, 0x08, 0x15, 0x00, 0x25, 0x65,
    0x05, 0x07, 0x19, 0x00, 0x29, 0x65, 0x81, 0x00, 0xC0,
};
static const uint8_t BOOT_MOUSE[] = {
    0x05, 0x01, 0x09, 0x02, 0xA1, 0x01, 0x09, 0x01, 0xA1, 0x00, 0x05, 0x09, 0x19, 0x01, 0x29, 0x03, 0x15, 0x00,
    0x25, 0x01, 0x95, 0x03, 0x75, 0x01, 0x81, 0x02, 0x95, 0x01, 0x75, 0x05, 0x81, 0x01, 0x05, 0x01, 0x09, 0x30,
    0x09, 0x31, 0x15, 0x81, 0x25, 0x7F, 0x75, 0x08, 0x95, 0x02, 0x81, 0x06, 0xC0, 0xC0,
};

static iface_t *find(hid_host_device_handle_t h)
{
    for (int i = 0; i < IFACES; i++) {
        if (s_if[i].used && s_if[i].h == h) {
            return &s_if[i];
        }
    }
    return NULL;
}

static pad_map_t map_for(uint16_t vid, uint16_t pid)
{
    if (vid == 0x054C || vid == 0x046D || vid == 0x057E ||
            (vid == 0x20D6 && (pid & 0xFFF0) == 0xA710) ||
            (vid == 0x0F0D && (pid == 0x00C1 || pid == 0x0092 || pid == 0x00F6))) {
        return MAP_SONY;
    }
    return MAP_GENERIC;
}

static pad_rumble_t rumble_for(uint16_t vid, uint16_t pid)
{
    if (vid != 0x054C) {
        return PAD_RUMBLE_NONE;
    }
    if (pid == 0x05C4 || pid == 0x09CC || pid == 0x0BA0) {
        return PAD_RUMBLE_DS4;
    }
    if (pid == 0x0CE6 || pid == 0x0DF2) {
        return PAD_RUMBLE_DS5;
    }
    return PAD_RUMBLE_NONE;
}

static uint32_t map_buttons(pad_map_t map, uint32_t raw)
{
    static const uint32_t generic[] = {PAD_A, PAD_B, PAD_X, PAD_Y, PAD_L1, PAD_R1, PAD_L2, PAD_R2,
                                       PAD_SELECT, PAD_START, PAD_L3, PAD_R3, PAD_HOME};
    static const uint32_t sony[] = {PAD_X, PAD_A, PAD_B, PAD_Y, PAD_L1, PAD_R1, PAD_L2, PAD_R2,
                                    PAD_SELECT, PAD_START, PAD_L3, PAD_R3, PAD_HOME, PAD_SELECT};
    const uint32_t *t = map == MAP_GENERIC ? generic : sony;
    int n = map == MAP_GENERIC ? 13 : 14;
    uint32_t out = 0;
    for (int i = 0; i < n; i++) {
        if (raw & (1u << i)) {
            out |= t[i];
        }
    }
    return out;
}

static uint32_t hat_bits(uint8_t hat)
{
    static const uint32_t dirs[8] = {PAD_UP, PAD_UP | PAD_RIGHT, PAD_RIGHT, PAD_DOWN | PAD_RIGHT,
                                     PAD_DOWN, PAD_DOWN | PAD_LEFT, PAD_LEFT, PAD_UP | PAD_LEFT};
    return hat < 8 ? dirs[hat] : 0;
}

static void emit_pad(iface_t *f)
{
    const hid_state_t *st = &f->st;
    app_input_t ev = {.kind = PI_PAD, .dev = f->addr};
    ev.pad.buttons = map_buttons(f->map, st->buttons) | hat_bits(st->hat);
    ev.pad.raw = st->buttons;
    ev.pad.raw_count = f->desc->buttons;
    ev.pad.lx = st->axis[HA_X];
    ev.pad.ly = st->axis[HA_Y];
    uint8_t m = st->axis_mask;
    bool zrz = (m & (1 << HA_Z)) && (m & (1 << HA_RZ));
    bool rxry = (m & (1 << HA_RX)) && (m & (1 << HA_RY));
    if (zrz) {
        ev.pad.rx = st->axis[HA_Z];
        ev.pad.ry = st->axis[HA_RZ];
        if (rxry) {
            ev.pad.lt = (uint8_t)(st->axis[HA_RX] + 127);
            ev.pad.rt = (uint8_t)(st->axis[HA_RY] + 127);
        }
    } else if (rxry) {
        ev.pad.rx = st->axis[HA_RX];
        ev.pad.ry = st->axis[HA_RY];
        if (m & (1 << HA_Z)) {
            int z = st->axis[HA_Z];
            ev.pad.lt = (uint8_t)(z > 0 ? z * 2 : 0);
            ev.pad.rt = (uint8_t)(z < 0 ? -z * 2 : 0);
        }
    }
    if (st->nsliders > 0) {
        ev.pad.lt = st->slider[0];
    }
    if (st->nsliders > 1) {
        ev.pad.rt = st->slider[1];
    }
    if (ev.pad.lt > 160) {
        ev.pad.buttons |= PAD_L2;
    }
    if (ev.pad.rt > 160) {
        ev.pad.buttons |= PAD_R2;
    }
    const app_input_t *p = &f->pad_prev;
    bool changed = !f->pad_sent || p->pad.buttons != ev.pad.buttons || p->pad.raw != ev.pad.raw ||
                   abs(p->pad.lx - ev.pad.lx) > 2 || abs(p->pad.ly - ev.pad.ly) > 2 ||
                   abs(p->pad.rx - ev.pad.rx) > 2 || abs(p->pad.ry - ev.pad.ry) > 2 ||
                   abs(p->pad.lt - ev.pad.lt) > 3 || abs(p->pad.rt - ev.pad.rt) > 3;
    if (changed) {
        f->pad_prev = ev;
        f->pad_sent = true;
        usbh_emit(&ev);
    }
}

static bool has_key(const uint8_t *keys, int n, uint8_t k)
{
    for (int i = 0; i < n; i++) {
        if (keys[i] == k) {
            return true;
        }
    }
    return false;
}

static bool has_media(const uint16_t *m, int n, uint16_t u)
{
    for (int i = 0; i < n; i++) {
        if (m[i] == u) {
            return true;
        }
    }
    return false;
}

static void key_event(iface_t *f, uint8_t usage, uint8_t mods, bool down)
{
    app_input_t ev = {.kind = PI_KEY, .dev = f->addr};
    ev.key.usage = usage;
    ev.key.mods = mods;
    ev.key.down = down;
    ev.key.cp = down ? hid_key_char(usage, mods, f->caps_lock) : 0;
    usbh_emit(&ev);
}

static void on_report(iface_t *f, const uint8_t *data, size_t len)
{
    hid_state_t old = f->st;
    unsigned seen = hid_decode(f->desc, data, len, &f->st);
    const hid_state_t *st = &f->st;
    if (seen & HS_KEYS) {
        for (int i = 0; i < 8; i++) {
            uint8_t bit = (uint8_t)(1u << i);
            if ((old.mods ^ st->mods) & bit) {
                key_event(f, (uint8_t)(0xE0 + i), st->mods, st->mods & bit);
            }
        }
        for (int i = 0; i < old.nkeys; i++) {
            if (!has_key(st->keys, st->nkeys, old.keys[i])) {
                key_event(f, old.keys[i], st->mods, false);
            }
        }
        for (int i = 0; i < st->nkeys; i++) {
            if (!has_key(old.keys, old.nkeys, st->keys[i])) {
                uint8_t k = st->keys[i];
                if (k == KU_CAPS) {
                    f->caps_lock = !f->caps_lock;
                    ev_t ev = {.type = EV_LEDS, .h = f->h, .value = (uint8_t)((f->leds & ~2) | (f->caps_lock ? 2 : 0))};
                    if (uxQueueSpacesAvailable(s_q) > 8) {
                        xQueueSend(s_q, &ev, 0);
                    }
                }
                key_event(f, k, st->mods, true);
            }
        }
    }
    if (seen & HS_MOUSE) {
        if (st->dx || st->dy || st->wheel || st->pan || st->mbuttons != old.mbuttons) {
            app_input_t ev = {.kind = PI_MOUSE, .dev = f->addr};
            ev.mouse.dx = st->dx;
            ev.mouse.dy = st->dy;
            ev.mouse.wheel = st->wheel;
            ev.mouse.pan = st->pan;
            ev.mouse.buttons = st->mbuttons;
            usbh_emit(&ev);
        }
    }
    if (seen & HS_MEDIA) {
        for (int i = 0; i < old.nmedia; i++) {
            if (!has_media(st->media, st->nmedia, old.media[i])) {
                app_input_t ev = {.kind = PI_MEDIA, .dev = f->addr, .media = {.usage = old.media[i], .down = false}};
                usbh_emit(&ev);
            }
        }
        for (int i = 0; i < st->nmedia; i++) {
            if (!has_media(old.media, old.nmedia, st->media[i])) {
                app_input_t ev = {.kind = PI_MEDIA, .dev = f->addr, .media = {.usage = st->media[i], .down = true}};
                usbh_emit(&ev);
            }
        }
    }
    if (seen & HS_DIAL) {
        if (st->dial || st->dial_button != old.dial_button) {
            app_input_t ev = {.kind = PI_DIAL, .dev = f->addr};
            int16_t d = st->dial;
            ev.dial.delta = (int8_t)(d < -127 ? -127 : d > 127 ? 127 : d);
            ev.dial.down = st->dial_button;
            ev.dial.press_changed = st->dial_button != old.dial_button;
            usbh_emit(&ev);
        }
    }
    if (seen & HS_PAD) {
        emit_pad(f);
    }
}

static void iface_cb(hid_host_device_handle_t h, const hid_host_interface_event_t event, void *arg)
{
    (void)arg;
    if (event == HID_HOST_INTERFACE_EVENT_INPUT_REPORT) {
        uint8_t buf[REPORT_MAX];
        size_t len = 0;
        if (hid_host_device_get_raw_input_report_data(h, buf, sizeof(buf), &len) == ESP_OK && len) {
            xSemaphoreTake(s_lock, portMAX_DELAY);
            iface_t *f = find(h);
            if (f && !f->gone && f->desc) {
                on_report(f, buf, len);
            }
            xSemaphoreGive(s_lock);
        }
    } else if (event == HID_HOST_INTERFACE_EVENT_DISCONNECTED) {
        /* hid_host frees hid_device immediately after this callback returns;
         * mark the interface gone under s_lock now so queued LED/rumble tasks
         * never issue class requests against a dangling hid_device handle. */
        xSemaphoreTake(s_lock, portMAX_DELAY);
        iface_t *f = find(h);
        if (f) {
            f->gone = true;
            f->rumble = 0;
        }
        xSemaphoreGive(s_lock);
        ev_t ev = {.type = EV_GONE, .h = h};
        if (xQueueSend(s_q, &ev, 0) != pdTRUE) {
            ESP_LOGW(TAG, "HID queue full: deferred disconnect reap");
        }
    } else if (event == HID_HOST_INTERFACE_EVENT_TRANSFER_ERROR) {
        ESP_LOGW(TAG, "transfer error");
    }
}

static void driver_cb(hid_host_device_handle_t h, const hid_host_driver_event_t event, void *arg)
{
    (void)arg;
    if (event == HID_HOST_DRIVER_EVENT_CONNECTED) {
        ev_t ev = {.type = EV_CONNECT, .h = h};
        if (xQueueSend(s_q, &ev, 0) != pdTRUE) {
            ESP_LOGW(TAG, "HID queue full: dropped connect");
        }
    }
}

static uint32_t caps_of(const hid_desc_t *d, uint16_t vid, uint16_t pid)
{
    uint32_t caps = 0;
    if (d->apps & HID_APP_KEYBOARD) {
        caps |= PCAP_KEYS | (d->leds ? PCAP_LEDS : 0);
    }
    if (d->apps & HID_APP_MOUSE) {
        caps |= PCAP_POINTER | PCAP_WHEEL;
    }
    if (d->apps & HID_APP_GAMEPAD) {
        caps |= PCAP_PAD | (rumble_for(vid, pid) ? PCAP_RUMBLE : 0);
    }
    if (d->apps & HID_APP_CONSUMER) {
        caps |= PCAP_MEDIA;
    }
    if (d->apps & HID_APP_DIAL) {
        caps |= PCAP_DIAL;
    }
    if (d->apps & HID_APP_TOUCH) {
        caps |= PCAP_TOUCH;
    }
    return caps;
}

static void on_connect(hid_host_device_handle_t h)
{
    hid_host_dev_params_t p;
    if (hid_host_device_get_params(h, &p) != ESP_OK) {
        return;
    }
    const hid_host_device_config_t dc = {.callback = iface_cb, .callback_arg = NULL};
    if (hid_host_device_open(h, &dc) != ESP_OK) {
        ESP_LOGW(TAG, "open addr %u iface %u failed", p.addr, p.iface_num);
        return;
    }
    hid_desc_t *desc = heap_caps_calloc(1, sizeof(hid_desc_t), MALLOC_CAP_SPIRAM);
    if (!desc) {
        hid_host_device_close(h);
        return;
    }
    hid_host_dev_info_t info = {0};
    hid_host_get_device_info(h, &info);
    size_t dlen = 0;
    const uint8_t *rd = hid_host_get_report_descriptor(h, &dlen);
    bool ok = rd && dlen && hid_parse(rd, dlen, desc);
    bool boot = false;
    if (!ok && (p.proto == HID_PROTOCOL_KEYBOARD || p.proto == HID_PROTOCOL_MOUSE)) {
        const uint8_t *bd = p.proto == HID_PROTOCOL_KEYBOARD ? BOOT_KBD : BOOT_MOUSE;
        size_t bl = p.proto == HID_PROTOCOL_KEYBOARD ? sizeof(BOOT_KBD) : sizeof(BOOT_MOUSE);
        ok = hid_parse(bd, bl, desc);
        boot = true;
    }
    if (p.sub_class == BOOT_SUBCLASS) {
        hid_class_request_set_protocol(h, boot ? HID_REPORT_PROTOCOL_BOOT : HID_REPORT_PROTOCOL_REPORT);
    }
    if (ok && (desc->apps & (HID_APP_KEYBOARD | HID_APP_CONSUMER))) {
        hid_class_request_set_idle(h, 0, 0);
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    iface_t *f = NULL;
    for (int i = 0; i < IFACES && !f; i++) {
        if (!s_if[i].used) {
            f = &s_if[i];
        }
    }
    if (!f) {
        xSemaphoreGive(s_lock);
        free(desc);
        hid_host_device_close(h);
        ESP_LOGW(TAG, "HID interface table full");
        return;
    }
    memset(f, 0, sizeof(*f));
    f->h = h;
    f->addr = p.addr;
    f->desc = ok ? desc : NULL;
    f->st.hat = 8;
    f->map = map_for(info.VID, info.PID);
    f->rumble_kind = rumble_for(info.VID, info.PID);
    f->used = true;
    uint32_t caps = ok ? caps_of(desc, info.VID, info.PID) : 0;
    uint8_t apps = ok ? desc->apps : 0;
    uint16_t nfields = ok ? desc->n : 0;
    xSemaphoreGive(s_lock);
    if (!ok) {
        free(desc);
    }
    ESP_LOGI(TAG, "addr %u iface %u %04x:%04x proto %u desc %u B apps 0x%02x fields %u%s", p.addr, p.iface_num,
             info.VID, info.PID, p.proto, (unsigned)dlen, apps, nfields, boot ? " (boot)" : "");
    if (hid_host_device_start(h) != ESP_OK) {
        ESP_LOGW(TAG, "start failed");
        xSemaphoreTake(s_lock, portMAX_DELAY);
        hid_desc_t *old_desc = f->desc;
        f->desc = NULL;
        f->used = false;
        xSemaphoreGive(s_lock);
        free(old_desc);
        hid_host_device_close(h);
        usbh_dev_update(p.addr, 0, PDS_ERROR, PDR_DRIVER);
        return;
    }
    if (caps) {
        usbh_dev_update(p.addr, caps, PDS_READY, PDR_NONE);
    } else {
        usbh_lock();
        app_dev_t *d = usbh_dev(p.addr);
        bool nothing = d && !(d->caps & ~(uint32_t)(PCAP_KEYS | PCAP_POINTER)) && d->status == PDS_STARTING;
        usbh_unlock();
        if (nothing) {
            usbh_dev_update(p.addr, 0, PDS_UNSUPPORTED, PDR_CLASS);
        }
    }
}

static void on_gone(hid_host_device_handle_t h)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    iface_t *f = find(h);
    hid_desc_t *desc = NULL;
    if (f) {
        f->used = false;
        desc = f->desc;
        f->desc = NULL;
    }
    xSemaphoreGive(s_lock);
    free(desc);
    hid_host_device_close(h);
}

static void send_rumble(hid_host_device_handle_t h, pad_rumble_t kind, uint8_t strength)
{
    uint8_t buf[48] = {0};
    if (kind == PAD_RUMBLE_DS4) {
        buf[0] = 0x05;
        buf[1] = 0x01;
        buf[4] = strength;
        buf[5] = strength;
        hid_class_request_set_report(h, REPORT_TYPE_OUTPUT, 0x05, buf, 32);
    } else if (kind == PAD_RUMBLE_DS5) {
        buf[0] = 0x02;
        buf[1] = 0x03;
        buf[3] = strength;
        buf[4] = strength;
        hid_class_request_set_report(h, REPORT_TYPE_OUTPUT, 0x02, buf, 48);
    }
}

static void hid_task(void *arg)
{
    (void)arg;
    for (;;) {
        ev_t ev;
        bool got = xQueueReceive(s_q, &ev, pdMS_TO_TICKS(30));
        if (got) {
            switch (ev.type) {
            case EV_CONNECT:
                on_connect(ev.h);
                break;
            case EV_GONE:
                on_gone(ev.h);
                break;
            case EV_LEDS: {
                uint8_t buf[16], rep_id = 0;
                hid_host_device_handle_t h = NULL;
                size_t n = 0;
                xSemaphoreTake(s_lock, portMAX_DELAY);
                iface_t *f = find(ev.h);
                if (f && !f->gone && f->desc) {
                    n = hid_led_report(f->desc, ev.value, buf, sizeof(buf));
                    if (n) {
                        f->leds = ev.value;
                        f->caps_lock = (ev.value & 2) != 0;
                        h = f->h;
                        rep_id = f->desc->led_report_id;
                    }
                }
                xSemaphoreGive(s_lock);
                if (n && h) {
                    hid_class_request_set_report(h, REPORT_TYPE_OUTPUT, rep_id, buf, n);
                }
                break;
            }
            case EV_RUMBLE: {
                hid_host_device_handle_t targets[IFACES];
                pad_rumble_t kinds[IFACES];
                int ntargets = 0;
                int64_t until = esp_timer_get_time() + (int64_t)ev.ms * 1000;
                xSemaphoreTake(s_lock, portMAX_DELAY);
                for (int i = 0; i < IFACES; i++) {
                    iface_t *f = &s_if[i];
                    if (f->used && !f->gone && f->addr == ev.addr && f->rumble_kind) {
                        f->rumble = ev.value;
                        f->rumble_until = until;
                        targets[ntargets] = f->h;
                        kinds[ntargets] = f->rumble_kind;
                        ntargets++;
                    }
                }
                xSemaphoreGive(s_lock);
                for (int i = 0; i < ntargets; i++) {
                    send_rumble(targets[i], kinds[i], ev.value);
                }
                break;
            }
            }
        }
        int64_t now = esp_timer_get_time();
        hid_host_device_handle_t stop_h[IFACES], gone_h[IFACES];
        pad_rumble_t stop_k[IFACES];
        int nstop = 0, ngone = 0;
        xSemaphoreTake(s_lock, portMAX_DELAY);
        for (int i = 0; i < IFACES; i++) {
            iface_t *f = &s_if[i];
            if (f->used && f->gone) {
                gone_h[ngone++] = f->h;
            } else if (f->used && f->rumble && now >= f->rumble_until) {
                f->rumble = 0;
                stop_h[nstop] = f->h;
                stop_k[nstop] = f->rumble_kind;
                nstop++;
            }
        }
        xSemaphoreGive(s_lock);
        for (int i = 0; i < ngone; i++) {
            on_gone(gone_h[i]);
        }
        for (int i = 0; i < nstop; i++) {
            send_rumble(stop_h[i], stop_k[i], 0);
        }
    }
}

static void driver_task(void *arg)
{
    while (hid_host_handle_events(portMAX_DELAY) == ESP_OK) {
    }
    vTaskDeleteWithCaps(NULL);
}

esp_err_t usbh_hid_start(void)
{
    s_lock = xSemaphoreCreateMutex();
    s_q = xQueueCreate(32, sizeof(ev_t));
    if (!s_lock || !s_q || !usbh_task(hid_task, "usbh_hid", 4096, NULL, USBH_PRIO_CLASS, NULL)) {
        return ESP_ERR_NO_MEM;
    }
    const hid_host_driver_config_t cfg = {
        .create_background_task = false,
        .callback = driver_cb,
        .callback_arg = NULL,
    };
    esp_err_t err = hid_host_install(&cfg);
    if (err == ESP_OK && !usbh_task(driver_task, "hid_drv", 4096, NULL, USBH_PRIO_CLASS, NULL)) {
        err = ESP_ERR_NO_MEM;
    }
    return err;
}

bool usbh_hid_rumble(uint8_t addr, uint8_t strength, uint16_t ms)
{
    if (!s_lock || !s_q) {
        return false;
    }
    bool any = false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    for (int i = 0; i < IFACES; i++) {
        if (s_if[i].used && !s_if[i].gone && s_if[i].addr == addr && s_if[i].rumble_kind) {
            any = true;
        }
    }
    xSemaphoreGive(s_lock);
    if (any && uxQueueSpacesAvailable(s_q) > 8) {
        ev_t ev = {.type = EV_RUMBLE, .addr = addr, .value = strength, .ms = ms};
        return xQueueSend(s_q, &ev, 0) == pdTRUE;
    }
    return false;
}

void usbh_hid_leds(uint8_t addr, uint8_t leds)
{
    if (!s_lock || !s_q) {
        return;
    }
    hid_host_device_handle_t targets[IFACES];
    int ntargets = 0;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    for (int i = 0; i < IFACES; i++) {
        iface_t *f = &s_if[i];
        if (f->used && !f->gone && f->addr == addr && f->desc && f->desc->leds) {
            f->caps_lock = (leds & 2) != 0;
            targets[ntargets++] = f->h;
        }
    }
    xSemaphoreGive(s_lock);
    for (int i = 0; i < ntargets; i++) {
        if (uxQueueSpacesAvailable(s_q) > 8) {
            ev_t ev = {.type = EV_LEDS, .h = targets[i], .value = leds};
            xQueueSend(s_q, &ev, 0);
        }
    }
}
