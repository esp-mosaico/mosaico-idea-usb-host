// SPDX-License-Identifier: Apache-2.0
#include "app_audio.h"

#include <limits.h>
#include <errno.h>
#include <math.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "bsp/esp_mosaico.h"
#include "driver/i2s_std.h"
#include "esp_check.h"
#include "esp_codec_dev.h"
#include "esp_attr.h"
#include "esp_codec_dev_defaults.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/stream_buffer.h"
#include "freertos/task.h"
#include "app_audio_codec.h"
#include "app_store.h"
#include "usbh_audio.h"
#include "usbh_msc.h"

static const char *TAG = "app_audio";

#define RATE 48000
#define FRAME 480 /* 10 ms */
#define FRAME_US 10000
#define REC_RATE 16000
#define REC_DECIM (RATE / REC_RATE)
#define DMA_FRAMES 240
#define DMA_BUFS 6
#define MIC_GAIN_DB 24
#define VOICES 8
#define FIFO_N 8192
/* LittleFS can hold its lock for seconds (a lookahead scan reads every block in
 * use), and dropped audio is gone: the take waits here meanwhile. 16 s. */
#define REC_STREAM (512 * 1024)
#define PLAY_STREAM (256 * 1024)
#define IDLE_CLOSE_US (1500 * 1000)
#define REC_MIN_FREE_KB 512
#define TUNE_N 2048
#define TUNE_W 1024
#define TUNE_TAU_MIN 18  /* 890 Hz at 16 kHz */
#define TUNE_TAU_MAX 400 /* 40 Hz */
#define TUNE_SILENT_US (600 * 1000)
#define MONITOR_GAIN 2

/* ---- small DSP helpers --------------------------------------------------------- */
typedef struct {
    int16_t *d;
    int head, count;
} fifo_t;

static void fifo_put(fifo_t *f, const int16_t *in, int n)
{
    for (int i = 0; i < n; i++) {
        if (f->count == FIFO_N) {
            f->head = (f->head + 1) % FIFO_N; /* drop the oldest */
            f->count--;
        }
        f->d[(f->head + f->count) % FIFO_N] = in[i];
        f->count++;
    }
}

static int fifo_get(fifo_t *f, int16_t *out, int n)
{
    int k = n < f->count ? n : f->count;
    for (int i = 0; i < k; i++) {
        out[i] = f->d[(f->head + i) % FIFO_N];
    }
    f->head = (f->head + k) % FIFO_N;
    f->count -= k;
    return k;
}

static void fifo_drop(fifo_t *f, int n)
{
    int k = n < f->count ? n : f->count;
    f->head = (f->head + k) % FIFO_N;
    f->count -= k;
}

/* Linear resampler; pos is 16.16 into [prev, in...]. */
typedef struct {
    uint32_t step, pos;
    int16_t prev;
} rs_t;

static void rs_init(rs_t *r, uint32_t from, uint32_t to)
{
    r->step = (uint32_t)(((uint64_t)from << 16) / to);
    r->pos = 0;
    r->prev = 0;
}

static int rs_run(rs_t *r, const int16_t *in, int n, int16_t *out, int max)
{
    int w = 0;
    if (n <= 0) {
        return 0;
    }
    while (w < max && (int)(r->pos >> 16) + 1 <= n) {
        int i = (int)(r->pos >> 16);
        int a = i == 0 ? r->prev : in[i - 1], b = in[i];
        out[w++] = (int16_t)(a + (int)(((int64_t)(b - a) * (int32_t)(r->pos & 0xFFFF)) >> 16));
        r->pos += r->step;
    }
    uint32_t advance = (uint32_t)n << 16;
    r->pos = r->pos >= advance ? r->pos - advance : 0;
    r->prev = in[n - 1];
    return w;
}

static int16_t clip16(int32_t v)
{
    return (int16_t)(v > 32767 ? 32767 : v < -32768 ? -32768 : v);
}

/* ---- state ------------------------------------------------------------------------ */
typedef enum { V_OFF = 0, V_ATTACK, V_DECAY, V_SUSTAIN, V_RELEASE } vstage_t;

typedef struct {
    uint8_t note, stage;
    uint32_t phase, inc;
    float env, vel;
} voice_t;

typedef struct {
    uint8_t note, vel;
    bool on;
} note_ev_t;

static struct {
    SemaphoreHandle_t lock;
    SemaphoreHandle_t import_lock, import_done;
    TaskHandle_t task, io_task;
    QueueHandle_t notes;
    /* board codec */
    esp_codec_dev_handle_t codec;
    int64_t codec_retry_us;
    bool codec_muted;
    /* USB headset */
    bool spk_open, mic_open;
    uint32_t spk_rate, mic_rate;
    uint8_t spk_ch, mic_ch;
    rs_t rs_mic, rs_spk;
    fifo_t mic_fifo, play_fifo;
    int64_t idle_since;
    /* requests (under lock) */
    uint8_t volume;
    bool muted, vol_dirty, mute_dirty, tuner_reset, tone_pending;
    uint32_t tone_req_inc;
    float tone_req_vel;
    int32_t tone_req_left;
    uint8_t monitor_from;
    /* activity */
    bool recording, playing, monitoring, tuning;
    uint8_t source;
    uint32_t rec_samples, rec_lost; /* lost: bytes the stream had no room for */
    int64_t play_frames_out;
    uint32_t play_total_ms;
    char playing_name[APP_PATH_MAX];
    /* recorder file (io task) */
    StreamBufferHandle_t rec_sb, play_sb;
    FILE *rec_f;
    app_audio_encoder_t *rec_encoder;
    atomic_bool rec_close;
    char rec_path[APP_PATH_MAX];
    uint32_t rec_bytes, rec_pcm_samples;
    bool rec_failed;
    int rec_acc, rec_n;
    /* player: the io task owns the file; a new one is handed over in play_next */
    FILE *play_f, *play_next;
    app_audio_decoder_t *play_decoder;
    char play_next_name[APP_FILE_NAME];
    bool play_drive, play_next_drive; /* the file is on the USB drive */
    atomic_bool play_switch, play_flush, play_ready;
    atomic_uint play_gen, eof_gen, read_gen;
    uint32_t play_rate;
    uint8_t play_ch;
    rs_t rs_play;
    /* a refused stream: sound takes the board's path until a retry starts it */
    int64_t spk_retry_us, mic_retry_us;
    _Atomic esp_err_t spk_err, mic_err;
    /* synth */
    voice_t v[VOICES];
    atomic_uchar wave;
    voice_t tone;
    int32_t tone_left;
    /* meters */
    atomic_uchar level;
    uint8_t wave_ring[APP_WAVE];
    atomic_int wave_head;
    int wave_tick;
    /* tuner */
    float tune_buf[TUNE_N];
    int tune_new, tune_acc, tune_n;
    uint16_t tune_hz10;
    int8_t tune_cents;
    uint8_t tune_note, tune_octave;
    int64_t tune_heard;
    uint16_t snap_tune_hz10;
    int8_t snap_tune_cents;
    uint8_t snap_tune_note, snap_tune_octave;
    int16_t sine[256];
    /* diagnosis */
    atomic_uint loops;
    const char *_Atomic step;
} a;

#define AUDIO_IMPORT_REQUEST_MAX (16U + 480U)
#define AUDIO_IMPORT_TIMEOUT_US (30LL * 1000000)
typedef struct {
    atomic_bool pending, active;
    atomic_uint request_seq, done_seq;
    uint8_t request[AUDIO_IMPORT_REQUEST_MAX];
    size_t request_bytes;
    char response[256];
    int response_bytes;
    FILE *file;
    uint32_t token, total, offset, crc, expected_crc, format;
    int64_t touched;
    const char *state;
    char name[APP_FILE_NAME], temporary[APP_PATH_MAX], destination[APP_PATH_MAX];
} audio_import_t;
EXT_RAM_BSS_ATTR static audio_import_t s_import;

/* File work may outlive recording/playing and may retain local FILE pointers.
 * Count the entire IO/control operation, not just publication of its handle.
 * Only a fully idle engine can be reserved by the bounded read-only RPC. */
#define WAV_DIAG_LEASE UINT_MAX
static atomic_uint s_wav_io_users;

static void wav_io_enter(void)
{
    for (;;) {
        unsigned users = atomic_load_explicit(&s_wav_io_users, memory_order_acquire);
        if (users == WAV_DIAG_LEASE) {
            vTaskDelay(1);
            continue;
        }
        if (atomic_compare_exchange_weak_explicit(&s_wav_io_users, &users, users + 1,
                                                  memory_order_acq_rel, memory_order_acquire)) {
            return;
        }
    }
}

static void wav_io_leave(void)
{
    atomic_fetch_sub_explicit(&s_wav_io_users, 1, memory_order_release);
}

static void step(const char *s)
{
    atomic_store(&a.step, s);
}

/* ---- board codec (APLL provides an exact MCLK for 48 kHz I2S) ---------------------- */
static esp_codec_dev_handle_t new_codec(void)
{
    i2s_chan_handle_t tx = NULL, rx = NULL;
    bool tx_en = false, rx_en = false;
    const audio_codec_data_if_t *data_if = NULL;
    const audio_codec_ctrl_if_t *ctrl_if = NULL;
    const audio_codec_gpio_if_t *gpio_if = NULL;
    const audio_codec_if_t *codec_if = NULL;
    esp_codec_dev_handle_t codec = NULL;

    ESP_RETURN_ON_FALSE(bsp_power_set_vcc_3v3(true) == ESP_OK && bsp_power_set_codec_3v3(true) == ESP_OK &&
                            bsp_i2c_init() == ESP_OK,
                        NULL, TAG, "codec power or I2C");
    vTaskDelay(pdMS_TO_TICKS(10));
    i2s_chan_config_t chan = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    chan.auto_clear = true;
    chan.dma_desc_num = DMA_BUFS;
    chan.dma_frame_num = DMA_FRAMES;
    if (i2s_new_channel(&chan, &tx, &rx) != ESP_OK) {
        ESP_LOGE(TAG, "I2S channels");
        goto fail;
    }
    i2s_std_config_t std = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(RATE),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
            .mclk = BSP_AUDIO_I2S_MCLK,
            .bclk = BSP_AUDIO_I2S_SCLK,
            .ws = BSP_AUDIO_I2S_LRCLK,
            .dout = BSP_AUDIO_I2S_SDOUT,
            .din = BSP_AUDIO_I2S_DSIN,
        },
    };
    std.clk_cfg.clk_src = I2S_CLK_SRC_APLL;
    std.clk_cfg.mclk_multiple = I2S_MCLK_MULTIPLE_256;
    if (i2s_channel_init_std_mode(tx, &std) != ESP_OK || i2s_channel_init_std_mode(rx, &std) != ESP_OK) {
        ESP_LOGE(TAG, "I2S setup");
        goto fail;
    }
    if (i2s_channel_enable(tx) != ESP_OK) {
        ESP_LOGE(TAG, "I2S tx enable");
        goto fail;
    }
    tx_en = true;
    if (i2s_channel_enable(rx) != ESP_OK) {
        ESP_LOGE(TAG, "I2S rx enable");
        goto fail;
    }
    rx_en = true;
    audio_codec_i2s_cfg_t data_cfg = {.port = I2S_NUM_0, .rx_handle = rx, .tx_handle = tx, .clk_src = I2S_CLK_SRC_APLL};
    data_if = audio_codec_new_i2s_data(&data_cfg);
    audio_codec_i2c_cfg_t i2c_cfg = {.addr = BSP_AUDIO_CODEC_I2C_ADDR, .bus_handle = bsp_i2c_get_handle()};
    ctrl_if = audio_codec_new_i2c_ctrl(&i2c_cfg);
    gpio_if = audio_codec_new_gpio();
    if (!data_if || !ctrl_if || !gpio_if) {
        ESP_LOGE(TAG, "codec interfaces");
        goto fail;
    }
    es8311_codec_cfg_t es8311 = {
        .ctrl_if = ctrl_if,
        .gpio_if = gpio_if,
        .codec_mode = ESP_CODEC_DEV_WORK_MODE_BOTH,
        .pa_pin = BSP_AUDIO_PA_CTRL,
        .use_mclk = true,
        .hw_gain = {.pa_voltage = 5.0f, .codec_dac_voltage = 3.3f},
        .no_dac_ref = true,
    };
    codec_if = es8311_codec_new(&es8311);
    if (!codec_if) {
        ESP_LOGE(TAG, "ES8311");
        goto fail;
    }
    esp_codec_dev_cfg_t dev = {.dev_type = ESP_CODEC_DEV_TYPE_IN_OUT, .codec_if = codec_if, .data_if = data_if};
    codec = esp_codec_dev_new(&dev);
    esp_codec_dev_sample_info_t info = {.sample_rate = RATE, .channel = 2, .bits_per_sample = 16};
    if (!codec || esp_codec_dev_open(codec, &info) != ESP_CODEC_DEV_OK) {
        ESP_LOGE(TAG, "codec open");
        goto fail;
    }
    esp_codec_dev_set_in_gain(codec, MIC_GAIN_DB);
    return codec;

fail:
    if (codec) {
        esp_codec_dev_delete(codec);
    }
    if (codec_if) {
        audio_codec_delete_codec_if(codec_if);
    }
    if (gpio_if) {
        audio_codec_delete_gpio_if(gpio_if);
    }
    if (ctrl_if) {
        audio_codec_delete_ctrl_if(ctrl_if);
    }
    if (data_if) {
        audio_codec_delete_data_if(data_if);
    }
    if (rx_en) {
        i2s_channel_disable(rx);
    }
    if (tx_en) {
        i2s_channel_disable(tx);
    }
    if (rx) {
        i2s_del_channel(rx);
    }
    if (tx) {
        i2s_del_channel(tx);
    }
    return NULL;
}

static bool codec_ready(void)
{
    if (!a.codec && esp_timer_get_time() >= a.codec_retry_us) {
        a.codec = new_codec();
        if (a.codec) {
            esp_codec_dev_set_out_vol(a.codec, a.volume);
            a.codec_muted = false;
            a.codec_retry_us = 0;
        } else {
            a.codec_retry_us = esp_timer_get_time() + 2000000;
        }
    }
    return a.codec != NULL;
}

static void codec_mute(bool m)
{
    if (a.codec && a.codec_muted != m) {
        esp_codec_dev_set_out_mute(a.codec, m);
        a.codec_muted = m;
    }
}

/* ---- USB headset -------------------------------------------------------------------- */
/* A refused open is tried again after a while, not every frame; each new reason is logged once. */
static void usb_refused(const char *what, esp_err_t err, _Atomic esp_err_t *last, int64_t *retry_us)
{
    if (err != atomic_load(last)) {
        ESP_LOGW(TAG, "USB %s refused (%s): using the board's", what, esp_err_to_name(err));
        atomic_store(last, err);
    }
    *retry_us = esp_timer_get_time() + 2000000;
}

/* The headset went away: the next one starts with a clean slate. */
static void usb_forget(bool spk_present, bool mic_present)
{
    if (!spk_present) {
        a.spk_err = ESP_OK;
        a.spk_retry_us = 0;
    }
    if (!mic_present) {
        a.mic_err = ESP_OK;
        a.mic_retry_us = 0;
    }
}

/* The driver sends a 3 ms transfer only once a whole one is buffered: start
 * 20 ms ahead so each 10 ms frame arrives before its queue runs dry. */
static void usb_spk_prefill(void)
{
    EXT_RAM_BSS_ATTR static int16_t silence[RATE / 50 * 2];
    size_t bytes = (size_t)a.spk_rate / 50 * 2 * a.spk_ch;
    usbh_spk_write(silence, bytes < sizeof(silence) ? bytes : sizeof(silence), 20);
}

static bool usb_spk_ready(void)
{
    if (!a.spk_open) {
        usbh_audio_info_t i;
        usbh_audio_info(&i);
        if (!i.spk || esp_timer_get_time() < a.spk_retry_us) {
            return false;
        }
        esp_err_t err = usbh_spk_open(RATE, &a.spk_rate, &a.spk_ch);
        if (err != ESP_OK || !a.spk_rate || !a.spk_ch) {
            usb_refused("speaker", err != ESP_OK ? err : ESP_ERR_INVALID_SIZE, &a.spk_err, &a.spk_retry_us);
            return false;
        }
        a.spk_err = ESP_OK;
        a.spk_open = true;
        rs_init(&a.rs_spk, RATE, a.spk_rate);
        usbh_spk_volume(a.volume, a.muted);
        usb_spk_prefill();
        ESP_LOGI(TAG, "USB speaker %lu Hz x%u", (unsigned long)a.spk_rate, a.spk_ch);
    }
    return true;
}

static bool usb_mic_ready(void)
{
    if (!a.mic_open) {
        usbh_audio_info_t i;
        usbh_audio_info(&i);
        if (!i.mic || esp_timer_get_time() < a.mic_retry_us) {
            return false;
        }
        esp_err_t err = usbh_mic_open(RATE, &a.mic_rate, &a.mic_ch);
        if (err != ESP_OK || !a.mic_rate || !a.mic_ch) {
            usb_refused("microphone", err != ESP_OK ? err : ESP_ERR_INVALID_SIZE, &a.mic_err, &a.mic_retry_us);
            return false;
        }
        a.mic_err = ESP_OK;
        a.mic_open = true;
        rs_init(&a.rs_mic, a.mic_rate, RATE);
        a.mic_fifo.count = 0;
        ESP_LOGI(TAG, "USB mic %lu Hz x%u", (unsigned long)a.mic_rate, a.mic_ch);
    }
    return true;
}

static void usb_close(void)
{
    if (a.spk_open) {
        usbh_spk_close();
        a.spk_open = false;
    }
    if (a.mic_open) {
        usbh_mic_close();
        a.mic_open = false;
    }
}

/* ---- input --------------------------------------------------------------------------- */
/* Scratch arrays below are EXT_RAM_BSS_ATTR: the drivers copy them, none is a DMA target. */
static void read_board(int16_t *out)
{
    EXT_RAM_BSS_ATTR static int16_t st[FRAME * 2];
    if (!codec_ready() || esp_codec_dev_read(a.codec, st, sizeof(st)) != ESP_CODEC_DEV_OK) {
        memset(out, 0, FRAME * 2);
        return;
    }
    for (int i = 0; i < FRAME; i++) {
        out[i] = st[2 * i];
    }
}

#define MIC_READ_MAX 960 /* frames per read: mono[] holds one, raw[] its stereo form */

/* One read of up to `frames` mic frames into the FIFO at 48 kHz. Returns the
 * frames read, 0 when none came within wait_ms, -1 when the stream is gone.
 * The driver's read waits for the whole request, so ask only for what is needed. */
static int mic_pull(int frames, uint32_t wait_ms)
{
    EXT_RAM_BSS_ATTR static int16_t raw[MIC_READ_MAX * 2], mono[MIC_READ_MAX], up[FRAME * 4];
    /* rs_run must fit its output in up[] */
    int cap = (int)((uint64_t)FRAME * 4 * a.mic_rate / RATE) - 2;
    cap = cap < MIC_READ_MAX ? cap : MIC_READ_MAX;
    frames = frames < cap ? frames : cap;
    if (frames <= 0) {
        return 0;
    }
    size_t got = 0;
    esp_err_t err = usbh_mic_read(raw, (size_t)frames * 2 * a.mic_ch, &got, wait_ms);
    if (err == ESP_ERR_INVALID_STATE) {
        a.mic_open = false; /* unplugged or stopped */
        return -1;
    }
#ifdef ESP_ERR_TIMEOUT
    int n = (err == ESP_OK || (err == ESP_ERR_TIMEOUT && got > 0)) ? (int)(got / 2 / a.mic_ch) : 0;
#else
    int n = err == ESP_OK ? (int)(got / 2 / a.mic_ch) : 0;
#endif
    for (int i = 0; i < n; i++) {
        mono[i] = a.mic_ch == 1 ? raw[i] : (int16_t)((raw[2 * i] + raw[2 * i + 1]) / 2);
    }
    if (n > 0) {
        fifo_put(&a.mic_fifo, up, rs_run(&a.rs_mic, mono, n, up, FRAME * 4));
    }
    return n;
}

static void read_usb(int16_t *out, bool discard_mic_backlog)
{
    if (usb_mic_ready()) {
        /* what is buffered first, then wait only for what this frame lacks */
        int n = 0;
        for (int pass = 0; pass < 16 && (n = mic_pull(MIC_READ_MAX, 0)) > 0; pass++) {
        }
        for (int pass = 0; pass < 2 && n >= 0 && a.mic_fifo.count < FRAME; pass++) {
            int lack = FRAME - a.mic_fifo.count;
            n = mic_pull((int)(((uint64_t)lack * a.mic_rate + RATE - 1) / RATE), 12);
            if (n == 0) {
                break; /* the mic stalled: this frame is padded with silence */
            }
        }
        /* Only a standalone monitor trades old PCM for lower latency. Recording
         * and tuning must retain the sample sequence after a scheduling stall. */
        if (discard_mic_backlog && a.mic_fifo.count > 2 * FRAME) {
            fifo_drop(&a.mic_fifo, a.mic_fifo.count - FRAME);
        }
    }
    int got = fifo_get(&a.mic_fifo, out, FRAME);
    memset(out + got, 0, (size_t)(FRAME - got) * 2);
}

/* ---- output ---------------------------------------------------------------------------- */
static void write_board(const int16_t *mono)
{
    EXT_RAM_BSS_ATTR static int16_t st[FRAME * 2];
    if (!codec_ready()) {
        return;
    }
    codec_mute(a.muted);
    for (int i = 0; i < FRAME; i++) {
        st[2 * i] = st[2 * i + 1] = mono[i];
    }
    esp_codec_dev_write(a.codec, st, sizeof(st));
}

static bool write_usb(const int16_t *mono)
{
    EXT_RAM_BSS_ATTR static int16_t down[FRAME * 2 + 8], st[(FRAME * 2 + 8) * 2];
    if (!usb_spk_ready()) {
        return false;
    }
    int n = rs_run(&a.rs_spk, mono, FRAME, down, FRAME * 2 + 8);
    int16_t *p = down;
    if (a.spk_ch == 2) {
        for (int i = 0; i < n; i++) {
            st[2 * i] = st[2 * i + 1] = down[i];
        }
        p = st;
    }
    esp_err_t err = usbh_spk_write(p, (size_t)n * 2 * a.spk_ch, 20);
    if (err == ESP_ERR_INVALID_STATE) {
        a.spk_open = false; /* unplugged */
        return false;
    }
    return true;
}

/* ---- synth ------------------------------------------------------------------------------ */
static uint32_t note_inc(uint8_t note)
{
    float hz = 440.f * powf(2.f, (note - 69) / 12.f);
    return (uint32_t)(hz * 4294967296.0 / RATE);
}

static void synth_event(const note_ev_t *e)
{
    voice_t *v = NULL;
    if (e->on) {
        for (int i = 0; i < VOICES && !v; i++) {
            if (a.v[i].stage != V_OFF && a.v[i].note == e->note) {
                v = &a.v[i];
            }
        }
        for (int i = 0; i < VOICES && !v; i++) {
            if (a.v[i].stage == V_OFF) {
                v = &a.v[i];
            }
        }
        if (!v) {
            v = &a.v[0];
            for (int i = 1; i < VOICES; i++) {
                if (a.v[i].env < v->env) {
                    v = &a.v[i];
                }
            }
        }
        v->note = e->note;
        v->inc = note_inc(e->note);
        v->vel = e->vel / 127.f;
        v->stage = V_ATTACK;
        return;
    }
    for (int i = 0; i < VOICES; i++) {
        if (a.v[i].stage != V_OFF && a.v[i].stage != V_RELEASE && a.v[i].note == e->note) {
            a.v[i].stage = V_RELEASE;
        }
    }
}

static int32_t osc(uint8_t wave, uint32_t phase)
{
    switch (wave) {
    case PW_SQUARE:
        return phase < 0x80000000u ? 12000 : -12000;
    case PW_SAW:
        return (int32_t)(phase >> 16) - 32768;
    case PW_TRIANGLE: {
        int32_t t = (int32_t)(phase >> 15); /* 0..131071 */
        return (t < 65536 ? t : 131071 - t) - 32768;
    }
    default: {
        const uint8_t i = (uint8_t)(phase >> 24);
        const int32_t frac = (int32_t)((phase >> 8) & 0xffffu);
        const int32_t x = a.sine[i];
        const int32_t delta = (int32_t)a.sine[(uint8_t)(i + 1u)] - x;
        /* Adjacent LUT entries differ by at most343: product fits int32. */
        return x + ((delta * frac) >> 16);
    }
    }
}

/* Linear ADSR: 5 ms attack, 120 ms decay to 0.6, 250 ms release. */
static float env_step(voice_t *v)
{
    switch (v->stage) {
    case V_ATTACK:
        v->env += 1.f / (0.005f * RATE);
        if (v->env >= 1.f) {
            v->env = 1.f;
            v->stage = V_DECAY;
        }
        break;
    case V_DECAY:
        v->env -= 0.4f / (0.12f * RATE);
        if (v->env <= 0.6f) {
            v->env = 0.6f;
            v->stage = V_SUSTAIN;
        }
        break;
    case V_RELEASE:
        v->env -= 0.6f / (0.25f * RATE);
        if (v->env <= 0.f) {
            v->env = 0.f;
            v->stage = V_OFF;
        }
        break;
    default:
        break;
    }
    return v->env;
}

static bool synth_mix(int32_t *mix)
{
    bool any = false;
    for (int k = 0; k < VOICES; k++) {
        voice_t *v = &a.v[k];
        if (v->stage == V_OFF) {
            continue;
        }
        any = true;
        for (int i = 0; i < FRAME && v->stage != V_OFF; i++) {
            float e = env_step(v) * v->vel * 0.35f;
            mix[i] += (int32_t)(osc(a.wave, v->phase) * e);
            v->phase += v->inc;
        }
    }
    if (a.tone_left > 0) {
        any = true;
        for (int i = 0; i < FRAME && a.tone_left > 0; i++, a.tone_left--) {
            float fade = a.tone_left < 240 ? a.tone_left / 240.f : 1.f;
            mix[i] += (int32_t)(a.sine[a.tone.phase >> 24] * a.tone.vel * fade);
            a.tone.phase += a.tone.inc;
        }
    }
    return any;
}

/* ---- meters and tuner ------------------------------------------------------------------- */
static void meter(const int16_t *x)
{
    int peak = 0;
    for (int i = 0; i < FRAME; i++) {
        int v = x[i] < 0 ? -x[i] : x[i];
        peak = v > peak ? v : peak;
    }
    float db = peak > 0 ? 20.f * log10f(peak / 32768.f) : -90.f;
    int lv = (int)((db + 60.f) * 100.f / 60.f);
    uint8_t lv8 = (uint8_t)(lv < 0 ? 0 : lv > 100 ? 100 : lv);
    atomic_store(&a.level, lv8);
    if (++a.wave_tick >= 2) {
        a.wave_tick = 0;
        int h = atomic_load(&a.wave_head);
        a.wave_ring[h] = lv8;
        atomic_store(&a.wave_head, (h + 1) % APP_WAVE);
    }
}

/* ---- one-shot, control-link YIN evidence ----------------------------------- */
/* The audio task alone writes the frozen window. READY/READING protect it
 * from a new ARM; readers never sample the live, moving tune_buf. */
#define YIN_CAPTURE_SAMPLES (TUNE_W + TUNE_TAU_MAX)
#define YIN_CAPTURE_BYTES (YIN_CAPTURE_SAMPLES * sizeof(float))
#define YIN_CAPTURE_HEADER 32U
#define YIN_CAPTURE_REPLY_MAX 512U
#define YIN_CAPTURE_CHUNK_MAX (YIN_CAPTURE_REPLY_MAX - YIN_CAPTURE_HEADER)
_Static_assert(sizeof(float) == 4, "YIN capture requires IEEE754 float32");
_Static_assert(__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__, "YIN capture format is f32le");
typedef enum {
    YIN_CAPTURE_IDLE, YIN_CAPTURE_ARMING, YIN_CAPTURE_ARMED,
    YIN_CAPTURE_WRITING, YIN_CAPTURE_READY, YIN_CAPTURE_READING
} yin_capture_state_t;
typedef struct {
    uint16_t hz10;
    int8_t cents;
    uint8_t note, octave;
    int64_t heard_us;
} yin_pitch_t;
typedef struct {
    uint32_t seq;
    bool accepted;
    int64_t capture_us, detect_us, done_us;
    yin_pitch_t previous, result;
} yin_capture_meta_t;
static atomic_uint s_yin_capture_state;
static atomic_uint s_yin_capture_seq;
static EXT_RAM_BSS_ATTR struct {
    yin_capture_meta_t meta;
    float samples[YIN_CAPTURE_SAMPLES];
} s_yin_capture;

static yin_pitch_t yin_pitch_now(void)
{
    return (yin_pitch_t){.hz10 = a.tune_hz10, .cents = a.tune_cents,
                        .note = a.tune_note, .octave = a.tune_octave, .heard_us = a.tune_heard};
}

static bool yin_capture_begin(void)
{
    if (atomic_load_explicit(&s_yin_capture_state, memory_order_acquire) != YIN_CAPTURE_ARMED) {
        return false;
    }
    unsigned expected = YIN_CAPTURE_ARMED;
    if (!atomic_compare_exchange_strong_explicit(&s_yin_capture_state, &expected, YIN_CAPTURE_WRITING,
                                                  memory_order_acq_rel, memory_order_acquire)) {
        return false;
    }
    s_yin_capture.meta.seq = atomic_load_explicit(&s_yin_capture_seq, memory_order_relaxed);
    s_yin_capture.meta.capture_us = esp_timer_get_time();
    s_yin_capture.meta.previous = yin_pitch_now();
    memcpy(s_yin_capture.samples, a.tune_buf + TUNE_N - YIN_CAPTURE_SAMPLES, YIN_CAPTURE_BYTES);
    return true;
}

static void yin_capture_finish(bool captured, bool accepted, int64_t detect_us)
{
    if (!captured) {
        return;
    }
    s_yin_capture.meta.accepted = accepted;
    s_yin_capture.meta.detect_us = detect_us;
    s_yin_capture.meta.done_us = esp_timer_get_time();
    s_yin_capture.meta.result = yin_pitch_now();
    atomic_store_explicit(&s_yin_capture_state, YIN_CAPTURE_READY, memory_order_release);
}

static const char *yin_capture_state_name(unsigned state)
{
    static const char *const names[] = {"idle", "arming", "armed", "writing", "ready", "reading"};
    return state < sizeof(names) / sizeof(names[0]) ? names[state] : "invalid";
}

static int yin_capture_error(char *out, size_t cap, const char *error)
{
    int n = snprintf(out, cap, "{\"ok\":false,\"error\":\"%s\"}", error);
    return n > 0 && (size_t)n < cap ? n : 0;
}

static int yin_capture_info(char *out, size_t cap)
{
    unsigned state = atomic_load_explicit(&s_yin_capture_state, memory_order_acquire);
    unsigned expected = YIN_CAPTURE_READY;
    if (state != YIN_CAPTURE_READY ||
        !atomic_compare_exchange_strong_explicit(&s_yin_capture_state, &expected, YIN_CAPTURE_READING,
                                                  memory_order_acq_rel, memory_order_acquire)) {
        state = atomic_load_explicit(&s_yin_capture_state, memory_order_acquire);
        int n = snprintf(out, cap, "{\"ok\":true,\"state\":\"%s\",\"seq\":%lu}",
                         yin_capture_state_name(state), (unsigned long)atomic_load(&s_yin_capture_seq));
        return n > 0 && (size_t)n < cap ? n : 0;
    }
    yin_capture_meta_t m = s_yin_capture.meta;
    atomic_store_explicit(&s_yin_capture_state, YIN_CAPTURE_READY, memory_order_release);
    int n = snprintf(out, cap,
        "{\"ok\":true,\"state\":\"ready\",\"seq\":%lu,\"format\":\"f32le\",\"rate\":%u,"
        "\"samples\":%u,\"bytes\":%u,\"base\":%u,\"yin_w\":%u,\"fft_w\":%u,\"tau_min\":%u,\"tau_max\":%u,"
        "\"threshold\":0.12,\"accepted\":%s,\"capture_us\":%lld,\"detect_us\":%lld,\"done_us\":%lld,"
        "\"pitch_fields\":[\"hz10\",\"cents\",\"note\",\"octave\",\"heard_us\"],"
        "\"previous\":[%u,%d,%u,%u,%lld],\"result\":[%u,%d,%u,%u,%lld]}",
        (unsigned long)m.seq, REC_RATE, (unsigned)YIN_CAPTURE_SAMPLES, (unsigned)YIN_CAPTURE_BYTES,
        (unsigned)(TUNE_N - YIN_CAPTURE_SAMPLES), TUNE_W, TUNE_W, TUNE_TAU_MIN, TUNE_TAU_MAX,
        m.accepted ? "true" : "false", (long long)m.capture_us, (long long)m.detect_us, (long long)m.done_us,
        m.previous.hz10, m.previous.cents, m.previous.note, m.previous.octave, (long long)m.previous.heard_us,
        m.result.hz10, m.result.cents, m.result.note, m.result.octave, (long long)m.result.heard_us);
    return n > 0 && (size_t)n < cap ? n : 0;
}

static bool yin_capture_uint(const char **text, uint32_t *result)
{
    const char *p = *text;
    while (*p == ' ') {
        ++p;
    }
    if (*p < '0' || *p > '9') {
        return false;
    }
    uint32_t n = 0;
    do {
        uint32_t digit = (uint32_t)(*p - '0');
        if (n > (UINT32_MAX - digit) / 10) {
            return false;
        }
        n = n * 10 + digit;
        ++p;
    } while (*p >= '0' && *p <= '9');
    if (*p && *p != ' ') {
        return false;
    }
    *text = p;
    *result = n;
    return true;
}

static void yin_capture_le32(uint8_t *out, uint32_t n)
{
    for (unsigned i = 0; i < 4; ++i) {
        out[i] = (uint8_t)(n >> (i * 8));
    }
}

int app_audio_yin_diag(const char *command, char *out, size_t cap)
{
    if (!command || !out || !cap) {
        return 0;
    }
    if (cap > YIN_CAPTURE_REPLY_MAX) {
        cap = YIN_CAPTURE_REPLY_MAX;
    }
    if (!strcmp(command, "yin_info")) {
        return yin_capture_info(out, cap);
    }
    if (!strcmp(command, "yin_arm")) {
        unsigned state = atomic_load_explicit(&s_yin_capture_state, memory_order_acquire);
        if ((state != YIN_CAPTURE_IDLE && state != YIN_CAPTURE_READY) ||
            !atomic_compare_exchange_strong_explicit(&s_yin_capture_state, &state, YIN_CAPTURE_ARMING,
                                                      memory_order_acq_rel, memory_order_acquire)) {
            return yin_capture_error(out, cap, "busy");
        }
        uint32_t seq = atomic_fetch_add_explicit(&s_yin_capture_seq, 1, memory_order_relaxed) + 1;
        if (!seq) {
            atomic_fetch_add_explicit(&s_yin_capture_seq, 1, memory_order_relaxed);
        }
        atomic_store_explicit(&s_yin_capture_state, YIN_CAPTURE_ARMED, memory_order_release);
        return yin_capture_info(out, cap);
    }
    const char *p = command;
    uint32_t seq, offset, bytes;
    if (strncmp(p, "yin_read ", 9)) {
        return yin_capture_error(out, cap, "unknown_command");
    }
    p += 9;
    if (!yin_capture_uint(&p, &seq) || !yin_capture_uint(&p, &offset) || !yin_capture_uint(&p, &bytes)) {
        return yin_capture_error(out, cap, "invalid_argument");
    }
    while (*p == ' ') {
        ++p;
    }
    if (*p || !bytes || bytes > YIN_CAPTURE_CHUNK_MAX || (bytes & 3) || (offset & 3) ||
        offset > YIN_CAPTURE_BYTES || bytes > YIN_CAPTURE_BYTES - offset) {
        return yin_capture_error(out, cap, "range");
    }
    if (YIN_CAPTURE_HEADER + bytes > cap) {
        return yin_capture_error(out, cap, "response_capacity");
    }
    unsigned expected = YIN_CAPTURE_READY;
    if (!atomic_compare_exchange_strong_explicit(&s_yin_capture_state, &expected, YIN_CAPTURE_READING,
                                                  memory_order_acq_rel, memory_order_acquire)) {
        return yin_capture_error(out, cap, "not_ready");
    }
    if (seq != s_yin_capture.meta.seq) {
        atomic_store_explicit(&s_yin_capture_state, YIN_CAPTURE_READY, memory_order_release);
        return yin_capture_error(out, cap, "stale_sequence");
    }
    uint8_t *response = (uint8_t *)out;
    memcpy(response, "YIN1", 4);
    const uint32_t header[] = {seq, REC_RATE, YIN_CAPTURE_SAMPLES, offset, bytes, YIN_CAPTURE_BYTES, 1};
    for (unsigned i = 0; i < sizeof(header) / sizeof(header[0]); ++i) {
        yin_capture_le32(response + 4 + i * 4, header[i]);
    }
    memcpy(response + YIN_CAPTURE_HEADER, (const uint8_t *)s_yin_capture.samples + offset, bytes);
    atomic_store_explicit(&s_yin_capture_state, YIN_CAPTURE_READY, memory_order_release);
    return (int)(YIN_CAPTURE_HEADER + bytes);
}

/* YIN on the newest TUNE_W + TUNE_TAU_MAX samples at 16 kHz. */
static void tune_detect(void)
{
    bool captured = yin_capture_begin();
    EXT_RAM_BSS_ATTR static float d[TUNE_TAU_MAX + 1];
    int64_t now = esp_timer_get_time();
    /* Every rejected window ages the last valid pitch, including loud noise
     * with no YIN candidate and candidates outside the accepted note range. */
    if (now - a.tune_heard > TUNE_SILENT_US) {
        a.tune_hz10 = 0;
    }
    const float *x = a.tune_buf + (TUNE_N - TUNE_W - TUNE_TAU_MAX);
    float energy = 0;
    for (int j = 0; j < TUNE_W; j++) {
        energy += x[j] * x[j];
    }
    if (energy / TUNE_W < 1e-4f) { /* below about -40 dBFS */
        yin_capture_finish(captured, false, now);
        return;
    }
    d[0] = 1.f;
    float run = 0;
    int best = 0;
    for (int tau = 1; tau <= TUNE_TAU_MAX; tau++) {
        float sum = 0;
        for (int j = 0; j < TUNE_W; j++) {
            float df = x[j] - x[j + tau];
            sum += df * df;
        }
        run += sum;
        d[tau] = run > 0 ? sum * tau / run : 1.f;
    }
    for (int tau = TUNE_TAU_MIN; tau < TUNE_TAU_MAX; tau++) {
        if (d[tau] < 0.12f) {
            while (tau + 1 < TUNE_TAU_MAX && d[tau + 1] < d[tau]) {
                tau++;
            }
            best = tau;
            break;
        }
    }
    if (!best) {
        yin_capture_finish(captured, false, now);
        return;
    }
    float s0 = d[best - 1], s1 = d[best], s2 = d[best + 1];
    float den = s0 + s2 - 2 * s1;
    float shift = (s0 >= s1 && s2 >= s1 && den > 1e-9f) ? 0.5f * (s0 - s2) / den : 0.f;
    if (shift < -0.5f) {
        shift = -0.5f;
    } else if (shift > 0.5f) {
        shift = 0.5f;
    }
    float t = best + shift;
    float hz = REC_RATE / t;
    float midi = 69.f + 12.f * log2f(hz / 440.f);
    int note = (int)lroundf(midi);
    if (note < 12 || note > 120) {
        yin_capture_finish(captured, false, now);
        return;
    }
    a.tune_hz10 = (uint16_t)(hz * 10.f + 0.5f);
    a.tune_cents = (int8_t)lroundf((midi - note) * 100.f);
    a.tune_note = (uint8_t)(note % 12);
    a.tune_octave = (uint8_t)(note / 12 - 1);
    a.tune_heard = now;
    yin_capture_finish(captured, true, now);
}

static void tune_feed(const int16_t *x)
{
    static float fresh[FRAME / REC_DECIM + 1];
    int n = 0;
    for (int i = 0; i < FRAME; i++) {
        a.tune_acc += x[i];
        if (++a.tune_n < REC_DECIM) {
            continue;
        }
        fresh[n++] = a.tune_acc / (float)REC_DECIM / 32768.f;
        a.tune_acc = a.tune_n = 0;
    }
    memmove(a.tune_buf, a.tune_buf + n, sizeof(float) * (TUNE_N - n));
    memcpy(a.tune_buf + TUNE_N - n, fresh, sizeof(float) * n);
    a.tune_new += n;
    if (a.tune_new >= TUNE_N / 4) {
        a.tune_new = 0;
        tune_detect();
    }
}

/* ---- bounded file import, serviced only by the existing IO task ---------------- */
/* Called under a.lock; a bounded file RPC or import starts only in silence. */
static bool file_engine_idle(void)
{
    if (a.recording || a.playing || a.monitoring || a.tuning || a.tone_left > 0 || a.tone_pending ||
        a.rec_f || a.play_f || a.play_next || atomic_load(&s_import.active) ||
        atomic_load(&a.rec_close) || atomic_load(&a.play_switch) || atomic_load(&a.play_flush) ||
        (a.notes && uxQueueMessagesWaiting(a.notes))) {
        return false;
    }
    for (unsigned i = 0; i < VOICES; ++i) {
        if (a.v[i].stage != V_OFF) {
            return false;
        }
    }
    return true;
}

static uint32_t import_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static uint32_t import_crc32(uint32_t crc, const uint8_t *data, size_t bytes)
{
    for (size_t i = 0; i < bytes; ++i) {
        crc ^= data[i];
        for (unsigned bit = 0; bit < 8; ++bit) {
            crc = (crc >> 1) ^ (0xEDB88320U & (0U - (crc & 1U)));
        }
    }
    return crc;
}

static void import_discard(const char *state)
{
    if (s_import.file) {
        fclose(s_import.file);
        s_import.file = NULL;
    }
    if (s_import.temporary[0]) {
        unlink(s_import.temporary);
        s_import.temporary[0] = 0;
    }
    s_import.state = state;
    atomic_store(&s_import.active, false);
}

static void import_reply(const char *error)
{
    s_import.response_bytes = snprintf(s_import.response, sizeof(s_import.response),
        "{\"ok\":%s,\"state\":\"%s\",\"token\":%lu,\"offset\":%lu,\"total\":%lu,\"name\":\"%s\","
        "\"format_id\":%lu,\"expected_crc32\":%lu%s%s%s}",
        error ? "false" : "true", s_import.state ? s_import.state : "idle", (unsigned long)s_import.token,
        (unsigned long)s_import.offset, (unsigned long)s_import.total, s_import.name,
        (unsigned long)s_import.format, (unsigned long)s_import.expected_crc,
        error ? ",\"error\":\"" : "", error ? error : "", error ? "\"" : "");
}

static const char *import_request(void)
{
    const uint8_t *request = s_import.request;
    size_t bytes = s_import.request_bytes;
    const uint32_t op = import_le32(request + 4);
    if (op == 1) {
        if (bytes != 20) {
            return "invalid_argument";
        }
        if (atomic_load(&s_import.active)) {
            return "busy";
        }
        const uint32_t format = import_le32(request + 8), total = import_le32(request + 12);
        if (format < 1 || format > 3 || !total) {
            return "range";
        }
        xSemaphoreTake(a.lock, portMAX_DELAY);
        bool idle = file_engine_idle() && atomic_load(&s_wav_io_users) == 1;
        if (idle) {
            atomic_store(&s_import.active, true);
        }
        xSemaphoreGive(a.lock);
        if (!idle) {
            return "busy";
        }
        uint32_t capacity, free_kb;
        app_store_info(&capacity, &free_kb);
        if (!app_store_ok() || free_kb < REC_MIN_FREE_KB ||
            (uint64_t)total > (uint64_t)(free_kb - REC_MIN_FREE_KB) * 1024) {
            atomic_store(&s_import.active, false);
            return "storage_full";
        }
        char reserved[APP_FILE_NAME];
        if (!app_store_new_name(PM_REC, reserved, sizeof(reserved))) {
            atomic_store(&s_import.active, false);
            return "name_failed";
        }
        char *dot = strrchr(reserved, '.');
        if (!dot) {
            atomic_store(&s_import.active, false);
            return "name_failed";
        }
        *dot = 0;
        char name[APP_FILE_NAME], destination[APP_PATH_MAX], temporary[APP_PATH_MAX];
        snprintf(name, sizeof(name), "%.*s%s", (int)sizeof(name) - 6, reserved,
                 format == 1 ? ".wav" : format == 2 ? ".opus" : ".mp3");
        app_store_path(PM_REC, name, destination, sizeof(destination));
        char hidden[APP_FILE_NAME];
        snprintf(hidden, sizeof(hidden), ".%.*s.part", (int)sizeof(hidden) - 7, reserved);
        app_store_path(PM_REC, hidden, temporary, sizeof(temporary));
        struct stat st;
        if (stat(destination, &st) == 0 || errno != ENOENT ||
            stat(temporary, &st) == 0 || errno != ENOENT) {
            atomic_store(&s_import.active, false);
            return "name_exists";
        }
        FILE *f = fopen(temporary, "w+b");
        if (!f) {
            atomic_store(&s_import.active, false);
            return "open_failed";
        }
        snprintf(s_import.name, sizeof(s_import.name), "%s", name);
        snprintf(s_import.destination, sizeof(s_import.destination), "%s", destination);
        snprintf(s_import.temporary, sizeof(s_import.temporary), "%s", temporary);
        s_import.file = f;
        if (++s_import.token == 0) {
            ++s_import.token;
        }
        s_import.total = total;
        s_import.format = format;
        s_import.offset = 0;
        s_import.crc = UINT32_MAX;
        s_import.expected_crc = import_le32(request + 16);
        s_import.touched = esp_timer_get_time();
        s_import.state = "writing";
        return NULL;
    }
    if (bytes < 12) {
        return "invalid_argument";
    }
    const uint32_t token = import_le32(request + 8);
    if (op == 4) {
        return bytes != 12 ? "invalid_argument" : token && token != s_import.token ? "token" : NULL;
    }
    if (!atomic_load(&s_import.active) || token != s_import.token) {
        return "token";
    }
    if (op == 2) {
        if (bytes <= 16 || bytes > AUDIO_IMPORT_REQUEST_MAX) {
            return "range";
        }
        const uint32_t offset = import_le32(request + 12);
        const size_t count = bytes - 16;
        if (offset != s_import.offset || count > s_import.total - s_import.offset) {
            return "range";
        }
        if (fwrite(request + 16, 1, count, s_import.file) != count) {
            import_discard("failed");
            return "write_failed";
        }
        s_import.crc = import_crc32(s_import.crc, request + 16, count);
        s_import.offset += (uint32_t)count;
        s_import.touched = esp_timer_get_time();
        return NULL;
    }
    if (bytes != 12) {
        return "invalid_argument";
    }
    if (op == 5) {
        import_discard("aborted");
        return NULL;
    }
    if (op != 3) {
        return "unknown_command";
    }
    if (s_import.offset != s_import.total) {
        return "incomplete";
    }
    if ((s_import.crc ^ UINT32_MAX) != s_import.expected_crc) {
        import_discard("failed");
        return "crc_mismatch";
    }
    app_audio_info_t info;
    if (fflush(s_import.file) || app_audio_file_info(s_import.file, s_import.name, &info) != ESP_OK) {
        import_discard("failed");
        return "unsupported_audio";
    }
    int closed = fclose(s_import.file);
    s_import.file = NULL;
    struct stat st;
    if (closed || stat(s_import.destination, &st) == 0 || errno != ENOENT ||
        rename(s_import.temporary, s_import.destination)) {
        import_discard("failed");
        return "publish_failed";
    }
    s_import.temporary[0] = 0;
    s_import.state = "complete";
    app_store_grew(s_import.total);
    app_store_changed(PM_REC, s_import.name);
    atomic_store(&s_import.active, false);
    return NULL;
}

static void import_work(void)
{
    if (atomic_load(&s_import.active) && esp_timer_get_time() - s_import.touched > AUDIO_IMPORT_TIMEOUT_US) {
        import_discard("expired");
    }
    if (atomic_load_explicit(&s_import.pending, memory_order_acquire)) {
        const unsigned seq = atomic_load(&s_import.request_seq);
        import_reply(import_request());
        atomic_store_explicit(&s_import.pending, false, memory_order_release);
        atomic_store_explicit(&s_import.done_seq, seq, memory_order_release);
        xSemaphoreGive(a.import_done);
    }
}

int app_audio_import_diag(const uint8_t *request, size_t bytes, char *out, size_t cap)
{
    if (!request || !out || !cap) {
        return 0;
    }
    if (bytes < 8 || bytes > AUDIO_IMPORT_REQUEST_MAX || memcmp(request, "AUI1", 4)) {
        return yin_capture_error(out, cap, "invalid_argument");
    }
    if (!a.import_lock || xSemaphoreTake(a.import_lock, pdMS_TO_TICKS(100)) != pdTRUE) {
        return yin_capture_error(out, cap, "busy");
    }
    int length;
    if (atomic_load_explicit(&s_import.pending, memory_order_acquire)) {
        length = snprintf(out, cap, "{\"ok\":true,\"state\":\"pending\",\"pending\":true}");
    } else {
        memcpy(s_import.request, request, bytes);
        s_import.request_bytes = bytes;
        const unsigned seq = atomic_fetch_add(&s_import.request_seq, 1) + 1;
        atomic_store_explicit(&s_import.pending, true, memory_order_release);
        xTaskNotifyGive(a.io_task);
        const int64_t until = esp_timer_get_time() + 1000000;
        while (atomic_load_explicit(&s_import.done_seq, memory_order_acquire) != seq && esp_timer_get_time() < until) {
            xSemaphoreTake(a.import_done, pdMS_TO_TICKS(50));
        }
        if (atomic_load_explicit(&s_import.done_seq, memory_order_acquire) == seq) {
            length = s_import.response_bytes;
            if (length > 0 && (size_t)length < sizeof(s_import.response) && (size_t)length < cap) {
                memcpy(out, s_import.response, (size_t)length + 1);
            } else {
                length = yin_capture_error(out, cap, "response_capacity");
            }
        } else {
            length = snprintf(out, cap, "{\"ok\":true,\"state\":\"pending\",\"pending\":true}");
        }
    }
    xSemaphoreGive(a.import_lock);
    return length > 0 && (size_t)length < cap ? length : 0;
}

/* ---- recorder and player files (io task) ------------------------------------------------- */
/* IO and codec scratch stays off the realtime audio task's stack. */
EXT_RAM_BSS_ATTR static int16_t s_io_buf[2048];

static void rec_io_error(esp_err_t err)
{
    if (!a.rec_failed) {
        ESP_LOGW(TAG, "recording stopped (%s): the NAND or encoder failed", esp_err_to_name(err));
    }
    a.rec_failed = true;
    xSemaphoreTake(a.lock, portMAX_DELAY);
    a.recording = false;
    if (a.rec_f) {
        atomic_store(&a.rec_close, true);
    }
    xSemaphoreGive(a.lock);
}

/* Only the IO task opens, feeds or releases a recording encoder. */
static void rec_drain(void)
{
    if (!a.rec_encoder && !a.rec_failed) {
        esp_err_t err = app_audio_encoder_open(a.rec_f, &a.rec_encoder);
        if (err != ESP_OK) {
            rec_io_error(err);
        }
    }
    size_t n;
    while ((n = xStreamBufferReceive(a.rec_sb, s_io_buf, sizeof(s_io_buf), 0)) > 0) {
        if (a.rec_failed) {
            continue;
        }
        esp_err_t err = n % sizeof(int16_t) ? ESP_ERR_INVALID_SIZE :
            app_audio_encoder_write(a.rec_encoder, s_io_buf, n / sizeof(int16_t));
        if (err != ESP_OK) {
            rec_io_error(err);
        } else {
            a.rec_pcm_samples += (uint32_t)(n / sizeof(int16_t));
        }
    }
}

static void rec_finish(void)
{
    const int64_t t0 = esp_timer_get_time();
    rec_drain();
    const int64_t t1 = esp_timer_get_time();
    if (a.rec_encoder) {
        esp_err_t err = app_audio_encoder_close(a.rec_encoder);
        a.rec_encoder = NULL;
        if (err != ESP_OK) {
            rec_io_error(err);
        }
    }
    if (fclose(a.rec_f)) {
        rec_io_error(ESP_FAIL);
    }
    /* A failed open has no useful audio. Keep completed Ogg pages after a
     * later write failure so an interrupted take remains recoverable. */
    if (a.rec_failed && !a.rec_pcm_samples) {
        unlink(a.rec_path);
    }
    struct stat st;
    a.rec_bytes = stat(a.rec_path, &st) == 0 && st.st_size > 0 ? (uint32_t)st.st_size : 0;
    const int64_t t2 = esp_timer_get_time();
    if (a.rec_bytes > 0) {
        app_store_grew(a.rec_bytes);
        app_store_changed(PM_REC, strrchr(a.rec_path, '/') + 1);
    }
    ESP_LOGI(TAG, "recording %s: %lu ms, %lu bytes%s; drain %lld ms, close %lld ms, listed %lld ms", a.rec_path,
             (unsigned long)(a.rec_pcm_samples / (REC_RATE / 1000)), (unsigned long)a.rec_bytes,
             a.rec_failed ? " (incomplete)" : "", (t1 - t0) / 1000, (t2 - t1) / 1000,
             (esp_timer_get_time() - t2) / 1000);
    if (a.rec_lost) {
        ESP_LOGW(TAG, "recording lost %lu ms: the NAND was busy", (unsigned long)(a.rec_lost / (REC_RATE * 2 / 1000)));
    }
    xSemaphoreTake(a.lock, portMAX_DELAY);
    a.rec_f = NULL;
    atomic_store(&a.rec_close, false);
    xSemaphoreGive(a.lock);
}

#ifdef ESP_PLATFORM
/* Bracketed USB-drive FILE* backed by 16 KiB PSRAM read-ahead chunks.
 * Never holds a FatFS handle across usbh_drive_end(), so unplugging or
 * swapping drives mid-playback never leaks a FILE* or reuses a stale fd. */
#define DRIVE_READ_CHUNK 16384U
#if CONFIG_LIBC_PICOLIBC_NEWLIB_COMPATIBILITY
typedef __off_t drive_fpos_t;
typedef int drive_rlen_t;
#else
#ifdef __LARGE64_FILES
typedef _fpos64_t drive_fpos_t;
#else
typedef fpos_t drive_fpos_t;
#endif
typedef _READ_WRITE_BUFSIZE_TYPE drive_rlen_t;
#endif
typedef struct {
    char path[APP_PATH_MAX + sizeof(USBH_DRIVE_PATH)];
    uint16_t gen;
    long size;
    long pos;
    long buf_off;
    size_t buf_len;
    uint8_t buf[DRIVE_READ_CHUNK];
} drive_stream_t;

static int drive_stream_read(void *cookie, char *out, drive_rlen_t count)
{
    drive_stream_t *ds = cookie;
    if (count == 0 || (int64_t)count < 0 || ds->pos >= ds->size) {
        return 0;
    }
    if (ds->pos < ds->buf_off || ds->pos >= ds->buf_off + (long)ds->buf_len) {
        size_t avail = (size_t)(ds->size - ds->pos);
        size_t want = avail > sizeof(ds->buf) ? sizeof(ds->buf) : avail;
        size_t got = 0;
        bool ok = usbh_drive_begin();
        usbh_drive_info_t cur = {0};
        if (ok) {
            usbh_drive_info(&cur);
        }
        if (ok && cur.gen == ds->gen) {
            FILE *rf = fopen(ds->path, "rb");
            if (rf) {
                if (fseek(rf, ds->pos, SEEK_SET) == 0) {
                    got = fread(ds->buf, 1, want, rf);
                    if (ferror(rf)) {
                        got = 0;
                        ok = false;
                    }
                } else {
                    ok = false;
                }
                fclose(rf);
            } else {
                ok = false;
            }
        } else {
            ok = false;
        }
        usbh_drive_end();
        if (!ok) {
            ds->buf_len = 0;
            errno = EIO;
            return -1;
        }
        ds->buf_off = ds->pos;
        ds->buf_len = got;
        if (got == 0) {
            return 0;
        }
    }
    size_t have = ds->buf_len - (size_t)(ds->pos - ds->buf_off);
    size_t take = (size_t)count < have ? (size_t)count : have;
    memcpy(out, ds->buf + (ds->pos - ds->buf_off), take);
    ds->pos += (long)take;
    return (int)take;
}

static drive_fpos_t drive_stream_seek(void *cookie, drive_fpos_t off, int whence)
{
    drive_stream_t *ds = cookie;
    int64_t target;
    switch (whence) {
    case SEEK_SET:
        target = (int64_t)off;
        break;
    case SEEK_CUR:
        target = (int64_t)ds->pos + (int64_t)off;
        break;
    case SEEK_END:
        target = (int64_t)ds->size + (int64_t)off;
        break;
    default:
        errno = EINVAL;
        return -1;
    }
    if (target < 0 || target > LONG_MAX) {
        errno = EINVAL;
        return -1;
    }
    ds->pos = (long)target;
    return (drive_fpos_t)ds->pos;
}

static int drive_stream_close(void *cookie)
{
    heap_caps_free(cookie);
    return 0;
}

static FILE *drive_fopen(const char *path)
{
    bool ok = usbh_drive_begin();
    usbh_drive_info_t di = {0};
    struct stat st = {0};
    if (ok) {
        usbh_drive_info(&di);
        ok = stat(path, &st) == 0 && S_ISREG(st.st_mode) && st.st_size >= 0 && st.st_size <= LONG_MAX;
        if (ok) {
            FILE *probe = fopen(path, "rb");
            if (probe) {
                fclose(probe);
            } else {
                ok = false;
            }
        }
    }
    usbh_drive_end();
    if (!ok) {
        return NULL;
    }
    drive_stream_t *ds = heap_caps_calloc(1, sizeof(*ds), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!ds) {
        return NULL;
    }
    snprintf(ds->path, sizeof(ds->path), "%s", path);
    ds->gen = di.gen;
    ds->size = (long)st.st_size;
    FILE *f = funopen(ds, drive_stream_read, NULL, drive_stream_seek, drive_stream_close);
    if (!f) {
        heap_caps_free(ds);
    }
    return f;
}
#endif

static void play_fclose(FILE *f, bool drive)
{
#ifdef ESP_PLATFORM
    (void)drive;
    fclose(f);
#else
    if (drive) {
        if (usbh_drive_begin()) {
            fclose(f);
        }
        usbh_drive_end();
        return;
    }
    fclose(f);
#endif
}

/* IO task only. Closing a decoder never closes its borrowed file. */
static void play_close(void)
{
    xSemaphoreTake(a.lock, portMAX_DELAY);
    app_audio_decoder_t *decoder = a.play_decoder;
    FILE *f = a.play_f;
    bool drive = a.play_drive;
    a.play_decoder = NULL;
    a.play_f = NULL;
    xSemaphoreGive(a.lock);
    if (decoder) {
        app_audio_decoder_close(decoder);
    }
    if (f) {
        play_fclose(f, drive);
    }
}

static void play_open_next(void)
{
    char name[APP_FILE_NAME];
    xSemaphoreTake(a.lock, portMAX_DELAY);
    if (!atomic_exchange(&a.play_switch, false)) {
        xSemaphoreGive(a.lock);
        return;
    }
    FILE *f = a.play_next;
    bool drive = a.play_next_drive;
    unsigned generation = atomic_load(&a.play_gen);
    memcpy(name, a.play_next_name, sizeof(name));
    a.play_next = NULL;
    xSemaphoreGive(a.lock);

    play_close();
    app_audio_decoder_t *decoder = NULL;
    app_audio_info_t info = {.rate = RATE, .channels = 1, .bits = 16};
    esp_err_t err = ESP_OK;
    if (f) {
#ifdef ESP_PLATFORM
        err = app_audio_decoder_open(f, name, &decoder, &info);
#else
        bool ok = !drive || usbh_drive_begin();
        err = ok ? app_audio_decoder_open(f, name, &decoder, &info) : ESP_ERR_INVALID_STATE;
        if (drive) {
            usbh_drive_end();
        }
#endif
    }
    xSemaphoreTake(a.lock, portMAX_DELAY);
    bool current = generation == atomic_load(&a.play_gen);
    if (current) {
        if (err == ESP_OK) {
            a.play_f = f;
            a.play_decoder = decoder;
            a.play_drive = drive;
            a.play_rate = info.rate;
            a.play_ch = info.channels;
            a.play_total_ms = info.duration_ms;
            f = NULL;
            decoder = NULL;
        } else {
            a.playing = false;
            a.playing_name[0] = 0;
            a.play_total_ms = 0;
        }
        atomic_store(&a.read_gen, generation);
        /* Format is published before the audio task resets its resampler.
         * The decoder retains its probed frame until that flush completes. */
        atomic_store(&a.play_flush, true);
        atomic_store(&a.play_ready, true);
    }
    xSemaphoreGive(a.lock);
    if (decoder) {
        app_audio_decoder_close(decoder);
    }
    if (f) {
        play_fclose(f, drive);
    }
    if (current) {
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "cannot play %s (%s)", name, esp_err_to_name(err));
        }
        xTaskNotifyGive(a.task);
    }
}

static void io_task(void *arg)
{
    for (;;) {
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(20));
        wav_io_enter();
        import_work();
        xSemaphoreTake(a.lock, portMAX_DELAY);
        bool has_rec = a.rec_f != NULL;
        if (!has_rec && atomic_load(&a.rec_close)) {
            atomic_store(&a.rec_close, false);
        }
        xSemaphoreGive(a.lock);
        if (has_rec) {
            rec_drain();
            if (atomic_load(&a.rec_close)) {
                rec_finish();
            }
        }
        if (atomic_load(&a.play_switch)) {
            play_open_next();
        }
        xSemaphoreTake(a.lock, portMAX_DELAY);
        bool has_play = a.play_f != NULL;
        xSemaphoreGive(a.lock);
        if (has_play && atomic_load(&a.play_ready) && !atomic_load(&a.play_flush)) {
            size_t room = xStreamBufferSpacesAvailable(a.play_sb);
            while (room >= sizeof(s_io_buf)) {
                if (atomic_load(&a.play_switch) || a.read_gen != a.play_gen) {
                    break;
                }
                size_t n = 0;
#ifdef ESP_PLATFORM
                esp_err_t err = app_audio_decoder_read(a.play_decoder, s_io_buf, sizeof(s_io_buf), &n);
#else
                bool ok = !a.play_drive || usbh_drive_begin();
                esp_err_t err = ok ? app_audio_decoder_read(a.play_decoder, s_io_buf, sizeof(s_io_buf), &n) :
                    ESP_ERR_INVALID_STATE;
                if (a.play_drive) {
                    usbh_drive_end();
                }
#endif
                /* A new selection may arrive while a read is blocked in the
                 * filesystem. Never publish its predecessor's decoded PCM. */
                if (atomic_load(&a.play_switch) || a.read_gen != a.play_gen) {
                    break;
                }
                if (err != ESP_OK || n == 0) {
                    if (err != ESP_OK) {
                        ESP_LOGW(TAG, "audio read failed (%s)", esp_err_to_name(err));
                    }
                    unsigned generation = atomic_load(&a.read_gen);
                    play_close();
                    atomic_store(&a.eof_gen, generation);
                    break;
                }
                xStreamBufferSend(a.play_sb, s_io_buf, n, 0);
                room -= n;
            }
        }
        wav_io_leave();
    }
}

/* Opens a 16-bit PCM WAV and leaves the file at its data. */
static FILE *wav_open(const char *path, uint32_t *rate, uint8_t *ch, uint32_t *bytes)
{
    FILE *f = fopen(path, "rb");
    uint8_t h[12];
    if (!f) {
        goto fail;
    }
    if (fseek(f, 0, SEEK_END) != 0) {
        goto fail;
    }
    long file_end = ftell(f);
    if (file_end < 12 || fseek(f, 0, SEEK_SET) != 0 || fread(h, 1, 12, f) != 12 ||
        memcmp(h, "RIFF", 4) || memcmp(h + 8, "WAVE", 4)) {
        goto fail;
    }
    bool fmt_ok = false;
    uint64_t pos = 12;
    const uint64_t file_size = (uint64_t)file_end;
    for (unsigned chunks = 0; chunks < 256 && pos + 8ULL <= file_size; chunks++) {
        uint8_t c[8];
        if (fread(c, 1, 8, f) != 8) {
            goto fail;
        }
        uint32_t len;
        memcpy(&len, c + 4, 4);
        pos += 8ULL;
        if (!memcmp(c, "fmt ", 4)) {
            const uint64_t padded = (uint64_t)len + (uint64_t)(len & 1U);
            if (len < 16 || padded > file_size - pos) {
                goto fail;
            }
            uint8_t fm[40] = {0};
            size_t take = len < sizeof(fm) ? len : sizeof(fm);
            if (fread(fm, 1, take, f) != take) {
                goto fail;
            }
            pos += padded;
            if (padded > take && (pos > (uint64_t)LONG_MAX || fseek(f, (long)pos, SEEK_SET) != 0)) {
                goto fail;
            }
            uint16_t format, channels, bits;
            memcpy(&format, fm, 2);
            memcpy(&channels, fm + 2, 2);
            memcpy(rate, fm + 4, 4);
            memcpy(&bits, fm + 14, 2);
            fmt_ok = format == 1 && bits == 16 && (channels == 1 || channels == 2) &&
                     *rate >= 8000 && *rate <= 96000;
            *ch = (uint8_t)channels;
        } else if (!memcmp(c, "data", 4)) {
            if (!fmt_ok) {
                goto fail;
            }
            /* USB Host's recordings say UINT32_MAX here (streaming); a cut file says too much */
            uint64_t avail64 = file_size - pos;
            if (avail64 > UINT32_MAX) {
                avail64 = UINT32_MAX;
            }
            uint32_t avail = (uint32_t)avail64;
            if (len == 0 || len > avail) {
                len = avail;
            }
            len -= len % (uint32_t)(*ch * 2);
            if (!len) {
                goto fail;
            }
            *bytes = len;
            return f;
        } else {
            const uint64_t padded = (uint64_t)len + (uint64_t)(len & 1U);
            if (padded > file_size - pos) {
                goto fail;
            }
            pos += padded;
            if (pos > (uint64_t)LONG_MAX || fseek(f, (long)pos, SEEK_SET) != 0) {
                goto fail;
            }
        }
    }
fail:
    if (f) {
        fclose(f);
    }
    return NULL;
}

/* ---- bounded, idle-engine NAND WAV evidence ------------------------------ */
#define WAV_DIAG_HEADER 32U
#define WAV_DIAG_REPLY_MAX 512U
#define WAV_DIAG_CHUNK_MAX (WAV_DIAG_REPLY_MAX - WAV_DIAG_HEADER)

static bool wav_diag_name(const char **text, char *name, bool wav_only)
{
    const char *p = *text;
    while (*p == ' ') {
        ++p;
    }
    const char *start = p;
    while (*p && *p != ' ') {
        ++p;
    }
    const size_t n = (size_t)(p - start);
    if (n < 5 || n >= APP_FILE_NAME) {
        return false;
    }
    size_t extension = 4;
    bool supported = !memcmp(start + n - 4, ".wav", 4);
    if (!wav_only) {
        supported = supported || !memcmp(start + n - 4, ".ogg", 4) || !memcmp(start + n - 4, ".mp3", 4);
        if (n >= 6 && !memcmp(start + n - 5, ".opus", 5)) {
            supported = true;
            extension = 5;
        }
    }
    if (!supported) {
        return false;
    }
    /* A basename only; a dot is permitted solely in the literal extension. */
    for (size_t i = 0; i < n - extension; ++i) {
        unsigned char c = (unsigned char)start[i];
        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
              (c >= '0' && c <= '9') || c == '_' || c == '-')) {
            return false;
        }
    }
    memcpy(name, start, n);
    name[n] = 0;
    *text = p;
    return true;
}

static int file_diag(const char *command, char *out, size_t cap, bool wav_only)
{
    if (!command || !out || !cap) {
        return 0;
    }
    if (cap > WAV_DIAG_REPLY_MAX) {
        cap = WAV_DIAG_REPLY_MAX;
    }
    const size_t prefix = wav_only ? 9 : 11;
    bool info = !strncmp(command, wav_only ? "wav_info " : "audio_info ", prefix);
    if (!info && strncmp(command, wav_only ? "wav_read " : "audio_read ", prefix)) {
        return yin_capture_error(out, cap, "unknown_command");
    }
    const char *p = command + prefix;
    char name[APP_FILE_NAME];
    uint32_t offset = 0, bytes = 0;
    if (!wav_diag_name(&p, name, wav_only) ||
        (!info && (!yin_capture_uint(&p, &offset) || !yin_capture_uint(&p, &bytes)))) {
        return yin_capture_error(out, cap, "invalid_argument");
    }
    while (*p == ' ') {
        ++p;
    }
    if (*p || (!info && (!bytes || bytes > WAV_DIAG_CHUNK_MAX))) {
        return yin_capture_error(out, cap, "range");
    }
    if (!info && WAV_DIAG_HEADER + bytes > cap) {
        return yin_capture_error(out, cap, "response_capacity");
    }
    unsigned expected = 0;
    if (!atomic_compare_exchange_strong_explicit(&s_wav_io_users, &expected, WAV_DIAG_LEASE,
                                                  memory_order_acq_rel, memory_order_acquire)) {
        return yin_capture_error(out, cap, "busy");
    }
    if (!a.lock || xSemaphoreTake(a.lock, pdMS_TO_TICKS(100)) != pdTRUE) {
        atomic_store_explicit(&s_wav_io_users, 0, memory_order_release);
        return yin_capture_error(out, cap, "busy");
    }
    /* With the lease, IO/control code cannot retain a local in-flight read or
     * close behind cleared global fields, or start a new file operation. */
    if (!file_engine_idle()) {
        atomic_store_explicit(&s_wav_io_users, 0, memory_order_release);
        xSemaphoreGive(a.lock);
        return yin_capture_error(out, cap, "busy");
    }
    char path[APP_PATH_MAX];
    app_store_path(PM_REC, name, path, sizeof(path));
    uint32_t rate = 0, data_bytes = 0;
    uint8_t channels = 0;
    FILE *f = wav_only ? wav_open(path, &rate, &channels, &data_bytes) : fopen(path, "rb");
    const char *error = NULL;
    int length = 0;
    if (!f) {
        error = wav_only ? "not_pcm16_wav" : "open_failed";
        goto done;
    }
    long data_at = ftell(f), end = -1;
    if (data_at < 0 || fseek(f, 0, SEEK_END) || (end = ftell(f)) < data_at ||
        (uint64_t)end > UINT32_MAX) {
        error = "file_size";
        goto done;
    }
    const char *extension = strrchr(name, '.');
    uint32_t format = !strcmp(extension, ".wav") ? 1 : !strcmp(extension, ".mp3") ? 3 : 2;
    if (info) {
        int n;
        if (wav_only) {
            n = snprintf(out, cap,
                "{\"ok\":true,\"name\":\"%s\",\"file_bytes\":%lu,\"data_offset\":%lu,"
                "\"data_bytes\":%lu,\"rate\":%lu,\"channels\":%u,\"bits\":16,"
                "\"format\":\"wav_pcm16le\",\"header\":\"WAV1\",\"header_bytes\":32,"
                "\"chunk_max\":480,\"version\":1}", name, (unsigned long)end,
                (unsigned long)data_at, (unsigned long)data_bytes, (unsigned long)rate, channels);
        } else {
            const char *format_name = format == 1 ? "wav" : format == 2 ? "ogg_opus" : "mp3";
            n = snprintf(out, cap,
                "{\"ok\":true,\"name\":\"%s\",\"file_bytes\":%lu,\"format\":\"%s\","
                "\"format_id\":%lu,"
                "\"header\":\"AUD1\",\"header_bytes\":32,\"chunk_max\":480,\"version\":1}",
                name, (unsigned long)end, format_name, (unsigned long)format);
        }
        length = n > 0 && (size_t)n < cap ? n : 0;
    } else {
        if (offset > (uint32_t)end || bytes > (uint32_t)end - offset) {
            error = "range";
            goto done;
        }
        if (fseek(f, (long)offset, SEEK_SET)) {
            error = "seek_failed";
            goto done;
        }
        uint8_t *response = (uint8_t *)out;
        if (fread(response + WAV_DIAG_HEADER, 1, bytes, f) != bytes) {
            error = "short_read";
            goto done;
        }
        memcpy(response, wav_only ? "WAV1" : "AUD1", 4);
        const uint32_t header[] = {(uint32_t)end, offset, bytes,
            wav_only ? rate : format, wav_only ? channels : 1, wav_only ? 16 : WAV_DIAG_HEADER, wav_only ? 1 : 0};
        for (unsigned i = 0; i < sizeof(header) / sizeof(header[0]); ++i) {
            yin_capture_le32(response + 4 + i * 4, header[i]);
        }
        length = (int)(WAV_DIAG_HEADER + bytes);
    }
 done:
    if (f && fclose(f)) {
        error = "close_failed";
    }
    if (error) {
        length = yin_capture_error(out, cap, error);
    }
    atomic_store_explicit(&s_wav_io_users, 0, memory_order_release);
    xSemaphoreGive(a.lock);
    return length;
}

int app_audio_wav_diag(const char *command, char *out, size_t cap)
{
    return file_diag(command, out, cap, true);
}

int app_audio_file_diag(const char *command, char *out, size_t cap)
{
    return file_diag(command, out, cap, false);
}

/* Up to FRAME samples of the playing file at 48 kHz into mix. */
static void play_mix(int32_t *mix)
{
    xSemaphoreTake(a.lock, portMAX_DELAY);
    if (!atomic_load(&a.play_ready) || atomic_load(&a.play_flush) || a.read_gen != a.play_gen) {
        xSemaphoreGive(a.lock);
        return;
    }
    const unsigned generation = atomic_load(&a.play_gen);
    const uint8_t channels = a.play_ch;
    xSemaphoreGive(a.lock);
    EXT_RAM_BSS_ATTR static int16_t raw[2048], mono[1024], up[FRAME * 8];
    while (a.play_fifo.count < FRAME) {
        size_t want = (size_t)channels * 2 * 512;
        size_t n = xStreamBufferReceive(a.play_sb, raw, want, 0);
        if (n == 0) {
            break;
        }
        int frames = (int)(n / 2 / channels);
        for (int i = 0; i < frames; i++) {
            mono[i] = channels == 1 ? raw[i] : (int16_t)((raw[2 * i] + raw[2 * i + 1]) / 2);
        }
        fifo_put(&a.play_fifo, up, rs_run(&a.rs_play, mono, frames, up, FRAME * 8));
    }
    EXT_RAM_BSS_ATTR static int16_t out[FRAME];
    int got = fifo_get(&a.play_fifo, out, FRAME);
    for (int i = 0; i < got; i++) {
        mix[i] += out[i];
    }
    xTaskNotifyGive(a.io_task);
    xSemaphoreTake(a.lock, portMAX_DELAY);
    if (generation == atomic_load(&a.play_gen)) {
        a.play_frames_out += got;
        if (got == 0 && a.eof_gen == generation && !atomic_load(&a.play_flush) && xStreamBufferIsEmpty(a.play_sb)) {
            a.playing = false;
            a.playing_name[0] = 0;
        }
    }
    xSemaphoreGive(a.lock);
}

/* Audio task: after a file change, nothing of the old one is played. */
static void play_flush(void)
{
    if (!atomic_load(&a.play_flush)) {
        return;
    }
    xSemaphoreTake(a.lock, portMAX_DELAY);
    EXT_RAM_BSS_ATTR static uint8_t junk[512];
    while (xStreamBufferReceive(a.play_sb, junk, sizeof(junk), 0) > 0) {
    }
    a.play_fifo.count = 0;
    rs_init(&a.rs_play, a.play_rate ? a.play_rate : RATE, RATE);
    atomic_store(&a.play_flush, false);
    xSemaphoreGive(a.lock);
    xTaskNotifyGive(a.io_task);
}

/* Under a.lock: hands a file (or none) to the io task and returns any displaced
 * pending file via *old_out so the caller closes it after releasing a.lock. */
static void play_hand_over(FILE *f, const char *name, bool drive, FILE **old_out, bool *old_drive)
{
    *old_out = a.play_next;
    *old_drive = a.play_next_drive;
    a.play_next = f;
    snprintf(a.play_next_name, sizeof(a.play_next_name), "%s", name ? name : "");
    a.play_next_drive = drive;
    a.play_gen++;
    atomic_store(&a.play_ready, false);
    atomic_store(&a.play_switch, true);
}

/* ---- the engine task --------------------------------------------------------------------- */
static void rec_push(const int16_t *x)
{
    static int16_t out[FRAME / REC_DECIM];
    int n = 0;
    for (int i = 0; i < FRAME; i++) {
        a.rec_acc += x[i];
        if (++a.rec_n == REC_DECIM) {
            out[n++] = (int16_t)(a.rec_acc / REC_DECIM);
            a.rec_acc = a.rec_n = 0;
        }
    }
    const size_t want = (size_t)n * 2;
    a.rec_lost += (uint32_t)(want - xStreamBufferSend(a.rec_sb, out, want, 0));
    a.rec_samples += (uint32_t)n;
    xTaskNotifyGive(a.io_task);
}

static void audio_task(void *arg)
{
    EXT_RAM_BSS_ATTR static int16_t in[FRAME], out[FRAME];
    EXT_RAM_BSS_ATTR static int32_t mix[FRAME];
    int64_t deadline = esp_timer_get_time();
    for (;;) {
        atomic_fetch_add(&a.loops, 1);
        note_ev_t e;
        while (xQueueReceive(a.notes, &e, 0) == pdTRUE) {
            synth_event(&e);
        }
        step("flush");
        play_flush();
        step("lock");
        xSemaphoreTake(a.lock, portMAX_DELAY);
        usbh_audio_info_t ui;
        usbh_audio_info(&ui);
        bool vol_dirty = a.vol_dirty, mute_dirty = a.mute_dirty;
        a.vol_dirty = a.mute_dirty = false;
        uint8_t volume = a.volume;
        bool muted = a.muted;
        if (a.tone_pending) {
            a.tone.inc = a.tone_req_inc;
            a.tone.vel = a.tone_req_vel;
            a.tone_left = a.tone_req_left;
            a.tone_pending = false;
        }
        if (a.tuner_reset) {
            memset(a.tune_buf, 0, sizeof(a.tune_buf));
            a.tune_acc = a.tune_n = a.tune_new = 0;
            a.tune_hz10 = 0;
            a.tune_cents = 0;
            a.tune_note = a.tune_octave = 0;
            a.tune_heard = 0;
            a.snap_tune_hz10 = 0;
            a.snap_tune_cents = 0;
            a.snap_tune_note = a.snap_tune_octave = 0;
            a.tuner_reset = false;
        }
        bool need_in = a.recording || a.monitoring || a.tuning;
        bool discard_mic_backlog = a.monitoring && !a.recording && !a.tuning;
        bool use_usb_in = a.monitoring ? a.monitor_from == PSRC_USB && ui.mic : ui.mic;
        usb_forget(ui.spk, ui.mic);
        if (a.monitoring && (!ui.spk || a.spk_err != ESP_OK)) {
            a.monitoring = false; /* the headset went away or refused to open */
        }
        bool playing = a.playing, recording = a.recording, monitoring = a.monitoring, tuning = a.tuning;
        xSemaphoreGive(a.lock);

        if (!ui.spk && a.spk_open) {
            usbh_spk_close();
            a.spk_open = false;
        }
        if ((!ui.mic || !use_usb_in) && a.mic_open) {
            usbh_mic_close();
            a.mic_open = false;
            a.mic_fifo.count = 0;
        }
        if (vol_dirty && a.codec) {
            esp_codec_dev_set_out_vol(a.codec, volume);
        }
        if ((vol_dirty || mute_dirty) && a.spk_open) {
            usbh_spk_volume(volume, muted);
        }

        memset(mix, 0, sizeof(mix));
        bool sound = synth_mix(mix);
        if (playing) {
            play_mix(mix);
            sound = true;
        }
        bool used_usb_in = false;
        if (need_in) {
            if (use_usb_in && usb_mic_ready()) {
                used_usb_in = true;
                step("usb in");
                read_usb(in, discard_mic_backlog);
            } else {
                step("board in");
                read_board(in);
            }
            meter(in);
            if (recording) {
                /* a stop during the read closes the file: this frame must not follow it */
                xSemaphoreTake(a.lock, portMAX_DELAY);
                if (a.recording) {
                    rec_push(in);
                }
                xSemaphoreGive(a.lock);
            }
            if (tuning) {
                tune_feed(in);
                xSemaphoreTake(a.lock, portMAX_DELAY);
                if (a.tuning && !a.tuner_reset) {
                    a.snap_tune_hz10 = a.tune_hz10;
                    a.snap_tune_cents = a.tune_cents;
                    a.snap_tune_note = a.tune_note;
                    a.snap_tune_octave = a.tune_octave;
                }
                xSemaphoreGive(a.lock);
            }
            if (monitoring) {
                if (ui.spk && usb_spk_ready()) {
                    for (int i = 0; i < FRAME; i++) {
                        mix[i] += in[i] * MONITOR_GAIN;
                    }
                    sound = true;
                } else {
                    monitoring = false;
                    xSemaphoreTake(a.lock, portMAX_DELAY);
                    a.monitoring = false;
                    xSemaphoreGive(a.lock);
                }
            }
        }
        bool spk_ready_now = false;
        if (sound && ui.spk) {
            spk_ready_now = usb_spk_ready();
            if (spk_ready_now) {
                usbh_audio_info(&ui);
            }
        }
        xSemaphoreTake(a.lock, portMAX_DELAY);
        a.source = used_usb_in ? PSRC_USB : (use_usb_in && atomic_load(&a.mic_err) == ESP_OK ? PSRC_USB : PSRC_BOARD);
        xSemaphoreGive(a.lock);
        bool active = need_in || sound;
        if (sound) {
            float g = spk_ready_now && !ui.spk_volume ? volume / 100.f : 1.f;
            for (int i = 0; i < FRAME; i++) {
                out[i] = muted ? 0 : clip16((int32_t)(mix[i] * g));
            }
            if (!need_in) {
                meter(out);
            }
            step("usb out");
            if (spk_ready_now && write_usb(out)) {
                if (a.codec) {
                    codec_mute(true);
                }
            } else if (monitoring) {
                /* Never route monitored board mic audio to the board speaker (howl). */
                xSemaphoreTake(a.lock, portMAX_DELAY);
                a.monitoring = false;
                xSemaphoreGive(a.lock);
                if (a.codec) {
                    codec_mute(true);
                }
            } else {
                step("board out");
                write_board(out);
            }
        } else if (a.codec) {
            step("mute");
            codec_mute(true);
        }
        int64_t now = esp_timer_get_time();
        if (!active) {
            a.level = 0;
            if (now - a.idle_since > IDLE_CLOSE_US) {
                step("usb close");
                usb_close();
                memset(a.wave_ring, 0, sizeof(a.wave_ring));
                step("idle");
                ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
                deadline = esp_timer_get_time();
                a.idle_since = deadline;
                continue; /* `now` predates the sleep: pacing with it would sleep as long again */
            }
        } else {
            a.idle_since = now;
        }
        step("pace");
        /* blocking I/O paces the loop; otherwise keep to 10 ms frames */
        deadline += FRAME_US;
        if (deadline - now > 2 * FRAME_US) {
            vTaskDelay(pdMS_TO_TICKS((deadline - now) / 1000 - FRAME_US / 1000));
        } else if (now - deadline > 100000) {
            deadline = now;
        }
    }
}

static void wake(void)
{
    xTaskNotifyGive(a.task);
}

/* ---- platform ------------------------------------------------------------------------------- */
static void f_volume(void *ctx, uint8_t vol)
{
    if (!a.lock) {
        return;
    }
    xSemaphoreTake(a.lock, portMAX_DELAY);
    a.volume = vol > 100 ? 100 : vol;
    a.vol_dirty = true;
    xSemaphoreGive(a.lock);
    wake();
}

static void f_mute(void *ctx, bool muted)
{
    if (!a.lock) {
        return;
    }
    xSemaphoreTake(a.lock, portMAX_DELAY);
    a.muted = muted;
    a.mute_dirty = true;
    xSemaphoreGive(a.lock);
    wake();
}

static bool f_rec_start(void *ctx)
{
    for (int i = 0; i < 300 && atomic_load(&a.rec_close); i++) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    wav_io_enter();
    uint32_t total, free_kb;
    app_store_info(&total, &free_kb);
    char name[APP_FILE_NAME], path[APP_PATH_MAX];
    xSemaphoreTake(a.lock, portMAX_DELAY);
    bool busy = a.rec_f != NULL;
    xSemaphoreGive(a.lock);
    if (!app_store_ok() || atomic_load(&s_import.active) || !total || free_kb < REC_MIN_FREE_KB ||
        busy || atomic_load(&a.rec_close) ||
        !app_store_new_name(PM_REC, name, sizeof(name))) {
        wav_io_leave();
        return false;
    }
    app_store_path(PM_REC, name, path, sizeof(path));
    FILE *f = fopen(path, "wb");
    if (!f) {
        wav_io_leave();
        return false;
    }
    xSemaphoreTake(a.lock, portMAX_DELAY);
    if (atomic_load(&s_import.active) || a.rec_f || atomic_load(&a.rec_close)) {
        xSemaphoreGive(a.lock);
        fclose(f);
        unlink(path);
        wav_io_leave();
        return false;
    }
    snprintf(a.rec_path, sizeof(a.rec_path), "%s", path);
    xStreamBufferReset(a.rec_sb);
    a.rec_bytes = a.rec_pcm_samples = 0;
    a.rec_failed = false;
    a.rec_encoder = NULL;
    a.rec_samples = a.rec_lost = 0;
    a.rec_acc = a.rec_n = 0;
    a.rec_f = f;
    a.recording = true;
    xSemaphoreGive(a.lock);
    xTaskNotifyGive(a.io_task);
    wake();
    wav_io_leave();
    return true;
}

static void f_rec_stop(void *ctx)
{
    wav_io_enter();
    xSemaphoreTake(a.lock, portMAX_DELAY);
    bool was = a.recording && a.rec_f != NULL;
    a.recording = false;
    if (was) {
        atomic_store(&a.rec_close, true);
    }
    xSemaphoreGive(a.lock);
    if (was) {
        xTaskNotifyGive(a.io_task);
    }
    wav_io_leave();
}

static bool f_play_start(void *ctx, app_media_t kind, const char *name)
{
    if (!name || !name[0] || strlen(name) >= (kind == PM_REC ? APP_FILE_NAME : sizeof(a.playing_name))) {
        return false;
    }
    if (kind == PM_REC) {
        if (name[0] == '.' || strchr(name, '/') || strchr(name, '\\') || strstr(name, "..")) {
            return false;
        }
    } else {
        if (name[0] == '/' || strchr(name, '\\')) {
            return false;
        }
        for (const char *p = name; *p;) {
            const char *slash = strchr(p, '/');
            size_t seg = slash ? (size_t)(slash - p) : strlen(p);
            if (seg == 0 || (seg == 1 && p[0] == '.') || (seg == 2 && p[0] == '.' && p[1] == '.')) {
                return false;
            }
            p = slash ? slash + 1 : p + seg;
        }
    }
    const char *base = strrchr(name, '/');
    base = base ? base + 1 : name;
    if (!base[0] || strlen(base) >= sizeof(a.play_next_name)) {
        return false;
    }
    const int64_t t0 = esp_timer_get_time();
    /* A recording just stopped is still writing its final Ogg page. */
    for (int i = 0; i < 300 && atomic_load(&a.rec_close); i++) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    wav_io_enter();
    if (atomic_load(&s_import.active)) {
        wav_io_leave();
        return false;
    }
    const int64_t t1 = esp_timer_get_time();
    /* The mount prefix is separate from the UI's relative-path limit. */
    char path[APP_PATH_MAX + sizeof(USBH_DRIVE_PATH)];
    bool drive = kind != PM_REC;
    if (drive) {
        usbh_drive_path(name, path, sizeof(path));
    } else {
        app_store_path(PM_REC, name, path, sizeof(path));
    }
#ifdef ESP_PLATFORM
    FILE *f = drive ? drive_fopen(path) : fopen(path, "rb");
#else
    bool ok = !drive || usbh_drive_begin();
    FILE *f = ok ? fopen(path, "rb") : NULL;
    if (drive) {
        usbh_drive_end();
    }
#endif
    if (!f) {
        ESP_LOGW(TAG, "cannot open audio file %s", path);
        wav_io_leave();
        return false;
    }
    const int64_t t2 = esp_timer_get_time();
    xSemaphoreTake(a.lock, portMAX_DELAY);
    if (atomic_load(&s_import.active)) {
        xSemaphoreGive(a.lock);
        play_fclose(f, drive);
        wav_io_leave();
        return false;
    }
    a.play_total_ms = 0;
    a.play_frames_out = 0;
    snprintf(a.playing_name, sizeof(a.playing_name), "%s", name);
    FILE *old_f = NULL;
    bool old_drive = false;
    play_hand_over(f, base, drive, &old_f, &old_drive);
    a.playing = true;
    xSemaphoreGive(a.lock);
    if (old_f) {
        play_fclose(old_f, old_drive);
    }
    xTaskNotifyGive(a.io_task);
    wake();
    const int64_t t3 = esp_timer_get_time();
    if (t3 - t0 > 100000) {
        ESP_LOGW(TAG, "play start took %lld ms: wait %lld, open %lld, hand over %lld", (t3 - t0) / 1000,
                 (t1 - t0) / 1000, (t2 - t1) / 1000, (t3 - t2) / 1000);
    }
    wav_io_leave();
    return true;
}

static void f_play_stop(void *ctx)
{
    wav_io_enter();
    xSemaphoreTake(a.lock, portMAX_DELAY);
    a.playing = false;
    a.playing_name[0] = 0;
    FILE *old_f = NULL;
    bool old_drive = false;
    play_hand_over(NULL, NULL, false, &old_f, &old_drive);
    xSemaphoreGive(a.lock);
    if (old_f) {
        play_fclose(old_f, old_drive);
    }
    xTaskNotifyGive(a.io_task);
    wav_io_leave();
}

static void f_monitor(void *ctx, bool on, app_route_t from)
{
    usbh_audio_info_t ui;
    usbh_audio_info(&ui);
    xSemaphoreTake(a.lock, portMAX_DELAY);
    /* through the headset only: the board's speaker beside its mic howls */
    a.monitoring = on && ui.spk;
    a.monitor_from = (uint8_t)from;
    xSemaphoreGive(a.lock);
    wake();
}

static void f_tuner(void *ctx, bool on)
{
    xSemaphoreTake(a.lock, portMAX_DELAY);
    a.tuning = on;
    a.tuner_reset = true;
    a.snap_tune_hz10 = 0;
    a.snap_tune_cents = 0;
    a.snap_tune_note = a.snap_tune_octave = 0;
    xSemaphoreGive(a.lock);
    wake();
}

static void f_synth_note(void *ctx, uint8_t note, uint8_t velocity, bool on)
{
    note_ev_t e = {.note = note, .vel = velocity ? velocity : 100, .on = on && velocity != 0};
    xQueueSend(a.notes, &e, 0);
    wake();
}

static void f_synth_wave(void *ctx, app_wave_t wave)
{
    if (!a.lock) {
        return;
    }
    xSemaphoreTake(a.lock, portMAX_DELAY);
    a.wave = (uint8_t)(wave < PW__COUNT ? wave : PW_SINE);
    xSemaphoreGive(a.lock);
}

static void f_tone(void *ctx, uint16_t hz, uint16_t ms, uint8_t vol)
{
    if (!a.lock) {
        return;
    }
    xSemaphoreTake(a.lock, portMAX_DELAY);
    a.tone_req_inc = (uint32_t)(hz * 4294967296.0 / RATE);
    a.tone_req_vel = vol / 255.f * 0.5f;
    a.tone_req_left = (int32_t)ms * (RATE / 1000);
    a.tone_pending = true;
    xSemaphoreGive(a.lock);
    wake();
}

void app_audio_bind(app_platform_t *pf)
{
    pf->audio_volume = f_volume;
    pf->audio_mute = f_mute;
    pf->rec_start = f_rec_start;
    pf->rec_stop = f_rec_stop;
    pf->play_start = f_play_start;
    pf->play_stop = f_play_stop;
    pf->monitor = f_monitor;
    pf->tuner = f_tuner;
    pf->synth_note = f_synth_note;
    pf->synth_wave = f_synth_wave;
    pf->tone = f_tone;
}

void app_audio_snapshot(app_snapshot_t *out)
{
    usbh_audio_info_t ui;
    usbh_audio_info(&ui);
    out->usb_mic = ui.mic;
    out->usb_spk = ui.spk;
    if (!a.lock) {
        return;
    }
    xSemaphoreTake(a.lock, portMAX_DELAY);
    out->volume = a.volume;
    out->muted = a.muted;
    out->source = (a.recording || a.monitoring) ? a.source
                                                : (ui.mic && atomic_load(&a.mic_err) == ESP_OK ? PSRC_USB : PSRC_BOARD);
    out->sink = ui.spk && atomic_load(&a.spk_err) == ESP_OK ? PSRC_USB : PSRC_BOARD;
    out->level = atomic_load(&a.level);
    int head = atomic_load(&a.wave_head);
    for (int i = 0; i < APP_WAVE; i++) {
        out->wave[i] = a.wave_ring[(head + i) % APP_WAVE];
    }
    out->recording = a.recording;
    out->playing = a.playing;
    out->monitoring = a.monitoring;
    out->tuning = a.tuning;
    out->rec_ms = a.rec_samples / (REC_RATE / 1000);
    out->play_ms = (uint32_t)(a.play_frames_out * 1000 / RATE);
    out->play_total_ms = a.play_total_ms;
    snprintf(out->playing_name, sizeof(out->playing_name), "%s", a.playing_name);
    out->tune_hz10 = a.snap_tune_hz10;
    out->tune_cents = a.snap_tune_cents;
    out->tune_note = a.snap_tune_note;
    out->tune_octave = a.snap_tune_octave;
    out->synth_wave = atomic_load(&a.wave);
    xSemaphoreGive(a.lock);
}

void app_audio_debug(uint32_t *loops, const char **step_out)
{
    *loops = atomic_load(&a.loops);
    const char *s = atomic_load(&a.step);
    *step_out = s ? s : "none";
}

void app_audio_probe(float *peak_hz, float *rms)
{
    EXT_RAM_BSS_ATTR static float x[TUNE_W];
    memcpy(x, a.tune_buf + TUNE_N - TUNE_W, sizeof(x)); /* torn at worst: a test reading */
    float e = 0, best = 0;
    for (int j = 0; j < TUNE_W; j++) {
        e += x[j] * x[j];
    }
    *rms = sqrtf(e / TUNE_W);
    *peak_hz = 0;
    for (int f = 60; f <= 1200; f += 2) {
        const float c = 2.f * cosf(2.f * (float)M_PI * f / REC_RATE);
        float s1 = 0, s2 = 0;
        for (int j = 0; j < TUNE_W; j++) {
            const float s0 = x[j] + c * s1 - s2;
            s2 = s1;
            s1 = s0;
        }
        const float p = s1 * s1 + s2 * s2 - c * s1 * s2;
        if (p > best) {
            best = p;
            *peak_hz = (float)f;
        }
    }
}

esp_err_t app_audio_start(void)
{
    a.volume = 70;
    for (int i = 0; i < 256; i++) {
        a.sine[i] = (int16_t)(sinf(i * 2.f * (float)M_PI / 256.f) * 14000.f);
    }
    a.lock = xSemaphoreCreateMutex();
    a.import_lock = xSemaphoreCreateMutex();
    a.import_done = xSemaphoreCreateBinary();
    a.notes = xQueueCreate(32, sizeof(note_ev_t));
    a.mic_fifo.d = heap_caps_malloc(FIFO_N * 2, MALLOC_CAP_SPIRAM);
    a.play_fifo.d = heap_caps_malloc(FIFO_N * 2, MALLOC_CAP_SPIRAM);
    /* FreeRTOS objects default to internal RAM, which cannot spare 128 KB beside Wi-Fi and the USB host. */
    a.rec_sb = xStreamBufferCreateWithCaps(REC_STREAM, 1, MALLOC_CAP_SPIRAM);
    a.play_sb = xStreamBufferCreateWithCaps(PLAY_STREAM, 1, MALLOC_CAP_SPIRAM);
    ESP_RETURN_ON_FALSE(a.lock && a.import_lock && a.import_done && a.notes && a.mic_fifo.d &&
                            a.play_fifo.d && a.rec_sb && a.play_sb, ESP_ERR_NO_MEM,
                        TAG, "buffers");
    a.idle_since = esp_timer_get_time();
    /* above lwIP (18): a late audio frame is an audible gap */
    ESP_RETURN_ON_FALSE(xTaskCreatePinnedToCore(audio_task, "app_audio", 6144, NULL, 19, &a.task, 1) == pdPASS,
                        ESP_ERR_NO_MEM, TAG, "task");
    /* PSRAM stack: codecs need about 40 KB; all encoding and decoding stays
     * here. This task must never write NVS or DMA from its stack. */
    ESP_RETURN_ON_FALSE(xTaskCreatePinnedToCoreWithCaps(io_task, "app_aio", 48 * 1024, NULL, 5, &a.io_task, 1,
                                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) == pdPASS,
                        ESP_ERR_NO_MEM, TAG, "io task");
    return ESP_OK;
}
