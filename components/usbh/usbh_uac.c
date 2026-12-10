// SPDX-License-Identifier: Apache-2.0
// UAC 1.0 microphone and speaker. Each interface is opened when announced
// and stays open (idle) so its disconnect arrives; start/stop run the stream.
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "usb/uac_host.h"
#include "usbh_priv.h"

static const char *TAG = "usbh_uac";

#define ALTS 12
/* Multiple of lcm(4, 6, 8) = 24 so 16/24/32-bit mono/stereo frames align cleanly. */
#define MIC_BUF 16368
#define SPK_BUF (32 * 1024)
#define WIDE_BUF (8 * 1024) /* one engine frame of 24/32-bit samples, either way */
/* Endpoint dequeue and re-submit must preempt the priority-19 audio engine.
 * Its tuner can otherwise exhaust the 9 ms isochronous queue on this core. */
#define UAC_EVENT_PRIO 20

typedef struct {
    const char *name;
    SemaphoreHandle_t lock;
    uac_host_device_handle_t h;
    uint8_t addr, alts;
    uac_host_dev_alt_param_t alt[ALTS];
    bool started, needs_stop;
    uint32_t epoch;
    uint32_t rate;
    uint8_t ch;
    uint8_t sub;      /* bytes per sample on the wire: 2, or 3-4 converted through `wide` */
    uint8_t *wide;    /* allocated on the first wide format */
    uint8_t carry[8]; /* trailing partial wide-format frame between mic reads */
    uint8_t carry_len;
} side_t;

typedef enum { EV_RX, EV_TX, EV_GONE } ev_type_t;
typedef struct {
    ev_type_t type;
    uint8_t addr, iface;
    uac_host_device_handle_t h;
} ev_t;

static side_t s_mic = {.name = "mic"}, s_spk = {.name = "spk"};
static QueueHandle_t s_q;
static bool s_has_volume = true;

typedef struct {
    uac_host_device_handle_t h;
    uint8_t addr, tries;
    uint32_t epoch;
    bool suspended, recover, gone;
} pm_side_t;

/* Publish only copied fields under a short critical section. Taking a stream
 * mutex in audio_info() would stall its caller during control transfers/I/O. */
static struct {
    portMUX_TYPE mux;
    usbh_audio_info_t info;
    uint8_t mic_addr, spk_addr;
    pm_side_t mic_pm, spk_pm;
} s_status = {.mux = portMUX_INITIALIZER_UNLOCKED};

/* Caller holds this side's mutex. The other side publishes independently. */
static void publish_locked(const side_t *sd)
{
    portENTER_CRITICAL(&s_status.mux);
    pm_side_t *pm = sd == &s_mic ? &s_status.mic_pm : &s_status.spk_pm;
    if (pm->h != sd->h) {
        *pm = (pm_side_t){0};
    }
    if (pm->epoch != sd->epoch) {
        pm->recover = false;
    }
    pm->h = sd->h;
    pm->addr = sd->addr;
    pm->epoch = sd->epoch;
    if (sd == &s_mic) {
        s_status.info.mic = sd->h != NULL;
        s_status.info.mic_rate = sd->rate;
        s_status.info.mic_ch = sd->ch;
        s_status.mic_addr = sd->addr;
    } else {
        s_status.info.spk = sd->h != NULL;
        s_status.info.spk_rate = sd->rate;
        s_status.info.spk_ch = sd->ch;
        s_status.info.spk_volume = sd->h && s_has_volume;
        s_status.spk_addr = sd->addr;
    }
    s_status.info.addr = s_status.info.spk ? s_status.spk_addr
                                        : s_status.info.mic ? s_status.mic_addr : 0;
    portEXIT_CRITICAL(&s_status.mux);
}

/* A bus pause is transient. Returning INVALID_STATE to the PCM owner would
 * make it reopen and lose the user's existing format/stream intent. */
static bool bus_paused_locked(const side_t *sd)
{
    portENTER_CRITICAL(&s_status.mux);
    const pm_side_t *pm = sd == &s_mic ? &s_status.mic_pm : &s_status.spk_pm;
    const bool paused = pm->h == sd->h && (pm->suspended || pm->recover) && !pm->gone;
    portEXIT_CRITICAL(&s_status.mux);
    return paused;
}

void usbh_uac_bus_event(uint8_t addr, bool suspended)
{
    /* The monitor's client callback must never wait for PCM I/O or a control
     * transfer. The existing UAC worker polls this state even if its queue is
     * full, so a resume notification cannot be dropped. */
    portENTER_CRITICAL(&s_status.mux);
    pm_side_t *sides[] = {&s_status.mic_pm, &s_status.spk_pm};
    for (unsigned i = 0; i < sizeof(sides) / sizeof(sides[0]); i++) {
        pm_side_t *pm = sides[i];
        if (pm->h && pm->addr == addr && !pm->gone) {
            if (suspended) {
                pm->suspended = pm->recover = true;
                pm->tries = 0;
            } else {
                pm->suspended = false;
            }
        }
    }
    portEXIT_CRITICAL(&s_status.mux);
}

static void recover_side(side_t *sd)
{
    /* A PCM ring-buffer wait owns this mutex. Let it finish without holding
     * up the other direction or the class driver's USB event task. */
    if (!xSemaphoreTake(sd->lock, 0)) {
        return;
    }
    portENTER_CRITICAL(&s_status.mux);
    pm_side_t *pm = sd == &s_mic ? &s_status.mic_pm : &s_status.spk_pm;
    const uint32_t epoch = sd->epoch;
    const bool recover = pm->recover && !pm->suspended && !pm->gone &&
                         pm->h == sd->h && pm->epoch == epoch;
    if (recover) {
        pm->recover = false;
    }
    portEXIT_CRITICAL(&s_status.mux);
    if (recover && sd->h && sd->started) {
        /* The pinned driver leaves cancelled transfers in its active list.
         * start() alone returns success without submitting them. Suspend and
         * resume the same interface after bus recovery to rearm those URBs;
         * its selected alternate, rate and PCM format remain unchanged. */
        esp_err_t err = uac_host_device_suspend(sd->h);
        if (err == ESP_OK) {
            err = uac_host_device_resume(sd->h);
        }
        portENTER_CRITICAL(&s_status.mux);
        if (err != ESP_OK && pm->h == sd->h && pm->epoch == epoch && !pm->gone && ++pm->tries < 3) {
            pm->recover = true;
        }
        portEXIT_CRITICAL(&s_status.mux);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "%s bus resume: %s", sd->name, esp_err_to_name(err));
        } else {
            sd->carry_len = 0;
            ESP_LOGI(TAG, "%s resumed at %lu Hz x%u", sd->name, (unsigned long)sd->rate, sd->ch);
        }
    }
    xSemaphoreGive(sd->lock);
}

static void dev_cb(uac_host_device_handle_t h, const uac_host_device_event_t event, void *arg)
{
    (void)arg;
    if (event == UAC_HOST_DRIVER_EVENT_DISCONNECTED) {
        ev_t ev = {.type = EV_GONE, .h = h};
        if (xQueueSend(s_q, &ev, 0) != pdTRUE) {
            ESP_LOGW(TAG, "UAC queue full: dropped disconnect");
        }
    } else if (event == UAC_HOST_DEVICE_EVENT_TRANSFER_ERROR) {
        ESP_LOGW(TAG, "transfer error");
    }
}

static void driver_cb(uint8_t addr, uint8_t iface, const uac_host_driver_event_t event, void *arg)
{
    (void)arg;
    ev_t ev = {.type = event == UAC_HOST_DRIVER_EVENT_RX_CONNECTED ? EV_RX : EV_TX, .addr = addr, .iface = iface};
    if (xQueueSend(s_q, &ev, 0) != pdTRUE) {
        ESP_LOGW(TAG, "UAC queue full: dropped connect");
    }
}

static void log_formats(const side_t *sd)
{
    for (int i = 0; i < sd->alts; i++) {
        const uac_host_dev_alt_param_t *a = &sd->alt[i];
        char rates[64];
        int n = 0;
        if (a->sample_freq_type == 0) {
            n = snprintf(rates, sizeof(rates), "%lu-%lu", (unsigned long)a->sample_freq_lower,
                         (unsigned long)a->sample_freq_upper);
        }
        for (int j = 0; j < a->sample_freq_type && j < UAC_FREQ_NUM_MAX && n < (int)sizeof(rates); j++) {
            n += snprintf(rates + n, sizeof(rates) - n, "%s%lu", j ? "/" : "", (unsigned long)a->sample_freq[j]);
        }
        ESP_LOGI(TAG, "%s format %d: %u-bit x%u, %s Hz", sd->name, i + 1, a->bit_resolution, a->channels,
                 n ? rates : "?");
    }
}

static void open_side(side_t *sd, bool mic, uint8_t addr, uint8_t iface)
{
    const uac_host_device_config_t cfg = {
        .addr = addr,
        .iface_num = iface,
        .buffer_size = mic ? MIC_BUF : SPK_BUF,
        .buffer_threshold = mic ? MIC_BUF / 6 : SPK_BUF / 2,
        .callback = dev_cb,
        .callback_arg = NULL,
    };
    uac_host_device_handle_t h = NULL;
    esp_err_t err = uac_host_device_open(&cfg, &h);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "%s open: %s", mic ? "mic" : "spk", esp_err_to_name(err));
        usbh_dev_update(addr, 0, PDS_UNSUPPORTED, PDR_DRIVER);
        return;
    }
    uac_host_dev_info_t info;
    uac_host_dev_alt_param_t parsed[ALTS];
    uint8_t alts = 0;
    if (uac_host_get_device_info(h, &info) == ESP_OK) {
        for (uint8_t i = 0; i < info.iface_alt_num && alts < ALTS; i++) {
            uac_host_dev_alt_param_t alt = {0};
            if (uac_host_get_device_alt_param(h, i + 1, &alt) == ESP_OK && alt.format == UAC_TYPE_I_PCM) {
                parsed[alts++] = alt;
            }
        }
    }
    if (!alts) {
        uac_host_device_close(h);
        ESP_LOGW(TAG, "%s addr %u iface %u: no PCM format", mic ? "mic" : "spk", addr, iface);
        usbh_dev_update(addr, 0, PDS_UNSUPPORTED, PDR_DRIVER);
        return;
    }
    xSemaphoreTake(sd->lock, portMAX_DELAY);
    if (sd->h) {
        if (sd->started || sd->needs_stop) {
            uac_host_device_stop(sd->h);
        }
        uac_host_device_close(sd->h);
    }
    memcpy(sd->alt, parsed, sizeof(parsed[0]) * alts);
    sd->h = h;
    sd->epoch++;
    sd->addr = addr;
    sd->alts = alts;
    sd->started = false;
    sd->needs_stop = false;
    sd->rate = 0;
    sd->ch = sd->sub = sd->carry_len = 0;
    if (!mic) {
        s_has_volume = true; /* until this headset refuses a volume request */
    }
    publish_locked(sd);
    xSemaphoreGive(sd->lock);
    ESP_LOGI(TAG, "%s addr %u iface %u, %u formats", sd->name, addr, iface, alts);
    log_formats(sd);
    usbh_dev_update(addr, mic ? PCAP_MIC : (PCAP_SPK | PCAP_VOLUME), PDS_READY, PDR_NONE);
}

static void close_side(side_t *sd)
{
    xSemaphoreTake(sd->lock, portMAX_DELAY);
    if (sd->h) {
        if (sd->started || sd->needs_stop) {
            uac_host_device_stop(sd->h);
        }
        uac_host_device_close(sd->h);
    }
    sd->h = NULL;
    sd->epoch++;
    sd->started = false;
    sd->needs_stop = false;
    sd->rate = 0;
    sd->ch = sd->sub = sd->addr = sd->carry_len = 0;
    publish_locked(sd);
    xSemaphoreGive(sd->lock);
}

static void uac_task(void *arg)
{
    (void)arg;
    for (;;) {
        recover_side(&s_mic);
        recover_side(&s_spk);
        ev_t ev;
        if (!xQueueReceive(s_q, &ev, pdMS_TO_TICKS(100))) {
            continue;
        }
        if (ev.type == EV_RX) {
            open_side(&s_mic, true, ev.addr, ev.iface);
        } else if (ev.type == EV_TX) {
            open_side(&s_spk, false, ev.addr, ev.iface);
        } else {
            if (s_mic.h == ev.h) {
                close_side(&s_mic);
            }
            if (s_spk.h == ev.h) {
                close_side(&s_spk);
            }
            usbh_changed();
        }
    }
}

static void driver_task(void *arg)
{
    while (uac_host_handle_events(portMAX_DELAY) == ESP_OK) {
    }
    vTaskDeleteWithCaps(NULL);
}

esp_err_t usbh_uac_start(void)
{
    s_mic.lock = xSemaphoreCreateMutex();
    s_spk.lock = xSemaphoreCreateMutex();
    s_q = xQueueCreate(16, sizeof(ev_t));
    if (!s_mic.lock || !s_spk.lock || !s_q || !usbh_task(uac_task, "usbh_uac", 4096, NULL, USBH_PRIO_CLASS, NULL)) {
        return ESP_ERR_NO_MEM;
    }
    const uac_host_driver_config_t cfg = {
        .create_background_task = false,
        .callback = driver_cb,
        .callback_arg = NULL,
    };
    esp_err_t err = uac_host_install(&cfg);
    if (err == ESP_OK && !usbh_task(driver_task, "uac_drv", 4096, NULL, UAC_EVENT_PRIO, NULL)) {
        err = ESP_ERR_NO_MEM;
    }
    return err;
}

void usbh_uac_gone(uint8_t addr)
{
    portENTER_CRITICAL(&s_status.mux);
    pm_side_t *sides[] = {&s_status.mic_pm, &s_status.spk_pm};
    for (unsigned i = 0; i < sizeof(sides) / sizeof(sides[0]); i++) {
        if (sides[i]->h && sides[i]->addr == addr) {
            sides[i]->gone = true;
            sides[i]->recover = false;
        }
    }
    portEXIT_CRITICAL(&s_status.mux);
}

static bool alt_has(const uac_host_dev_alt_param_t *a, uint32_t rate)
{
    if (a->sample_freq_type == 0) {
        return rate >= a->sample_freq_lower && rate <= a->sample_freq_upper;
    }
    for (int i = 0; i < a->sample_freq_type && i < UAC_FREQ_NUM_MAX; i++) {
        if (a->sample_freq[i] == rate) {
            return true;
        }
    }
    return false;
}

static bool usable(const uac_host_dev_alt_param_t *a)
{
    return a->channels >= 1 && a->channels <= 2 && a->subframe_size >= 2 && a->subframe_size <= 4 &&
           a->bit_resolution >= 16 && a->bit_resolution <= a->subframe_size * 8;
}

/* Starts a format at the requested rate, then the common-rate preference list; 16-bit
 * before wider ones, which are converted. A format the device lists can still be
 * refused (packet size, bandwidth): try the next. */
static esp_err_t start_any(side_t *sd, uint32_t want)
{
    const uint32_t prefs[] = {want, 48000, 44100, 32000, 24000, 16000, 8000};
    esp_err_t err = ESP_ERR_NOT_SUPPORTED;
    for (size_t p = 0; p < sizeof(prefs) / sizeof(prefs[0]); p++) {
        if (p > 0 && prefs[p] == want) {
            continue;
        }
        for (int wide = 0; wide < 2; wide++) {
            for (int i = 0; i < sd->alts; i++) {
                const uac_host_dev_alt_param_t *a = &sd->alt[i];
                if (!usable(a) || (a->subframe_size > 2) != wide || !alt_has(a, prefs[p])) {
                    continue;
                }
                if (wide && !sd->wide && !(sd->wide = heap_caps_malloc(WIDE_BUF, MALLOC_CAP_SPIRAM))) {
                    err = ESP_ERR_NO_MEM;
                    continue;
                }
                const uac_host_stream_config_t sc = {
                    .channels = a->channels, .bit_resolution = a->bit_resolution, .sample_freq = prefs[p], .flags = 0};
                err = uac_host_device_start(sd->h, &sc);
                if (err == ESP_OK) {
                    sd->started = true;
                    sd->rate = prefs[p];
                    sd->ch = a->channels;
                    sd->sub = a->subframe_size;
                    ESP_LOGI(TAG, "%s streams %lu Hz %u-bit x%u", sd->name, (unsigned long)prefs[p],
                             a->bit_resolution, a->channels);
                    return ESP_OK;
                }
                ESP_LOGW(TAG, "%s %lu Hz %u-bit x%u refused: %s", sd->name, (unsigned long)prefs[p],
                         a->bit_resolution, a->channels, esp_err_to_name(err));
            }
        }
    }
    return err;
}

/* USB audio samples are left-justified in their subframe: 16 bits go in the top two bytes. */
static void widen(const int16_t *in, uint8_t *out, size_t n, uint8_t sub)
{
    for (size_t i = 0; i < n; i++, out += sub) {
        memset(out, 0, sub - 2);
        out[sub - 2] = (uint8_t)in[i];
        out[sub - 1] = (uint8_t)((uint16_t)in[i] >> 8);
    }
}

static void narrow(const uint8_t *in, int16_t *out, size_t n, uint8_t sub)
{
    for (size_t i = 0; i < n; i++, in += sub) {
        out[i] = (int16_t)(in[sub - 2] | in[sub - 1] << 8);
    }
}

static esp_err_t start_side(side_t *sd, uint32_t want, uint32_t *rate_out, uint8_t *ch_out)
{
    if (rate_out) {
        *rate_out = 0;
    }
    if (ch_out) {
        *ch_out = 0;
    }
    if (!sd->lock) {
        return ESP_ERR_INVALID_STATE;
    }
    xSemaphoreTake(sd->lock, portMAX_DELAY);
    if (bus_paused_locked(sd)) {
        xSemaphoreGive(sd->lock);
        return ESP_ERR_INVALID_STATE;
    }
    sd->epoch++;
    esp_err_t err = ESP_ERR_NOT_FOUND;
    sd->rate = 0;
    sd->ch = sd->sub = sd->carry_len = 0;
    if (sd->h) {
        if (sd->started || sd->needs_stop) {
            err = uac_host_device_stop(sd->h);
            sd->started = false;
            sd->needs_stop = err != ESP_OK;
            if (err == ESP_OK) {
                err = start_any(sd, want);
            }
        } else {
            err = start_any(sd, want);
        }
    }
    publish_locked(sd);
    if (rate_out) {
        *rate_out = sd->rate;
    }
    if (ch_out) {
        *ch_out = sd->ch;
    }
    xSemaphoreGive(sd->lock);
    return err;
}

static void stop_side(side_t *sd)
{
    if (!sd->lock) {
        return;
    }
    xSemaphoreTake(sd->lock, portMAX_DELAY);
    sd->epoch++;
    if (sd->h && (sd->started || sd->needs_stop)) {
        sd->needs_stop = uac_host_device_stop(sd->h) != ESP_OK;
    }
    sd->started = false;
    sd->rate = 0;
    sd->ch = sd->sub = sd->carry_len = 0;
    publish_locked(sd);
    xSemaphoreGive(sd->lock);
}

void usbh_audio_info(usbh_audio_info_t *out)
{
    portENTER_CRITICAL(&s_status.mux);
    *out = s_status.info;
    portEXIT_CRITICAL(&s_status.mux);
}

esp_err_t usbh_spk_open(uint32_t rate, uint32_t *rate_out, uint8_t *ch_out)
{
    return start_side(&s_spk, rate, rate_out, ch_out);
}

esp_err_t usbh_spk_write(const int16_t *pcm, size_t bytes, uint32_t timeout_ms)
{
    if (!pcm || !bytes || bytes > UINT32_MAX || bytes % sizeof(*pcm)) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!s_spk.lock) {
        return ESP_ERR_INVALID_STATE;
    }
    xSemaphoreTake(s_spk.lock, portMAX_DELAY);
    esp_err_t err = ESP_ERR_INVALID_STATE;
    if (s_spk.h && s_spk.started && bus_paused_locked(&s_spk)) {
        err = ESP_ERR_TIMEOUT;
    } else if (s_spk.h && s_spk.started && bytes % (sizeof(*pcm) * s_spk.ch)) {
        err = ESP_ERR_INVALID_ARG;
    } else if (s_spk.h && s_spk.started && s_spk.sub == 2) {
        err = uac_host_device_write(s_spk.h, (uint8_t *)pcm, (uint32_t)bytes, pdMS_TO_TICKS(timeout_ms));
    } else if (s_spk.h && s_spk.started) {
        const size_t per = WIDE_BUF / s_spk.sub, n = bytes / 2;
        err = ESP_OK;
        for (size_t i = 0; i < n && err == ESP_OK; i += per) {
            size_t k = n - i < per ? n - i : per;
            widen(pcm + i, s_spk.wide, k, s_spk.sub);
            err = uac_host_device_write(s_spk.h, s_spk.wide, (uint32_t)(k * s_spk.sub), pdMS_TO_TICKS(timeout_ms));
        }
    }
    xSemaphoreGive(s_spk.lock);
    return err;
}

void usbh_spk_volume(uint8_t vol, bool muted)
{
    if (!s_spk.lock) {
        return;
    }
    xSemaphoreTake(s_spk.lock, portMAX_DELAY);
    if (s_spk.h) {
        if (uac_host_device_set_volume(s_spk.h, vol) == ESP_ERR_NOT_SUPPORTED) {
            s_has_volume = false;
        }
        uac_host_device_set_mute(s_spk.h, muted);
    }
    publish_locked(&s_spk);
    xSemaphoreGive(s_spk.lock);
}

void usbh_spk_close(void)
{
    stop_side(&s_spk);
}

esp_err_t usbh_mic_open(uint32_t rate, uint32_t *rate_out, uint8_t *ch_out)
{
    return start_side(&s_mic, rate, rate_out, ch_out);
}

esp_err_t usbh_mic_read(int16_t *pcm, size_t cap, size_t *got, uint32_t timeout_ms)
{
    if (!got) {
        return ESP_ERR_INVALID_ARG;
    }
    *got = 0;
    if (!pcm || !cap || cap > UINT32_MAX || cap % sizeof(*pcm)) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!s_mic.lock) {
        return ESP_ERR_INVALID_STATE;
    }
    xSemaphoreTake(s_mic.lock, portMAX_DELAY);
    esp_err_t err = ESP_ERR_INVALID_STATE;
    if (s_mic.h && s_mic.started && bus_paused_locked(&s_mic)) {
        err = ESP_ERR_TIMEOUT;
    } else if (s_mic.h && s_mic.started && cap % (sizeof(*pcm) * s_mic.ch)) {
        err = ESP_ERR_INVALID_ARG;
    } else if (s_mic.h && s_mic.started && s_mic.sub == 2) {
        uint32_t n = 0;
        err = uac_host_device_read(s_mic.h, (uint8_t *)pcm, (uint32_t)cap, &n, pdMS_TO_TICKS(timeout_ms));
        *got = n;
    } else if (s_mic.h && s_mic.started) {
        /* Whole frames only; preserve any partial trailing wide-format frame
         * across reads so channel and sample alignment never drift. */
        const size_t frame_bytes = (size_t)s_mic.sub * s_mic.ch;
        const size_t max_bytes = (WIDE_BUF / frame_bytes) * frame_bytes;
        const size_t cap_bytes = (cap / (sizeof(*pcm) * s_mic.ch)) * frame_bytes;
        size_t budget = cap_bytes < max_bytes ? cap_bytes : max_bytes;
        if (s_mic.carry_len >= frame_bytes) {
            s_mic.carry_len = 0;
        }
        size_t req = budget > s_mic.carry_len ? budget - s_mic.carry_len : 0;
        if (s_mic.carry_len) {
            memcpy(s_mic.wide, s_mic.carry, s_mic.carry_len);
        }
        uint32_t n = 0;
        err = req ? uac_host_device_read(s_mic.h, s_mic.wide + s_mic.carry_len, (uint32_t)req, &n,
                                         pdMS_TO_TICKS(timeout_ms))
                  : ESP_OK;
        const size_t total = (size_t)s_mic.carry_len + n;
        const size_t frames = total / frame_bytes;
        const size_t used = frames * frame_bytes;
        const size_t rem = total - used;
        const size_t samples = frames * s_mic.ch;
        if (samples) {
            narrow(s_mic.wide, pcm, samples, s_mic.sub);
        }
        if (rem && rem < sizeof(s_mic.carry)) {
            memcpy(s_mic.carry, s_mic.wide + used, rem);
            s_mic.carry_len = (uint8_t)rem;
        } else {
            s_mic.carry_len = 0;
        }
        *got = samples * 2;
    }
    xSemaphoreGive(s_mic.lock);
    return err;
}

void usbh_mic_close(void)
{
    stop_side(&s_mic);
}
