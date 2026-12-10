// SPDX-License-Identifier: Apache-2.0
// INSPECTOR: every device on the port (what it is, how fast, what it asks
// for), the power budget, and the live input of the one opened.
#include <stdlib.h>

#include "app_draw.h"

#define ROW_H 64
#define ROW_GAP 8
#define BUDGET_MA 500

static ps_id_t class_name(uint8_t c)
{
    switch (c) {
    case 0x01:
        return PS_CLS_AUDIO;
    case 0x03:
        return PS_CLS_HID;
    case 0x08:
        return PS_CLS_MSC;
    case 0x09:
        return PS_CLS_HUB;
    case 0x0E:
        return PS_CLS_VIDEO;
    case 0xFF:
        return PS_CLS_VENDOR;
    default:
        return PS_CLS_OTHER;
    }
}

static void budget(ui_t *u, int y)
{
    app_ui_t *a = u->a;
    const app_snapshot_t *s = &a->snap;
    int total = 0;
    for (int i = 0; i < s->ndev && i < APP_DEVS; i++) {
        total += s->dev[i].ma;
    }
    rr(u, 20, y, 440, 96, 22, OPQ(C_LANE_BG), OPQ(C_LANE_BORDER), 1);
    char v[24];
    snprintf(v, sizeof(v), "%d mA", total);
    TX(u, 40, y + 10, 200, 30, PA_LEFT, label(u, C_DIM, S(a, PS_INSP_TOTAL), 0));
    TX(u, 40, y + 38, 200, 40, PA_LEFT, num(32, total > BUDGET_MA ? C_BRAND : C_INK, v, 0));
    cells(u, 40, y + 80, 20, 8, 3, total * 100 / BUDGET_MA > 100 ? 100 : total * 100 / BUDGET_MA,
          total > BUDGET_MA * 9 / 10 ? C_BRAND : C_INK);
    /* battery and what flows out of it */
    char b[32];
    if (s->battery == 0xFF) {
        snprintf(b, sizeof(b), "-");
    } else {
        snprintf(b, sizeof(b), "%u%%", s->battery);
    }
    TX(u, 260, y + 10, 180, 30, PA_RIGHT, label(u, C_DIM, S(a, PS_INSP_BATTERY), 0));
    TX(u, 260, y + 38, 180, 40, PA_RIGHT, num(32, C_INK, b, 0));
    if (s->battery != 0xFF) {
        char m[40];
        snprintf(m, sizeof(m), "%s %d mA", S(a, s->charging ? PS_INSP_CHARGING : PS_INSP_DRAW), abs(s->battery_ma));
        text1(u, 260, y + 70, 180, 22, PA_RIGHT, body(C_DIM, m, 0));
    }
}

void ui_page_inspect(ui_t *u)
{
    app_ui_t *a = u->a;
    const app_snapshot_t *s = &a->snap;
    header(u, S(a, PS_INSP_TITLE), NULL, A_NONE);
    budget(u, 84);
    int top = 192;
    int ndev = s->ndev < APP_DEVS ? s->ndev : APP_DEVS;
    if (ndev == 0) {
        ui_set_list(a, top, LIST_BOTTOM - top, 0);
        text1(u, 40, top + 20, 400, 40, PA_CENTER, title(22, C_DIM, S(a, PS_INSP_NONE), 0));
        static const uint16_t k_bus[] = {PS_BUS_OFF, PS_BUS_IDLE, PS_BUS_HIGH, PS_BUS_FULL, PS_BUS_SWITCHING};
        text1(u, 40, top + 64, 400, 30, PA_CENTER, body(C_FAINT, S(a, (ps_id_t)k_bus[s->bus < 5 ? s->bus : 0]), 0));
        return;
    }
    bool hub = false;
    for (int i = 0; i < ndev; i++) {
        hub |= s->dev[i].kind == PK_HUB;
    }
    int note = hub ? 40 : 0;
    if (hub) {
        text1(u, 40, top, 400, 32, PA_LEFT, body(C_BRAND, S(a, PS_BUS_HUB_NOTE), 0));
    }
    top += note;
    ui_set_list(a, top, LIST_BOTTOM - top, ndev * (ROW_H + ROW_GAP) - ROW_GAP);
    pg_t clipped, *g = list_begin(u, &clipped);
    for (int i = 0; i < ndev; i++) {
        const app_dev_t *d = &s->dev[i];
        int y = top + i * (ROW_H + ROW_GAP) - a->scroll;
        if (!lane(u, 20, y, 440, ROW_H, false, (uint16_t)(A_ROW0 + i))) {
            continue;
        }
        int indent = d->hub_port ? 20 : 0;
        tile(u, ui_glyph_for_kind(d->kind), 36 + indent, y + 10, 44, d->status != PDS_UNSUPPORTED);
        text1(u, 94 + indent, y + 6, 316 - indent, 30, PA_LEFT, title(22, C_INK, ui_dev_name(a, d), 0));
        char line[64];
        snprintf(line, sizeof(line), "%04x:%04x · %s · %u mA", d->vid, d->pid, S(a, ui_speed_name(d->speed)), d->ma);
        text1(u, 94 + indent, y + 34, 316 - indent, 26, PA_LEFT,
              body(d->status == PDS_UNSUPPORTED ? C_BRAND : C_DIM, line, 0));
        chevron(u, 428, y + ROW_H / 2, C_SEC);
    }
    list_end(u, g);
}

static void fact_h(ui_t *u, int x, int y, int w, int lh, int vh, ps_id_t k, const char *v, uint32_t color)
{
    text1(u, x, y, w, lh, PA_LEFT, label(u, C_DIM, S(u->a, k), 0));
    text1(u, x, y + lh, w, vh, PA_LEFT, title(22, color, v, 0));
}

void ui_page_device(ui_t *u)
{
    app_ui_t *a = u->a;
    const app_dev_t *d = ui_dev(a, a->dev_addr);
    if (!d) {
        header(u, S(a, PS_INSP_TITLE), NULL, A_NONE);
        text1(u, 40, 200, 400, 40, PA_CENTER, title(22, C_DIM, S(a, PS_CARD_GONE), 0));
        return;
    }
    header(u, ui_dev_name(a, d), NULL, A_NONE);
    int y = 84;
    ps_id_t why = ui_reason_name(d->reason);
    char st[96];
    snprintf(st, sizeof(st), "%s · %s", S(a, ui_status_name(d->status)), S(a, ui_kind_name(d->kind)));
    if (why == PS__COUNT) {
        rr(u, 20, y, 440, 52, 18, OPQ(d->status == PDS_READY ? C_LANE_ON_BG : C_LANE_BG),
           OPQ(d->status == PDS_READY ? C_BRAND : C_LANE_BORDER), 1);
        text1(u, 40, y, 400, 52, PA_LEFT, title(20, d->status == PDS_READY ? C_INK : C_BRAND, st, 0));
        y += 64;
    } else {
        /* the reason in plain words, up to two lines */
        const char *r = S(a, why), *end = r + strlen(r);
        const char *l1 = pg_wrap(r, end, PF_T20, 400);
        int h = l1 < end ? 100 : 76;
        rr(u, 20, y, 440, h, 18, OPQ(C_LANE_BG), OPQ(C_LANE_BORDER), 1);
        text1(u, 40, y + 8, 400, 30, PA_LEFT, title(20, C_BRAND, st, 0));
        char line[96];
        int n = (int)(l1 - r) < (int)sizeof(line) - 1 ? (int)(l1 - r) : (int)sizeof(line) - 1;
        memcpy(line, r, (size_t)n);
        line[n] = 0;
        text1(u, 40, y + 38, 400, 26, PA_LEFT, body(C_SEC, line, 0));
        if (l1 < end) {
            text1(u, 40, y + 64, 400, 26, PA_LEFT, body(C_SEC, l1, 0));
        }
        y += h + 12;
    }
    char v[64], cls[64] = "", sp[24], pw[16], where[32], usb[16], ifs[8];
    snprintf(v, sizeof(v), "%04x:%04x", d->vid, d->pid);
    for (int i = 0; i < d->n_classes && i < 6; i++) {
        size_t n = strlen(cls);
        snprintf(cls + n, sizeof(cls) - n, "%s%s", i ? " · " : "", S(a, class_name(d->classes[i])));
    }
    snprintf(sp, sizeof(sp), "%s", S(a, ui_speed_name(d->speed)));
    snprintf(pw, sizeof(pw), "%u mA", d->ma);
    if (d->hub_port) {
        snprintf(where, sizeof(where), "%s %u", S(a, PS_INSP_HUB_PORT), d->hub_port);
    } else {
        snprintf(where, sizeof(where), "%s", S(a, PS_INSP_BOARD_PORT));
    }
    snprintf(usb, sizeof(usb), "%x.%02x", d->bcd_usb >> 8, d->bcd_usb & 0xFF);
    snprintf(ifs, sizeof(ifs), "%u", d->n_ifaces);
    bool has_live = (d->caps & (PCAP_KEYS | PCAP_POINTER | PCAP_PAD | PCAP_MEDIA | PCAP_MIDI | PCAP_DIAL)) != 0;
    bool compact = has_live && why != PS__COUNT;
    int lh = compact ? 20 : 24, vh = compact ? 26 : 32, step = compact ? 47 : 58;
    fact_h(u, 40, y, 200, lh, vh, PS_INSP_VIDPID, v, C_INK);
    fact_h(u, 250, y, 190, lh, vh, PS_INSP_SPEED, sp, d->speed == PSP_HIGH ? C_BRAND : C_INK);
    y += step;
    fact_h(u, 40, y, 200, lh, vh, PS_INSP_POWER, pw, d->ma > BUDGET_MA ? C_BRAND : C_INK);
    fact_h(u, 250, y, 190, lh, vh, PS_INSP_WHERE, where, C_INK);
    y += step;
    fact_h(u, 40, y, 200, lh, vh, PS_INSP_CLASS, cls[0] ? cls : "-", C_INK);
    fact_h(u, 250, y, 190, lh, vh, PS_INSP_USB, usb, C_INK);
    y += step;
    fact_h(u, 40, y, 200, lh, vh, PS_INSP_IFACES, ifs, C_INK);
    fact_h(u, 250, y, 190, lh, vh, PS_INSP_MAKER, d->maker[0] ? d->maker : "-", C_SEC);
    y += compact ? 46 : 56;
    /* live input from this device */
    if (has_live) {
        int row_h = compact ? 24 : 28;
        text1(u, 40, y, 400, 24, PA_LEFT, label(u, C_DIM, S(a, PS_INSP_LIVE), 0));
        y += 24;
        int h = PG_H - 12 - y;
        if (h >= row_h + 4) {
            rr(u, 20, y, 440, h, 16, OPQ(C_PAD_BG), 0, 0);
            int lines = (h - 4) / row_h;
            int first = a->log_n > lines ? a->log_n - lines : 0;
            for (int i = first; i < a->log_n; i++) {
                uint32_t c = i == a->log_n - 1 ? C_BRAND : C_SEC;
                text1(u, 36, y + 4 + (i - first) * row_h, 410, row_h, PA_LEFT, rt(PF_T20, c, a->log[i], 0));
            }
        }
    }
}

bool ui_inspect_click(app_ui_t *a, uint16_t act)
{
    int ndev = a->snap.ndev < APP_DEVS ? a->snap.ndev : APP_DEVS;
    if (a->page == P_INSPECT && act >= A_ROW0 && act < A_ROW0 + ndev) {
        a->dev_addr = a->snap.dev[act - A_ROW0].addr;
        ui_open(a, P_DEVICE);
        return true;
    }
    return false;
}

void ui_inspect_input(app_ui_t *a, const app_input_t *ev)
{
    if (a->page != P_DEVICE || ev->dev != a->dev_addr) {
        return;
    }
    char line[48];
    switch (ev->kind) {
    case PI_KEY:
        if (ev->key.cp >= 0x20 && ev->key.cp < 0x7F) {
            snprintf(line, sizeof(line), "KEY %02X '%c' %s mod %02X", ev->key.usage, (char)ev->key.cp,
                     ev->key.down ? "down" : "up", ev->key.mods);
        } else {
            snprintf(line, sizeof(line), "KEY %02X %s mod %02X", ev->key.usage, ev->key.down ? "down" : "up",
                     ev->key.mods);
        }
        break;
    case PI_MOUSE:
        snprintf(line, sizeof(line), "MOUSE %+d %+d wheel %+d btn %u", ev->mouse.dx, ev->mouse.dy, ev->mouse.wheel,
                 ev->mouse.buttons);
        break;
    case PI_PAD:
        snprintf(line, sizeof(line), "PAD %05lX L%+d,%+d R%+d,%+d T%u,%u", (unsigned long)ev->pad.buttons, ev->pad.lx,
                 ev->pad.ly, ev->pad.rx, ev->pad.ry, ev->pad.lt, ev->pad.rt);
        break;
    case PI_MEDIA:
        snprintf(line, sizeof(line), "MEDIA %03X %s", ev->media.usage, ev->media.down ? "down" : "up");
        break;
    case PI_MIDI:
        snprintf(line, sizeof(line), "MIDI %02X %02X %02X", ev->midi.status, ev->midi.d1, ev->midi.d2);
        break;
    case PI_DIAL:
        snprintf(line, sizeof(line), "DIAL %+d %s", ev->dial.delta, ev->dial.down ? "pressed" : "");
        break;
    default:
        return;
    }
    /* a stream of mouse moves replaces its own last line */
    bool same = ev->kind == PI_MOUSE && a->log_n && strncmp(a->log[a->log_n - 1], "MOUSE", 5) == 0 &&
                ev->mouse.buttons == 0 && !ev->mouse.wheel;
    if (!same) {
        if (a->log_n == INSPECT_LOG) {
            memmove(a->log[0], a->log[1], sizeof(a->log[0]) * (INSPECT_LOG - 1));
            a->log_n--;
        }
        a->log_n++;
    }
    snprintf(a->log[a->log_n - 1], sizeof(a->log[0]), "%s", line);
    ui_inval(a, prect(20, 200, 440, 280));
}
