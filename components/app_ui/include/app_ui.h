// SPDX-License-Identifier: Apache-2.0
// USB Host UI core: pages, touch/keyboard/mouse/gamepad navigation and drawing for
// the 480x480 round-cornered panel. Portable C: the firmware binds it to the
// USB host and board services, the host preview binds it to app_fake.
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "app_gfx.h"
#include "app_strings.h"
#include "app_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- platform ------------------------------------------------------------------ */
typedef struct {
    void *ctx;
    void (*snapshot)(void *ctx, app_snapshot_t *out);
    void (*haptic)(void *ctx);
    /* dev 0: the board's motor; otherwise a gamepad's rumble */
    void (*rumble)(void *ctx, uint8_t dev, uint8_t strength, uint16_t ms);
    void (*set_brightness)(void *ctx, uint8_t pct);
    void (*save_lang)(void *ctx, app_lang_t lang);
    void (*enter_vibe)(void *ctx);
    /* camera */
    void (*camera_run)(void *ctx, bool on);
    void (*camera_stream)(void *ctx, int index);
    /* Paints the newest picture filling r (centre crop); false: none yet. */
    bool (*camera_picture)(void *ctx, pg_t *g, prect_t r, bool mirror);
    bool (*camera_shoot)(void *ctx, bool mirror);
    void (*camera_lapse)(void *ctx, bool on, uint8_t every_s);
    /* NAND library: newest first */
    int (*media_list)(void *ctx, app_media_t kind, app_file_t *out, int max, int offset);
    /* Paints a photo (or a lapse's frame) fitted into r; false: unreadable. */
    bool (*media_picture)(void *ctx, app_media_t kind, const char *name, int frame, pg_t *g, prect_t r);
    bool (*media_delete)(void *ctx, app_media_t kind, const char *name);
    bool (*note_save)(void *ctx, const char *name, const char *text, char *saved, int cap);
    int (*note_load)(void *ctx, const char *name, char *buf, int cap);
    bool (*drawing_save)(void *ctx, const uint16_t *px, int w, int h, int stride);
    /* audio */
    void (*audio_volume)(void *ctx, uint8_t vol);
    void (*audio_mute)(void *ctx, bool muted);
    bool (*rec_start)(void *ctx);
    void (*rec_stop)(void *ctx);
    /* kind PM_REC: a recording; otherwise name is a drive path */
    bool (*play_start)(void *ctx, app_media_t kind, const char *name);
    void (*play_stop)(void *ctx);
    void (*monitor)(void *ctx, bool on, app_route_t from);
    void (*tuner)(void *ctx, bool on);
    void (*synth_note)(void *ctx, uint8_t note, uint8_t velocity, bool on);
    void (*synth_wave)(void *ctx, app_wave_t wave);
    void (*tone)(void *ctx, uint16_t hz, uint16_t ms, uint8_t vol);
    /* drive */
    int (*drive_list)(void *ctx, const char *dir, app_file_t *out, int max, int offset);
    bool (*drive_picture)(void *ctx, const char *path, pg_t *g, prect_t r);
    int (*drive_text)(void *ctx, const char *path, char *buf, int cap);
    bool (*drive_copy)(void *ctx);
    /* Wi-Fi */
    void (*wifi_scan)(void *ctx);
    int (*wifi_list)(void *ctx, app_ap_t *out, int max);
    void (*wifi_join)(void *ctx, const char *ssid, const char *password);
    void (*wifi_forget)(void *ctx);
} app_platform_t;

typedef struct app_ui app_ui_t;

app_ui_t *app_ui_create(const app_platform_t *pf, app_lang_t lang, uint16_t *fb, int stride);
void app_ui_destroy(app_ui_t *a);
/* Touch: pressed/moved/released in panel pixels. */
void app_ui_pointer(app_ui_t *a, int x, int y, bool pressed, uint32_t now);
/* A USB input event (keyboard, mouse, gamepad, media key, MIDI, dial). */
void app_ui_input(app_ui_t *a, const app_input_t *ev, uint32_t now);
/* The AI key: back (closes a sheet first). */
void app_ui_key_ai(app_ui_t *a, uint32_t now);
/* Returns true when something needs drawing. */
bool app_ui_tick(app_ui_t *a, uint32_t now);
/* Draws what changed into fb; returns that rectangle (empty: nothing). */
prect_t app_ui_render(app_ui_t *a);
void app_ui_invalidate(app_ui_t *a);

/* host helpers */
const char *app_ui_page_name(const app_ui_t *a);
/* A sheet (plug-in card, confirmation, ...) covers the page. */
bool app_ui_sheet_open(const app_ui_t *a);
int app_ui_hit_list(const app_ui_t *a, char *out, int cap);
bool app_ui_scenario(app_ui_t *a, const char *name, uint32_t now);

/* ---- fake platform: virtual devices for the host preview and boards without USB -- */
typedef struct app_fake app_fake_t;
app_fake_t *app_fake_create(void);
void app_fake_destroy(app_fake_t *f);
void app_fake_platform(app_fake_t *f, app_platform_t *out);
void app_fake_tick(app_fake_t *f, uint32_t now);
/* Plugs in (kind > 0) or removes (kind == 0) all virtual devices of a kind. */
bool app_fake_plug(app_fake_t *f, app_kind_t kind, bool in, uint32_t now);
bool app_fake_set(app_fake_t *f, const char *key, const char *value, uint32_t now);
bool app_fake_scenario(app_fake_t *f, const char *name, uint32_t now);

#ifdef __cplusplus
}
#endif
