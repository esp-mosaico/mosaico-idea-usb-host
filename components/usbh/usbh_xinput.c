// SPDX-License-Identifier: Apache-2.0
// Xbox pads are vendor-class, not HID: Xbox 360 wired (XInput, FF/5D/01) and
// Xbox One (GIP, FF/47/D0, needs a power-on packet). Transfers complete in
// the monitor client's task.
#include <stdlib.h>
#include <string.h>

#include "esp_log.h"
#include "esp_timer.h"
#include "usbh_priv.h"

static const char *TAG = "usbh_xpad";

#define PADS 2
#define PKT 64

typedef struct {
    bool used, gip, gone;
    usb_host_client_handle_t client;
    usb_device_handle_t dev;
    uint8_t addr, iface, ep_in, ep_out;
    uint16_t mps_in;
    usb_transfer_t *in, *out;
    volatile bool in_busy, out_busy;
    uint8_t seq;
    uint8_t want, sent; /* rumble strength */
    int64_t until;
    bool ack_pending;
    uint8_t ack_seq;
    app_input_t prev;
    bool prev_sent;
} xpad_t;

static xpad_t s_x[PADS];
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;

static xpad_t *find(uint8_t addr)
{
    for (int i = 0; i < PADS; i++) {
        if (s_x[i].used && s_x[i].addr == addr) {
            return &s_x[i];
        }
    }
    return NULL;
}

static int8_t s16_to_8(const uint8_t *p, bool invert)
{
    int v = (int16_t)(p[0] | (p[1] << 8)) >> 8;
    if (invert) {
        v = -v - 1;
    }
    return (int8_t)(v < -127 ? -127 : v > 127 ? 127 : v);
}

static void emit(xpad_t *x, app_input_t *ev)
{
    const app_input_t *p = &x->prev;
    if (x->prev_sent && p->pad.buttons == ev->pad.buttons && p->pad.raw == ev->pad.raw &&
            abs(p->pad.lx - ev->pad.lx) <= 2 && abs(p->pad.ly - ev->pad.ly) <= 2 &&
            abs(p->pad.rx - ev->pad.rx) <= 2 && abs(p->pad.ry - ev->pad.ry) <= 2 &&
            abs(p->pad.lt - ev->pad.lt) <= 3 && abs(p->pad.rt - ev->pad.rt) <= 3) {
        return;
    }
    x->prev = *ev;
    x->prev_sent = true;
    usbh_emit(ev);
}

static void parse_360(xpad_t *x, const uint8_t *d, int n)
{
    if (n < 14 || d[0] != 0x00 || d[1] < 0x14) {
        return;
    }
    static const uint32_t map[16] = {PAD_UP, PAD_DOWN, PAD_LEFT, PAD_RIGHT, PAD_START, PAD_SELECT, PAD_L3, PAD_R3,
                                     PAD_L1, PAD_R1, PAD_HOME, 0, PAD_A, PAD_B, PAD_X, PAD_Y};
    uint16_t raw = (uint16_t)(d[2] | (d[3] << 8));
    app_input_t ev = {.kind = PI_PAD, .dev = x->addr};
    for (int i = 0; i < 16; i++) {
        if (raw & (1u << i)) {
            ev.pad.buttons |= map[i];
        }
    }
    ev.pad.lt = d[4];
    ev.pad.rt = d[5];
    ev.pad.lx = s16_to_8(&d[6], false);
    ev.pad.ly = s16_to_8(&d[8], true);
    ev.pad.rx = s16_to_8(&d[10], false);
    ev.pad.ry = s16_to_8(&d[12], true);
    ev.pad.buttons |= (ev.pad.lt > 160 ? PAD_L2 : 0) | (ev.pad.rt > 160 ? PAD_R2 : 0);
    ev.pad.raw = raw;
    ev.pad.raw_count = 16;
    emit(x, &ev);
}

static void parse_gip(xpad_t *x, const uint8_t *d, int n)
{
    if (n >= 5 && d[0] == 0x07) { /* guide button */
        app_input_t ev = x->prev;
        ev.kind = PI_PAD;
        ev.dev = x->addr;
        ev.pad.buttons = (ev.pad.buttons & ~PAD_HOME) | ((d[4] & 1) ? PAD_HOME : 0);
        if (d[1] == 0x30) {
            x->ack_pending = true;
            x->ack_seq = d[2];
        }
        emit(x, &ev);
        return;
    }
    if (n < 18 || d[0] != 0x20) {
        return;
    }
    static const uint32_t map[16] = {0, 0, PAD_START, PAD_SELECT, PAD_A, PAD_B, PAD_X, PAD_Y,
                                     PAD_UP, PAD_DOWN, PAD_LEFT, PAD_RIGHT, PAD_L1, PAD_R1, PAD_L3, PAD_R3};
    uint16_t raw = (uint16_t)(d[4] | (d[5] << 8));
    app_input_t ev = {.kind = PI_PAD, .dev = x->addr};
    for (int i = 0; i < 16; i++) {
        if (raw & (1u << i)) {
            ev.pad.buttons |= map[i];
        }
    }
    ev.pad.buttons |= x->prev.pad.buttons & PAD_HOME;
    int lt = d[6] | (d[7] << 8), rt = d[8] | (d[9] << 8);
    ev.pad.lt = (uint8_t)(lt > 1023 ? 255 : lt >> 2);
    ev.pad.rt = (uint8_t)(rt > 1023 ? 255 : rt >> 2);
    ev.pad.lx = s16_to_8(&d[10], false);
    ev.pad.ly = s16_to_8(&d[12], true);
    ev.pad.rx = s16_to_8(&d[14], false);
    ev.pad.ry = s16_to_8(&d[16], true);
    ev.pad.buttons |= (ev.pad.lt > 160 ? PAD_L2 : 0) | (ev.pad.rt > 160 ? PAD_R2 : 0);
    ev.pad.raw = raw >> 2;
    ev.pad.raw_count = 14;
    emit(x, &ev);
}

static void in_cb(usb_transfer_t *t)
{
    xpad_t *x = t->context;
    x->in_busy = false;
    if (t->status == USB_TRANSFER_STATUS_COMPLETED && !x->gone) {
        if (x->gip) {
            parse_gip(x, t->data_buffer, t->actual_num_bytes);
        } else {
            parse_360(x, t->data_buffer, t->actual_num_bytes);
        }
    }
    if (!x->gone && t->status != USB_TRANSFER_STATUS_NO_DEVICE && t->status != USB_TRANSFER_STATUS_CANCELED) {
        t->num_bytes = x->mps_in;
        if (usb_host_transfer_submit(t) == ESP_OK) {
            x->in_busy = true;
        }
    }
}

static void out_cb(usb_transfer_t *t)
{
    xpad_t *x = t->context;
    x->out_busy = false;
}

static bool send(xpad_t *x, const uint8_t *data, int n)
{
    if (x->out_busy || x->gone || !x->out) {
        return false;
    }
    memcpy(x->out->data_buffer, data, n);
    x->out->num_bytes = n;
    if (usb_host_transfer_submit(x->out) != ESP_OK) {
        return false;
    }
    x->out_busy = true;
    return true;
}

bool usbh_xinput_attach(usb_host_client_handle_t client, usb_device_handle_t dev, uint8_t addr,
                        const usb_device_desc_t *dd, const usb_config_desc_t *cfg)
{
    (void)dd;
    const uint8_t *p = (const uint8_t *)cfg;
    int total = cfg->wTotalLength, off = 0;
    int iface = -1;
    bool gip = false, in_iface = false;
    uint8_t ep_in = 0, ep_out = 0;
    uint16_t mps_in = 0;
    while (off + 2 <= total) {
        uint8_t len = p[off], type = p[off + 1];
        if (len < 2 || off + len > total) {
            break;
        }
        if (type == USB_B_DESCRIPTOR_TYPE_INTERFACE && len >= 9) {
            if (iface >= 0 && in_iface) {
                break;
            }
            uint8_t sub = p[off + 6], proto = p[off + 7];
            in_iface = p[off + 3] == 0 && p[off + 5] == UC_VENDOR &&
                       ((sub == 0x5D && proto == 0x01) || (sub == 0x47 && proto == 0xD0));
            if (in_iface) {
                iface = p[off + 2];
                gip = sub == 0x47;
            }
        } else if (type == USB_B_DESCRIPTOR_TYPE_ENDPOINT && len >= 7 && in_iface && (p[off + 3] & 3) == 3) {
            if (p[off + 2] & 0x80) {
                ep_in = p[off + 2];
                mps_in = (uint16_t)((p[off + 4] | (p[off + 5] << 8)) & 0x7FF);
            } else {
                ep_out = p[off + 2];
            }
        }
        off += len;
    }
    if (iface < 0 || !ep_in) {
        return false;
    }
    xpad_t *x = NULL;
    for (int i = 0; i < PADS && !x; i++) {
        if (!s_x[i].used) {
            x = &s_x[i];
        }
    }
    if (!x) {
        return false;
    }
    if (usb_host_interface_claim(client, dev, (uint8_t)iface, 0) != ESP_OK) {
        ESP_LOGW(TAG, "claim iface %d failed", iface);
        return false;
    }
    memset(x, 0, sizeof(*x));
    x->client = client;
    x->dev = dev;
    x->addr = addr;
    x->iface = (uint8_t)iface;
    x->gip = gip;
    x->ep_in = ep_in;
    x->ep_out = ep_out;
    x->mps_in = mps_in ? mps_in : 32;
    if (x->mps_in > 512) {
        usb_host_interface_release(client, dev, (uint8_t)iface);
        return false;
    }
    size_t in_buf_size = x->mps_in > PKT ? x->mps_in : PKT;
    if (usb_host_transfer_alloc(in_buf_size, 0, &x->in) != ESP_OK ||
            (ep_out && usb_host_transfer_alloc(PKT, 0, &x->out) != ESP_OK)) {
        if (x->in) {
            usb_host_transfer_free(x->in);
        }
        usb_host_interface_release(client, dev, (uint8_t)iface);
        return false;
    }
    x->in->device_handle = dev;
    x->in->bEndpointAddress = ep_in;
    x->in->callback = in_cb;
    x->in->context = x;
    x->in->num_bytes = x->mps_in;
    if (x->out) {
        x->out->device_handle = dev;
        x->out->bEndpointAddress = ep_out;
        x->out->callback = out_cb;
        x->out->context = x;
    }
    portENTER_CRITICAL(&s_mux);
    x->used = true;
    portEXIT_CRITICAL(&s_mux);
    if (usb_host_transfer_submit(x->in) == ESP_OK) {
        x->in_busy = true;
    }
    if (gip) {
        const uint8_t power_on[] = {0x05, 0x20, x->seq++, 0x01, 0x00};
        send(x, power_on, sizeof(power_on));
    } else {
        const uint8_t led[] = {0x01, 0x03, 0x06};
        send(x, led, sizeof(led));
    }
    ESP_LOGI(TAG, "addr %u %s pad on iface %d", addr, gip ? "Xbox One" : "Xbox 360", iface);
    return true;
}

void usbh_xinput_detach(uint8_t addr)
{
    portENTER_CRITICAL(&s_mux);
    xpad_t *x = find(addr);
    if (x) {
        x->gone = true;
    }
    portEXIT_CRITICAL(&s_mux);
    if (!x) {
        return;
    }
    if (x->in_busy) {
        usb_host_endpoint_halt(x->dev, x->ep_in);
        usb_host_endpoint_flush(x->dev, x->ep_in);
    }
    if (x->out_busy) {
        usb_host_endpoint_halt(x->dev, x->ep_out);
        usb_host_endpoint_flush(x->dev, x->ep_out);
    }
}

bool usbh_xinput_finish(uint8_t addr)
{
    xpad_t *x = find(addr);
    if (!x) {
        return true;
    }
    /* an in-flight transfer can be neither freed nor have its interface released; reap_closing() asks again */
    if (x->in_busy || x->out_busy || usb_host_interface_release(x->client, x->dev, x->iface) != ESP_OK) {
        return false;
    }
    usb_host_transfer_free(x->in);
    usb_host_transfer_free(x->out);
    portENTER_CRITICAL(&s_mux);
    x->used = false;
    portEXIT_CRITICAL(&s_mux);
    return true;
}

bool usbh_xinput_rumble(uint8_t addr, uint8_t strength, uint16_t ms)
{
    portENTER_CRITICAL(&s_mux);
    xpad_t *x = find(addr);
    if (!x || x->gone || !x->out) {
        portEXIT_CRITICAL(&s_mux);
        return false;
    }
    x->want = strength;
    x->until = esp_timer_get_time() + (int64_t)ms * 1000;
    portEXIT_CRITICAL(&s_mux);
    return true;
}

void usbh_xinput_tick(void)
{
    int64_t now = esp_timer_get_time();
    for (int i = 0; i < PADS; i++) {
        xpad_t *x = &s_x[i];
        if (!x->used || x->gone || x->out_busy) {
            continue;
        }
        if (x->ack_pending) {
            const uint8_t ack[] = {0x01, 0x20, x->ack_seq, 0x09, 0x00, 0x07, 0x20, 0x02, 0, 0, 0, 0, 0};
            if (send(x, ack, sizeof(ack))) {
                x->ack_pending = false;
            }
            continue;
        }
        portENTER_CRITICAL(&s_mux);
        if (x->want && now >= x->until) {
            x->want = 0;
        }
        uint8_t want = x->want;
        portEXIT_CRITICAL(&s_mux);
        if (want == x->sent) {
            continue;
        }
        bool ok;
        if (x->gip) {
            uint8_t m = (uint8_t)(want * 100 / 255);
            const uint8_t pkt[] = {0x09, 0x00, x->seq, 0x09, 0x00, 0x0F, 0x00, 0x00, m, m, 0xFF, 0x00, 0xFF};
            ok = send(x, pkt, sizeof(pkt));
            if (ok) {
                x->seq++;
            }
        } else {
            const uint8_t pkt[] = {0x00, 0x08, 0x00, want, want, 0x00, 0x00, 0x00};
            ok = send(x, pkt, sizeof(pkt));
        }
        if (ok) {
            x->sent = want;
        }
    }
}
