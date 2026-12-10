// SPDX-License-Identifier: Apache-2.0
// Host library owner, device table and bus speed policy.
//
// The S31 host controller has no split transactions, so Full/Low-Speed
// devices behind a High-Speed hub cannot work. When a High-Speed hub appears
// on the root port USB Host powers the port off, sets the core's FS/LS-only bit
// and powers it back on: the hub then runs at Full Speed and every device
// behind it works. When the root device leaves, the host library's port
// recovery soft-resets the core, which clears the bit again.
#include <string.h>

#include "esp_check.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "hal/usb_dwc_ll.h"
#include "usbh_priv.h"

static const char *TAG = "usbh";

#define POWER_BUDGET_MA 500

typedef struct {
    bool used;
    app_dev_t d;
    usb_device_handle_t h;
    uint32_t seq;
    bool root;
    bool closing; /* gone, handle still open until vendor drivers finish */
    uint8_t hid_role; /* PCAP_KEYS / PCAP_POINTER from the first boot interface */
    uint8_t config_reason; /* descriptor-known limitation, even when another function is ready */
    uint32_t base_caps;
} slot_t;

typedef enum { POL_HS, POL_OFF, POL_FS } policy_t;

static struct {
    SemaphoreHandle_t lock;
    usbh_config_t cfg;
    usb_host_client_handle_t client;
    slot_t dev[APP_DEVS];
    uint32_t seq;
    uint16_t gen;
    bool installed;
    esp_err_t install_err;
    policy_t pol;
    int64_t pol_t0, zero_at, unseen_hs_since, fs_since;
    uint8_t fs_tries;
    bool fs_failed, fs_seen_dev;
} s;

void usbh_lock(void)
{
    xSemaphoreTake(s.lock, portMAX_DELAY);
}

void usbh_unlock(void)
{
    xSemaphoreGive(s.lock);
}

void usbh_changed(void)
{
    usbh_lock();
    s.gen++;
    usbh_unlock();
}

void usbh_emit(const app_input_t *ev)
{
    if (s.cfg.on_input) {
        s.cfg.on_input(ev, s.cfg.ctx);
    }
}

static slot_t *slot_of(uint8_t addr)
{
    for (int i = 0; i < APP_DEVS; i++) {
        if (s.dev[i].used && !s.dev[i].closing && s.dev[i].d.addr == addr) {
            return &s.dev[i];
        }
    }
    return NULL;
}

app_dev_t *usbh_dev(uint8_t addr)
{
    slot_t *sl = slot_of(addr);
    return sl ? &sl->d : NULL;
}

static app_kind_t kind_of(const slot_t *sl)
{
    uint32_t c = sl->d.caps;
    if (c & PCAP_CAM) {
        return PK_CAMERA;
    }
    if (c & (PCAP_MIC | PCAP_SPK)) {
        return PK_AUDIO;
    }
    if (c & PCAP_DRIVE) {
        return PK_DRIVE;
    }
    if (c & PCAP_MIDI) {
        return PK_MIDI;
    }
    if (c & PCAP_PAD) {
        return PK_GAMEPAD;
    }
    if (sl->hid_role == PCAP_KEYS) {
        return PK_KEYBOARD;
    }
    if (sl->hid_role == PCAP_POINTER) {
        return PK_MOUSE;
    }
    if (c & PCAP_KEYS) {
        return PK_KEYBOARD;
    }
    if (c & PCAP_POINTER) {
        return PK_MOUSE;
    }
    if (c & PCAP_HUB) {
        return PK_HUB;
    }
    return PK_OTHER;
}

void usbh_dev_update(uint8_t addr, uint32_t caps, app_dev_status_t status, app_dev_reason_t reason)
{
    usbh_lock();
    slot_t *sl = slot_of(addr);
    if (sl) {
        sl->d.caps |= caps;
        sl->d.kind = kind_of(sl);
        /* A composite can run HID/UVC while another function is unsupported.
         * Never downgrade an already-ready composite device to unsupported. */
        if (sl->d.status == PDS_READY && status == PDS_UNSUPPORTED && sl->config_reason != PDR_UAC2) {
            status = PDS_READY;
        }
        if (!(sl->config_reason == PDR_UAC2 && reason == PDR_UAC2 && status == PDS_UNSUPPORTED &&
              sl->d.status == PDS_READY)) {
            sl->d.status = status;
        }
        if (reason != PDR_NONE || status == PDS_READY) {
            sl->d.reason = reason != PDR_NONE ? reason : sl->config_reason;
        }
        s.gen++;
    }
    usbh_unlock();
}

void usbh_utf16(const uint16_t *w, int n, char *out, size_t cap)
{
    if (!cap) {
        return;
    }
    size_t o = 0;
    for (int i = 0; i < n && o + 1 < cap; i++) {
        uint32_t c = w[i];
        if (c >= 0xD800 && c < 0xE000) {
            continue;
        }
        if (c < 0x80) {
            if (c < 0x20) {
                continue;
            }
            out[o++] = (char)c;
        } else if (c < 0x800) {
            if (o + 2 >= cap) {
                break;
            }
            out[o++] = (char)(0xC0 | (c >> 6));
            out[o++] = (char)(0x80 | (c & 0x3F));
        } else {
            if (o + 3 >= cap) {
                break;
            }
            out[o++] = (char)(0xE0 | (c >> 12));
            out[o++] = (char)(0x80 | ((c >> 6) & 0x3F));
            out[o++] = (char)(0x80 | (c & 0x3F));
        }
    }
    while (o > 0 && out[o - 1] == ' ') {
        o--;
    }
    out[o] = 0;
}

static void str_desc(const usb_str_desc_t *sd, char *out, size_t cap)
{
    out[0] = 0;
    if (sd && sd->bLength >= 2) {
        uint16_t w[64];
        int n = (sd->bLength - 2) / 2;
        n = n > 64 ? 64 : n;
        memcpy(w, (const uint8_t *)sd + 2, (size_t)n * 2);
        usbh_utf16(w, n, out, cap);
    }
}

static void add_class(app_dev_t *d, uint8_t cls)
{
    for (int i = 0; i < d->n_classes; i++) {
        if (d->classes[i] == cls) {
            return;
        }
    }
    if (d->n_classes < (int)sizeof(d->classes)) {
        d->classes[d->n_classes++] = cls;
    }
}

/* Walks the configuration: classes, base capabilities and blockers. */
static void scan_config(slot_t *sl, const usb_config_desc_t *cfg)
{
    const uint8_t *p = (const uint8_t *)cfg;
    int total = cfg->wTotalLength;
    int off = 0;
    uint8_t cls = 0, sub = 0, proto = 0, alt = 0;
    int first_hid = 255;
    bool uac2 = false, any = false;
    while (off + 2 <= total) {
        uint8_t len = p[off], type = p[off + 1];
        if (len < 2 || off + len > total) {
            break;
        }
        if (type == USB_B_DESCRIPTOR_TYPE_INTERFACE && len >= 9) {
            uint8_t num = p[off + 2];
            alt = p[off + 3];
            cls = p[off + 5];
            sub = p[off + 6];
            proto = p[off + 7];
            if (alt == 0) {
                add_class(&sl->d, cls);
            }
            switch (cls) {
            case UC_HID:
                if (alt == 0 && proto && num < first_hid) {
                    first_hid = num;
                    sl->hid_role = proto == 1 ? PCAP_KEYS : proto == 2 ? PCAP_POINTER : 0;
                }
                sl->base_caps |= proto == 1 ? PCAP_KEYS : proto == 2 ? PCAP_POINTER : 0;
                any = true;
                break;
            case UC_VIDEO:
                if (sub == 2) {
                    sl->base_caps |= PCAP_CAM;
                }
                any = true;
                break;
            case UC_AUDIO:
                if (proto == 0x20) {
                    uac2 = true;
                }
                if (sub == 3) {
                    sl->base_caps |= PCAP_MIDI;
                }
                any = true;
                break;
            case UC_MSC:
                sl->base_caps |= PCAP_DRIVE;
                any = true;
                break;
            case UC_HUB:
                sl->base_caps |= PCAP_HUB;
                any = true;
                break;
            case UC_VENDOR:
                if ((sub == 0x5D && proto == 0x01) || (sub == 0x47 && proto == 0xD0)) {
                    sl->base_caps |= PCAP_PAD | PCAP_RUMBLE;
                    any = true;
                }
                break;
            }
        } else if (type == USB_B_DESCRIPTOR_TYPE_ENDPOINT && len >= 7 && cls == UC_AUDIO && sub == 2 && alt > 0 &&
                   (p[off + 3] & 0x03) == 0x01 && (p[off + 3] & 0x30) != 0x10) {
            sl->base_caps |= (p[off + 2] & 0x80) ? PCAP_MIC : PCAP_SPK;
        }
        off += len;
    }
    sl->d.caps = sl->base_caps;
    sl->config_reason = uac2 && (sl->base_caps & (PCAP_MIC | PCAP_SPK)) ? PDR_UAC2 : PDR_NONE;
    sl->d.reason = sl->config_reason;
    if (!any) {
        sl->d.status = PDS_UNSUPPORTED;
        sl->d.reason = PDR_CLASS;
    } else if (uac2 && (sl->base_caps & (PCAP_MIC | PCAP_SPK)) &&
               !(sl->base_caps & (PCAP_KEYS | PCAP_POINTER | PCAP_CAM | PCAP_DRIVE | PCAP_MIDI | PCAP_PAD))) {
        sl->d.status = PDS_UNSUPPORTED;
        sl->d.reason = PDR_UAC2;
    } else if (sl->base_caps & PCAP_HUB) {
        sl->d.status = PDS_READY;
    } else {
        sl->d.status = PDS_STARTING;
    }
}

static void check_power(void)
{
    int total = 0;
    slot_t *last = NULL;
    for (int i = 0; i < APP_DEVS; i++) {
        if (s.dev[i].used && !s.dev[i].closing) {
            total += s.dev[i].d.ma;
            if (!last || s.dev[i].seq > last->seq) {
                last = &s.dev[i];
            }
        }
    }
    if (total > POWER_BUDGET_MA && last && last->d.reason == PDR_NONE) {
        last->d.reason = PDR_POWER;
    }
}

static void begin_fs_switch(void)
{
    if (s.fs_tries >= 2) {
        if (!s.fs_failed) {
            ESP_LOGW(TAG, "hub stays High-Speed; Full-Speed devices behind it will not work");
            s.fs_failed = true;
        }
        return;
    }
    s.fs_tries++;
    ESP_LOGI(TAG, "High-Speed hub on the root port: restarting the bus at Full Speed");
    usbh_lock();
    s.pol = POL_OFF;
    s.gen++;
    usbh_unlock();
    s.pol_t0 = esp_timer_get_time();
    s.zero_at = 0;
    s.unseen_hs_since = 0;
    esp_err_t err = usb_host_lib_set_root_port_power(false);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "root port power off: %s", esp_err_to_name(err));
        usbh_lock();
        s.pol = POL_HS;
        s.gen++;
        usbh_unlock();
    }
}

static void on_new(uint8_t addr)
{
    usb_device_handle_t h;
    if (usb_host_device_open(s.client, addr, &h) != ESP_OK) {
        ESP_LOGW(TAG, "open %u failed", addr);
        return;
    }
    usb_device_info_t info;
    const usb_device_desc_t *dd = NULL;
    const usb_config_desc_t *cfg = NULL;
    if (usb_host_device_info(h, &info) != ESP_OK || usb_host_get_device_descriptor(h, &dd) != ESP_OK ||
            usb_host_get_active_config_descriptor(h, &cfg) != ESP_OK) {
        usb_host_device_close(s.client, h);
        return;
    }
    usbh_lock();
    slot_t *sl = NULL;
    for (int i = 0; i < APP_DEVS && !sl; i++) {
        if (!s.dev[i].used) {
            sl = &s.dev[i];
        }
    }
    if (!sl) {
        usbh_unlock();
        ESP_LOGW(TAG, "device table full, ignoring %u", addr);
        usb_host_device_close(s.client, h);
        return;
    }
    memset(sl, 0, sizeof(*sl));
    sl->used = true;
    sl->h = h;
    sl->seq = ++s.seq;
    /* espressif/usb 1.6.0 hub.c sets parent.dev_hdl = NULL for all nodes and
     * distinguishes downstream hub ports solely by parent.port_num != 0. */
    sl->root = info.parent.port_num == 0;
    app_dev_t *d = &sl->d;
    d->addr = addr;
    d->speed = info.speed == USB_SPEED_HIGH ? PSP_HIGH : info.speed == USB_SPEED_FULL ? PSP_FULL : PSP_LOW;
    d->hub_port = info.parent.port_num;
    d->vid = dd->idVendor;
    d->pid = dd->idProduct;
    d->bcd_usb = dd->bcdUSB;
    d->ma = (uint16_t)(cfg->bMaxPower * 2);
    d->n_ifaces = cfg->bNumInterfaces;
    str_desc(info.str_desc_product, d->name, sizeof(d->name));
    str_desc(info.str_desc_manufacturer, d->maker, sizeof(d->maker));
    scan_config(sl, cfg);
    d->kind = kind_of(sl);
    check_power();
    bool hub_hs = sl->root && (sl->base_caps & PCAP_HUB) && d->speed == PSP_HIGH;
    uint32_t base_caps = sl->base_caps;
    s.gen++;
    usbh_unlock();

    ESP_LOGI(TAG, "dev %u %04x:%04x %s speed=%d kind=%d caps=0x%lx '%s' port=%u %umA", addr, d->vid, d->pid,
             sl->root ? "root" : "hub", d->speed, d->kind, (unsigned long)base_caps, d->name, d->hub_port, d->ma);

    bool xinput_ok = usbh_xinput_attach(s.client, h, addr, dd, cfg);
    if (xinput_ok) {
        usbh_dev_update(addr, PCAP_PAD | PCAP_RUMBLE, PDS_READY, PDR_NONE);
    }
    bool midi_ok = usbh_midi_attach(s.client, h, addr, cfg);
    if (midi_ok) {
        usbh_dev_update(addr, PCAP_MIDI, PDS_READY, PDR_NONE);
    }
    if (!xinput_ok && !midi_ok && (base_caps & (PCAP_PAD | PCAP_MIDI)) &&
        !(base_caps & ~(uint32_t)(PCAP_PAD | PCAP_RUMBLE | PCAP_MIDI))) {
        usbh_dev_update(addr, 0, PDS_UNSUPPORTED, PDR_DRIVER);
    }
    if (hub_hs && s.pol != POL_OFF) {
        begin_fs_switch();
    }
}

static void on_gone(usb_device_handle_t h)
{
    usbh_lock();
    slot_t *sl = NULL;
    bool already_closing = false;
    for (int i = 0; i < APP_DEVS; i++) {
        if (s.dev[i].used && s.dev[i].h == h) {
            if (s.dev[i].closing) {
                already_closing = true;
            } else {
                sl = &s.dev[i];
            }
        }
    }
    uint8_t addr = sl ? sl->d.addr : 0;
    bool root = sl && sl->root;
    if (sl) {
        sl->closing = true;
        s.gen++;
    }
    usbh_unlock();
    if (!sl) {
        if (!already_closing) {
            usb_host_device_close(s.client, h);
        }
        return;
    }
    usbh_xinput_detach(addr);
    usbh_midi_detach(addr);
    usbh_uvc_gone(addr);
    usbh_uac_gone(addr);
    usbh_msc_gone(addr);
    ESP_LOGI(TAG, "dev %u gone", addr);
    if (root && s.pol == POL_FS) {
        usbh_lock();
        s.pol = POL_HS;
        s.fs_tries = 0;
        s.fs_failed = false;
        s.gen++;
        usbh_unlock();
    }
}

static void client_cb(const usb_host_client_event_msg_t *msg, void *arg)
{
    (void)arg;
    if (msg->event == USB_HOST_CLIENT_EVENT_NEW_DEV) {
        on_new(msg->new_dev.address);
    } else if (msg->event == USB_HOST_CLIENT_EVENT_DEV_GONE) {
        on_gone(msg->dev_gone.dev_hdl);
    } else if (msg->event == USB_HOST_CLIENT_EVENT_DEV_SUSPENDED ||
               msg->event == USB_HOST_CLIENT_EVENT_DEV_RESUMED) {
        uint8_t addr = 0;
        /* Slot identity is written only by this monitor task. Reading its
         * stable handle/address here does not need the snapshot mutex. */
        for (int i = 0; i < APP_DEVS; i++) {
            if (s.dev[i].used && !s.dev[i].closing && s.dev[i].h == msg->dev_suspend_resume.dev_hdl) {
                addr = s.dev[i].d.addr;
                break;
            }
        }
        if (addr) {
            usbh_uac_bus_event(addr, msg->event == USB_HOST_CLIENT_EVENT_DEV_SUSPENDED);
        }
    }
}

static void reap_closing(void)
{
    for (int i = 0; i < APP_DEVS; i++) {
        slot_t *sl = &s.dev[i];
        if (!sl->used || !sl->closing) {
            continue;
        }
        /* IDF frees the device, and recovers its port, only once this close succeeds */
        if (usbh_xinput_finish(sl->d.addr) && usbh_midi_finish(sl->d.addr) &&
                usb_host_device_close(s.client, sl->h) == ESP_OK) {
            usbh_lock();
            sl->used = false;
            sl->closing = false;
            usbh_unlock();
        }
    }
}

static void policy_step(void)
{
    int64_t now = esp_timer_get_time();
    usb_host_lib_info_t li;
    if (usb_host_lib_info(&li) != ESP_OK) {
        return;
    }
    if (s.pol == POL_OFF) {
        if (li.num_devices == 0 && !s.zero_at) {
            s.zero_at = now;
        }
        /* Port recovery (a core soft reset that would clear the bit) runs right
         * after the last device is freed; give it time before setting the bit. */
        if ((s.zero_at && now - s.zero_at > 300000) || now - s.pol_t0 > 4000000) {
            usb_dwc_ll_hcfg_set_fsls_supp_only(USB_DWC_LL_GET_HW(0));
            esp_err_t err = usb_host_lib_set_root_port_power(true);
            ESP_LOGI(TAG, "root port back on at Full Speed: %s", esp_err_to_name(err));
            usbh_lock();
            if (err == ESP_OK) {
                s.pol = POL_FS;
                s.fs_since = now;
                s.fs_seen_dev = false;
            } else {
                USB_DWC_LL_GET_HW(0)->hcfg_reg.fslssupp = 0;
                s.pol = POL_HS;
            }
            s.gen++;
            usbh_unlock();
        }
        return;
    }
    if (s.pol == POL_FS) {
        if (li.num_devices > 0) {
            s.fs_seen_dev = true;
            if (usb_dwc_ll_hprt_get_speed(USB_DWC_LL_GET_HW(0)) == USB_DWC_SPEED_HIGH) {
                if (!s.unseen_hs_since) {
                    s.unseen_hs_since = now;
                } else if (now - s.unseen_hs_since > 400000 && s.fs_tries < 2) {
                    begin_fs_switch();
                }
            } else {
                s.unseen_hs_since = 0;
            }
        } else if (s.fs_seen_dev || now - s.fs_since > 2500000) {
            /* Hub unplugged (swallowed by ext_hub) or removed during POL_OFF: restore HS. */
            USB_DWC_LL_GET_HW(0)->hcfg_reg.fslssupp = 0;
            usbh_lock();
            s.pol = POL_HS;
            s.fs_tries = 0;
            s.fs_failed = false;
            s.fs_seen_dev = false;
            s.unseen_hs_since = 0;
            s.gen++;
            usbh_unlock();
        }
        return;
    }
    /* With CONFIG_USB_HOST_HUBS_SUPPORTED=y, espressif/usb's ext_hub swallows
     * external hubs before NEW_DEV reaches clients. Detect a root HS hub when
     * the host stack holds more enumerated devices than our client sees while
     * the root port is running at High Speed. */
    int client_devs = 0;
    bool any_closing = false;
    usbh_lock();
    for (int i = 0; i < APP_DEVS; i++) {
        if (s.dev[i].used) {
            if (s.dev[i].closing) {
                any_closing = true;
            } else {
                client_devs++;
            }
        }
    }
    usbh_unlock();
    if (!any_closing && client_devs < APP_DEVS && li.num_devices > client_devs &&
        usb_dwc_ll_hprt_get_speed(USB_DWC_LL_GET_HW(0)) == USB_DWC_SPEED_HIGH) {
        if (!s.unseen_hs_since) {
            s.unseen_hs_since = now;
        } else if (now - s.unseen_hs_since > 400000) {
            begin_fs_switch();
        }
    } else {
        s.unseen_hs_since = 0;
    }
}

static void lib_task(void *arg)
{
    SemaphoreHandle_t done = arg;
    const usb_host_config_t hc = {.intr_flags = ESP_INTR_FLAG_LEVEL1};
    esp_err_t err = usb_host_install(&hc);
    s.install_err = err;
    s.installed = err == ESP_OK;
    xSemaphoreGive(done);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "usb_host_install: %s", esp_err_to_name(err));
        vTaskDeleteWithCaps(NULL);
    }
    for (;;) {
        uint32_t flags = 0;
        usb_host_lib_handle_events(portMAX_DELAY, &flags);
    }
}

static void mon_task(void *arg)
{
    (void)arg;
    for (;;) {
        usb_host_client_handle_events(s.client, pdMS_TO_TICKS(20));
        reap_closing();
        policy_step();
        usbh_xinput_tick();
    }
}

esp_err_t usbh_start(const usbh_config_t *cfg)
{
    ESP_RETURN_ON_FALSE(cfg, ESP_ERR_INVALID_ARG, TAG, "config");
    ESP_RETURN_ON_FALSE(!s.lock, ESP_ERR_INVALID_STATE, TAG, "started");
    s.cfg = *cfg;
    s.lock = xSemaphoreCreateMutex();
    ESP_RETURN_ON_FALSE(s.lock, ESP_ERR_NO_MEM, TAG, "lock");
    /* Do not consume the caller's task notification: it may belong to another
     * service, or already be pending before USB installation has completed. */
    SemaphoreHandle_t done = xSemaphoreCreateBinary();
    if (!done || !usbh_task(lib_task, "usbh_lib", 4096, done, USBH_PRIO_LIB, NULL)) {
        if (done) {
            vSemaphoreDelete(done);
        }
        vSemaphoreDelete(s.lock);
        s.lock = NULL;
        return ESP_ERR_NO_MEM;
    }
    xSemaphoreTake(done, portMAX_DELAY);
    vSemaphoreDelete(done);
    if (!s.installed) {
        vSemaphoreDelete(s.lock);
        s.lock = NULL;
        return s.install_err;
    }
    const usb_host_client_config_t cc = {
        .is_synchronous = false,
        .max_num_event_msg = 8,
        .async = {.client_event_callback = client_cb, .callback_arg = NULL},
    };
    ESP_RETURN_ON_ERROR(usb_host_client_register(&cc, &s.client), TAG, "client");
    ESP_RETURN_ON_ERROR(usbh_hid_start(), TAG, "hid");
    ESP_RETURN_ON_ERROR(usbh_uvc_start(), TAG, "uvc");
    ESP_RETURN_ON_ERROR(usbh_uac_start(), TAG, "uac");
    ESP_RETURN_ON_ERROR(usbh_msc_start(), TAG, "msc");
    if (!usbh_task(mon_task, "usbh_mon", 6144, NULL, USBH_PRIO_MON, NULL)) {
        return ESP_ERR_NO_MEM;
    }
    ESP_LOGI(TAG, "USB host ready");
    return ESP_OK;
}

void usbh_snapshot(app_snapshot_t *out)
{
    if (!s.lock) {
        out->ndev = 0;
        out->bus = PB_OFF;
        out->dev_gen = 0;
        out->overcurrent = false;
        return;
    }
    usbh_lock();
    out->ndev = 0;
    uint32_t last = 0;
    for (int n = 0; n < APP_DEVS; n++) {
        slot_t *next = NULL;
        for (int i = 0; i < APP_DEVS; i++) {
            if (s.dev[i].used && !s.dev[i].closing && s.dev[i].seq > last && (!next || s.dev[i].seq < next->seq)) {
                next = &s.dev[i];
            }
        }
        if (!next) {
            break;
        }
        last = next->seq;
        out->dev[out->ndev++] = next->d;
    }
    app_bus_t bus = PB_IDLE;
    if (!s.installed) {
        bus = PB_OFF;
    } else if (s.pol == POL_OFF) {
        bus = PB_SWITCHING;
    } else if (s.pol == POL_FS) {
        bus = (out->ndev > 0 || s.fs_seen_dev) ? PB_FULL : PB_IDLE;
    } else {
        for (int i = 0; i < APP_DEVS; i++) {
            if (s.dev[i].used && !s.dev[i].closing && s.dev[i].root) {
                bus = s.dev[i].d.speed == PSP_HIGH ? PB_HIGH : PB_FULL;
            }
        }
        if (bus == PB_IDLE && out->ndev > 0) {
            bus = PB_FULL;
            for (int i = 0; i < out->ndev; i++) {
                if (out->dev[i].speed == PSP_HIGH) {
                    bus = PB_HIGH;
                    break;
                }
            }
        }
    }
    out->bus = bus;
    out->dev_gen = s.gen;
    out->overcurrent = false;
    usbh_unlock();
}

const char *usbh_bus_name(app_bus_t bus)
{
    static const char *const names[] = {"off", "idle", "high", "full", "switching"};
    return (unsigned)bus < sizeof(names) / sizeof(names[0]) ? names[bus] : "?";
}

bool usbh_rumble(uint8_t addr, uint8_t strength, uint16_t ms)
{
    return usbh_xinput_rumble(addr, strength, ms) || usbh_hid_rumble(addr, strength, ms);
}

void usbh_kbd_leds(uint8_t addr, uint8_t leds)
{
    usbh_hid_leds(addr, leds);
}
