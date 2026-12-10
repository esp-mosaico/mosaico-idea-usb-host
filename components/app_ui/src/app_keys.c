// SPDX-License-Identifier: Apache-2.0
// TYPEWRITER (notes typed on a USB keyboard, saved under /nand/usb_host/notes),
// NOTES (the saved ones) and KEY PIANO (letter keys or touch play notes on the
// board speaker).
#include <time.h>

#include "app_draw.h"

#define PAPER_X 20
#define PAPER_Y 84
#define PAPER_W 440
#define PAPER_H 340
#define TEXT_X (PAPER_X + 18)
#define TEXT_W (PAPER_W - 36)
#define LINE_H 34
#define BLINK_MS 530
#define ROW_H 64
#define ROW_GAP 8

/* piano: 11 white keys from C, 7 black */
#define KEYS_Y 196
#define KEYS_H 236
#define WHITE_W 40
#define BLACK_W 26
#define BLACK_H 140
static const uint8_t k_white_semi[11] = {0, 2, 4, 5, 7, 9, 11, 12, 14, 16, 17};
static const uint8_t k_white_usage[11] = {0x04, 0x16, 0x07, 0x09, 0x0A, 0x0B, 0x0D, 0x0E, 0x0F, 0x33, 0x34};
static const char k_white_label[11] = {'A', 'S', 'D', 'F', 'G', 'H', 'J', 'K', 'L', ';', '\''};
/* black key i sits after white key k_black_after[i] */
static const uint8_t k_black_semi[7] = {1, 3, 6, 8, 10, 13, 15};
static const uint8_t k_black_after[7] = {0, 1, 3, 4, 5, 7, 8};
static const uint8_t k_black_usage[7] = {0x1A, 0x08, 0x17, 0x1C, 0x18, 0x12, 0x13};
static const char k_black_label[7] = {'W', 'E', 'T', 'Y', 'U', 'O', 'P'};
static const char *const k_note_names[12] = {"C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B"};

/* ---- text layout --------------------------------------------------------------- */
static int utf8_prev(const char *s, int pos)
{
    if (pos <= 0) {
        return 0;
    }
    int p = pos - 1;
    while (p > 0 && ((uint8_t)s[p] & 0xC0) == 0x80) {
        p--;
    }
    return p;
}

static int utf8_step(const char *s, int len, int pos, uint32_t *cp_out)
{
    if (pos >= len) {
        if (cp_out) {
            *cp_out = 0;
        }
        return len;
    }
    const char *p = s + pos;
    uint32_t cp = pg_utf8_next(&p);
    int next = (int)(p - s);
    if (next <= pos) {
        next = pos + 1;
    }
    if (next > len) {
        next = len;
    }
    if (cp_out) {
        *cp_out = cp;
    }
    return next;
}

static void layout(app_ui_t *a)
{
    a->n_lines = 0;
    int start = 0, last_brk = -1;
    float w = 0;
    uint32_t prev = 0;
    a->line_start[a->n_lines++] = 0;
    for (int i = 0; i < a->text_len && a->n_lines < LEN(a->line_start);) {
        uint32_t cp = 0;
        int next = utf8_step(a->text, a->text_len, i, &cp);
        if (cp == '\n') {
            start = next;
            a->line_start[a->n_lines++] = (uint16_t)start;
            w = 0;
            prev = 0;
            last_brk = -1;
            i = next;
            continue;
        }
        bool cjk = cp >= 0x2E80;
        if (cjk && i > start) {
            last_brk = i;
        }
        float adv = pg_char_advance(PF_T24, prev, cp);
        if (w + adv > TEXT_W && i > start) {
            int brk = last_brk > start ? last_brk : i;
            a->line_start[a->n_lines++] = (uint16_t)brk;
            start = brk;
            w = 0;
            prev = 0;
            for (int j = brk; j < i;) {
                uint32_t jcp = 0;
                j = utf8_step(a->text, a->text_len, j, &jcp);
                w += pg_char_advance(PF_T24, prev, jcp);
                prev = jcp;
            }
            last_brk = -1;
            adv = pg_char_advance(PF_T24, prev, cp);
        }
        if (cp == ' ' || cjk) {
            last_brk = next;
        }
        w += adv;
        prev = cp;
        i = next;
    }
}

static int line_of(const app_ui_t *a, int pos)
{
    int l = 0;
    while (l + 1 < a->n_lines && a->line_start[l + 1] <= pos) {
        l++;
    }
    return l;
}

static int line_end(const app_ui_t *a, int l)
{
    int e = l + 1 < a->n_lines ? a->line_start[l + 1] : a->text_len;
    if (e > a->line_start[l] && e <= a->text_len && e > 0 && a->text[e - 1] == '\n') {
        e--;
    }
    return e;
}

static float x_in_line(const app_ui_t *a, int l, int pos)
{
    float w = 0;
    uint32_t prev = 0;
    int lim = pos < a->text_len ? pos : a->text_len;
    for (int i = a->line_start[l]; i < lim;) {
        uint32_t cp = 0;
        i = utf8_step(a->text, lim, i, &cp);
        w += pg_char_advance(PF_T24, prev, cp);
        prev = cp;
    }
    return w;
}

static int pos_at_x(const app_ui_t *a, int l, float x)
{
    float w = 0;
    uint32_t prev = 0;
    int e = line_end(a, l);
    for (int i = a->line_start[l]; i < e;) {
        uint32_t cp = 0;
        int next = utf8_step(a->text, e, i, &cp);
        float adv = pg_char_advance(PF_T24, prev, cp);
        if (w + adv / 2 > x) {
            return i;
        }
        w += adv;
        prev = cp;
        i = next;
    }
    return e;
}

static int visible_lines(void)
{
    return (PAPER_H - 24) / LINE_H;
}

static int first_line(const app_ui_t *a)
{
    int cl = line_of(a, a->caret), n = visible_lines();
    return cl >= n ? cl - n + 1 : 0;
}

/* ---- notes --------------------------------------------------------------------- */
static bool save_note(app_ui_t *a)
{
    if (!a->pf.note_save || (a->text_len == 0 && !a->note_name[0])) {
        return false;
    }
    char saved[APP_FILE_NAME];
    a->text[a->text_len] = 0;
    if (!a->pf.note_save(a->pf.ctx, a->note_name, a->text, saved, sizeof(saved))) {
        ui_toast(a, S(a, a->snap.nand_ok ? PS_COMMON_NAND_FULL : PS_COMMON_NAND_MISSING));
        return false;
    }
    snprintf(a->note_name, sizeof(a->note_name), "%s", saved);
    a->text_dirty = false;
    ui_toast(a, S(a, PS_COMMON_SAVED));
    return true;
}

static void insert(app_ui_t *a, const char *s, int n)
{
    if (a->text_len + n > APP_TEXT_MAX) {
        return;
    }
    memmove(a->text + a->caret + n, a->text + a->caret, (size_t)(a->text_len - a->caret));
    memcpy(a->text + a->caret, s, (size_t)n);
    a->text_len += n;
    a->caret += n;
    a->text[a->text_len] = 0;
    a->text_dirty = true;
}

static void erase(app_ui_t *a, int at, int n)
{
    if (at < 0 || n <= 0 || at + n > a->text_len) {
        return;
    }
    memmove(a->text + at, a->text + at + n, (size_t)(a->text_len - at - n));
    a->text_len -= n;
    a->text[a->text_len] = 0;
    if (a->caret > at) {
        a->caret = a->caret - n < at ? at : a->caret - n;
    }
    a->text_dirty = true;
}

static bool typewriter_key(app_ui_t *a, const app_input_t *ev)
{
    if (ev->kind != PI_KEY || !ev->key.down) {
        return ev->kind == PI_KEY;
    }
    uint8_t u = ev->key.usage, m = ev->key.mods;
    bool ctrl = m & (KM_LCTRL | KM_RCTRL | KM_LGUI | KM_RGUI);
    if (u == KU_ESC) {
        ui_back(a); /* leaving saves */
        return true;
    }
    if (ctrl && u == 0x16) { /* Ctrl/Cmd+S */
        save_note(a);
        return true;
    }
    if (ctrl) {
        return true;
    }
    int cl = line_of(a, a->caret);
    switch (u) {
    case KU_ENTER:
        insert(a, "\n", 1);
        break;
    case KU_TAB:
        insert(a, "    ", 4);
        break;
    case KU_BACKSPACE:
        if (a->caret > 0) {
            int prev = utf8_prev(a->text, a->caret);
            erase(a, prev, a->caret - prev);
        }
        break;
    case KU_DELETE:
        if (a->caret < a->text_len) {
            int next = utf8_step(a->text, a->text_len, a->caret, NULL);
            erase(a, a->caret, next - a->caret);
        }
        break;
    case KU_LEFT:
        a->caret = utf8_prev(a->text, a->caret);
        break;
    case KU_RIGHT:
        if (a->caret < a->text_len) {
            a->caret = utf8_step(a->text, a->text_len, a->caret, NULL);
        }
        break;
    case KU_UP:
    case KU_DOWN: {
        int to = cl + (u == KU_UP ? -1 : 1);
        if (to >= 0 && to < a->n_lines) {
            a->caret = pos_at_x(a, to, x_in_line(a, cl, a->caret));
        }
        break;
    }
    case KU_HOME:
        a->caret = a->line_start[cl];
        break;
    case KU_END:
        a->caret = line_end(a, cl);
        break;
    default:
        if (ev->key.cp >= 0x20 && ev->key.cp < 0x7F) {
            char c = (char)ev->key.cp;
            insert(a, &c, 1);
        }
        break;
    }
    layout(a);
    ui_inval(a, prect(0, PAPER_Y, PG_W, PG_H - PAPER_Y));
    return true;
}

void ui_page_typewriter(ui_t *u)
{
    app_ui_t *a = u->a;
    header(u, NULL, "save", A_BTN0);
    text1(u, 124, 16, 232, 48, PA_CENTER,
          title(26, C_INK, a->note_name[0] ? a->note_name : S(a, PS_APP_TYPEWRITER_NAME), 0));
    if (a->note_name[0]) {
        ui_icon(u, "trash", 365, 27, 26, C_INK);
        hit(u, 356, 16, 44, 48, 22, K_HEADER, A_BTN1);
    }
    rr(u, PAPER_X, PAPER_Y, PAPER_W, PAPER_H, 18, OPQ(C_PAD_BG), OPQ(C_LANE_BORDER), 1);
    bool kbd = ui_has(a, PK_KEYBOARD);
    if (a->text_len == 0) {
        text1(u, TEXT_X, PAPER_Y + 12, TEXT_W, LINE_H, PA_LEFT,
              rt(PF_T24, C_FAINT, S(a, kbd ? PS_TW_EMPTY : PS_INSERT_KEYBOARD), 0));
    }
    int first = first_line(a), n = visible_lines();
    char buf[160];
    for (int l = first; l < a->n_lines && l < first + n; l++) {
        int s = a->line_start[l], e = line_end(a, l);
        int len = e - s;
        if (len >= (int)sizeof(buf)) {
            len = (int)sizeof(buf) - 1;
            while (len > 0 && ((uint8_t)a->text[s + len] & 0xC0) == 0x80) {
                len--;
            }
        }
        memcpy(buf, a->text + s, (size_t)len);
        buf[len] = 0;
        int y = PAPER_Y + 12 + (l - first) * LINE_H;
        if (len) {
            prun_t r = rt(PF_T24, C_INK, buf, 0);
            text(u, TEXT_X, y, TEXT_W + 4, LINE_H, PA_LEFT, &r, 1);
        }
    }
    if (kbd && ((a->now - a->page_ms) / BLINK_MS) % 2 == 0) {
        int cl = line_of(a, a->caret);
        if (cl >= first && cl < first + n) {
            int cx = TEXT_X + (int)x_in_line(a, cl, a->caret);
            if (cx > PAPER_X + PAPER_W - 6) {
                cx = PAPER_X + PAPER_W - 6;
            }
            int cy = PAPER_Y + 12 + (cl - first) * LINE_H;
            fill(u, cx, cy + 4, 3, LINE_H - 8, OPQ(C_BRAND));
        }
    }
    char cnt[16];
    snprintf(cnt, sizeof(cnt), "%d", a->text_len);
    TX(u, 40, 428, 180, 40, PA_LEFT, num(24, C_DIM, cnt, 0), label(u, C_FAINT, S(a, PS_TW_CHARS), 6));
    text1(u, 200, 428, 240, 40, PA_RIGHT, body(C_FAINT, S(a, PS_TW_ESC), 0));
}

static void fmt_time(uint32_t t, char *out, int cap)
{
    if (!t) {
        snprintf(out, (size_t)cap, "-");
        return;
    }
    time_t tt = (time_t)t;
    struct tm tm;
    localtime_r(&tt, &tm);
    strftime(out, (size_t)cap, "%m-%d %H:%M", &tm);
}

void ui_page_notes(ui_t *u)
{
    app_ui_t *a = u->a;
    header(u, S(a, PS_APP_NOTES_NAME), NULL, A_NONE);
    int top = HEADER_H + 4;
    if (a->n_files == 0) {
        tile(u, PG_NOTE, 200, 160, 80, false);
        text1(u, 40, 260, 400, 40, PA_CENTER, title(22, C_DIM, S(a, PS_COMMON_EMPTY), 0));
        return;
    }
    ui_set_list(a, top, LIST_BOTTOM - top, a->n_files * (ROW_H + ROW_GAP) - ROW_GAP + 4);
    pg_t clipped, *g = list_begin(u, &clipped);
    for (int i = 0; i < a->n_files; i++) {
        int y = top + 4 + i * (ROW_H + ROW_GAP) - a->scroll;
        if (!lane(u, 20, y, 440, ROW_H, false, (uint16_t)(A_ROW0 + (i < LIST_ROWS ? i : LIST_ROWS - 1)))) {
            continue;
        }
        char nm[APP_FILE_NAME], when[24], line[48];
        snprintf(nm, sizeof(nm), "%s", a->files[i].name);
        char *dot = strrchr(nm, '.');
        if (dot) {
            *dot = 0;
        }
        fmt_time(a->files[i].mtime, when, sizeof(when));
        snprintf(line, sizeof(line), "%lu B · %s", (unsigned long)a->files[i].size, when);
        tile(u, PG_NOTE, 36, y + 10, 44, true);
        text1(u, 94, y + 6, 320, 30, PA_LEFT, title(22, C_INK, nm, 0));
        text1(u, 94, y + 34, 320, 26, PA_LEFT, body(C_DIM, line, 0));
        chevron(u, 428, y + ROW_H / 2, C_SEC);
    }
    list_end(u, g);
}

/* ---- piano ------------------------------------------------------------------------ */
static void piano_note(app_ui_t *a, int semi, bool on)
{
    if (semi < 0 || semi >= PIANO_KEYS) {
        return;
    }
    uint32_t bit = 1u << semi;
    if (on == ((a->piano_held & bit) != 0)) {
        return;
    }
    a->piano_held = on ? a->piano_held | bit : a->piano_held & ~bit;
    int note = 12 * (a->octave + 1) + semi;
    if (a->pf.synth_note) {
        a->pf.synth_note(a->pf.ctx, (uint8_t)note, 100, on);
    }
    /* from the big note name (y 84) down through the keys */
    ui_inval(a, prect(20, 84, 440, KEYS_Y + KEYS_H - 84));
}

static int key_at(int x, int y)
{
    int x0 = (PG_W - 11 * WHITE_W) / 2;
    if (y < KEYS_Y || y >= KEYS_Y + KEYS_H || x < x0 || x >= x0 + 11 * WHITE_W) {
        return -1;
    }
    if (y < KEYS_Y + BLACK_H) {
        for (int i = 0; i < 7; i++) {
            int bx = x0 + (k_black_after[i] + 1) * WHITE_W - BLACK_W / 2;
            if (x >= bx && x < bx + BLACK_W) {
                return k_black_semi[i];
            }
        }
    }
    return k_white_semi[(x - x0) / WHITE_W];
}

void ui_keys_pointer(app_ui_t *a, int x, int y, bool down)
{
    int k = down ? key_at(x, y) : -1;
    /* only the key under the finger is released by it, not keyboard-held ones */
    uint32_t touch = a->piano_touch;
    if (touch && (k < 0 || touch != (1u << k))) {
        for (int s = 0; s < PIANO_KEYS; s++) {
            if (touch & (1u << s)) {
                piano_note(a, s, false);
            }
        }
        a->piano_touch = 0;
    }
    if (k >= 0 && !(a->piano_touch & (1u << k))) {
        piano_note(a, k, true);
        a->piano_touch = 1u << k;
    }
}

void ui_page_piano(ui_t *u)
{
    app_ui_t *a = u->a;
    header(u, S(a, PS_APP_PIANO_NAME), NULL, A_NONE);
    char oct[8];
    snprintf(oct, sizeof(oct), "C%d", a->octave);
    button(u, 24, 86, 60, 60, "-", 28, B_OUTLINE, A_BTN0);
    TX(u, 84, 86, 132, 60, PA_CENTER, num(32, C_INK, oct, 0));
    button(u, 216, 86, 60, 60, "+", 28, B_OUTLINE, A_BTN1);
    /* the last note played, big */
    int last = -1;
    for (int s = PIANO_KEYS - 1; s >= 0; s--) {
        if (a->piano_held & (1u << s)) {
            last = s;
            break;
        }
    }
    if (last >= 0) {
        char n[8];
        int note = 12 * (a->octave + 1) + last;
        snprintf(n, sizeof(n), "%s%d", k_note_names[note % 12], note / 12 - 1);
        TX(u, 290, 84, 160, 60, PA_RIGHT, title(40, C_BRAND, n, 0));
    }
    text1(u, 28, 154, 424, 36, PA_LEFT, body(C_DIM, S(a, ui_has(a, PK_KEYBOARD) ? PS_PI_HINT : PS_PI_MOUSE), 0));
    int x0 = (PG_W - 11 * WHITE_W) / 2;
    for (int i = 0; i < 11; i++) {
        bool on = a->piano_held & (1u << k_white_semi[i]);
        int x = x0 + i * WHITE_W;
        rr(u, x + 1, KEYS_Y, WHITE_W - 2, KEYS_H, 6, OPQ(on ? C_BRAND : C_INK), 0, 0);
        char l[2] = {k_white_label[i], 0};
        TX(u, x, KEYS_Y + KEYS_H - 40, WHITE_W, 32, PA_CENTER, title(20, on ? C_BLACK : C_DIM, l, 0));
    }
    for (int i = 0; i < 7; i++) {
        bool on = a->piano_held & (1u << k_black_semi[i]);
        int x = x0 + (k_black_after[i] + 1) * WHITE_W - BLACK_W / 2;
        rr(u, x, KEYS_Y, BLACK_W, BLACK_H, 5, OPQ(on ? C_BRAND : C_BLACK), OPQ(C_LANE_BORDER), 1);
        char l[2] = {k_black_label[i], 0};
        TX(u, x, KEYS_Y + BLACK_H - 34, BLACK_W, 28, PA_CENTER, title(20, on ? C_BLACK : C_FAINT, l, 0));
    }
    hit(u, x0, KEYS_Y, 11 * WHITE_W, KEYS_H, 0, K_SURFACE, A_SURFACE);
}

static bool piano_key(app_ui_t *a, const app_input_t *ev)
{
    if (ev->kind != PI_KEY) {
        return false;
    }
    uint8_t u = ev->key.usage;
    if (u == KU_ESC) {
        if (ev->key.down) {
            ui_back(a);
        }
        return true;
    }
    for (int i = 0; i < 11; i++) {
        if (k_white_usage[i] == u) {
            piano_note(a, k_white_semi[i], ev->key.down);
            return true;
        }
    }
    for (int i = 0; i < 7; i++) {
        if (k_black_usage[i] == u) {
            piano_note(a, k_black_semi[i], ev->key.down);
            return true;
        }
    }
    if (ev->key.down && (u == 0x1D || u == 0x1B || u == KU_LEFT || u == KU_RIGHT)) { /* Z / X */
        bool up = u == 0x1B || u == KU_RIGHT;
        for (int s = 0; s < PIANO_KEYS; s++) {
            piano_note(a, s, false);
        }
        a->octave = (int8_t)(a->octave + (up ? 1 : -1));
        a->octave = a->octave < 1 ? 1 : a->octave > 7 ? 7 : a->octave;
        ui_invalidate(a);
        return true;
    }
    return u != KU_TAB && u != KU_ENTER && u != KU_UP && u != KU_DOWN;
}

/* ---- dispatch ---------------------------------------------------------------------- */
bool ui_keys_input(app_ui_t *a, const app_input_t *ev)
{
    switch (a->page) {
    case P_TYPEWRITER:
        return typewriter_key(a, ev);
    case P_PIANO:
        return piano_key(a, ev);
    default:
        return false;
    }
}

bool ui_keys_click(app_ui_t *a, uint16_t act)
{
    switch (a->page) {
    case P_TYPEWRITER:
        if (act == A_BTN0) {
            save_note(a);
        } else if (act == A_BTN1 && a->note_name[0]) {
            a->lib_kind = PM_NOTE;
            ui_confirm(a, CF_DELETE_NOTE);
        }
        return true;
    case P_NOTES:
        if (act >= A_ROW0 && act <= A_ROW_LAST && act - A_ROW0 < a->n_files) {
            a->file_sel = act - A_ROW0;
            snprintf(a->note_name, sizeof(a->note_name), "%s", a->files[a->file_sel].name);
            ui_open(a, P_TYPEWRITER);
        }
        return true;
    case P_PIANO:
        if (act == A_BTN0 || act == A_BTN1) {
            app_input_t ev = {.kind = PI_KEY};
            ev.key.usage = act == A_BTN1 ? 0x1B : 0x1D;
            ev.key.down = true;
            piano_key(a, &ev);
        }
        return true;
    default:
        return false;
    }
}

void ui_keys_enter(app_ui_t *a, page_t p)
{
    if (p == P_TYPEWRITER) {
        a->text_len = 0;
        a->caret = 0;
        a->text_dirty = false;
        if (a->note_name[0] && a->pf.note_load) {
            int n = a->pf.note_load(a->pf.ctx, a->note_name, a->text, APP_TEXT_MAX + 1);
            a->text_len = n > 0 ? (n > APP_TEXT_MAX ? APP_TEXT_MAX : n) : 0;
            a->caret = a->text_len;
        }
        a->text[a->text_len] = 0;
        layout(a);
    } else if (p == P_NOTES) {
        a->lib_kind = PM_NOTE;
        ui_lib_reload(a);
    } else if (p == P_PIANO) {
        a->piano_held = 0;
        a->piano_touch = 0;
    }
}

void ui_keys_leave(app_ui_t *a, page_t p)
{
    if (p == P_TYPEWRITER && a->text_dirty && (a->text_len > 0 || a->note_name[0])) {
        save_note(a);
    } else if (p == P_PIANO) {
        for (int s = 0; s < PIANO_KEYS; s++) {
            piano_note(a, s, false);
        }
    }
}

/* the caret blinks */
void ui_keys_tick(app_ui_t *a)
{
    if (a->page == P_TYPEWRITER && a->sheet == SH_NONE && ui_has(a, PK_KEYBOARD)) {
        uint32_t phase = (a->now - a->page_ms) / BLINK_MS;
        if (phase != a->blink_phase) {
            a->blink_phase = phase;
            int cl = line_of(a, a->caret), first = first_line(a);
            if (cl >= first && cl < first + visible_lines()) {
                int cx = TEXT_X + (int)x_in_line(a, cl, a->caret);
                if (cx > PAPER_X + PAPER_W - 6) {
                    cx = PAPER_X + PAPER_W - 6;
                }
                ui_inval(a, prect(cx - 1, PAPER_Y + 12 + (cl - first) * LINE_H, 6, LINE_H));
            }
        }
    }
}
