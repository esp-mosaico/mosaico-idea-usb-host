// SPDX-License-Identifier: Apache-2.0
// USB Host UI core: page stack, touch, keyboard/gamepad focus, the mouse cursor,
// change detection and rendering. The pages live in the other app_*.c files.
#include <math.h>
#include <stdlib.h>

#include "app_draw.h"

#define EDGE_PX 18
#define EDGE_BACK_PX 70
#define DRAG_PX 10
#define TOAST_MS 2200
#define CURSOR_W 13
#define CURSOR_H 19
#define PAD_REPEAT_MS 180
#define STICK_NAV 80

const app_info_t k_apps[AP__COUNT] = {
    [AP_TYPEWRITER] = {P_TYPEWRITER, PS_APP_TYPEWRITER_NAME, PS_APP_TYPEWRITER_DESC, PG_KEYBOARD, PK_KEYBOARD},
    [AP_NOTES] = {P_NOTES, PS_APP_NOTES_NAME, PS_APP_NOTES_DESC, PG_NOTE, PK_NONE},
    [AP_PIANO] = {P_PIANO, PS_APP_PIANO_NAME, PS_APP_PIANO_DESC, PG_WAVE, PK_NONE},
    [AP_PAINT] = {P_PAINT, PS_APP_PAINT_NAME, PS_APP_PAINT_DESC, PG_MOUSE, PK_NONE},
    [AP_GAME] = {P_GAME, PS_APP_GAME_NAME, PS_APP_GAME_DESC, PG_GAMEPAD, PK_NONE},
    [AP_PADTEST] = {P_PADTEST, PS_APP_PADTEST_NAME, PS_APP_PADTEST_DESC, PG_GAMEPAD, PK_GAMEPAD},
    [AP_CAMERA] = {P_CAMERA, PS_APP_CAMERA_NAME, PS_APP_CAMERA_DESC, PG_CAMERA, PK_CAMERA},
    [AP_MIRROR] = {P_MIRROR, PS_APP_MIRROR_NAME, PS_APP_MIRROR_DESC, PG_CAMERA, PK_CAMERA},
    [AP_LAPSE] = {P_LAPSE, PS_APP_LAPSE_NAME, PS_APP_LAPSE_DESC, PG_CAMERA, PK_CAMERA},
    [AP_GALLERY] = {P_GALLERY, PS_APP_GALLERY_NAME, PS_APP_GALLERY_DESC, PG_PHOTO, PK_NONE},
    [AP_RECORDER] = {P_RECORDER, PS_APP_RECORDER_NAME, PS_APP_RECORDER_DESC, PG_MIC, PK_AUDIO},
    [AP_MONITOR] = {P_MONITOR, PS_APP_MONITOR_NAME, PS_APP_MONITOR_DESC, PG_AUDIO, PK_AUDIO},
    [AP_TUNER] = {P_TUNER, PS_APP_TUNER_NAME, PS_APP_TUNER_DESC, PG_WAVE, PK_NONE},
    [AP_PLAYBACK] = {P_PLAYBACK, PS_APP_PLAYBACK_NAME, PS_APP_PLAYBACK_DESC, PG_AUDIO, PK_NONE},
    [AP_FILES] = {P_FILES, PS_APP_FILES_NAME, PS_APP_FILES_DESC, PG_FOLDER, PK_DRIVE},
    [AP_COPY] = {P_COPY, PS_APP_COPY_NAME, PS_APP_COPY_DESC, PG_DRIVE, PK_DRIVE},
    [AP_SYNTH] = {P_SYNTH, PS_APP_SYNTH_NAME, PS_APP_SYNTH_DESC, PG_MIDI, PK_NONE},
    [AP_INSPECT] = {P_INSPECT, PS_APP_INSPECT_NAME, PS_APP_INSPECT_DESC, PG_INSPECT, PK_NONE},
};

const cat_info_t k_cats[CAT__COUNT] = {
    [CAT_KEYBOARD] = {PS_KIND_KEYBOARD, PS_INSERT_KEYBOARD, PG_KEYBOARD, PK_KEYBOARD, 3,
                      {AP_TYPEWRITER, AP_PIANO, AP_NOTES}},
    [CAT_MOUSE] = {PS_KIND_MOUSE, PS_INSERT_MOUSE, PG_MOUSE, PK_MOUSE, 2, {AP_PAINT, AP_GALLERY}},
    [CAT_GAMEPAD] = {PS_KIND_GAMEPAD, PS_INSERT_GAMEPAD, PG_GAMEPAD, PK_GAMEPAD, 2, {AP_GAME, AP_PADTEST}},
    [CAT_CAMERA] = {PS_KIND_CAMERA, PS_INSERT_CAMERA, PG_CAMERA, PK_CAMERA, 4,
                    {AP_CAMERA, AP_MIRROR, AP_LAPSE, AP_GALLERY}},
    [CAT_AUDIO] = {PS_KIND_AUDIO, PS_INSERT_AUDIO, PG_AUDIO, PK_AUDIO, 4,
                   {AP_RECORDER, AP_MONITOR, AP_TUNER, AP_PLAYBACK}},
    [CAT_DRIVE] = {PS_KIND_DRIVE, PS_INSERT_DRIVE, PG_DRIVE, PK_DRIVE, 2, {AP_FILES, AP_COPY}},
    [CAT_MIDI] = {PS_KIND_MIDI, PS_INSERT_MIDI, PG_MIDI, PK_MIDI, 1, {AP_SYNTH}},
    [CAT_LIBRARY] = {PS_KIND_LIBRARY, PS_INSERT_LIBRARY, PG_LIBRARY, PK_NONE, 3, {AP_GALLERY, AP_NOTES, AP_PLAYBACK}},
    [CAT_INSPECT] = {PS_KIND_INSPECT, PS_INSERT_ANY, PG_INSPECT, PK_NONE, 1, {AP_INSPECT}},
};

static const char *const k_page_names[P__COUNT] = {
    "home",    "kind",    "inspect",  "device",  "typewriter", "notes",    "piano",    "paint",
    "game",    "padtest", "camera",   "mirror",  "lapse",      "gallery",  "photo",    "recorder",
    "monitor", "tuner",   "playback", "files",   "file_view",  "copy",     "synth",    "settings",
    "language", "wifi",   "wifi_pw",  "about",
};

/* ---- shared helpers --------------------------------------------------------- */
uint32_t ui_rand(app_ui_t *a)
{
    uint32_t x = a->seed ? a->seed : 0x9E3779B9u;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    a->seed = x;
    return x;
}

const app_dev_t *ui_dev(const app_ui_t *a, uint8_t addr)
{
    for (int i = 0; i < a->snap.ndev && i < APP_DEVS; i++) {
        if (a->snap.dev[i].addr == addr) {
            return &a->snap.dev[i];
        }
    }
    return NULL;
}

const app_dev_t *ui_first(const app_ui_t *a, app_kind_t kind)
{
    for (int i = 0; i < a->snap.ndev && i < APP_DEVS; i++) {
        const app_dev_t *d = &a->snap.dev[i];
        bool match = d->kind == kind;
        /* a composite keyboard+touchpad counts as a mouse too */
        match |= kind == PK_MOUSE && (d->caps & PCAP_POINTER);
        match |= kind == PK_KEYBOARD && (d->caps & PCAP_KEYS);
        match |= kind == PK_AUDIO && (d->caps & (PCAP_MIC | PCAP_SPK));
        if (match && d->status != PDS_UNSUPPORTED) {
            return d;
        }
    }
    return NULL;
}

bool ui_has(const app_ui_t *a, app_kind_t kind)
{
    return kind == PK_NONE || ui_first(a, kind) != NULL;
}

void ui_inval(app_ui_t *a, prect_t r)
{
    r = prect_intersect(r, prect(0, 0, PG_W, PG_H));
    if (!prect_empty(r)) {
        a->dirty = prect_empty(a->dirty) ? r : prect_union(a->dirty, r);
    }
}

void ui_invalidate(app_ui_t *a)
{
    a->dirty = prect(0, 0, PG_W, PG_H);
    a->hits_stale = true;
}

void app_ui_invalidate(app_ui_t *a)
{
    ui_invalidate(a);
}

void ui_toast(app_ui_t *a, const char *text)
{
    snprintf(a->toast, sizeof(a->toast), "%s", text);
    a->toast_until = a->now + TOAST_MS;
    ui_inval(a, prect(40, 404, 400, 60));
}

void ui_reset_contact(app_ui_t *a)
{
    a->down = false;
    a->edge = false;
    a->drag = false;
    a->moved = false;
    a->pressed = A_NONE;
}

void ui_confirm(app_ui_t *a, confirm_t c)
{
    a->sheet = SH_CONFIRM;
    a->confirm = c;
    ui_reset_contact(a);
    ui_invalidate(a);
}

void ui_set_list(app_ui_t *a, int top, int h, int content_h)
{
    a->list_top = (int16_t)top;
    a->list_h = (int16_t)h;
    a->content_h = content_h;
    int32_t max = (int32_t)content_h - (int32_t)h;
    max = max < 0 ? 0 : max;
    if (a->scroll > max) {
        a->scroll = max;
    }
    if (a->scroll < 0) {
        a->scroll = 0;
    }
}

/* ---- pages ------------------------------------------------------------------ */
static void enter(app_ui_t *a, page_t p)
{
    a->page_ms = a->now;
    a->scroll = 0;
    a->fling = 0;
    a->list_top = 0;
    a->list_h = PG_H;
    a->content_h = 0;
    a->focus = A_NONE;
    if (p == P_DEVICE) {
        a->log_n = 0;
    }
    ui_keys_enter(a, p);
    ui_play_enter(a, p);
    ui_media_enter(a, p);
    ui_sound_enter(a, p);
    ui_files_enter(a, p);
    ui_wifi_enter(a, p);
}

static void leave(app_ui_t *a, page_t p)
{
    ui_keys_leave(a, p);
    ui_play_leave(a, p);
    ui_media_leave(a, p);
    ui_sound_leave(a, p);
    ui_files_leave(a, p);
}

void ui_open(app_ui_t *a, page_t page)
{
    if (page == a->page) {
        return;
    }
    leave(a, a->page);
    if (a->depth < LEN(a->stack)) {
        a->stack[a->depth++] = a->page;
    }
    a->page = page;
    a->sheet = SH_NONE;
    ui_reset_contact(a);
    enter(a, page);
    ui_invalidate(a);
}

void ui_back(app_ui_t *a)
{
    if (a->sheet != SH_NONE) {
        a->sheet = SH_NONE;
        ui_reset_contact(a);
        ui_invalidate(a);
        return;
    }
    if (a->depth == 0) {
        return;
    }
    page_t from = a->page;
    uint16_t files_gen = a->files_gen;
    leave(a, from);
    a->page = a->stack[--a->depth];
    ui_reset_contact(a);
    enter(a, a->page);
    if (from == P_FILE_VIEW && a->page == P_FILES && a->files_gen == files_gen) {
        a->scroll = a->files_scroll;
    }
    ui_invalidate(a);
}

void ui_home(app_ui_t *a)
{
    leave(a, a->page);
    a->depth = 0;
    a->page = P_HOME;
    a->sheet = SH_NONE;
    ui_reset_contact(a);
    enter(a, P_HOME);
    ui_invalidate(a);
}

void ui_open_app(app_ui_t *a, app_id_t app)
{
    if ((unsigned)app >= AP__COUNT) {
        return;
    }
    if (app == AP_TYPEWRITER) {
        a->note_name[0] = 0;
    }
    if (app == AP_FILES) {
        snprintf(a->dir, sizeof(a->dir), "%s", "");
    }
    if (app == AP_GALLERY) {
        a->lib_kind = PM_PHOTO;
    }
    page_t page = (page_t)k_apps[app].page;
    if (page == a->page) {
        a->sheet = SH_NONE;
        ui_reset_contact(a);
        leave(a, a->page);
        enter(a, page);
        ui_invalidate(a);
        return;
    }
    ui_open(a, page);
}

/* ---- drawing ---------------------------------------------------------------- */
static void draw_page(ui_t *u)
{
    switch (u->a->page) {
    case P_HOME:
        ui_page_home(u);
        break;
    case P_KIND:
        ui_page_kind(u);
        break;
    case P_INSPECT:
        ui_page_inspect(u);
        break;
    case P_DEVICE:
        ui_page_device(u);
        break;
    case P_TYPEWRITER:
        ui_page_typewriter(u);
        break;
    case P_NOTES:
        ui_page_notes(u);
        break;
    case P_PIANO:
        ui_page_piano(u);
        break;
    case P_PAINT:
        ui_page_paint(u);
        break;
    case P_GAME:
        ui_page_game(u);
        break;
    case P_PADTEST:
        ui_page_padtest(u);
        break;
    case P_CAMERA:
    case P_MIRROR:
        ui_page_camera(u);
        break;
    case P_LAPSE:
        ui_page_lapse(u);
        break;
    case P_GALLERY:
        ui_page_gallery(u);
        break;
    case P_PHOTO:
        ui_page_photo(u);
        break;
    case P_RECORDER:
        ui_page_recorder(u);
        break;
    case P_MONITOR:
        ui_page_monitor(u);
        break;
    case P_TUNER:
        ui_page_tuner(u);
        break;
    case P_PLAYBACK:
        ui_page_playback(u);
        break;
    case P_FILES:
        ui_page_files(u);
        break;
    case P_FILE_VIEW:
        ui_page_file_view(u);
        break;
    case P_COPY:
        ui_page_copy(u);
        break;
    case P_SYNTH:
        ui_page_synth(u);
        break;
    case P_SETTINGS:
        ui_page_settings(u);
        break;
    case P_LANGUAGE:
        ui_page_language(u);
        break;
    case P_WIFI:
        ui_page_wifi(u);
        break;
    case P_WIFIPW:
        ui_page_wifi_pw(u);
        break;
    case P_ABOUT:
        ui_page_about(u);
        break;
    default:
        break;
    }
}

static void refresh_hits(app_ui_t *a)
{
    a->nhits = 0;
    ui_t u = {a, NULL};
    draw_page(&u);
    if (a->sheet != SH_NONE) {
        a->nhits = 0; /* a sheet is modal */
        ui_draw_sheet(&u);
    }
    a->hits_stale = false;
}

static const hit_t *find_hit(const app_ui_t *a, uint16_t act)
{
    for (int i = 0; i < a->nhits; i++) {
        if (a->hits[i].act == act) {
            return &a->hits[i];
        }
    }
    return NULL;
}

static bool focusable(const hit_t *h)
{
    return h->kind != K_SCRIM && h->kind != K_SURFACE;
}

static prect_t focus_rect(const hit_t *h)
{
    return prect(h->r.x - 5, h->r.y - 5, h->r.w + 10, h->r.h + 10);
}

static void draw_toast(app_ui_t *a, pg_t *g)
{
    if (!a->toast[0] || (int32_t)(a->now - a->toast_until) >= 0) {
        return;
    }
    prun_t r = rt(PF_D22, C_INK, a->toast, 0);
    int w = (int)pg_runs_width(&r, 1) + 48;
    w = w > 400 ? 400 : w;
    int x = (PG_W - w) / 2;
    pg_rrect(g, x, 412, w, 44, 22, OPQ(0x262A26), OPQ(C_LANE_BORDER), 1);
    char cut[96];
    r = fit(r, w - 32, cut, sizeof(cut));
    pg_text(g, x + 16, 412, w - 32, 44, &r, 1, PA_CENTER);
}

static void draw_cursor(app_ui_t *a, pg_t *g)
{
    if (!a->cursor_on) {
        return;
    }
    int x = a->cur_x, y = a->cur_y;
    for (int row = 0; row < CURSOR_H - 3; row++) {
        int w = row < 12 ? row + 1 : 12 - (row - 12) * 3;
        if (w > 0) {
            pg_fill(g, x, y + row, w + 1, 1, OPQ(C_BLACK));
        }
        if (row >= 1 && w > 2) {
            pg_fill(g, x + 1, y + row, w - 1, 1, OPQ(a->mouse_buttons ? C_BRAND : C_INK));
        }
    }
    /* tail */
    pg_capsule(g, x + 5.f, y + 12.f, x + 8.5f, y + 18.f, 1.6f, OPQ(C_BLACK));
    pg_capsule(g, x + 5.5f, y + 12.5f, x + 8.f, y + 17.f, 0.8f, OPQ(C_INK));
}

prect_t app_ui_render(app_ui_t *a)
{
    if (a->hits_stale) {
        refresh_hits(a);
    }
    prect_t d = a->dirty;
    if (prect_empty(d)) {
        return d;
    }
    pg_t g = {a->fb, a->stride, d};
    pg_fill(&g, 0, 0, PG_W, PG_H, OPQ(C_BLACK));
    ui_t u = {a, &g};
    draw_page(&u);
    if (a->sheet != SH_NONE) {
        ui_draw_sheet(&u);
    }
    if (a->focus_on && a->focus != A_NONE) {
        const hit_t *h = find_hit(a, a->focus);
        if (h) {
            prect_t f = focus_rect(h);
            pg_rrect(&g, f.x, f.y, f.w, f.h, h->radius + 5, 0, OPQ(C_BRAND), 2.5f);
        }
    }
    draw_toast(a, &g);
    draw_cursor(a, &g);
    a->dirty = prect(0, 0, 0, 0);
    return d;
}

/* ---- clicks ----------------------------------------------------------------- */
static void click(app_ui_t *a, uint16_t act)
{
    if (act == A_NONE) {
        return;
    }
    if (a->pf.haptic) {
        a->pf.haptic(a->pf.ctx);
    }
    if (a->sheet != SH_NONE) {
        ui_sheet_click(a, act);
        return;
    }
    if (act == A_BACK) {
        ui_back(a);
        return;
    }
    if (act == A_GEAR) {
        ui_open(a, P_SETTINGS);
        return;
    }
    switch (a->page) {
    case P_HOME:
    case P_KIND:
    case P_SETTINGS:
    case P_LANGUAGE:
    case P_ABOUT:
        ui_home_click(a, act);
        break;
    case P_INSPECT:
    case P_DEVICE:
        ui_inspect_click(a, act);
        break;
    case P_TYPEWRITER:
    case P_NOTES:
    case P_PIANO:
        ui_keys_click(a, act);
        break;
    case P_PAINT:
    case P_GAME:
    case P_PADTEST:
        ui_play_click(a, act);
        break;
    case P_CAMERA:
    case P_MIRROR:
    case P_LAPSE:
    case P_GALLERY:
    case P_PHOTO:
        ui_media_click(a, act);
        break;
    case P_RECORDER:
    case P_MONITOR:
    case P_TUNER:
    case P_PLAYBACK:
    case P_SYNTH:
        ui_sound_click(a, act);
        break;
    case P_FILES:
    case P_FILE_VIEW:
    case P_COPY:
        ui_files_click(a, act);
        break;
    case P_WIFI:
    case P_WIFIPW:
        ui_wifi_click(a, act);
        break;
    default:
        break;
    }
}

/* ---- touch (and mouse clicks, which arrive as touches at the cursor) --------- */
static const hit_t *hit_at(const app_ui_t *a, int x, int y)
{
    for (int i = a->nhits - 1; i >= 0; i--) {
        if (prect_hits(a->hits[i].r, x, y)) {
            return &a->hits[i];
        }
    }
    return NULL;
}

static void surface(app_ui_t *a, int x, int y, bool down)
{
    switch (a->page) {
    case P_PAINT:
    case P_GAME:
        ui_paint_pointer(a, x, y, down);
        break;
    case P_PIANO:
        ui_keys_pointer(a, x, y, down);
        break;
    case P_SYNTH:
        ui_synth_pointer(a, x, y, down);
        break;
    default:
        break;
    }
}

static void press_changed(app_ui_t *a, uint16_t act)
{
    if (a->pressed == act) {
        return;
    }
    const hit_t *old = find_hit(a, a->pressed), *now = find_hit(a, act);
    if (old && old->kind != K_SURFACE) {
        ui_inval(a, focus_rect(old));
    }
    if (now && now->kind != K_SURFACE) {
        ui_inval(a, focus_rect(now));
    }
    a->pressed = act;
}

void app_ui_pointer(app_ui_t *a, int x, int y, bool pressed, uint32_t now)
{
    a->now = now;
    if (a->hits_stale) {
        refresh_hits(a);
    }
    if (pressed && !a->down) {
        a->down = true;
        a->moved = a->drag = false;
        a->x0 = (int16_t)x;
        a->y0 = (int16_t)y;
        a->fling = 0;
        a->edge = x < EDGE_PX && a->page != P_HOME && a->sheet == SH_NONE && !(a->page == P_PAINT && y >= PAINT_Y);
        if (a->focus_on) {
            a->focus_on = false;
            ui_invalidate(a);
        }
        const hit_t *h = hit_at(a, x, y);
        press_changed(a, h ? h->act : A_NONE);
        if (h && h->kind == K_SURFACE && !a->edge) {
            surface(a, x, y, true);
        }
        return;
    }
    if (!a->down) {
        return;
    }
    if (pressed) {
        int dx = x - a->x0, dy = y - a->y0;
        a->moved |= abs(dx) > DRAG_PX || abs(dy) > DRAG_PX;
        const hit_t *ph = find_hit(a, a->pressed);
        bool on_surface = ph && ph->kind == K_SURFACE;
        if (a->edge) {
            if (dx > EDGE_BACK_PX && abs(dy) < dx) {
                a->down = false;
                a->edge = false;
                press_changed(a, A_NONE);
                ui_back(a);
            }
        } else if (on_surface) {
            surface(a, x, y, true);
        } else if (!a->drag && a->content_h > a->list_h && abs(dy) > DRAG_PX && abs(dy) > abs(dx) &&
                   a->y0 >= a->list_top && a->y0 < a->list_top + a->list_h) {
            a->drag = true;
            a->drag_scroll0 = a->scroll;
            a->drag_last_y = (int16_t)y;
            a->drag_last_ms = now;
            press_changed(a, A_NONE);
        }
        if (a->drag) {
            int32_t old = a->scroll;
            a->scroll = a->drag_scroll0 - dy;
            ui_set_list(a, a->list_top, a->list_h, a->content_h);
            uint32_t dt = now - a->drag_last_ms;
            if (dt > 0 && dt < 100) {
                a->fling = (float)(a->drag_last_y - y) / (float)dt;
            }
            a->drag_last_y = (int16_t)y;
            a->drag_last_ms = now;
            if (a->scroll != old) {
                ui_invalidate(a);
            }
        } else if (a->moved && !on_surface) {
            const hit_t *h = hit_at(a, x, y);
            if (!h || h->act != a->pressed) {
                press_changed(a, A_NONE);
            }
        }
        return;
    }
    /* release */
    a->down = false;
    uint16_t act = a->pressed;
    const hit_t *h = find_hit(a, act);
    bool on_surface = h && h->kind == K_SURFACE;
    press_changed(a, A_NONE);
    if (on_surface) {
        surface(a, x, y, false);
        return;
    }
    if (a->drag) {
        a->drag = false;
        if (now - a->drag_last_ms > 80) {
            a->fling = 0;
        }
        return;
    }
    a->fling = 0;
    const hit_t *up = hit_at(a, x, y);
    if (up && up->act == act) {
        click(a, act);
    }
}

void app_ui_key_ai(app_ui_t *a, uint32_t now)
{
    a->now = now;
    ui_back(a);
}

/* ---- keyboard / gamepad / dial focus -------------------------------------------- */
static void focus_first(app_ui_t *a)
{
    for (int pass = 0; pass < 2; pass++) {
        for (int i = 0; i < a->nhits; i++) {
            const hit_t *h = &a->hits[i];
            if (focusable(h) && h->act != A_BACK && (pass || h->kind != K_HEADER)) {
                a->focus = h->act;
                return;
            }
        }
    }
    a->focus = a->nhits ? a->hits[0].act : A_NONE;
}

static void focus_show(app_ui_t *a)
{
    if (a->hits_stale) {
        refresh_hits(a);
    }
    if (!a->focus_on || !find_hit(a, a->focus)) {
        focus_first(a);
    }
    a->focus_on = true;
    ui_invalidate(a);
}

static void scroll_by(app_ui_t *a, int px)
{
    int32_t old = a->scroll;
    a->scroll = a->scroll + px;
    ui_set_list(a, a->list_top, a->list_h, a->content_h);
    if (a->scroll != old) {
        ui_invalidate(a);
        refresh_hits(a);
    }
}

/* Moves the focus to the nearest target in a direction (dx, dy one of -1/0/1);
 * at the edge of a scrolling list the list moves instead. */
static void focus_move(app_ui_t *a, int dx, int dy)
{
    bool was = a->focus_on;
    focus_show(a);
    if (!was) {
        return;
    }
    for (int attempt = 0; attempt < 2; attempt++) {
        const hit_t *cur = find_hit(a, a->focus);
        if (!cur) {
            focus_first(a);
            return;
        }
        float cx = cur->r.x + cur->r.w / 2.f, cy = cur->r.y + cur->r.h / 2.f;
        const hit_t *best = NULL;
        float best_d = 1e9f;
        for (int i = 0; i < a->nhits; i++) {
            const hit_t *h = &a->hits[i];
            if (h == cur || !focusable(h)) {
                continue;
            }
            float hx = h->r.x + h->r.w / 2.f, hy = h->r.y + h->r.h / 2.f;
            float along = dx ? (hx - cx) * dx : (hy - cy) * dy;
            float across = dx ? fabsf(hy - cy) : fabsf(hx - cx);
            if (along <= 4) {
                continue;
            }
            float d = along + across * 2.5f;
            if (d < best_d) {
                best_d = d;
                best = h;
            }
        }
        if (best) {
            a->focus = best->act;
            const hit_t *f = find_hit(a, a->focus);
            /* keep a focused list row fully visible */
            if (f && f->kind == K_ROW && a->content_h > a->list_h) {
                if (f->r.y < a->list_top + 4) {
                    scroll_by(a, f->r.y - a->list_top - 8);
                } else if (f->r.y + f->r.h > a->list_top + a->list_h - 4) {
                    scroll_by(a, f->r.y + f->r.h - (a->list_top + a->list_h) + 8);
                }
            }
            ui_invalidate(a);
            return;
        }
        if (dy && a->content_h > a->list_h) {
            scroll_by(a, dy * 72);
            continue;
        }
        return;
    }
}

static void focus_cycle(app_ui_t *a, int dir)
{
    bool was = a->focus_on;
    focus_show(a);
    if (!was || a->nhits == 0) {
        return;
    }
    int at = 0;
    for (int i = 0; i < a->nhits; i++) {
        if (a->hits[i].act == a->focus) {
            at = i;
        }
    }
    for (int step = 0; step < a->nhits; step++) {
        at = (at + dir + a->nhits) % a->nhits;
        if (focusable(&a->hits[at])) {
            a->focus = a->hits[at].act;
            break;
        }
    }
    ui_invalidate(a);
}

static void focus_activate(app_ui_t *a)
{
    if (!a->focus_on) {
        focus_show(a);
        return;
    }
    uint16_t act = a->focus;
    if (find_hit(a, act)) {
        click(a, act);
    }
}

/* ---- USB input ----------------------------------------------------------------- */
static void cursor_moved(app_ui_t *a, int x, int y)
{
    ui_inval(a, prect(a->cur_x - 1, a->cur_y - 1, CURSOR_W + 2, CURSOR_H + 2));
    a->cur_x = (int16_t)(x < 0 ? 0 : x > PG_W - 2 ? PG_W - 2 : x);
    a->cur_y = (int16_t)(y < 0 ? 0 : y > PG_H - 2 ? PG_H - 2 : y);
    ui_inval(a, prect(a->cur_x - 1, a->cur_y - 1, CURSOR_W + 2, CURSOR_H + 2));
}

static void mouse(app_ui_t *a, const app_input_t *ev, uint32_t now)
{
    if (!a->cursor_on) {
        a->cursor_on = true;
        a->cur_x = PG_W / 2;
        a->cur_y = PG_H / 2;
    }
    a->cursor_ms = now;
    int dx = ev->mouse.dx, dy = ev->mouse.dy;
    /* gentle acceleration: slow moves stay precise, fast ones cross the panel */
    float sp = hypotf((float)dx, (float)dy);
    float gain = sp < 4 ? 1.f : sp < 12 ? 1.5f : 2.2f;
    cursor_moved(a, a->cur_x + (int)lroundf(dx * gain), a->cur_y + (int)lroundf(dy * gain));
    uint8_t was = a->mouse_buttons, b = ev->mouse.buttons;
    a->mouse_buttons = b;
    bool left = b & 1, was_left = was & 1;
    if (left != was_left) {
        app_ui_pointer(a, a->cur_x, a->cur_y, left, now);
    } else if (left && (dx || dy)) {
        app_ui_pointer(a, a->cur_x, a->cur_y, true, now);
    }
    if ((b & 2) && !(was & 2) && a->page != P_PAINT && a->page != P_GAME) {
        ui_back(a);
    }
    if (ev->mouse.wheel && a->content_h > a->list_h && a->page != P_PAINT) {
        scroll_by(a, -ev->mouse.wheel * 48);
    }
}

static bool page_input(app_ui_t *a, const app_input_t *ev)
{
    if (a->sheet != SH_NONE) {
        return false;
    }
    switch (a->page) {
    case P_TYPEWRITER:
    case P_PIANO:
    case P_NOTES:
        return ui_keys_input(a, ev);
    case P_PAINT:
    case P_GAME:
    case P_PADTEST:
        return ui_play_input(a, ev);
    case P_CAMERA:
    case P_MIRROR:
    case P_LAPSE:
    case P_GALLERY:
    case P_PHOTO:
        return ui_media_input(a, ev);
    case P_RECORDER:
    case P_MONITOR:
    case P_TUNER:
    case P_PLAYBACK:
    case P_SYNTH:
        return ui_sound_input(a, ev);
    case P_WIFIPW:
        return ui_wifi_input(a, ev);
    default:
        return false;
    }
}

static void key_nav(app_ui_t *a, uint8_t usage, uint8_t mods)
{
    switch (usage) {
    case KU_UP:
        focus_move(a, 0, -1);
        break;
    case KU_DOWN:
        focus_move(a, 0, 1);
        break;
    case KU_LEFT:
        focus_move(a, -1, 0);
        break;
    case KU_RIGHT:
        focus_move(a, 1, 0);
        break;
    case KU_TAB:
        focus_cycle(a, (mods & (KM_LSHIFT | KM_RSHIFT)) ? -1 : 1);
        break;
    case KU_ENTER:
    case KU_SPACE:
        focus_activate(a);
        break;
    case KU_ESC:
    case KU_BACKSPACE:
        ui_back(a);
        break;
    case KU_PGDN:
        scroll_by(a, a->list_h - 60);
        break;
    case KU_PGUP:
        scroll_by(a, -(a->list_h - 60));
        break;
    case KU_HOME:
        if (mods & (KM_LGUI | KM_RGUI)) {
            ui_home(a);
        }
        break;
    default:
        break;
    }
}

static void pad_nav(app_ui_t *a, const app_input_t *ev, uint32_t now)
{
    uint32_t b = ev->pad.buttons, pressed = b & ~a->pad_buttons;
    a->pad_buttons = b;
    int dx = 0, dy = 0;
    if (pressed & PAD_UP) {
        dy = -1;
    } else if (pressed & PAD_DOWN) {
        dy = 1;
    } else if (pressed & PAD_LEFT) {
        dx = -1;
    } else if (pressed & PAD_RIGHT) {
        dx = 1;
    }
    /* left stick: one step when pushed, then repeats while held */
    int sx = ev->pad.lx > STICK_NAV ? 1 : ev->pad.lx < -STICK_NAV ? -1 : 0;
    int sy = ev->pad.ly > STICK_NAV ? 1 : ev->pad.ly < -STICK_NAV ? -1 : 0;
    bool fresh = (sx && (a->pad_lx > -STICK_NAV && a->pad_lx < STICK_NAV)) ||
                 (sy && (a->pad_ly > -STICK_NAV && a->pad_ly < STICK_NAV));
    a->pad_lx = ev->pad.lx;
    a->pad_ly = ev->pad.ly;
    if (!dx && !dy && (sx || sy) && (fresh || now - a->pad_repeat_ms > PAD_REPEAT_MS * 2)) {
        dy = sy;
        dx = sy ? 0 : sx;
        a->pad_repeat_ms = now;
    }
    if (dx || dy) {
        focus_move(a, dx, dy);
    }
    if (pressed & PAD_A) {
        focus_activate(a);
    }
    if (pressed & PAD_B) {
        ui_back(a);
    }
    if (pressed & PAD_HOME) {
        ui_home(a);
    }
}

void app_ui_input(app_ui_t *a, const app_input_t *ev, uint32_t now)
{
    a->now = now;
    if (a->hits_stale) {
        refresh_hits(a);
    }
    ui_inspect_input(a, ev);
    if (ev->kind == PI_MOUSE) {
        /* the cursor moves and clicks first; pages add their own use (eraser, size) */
        mouse(a, ev, now);
        page_input(a, ev);
        return;
    }
    if (page_input(a, ev)) {
        if (ev->kind == PI_PAD) {
            a->pad_buttons = ev->pad.buttons;
        }
        return;
    }
    switch (ev->kind) {
    case PI_KEY:
        if (ev->key.down) {
            key_nav(a, ev->key.usage, ev->key.mods);
        }
        break;
    case PI_PAD:
        pad_nav(a, ev, now);
        break;
    case PI_DIAL:
        if (ev->dial.delta) {
            focus_cycle(a, ev->dial.delta > 0 ? 1 : -1);
        }
        if (ev->dial.press_changed && ev->dial.down) {
            focus_activate(a);
        }
        break;
    case PI_MEDIA:
        if (ev->media.down && a->pf.audio_volume &&
            (ev->media.usage == MU_VOL_UP || ev->media.usage == MU_VOL_DOWN)) {
            int v = a->snap.volume + (ev->media.usage == MU_VOL_UP ? 6 : -6);
            a->pf.audio_volume(a->pf.ctx, (uint8_t)(v < 0 ? 0 : v > 100 ? 100 : v));
        } else if (ev->media.down && ev->media.usage == MU_MUTE && a->pf.audio_mute) {
            a->pf.audio_mute(a->pf.ctx, !a->snap.muted);
        }
        break;
    default:
        break;
    }
}

/* ---- tick -------------------------------------------------------------------- */
static uint32_t fnv(uint32_t h, const void *p, size_t n)
{
    const uint8_t *b = p;
    for (size_t i = 0; i < n; i++) {
        h = (h ^ b[i]) * 16777619u;
    }
    return h;
}
#define MIX(h, f) h = fnv(h, &(f), sizeof(f))

/* Facts a page redraws for; fast-moving values (levels, pictures, pitch) are
 * redrawn by the pages' own ticks. */
static uint32_t coarse(const app_snapshot_t *s)
{
    uint32_t h = 2166136261u;
    MIX(h, s->bus);
    MIX(h, s->ndev);
    MIX(h, s->dev_gen);
    MIX(h, s->overcurrent);
    MIX(h, s->brightness);
    MIX(h, s->battery);
    MIX(h, s->battery_ma);
    MIX(h, s->charging);
    MIX(h, s->wifi_connected);
    MIX(h, s->wifi_scanning);
    MIX(h, s->scan_gen);
    MIX(h, s->join_gen);
    MIX(h, s->join);
    MIX(h, s->join_fail);
    MIX(h, s->nand_ok);
    MIX(h, s->nand_free_kb);
    MIX(h, s->nand_total_kb);
    MIX(h, s->n_media);
    MIX(h, s->media_gen);
    MIX(h, s->pic_gen);
    MIX(h, s->cam);
    MIX(h, s->cam_w);
    MIX(h, s->cam_h);
    MIX(h, s->cam_fps);
    MIX(h, s->cam_streams);
    MIX(h, s->cam_stream);
    MIX(h, s->lapse_on);
    MIX(h, s->lapse_frames);
    MIX(h, s->usb_mic);
    MIX(h, s->usb_spk);
    MIX(h, s->volume);
    MIX(h, s->muted);
    MIX(h, s->source);
    MIX(h, s->sink);
    MIX(h, s->recording);
    MIX(h, s->playing);
    MIX(h, s->monitoring);
    MIX(h, s->drive);
    MIX(h, s->drive_gen);
    MIX(h, s->drive_free_mb);
    MIX(h, s->drive_total_mb);
    MIX(h, s->copy);
    MIX(h, s->copy_done);
    MIX(h, s->copy_total);
    MIX(h, s->synth_wave);
    h = fnv(h, s->clock, strlen(s->clock));
    h = fnv(h, s->ip, strlen(s->ip));
    h = fnv(h, s->ssid, strlen(s->ssid));
    h = fnv(h, s->join_ssid, strlen(s->join_ssid));
    h = fnv(h, s->playing_name, strlen(s->playing_name));
    h = fnv(h, s->drive_label, strlen(s->drive_label));
    for (int i = 0; i < s->ndev && i < APP_DEVS; i++) {
        MIX(h, s->dev[i].kind);
        MIX(h, s->dev[i].status);
        MIX(h, s->dev[i].reason);
        MIX(h, s->dev[i].caps);
        MIX(h, s->dev[i].speed);
        MIX(h, s->dev[i].ma);
    }
    return h;
}

/* New devices bring up the plug-in card; removed ones a short note. */
static void watch_devices(app_ui_t *a)
{
    const app_snapshot_t *s = &a->snap;
    if (a->dev_seen && s->dev_gen == a->dev_gen) {
        return;
    }
    bool first = !a->dev_seen;
    a->dev_seen = true;
    a->dev_gen = s->dev_gen;
    for (int k = 0; k < a->n_known; k++) {
        if (!ui_dev(a, a->known[k])) {
            if (a->sheet == SH_CARD && a->card_addr == a->known[k]) {
                a->sheet = SH_NONE;
                ui_reset_contact(a);
                ui_invalidate(a);
            }
            if (!first) {
                char t[64];
                snprintf(t, sizeof(t), "%s · %s", S(a, PS_CARD_GONE), a->card_addr == a->known[k] ? a->card_name : "USB");
                ui_toast(a, t);
            }
        }
    }
    if (a->sheet == SH_CARD) {
        const app_dev_t *cd = ui_dev(a, a->card_addr);
        if (cd) {
            ui_card_refresh(a, cd);
            ui_invalidate(a);
        }
    }
    const app_dev_t *fresh = NULL;
    for (int i = 0; i < s->ndev && i < APP_DEVS; i++) {
        bool known = false;
        for (int k = 0; k < a->n_known; k++) {
            known |= a->known[k] == s->dev[i].addr;
        }
        if (!known && s->dev[i].kind != PK_HUB && (!fresh || s->dev[i].kind < fresh->kind)) {
            fresh = &s->dev[i];
        }
    }
    a->n_known = 0;
    for (int i = 0; i < s->ndev && i < APP_DEVS; i++) {
        a->known[a->n_known++] = s->dev[i].addr;
    }
    if (fresh && !first) {
        ui_card_for(a, fresh);
    }
}

bool app_ui_tick(app_ui_t *a, uint32_t now)
{
    a->now = now;
    if (a->pf.snapshot) {
        a->pf.snapshot(a->pf.ctx, &a->snap);
    }
    watch_devices(a);
    uint32_t sig = coarse(&a->snap);
    if (sig != a->sig) {
        a->sig = sig;
        ui_invalidate(a);
    }
    if (a->toast[0] && (int32_t)(now - a->toast_until) >= 0) {
        a->toast[0] = 0;
        ui_inval(a, prect(40, 404, 400, 60));
    }
    if (a->fling != 0 && !a->down) {
        int32_t old = a->scroll;
        a->scroll = a->scroll + (int32_t)(a->fling * 16);
        a->fling *= 0.92f;
        if (fabsf(a->fling) < 0.05f) {
            a->fling = 0;
        }
        ui_set_list(a, a->list_top, a->list_h, a->content_h);
        if (a->scroll == old) {
            a->fling = 0;
        } else {
            ui_invalidate(a);
        }
    }
    /* the cursor fades out once no mouse is plugged in */
    if (a->cursor_on && !ui_has(a, PK_MOUSE) && now - a->cursor_ms > 1500) {
        a->cursor_on = false;
        ui_inval(a, prect(a->cur_x - 1, a->cur_y - 1, CURSOR_W + 2, CURSOR_H + 2));
    }
    ui_keys_tick(a);
    ui_play_tick(a);
    ui_media_tick(a);
    ui_sound_tick(a);
    ui_files_tick(a);
    ui_wifi_tick(a);
    return !prect_empty(a->dirty);
}

/* ---- life cycle --------------------------------------------------------------- */
app_ui_t *app_ui_create(const app_platform_t *pf, app_lang_t lang, uint16_t *fb, int stride)
{
    app_ui_t *a = calloc(1, sizeof(*a));
    if (!a) {
        return NULL;
    }
    a->text = calloc(1, APP_TEXT_MAX + 1);
    a->files = calloc(APP_FILES, sizeof(app_file_t));
    if (!a->text || !a->files) {
        app_ui_destroy(a);
        return NULL;
    }
    a->pf = *pf;
    a->lang = lang;
    a->fb = fb;
    a->stride = stride;
    a->page = P_HOME;
    a->octave = 4;
    a->pen_size = 6;
    a->lapse_every = 5;
    a->seed = 0x2545F491u;
    enter(a, P_HOME);
    ui_invalidate(a);
    return a;
}

void app_ui_destroy(app_ui_t *a)
{
    if (!a) {
        return;
    }
    free(a->canvas);
    free(a->text);
    free(a->files);
    free(a);
}

const char *app_ui_page_name(const app_ui_t *a)
{
    return k_page_names[a->page];
}

bool app_ui_sheet_open(const app_ui_t *a)
{
    return a->sheet != SH_NONE;
}

int app_ui_hit_list(const app_ui_t *a, char *out, int cap)
{
    if (!a || !out || cap <= 0) {
        return 0;
    }
    out[0] = 0;
    int n = 0;
    for (int i = 0; i < a->nhits && n < cap - 48; i++) {
        const hit_t *h = &a->hits[i];
        int w = snprintf(out + n, (size_t)(cap - n), "%u %d %d %d %d %u %d\n", h->act, h->r.x, h->r.y, h->r.w, h->r.h,
                         h->kind, (int)h->radius);
        if (w < 0 || w >= cap - n) {
            break;
        }
        n += w;
    }
    return n;
}

/* Host checks: "page" or "page:arg" (kind:N, device:addr). */
bool app_ui_scenario(app_ui_t *a, const char *name, uint32_t now)
{
    a->now = now;
    if (a->pf.snapshot) {
        a->pf.snapshot(a->pf.ctx, &a->snap);
    }
    char base[24];
    const char *arg = strchr(name, ':');
    size_t n = arg ? (size_t)(arg - name) : strlen(name);
    if (n >= sizeof(base)) {
        return false;
    }
    memcpy(base, name, n);
    base[n] = 0;
    for (int p = 0; p < P__COUNT; p++) {
        if (strcmp(base, k_page_names[p]) != 0) {
            continue;
        }
        if (p == P_KIND) {
            int c = arg ? atoi(arg + 1) : 0;
            a->cat = (uint8_t)(c >= 0 && c < CAT__COUNT ? c : 0);
        } else if (p == P_DEVICE) {
            a->dev_addr = (uint8_t)(arg ? atoi(arg + 1) : (a->snap.ndev ? a->snap.dev[0].addr : 0));
        } else if (p == P_PHOTO) {
            int sel = arg ? atoi(arg + 1) : 0;
            a->file_sel = sel < 0 ? 0 : sel;
            a->n_files = 0;
        }
        if (p == P_HOME) {
            ui_home(a);
        } else {
            ui_open(a, (page_t)p);
        }
        return true;
    }
    if (strcmp(base, "card") == 0 && a->snap.ndev) {
        ui_card_for(a, &a->snap.dev[a->snap.ndev - 1]);
        return true;
    }
    if (strcmp(base, "focus") == 0) {
        focus_show(a);
        return true;
    }
    if (strcmp(base, "cursor") == 0) {
        a->cursor_on = true;
        a->cursor_ms = now;
        cursor_moved(a, 300, 200);
        return true;
    }
    if (strcmp(base, "lang") == 0) {
        a->lang = arg && strcmp(arg + 1, "en") == 0 ? APP_LANG_EN : APP_LANG_ZH;
        ui_invalidate(a);
        return true;
    }
    return false;
}
