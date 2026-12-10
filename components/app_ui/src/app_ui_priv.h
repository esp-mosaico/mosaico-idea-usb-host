// SPDX-License-Identifier: Apache-2.0
// Internal state of the USB Host UI. Pages are drawn and hit-tested by the same
// functions (ui_t.g == NULL means "collect hits only"), so a control's drawing
// and its touch target can never drift apart.
#pragma once

#include "app_ui.h"

/* ESP-Mosaico dark OLED palette */
#define C_BLACK 0x0B0D0C
#define C_INK 0xF4F3ED
#define C_SEC 0xC4C8BF
#define C_DIM 0x92988F
#define C_FAINT 0x6A6C74
#define C_BRAND 0xFF7040
#define C_LANE_BG 0x171A17
#define C_LANE_BORDER 0x2A2E29
#define C_RULE 0x2E2F30
#define C_LANE_ON_BG 0x2A2019
#define C_DOT_OFF 0x1F2023
#define C_PAD_BG 0x0E0E0F
#define C_BACK_BG 0x1B1E1A
#define C_OK 0x8FD694

typedef enum {
    CAT_KEYBOARD = 0,
    CAT_MOUSE,
    CAT_GAMEPAD,
    CAT_CAMERA,
    CAT_AUDIO,
    CAT_DRIVE,
    CAT_MIDI,
    CAT_LIBRARY,
    CAT_INSPECT,
    CAT__COUNT,
} cat_t;

typedef enum {
    P_HOME = 0,
    P_KIND,
    P_INSPECT,
    P_DEVICE,
    P_TYPEWRITER,
    P_NOTES,
    P_PIANO,
    P_PAINT,
    P_GAME,
    P_PADTEST,
    P_CAMERA,
    P_MIRROR,
    P_LAPSE,
    P_GALLERY,
    P_PHOTO,
    P_RECORDER,
    P_MONITOR,
    P_TUNER,
    P_PLAYBACK,
    P_FILES,
    P_FILE_VIEW,
    P_COPY,
    P_SYNTH,
    P_SETTINGS,
    P_LANGUAGE,
    P_WIFI,
    P_WIFIPW,
    P_ABOUT,
    P__COUNT,
} page_t;

typedef enum {
    AP_TYPEWRITER = 0,
    AP_NOTES,
    AP_PIANO,
    AP_PAINT,
    AP_GAME,
    AP_PADTEST,
    AP_CAMERA,
    AP_MIRROR,
    AP_LAPSE,
    AP_GALLERY,
    AP_RECORDER,
    AP_MONITOR,
    AP_TUNER,
    AP_PLAYBACK,
    AP_FILES,
    AP_COPY,
    AP_SYNTH,
    AP_INSPECT,
    AP__COUNT,
} app_id_t;

typedef struct {
    uint8_t page;
    uint16_t name, desc; /* ps_id_t */
    uint8_t glyph;       /* app_glyph_id_t */
    uint8_t needs;       /* app_kind_t it cannot run without; PK_NONE: any */
} app_info_t;

#define CAT_APPS 5
typedef struct {
    uint16_t name, hint; /* ps_id_t */
    uint8_t glyph;
    uint8_t kind; /* app_kind_t; PK_NONE: always available */
    uint8_t n;
    uint8_t apps[CAT_APPS];
} cat_info_t;

extern const app_info_t k_apps[AP__COUNT];
extern const cat_info_t k_cats[CAT__COUNT];

typedef enum { SH_NONE = 0, SH_CARD, SH_CONFIRM } sheet_t;
typedef enum { CF_NONE = 0, CF_DELETE_PHOTO, CF_DELETE_NOTE, CF_VIBE, CF_FORGET } confirm_t;

enum {
    A_NONE = 0,
    A_SCRIM,
    A_BACK,
    A_GEAR,
    A_SH_OK,
    A_SH_CANCEL,
    A_CARD_INSPECT,
    A_CARD_APP0,
    A_CARD_APP_LAST = A_CARD_APP0 + 3,
    A_SURFACE,
    A_ROW0,
    A_ROW_LAST = A_ROW0 + APP_FILES, /* FILES also has a parent row. */
    A_BTN0,
    A_BTN_LAST = A_BTN0 + 31,
    A_KEY0,
    A_KEY_LAST = A_KEY0 + 127,
};
#define A_BTN1 (A_BTN0 + 1)
#define A_BTN2 (A_BTN0 + 2)
#define A_BTN3 (A_BTN0 + 3)
#define A_BTN4 (A_BTN0 + 4)
#define A_BTN5 (A_BTN0 + 5)

typedef enum { K_HEADER = 0, K_BUTTON, K_PRIMARY, K_ROW, K_SURFACE, K_KEY, K_SCRIM } hit_kind_t;

typedef struct {
    prect_t r;
    float radius;
    uint8_t kind;
    uint16_t act;
} hit_t;

#define MAX_HITS 96
#define LIST_ROWS 64
#define INSPECT_LOG 6
#define ROCKS 10
#define PIANO_KEYS 25

typedef struct {
    float x, y, vx, vy, r;
    bool live;
} rock_t;

typedef struct {
    int16_t x, y;
    float vx, vy;
} spark_t;

struct app_ui {
    app_platform_t pf;
    app_snapshot_t snap;
    app_lang_t lang;
    uint16_t *fb;
    int stride;
    prect_t dirty;
    bool hits_stale;
    uint32_t now, page_ms;

    page_t page;
    page_t stack[16];
    uint8_t depth;
    uint8_t cat;        /* P_KIND */
    uint8_t dev_addr;   /* P_DEVICE */
    sheet_t sheet;
    confirm_t confirm;

    /* plug-in card */
    uint8_t known[APP_DEVS], n_known;
    uint16_t dev_gen;
    bool dev_seen;
    uint8_t card_addr, card_kind, card_n, card_apps[4];
    char card_name[APP_NAME_MAX];
    /* toast */
    char toast[64];
    uint32_t toast_until;

    /* contact */
    bool down, edge, drag, moved;
    int16_t x0, y0;
    uint16_t pressed;
    int32_t scroll, drag_scroll0;
    int16_t drag_last_y;
    uint32_t drag_last_ms;
    float fling;
    int16_t list_top, list_h; /* viewport of the scrolling list on this page */
    int32_t content_h;

    /* keyboard / gamepad focus and the mouse cursor */
    uint16_t focus;
    bool focus_on;
    int16_t cur_x, cur_y;
    bool cursor_on;
    uint8_t mouse_buttons;
    uint32_t cursor_ms;
    uint32_t pad_buttons;
    int8_t pad_lx, pad_ly;
    uint32_t pad_repeat_ms;
    uint32_t sig; /* coarse snapshot facts last drawn */

    /* hit list of the current screen */
    hit_t hits[MAX_HITS];
    int nhits;

    /* INSPECTOR */
    char log[INSPECT_LOG][48];
    uint8_t log_n;

    /* TYPEWRITER / NOTES */
    char *text;
    int text_len, caret;
    char note_name[APP_FILE_NAME];
    bool text_dirty;
    uint16_t line_start[400];
    int n_lines;
    app_file_t *files; /* APP_FILES */
    int n_files, file_sel;

    uint32_t blink_phase;

    /* PIANO / SYNTH */
    uint32_t piano_held, piano_touch;
    int8_t octave;
    uint8_t synth_held[16];

    /* PAINT */
    uint16_t *canvas; /* PAINT_W x PAINT_H */
    int16_t pen_x, pen_y;
    bool pen_down;
    uint8_t pen_size;
    uint8_t ink;
    int16_t erase_x, erase_y;
    bool erasing;
    bool paint_hint; /* the hint at the bottom is on screen */
    uint8_t arrows; /* arrow keys held: 1 left, 2 right, 4 up, 8 down */
    uint8_t lives;
    uint32_t frame_ms;

    /* GAME */
    uint8_t game_state; /* 0 ready, 1 playing, 2 over */
    float ship_x, ship_y;
    rock_t rocks[ROCKS];
    uint32_t score, best, spawn_ms, hit_ms;
    uint32_t star_ms; /* time played: the stars drift only while a game runs */
    uint32_t seed;
    spark_t sparks[12];

    /* PAD TEST */
    app_input_t pad;
    bool pad_seen;

    /* CAMERA / GALLERY */
    bool mirror;
    uint32_t cam_gen, shot_ms;
    uint8_t lapse_every;
    int lapse_frame;
    app_media_t lib_kind; /* PLAYBACK / NOTES / GALLERY lists */
    uint16_t lib_gen;      /* snap.media_gen when the list was read */

    /* SOUND */
    uint8_t mon_from;
    uint8_t last_note, last_vel;
    int16_t synth_touch;
    uint32_t sound_sig;

    /* FILES */
    char dir[APP_PATH_MAX];
    char view_path[APP_PATH_MAX];
    uint8_t view_type;
    uint16_t files_gen;
    int32_t files_scroll;

    /* WI-FI */
    app_ap_t aps[APP_APS];
    uint8_t n_aps, scan_seen;
    char pw_ssid[33];
    char pw[APP_PASS_MAX + 1];
    uint8_t pw_len, kb_layer;
    bool pw_shown, join_mine, pw_short, kbd_typing;
    uint8_t join_seen;
};

typedef struct {
    app_ui_t *a;
    pg_t *g; /* NULL: hit collection pass */
} ui_t;

#define PAINT_X 0
#define PAINT_Y 80
#define PAINT_W 480
#define PAINT_H 400

static inline const char *S(const app_ui_t *a, ps_id_t id)
{
    return ps_get(a->lang, id);
}

/* app_ui.c */
void ui_open(app_ui_t *a, page_t page);
void ui_back(app_ui_t *a);
void ui_home(app_ui_t *a);
void ui_open_app(app_ui_t *a, app_id_t app);
void ui_invalidate(app_ui_t *a);
void ui_inval(app_ui_t *a, prect_t r);
void ui_toast(app_ui_t *a, const char *text);
void ui_confirm(app_ui_t *a, confirm_t c);
void ui_reset_contact(app_ui_t *a);
void ui_set_list(app_ui_t *a, int top, int h, int content_h);
const app_dev_t *ui_dev(const app_ui_t *a, uint8_t addr);
const app_dev_t *ui_first(const app_ui_t *a, app_kind_t kind);
bool ui_has(const app_ui_t *a, app_kind_t kind);
uint32_t ui_rand(app_ui_t *a);

/* app_home.c: HOME, device kinds, the plug-in card, sheets, settings */
void ui_page_home(ui_t *u);
void ui_page_kind(ui_t *u);
void ui_page_settings(ui_t *u);
void ui_page_language(ui_t *u);
void ui_page_about(ui_t *u);
void ui_draw_sheet(ui_t *u);
bool ui_home_click(app_ui_t *a, uint16_t act);
bool ui_sheet_click(app_ui_t *a, uint16_t act);
void ui_card_for(app_ui_t *a, const app_dev_t *d);
void ui_card_refresh(app_ui_t *a, const app_dev_t *d);
uint8_t ui_glyph_for_kind(uint8_t kind);
ps_id_t ui_kind_name(uint8_t kind);
ps_id_t ui_speed_name(uint8_t speed);
ps_id_t ui_status_name(uint8_t status);
ps_id_t ui_reason_name(uint8_t reason); /* PS__COUNT: none */
const char *ui_dev_name(const app_ui_t *a, const app_dev_t *d);
/* Reads the board library list of a->lib_kind into a->files. */
void ui_lib_reload(app_ui_t *a);

/* app_inspect.c */
void ui_page_inspect(ui_t *u);
void ui_page_device(ui_t *u);
bool ui_inspect_click(app_ui_t *a, uint16_t act);
void ui_inspect_input(app_ui_t *a, const app_input_t *ev);

/* app_keys.c: TYPEWRITER, NOTES, PIANO */
void ui_page_typewriter(ui_t *u);
void ui_page_notes(ui_t *u);
void ui_page_piano(ui_t *u);
bool ui_keys_click(app_ui_t *a, uint16_t act);
bool ui_keys_input(app_ui_t *a, const app_input_t *ev);
void ui_keys_enter(app_ui_t *a, page_t p);
void ui_keys_leave(app_ui_t *a, page_t p);
void ui_keys_pointer(app_ui_t *a, int x, int y, bool down);
void ui_keys_tick(app_ui_t *a);

/* app_play.c: PAINT, GAME, PAD TEST */
void ui_page_paint(ui_t *u);
void ui_page_game(ui_t *u);
void ui_page_padtest(ui_t *u);
bool ui_play_click(app_ui_t *a, uint16_t act);
bool ui_play_input(app_ui_t *a, const app_input_t *ev);
void ui_play_tick(app_ui_t *a);
void ui_play_enter(app_ui_t *a, page_t p);
void ui_play_leave(app_ui_t *a, page_t p);
void ui_paint_pointer(app_ui_t *a, int x, int y, bool down);

/* app_media.c: CAMERA, MIRROR, LAPSE, GALLERY, PHOTO */
void ui_page_camera(ui_t *u);
void ui_page_lapse(ui_t *u);
void ui_page_gallery(ui_t *u);
void ui_page_photo(ui_t *u);
bool ui_media_click(app_ui_t *a, uint16_t act);
bool ui_media_input(app_ui_t *a, const app_input_t *ev);
void ui_media_tick(app_ui_t *a);
void ui_media_enter(app_ui_t *a, page_t p);
void ui_media_leave(app_ui_t *a, page_t p);

/* app_sound.c: RECORDER, MONITOR, TUNER, PLAYBACK, SYNTH */
void ui_page_recorder(ui_t *u);
void ui_page_monitor(ui_t *u);
void ui_page_tuner(ui_t *u);
void ui_page_playback(ui_t *u);
void ui_page_synth(ui_t *u);
bool ui_sound_click(app_ui_t *a, uint16_t act);
bool ui_sound_input(app_ui_t *a, const app_input_t *ev);
void ui_sound_tick(app_ui_t *a);
void ui_sound_enter(app_ui_t *a, page_t p);
void ui_sound_leave(app_ui_t *a, page_t p);
void ui_synth_pointer(app_ui_t *a, int x, int y, bool down);

/* app_files.c: FILES, FILE VIEW, COPY */
void ui_page_files(ui_t *u);
void ui_page_file_view(ui_t *u);
void ui_page_copy(ui_t *u);
bool ui_files_click(app_ui_t *a, uint16_t act);
void ui_files_enter(app_ui_t *a, page_t p);
void ui_files_leave(app_ui_t *a, page_t p);
void ui_files_refresh(app_ui_t *a);
void ui_files_tick(app_ui_t *a);

/* app_wifi.c */
void ui_page_wifi(ui_t *u);
void ui_page_wifi_pw(ui_t *u);
bool ui_wifi_click(app_ui_t *a, uint16_t act);
bool ui_wifi_input(app_ui_t *a, const app_input_t *ev);
void ui_wifi_tick(app_ui_t *a);
void ui_wifi_enter(app_ui_t *a, page_t p);
