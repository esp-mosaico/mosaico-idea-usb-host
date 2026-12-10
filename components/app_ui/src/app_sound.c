// SPDX-License-Identifier: Apache-2.0
// RECORDER (USB mic to Ogg Opus on /nand), MONITOR (a mic into the headset), TUNER,
// PLAYBACK (recordings on the headset, else the board speaker) and SYNTH (MIDI
// keys or touch, on the board speaker).
#include <stdlib.h>
#include <time.h>

#include "app_draw.h"

#define ROW_H 64
#define ROW_GAP 8
#define WAVE_Y 196
#define WAVE_H 96
#define SYN_Y 268
#define SYN_H 180
#define SYN_WHITE 14
#define SYN_WW 30
#define SYN_X ((PG_W - SYN_WHITE * SYN_WW) / 2)
#define SYN_BASE 60
static const char *const k_names[12] = {"C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B"};
static const uint8_t k_white_off[7] = {0, 2, 4, 5, 7, 9, 11};

static void fmt_ms(uint32_t ms, char *out, int cap)
{
    uint32_t s = ms / 1000;
    snprintf(out, (size_t)cap, "%02lu:%02lu", (unsigned long)(s / 60), (unsigned long)(s % 60));
}

static void wave(ui_t *u, int x, int y, int w, int h, uint32_t rgb)
{
    const app_snapshot_t *s = &u->a->snap;
    int bw = w / APP_WAVE;
    for (int i = 0; i < APP_WAVE; i++) {
        int v = s->wave[i] > 100 ? 100 : s->wave[i];
        int bh = 4 + v * (h - 4) / 100;
        fill(u, x + i * bw + 1, y + (h - bh) / 2, bw - 3, bh, OPQ(i == APP_WAVE - 1 ? C_BRAND : rgb));
    }
}

static void volume_row(ui_t *u, int y, uint16_t minus, uint16_t plus)
{
    app_ui_t *a = u->a;
    TX(u, 28, y, 110, 60, PA_LEFT, label(u, C_DIM, S(a, PS_AU_VOLUME), 0));
    button(u, 140, y, 60, 60, "-", 28, B_OUTLINE, minus);
    cells(u, 214, y + 25, 12, 10, 4, a->snap.muted ? 0 : a->snap.volume, C_INK);
    button(u, 396, y, 60, 60, "+", 28, B_OUTLINE, plus);
}

static const char *route_name(const app_ui_t *a, bool input, uint8_t route)
{
    if (input) {
        return S(a, route == PSRC_USB ? PS_AU_USB_MIC : PS_AU_BOARD_MIC);
    }
    return S(a, route == PSRC_USB ? PS_AU_USB_SPK : PS_AU_BOARD_SPK);
}

/* ---- RECORDER ---------------------------------------------------------------------- */
void ui_page_recorder(ui_t *u)
{
    app_ui_t *a = u->a;
    const app_snapshot_t *s = &a->snap;
    header(u, S(a, PS_APP_RECORDER_NAME), NULL, A_NONE);
    char t[16];
    fmt_ms(s->recording ? s->rec_ms : 0, t, sizeof(t));
    TX(u, 0, 92, PG_W, 84, PA_CENTER, title(64, s->recording ? C_INK : C_DIM, t, 0));
    rr(u, 20, WAVE_Y - 8, 440, WAVE_H + 16, 18, OPQ(C_PAD_BG), 0, 0);
    if (s->usb_mic) {
        wave(u, 40, WAVE_Y, 400, WAVE_H, s->recording ? C_INK : C_FAINT);
    } else {
        text1(u, 40, WAVE_Y, 400, WAVE_H, PA_CENTER, title(22, C_DIM, S(a, PS_AU_NO_MIC), 0));
    }
    char from[64];
    snprintf(from, sizeof(from), "%s  %s", S(a, PS_AU_FROM), route_name(a, true, s->recording ? s->source : PSRC_USB));
    text1(u, 28, 306, 424, 30, PA_CENTER, body(C_DIM, from, 0));
    if (u->g) {
        pg_circle(u->g, PG_W / 2, 396, 46, OPQ(s->usb_mic ? C_BRAND : C_FAINT));
        if (s->recording) {
            pg_rrect(u->g, PG_W / 2 - 16, 380, 32, 32, 5, OPQ(C_BLACK), 0, 0);
        } else {
            pg_circle(u->g, PG_W / 2, 396, 16, OPQ(C_BLACK));
        }
    }
    hit(u, PG_W / 2 - 50, 346, 100, 100, 50, K_PRIMARY, A_BTN0);
    button(u, 336, 366, 120, 60, S(a, PS_APP_PLAYBACK_NAME), 22, B_OUTLINE, A_BTN1);
}

/* ---- MONITOR ----------------------------------------------------------------------- */
void ui_page_monitor(ui_t *u)
{
    app_ui_t *a = u->a;
    const app_snapshot_t *s = &a->snap;
    header(u, S(a, PS_APP_MONITOR_NAME), NULL, A_NONE);
    TX(u, 28, 84, 92, 60, PA_LEFT, label(u, C_DIM, S(a, PS_AU_FROM), 0));
    button(u, 120, 84, 162, 60, S(a, PS_AU_BOARD_MIC), 20, a->mon_from == PSRC_BOARD ? B_ON : B_OUTLINE, A_BTN1);
    button(u, 294, 84, 162, 60, S(a, PS_AU_USB_MIC), 20,
           !s->usb_mic ? B_OUTLINE : a->mon_from == PSRC_USB ? B_ON : B_OUTLINE, A_BTN2);
    TX(u, 28, 152, 92, 40, PA_LEFT, label(u, C_DIM, S(a, PS_AU_TO), 0));
    text1(u, 120, 152, 336, 40, PA_LEFT,
          title(22, s->usb_spk ? C_INK : C_BRAND, s->usb_spk ? S(a, PS_AU_USB_SPK) : S(a, PS_INSERT_AUDIO), 0));
    rr(u, 20, 200, 440, 84, 18, OPQ(C_PAD_BG), 0, 0);
    wave(u, 40, 206, 400, 72, s->monitoring ? C_INK : C_FAINT);
    cells(u, 40, 294, 25, 12, 4, s->monitoring ? s->level : 0, C_BRAND);
    volume_row(u, 318, A_BTN3, A_BTN4);
    button(u, 24, 396, 432, 60, S(a, s->monitoring ? PS_COMMON_STOP : PS_COMMON_START), 24,
           s->monitoring ? B_DANGER : s->usb_spk ? B_PRIMARY : B_OUTLINE, A_BTN0);
}

/* ---- TUNER ------------------------------------------------------------------------- */
void ui_page_tuner(ui_t *u)
{
    app_ui_t *a = u->a;
    const app_snapshot_t *s = &a->snap;
    header(u, S(a, PS_APP_TUNER_NAME), NULL, A_NONE);
    char from[64];
    snprintf(from, sizeof(from), "%s  %s", S(a, PS_AU_FROM), route_name(a, true, s->source));
    text1(u, 28, 84, 424, 30, PA_CENTER, body(C_DIM, from, 0));
    bool pitch = s->tune_hz10 != 0;
    int c = pitch ? s->tune_cents : 0;
    bool in_tune = pitch && abs(c) <= 5;
    if (pitch) {
        char n[8], hz[16];
        snprintf(n, sizeof(n), "%s", k_names[s->tune_note % 12]);
        snprintf(hz, sizeof(hz), "%u.%u Hz", s->tune_hz10 / 10, s->tune_hz10 % 10);
        char oct[4];
        snprintf(oct, sizeof(oct), "%u", s->tune_octave);
        TX(u, 0, 116, PG_W, 96, PA_CENTER, title(40, in_tune ? C_BRAND : C_INK, n, 0),
           num(28, C_DIM, oct, 4));
        TX(u, 0, 208, PG_W, 40, PA_CENTER, num(28, C_SEC, hz, 0));
    } else {
        text1(u, 40, 140, 400, 60, PA_CENTER, title(28, C_DIM, S(a, PS_AU_TUNE_HINT), 0));
    }
    /* cents scale: 21 cells, -50..+50 */
    int x0 = 40, cw = 16, gap = 3;
    for (int i = 0; i < 21; i++) {
        int cents = (i - 10) * 5;
        bool lit = pitch && ((c < 0 && cents >= c && cents < 0) || (c > 0 && cents <= c && cents > 0));
        uint32_t col = i == 10 ? (in_tune ? C_BRAND : C_SEC) : lit ? C_INK : C_DOT_OFF;
        int h = i == 10 ? 48 : 32;
        fill(u, x0 + i * (cw + gap), 270 + (48 - h) / 2, cw, h, OPQ(col));
    }
    if (pitch) {
        ps_id_t w = in_tune ? PS_AU_IN_TUNE : c < 0 ? PS_AU_FLAT : PS_AU_SHARP;
        text1(u, 40, 326, 400, 36, PA_CENTER, title(24, in_tune ? C_BRAND : C_INK, S(a, w), 0));
    }
    /* guitar strings */
    static const char *const k_str[6] = {"E2", "A2", "D3", "G3", "B3", "E4"};
    static const uint8_t k_note[6] = {4, 9, 2, 7, 11, 4}, k_oct[6] = {2, 2, 3, 3, 3, 4};
    for (int i = 0; i < 6; i++) {
        bool on = pitch && s->tune_note == k_note[i] && s->tune_octave == k_oct[i];
        int x = 28 + i * 72;
        rr(u, x, 392, 64, 56, 16, OPQ(on ? C_LANE_ON_BG : C_LANE_BG), OPQ(on ? C_BRAND : C_LANE_BORDER), 1);
        TX(u, x, 392, 64, 56, PA_CENTER, title(22, on ? C_BRAND : C_SEC, k_str[i], 0));
    }
}

/* ---- PLAYBACK ---------------------------------------------------------------------- */
void ui_page_playback(ui_t *u)
{
    app_ui_t *a = u->a;
    const app_snapshot_t *s = &a->snap;
    header(u, S(a, PS_APP_PLAYBACK_NAME), NULL, A_NONE);
    char to[64];
    snprintf(to, sizeof(to), "%s  %s", S(a, PS_AU_TO), route_name(a, false, s->sink));
    text1(u, 28, 80, 424, 30, PA_LEFT, body(C_DIM, to, 0));
    const int top = 116, vol_y = 384;
    if (a->n_files == 0) {
        ui_set_list(a, top, vol_y - 12 - top, 0);
        tile(u, PG_MIC, 200, 180, 80, false);
        text1(u, 40, 280, 400, 40, PA_CENTER, title(22, C_DIM, S(a, PS_AU_NO_REC), 0));
    } else {
        ui_set_list(a, top, vol_y - 12 - top, a->n_files * (ROW_H + ROW_GAP) - ROW_GAP);
        pg_t clipped, *g = list_begin(u, &clipped);
        for (int i = 0; i < a->n_files; i++) {
            int y = top + i * (ROW_H + ROW_GAP) - a->scroll;
            const app_file_t *f = &a->files[i];
            bool playing = s->playing && strcmp(s->playing_name, f->name) == 0;
            if (!lane(u, 20, y, 440, ROW_H, playing, (uint16_t)(A_ROW0 + (i < LIST_ROWS ? i : LIST_ROWS - 1)))) {
                continue;
            }
            char nm[APP_FILE_NAME], dur[16], when[24] = "";
            snprintf(nm, sizeof(nm), "%s", f->name);
            char *dot = strrchr(nm, '.');
            if (dot) {
                *dot = 0;
            }
            if (f->size) {
                fmt_ms(f->size, dur, sizeof(dur));
            } else {
                snprintf(dur, sizeof(dur), "--:--");
            }
            if (f->mtime) {
                time_t tt = (time_t)f->mtime;
                struct tm tm;
                localtime_r(&tt, &tm);
                strftime(when, sizeof(when), "%m-%d %H:%M", &tm);
            }
            if (u->g) {
                pg_circle(u->g, 58, y + ROW_H / 2, 20, OPQ(playing ? C_BRAND : C_PAD_BG));
                pg_matrix(u->g, playing ? PG_STOP : PG_PLAY, 58 - 9, y + ROW_H / 2 - 9, 3, 2,
                          OPQ(playing ? C_BLACK : C_INK), OPQ(playing ? C_BLACK : C_BRAND), 0, false);
            }
            text1(u, 92, y + 6, 240, 30, PA_LEFT, title(22, C_INK, nm, 0));
            text1(u, 92, y + 34, 240, 26, PA_LEFT, body(C_DIM, when, 0));
            TX(u, 330, y, 110, ROW_H, PA_RIGHT, num(24, playing ? C_BRAND : C_SEC, dur, 0));
            if (playing && s->play_total_ms) {
                /* in the 250 ms steps ui_sound_tick repaints at */
                int w = (int)(400ull * (s->play_ms / 250 * 250) / s->play_total_ms);
                fill(u, 40, y + ROW_H - 6, w > 400 ? 400 : w, 3, OPQ(C_BRAND));
            }
        }
        list_end(u, g);
    }
    volume_row(u, vol_y, A_BTN1, A_BTN2);
}

/* ---- SYNTH ------------------------------------------------------------------------- */
static bool held(const app_ui_t *a, int note)
{
    return (a->synth_held[note / 8] >> (note % 8)) & 1;
}

static int synth_key_at(int x, int y)
{
    const int ww = SYN_WW;
    x -= SYN_X;
    if (y < SYN_Y || y >= SYN_Y + SYN_H || x < 0 || x >= ww * SYN_WHITE) {
        return -1;
    }
    int wi = x / ww;
    if (y < SYN_Y + SYN_H * 6 / 10) {
        /* black key to the right of this white key, or to the left */
        int off = k_white_off[wi % 7];
        int rx = x - wi * ww;
        if (rx > ww * 2 / 3 && off != 4 && off != 11 && wi < SYN_WHITE - 1) {
            return SYN_BASE + (wi / 7) * 12 + off + 1;
        }
        if (rx < ww / 3 && off != 0 && off != 5) {
            return SYN_BASE + (wi / 7) * 12 + off - 1;
        }
    }
    return SYN_BASE + (wi / 7) * 12 + k_white_off[wi % 7];
}

static void synth_note(app_ui_t *a, int note, uint8_t vel, bool on)
{
    if (note < 0 || note > 127) {
        return;
    }
    uint8_t bit = (uint8_t)(1u << (note % 8));
    a->synth_held[note / 8] = on ? a->synth_held[note / 8] | bit : a->synth_held[note / 8] & (uint8_t)~bit;
    if (a->pf.synth_note) {
        a->pf.synth_note(a->pf.ctx, (uint8_t)note, vel, on);
    }
    if (on) {
        a->last_note = (uint8_t)note;
        a->last_vel = vel;
    }
    ui_inval(a, prect(0, 150, PG_W, PG_H - 150));
}

void ui_synth_pointer(app_ui_t *a, int x, int y, bool down)
{
    int k = down ? synth_key_at(x, y) : -1;
    if (a->synth_touch >= 0 && a->synth_touch != k) {
        synth_note(a, a->synth_touch, 0, false);
        a->synth_touch = -1;
    }
    if (k >= 0 && a->synth_touch != k) {
        synth_note(a, k, 100, true);
        a->synth_touch = (int16_t)k;
    }
}

void ui_page_synth(ui_t *u)
{
    app_ui_t *a = u->a;
    header(u, S(a, PS_APP_SYNTH_NAME), NULL, A_NONE);
    static const uint16_t k_wave[4] = {PS_SY_SINE, PS_SY_SQUARE, PS_SY_SAW, PS_SY_TRIANGLE};
    for (int i = 0; i < 4; i++) {
        button(u, 24 + i * 111, 84, 99, 60, S(a, k_wave[i]), 20, a->snap.synth_wave == i ? B_ON : B_OUTLINE,
               (uint16_t)(A_BTN0 + i));
    }
    if (a->last_note) {
        char n[8];
        snprintf(n, sizeof(n), "%s%d", k_names[a->last_note % 12], a->last_note / 12 - 1);
        TX(u, 28, 152, 200, 60, PA_LEFT, title(40, C_BRAND, n, 0));
        cells(u, 28, 224, 16, 8, 3, a->last_vel * 100 / 127, C_INK);
    }
    text1(u, 220, 156, 236, 30, PA_RIGHT,
          body(C_DIM, S(a, ui_has(a, PK_MIDI) ? PS_SY_HINT : PS_INSERT_MIDI), 0));
    button(u, 300, 194, 60, 60, "-", 28, B_OUTLINE, A_BTN4);
    button(u, 396, 194, 60, 60, "+", 28, B_OUTLINE, A_BTN5);
    const int ww = SYN_WW, x0 = SYN_X;
    for (int i = 0; i < SYN_WHITE; i++) {
        int note = SYN_BASE + (i / 7) * 12 + k_white_off[i % 7];
        bool on = held(a, note);
        rr(u, x0 + i * ww + 1, SYN_Y, ww - 2, SYN_H, 5, OPQ(on ? C_BRAND : C_INK), 0, 0);
        if (k_white_off[i % 7] == 0) {
            char l[4];
            snprintf(l, sizeof(l), "C%d", note / 12 - 1);
            TX(u, x0 + i * ww, SYN_Y + SYN_H - 34, ww, 28, PA_CENTER, title(20, on ? C_BLACK : C_DIM, l, 0));
        }
    }
    for (int i = 0; i < SYN_WHITE - 1; i++) {
        int off = k_white_off[i % 7];
        if (off == 4 || off == 11) {
            continue;
        }
        int note = SYN_BASE + (i / 7) * 12 + off + 1;
        bool on = held(a, note);
        int bw = ww * 2 / 3;
        rr(u, x0 + (i + 1) * ww - bw / 2, SYN_Y, bw, SYN_H * 6 / 10, 4, OPQ(on ? C_BRAND : C_BLACK),
           OPQ(C_LANE_BORDER), 1);
    }
    hit(u, x0, SYN_Y, ww * SYN_WHITE, SYN_H, 0, K_SURFACE, A_SURFACE);
}

/* ---- dispatch ---------------------------------------------------------------------- */
static void volume_step(app_ui_t *a, int d)
{
    if (a->pf.audio_volume) {
        int v = a->snap.volume + d;
        a->pf.audio_volume(a->pf.ctx, (uint8_t)(v < 0 ? 0 : v > 100 ? 100 : v));
    }
}

static void rec_toggle(app_ui_t *a)
{
    /* snap is the last tick's: set it now so a quick second press stops */
    if (a->snap.recording) {
        if (a->pf.rec_stop) {
            a->pf.rec_stop(a->pf.ctx);
        }
        a->snap.recording = false;
        ui_toast(a, S(a, PS_AU_REC_SAVED));
    } else if (a->snap.usb_mic && a->pf.rec_start) {
        if (a->pf.rec_start(a->pf.ctx)) {
            a->snap.recording = true;
            a->snap.rec_ms = 0;
        } else {
            ui_toast(a, S(a, a->snap.nand_ok ? PS_COMMON_NAND_FULL : PS_COMMON_NAND_MISSING));
        }
    }
    ui_invalidate(a);
}

static void monitor_set(app_ui_t *a, bool on)
{
    if (a->pf.monitor) {
        a->pf.monitor(a->pf.ctx, on, (app_route_t)a->mon_from);
    }
}

bool ui_sound_click(app_ui_t *a, uint16_t act)
{
    switch (a->page) {
    case P_RECORDER:
        if (act == A_BTN0) {
            rec_toggle(a);
        } else if (act == A_BTN1) {
            ui_open(a, P_PLAYBACK);
        }
        return true;
    case P_MONITOR:
        if (act == A_BTN0) {
            monitor_set(a, !a->snap.monitoring);
        } else if (act == A_BTN1 || (act == A_BTN2 && a->snap.usb_mic)) {
            a->mon_from = act == A_BTN1 ? PSRC_BOARD : PSRC_USB;
            if (a->snap.monitoring) {
                monitor_set(a, true);
            }
            ui_invalidate(a);
        } else if (act == A_BTN3 || act == A_BTN4) {
            volume_step(a, act == A_BTN4 ? 8 : -8);
        }
        return true;
    case P_PLAYBACK:
        if (act >= A_ROW0 && act <= A_ROW_LAST && act - A_ROW0 < a->n_files) {
            int i = act - A_ROW0;
            bool same = a->snap.playing && strcmp(a->snap.playing_name, a->files[i].name) == 0;
            a->file_sel = i;
            if (same && a->pf.play_stop) {
                a->pf.play_stop(a->pf.ctx);
            } else if (a->pf.play_start && !a->pf.play_start(a->pf.ctx, PM_REC, a->files[i].name)) {
                ui_toast(a, S(a, PS_DR_UNREADABLE));
            }
        } else if (act == A_BTN1 || act == A_BTN2) {
            volume_step(a, act == A_BTN2 ? 8 : -8);
        }
        return true;
    case P_SYNTH:
        if (act >= A_BTN0 && act < A_BTN0 + PW__COUNT && a->pf.synth_wave) {
            a->pf.synth_wave(a->pf.ctx, (app_wave_t)(act - A_BTN0));
        } else if (act == A_BTN4 || act == A_BTN5) {
            volume_step(a, act == A_BTN5 ? 8 : -8);
        }
        return true;
    default:
        return false;
    }
}

bool ui_sound_input(app_ui_t *a, const app_input_t *ev)
{
    if (ev->kind == PI_MIDI && a->page == P_SYNTH) {
        uint8_t st = ev->midi.status & 0xF0;
        if (st == 0x90 || st == 0x80) {
            synth_note(a, ev->midi.d1, ev->midi.d2, st == 0x90 && ev->midi.d2 > 0);
        }
        return true;
    }
    bool media_play = ev->kind == PI_MEDIA && ev->media.down && ev->media.usage == MU_PLAY;
    bool space_play = !a->focus_on && ev->kind == PI_KEY && ev->key.down && ev->key.usage == KU_SPACE;
    bool toggle = media_play || space_play;
    if (toggle && a->page == P_RECORDER) {
        rec_toggle(a);
        return true;
    }
    if (toggle && a->page == P_MONITOR) {
        monitor_set(a, !a->snap.monitoring);
        return true;
    }
    if (toggle && a->page == P_PLAYBACK) {
        if (a->snap.playing) {
            if (a->pf.play_stop) {
                a->pf.play_stop(a->pf.ctx);
            }
        } else if (a->n_files > 0 && a->pf.play_start) {
            int i = a->file_sel >= 0 && a->file_sel < a->n_files ? a->file_sel : 0;
            a->file_sel = i;
            if (!a->pf.play_start(a->pf.ctx, PM_REC, a->files[i].name)) {
                ui_toast(a, S(a, PS_DR_UNREADABLE));
            }
        }
        return true;
    }
    return false;
}

void ui_sound_tick(app_ui_t *a)
{
    const app_snapshot_t *s = &a->snap;
    uint32_t h = 2166136261u;
    switch (a->page) {
    case P_RECORDER:
    case P_MONITOR:
        h = (h ^ s->level) * 16777619u;
        for (int i = 0; i < APP_WAVE; i++) {
            h = (h ^ s->wave[i]) * 16777619u;
        }
        h = (h ^ (s->rec_ms / 1000)) * 16777619u;
        break;
    case P_TUNER:
        h = (h ^ s->tune_hz10) * 16777619u;
        h = (h ^ (uint8_t)s->tune_cents) * 16777619u;
        break;
    case P_PLAYBACK:
        /* a recording stopped just before is listed again once it is complete */
        if (s->media_gen != a->lib_gen) {
            ui_lib_reload(a);
            ui_invalidate(a);
        }
        h = (h ^ (s->play_ms / 250)) * 16777619u;
        break;
    default:
        return;
    }
    if (h != a->sound_sig) {
        a->sound_sig = h;
        ui_inval(a, prect(0, HEADER_H, PG_W, PG_H - HEADER_H));
    }
}

void ui_sound_enter(app_ui_t *a, page_t p)
{
    if (p == P_TUNER && a->pf.tuner) {
        a->pf.tuner(a->pf.ctx, true);
    }
    if (p == P_PLAYBACK) {
        a->lib_kind = PM_REC;
        ui_lib_reload(a);
    }
    if (p == P_MONITOR) {
        a->mon_from = PSRC_BOARD;
    }
    if (p == P_SYNTH) {
        memset(a->synth_held, 0, sizeof(a->synth_held));
        a->synth_touch = -1;
        a->last_note = 0;
    }
}

void ui_sound_leave(app_ui_t *a, page_t p)
{
    const app_platform_t *pf = &a->pf;
    /* Input callbacks can start audio before the next snapshot. Stops are idempotent. */
    if (p == P_TUNER && pf->tuner) {
        pf->tuner(pf->ctx, false);
    }
    if (p == P_RECORDER && pf->rec_stop) {
        pf->rec_stop(pf->ctx);
    }
    if (p == P_MONITOR) {
        monitor_set(a, false);
    }
    if (p == P_PLAYBACK && pf->play_stop) {
        pf->play_stop(pf->ctx);
    }
    if (p == P_SYNTH) {
        for (int n = 0; n < 128; n++) {
            if ((a->synth_held[n / 8] >> (n % 8)) & 1) {
                synth_note(a, n, 0, false);
            }
        }
    }
}
