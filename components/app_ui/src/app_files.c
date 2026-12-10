// SPDX-License-Identifier: Apache-2.0
// FILES (browse a USB drive: folders, pictures, text, WAV on the speaker),
// the file viewer, and COPY (the board's library into USB_HOST/ on the drive).
#include "app_draw.h"

#define ROW_H 64
#define ROW_GAP 8
#define VIEW_LINE_H 28

static bool drive_ready(const app_ui_t *a)
{
    return a->snap.drive == PDRV_READY;
}

static void drive_state(ui_t *u, int y)
{
    app_ui_t *a = u->a;
    const app_snapshot_t *s = &a->snap;
    ps_id_t msg = PS_INSERT_DRIVE;
    if (s->drive == PDRV_MOUNTING) {
        msg = PS_DR_READING;
    } else if (s->drive == PDRV_UNSUPPORTED) {
        msg = PS_REASON_FILESYSTEM;
    } else if (s->drive == PDRV_ERROR) {
        msg = PS_STATUS_ERROR;
    }
    tile(u, PG_DRIVE, 200, y, 80, s->drive != PDRV_NONE);
    text1(u, 40, y + 100, 400, 40, PA_CENTER, title(22, s->drive >= PDRV_UNSUPPORTED ? C_BRAND : C_DIM, S(a, msg), 0));
}

static uint8_t glyph_for(uint8_t type)
{
    switch (type) {
    case PFT_DIR:
        return PG_FOLDER;
    case PFT_IMAGE:
        return PG_PHOTO;
    case PFT_AUDIO:
        return PG_WAVE;
    case PFT_TEXT:
        return PG_NOTE;
    default:
        return PG_OTHER;
    }
}

static void size_text(uint32_t b, char *out, int cap)
{
    if (b >= 1024 * 1024) {
        snprintf(out, (size_t)cap, "%lu.%lu MB", (unsigned long)(b >> 20), (unsigned long)(((b & 0xFFFFF) * 10) >> 20));
    } else if (b >= 1024) {
        snprintf(out, (size_t)cap, "%lu KB", (unsigned long)(b >> 10));
    } else {
        snprintf(out, (size_t)cap, "%lu B", (unsigned long)b);
    }
}

void ui_files_refresh(app_ui_t *a)
{
    if (!drive_ready(a)) {
        a->dir[0] = 0;
        a->n_files = 0;
    } else {
        int n = a->pf.drive_list ? a->pf.drive_list(a->pf.ctx, a->dir, a->files, APP_FILES, 0) : 0;
        a->n_files = n < 0 ? 0 : n > APP_FILES ? APP_FILES : n;
    }
    a->files_gen = a->snap.drive_gen;
    a->scroll = 0;
}

static bool child_path(const app_ui_t *a, const char *name, char *out, int cap)
{
    int n = snprintf(out, (size_t)cap, "%s%s%s", a->dir, a->dir[0] ? "/" : "", name);
    return n >= 0 && n < cap;
}

void ui_page_files(ui_t *u)
{
    app_ui_t *a = u->a;
    const app_snapshot_t *s = &a->snap;
    const char *here = strrchr(a->dir, '/');
    header(u, a->dir[0] ? (here ? here + 1 : a->dir) : (s->drive_label[0] ? s->drive_label : S(a, PS_KIND_DRIVE)),
           NULL, A_NONE);
    if (!drive_ready(a)) {
        ui_set_list(a, HEADER_H, LIST_BOTTOM - HEADER_H, 0);
        drive_state(u, 150);
        return;
    }
    char sum[64];
    snprintf(sum, sizeof(sum), "%lu / %lu MB %s", (unsigned long)s->drive_free_mb, (unsigned long)s->drive_total_mb,
             S(a, PS_DR_FREE));
    text1(u, 28, 78, 424, 30, PA_LEFT, body(C_DIM, sum, 0));
    int top = 112;
    bool up = a->dir[0] != 0;
    int rows = a->n_files + (up ? 1 : 0);
    ui_set_list(a, top, LIST_BOTTOM - top, rows * (ROW_H + ROW_GAP) - ROW_GAP);
    if (rows == 0) {
        text1(u, 40, 220, 400, 40, PA_CENTER, title(22, C_DIM, S(a, PS_DR_EMPTY), 0));
        return;
    }
    pg_t clipped, *g = list_begin(u, &clipped);
    for (int r = 0; r < rows; r++) {
        int y = top + r * (ROW_H + ROW_GAP) - a->scroll;
        int i = up ? r - 1 : r;
        uint16_t act = (uint16_t)(A_ROW0 + r);
        if (i < 0) {
            if (lane(u, 20, y, 440, ROW_H, false, act)) {
                tile(u, PG_FOLDER, 32, y + 10, 44, false);
                TX(u, 92, y, 300, ROW_H, PA_LEFT, title(22, C_SEC, "..", 0));
            }
            continue;
        }
        const app_file_t *f = &a->files[i];
        char path[APP_PATH_MAX];
        bool playing = child_path(a, f->name, path, sizeof(path)) && s->playing && strcmp(s->playing_name, path) == 0;
        if (!lane(u, 20, y, 440, ROW_H, playing, act)) {
            continue;
        }
        tile(u, glyph_for(f->type), 32, y + 10, 44, f->type != PFT_OTHER);
        text1(u, 92, y, f->type == PFT_DIR ? 320 : 250, ROW_H, PA_LEFT,
              title(22, f->type == PFT_OTHER ? C_SEC : C_INK, f->name, 0));
        if (f->type == PFT_DIR) {
            chevron(u, 428, y + ROW_H / 2, C_SEC);
        } else {
            char sz[24];
            size_text(f->size, sz, sizeof(sz));
            TX(u, 340, y, 104, ROW_H, PA_RIGHT, body(playing ? C_BRAND : C_DIM, sz, 0));
        }
    }
    list_end(u, g);
}

void ui_page_file_view(ui_t *u)
{
    app_ui_t *a = u->a;
    const char *name = strrchr(a->view_path, '/');
    name = name ? name + 1 : a->view_path;
    if (a->view_type == PFT_IMAGE) {
        if (u->g) {
            pg_fill(u->g, 0, 0, PG_W, PG_H, OPQ(0x000000));
            if (!a->pf.drive_picture || !a->pf.drive_picture(a->pf.ctx, a->view_path, u->g, prect(0, 0, PG_W, PG_H))) {
                text1(u, 40, 220, 400, 40, PA_CENTER, title(22, C_DIM, S(a, PS_DR_UNREADABLE), 0));
            }
        }
        icon_button(u, 44, 40, "back", C_BACK_BG, C_INK, A_BACK);
        return;
    }
    header(u, name, NULL, A_NONE);
    rr(u, 20, 84, 440, 384, 18, OPQ(C_PAD_BG), 0, 0);
    if (a->text_len <= 0) {
        ui_set_list(a, 84, 384, 0);
        text1(u, 40, 240, 400, 40, PA_CENTER, title(22, C_DIM, S(a, PS_DR_UNREADABLE), 0));
        return;
    }
    /* scrolls by lines: count exact wrapped lines before clamping scroll */
    const char *end = a->text + a->text_len;
    int total_lines = 0;
    for (const char *p = a->text; p < end;) {
        const char *q = pg_wrap(p, end, PF_T20, 404);
        total_lines++;
        if (q < end && *q == '\n') {
            p = q + 1;
        } else if (q > p) {
            p = q;
        } else {
            p++;
        }
    }
    ui_set_list(a, 84, 384, total_lines * VIEW_LINE_H + 24);
    int max_lines = 13, line = 0, skip = a->scroll / VIEW_LINE_H;
    const char *p = a->text;
    char buf[160];
    while (p < end && line < skip + max_lines) {
        const char *q = pg_wrap(p, end, PF_T20, 404);
        int n = (int)(q - p);
        if (n >= (int)sizeof(buf)) {
            n = (int)sizeof(buf) - 1;
            while (n > 0 && ((uint8_t)p[n] & 0xC0) == 0x80) {
                n--;
            }
        }
        memcpy(buf, p, (size_t)n);
        buf[n] = 0;
        if (line >= skip) {
            prun_t r = rt(PF_T20, C_INK, buf, 0);
            text(u, 38, 96 + (line - skip) * VIEW_LINE_H, 410, VIEW_LINE_H, PA_LEFT, &r, 1);
        }
        line++;
        if (q < end && *q == '\n') {
            p = q + 1;
        } else if (q > p) {
            p = q;
        } else {
            p++;
        }
    }
}

void ui_page_copy(ui_t *u)
{
    app_ui_t *a = u->a;
    const app_snapshot_t *s = &a->snap;
    header(u, S(a, PS_APP_COPY_NAME), NULL, A_NONE);
    if (!drive_ready(a)) {
        drive_state(u, 150);
        return;
    }
    static const struct {
        uint8_t kind, glyph;
        uint16_t name;
    } k_rows[] = {
        {PM_PHOTO, PG_PHOTO, PS_APP_GALLERY_NAME},
        {PM_REC, PG_MIC, PS_APP_RECORDER_NAME},
        {PM_NOTE, PG_NOTE, PS_APP_NOTES_NAME},
        {PM_LAPSE, PG_CAMERA, PS_GA_LAPSE},
    };
    for (int i = 0; i < LEN(k_rows); i++) {
        int y = 84 + i * 54;
        tile(u, k_rows[i].glyph, 28, y + 4, 44, true);
        text1(u, 88, y, 260, 52, PA_LEFT, title(22, C_INK, S(a, (ps_id_t)k_rows[i].name), 0));
        char n[12];
        snprintf(n, sizeof(n), "%u", s->n_media[k_rows[i].kind]);
        TX(u, 340, y, 112, 52, PA_RIGHT, num(28, C_SEC, n, 0));
    }
    char line[96];
    snprintf(line, sizeof(line), "%s · %s · %lu MB %s", s->drive_label[0] ? s->drive_label : S(a, PS_KIND_DRIVE),
             S(a, PS_DR_TO_FOLDER), (unsigned long)s->drive_free_mb, S(a, PS_DR_FREE));
    text1(u, 28, 304, 424, 28, PA_LEFT, body(C_DIM, line, 0));
    if (s->copy == PCOPY_RUNNING || s->copy == PCOPY_DONE || s->copy == PCOPY_FAILED) {
        int pct = s->copy_total ? s->copy_done * 100 / s->copy_total : 0;
        cells(u, 28, 340, 26, 12, 4, s->copy == PCOPY_DONE ? 100 : pct, s->copy == PCOPY_FAILED ? C_BRAND : C_INK);
        char st[48];
        ps_id_t k = s->copy == PCOPY_RUNNING ? PS_DR_COPYING : s->copy == PCOPY_DONE ? PS_DR_COPIED : PS_DR_COPY_FAILED;
        snprintf(st, sizeof(st), "%s  %u / %u", S(a, k), s->copy_done, s->copy_total);
        text1(u, 28, 356, 424, 28, PA_LEFT, body(s->copy == PCOPY_FAILED ? C_BRAND : C_SEC, st, 0));
    }
    bool busy = s->copy == PCOPY_RUNNING;
    button(u, 24, 396, 432, 60, S(a, busy ? PS_DR_COPYING : PS_DR_COPY_ALL), 24, busy ? B_OUTLINE : B_PRIMARY,
           busy ? A_NONE : A_BTN0);
}

bool ui_files_click(app_ui_t *a, uint16_t act)
{
    switch (a->page) {
    case P_FILES: {
        bool up = a->dir[0] != 0;
        int r = act - A_ROW0;
        if (act < A_ROW0 || act > A_ROW_LAST || r >= a->n_files + (up ? 1 : 0)) {
            return true;
        }
        int i = up ? r - 1 : r;
        if (i < 0) {
            char *slash = strrchr(a->dir, '/');
            if (slash) {
                *slash = 0;
            } else {
                a->dir[0] = 0;
            }
            ui_files_refresh(a);
            ui_invalidate(a);
            return true;
        }
        const app_file_t *f = &a->files[i];
        char path[APP_PATH_MAX];
        if (!child_path(a, f->name, path, sizeof(path))) {
            ui_toast(a, S(a, PS_DR_UNREADABLE));
        } else if (f->type == PFT_DIR) {
            memcpy(a->dir, path, sizeof(a->dir));
            ui_files_refresh(a);
            ui_invalidate(a);
        } else if (f->type == PFT_AUDIO) {
            bool same = a->snap.playing && strcmp(a->snap.playing_name, path) == 0;
            if (same && a->pf.play_stop) {
                a->pf.play_stop(a->pf.ctx);
            } else if (a->pf.play_start && !a->pf.play_start(a->pf.ctx, PM__COUNT, path)) {
                ui_toast(a, S(a, PS_DR_UNREADABLE));
            }
        } else if (f->type == PFT_IMAGE || f->type == PFT_TEXT) {
            snprintf(a->view_path, sizeof(a->view_path), "%s", path);
            a->view_type = f->type;
            a->files_scroll = a->scroll;
            ui_open(a, P_FILE_VIEW);
        } else {
            ui_toast(a, S(a, PS_DR_UNREADABLE));
        }
        return true;
    }
    case P_COPY:
        if (act == A_BTN0 && a->pf.drive_copy && !a->pf.drive_copy(a->pf.ctx)) {
            ui_toast(a, S(a, PS_DR_COPY_FAILED));
        }
        return true;
    default:
        return false;
    }
}

void ui_files_enter(app_ui_t *a, page_t p)
{
    if (p == P_FILES) {
        ui_files_refresh(a);
    } else if (p == P_FILE_VIEW && a->view_type == PFT_TEXT) {
        a->text_len = a->pf.drive_text ? a->pf.drive_text(a->pf.ctx, a->view_path, a->text, APP_TEXT_MAX + 1) : 0;
        a->text_len = a->text_len < 0 ? 0 : a->text_len > APP_TEXT_MAX ? APP_TEXT_MAX : a->text_len;
        a->text[a->text_len] = 0;
    }
}

void ui_files_leave(app_ui_t *a, page_t p)
{
    /* A file may have started since the last snapshot; stopping twice is safe. */
    if (p == P_FILES && a->pf.play_stop) {
        a->pf.play_stop(a->pf.ctx);
    }
}

/* a drive that changed under FILES is listed again */
void ui_files_tick(app_ui_t *a)
{
    if (a->page == P_FILES && a->files_gen != a->snap.drive_gen) {
        ui_files_refresh(a);
        ui_invalidate(a);
    }
}
