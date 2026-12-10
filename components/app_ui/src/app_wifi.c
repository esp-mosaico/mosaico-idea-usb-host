// SPDX-License-Identifier: Apache-2.0
// Wi-Fi pages (adapted for USB Host): the network list and the password
// page. The password can be typed on the screen keyboard or a USB keyboard.
#include "app_draw.h"

#define CARD_Y 84
#define LIST_Y 216
#define ROW_H 64
#define ROW_PITCH 72
#define KB_Y 200
#define KB_ROW 59
#define KEY_W 42
#define KEY_H 52
#define KEY_PITCH 46
#define KEY_BG 0x272A2D
#define KEY_LIGHT 0xF3F4F2
#define PASS_MIN 8

/* screen keyboard codes besides printable ASCII (A_KEY0 + code) */
enum { KC_SHIFT = 1, KC_MODE = 2, KC_DEL = 8, KC_GO = 13 };
enum { KB_LOWER = 0, KB_UPPER, KB_SYM, KB_SYM2 };

static const char *const k_rows[4][3] = {
    {"qwertyuiop", "asdfghjkl", "zxcvbnm"},
    {"QWERTYUIOP", "ASDFGHJKL", "ZXCVBNM"},
    {"1234567890", "@#$%&*-+=", "!?.,:/;"},
    {"1234567890", "_\\|~^[]{}", "<>()'\"`"},
};
static const int k_row_x[3] = {12, 35, 81};

static ps_id_t fail_text(uint8_t why)
{
    return why == PJF_PASSWORD ? PS_WIFI_FAIL_PW : why == PJF_NOT_FOUND ? PS_WIFI_FAIL_NF : PS_WIFI_FAIL_OTHER;
}

static bool join_is(const app_ui_t *a, app_join_t st)
{
    return a->join_mine && a->snap.join_gen == a->join_seen && a->snap.join == st;
}

/* ---- list -------------------------------------------------------------------------- */
static void bars(ui_t *u, int x, int y, int8_t rssi)
{
    int n = rssi >= -50 ? 4 : rssi >= -62 ? 3 : rssi >= -72 ? 2 : 1;
    for (int c = 0; c < 4; c++) {
        int h = 8 + c * 7;
        fill(u, x + c * 9, y + 30 - h, 6, h, OPQ(c < n ? C_INK : C_DOT_OFF));
    }
}

static void status_card(ui_t *u)
{
    app_ui_t *a = u->a;
    const app_snapshot_t *s = &a->snap;
    rr(u, 20, CARD_Y, 440, 96, 22, OPQ(C_LANE_BG), OPQ(C_LANE_BORDER), 1);
    const char *state, *name = s->ssid, *sub = NULL;
    uint32_t col = C_DIM;
    if (s->join == PJ_TRYING) {
        state = S(a, PS_WIFI_JOINING);
        name = s->join_ssid;
        col = C_BRAND;
    } else if (join_is(a, PJ_FAILED)) {
        state = S(a, fail_text(s->join_fail));
        name = s->join_ssid;
        col = C_BRAND;
    } else if (s->wifi_connected) {
        state = S(a, PS_WIFI_JOINED);
        sub = s->ip;
        col = C_BRAND;
    } else {
        state = S(a, PS_WIFI_OFFLINE);
    }
    TX(u, 40, CARD_Y + 8, 260, 26, PA_LEFT, sq(OPQ(col == C_BRAND ? C_BRAND : C_FAINT), 9, 0),
       label(u, col, state, 8));
    text1(u, 40, CARD_Y + 34, 270, 34, PA_LEFT, title(24, name[0] ? C_INK : C_SEC, name[0] ? name : "-", 0));
    if (sub && sub[0]) {
        TX(u, 40, CARD_Y + 66, 270, 26, PA_LEFT, body(C_DIM, sub, 0));
    }
    if (s->ssid[0]) {
        button(u, 320, CARD_Y + 18, 124, 60, S(a, PS_WIFI_FORGET), 22, B_OUTLINE, A_BTN1);
    }
}

void ui_page_wifi(ui_t *u)
{
    app_ui_t *a = u->a;
    const app_snapshot_t *s = &a->snap;
    header(u, S(a, PS_SET_WIFI), "refresh", A_BTN0);
    status_card(u);
    char found[48];
    if (s->wifi_scanning) {
        snprintf(found, sizeof(found), "%s", S(a, PS_WIFI_SCANNING));
    } else if (!a->n_aps) {
        snprintf(found, sizeof(found), "%s", S(a, PS_WIFI_NONE));
    } else {
        snprintf(found, sizeof(found), "%u %s", a->n_aps, S(a, PS_WIFI_FOUND));
    }
    TX(u, 28, 184, 424, 28, PA_LEFT, label(u, C_DIM, found, 0));
    ui_set_list(a, LIST_Y, LIST_BOTTOM - LIST_Y, a->n_aps * ROW_PITCH - (ROW_PITCH - ROW_H));
    pg_t clipped, *g = list_begin(u, &clipped);
    for (int i = 0; i < a->n_aps; i++) {
        const app_ap_t *ap = &a->aps[i];
        bool joined = s->wifi_connected && strcmp(ap->ssid, s->ssid) == 0;
        int y = LIST_Y + i * ROW_PITCH - a->scroll;
        if (!lane(u, 20, y, 440, ROW_H, joined, joined ? A_NONE : (uint16_t)(A_ROW0 + i))) {
            continue;
        }
        bars(u, 36, y + 17, ap->rssi);
        text1(u, 84, y + 4, 330, 32, PA_LEFT, title(22, C_INK, ap->ssid, 0));
        char det[48];
        snprintf(det, sizeof(det), "%s · %d dBm", S(a, joined ? PS_WIFI_JOINED : ap->open ? PS_WIFI_OPEN : PS_WIFI_SECURED),
                 ap->rssi);
        text1(u, 84, y + 34, 330, 26, PA_LEFT, body(joined ? C_BRAND : C_DIM, det, 0));
        if (!joined) {
            chevron(u, 428, y + ROW_H / 2, C_DIM);
        }
    }
    list_end(u, g);
}

/* ---- password ------------------------------------------------------------------------ */
static void key(ui_t *u, int x, int y, int w, int code, bool light)
{
    uint16_t act = (uint16_t)(A_KEY0 + code);
    bool down = u->a->pressed == act;
    rr(u, x, y, w, KEY_H, 8, OPQ(light ? (down ? 0xC9CCC7 : KEY_LIGHT) : (down ? 0x3D4145 : KEY_BG)), 0, 0);
    hit(u, x, y, w, KEY_H, 8, K_KEY, act);
}

static void keyboard(ui_t *u)
{
    app_ui_t *a = u->a;
    int layer = a->kb_layer;
    bool letters = layer <= KB_UPPER;
    for (int r = 0; r < 3; r++) {
        const char *row = k_rows[layer][r];
        int y = KB_Y + r * KB_ROW;
        for (int i = 0; row[i]; i++) {
            int x = k_row_x[r] + i * KEY_PITCH;
            char s[2] = {row[i], 0};
            key(u, x, y, KEY_W, (uint8_t)row[i], false);
            TX(u, x, y, KEY_W, KEY_H, PA_CENTER, title(24, C_INK, s, 0));
        }
    }
    int y2 = KB_Y + 2 * KB_ROW, y3 = KB_Y + 3 * KB_ROW;
    key(u, 12, y2, 60, KC_SHIFT, layer == KB_UPPER);
    if (letters) {
        ui_icon(u, "shift", 28, y2 + 12, 28, layer == KB_UPPER ? C_BLACK : C_INK);
    } else {
        TX(u, 12, y2, 60, KEY_H, PA_CENTER, title(20, C_INK, layer == KB_SYM ? "#+=" : "123", 0));
    }
    key(u, 408, y2, 60, KC_DEL, false);
    ui_icon(u, "erase", 424, y2 + 12, 28, C_INK);
    key(u, 12, y3, 76, KC_MODE, false);
    TX(u, 12, y3, 76, KEY_H, PA_CENTER, title(20, C_INK, letters ? "123" : "ABC", 0));
    key(u, 96, y3, 288, ' ', false);
    key(u, 392, y3, 76, KC_GO, true);
    TX(u, 392, y3, 76, KEY_H, PA_CENTER, title(22, C_BLACK, S(a, PS_WIFI_JOIN), 0));
}

static void field(ui_t *u)
{
    app_ui_t *a = u->a;
    rr(u, 20, 84, 440, 64, 16, OPQ(C_LANE_BG), OPQ(a->kbd_typing ? C_BRAND : 0x4A4B50), 1.5f);
    if (!a->pw_len) {
        text1(u, 36, 84, 340, 64, PA_LEFT, rt(PF_T24, C_FAINT, S(a, PS_WIFI_PASSWORD), 0));
    } else if (u->g) {
        char shown[APP_PASS_MAX * 3 + 1];
        int n = 0;
        for (int i = 0; i < a->pw_len; i++) {
            if (a->pw_shown) {
                shown[n++] = a->pw[i];
            } else {
                memcpy(shown + n, "\xe2\x80\xa2", 3);
                n += 3;
            }
        }
        shown[n] = 0;
        prun_t r = rt(PF_T24, C_INK, shown, 0);
        int step = a->pw_shown ? 1 : 3;
        while (pg_runs_width(&r, 1) > 340 && r.s[0]) {
            r.s += step;
        }
        text(u, 36, 84, 340, 64, PA_LEFT, &r, 1);
    }
    ui_icon(u, a->pw_shown ? "eyeOff" : "eye", 404, 101, 30, C_INK);
    hit(u, 384, 84, 76, 64, 16, K_BUTTON, A_BTN0);
}

void ui_page_wifi_pw(ui_t *u)
{
    app_ui_t *a = u->a;
    header(u, a->pw_ssid, NULL, A_NONE);
    field(u);
    const char *msg = NULL;
    uint32_t col = C_DIM;
    bool same_join = strcmp(a->snap.join_ssid, a->pw_ssid) == 0;
    if (same_join && join_is(a, PJ_TRYING)) {
        msg = S(a, PS_WIFI_JOINING);
        col = C_SEC;
    } else if (same_join && join_is(a, PJ_FAILED)) {
        msg = S(a, fail_text(a->snap.join_fail));
        col = C_BRAND;
    } else if (a->pw_short) {
        msg = S(a, PS_WIFI_SHORT);
        col = C_BRAND;
    } else if (ui_has(a, PK_KEYBOARD)) {
        msg = S(a, PS_WIFI_KBD_HINT);
    }
    if (msg) {
        text1(u, 28, 154, 424, 36, PA_LEFT, body(col, msg, 0));
    }
    keyboard(u);
}

/* ---- actions --------------------------------------------------------------------------- */
static void submit(app_ui_t *a)
{
    bool open = false;
    for (int i = 0; i < a->n_aps; i++) {
        if (strcmp(a->aps[i].ssid, a->pw_ssid) == 0) {
            open = a->aps[i].open;
        }
    }
    if (!open && a->pw_len < PASS_MIN) {
        a->pw_short = true;
        ui_invalidate(a);
        return;
    }
    a->pw[a->pw_len] = 0;
    if (a->pf.wifi_join) {
        a->pf.wifi_join(a->pf.ctx, a->pw_ssid, a->pw);
    }
    a->join_mine = true;
    a->join_seen = (uint8_t)(a->snap.join_gen + 1);
    memset(a->pw, 0, sizeof(a->pw));
    a->pw_len = 0;
    if (a->page == P_WIFIPW) {
        ui_back(a);
    } else {
        ui_invalidate(a);
    }
}

static void type_char(app_ui_t *a, char c)
{
    a->pw_short = false;
    if (a->pw_len < APP_PASS_MAX) {
        a->pw[a->pw_len++] = c;
    }
    ui_inval(a, prect(0, 80, PG_W, 116));
}

static void key_code(app_ui_t *a, int code)
{
    switch (code) {
    case KC_SHIFT:
        a->kb_layer = a->kb_layer == KB_LOWER ? KB_UPPER
                      : a->kb_layer == KB_UPPER ? KB_LOWER
                      : a->kb_layer == KB_SYM   ? KB_SYM2
                                                : KB_SYM;
        ui_invalidate(a);
        break;
    case KC_MODE:
        a->kb_layer = a->kb_layer <= KB_UPPER ? KB_SYM : KB_LOWER;
        ui_invalidate(a);
        break;
    case KC_DEL:
        if (a->pw_len) {
            a->pw[--a->pw_len] = 0;
        }
        ui_inval(a, prect(0, 80, PG_W, 116));
        break;
    case KC_GO:
        submit(a);
        break;
    default:
        if (code >= 0x20 && code < 0x7F) {
            type_char(a, (char)code);
            if (a->kb_layer == KB_UPPER) {
                a->kb_layer = KB_LOWER;
                ui_invalidate(a);
            }
        }
        break;
    }
}

bool ui_wifi_click(app_ui_t *a, uint16_t act)
{
    if (a->page == P_WIFI) {
        if (act == A_BTN0 && a->pf.wifi_scan) {
            a->pf.wifi_scan(a->pf.ctx);
        } else if (act == A_BTN1) {
            ui_confirm(a, CF_FORGET);
        } else if (act >= A_ROW0 && act < A_ROW0 + a->n_aps) {
            const app_ap_t *ap = &a->aps[act - A_ROW0];
            snprintf(a->pw_ssid, sizeof(a->pw_ssid), "%s", ap->ssid);
            a->pw_len = 0;
            memset(a->pw, 0, sizeof(a->pw));
            if (ap->open) {
                submit(a);
            } else {
                ui_open(a, P_WIFIPW);
            }
        }
        return true;
    }
    if (a->page == P_WIFIPW) {
        if (act == A_BTN0) {
            a->pw_shown = !a->pw_shown;
            ui_inval(a, prect(0, 80, PG_W, 70));
        } else if (act >= A_KEY0 && act <= A_KEY_LAST) {
            key_code(a, act - A_KEY0);
        }
        return true;
    }
    return false;
}

bool ui_wifi_input(app_ui_t *a, const app_input_t *ev)
{
    if (ev->kind != PI_KEY || !ev->key.down) {
        return ev->kind == PI_KEY;
    }
    switch (ev->key.usage) {
    case KU_ENTER:
        if (a->focus_on) {
            return false;
        }
        submit(a);
        return true;
    case KU_ESC:
        ui_back(a);
        return true;
    case KU_BACKSPACE:
        if (a->focus_on) {
            a->focus_on = false;
            ui_invalidate(a);
        }
        a->kbd_typing = true;
        key_code(a, KC_DEL);
        return true;
    default:
        if (ev->key.cp >= 0x20 && ev->key.cp < 0x7F && !(a->focus_on && ev->key.usage == KU_SPACE)) {
            if (a->focus_on) {
                a->focus_on = false;
                ui_invalidate(a);
            }
            a->kbd_typing = true;
            type_char(a, (char)ev->key.cp);
            return true;
        }
        return false;
    }
}

/* The list is read again after every scan; the joined network comes first. */
void ui_wifi_tick(app_ui_t *a)
{
    if (a->page != P_WIFI || a->snap.scan_gen == a->scan_seen) {
        return;
    }
    a->scan_seen = a->snap.scan_gen;
    int n = a->pf.wifi_list ? a->pf.wifi_list(a->pf.ctx, a->aps, APP_APS) : 0;
    a->n_aps = (uint8_t)(n < 0 ? 0 : n > APP_APS ? APP_APS : n);
    for (int i = 1; i < a->n_aps; i++) {
        if (a->snap.wifi_connected && strcmp(a->aps[i].ssid, a->snap.ssid) == 0) {
            app_ap_t t = a->aps[i];
            memmove(&a->aps[1], &a->aps[0], sizeof(t) * (size_t)i);
            a->aps[0] = t;
            break;
        }
    }
    ui_invalidate(a);
}

void ui_wifi_enter(app_ui_t *a, page_t p)
{
    if (p == P_WIFI) {
        a->scan_seen = (uint8_t)(a->snap.scan_gen - 1);
        if (a->pf.wifi_scan) {
            a->pf.wifi_scan(a->pf.ctx);
        }
    } else if (p == P_WIFIPW) {
        a->kb_layer = KB_LOWER;
        a->pw_shown = false;
        a->pw_short = false;
        a->kbd_typing = false;
    }
}
