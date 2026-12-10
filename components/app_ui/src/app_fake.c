// SPDX-License-Identifier: Apache-2.0
// Fake platform: virtual USB devices that can be plugged in and out, a board
// library, a test-pattern camera, a meter that moves, a small drive and a few
// Wi-Fi networks. Drives the host preview and sim_walk.
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "app_ui.h"

#define LIB_MAX 24
#define NOTE_MAX 512
#define FAKE_DRIVE_FILES 6

typedef struct {
    char name[APP_FILE_NAME];
    uint32_t size, mtime;
    char text[NOTE_MAX];
} lib_item_t;

struct app_fake {
    app_snapshot_t s;
    uint32_t now;
    uint8_t next_addr;
    lib_item_t lib[PM__COUNT][LIB_MAX];
    int n_lib[PM__COUNT];
    int next_index;
    /* camera */
    bool cam_run;
    uint32_t cam_since, lapse_ms;
    uint8_t lapse_every;
    /* audio */
    uint32_t rec_since, play_since;
    uint8_t synth_wave;
    /* drive */
    uint32_t copy_ms;
    /* Wi-Fi */
    uint32_t scan_due, join_due;
    char join_pass[APP_PASS_MAX + 1];
};

static const app_ap_t k_aps[] = {
    {"Espressif", -42, false}, {"Studio 5G", -55, false}, {"Cafe Guest", -67, true},
    {"Lab-IoT", -71, false},   {"实验室超长网络名称5G", -80, false},
};

static const struct {
    uint8_t kind, speed;
    uint16_t vid, pid, ma;
    uint32_t caps;
    uint8_t cls;
    const char *name, *maker;
} k_devs[PK__COUNT] = {
    [PK_KEYBOARD] = {PK_KEYBOARD, PSP_FULL, 0x046d, 0xc31c, 100, PCAP_KEYS | PCAP_MEDIA | PCAP_LEDS, 0x03,
                     "USB Keyboard", "Logitech"},
    [PK_MOUSE] = {PK_MOUSE, PSP_FULL, 0x046d, 0xc077, 100, PCAP_POINTER | PCAP_WHEEL, 0x03, "USB Optical Mouse",
                  "Logitech"},
    [PK_GAMEPAD] = {PK_GAMEPAD, PSP_FULL, 0x045e, 0x028e, 500, PCAP_PAD | PCAP_RUMBLE, 0xFF,
                    "Xbox 360 Controller", "Microsoft"},
    [PK_CAMERA] = {PK_CAMERA, PSP_HIGH, 0x0c45, 0x6366, 200, PCAP_CAM | PCAP_MIC, 0x0E, "USB 2.0 Camera", "Sonix"},
    [PK_AUDIO] = {PK_AUDIO, PSP_FULL, 0x0d8c, 0x0014, 100, PCAP_MIC | PCAP_SPK | PCAP_VOLUME, 0x01,
                  "USB Audio Device", "C-Media"},
    [PK_DRIVE] = {PK_DRIVE, PSP_HIGH, 0x0781, 0x5581, 224, PCAP_DRIVE, 0x08, "Ultra", "SanDisk"},
    [PK_MIDI] = {PK_MIDI, PSP_FULL, 0x0944, 0x0115, 100, PCAP_MIDI, 0x01, "nanoKEY2", "KORG"},
    [PK_HUB] = {PK_HUB, PSP_HIGH, 0x1a40, 0x0101, 100, PCAP_HUB, 0x09, "USB 2.0 Hub", "Terminus"},
    [PK_OTHER] = {PK_OTHER, PSP_FULL, 0x067b, 0x2303, 100, 0, 0xFF, "USB-Serial Controller", "Prolific"},
};

static const char *const k_drive_root[FAKE_DRIVE_FILES] = {"DCIM", "Music", "notes.txt", "photo.jpg", "song.wav",
                                                           "setup.exe"};
static const uint8_t k_drive_type[FAKE_DRIVE_FILES] = {PFT_DIR, PFT_DIR, PFT_TEXT, PFT_IMAGE, PFT_AUDIO, PFT_OTHER};

/* ---- devices ------------------------------------------------------------------------ */
static void restack(app_fake_t *f)
{
    app_snapshot_t *s = &f->s;
    bool hub = false;
    for (int i = 0; i < s->ndev; i++) {
        hub |= s->dev[i].kind == PK_HUB;
    }
    int port = 1;
    for (int i = 0; i < s->ndev; i++) {
        app_dev_t *d = &s->dev[i];
        d->hub_port = hub && d->kind != PK_HUB ? (uint8_t)port++ : 0;
        if (hub && d->kind != PK_HUB) {
            d->speed = d->speed == PSP_HIGH ? PSP_FULL : d->speed;
        } else if (k_devs[d->kind].vid) {
            d->speed = k_devs[d->kind].speed;
        }
    }
    s->bus = s->ndev == 0 ? PB_IDLE : hub ? PB_FULL : PB_HIGH;
    s->dev_gen++;
    s->usb_mic = s->usb_spk = false;
    for (int i = 0; i < s->ndev; i++) {
        s->usb_mic |= (s->dev[i].caps & PCAP_MIC) && s->dev[i].status == PDS_READY;
        s->usb_spk |= (s->dev[i].caps & PCAP_SPK) && s->dev[i].status == PDS_READY;
    }
    s->sink = s->usb_spk ? PSRC_USB : PSRC_BOARD;
    if (s->drive == PDRV_NONE || s->drive == PDRV_READY) {
        bool drive = false;
        for (int i = 0; i < s->ndev; i++) {
            drive |= s->dev[i].kind == PK_DRIVE;
        }
        s->drive = drive ? PDRV_READY : PDRV_NONE;
        snprintf(s->drive_label, sizeof(s->drive_label), "%s", drive ? "SANDISK" : "");
        s->drive_total_mb = drive ? 29800 : 0;
        s->drive_free_mb = drive ? 21450 : 0;
        s->drive_gen++;
    }
}

bool app_fake_plug(app_fake_t *f, app_kind_t kind, bool in, uint32_t now)
{
    app_snapshot_t *s = &f->s;
    f->now = now;
    if (!in) {
        int j = 0;
        for (int i = 0; i < s->ndev; i++) {
            if (kind != PK_NONE && s->dev[i].kind != kind) {
                s->dev[j++] = s->dev[i];
            }
        }
        s->ndev = (uint8_t)j;
        restack(f);
        return true;
    }
    if (kind <= PK_NONE || kind >= PK__COUNT || s->ndev >= APP_DEVS) {
        return false;
    }
    app_dev_t *d = &s->dev[s->ndev++];
    memset(d, 0, sizeof(*d));
    if (f->next_addr == 0) {
        f->next_addr = 1;
    }
    d->addr = f->next_addr++;
    d->kind = k_devs[kind].kind;
    d->speed = k_devs[kind].speed;
    d->status = kind == PK_OTHER ? PDS_UNSUPPORTED : PDS_READY;
    d->reason = kind == PK_OTHER ? PDR_CLASS : PDR_NONE;
    d->vid = k_devs[kind].vid;
    d->pid = k_devs[kind].pid;
    d->ma = k_devs[kind].ma;
    d->bcd_usb = 0x0200;
    d->caps = k_devs[kind].caps;
    d->n_ifaces = kind == PK_CAMERA ? 4 : kind == PK_AUDIO ? 3 : 1;
    d->n_classes = 1;
    d->classes[0] = k_devs[kind].cls;
    if (kind == PK_CAMERA) {
        d->classes[d->n_classes++] = 0x01;
    }
    snprintf(d->name, sizeof(d->name), "%s", k_devs[kind].name);
    snprintf(d->maker, sizeof(d->maker), "%s", k_devs[kind].maker);
    restack(f);
    return true;
}

/* ---- library ------------------------------------------------------------------------ */
static const char k_prefix[PM__COUNT] = {'P', 'R', 'N', 'L'};
static const char *const k_ext[PM__COUNT] = {".jpg", ".wav", ".txt", ""};

static lib_item_t *lib_add(app_fake_t *f, app_media_t kind, uint32_t size)
{
    if (f->n_lib[kind] >= LIB_MAX) {
        return NULL;
    }
    lib_item_t *it = &f->lib[kind][f->n_lib[kind]++];
    memset(it, 0, sizeof(*it));
    snprintf(it->name, sizeof(it->name), "%c%04d%s", k_prefix[kind], ++f->next_index, k_ext[kind]);
    it->size = size;
    it->mtime = 1794470400u + (uint32_t)f->next_index * 3700u; /* Nov 2026 */
    f->s.n_media[kind] = (uint16_t)f->n_lib[kind];
    f->s.media_gen++;
    return it;
}

static lib_item_t *lib_find(app_fake_t *f, app_media_t kind, const char *name)
{
    for (int i = 0; i < f->n_lib[kind]; i++) {
        if (strcmp(f->lib[kind][i].name, name) == 0) {
            return &f->lib[kind][i];
        }
    }
    return NULL;
}

/* ---- pictures ---------------------------------------------------------------------- */
static uint16_t c565(int r, int g, int b)
{
    r = r < 0 ? 0 : r > 255 ? 255 : r;
    g = g < 0 ? 0 : g > 255 ? 255 : g;
    b = b < 0 ? 0 : b > 255 ? 255 : b;
    return (uint16_t)(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3));
}

static void paint(pg_t *g, prect_t r, uint32_t seed, int phase, bool mirror)
{
    prect_t c = prect_intersect(g->clip, r);
    int hue = (int)(seed * 47 % 360);
    for (int y = c.y; y < c.y + c.h; y++) {
        uint16_t *row = g->px + (size_t)y * g->stride;
        int vy = (y - r.y) * 255 / (r.h ? r.h : 1);
        for (int x = c.x; x < c.x + c.w; x++) {
            int vx = (x - r.x) * 255 / (r.w ? r.w : 1);
            if (mirror) {
                vx = 255 - vx;
            }
            int sky = vy < 150;
            int rr = sky ? 40 + vx / 6 : 30 + (hue % 120) + vy / 8;
            int gg = sky ? 70 + vy / 3 : 60 + vx / 5;
            int bb = sky ? 140 + vy / 2 : 40;
            /* a moving sun */
            int sx = (phase * 3) % 255, dx = vx - sx, dy = vy - 70;
            if (dx * dx + dy * dy < 500) {
                rr = 255, gg = 200, bb = 90;
            }
            row[x] = c565(rr, gg, bb);
        }
    }
}

/* ---- platform callbacks -------------------------------------------------------------- */
static void f_snapshot(void *ctx, app_snapshot_t *out)
{
    app_fake_t *f = ctx;
    app_snapshot_t *s = &f->s;
    uint32_t t = f->now;
    bool moving = s->recording || s->monitoring || s->tuning || s->playing;
    if (moving) {
        for (int i = 0; i < APP_WAVE; i++) {
            float v = 0.5f + 0.45f * sinf((t / 90.f) + i * 0.55f) * sinf(t / 700.f + i * 0.13f);
            s->wave[i] = (uint8_t)(v * 100);
        }
        s->level = s->wave[APP_WAVE - 1];
    } else {
        memset(s->wave, 0, sizeof(s->wave));
        s->level = 0;
    }
    if (s->recording) {
        s->rec_ms = t - f->rec_since;
    }
    if (s->playing) {
        s->play_ms = t - f->play_since;
        if (s->play_ms >= s->play_total_ms) {
            s->playing = false;
            s->playing_name[0] = 0;
        }
    }
    if (s->tuning) {
        float cents = 18.f * sinf(t / 1500.f);
        s->tune_hz10 = (uint16_t)(1100.f * powf(2.f, cents / 1200.f));
        s->tune_cents = (int8_t)cents;
        s->tune_note = 9;
        s->tune_octave = 2;
    }
    s->synth_wave = f->synth_wave;
    *out = *s;
}

static void f_haptic(void *ctx)
{
    (void)ctx;
}

static void f_rumble(void *ctx, uint8_t dev, uint8_t strength, uint16_t ms)
{
    (void)ctx;
    (void)dev;
    (void)strength;
    (void)ms;
}

static void f_brightness(void *ctx, uint8_t pct)
{
    ((app_fake_t *)ctx)->s.brightness = pct;
}

static void f_camera_run(void *ctx, bool on)
{
    app_fake_t *f = ctx;
    f->cam_run = on;
    f->cam_since = f->now;
    f->s.cam = on ? PCAM_STARTING : PCAM_NONE;
    if (!on) {
        f->s.lapse_on = false;
    }
}

static void f_camera_stream(void *ctx, int index)
{
    app_fake_t *f = ctx;
    static const uint16_t k_w[3] = {640, 1280, 320}, k_h[3] = {480, 720, 240};
    int idx = index % 3;
    if (idx < 0) {
        idx += 3;
    }
    f->s.cam_stream = (uint8_t)idx;
    f->s.cam_w = k_w[f->s.cam_stream];
    f->s.cam_h = k_h[f->s.cam_stream];
}

static bool f_camera_picture(void *ctx, pg_t *g, prect_t r, bool mirror)
{
    app_fake_t *f = ctx;
    if (f->s.cam != PCAM_LIVE) {
        return false;
    }
    paint(g, r, 3, (int)(f->s.cam_gen * 33u / 40u), mirror); /* the picture changes with its frame */
    return true;
}

static bool f_camera_shoot(void *ctx, bool mirror)
{
    (void)mirror;
    app_fake_t *f = ctx;
    return f->s.nand_ok && lib_add(f, PM_PHOTO, 86000) != NULL;
}

static void f_camera_lapse(void *ctx, bool on, uint8_t every_s)
{
    app_fake_t *f = ctx;
    if (on && !f->s.lapse_on) {
        lib_add(f, PM_LAPSE, 0);
        f->s.lapse_frames = 0;
        f->lapse_ms = f->now;
    }
    f->s.lapse_on = on;
    f->lapse_every = every_s;
}

static int f_media_list(void *ctx, app_media_t kind, app_file_t *out, int max, int offset)
{
    app_fake_t *f = ctx;
    if ((unsigned)kind >= PM__COUNT || !out || max <= 0 || offset < 0) {
        return 0;
    }
    int n = 0;
    for (int i = f->n_lib[kind] - 1 - offset; i >= 0 && n < max; i--, n++) {
        const lib_item_t *it = &f->lib[kind][i];
        snprintf(out[n].name, sizeof(out[n].name), "%s", it->name);
        out[n].size = it->size;
        out[n].mtime = it->mtime;
        out[n].type = kind == PM_PHOTO ? PFT_IMAGE : kind == PM_REC ? PFT_AUDIO : kind == PM_NOTE ? PFT_TEXT : PFT_DIR;
    }
    return n;
}

static bool f_media_picture(void *ctx, app_media_t kind, const char *name, int frame, pg_t *g, prect_t r)
{
    app_fake_t *f = ctx;
    if ((unsigned)kind >= PM__COUNT || !name || !lib_find(f, kind, name)) {
        return false;
    }
    uint32_t seed = 0;
    for (const char *p = name; *p; p++) {
        seed = seed * 31 + (uint8_t)*p;
    }
    paint(g, r, seed, frame * 6 + (int)(seed % 40), false);
    return true;
}

static bool f_media_delete(void *ctx, app_media_t kind, const char *name)
{
    app_fake_t *f = ctx;
    if ((unsigned)kind >= PM__COUNT || !name) {
        return false;
    }
    lib_item_t *it = lib_find(f, kind, name);
    if (!it) {
        return false;
    }
    int i = (int)(it - f->lib[kind]);
    memmove(it, it + 1, sizeof(*it) * (size_t)(f->n_lib[kind] - i - 1));
    f->n_lib[kind]--;
    f->s.n_media[kind] = (uint16_t)f->n_lib[kind];
    f->s.media_gen++;
    return true;
}

static bool f_note_save(void *ctx, const char *name, const char *text, char *saved, int cap)
{
    app_fake_t *f = ctx;
    if (!text || !saved || cap <= 0) {
        return false;
    }
    lib_item_t *it = name && name[0] ? lib_find(f, PM_NOTE, name) : NULL;
    if (!it) {
        it = lib_add(f, PM_NOTE, 0);
    }
    if (!it) {
        return false;
    }
    snprintf(it->text, sizeof(it->text), "%s", text);
    it->size = (uint32_t)strlen(it->text);
    snprintf(saved, (size_t)cap, "%s", it->name);
    f->s.media_gen++;
    return true;
}

static int f_note_load(void *ctx, const char *name, char *buf, int cap)
{
    if (!name || !buf || cap <= 0) {
        return -1;
    }
    lib_item_t *it = lib_find(ctx, PM_NOTE, name);
    if (!it) {
        return -1;
    }
    int n = snprintf(buf, (size_t)cap, "%s", it->text);
    return n < 0 ? -1 : n >= cap ? cap - 1 : n;
}

static bool f_drawing_save(void *ctx, const uint16_t *px, int w, int h, int stride)
{
    (void)px;
    (void)w;
    (void)h;
    (void)stride;
    return lib_add(ctx, PM_PHOTO, 52000) != NULL;
}

static void f_volume(void *ctx, uint8_t vol)
{
    ((app_fake_t *)ctx)->s.volume = vol;
}

static void f_mute(void *ctx, bool muted)
{
    ((app_fake_t *)ctx)->s.muted = muted;
}

static bool f_rec_start(void *ctx)
{
    app_fake_t *f = ctx;
    if (!f->s.usb_mic || !f->s.nand_ok) {
        return false;
    }
    f->s.recording = true;
    f->rec_since = f->now;
    f->s.source = PSRC_USB;
    return true;
}

static void f_rec_stop(void *ctx)
{
    app_fake_t *f = ctx;
    if (f->s.recording) {
        f->s.recording = false;
        lib_add(f, PM_REC, f->now - f->rec_since);
    }
}

static bool f_play_start(void *ctx, app_media_t kind, const char *name)
{
    app_fake_t *f = ctx;
    uint32_t total = 42000;
    if (kind == PM_REC) {
        lib_item_t *it = lib_find(f, PM_REC, name);
        if (!it) {
            return false;
        }
        total = it->size ? it->size : 1000;
    }
    f->s.playing = true;
    f->s.play_ms = 0;
    f->s.play_total_ms = total;
    f->play_since = f->now;
    f->s.sink = f->s.usb_spk ? PSRC_USB : PSRC_BOARD;
    snprintf(f->s.playing_name, sizeof(f->s.playing_name), "%s", name);
    return true;
}

static void f_play_stop(void *ctx)
{
    app_fake_t *f = ctx;
    f->s.playing = false;
    f->s.playing_name[0] = 0;
}

static void f_monitor(void *ctx, bool on, app_route_t from)
{
    app_fake_t *f = ctx;
    f->s.monitoring = on && f->s.usb_spk;
    f->s.source = (uint8_t)from;
}

static void f_tuner(void *ctx, bool on)
{
    app_fake_t *f = ctx;
    f->s.tuning = on;
    f->s.source = f->s.usb_mic ? PSRC_USB : PSRC_BOARD;
    if (!on) {
        f->s.tune_hz10 = 0;
    }
}

static void f_synth_note(void *ctx, uint8_t note, uint8_t vel, bool on)
{
    (void)ctx;
    (void)note;
    (void)vel;
    (void)on;
}

static void f_synth_wave(void *ctx, app_wave_t wave)
{
    ((app_fake_t *)ctx)->synth_wave = (uint8_t)wave;
}

static int f_drive_list(void *ctx, const char *dir, app_file_t *out, int max, int offset)
{
    app_fake_t *f = ctx;
    if (f->s.drive != PDRV_READY) {
        return -1;
    }
    if (!dir || !out || max <= 0 || offset < 0) {
        return 0;
    }
    int n = 0;
    if (!dir[0]) {
        for (int i = offset; i < FAKE_DRIVE_FILES && n < max; i++, n++) {
            snprintf(out[n].name, sizeof(out[n].name), "%s", k_drive_root[i]);
            out[n].type = k_drive_type[i];
            out[n].size = k_drive_type[i] == PFT_DIR ? 0 : 1800u * 1024u * (uint32_t)(i + 1);
            out[n].mtime = 0;
        }
        return n;
    }
    for (int i = offset; i < 9 && n < max; i++, n++) {
        bool music = strcmp(dir, "Music") == 0;
        snprintf(out[n].name, sizeof(out[n].name), music ? "Track %02d.wav" : "IMG_%04d.JPG", i + 1);
        out[n].type = music ? PFT_AUDIO : PFT_IMAGE;
        out[n].size = 2400u * 1024u + (uint32_t)i * 77777u;
        out[n].mtime = 0;
    }
    return n;
}

static bool f_drive_picture(void *ctx, const char *path, pg_t *g, prect_t r)
{
    (void)ctx;
    paint(g, r, (uint32_t)strlen(path) * 13u, 20, false);
    return true;
}

static int f_drive_text(void *ctx, const char *path, char *buf, int cap)
{
    (void)ctx;
    (void)path;
    return snprintf(buf, (size_t)cap, "%s",
                    "Shopping list\n- milk\n- eggs\n- USB-C to A adapter\n\nPLUG reads FAT and exFAT drives, "
                    "long file names in UTF-8 and GBK.\n中文文件名也能显示。");
}

static bool f_drive_copy(void *ctx)
{
    app_fake_t *f = ctx;
    if (f->s.drive != PDRV_READY) {
        return false;
    }
    f->s.copy_done = 0;
    f->s.copy_total = (uint16_t)(f->n_lib[PM_PHOTO] + f->n_lib[PM_REC] + f->n_lib[PM_NOTE] + f->n_lib[PM_LAPSE]);
    f->s.copy = f->s.copy_total ? PCOPY_RUNNING : PCOPY_DONE;
    f->copy_ms = f->now;
    return true;
}

static void f_wifi_scan(void *ctx)
{
    app_fake_t *f = ctx;
    f->s.wifi_scanning = true;
    f->scan_due = f->now + 700;
    if (f->scan_due == 0) {
        f->scan_due = 1;
    }
}

static int f_wifi_list(void *ctx, app_ap_t *out, int max)
{
    (void)ctx;
    if (!out || max <= 0) {
        return 0;
    }
    int n = (int)(sizeof(k_aps) / sizeof(k_aps[0]));
    n = n < max ? n : max;
    memcpy(out, k_aps, sizeof(k_aps[0]) * (size_t)n);
    return n;
}

static void f_wifi_join(void *ctx, const char *ssid, const char *password)
{
    app_fake_t *f = ctx;
    snprintf(f->s.join_ssid, sizeof(f->s.join_ssid), "%s", ssid ? ssid : "");
    snprintf(f->join_pass, sizeof(f->join_pass), "%s", password ? password : "");
    f->s.join = PJ_TRYING;
    f->s.join_gen++;
    f->join_due = f->now + 1200;
    if (f->join_due == 0) {
        f->join_due = 1;
    }
}

static void f_wifi_forget(void *ctx)
{
    app_fake_t *f = ctx;
    f->s.ssid[0] = f->s.ip[0] = 0;
    f->s.wifi_connected = false;
    f->s.join = PJ_IDLE;
    f->s.join_ssid[0] = 0;
    f->join_due = 0;
}

/* ---- life cycle ------------------------------------------------------------------------ */
app_fake_t *app_fake_create(void)
{
    app_fake_t *f = calloc(1, sizeof(*f));
    if (!f) {
        return NULL;
    }
    app_snapshot_t *s = &f->s;
    f->next_addr = 1;
    s->bus = PB_IDLE;
    s->brightness = 80;
    s->battery = 76;
    s->battery_ma = -310;
    snprintf(s->device, sizeof(s->device), "USBH-60%02X", 0x7E);
    snprintf(s->firmware, sizeof(s->firmware), "0.1.0");
    snprintf(s->clock, sizeof(s->clock), "19:42");
    snprintf(s->ssid, sizeof(s->ssid), "Espressif");
    snprintf(s->ip, sizeof(s->ip), "192.168.1.100");
    s->wifi_connected = true;
    s->nand_ok = true;
    s->nand_total_kb = 112 * 1024;
    s->nand_free_kb = 97 * 1024;
    s->volume = 60;
    s->cam_fps = 30;
    s->cam_streams = 3;
    s->cam_w = 640;
    s->cam_h = 480;
    for (int i = 0; i < 5; i++) {
        lib_add(f, PM_PHOTO, 90000u + (uint32_t)i * 1000u);
    }
    lib_add(f, PM_REC, 12400);
    lib_add(f, PM_REC, 63000);
    lib_item_t *n = lib_add(f, PM_NOTE, 0);
    if (n) {
        snprintf(n->text, sizeof(n->text), "%s", "Notes for USB Host\n- a hub turns every device Full-speed\n- the "
                                                  "camera runs High-speed on its own");
        n->size = (uint32_t)strlen(n->text);
    }
    lib_item_t *l = lib_add(f, PM_LAPSE, 24);
    (void)l;
    return f;
}

void app_fake_destroy(app_fake_t *f)
{
    free(f);
}

void app_fake_platform(app_fake_t *f, app_platform_t *out)
{
    memset(out, 0, sizeof(*out));
    out->ctx = f;
    out->snapshot = f_snapshot;
    out->haptic = f_haptic;
    out->rumble = f_rumble;
    out->set_brightness = f_brightness;
    out->camera_run = f_camera_run;
    out->camera_stream = f_camera_stream;
    out->camera_picture = f_camera_picture;
    out->camera_shoot = f_camera_shoot;
    out->camera_lapse = f_camera_lapse;
    out->media_list = f_media_list;
    out->media_picture = f_media_picture;
    out->media_delete = f_media_delete;
    out->note_save = f_note_save;
    out->note_load = f_note_load;
    out->drawing_save = f_drawing_save;
    out->audio_volume = f_volume;
    out->audio_mute = f_mute;
    out->rec_start = f_rec_start;
    out->rec_stop = f_rec_stop;
    out->play_start = f_play_start;
    out->play_stop = f_play_stop;
    out->monitor = f_monitor;
    out->tuner = f_tuner;
    out->synth_note = f_synth_note;
    out->synth_wave = f_synth_wave;
    out->drive_list = f_drive_list;
    out->drive_picture = f_drive_picture;
    out->drive_text = f_drive_text;
    out->drive_copy = f_drive_copy;
    out->wifi_scan = f_wifi_scan;
    out->wifi_list = f_wifi_list;
    out->wifi_join = f_wifi_join;
    out->wifi_forget = f_wifi_forget;
}

void app_fake_tick(app_fake_t *f, uint32_t now)
{
    app_snapshot_t *s = &f->s;
    f->now = now;
    bool cam = false;
    for (int i = 0; i < s->ndev; i++) {
        cam |= s->dev[i].kind == PK_CAMERA;
    }
    if (f->cam_run && cam && s->cam == PCAM_STARTING && now - f->cam_since > 400) {
        s->cam = PCAM_LIVE;
    }
    if (!cam && s->cam != PCAM_NONE) {
        s->cam = f->cam_run ? PCAM_STARTING : PCAM_NONE;
        s->lapse_on = false;
    }
    if (s->cam == PCAM_LIVE) {
        s->cam_gen = now / 33;
    }
    if (s->lapse_on && now - f->lapse_ms >= f->lapse_every * 1000u) {
        f->lapse_ms = now;
        s->lapse_frames++;
        if (f->n_lib[PM_LAPSE]) {
            f->lib[PM_LAPSE][f->n_lib[PM_LAPSE] - 1].size = s->lapse_frames;
        }
    }
    if (s->copy == PCOPY_RUNNING && now - f->copy_ms > 200) {
        f->copy_ms = now;
        if (++s->copy_done >= s->copy_total) {
            s->copy = PCOPY_DONE;
        }
    }
    if (f->scan_due && (int32_t)(now - f->scan_due) >= 0) {
        f->scan_due = 0;
        s->wifi_scanning = false;
        s->scan_gen++;
    }
    if (f->join_due && (int32_t)(now - f->join_due) >= 0) {
        f->join_due = 0;
        if (strcmp(f->join_pass, "password") == 0 || strlen(f->join_pass) == 0) {
            s->join = PJ_JOINED;
            snprintf(s->ssid, sizeof(s->ssid), "%s", s->join_ssid);
            snprintf(s->ip, sizeof(s->ip), "192.168.1.120");
            s->wifi_connected = true;
        } else {
            s->join = PJ_FAILED;
            s->join_fail = PJF_PASSWORD;
        }
    }
}

static bool kind_by_name(const char *v, app_kind_t *out)
{
    static const char *const names[PK__COUNT] = {"none", "keyboard", "mouse", "gamepad", "camera",
                                                 "audio", "drive",    "midi",  "hub",     "other"};
    for (int k = 0; k < PK__COUNT; k++) {
        if (strcmp(v, names[k]) == 0) {
            *out = (app_kind_t)k;
            return true;
        }
    }
    return false;
}

/* Keys: plug=<kind>, unplug=<kind|all>, battery, charging, nand, drive, cam,
 * overcurrent, uac2 (marks the headset as USB Audio 2.0). */
bool app_fake_set(app_fake_t *f, const char *key, const char *value, uint32_t now)
{
    app_snapshot_t *s = &f->s;
    app_kind_t k;
    int v = atoi(value);
    if (strcmp(key, "plug") == 0 && kind_by_name(value, &k)) {
        return app_fake_plug(f, k, true, now);
    }
    if (strcmp(key, "unplug") == 0) {
        if (strcmp(value, "all") == 0) {
            return app_fake_plug(f, PK_NONE, false, now);
        }
        return kind_by_name(value, &k) && app_fake_plug(f, k, false, now);
    }
    if (strcmp(key, "battery") == 0) {
        s->battery = (uint8_t)v;
    } else if (strcmp(key, "charging") == 0) {
        s->charging = v != 0;
        s->battery_ma = (int16_t)(v ? 420 : -310);
    } else if (strcmp(key, "nand") == 0) {
        s->nand_ok = v != 0;
    } else if (strcmp(key, "drive") == 0) {
        s->drive = (uint8_t)v;
        s->drive_gen++;
    } else if (strcmp(key, "cam") == 0) {
        s->cam = (uint8_t)v;
    } else if (strcmp(key, "overcurrent") == 0) {
        s->overcurrent = v != 0;
    } else if (strcmp(key, "uac2") == 0) {
        for (int i = 0; i < s->ndev; i++) {
            if (s->dev[i].kind == PK_AUDIO) {
                s->dev[i].status = PDS_UNSUPPORTED;
                s->dev[i].reason = PDR_UAC2;
                s->dev[i].caps &= ~(uint32_t)(PCAP_MIC | PCAP_SPK);
            }
        }
        restack(f);
    } else {
        return false;
    }
    return true;
}

/* Named device setups for host checks; unknown names leave the model as is. */
bool app_fake_scenario(app_fake_t *f, const char *name, uint32_t now)
{
    static const struct {
        const char *name;
        uint8_t kinds[4];
    } k_setups[] = {
        {"empty", {0}},
        {"keyboard", {PK_KEYBOARD}},
        {"mouse", {PK_MOUSE}},
        {"gamepad", {PK_GAMEPAD}},
        {"camera", {PK_CAMERA}},
        {"audio", {PK_AUDIO}},
        {"drive", {PK_DRIVE}},
        {"midi", {PK_MIDI}},
        {"hub", {PK_HUB, PK_KEYBOARD, PK_MOUSE}},
        {"desk", {PK_HUB, PK_KEYBOARD, PK_MOUSE, PK_AUDIO}},
        {"other", {PK_OTHER}},
    };
    for (size_t i = 0; i < sizeof(k_setups) / sizeof(k_setups[0]); i++) {
        if (strcmp(name, k_setups[i].name) == 0) {
            app_fake_plug(f, PK_NONE, false, now);
            for (int j = 0; j < 4 && k_setups[i].kinds[j]; j++) {
                app_fake_plug(f, (app_kind_t)k_setups[i].kinds[j], true, now);
            }
            return true;
        }
    }
    return false;
}
