// SPDX-License-Identifier: Apache-2.0
// HOME (what is plugged in, and a numbered list of device kinds), the page of
// one kind (its device and apps), the plug-in card, confirm sheets, SETTINGS.
#include "app_draw.h"

#define HOME_LIST_Y 180
#define ROW_H 64
#define ROW_GAP 8
/* sheets end where usb-port's do, with their buttons 20 px above the edge */
#define SHEET_BOTTOM 456
#define SHEET_BTN_Y 376

/* ---- names ------------------------------------------------------------------- */
uint8_t ui_glyph_for_kind(uint8_t kind)
{
    static const uint8_t k[PK__COUNT] = {
        [PK_NONE] = PG_OTHER,     [PK_KEYBOARD] = PG_KEYBOARD, [PK_MOUSE] = PG_MOUSE, [PK_GAMEPAD] = PG_GAMEPAD,
        [PK_CAMERA] = PG_CAMERA,  [PK_AUDIO] = PG_AUDIO,       [PK_DRIVE] = PG_DRIVE, [PK_MIDI] = PG_MIDI,
        [PK_HUB] = PG_HUB,        [PK_OTHER] = PG_OTHER,
    };
    return kind < PK__COUNT ? k[kind] : PG_OTHER;
}

ps_id_t ui_kind_name(uint8_t kind)
{
    static const uint16_t k[PK__COUNT] = {
        [PK_NONE] = PS_KIND_OTHER,      [PK_KEYBOARD] = PS_KIND_KEYBOARD, [PK_MOUSE] = PS_KIND_MOUSE,
        [PK_GAMEPAD] = PS_KIND_GAMEPAD, [PK_CAMERA] = PS_KIND_CAMERA,     [PK_AUDIO] = PS_KIND_AUDIO,
        [PK_DRIVE] = PS_KIND_DRIVE,     [PK_MIDI] = PS_KIND_MIDI,         [PK_HUB] = PS_KIND_HUB,
        [PK_OTHER] = PS_KIND_OTHER,
    };
    return (ps_id_t)(kind < PK__COUNT ? k[kind] : PS_KIND_OTHER);
}

ps_id_t ui_speed_name(uint8_t speed)
{
    return speed == PSP_HIGH ? PS_SPEED_HIGH : speed == PSP_FULL ? PS_SPEED_FULL : PS_SPEED_LOW;
}

ps_id_t ui_status_name(uint8_t status)
{
    static const uint16_t k[] = {PS_STATUS_READY, PS_STATUS_STARTING, PS_STATUS_UNSUPPORTED, PS_STATUS_ERROR};
    return (ps_id_t)(status < LEN(k) ? k[status] : PS_STATUS_ERROR);
}

ps_id_t ui_reason_name(uint8_t reason)
{
    static const uint16_t k[] = {0,          PS_REASON_UAC2,  PS_REASON_NO_MJPEG, PS_REASON_FS_ONLY,
                                 PS_REASON_FILESYSTEM, PS_REASON_CLASS, PS_REASON_POWER, PS_REASON_DRIVER};
    return (ps_id_t)(reason && reason < LEN(k) ? k[reason] : PS__COUNT);
}

static int cat_of_kind(uint8_t kind)
{
    switch (kind) {
    case PK_KEYBOARD:
        return CAT_KEYBOARD;
    case PK_MOUSE:
        return CAT_MOUSE;
    case PK_GAMEPAD:
        return CAT_GAMEPAD;
    case PK_CAMERA:
        return CAT_CAMERA;
    case PK_AUDIO:
        return CAT_AUDIO;
    case PK_DRIVE:
        return CAT_DRIVE;
    case PK_MIDI:
        return CAT_MIDI;
    default:
        return -1;
    }
}

const char *ui_dev_name(const app_ui_t *a, const app_dev_t *d)
{
    return d->name[0] ? d->name : S(a, ui_kind_name(d->kind));
}

void ui_lib_reload(app_ui_t *a)
{
    a->lib_gen = a->snap.media_gen;
    int n = a->pf.media_list ? a->pf.media_list(a->pf.ctx, a->lib_kind, a->files, APP_FILES, 0) : 0;
    a->n_files = n < 0 ? 0 : n > APP_FILES ? APP_FILES : n;
    if (a->file_sel < 0) {
        a->file_sel = 0;
    }
    if (a->file_sel >= a->n_files) {
        a->file_sel = a->n_files ? a->n_files - 1 : 0;
    }
}

/* ---- status bar --------------------------------------------------------------- */
static void status_bar(ui_t *u)
{
    app_ui_t *a = u->a;
    const app_snapshot_t *s = &a->snap;
    TX(u, 28, 16, 160, 48, PA_LEFT, sq(OPQ(C_BRAND), 12, 0), title(28, C_INK, S(a, PS_HOME_TITLE), 10));
    int x = 400;
    if (s->battery != 0xFF) {
        char b[8];
        snprintf(b, sizeof(b), "%u%%", s->battery);
        prun_t r = num(24, s->battery <= 15 && !s->charging ? C_BRAND : C_DIM, b, 0);
        int w = (int)pg_runs_width(&r, 1);
        x -= w;
        text(u, x, 16, w + 2, 48, PA_LEFT, &r, 1);
        if (s->charging) {
            x -= 16;
            fill(u, x + 3, 37, 6, 6, OPQ(C_OK));
        }
        x -= 18;
    }
    /* Wi-Fi: a lit cell when the board is online */
    fill(u, x - 8, 36, 8, 8, OPQ(s->wifi_connected ? C_INK : C_DOT_OFF));
    x -= 22;
    if (s->clock[0]) {
        prun_t r = num(24, C_DIM, s->clock, 0);
        int w = (int)pg_runs_width(&r, 1);
        text(u, x - w, 16, w + 2, 48, PA_LEFT, &r, 1);
    }
    ui_icon(u, "settings", 423, 27, 26, C_INK);
    hit(u, 412, 16, 48, 48, 24, K_HEADER, A_GEAR);
}

/* ---- HOME ---------------------------------------------------------------------- */
static void port_card(ui_t *u)
{
    app_ui_t *a = u->a;
    const app_snapshot_t *s = &a->snap;
    int y = 80, h = 88;
    int n = 0;
    const app_dev_t *shown[3];
    for (int i = 0; i < s->ndev && i < APP_DEVS && n < 3; i++) {
        if (s->dev[i].kind != PK_HUB) {
            shown[n++] = &s->dev[i];
        }
    }
    int extra = 0;
    for (int i = 0; i < s->ndev && i < APP_DEVS; i++) {
        extra += s->dev[i].kind != PK_HUB;
    }
    extra -= n;
    rr(u, 20, y, 440, h, 22, OPQ(n ? C_LANE_ON_BG : C_LANE_BG), OPQ(n ? C_BRAND : C_LANE_BORDER), n ? 1.5f : 1);
    if (s->overcurrent) {
        ui_icon(u, "info", 40, y + 28, 32, C_BRAND);
        text1(u, 88, y, 352, h, PA_LEFT, title(22, C_BRAND, S(a, PS_BUS_OVERCURRENT), 0));
    } else if (!n) {
        ui_icon(u, "usb", 40, y + 26, 36, C_DIM);
        text1(u, 92, y + 14, 350, 32, PA_LEFT, title(24, C_INK, S(a, PS_HOME_HINT), 0));
        text1(u, 92, y + 46, 350, 28, PA_LEFT, body(C_DIM, S(a, PS_HOME_ADAPTER), 0));
    } else {
        int cw = n == 1 ? 400 : n == 2 ? 200 : extra > 0 ? 120 : 134;
        for (int i = 0; i < n; i++) {
            int cx = 32 + i * cw;
            tile(u, ui_glyph_for_kind(shown[i]->kind), cx, y + 18, 52, shown[i]->status != PDS_UNSUPPORTED);
            int tw = cw - 66;
            text1(u, cx + 60, y + 14, tw, 30, PA_LEFT, title(20, C_INK, ui_dev_name(a, shown[i]), 0));
            ps_id_t why = ui_reason_name(shown[i]->reason);
            const char *sub = why != PS__COUNT ? S(a, why)
                              : shown[i]->status == PDS_READY ? S(a, ui_speed_name(shown[i]->speed))
                                                             : S(a, ui_status_name(shown[i]->status));
            text1(u, cx + 60, y + 44, tw, 28, PA_LEFT,
                  body(shown[i]->status == PDS_UNSUPPORTED ? C_BRAND : C_DIM, sub, 0));
        }
        if (extra > 0) {
            char m[12];
            snprintf(m, sizeof(m), "+%d", extra);
            TX(u, 400, y, 52, h, PA_RIGHT, num(24, C_BRAND, m, 0));
        }
    }
    hit(u, 20, y, 440, h, 22, K_BUTTON, A_BTN0);
}

static const char *cat_sub(const app_ui_t *a, int c, bool *on)
{
    const cat_info_t *ci = &k_cats[c];
    *on = false;
    if (c == CAT_LIBRARY) {
        return S(a, PS_INSERT_LIBRARY);
    }
    if (c == CAT_INSPECT) {
        *on = a->snap.ndev > 0;
        return *on ? S(a, a->snap.bus == PB_FULL ? PS_BUS_FULL : PS_BUS_HIGH) : S(a, PS_INSERT_ANY);
    }
    const app_dev_t *d = ui_first(a, (app_kind_t)ci->kind);
    if (d) {
        *on = true;
        return ui_dev_name(a, d);
    }
    return S(a, ci->hint);
}

void ui_page_home(ui_t *u)
{
    app_ui_t *a = u->a;
    status_bar(u);
    port_card(u);
    ui_set_list(a, HOME_LIST_Y, LIST_BOTTOM - HOME_LIST_Y, CAT__COUNT * (ROW_H + ROW_GAP) - ROW_GAP);
    pg_t clipped, *g = list_begin(u, &clipped);
    for (int c = 0; c < CAT__COUNT; c++) {
        int y = HOME_LIST_Y + c * (ROW_H + ROW_GAP) - a->scroll;
        bool on;
        const char *sub = cat_sub(a, c, &on);
        bool lit = on || k_cats[c].kind == PK_NONE;
        if (!lane(u, 20, y, 440, ROW_H, false, (uint16_t)(A_ROW0 + c))) {
            continue;
        }
        index_num(u, 38, y, ROW_H, c + 1, on ? C_BRAND : C_FAINT);
        tile(u, k_cats[c].glyph, 80, y + 10, 44, lit);
        text1(u, 138, y + 6, 270, 30, PA_LEFT, title(24, lit ? C_INK : C_SEC, S(a, k_cats[c].name), 0));
        text1(u, 138, y + 34, 270, 26, PA_LEFT, body(on ? C_BRAND : C_DIM, sub, 0));
        chevron(u, 428, y + ROW_H / 2, lit ? C_SEC : C_FAINT);
    }
    list_end(u, g);
}

/* ---- one kind: its device and its apps --------------------------------------------- */
static void device_card(ui_t *u, const cat_info_t *ci)
{
    app_ui_t *a = u->a;
    int y = 84, h = 96;
    if (a->cat == CAT_LIBRARY) {
        rr(u, 20, y, 440, h, 22, OPQ(C_LANE_BG), OPQ(C_LANE_BORDER), 1);
        tile(u, PG_LIBRARY, 36, y + 18, 60, true);
        char line[64];
        if (a->snap.nand_ok) {
            snprintf(line, sizeof(line), "%lu MB %s", (unsigned long)(a->snap.nand_free_kb / 1024), S(a, PS_SET_FREE));
        } else {
            snprintf(line, sizeof(line), "%s", S(a, PS_COMMON_NAND_MISSING));
        }
        text1(u, 112, y + 16, 330, 32, PA_LEFT, title(24, C_INK, S(a, PS_SET_STORAGE), 0));
        text1(u, 112, y + 50, 330, 28, PA_LEFT, body(a->snap.nand_ok ? C_DIM : C_BRAND, line, 0));
        return;
    }
    const app_dev_t *d = ui_first(a, (app_kind_t)ci->kind);
    rr(u, 20, y, 440, h, 22, OPQ(d ? C_LANE_ON_BG : C_LANE_BG), OPQ(d ? C_BRAND : C_LANE_BORDER), d ? 1.5f : 1);
    tile(u, ci->glyph, 36, y + 18, 60, d != NULL);
    if (!d) {
        text1(u, 112, y + 16, 330, 32, PA_LEFT, title(24, C_SEC, S(a, ci->hint), 0));
        text1(u, 112, y + 50, 330, 28, PA_LEFT, body(C_DIM, S(a, PS_HOME_ADAPTER), 0));
        return;
    }
    text1(u, 112, y + 14, 320, 32, PA_LEFT, title(24, C_INK, ui_dev_name(a, d), 0));
    char line[96];
    ps_id_t why = ui_reason_name(d->reason);
    if (why != PS__COUNT) {
        snprintf(line, sizeof(line), "%s", S(a, why));
    } else {
        snprintf(line, sizeof(line), "%s · %s", S(a, ui_status_name(d->status)), S(a, ui_speed_name(d->speed)));
    }
    text1(u, 112, y + 50, 310, 28, PA_LEFT, body(d->status == PDS_READY ? C_DIM : C_BRAND, line, 0));
    chevron(u, 428, y + h / 2, C_SEC);
    hit(u, 20, y, 440, h, 22, K_BUTTON, A_BTN0);
}

void ui_page_kind(ui_t *u)
{
    app_ui_t *a = u->a;
    const cat_info_t *ci = &k_cats[a->cat % CAT__COUNT];
    header(u, S(a, ci->name), NULL, A_NONE);
    device_card(u, ci);
    int top = 196;
    ui_set_list(a, top, LIST_BOTTOM - top, ci->n * (ROW_H + ROW_GAP) - ROW_GAP);
    pg_t clipped, *g = list_begin(u, &clipped);
    for (int i = 0; i < ci->n; i++) {
        const app_info_t *ap = &k_apps[ci->apps[i]];
        bool ok = ui_has(a, (app_kind_t)ap->needs);
        int y = top + i * (ROW_H + ROW_GAP) - a->scroll;
        if (!lane(u, 20, y, 440, ROW_H, false, (uint16_t)(A_ROW0 + i))) {
            continue;
        }
        index_num(u, 38, y, ROW_H, i + 1, ok ? C_BRAND : C_FAINT);
        tile(u, ap->glyph, 80, y + 10, 44, ok);
        text1(u, 138, y + 6, 270, 30, PA_LEFT, title(24, ok ? C_INK : C_SEC, S(a, ap->name), 0));
        text1(u, 138, y + 34, 270, 26, PA_LEFT, body(C_DIM, S(a, ap->desc), 0));
        chevron(u, 428, y + ROW_H / 2, ok ? C_SEC : C_FAINT);
    }
    list_end(u, g);
}

/* ---- SETTINGS, LANGUAGE, ABOUT ------------------------------------------------------ */
static void setting_row(ui_t *u, int y, const char *name, const char *value, uint16_t act, bool chev)
{
    lane(u, 20, y, 440, ROW_H, false, act);
    text1(u, 40, y, 200, ROW_H, PA_LEFT, title(24, C_INK, name, 0));
    if (value) {
        text1(u, 220, y, chev ? 196 : 220, ROW_H, PA_RIGHT, body(C_DIM, value, 0));
    }
    if (chev) {
        chevron(u, 428, y + ROW_H / 2, C_SEC);
    }
}

void ui_page_settings(ui_t *u)
{
    app_ui_t *a = u->a;
    const app_snapshot_t *s = &a->snap;
    header(u, S(a, PS_SET_TITLE), NULL, A_NONE);
    const int bri_h = 76;
    ui_set_list(a, HEADER_H, LIST_BOTTOM - HEADER_H, 5 * (ROW_H + ROW_GAP) + bri_h + 8);
    pg_t clipped, *g = list_begin(u, &clipped);
    int y = 88 - a->scroll;
    setting_row(u, y, S(a, PS_SET_WIFI), s->wifi_connected ? s->ssid : S(a, PS_WIFI_OFFLINE), A_ROW0, true);
    y += ROW_H + ROW_GAP;
    setting_row(u, y, S(a, PS_SET_LANGUAGE), S(a, a->lang == APP_LANG_ZH ? PS_SET_LANG_ZH : PS_SET_LANG_EN),
                A_ROW0 + 1, true);
    y += ROW_H + ROW_GAP;
    /* brightness: - [cells] + */
    if (lane(u, 20, y, 440, bri_h, false, A_NONE)) {
        bool live = y + 38 >= a->list_top && y + 38 < a->list_top + a->list_h;
        text1(u, 40, y, 150, bri_h, PA_LEFT, title(24, C_INK, S(a, PS_SET_BRIGHTNESS), 0));
        button(u, 196, y + 8, 60, 60, "-", 28, B_OUTLINE, live ? A_BTN0 : A_NONE);
        cells(u, 263, y + 34, 10, 9, 3, s->brightness, C_BRAND);
        button(u, 388, y + 8, 60, 60, "+", 28, B_OUTLINE, live ? A_BTN1 : A_NONE);
    }
    y += bri_h + ROW_GAP;
    char st[48];
    if (s->nand_ok) {
        snprintf(st, sizeof(st), "%lu / %lu MB", (unsigned long)(s->nand_free_kb / 1024),
                 (unsigned long)(s->nand_total_kb / 1024));
    } else {
        snprintf(st, sizeof(st), "%s", S(a, PS_COMMON_NAND_MISSING));
    }
    setting_row(u, y, S(a, PS_SET_STORAGE), st, A_NONE, false);
    y += ROW_H + ROW_GAP;
    setting_row(u, y, S(a, PS_SET_VIBE), NULL, A_ROW0 + 4, true);
    y += ROW_H + ROW_GAP;
    setting_row(u, y, S(a, PS_SET_ABOUT), s->firmware, A_ROW0 + 5, true);
    list_end(u, g);
}

void ui_page_language(ui_t *u)
{
    app_ui_t *a = u->a;
    header(u, S(a, PS_SET_LANGUAGE), NULL, A_NONE);
    for (int i = 0; i < 2; i++) {
        int y = 96 + i * (ROW_H + ROW_GAP);
        bool on = (a->lang == APP_LANG_ZH) == (i == 1);
        lane(u, 20, y, 440, ROW_H, on, (uint16_t)(A_ROW0 + i));
        text1(u, 40, y, 300, ROW_H, PA_LEFT, title(24, C_INK, S(a, i ? PS_SET_LANG_ZH : PS_SET_LANG_EN), 0));
        if (on) {
            ui_icon(u, "check", 410, y + 18, 28, C_BRAND);
        }
    }
}

void ui_page_about(ui_t *u)
{
    app_ui_t *a = u->a;
    const app_snapshot_t *s = &a->snap;
    header(u, S(a, PS_SET_ABOUT), NULL, A_NONE);
    char bus[48], bat[24];
    static const uint16_t k_bus[] = {PS_BUS_OFF, PS_BUS_IDLE, PS_BUS_HIGH, PS_BUS_FULL, PS_BUS_SWITCHING};
    snprintf(bus, sizeof(bus), "%s", S(a, (ps_id_t)k_bus[s->bus < LEN(k_bus) ? s->bus : 0]));
    if (s->battery == 0xFF) {
        snprintf(bat, sizeof(bat), "-");
    } else {
        snprintf(bat, sizeof(bat), "%u%%%s", s->battery, s->charging ? " +" : "");
    }
    const struct {
        ps_id_t k;
        const char *v;
    } rows[] = {
        {PS_SET_DEVICE, s->device}, {PS_SET_FIRMWARE, s->firmware}, {PS_SET_IP, s->ip[0] ? s->ip : "-"},
        {PS_INSP_USB, bus},         {PS_INSP_BATTERY, bat},
    };
    for (int i = 0; i < LEN(rows); i++) {
        int y = 92 + i * 60;
        fill(u, 40, y + 59, 400, 1, OPQ(C_RULE));
        text1(u, 40, y, 160, 58, PA_LEFT, label(u, C_DIM, S(a, rows[i].k), 0));
        text1(u, 200, y, 240, 58, PA_RIGHT, title(22, C_INK, rows[i].v, 0));
    }
}

/* ---- sheets ----------------------------------------------------------------------- */
void ui_card_refresh(app_ui_t *a, const app_dev_t *d)
{
    a->card_addr = d->addr;
    a->card_kind = d->kind;
    snprintf(a->card_name, sizeof(a->card_name), "%s", ui_dev_name(a, d));
    a->card_n = 0;
    int c = cat_of_kind(d->kind);
    if (c >= 0 && d->status != PDS_UNSUPPORTED) {
        for (int i = 0; i < k_cats[c].n && a->card_n < 4; i++) {
            a->card_apps[a->card_n++] = k_cats[c].apps[i];
        }
    }
    if (a->sheet == SH_CARD && a->card_n == 0 && a->focus >= A_CARD_APP0 && a->focus <= A_CARD_APP_LAST) {
        a->focus = A_CARD_INSPECT;
    }
}

void ui_card_for(app_ui_t *a, const app_dev_t *d)
{
    if (a->sheet == SH_CONFIRM) {
        return;
    }
    ui_card_refresh(a, d);
    if (a->page == P_GAME || a->page == P_PAINT || a->page == P_PIANO || a->page == P_SYNTH || a->page == P_TUNER ||
        a->page == P_INSPECT || a->page == P_DEVICE) {
        return;
    }
    /* an app using this kind is open: no card over it */
    for (int i = 0; i < AP__COUNT; i++) {
        if (k_apps[i].page == a->page && k_apps[i].needs == d->kind) {
            return;
        }
    }
    a->sheet = SH_CARD;
    a->focus = a->card_n > 0 ? A_CARD_APP0 : A_CARD_INSPECT;
    ui_reset_contact(a);
    ui_invalidate(a);
}

static void scrim(ui_t *u)
{
    fill(u, 0, 0, PG_W, PG_H, ARGB(170, 0x000000));
    hit(u, 0, 0, PG_W, PG_H, 0, K_SCRIM, A_SCRIM);
}

static void draw_card(ui_t *u)
{
    app_ui_t *a = u->a;
    const app_dev_t *d = ui_dev(a, a->card_addr);
    int rows = a->card_n > 2 ? 2 : 1;
    int y = SHEET_BTN_Y - 124 - rows * 72;
    scrim(u);
    rr(u, 24, y, 432, SHEET_BOTTOM - y, 24, OPQ(0x141714), OPQ(C_LANE_BORDER), 1);
    hit(u, 24, y, 432, SHEET_BOTTOM - y, 24, K_SCRIM, A_NONE);
    tile(u, ui_glyph_for_kind(a->card_kind), 44, y + 22, 64, true);
    text1(u, 124, y + 18, 312, 26, PA_LEFT, label(u, C_BRAND, S(a, PS_CARD_TITLE), 0));
    text1(u, 124, y + 44, 312, 36, PA_LEFT, title(26, C_INK, a->card_name, 0));
    if (d) {
        char line[96];
        ps_id_t why = ui_reason_name(d->reason);
        if (why != PS__COUNT) {
            snprintf(line, sizeof(line), "%s", S(a, why));
        } else {
            snprintf(line, sizeof(line), "%s · %s", S(a, ui_kind_name(d->kind)), S(a, ui_speed_name(d->speed)));
        }
        text1(u, 124, y + 80, 312, 28, PA_LEFT, body(d->status == PDS_READY ? C_DIM : C_BRAND, line, 0));
    }
    if (a->card_n == 0) {
        text1(u, 44, y + 124, 392, 60, PA_LEFT, title(22, C_SEC, S(a, PS_CARD_NONE), 0));
    }
    for (int i = 0; i < a->card_n; i++) {
        int bx = 44 + (i % 2) * 202, by = y + 124 + (i / 2) * 72;
        const app_info_t *ap = &k_apps[a->card_apps[i]];
        button(u, bx, by, 190, 60, S(a, ap->name), 22, i == 0 ? B_PRIMARY : B_OUTLINE, (uint16_t)(A_CARD_APP0 + i));
    }
    button(u, 44, SHEET_BTN_Y, 190, 60, S(a, PS_CARD_INSPECT), 22, B_OUTLINE, A_CARD_INSPECT);
    button(u, 246, SHEET_BTN_Y, 190, 60, S(a, PS_CARD_LATER), 22, B_OUTLINE, A_SH_CANCEL);
}

static void draw_confirm(ui_t *u)
{
    app_ui_t *a = u->a;
    ps_id_t t = PS_COMMON_DELETE_Q, b = PS_COMMON_DELETE_BODY, ok = PS_COMMON_DELETE;
    if (a->confirm == CF_VIBE) {
        t = PS_SET_VIBE_Q;
        b = PS_SET_VIBE_BODY;
        ok = PS_COMMON_OK;
    } else if (a->confirm == CF_FORGET) {
        t = PS_WIFI_FORGET_Q;
        b = PS_WIFI_FORGET_BODY;
        ok = PS_WIFI_FORGET;
    } else if (a->confirm == CF_DELETE_PHOTO) {
        t = PS_GA_DELETE_Q;
    }
    int y = SHEET_BTN_Y - 136;
    scrim(u);
    rr(u, 24, y, 432, SHEET_BOTTOM - y, 24, OPQ(0x141714), OPQ(C_LANE_BORDER), 1);
    hit(u, 24, y, 432, SHEET_BOTTOM - y, 24, K_SCRIM, A_NONE);
    text1(u, 44, y + 22, 392, 40, PA_LEFT, title(26, C_INK, S(a, t), 0));
    text1(u, 44, y + 66, 392, 32, PA_LEFT, body(C_DIM, S(a, b), 0));
    button(u, 44, SHEET_BTN_Y, 190, 60, S(a, PS_COMMON_CANCEL), 22, B_OUTLINE, A_SH_CANCEL);
    button(u, 246, SHEET_BTN_Y, 190, 60, S(a, ok), 22, a->confirm == CF_VIBE ? B_PRIMARY : B_DANGER, A_SH_OK);
}

void ui_draw_sheet(ui_t *u)
{
    if (u->a->sheet == SH_CARD) {
        draw_card(u);
    } else if (u->a->sheet == SH_CONFIRM) {
        draw_confirm(u);
    }
}

static void confirmed(app_ui_t *a, confirm_t c)
{
    const app_platform_t *pf = &a->pf;
    switch (c) {
    case CF_VIBE:
        if (pf->enter_vibe) {
            pf->enter_vibe(pf->ctx);
        }
        break;
    case CF_FORGET:
        if (pf->wifi_forget) {
            pf->wifi_forget(pf->ctx);
        }
        break;
    case CF_DELETE_PHOTO:
    case CF_DELETE_NOTE:
        if (pf->media_delete) {
            if (c == CF_DELETE_NOTE && a->page == P_TYPEWRITER) {
                if (a->note_name[0]) {
                    pf->media_delete(pf->ctx, PM_NOTE, a->note_name);
                }
            } else if (a->file_sel >= 0 && a->file_sel < a->n_files) {
                pf->media_delete(pf->ctx, a->lib_kind, a->files[a->file_sel].name);
            }
        }
        ui_lib_reload(a);
        if (a->page == P_TYPEWRITER) {
            a->text_dirty = false;
            a->note_name[0] = 0;
            ui_back(a);
        } else if (a->page == P_PHOTO) {
            a->lapse_frame = 0;
            if (a->n_files == 0) {
                ui_back(a);
            }
        }
        break;
    default:
        break;
    }
}

bool ui_sheet_click(app_ui_t *a, uint16_t act)
{
    if (act == A_NONE) {
        return true;
    }
    sheet_t sh = a->sheet;
    if (act == A_SCRIM || act == A_SH_CANCEL) {
        a->sheet = SH_NONE;
        ui_invalidate(a);
        return true;
    }
    if (sh == SH_CONFIRM && act == A_SH_OK) {
        confirm_t c = a->confirm;
        a->sheet = SH_NONE;
        a->confirm = CF_NONE;
        ui_invalidate(a);
        confirmed(a, c);
        return true;
    }
    if (sh == SH_CARD && act == A_CARD_INSPECT) {
        a->sheet = SH_NONE;
        a->dev_addr = a->card_addr;
        ui_reset_contact(a);
        ui_invalidate(a);
        ui_open(a, P_DEVICE);
        return true;
    }
    if (sh == SH_CARD && act >= A_CARD_APP0 && act <= A_CARD_APP_LAST && act - A_CARD_APP0 < a->card_n) {
        a->sheet = SH_NONE;
        ui_reset_contact(a);
        ui_invalidate(a);
        ui_open_app(a, (app_id_t)a->card_apps[act - A_CARD_APP0]);
        return true;
    }
    return false;
}

/* ---- clicks ----------------------------------------------------------------------- */
bool ui_home_click(app_ui_t *a, uint16_t act)
{
    const app_platform_t *pf = &a->pf;
    switch (a->page) {
    case P_HOME:
        if (act == A_BTN0) {
            ui_open(a, P_INSPECT);
        } else if (act >= A_ROW0 && act < A_ROW0 + CAT__COUNT) {
            int c = act - A_ROW0;
            if (c == CAT_INSPECT) {
                ui_open(a, P_INSPECT);
            } else {
                a->cat = (uint8_t)c;
                ui_open(a, P_KIND);
            }
        }
        return true;
    case P_KIND: {
        const cat_info_t *ci = &k_cats[a->cat % CAT__COUNT];
        if (act == A_BTN0) {
            const app_dev_t *d = ui_first(a, (app_kind_t)ci->kind);
            if (d) {
                a->dev_addr = d->addr;
                ui_open(a, P_DEVICE);
            }
        } else if (act >= A_ROW0 && act < A_ROW0 + ci->n) {
            const app_info_t *ap = &k_apps[ci->apps[act - A_ROW0]];
            if (ui_has(a, (app_kind_t)ap->needs)) {
                ui_open_app(a, (app_id_t)ci->apps[act - A_ROW0]);
            } else {
                int c = cat_of_kind(ap->needs);
                ui_toast(a, S(a, c >= 0 ? k_cats[c].hint : PS_INSERT_ANY));
            }
        }
        return true;
    }
    case P_SETTINGS:
        if (act == A_ROW0) {
            ui_open(a, P_WIFI);
        } else if (act == A_ROW0 + 1) {
            ui_open(a, P_LANGUAGE);
        } else if (act == A_ROW0 + 4) {
            ui_confirm(a, CF_VIBE);
        } else if (act == A_ROW0 + 5) {
            ui_open(a, P_ABOUT);
        } else if ((act == A_BTN0 || act == A_BTN1) && pf->set_brightness) {
            int v = a->snap.brightness + (act == A_BTN1 ? 10 : -10);
            v = v < 10 ? 10 : v > 100 ? 100 : v;
            pf->set_brightness(pf->ctx, (uint8_t)v);
        }
        return true;
    case P_LANGUAGE:
        if (act == A_ROW0 || act == A_ROW0 + 1) {
            a->lang = act == A_ROW0 ? APP_LANG_EN : APP_LANG_ZH;
            if (pf->save_lang) {
                pf->save_lang(pf->ctx, a->lang);
            }
            ui_invalidate(a);
        }
        return true;
    default:
        return false;
    }
}
