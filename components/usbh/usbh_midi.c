// SPDX-License-Identifier: Apache-2.0
// USB-MIDI 1.0 input (Audio class, MIDIStreaming subclass): one bulk IN
// endpoint carrying 4-byte event packets.
#include <string.h>

#include "esp_log.h"
#include "usbh_priv.h"

static const char *TAG = "usbh_midi";

#define PORTS 2

typedef struct {
    bool used, gone;
    usb_host_client_handle_t client;
    usb_device_handle_t dev;
    uint8_t addr, iface, ep;
    uint16_t mps;
    usb_transfer_t *in;
    volatile bool busy;
} midi_t;

static midi_t s_m[PORTS];

static midi_t *find(uint8_t addr)
{
    for (int i = 0; i < PORTS; i++) {
        if (s_m[i].used && s_m[i].addr == addr) {
            return &s_m[i];
        }
    }
    return NULL;
}

static void in_cb(usb_transfer_t *t)
{
    midi_t *m = t->context;
    m->busy = false;
    if (t->status == USB_TRANSFER_STATUS_COMPLETED && !m->gone) {
        const uint8_t *d = t->data_buffer;
        for (int i = 0; i + 4 <= t->actual_num_bytes; i += 4) {
            uint8_t cin = d[i] & 0x0F;
            if (cin < 0x8 || cin > 0xE) {
                continue;
            }
            app_input_t ev = {.kind = PI_MIDI, .dev = m->addr};
            ev.midi.status = d[i + 1];
            ev.midi.d1 = d[i + 2] & 0x7F;
            ev.midi.d2 = d[i + 3] & 0x7F;
            usbh_emit(&ev);
        }
    }
    if (!m->gone && t->status != USB_TRANSFER_STATUS_NO_DEVICE && t->status != USB_TRANSFER_STATUS_CANCELED) {
        t->num_bytes = m->mps;
        if (usb_host_transfer_submit(t) == ESP_OK) {
            m->busy = true;
        }
    }
}

bool usbh_midi_attach(usb_host_client_handle_t client, usb_device_handle_t dev, uint8_t addr,
                      const usb_config_desc_t *cfg)
{
    const uint8_t *p = (const uint8_t *)cfg;
    int total = cfg->wTotalLength, off = 0;
    int iface = -1;
    bool in_iface = false;
    uint8_t ep = 0;
    uint16_t mps = 0;
    while (off + 2 <= total) {
        uint8_t len = p[off], type = p[off + 1];
        if (len < 2 || off + len > total) {
            break;
        }
        if (type == USB_B_DESCRIPTOR_TYPE_INTERFACE && len >= 9) {
            if (in_iface && ep) {
                break;
            }
            in_iface = p[off + 3] == 0 && p[off + 5] == UC_AUDIO && p[off + 6] == 0x03;
            if (in_iface) {
                iface = p[off + 2];
            }
        } else if (type == USB_B_DESCRIPTOR_TYPE_ENDPOINT && len >= 7 && in_iface && (p[off + 3] & 3) == 2 &&
                   (p[off + 2] & 0x80) && !ep) {
            ep = p[off + 2];
            mps = (uint16_t)((p[off + 4] | (p[off + 5] << 8)) & 0x7FF);
        }
        off += len;
    }
    if (iface < 0 || !ep || !mps) {
        return false;
    }
    midi_t *m = NULL;
    for (int i = 0; i < PORTS && !m; i++) {
        if (!s_m[i].used) {
            m = &s_m[i];
        }
    }
    if (!m || usb_host_interface_claim(client, dev, (uint8_t)iface, 0) != ESP_OK) {
        return false;
    }
    memset(m, 0, sizeof(*m));
    if (usb_host_transfer_alloc(mps, 0, &m->in) != ESP_OK) {
        usb_host_interface_release(client, dev, (uint8_t)iface);
        return false;
    }
    m->client = client;
    m->dev = dev;
    m->addr = addr;
    m->iface = (uint8_t)iface;
    m->ep = ep;
    m->mps = mps;
    m->in->device_handle = dev;
    m->in->bEndpointAddress = ep;
    m->in->callback = in_cb;
    m->in->context = m;
    m->in->num_bytes = mps;
    m->used = true;
    if (usb_host_transfer_submit(m->in) == ESP_OK) {
        m->busy = true;
    }
    ESP_LOGI(TAG, "addr %u MIDI on iface %d ep 0x%02x", addr, iface, ep);
    return true;
}

void usbh_midi_detach(uint8_t addr)
{
    midi_t *m = find(addr);
    if (!m) {
        return;
    }
    m->gone = true;
    if (m->busy) {
        usb_host_endpoint_halt(m->dev, m->ep);
        usb_host_endpoint_flush(m->dev, m->ep);
    }
}

bool usbh_midi_finish(uint8_t addr)
{
    midi_t *m = find(addr);
    if (!m) {
        return true;
    }
    /* an in-flight transfer can be neither freed nor have its interface released; reap_closing() asks again */
    if (m->busy || usb_host_interface_release(m->client, m->dev, m->iface) != ESP_OK) {
        return false;
    }
    usb_host_transfer_free(m->in);
    m->used = false;
    return true;
}
