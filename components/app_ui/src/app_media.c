// SPDX-License-Identifier: Apache-2.0
// CAMERA and MIRROR (the USB camera full screen; photos are kept as the
// camera's own JPEG), TIME-LAPSE, GALLERY and the photo viewer.
#include "app_draw.h"

#define FLASH_MS 220
#define LAPSE_FRAME_MS 125
#define THUMB 136
#define THUMB_GAP 12
static const uint8_t k_every[] = {2, 5, 10, 30, 60};

static void cam_status(ui_t *u, prect_t r)
{
    app_ui_t *a = u->a;
    const app_snapshot_t *s = &a->snap;
    ps_id_t msg = !ui_has(a, PK_CAMERA)   ? PS_INSERT_CAMERA
                  : s->cam == PCAM_ERROR  ? PS_CAM_ERROR
                                          : PS_CAM_STARTING;
    const app_dev_t *d = ui_first(a, PK_CAMERA);
    if (!d) {
        for (int i = 0; i < s->ndev && i < APP_DEVS; i++) {
            if (s->dev[i].kind == PK_CAMERA && s->dev[i].status == PDS_UNSUPPORTED) {
                d = &s->dev[i];
                break;
            }
        }
    }
    bool bad = s->cam == PCAM_ERROR || (d && d->status == PDS_UNSUPPORTED);
    if (d && d->status == PDS_UNSUPPORTED) {
        ps_id_t why = ui_reason_name(d->reason);
        msg = why != PS__COUNT ? why : PS_STATUS_UNSUPPORTED;
    }
    tile(u, PG_CAMERA, r.x + r.w / 2 - 40, r.y + r.h / 2 - 70, 80, d != NULL && d->status != PDS_UNSUPPORTED);
    text1(u, r.x + 20, r.y + r.h / 2 + 24, r.w - 40, 40, PA_CENTER,
          title(22, bad ? C_BRAND : C_SEC, S(a, msg), 0));
}

static bool picture(ui_t *u, prect_t r, bool mirror)
{
    app_ui_t *a = u->a;
    if (!u->g) {
        return a->snap.cam == PCAM_LIVE;
    }
    if (a->snap.cam == PCAM_LIVE && a->pf.camera_picture && a->pf.camera_picture(a->pf.ctx, u->g, r, mirror)) {
        return true;
    }
    pg_fill(u->g, r.x, r.y, r.w, r.h, OPQ(C_PAD_BG));
    cam_status(u, r);
    return false;
}

static void chip(ui_t *u, int cx, int y, const char *s)
{
    prun_t r = rt(PF_D20, C_INK, s, 0);
    int w = (int)pg_runs_width(&r, 1) + 28;
    rr(u, cx - w / 2, y, w, 36, 18, ARGB(150, 0x000000), 0, 0);
    text(u, cx - w / 2, y, w, 36, PA_CENTER, &r, 1);
}

void ui_page_camera(ui_t *u)
{
    app_ui_t *a = u->a;
    const app_snapshot_t *s = &a->snap;
    bool mirror_page = a->page == P_MIRROR;
    bool live = picture(u, prect(0, 0, PG_W, PG_H), mirror_page || a->mirror);
    if (u->g) {
        pg_circle(u->g, 44, 40, 24, ARGB(150, 0x000000));
    }
    ui_icon(u, "back", 44 - 13, 40 - 13, 26, C_INK);
    hit(u, 44 - 24, 40 - 24, 48, 48, 24, K_HEADER, A_BACK);
    if (mirror_page) {
        return;
    }
    if (live && s->cam_w) {
        char res[40];
        snprintf(res, sizeof(res), "%u×%u · %u %s", s->cam_w, s->cam_h, s->cam_fps, S(a, PS_CAM_FPS));
        chip(u, PG_W / 2, 22, res);
        if (s->cam_streams > 1) {
            hit(u, PG_W / 2 - 110, 16, 220, 48, 18, K_HEADER, A_BTN1);
        }
    }
    /* gallery, shutter, mirror */
    if (u->g) {
        pg_circle(u->g, 72, 420, 30, ARGB(150, 0x000000));
        pg_circle(u->g, PG_W / 2, 416, 38, OPQ(live ? C_INK : C_FAINT));
        pg_ring(u->g, PG_W / 2, 416, 46, 4, OPQ(live ? C_INK : C_FAINT));
        pg_circle(u->g, 408, 420, 30, ARGB(150, 0x000000));
    }
    if (u->g) {
        pg_matrix(u->g, PG_PHOTO, 72 - 17, 420 - 17, 4, 3, OPQ(C_INK), OPQ(C_BRAND), OPQ(C_DOT_OFF), false);
    }
    hit(u, 42, 390, 60, 60, 30, K_BUTTON, A_BTN2);
    hit(u, PG_W / 2 - 48, 368, 96, 96, 48, K_PRIMARY, A_BTN0);
    ui_icon(u, "switchApp", 408 - 14, 420 - 14, 28, a->mirror ? C_BRAND : C_INK);
    hit(u, 378, 390, 60, 60, 30, K_BUTTON, A_BTN3);
    if (u->g && a->shot_ms && a->now - a->shot_ms < FLASH_MS) {
        pg_fill(u->g, 0, 0, PG_W, PG_H, ARGB(200 - (a->now - a->shot_ms) * 200 / FLASH_MS, 0xFFFFFF));
    }
}

void ui_page_lapse(ui_t *u)
{
    app_ui_t *a = u->a;
    const app_snapshot_t *s = &a->snap;
    header(u, S(a, PS_APP_LAPSE_NAME), NULL, A_NONE);
    prect_t r = prect(20, 84, 440, 228);
    if (u->g) {
        pg_t sub = *u->g;
        sub.clip = prect_intersect(u->g->clip, r);
        ui_t uu = {a, &sub};
        picture(&uu, r, false);
    }
    if (s->lapse_on) {
        char n[24];
        snprintf(n, sizeof(n), "%u", s->lapse_frames);
        rr(u, 32, 96, 150, 36, 18, ARGB(160, 0x000000), 0, 0);
        TX(u, 32, 96, 150, 36, PA_CENTER, sq(OPQ(C_BRAND), 10, 0), num(24, C_INK, n, 8),
           label(u, C_SEC, S(a, PS_LP_FRAMES), 6));
    }
    char ev[16];
    snprintf(ev, sizeof(ev), "%u", a->lapse_every);
    int y = 324;
    TX(u, 28, y, 112, 60, PA_LEFT, label(u, C_DIM, S(a, PS_LP_EVERY), 0));
    button(u, 140, y, 60, 60, "-", 28, B_OUTLINE, A_BTN1);
    TX(u, 200, y, 120, 60, PA_CENTER, num(32, C_INK, ev, 0), label(u, C_DIM, S(a, PS_LP_SEC), 4));
    button(u, 320, y, 60, 60, "+", 28, B_OUTLINE, A_BTN2);
    bool can = s->cam == PCAM_LIVE || s->lapse_on;
    button(u, 24, 396, 432, 60, S(a, s->lapse_on ? PS_COMMON_STOP : PS_COMMON_START), 24,
           s->lapse_on ? B_DANGER : can ? B_PRIMARY : B_OUTLINE, A_BTN0);
}

/* ---- GALLERY ------------------------------------------------------------------------ */
void ui_page_gallery(ui_t *u)
{
    app_ui_t *a = u->a;
    header(u, S(a, PS_APP_GALLERY_NAME), NULL, A_NONE);
    button(u, 24, 84, 210, 60, S(a, PS_APP_GALLERY_NAME), 22, a->lib_kind == PM_PHOTO ? B_ON : B_OUTLINE, A_BTN0);
    button(u, 246, 84, 210, 60, S(a, PS_GA_LAPSE), 22, a->lib_kind == PM_LAPSE ? B_ON : B_OUTLINE, A_BTN1);
    int top = 156;
    if (a->n_files == 0) {
        ui_set_list(a, top, LIST_BOTTOM - top, 0);
        tile(u, PG_PHOTO, 200, 210, 80, false);
        text1(u, 40, 310, 400, 40, PA_CENTER, title(22, C_DIM, S(a, PS_GA_EMPTY), 0));
        return;
    }
    int rows = (a->n_files + 2) / 3;
    ui_set_list(a, top, LIST_BOTTOM - top, rows * (THUMB + THUMB_GAP) - THUMB_GAP);
    int x0 = (PG_W - 3 * THUMB - 2 * THUMB_GAP) / 2;
    for (int i = 0; i < a->n_files && i < LIST_ROWS; i++) {
        int x = x0 + (i % 3) * (THUMB + THUMB_GAP), y = top + (i / 3) * (THUMB + THUMB_GAP) - a->scroll;
        if (y + THUMB <= top || y >= LIST_BOTTOM) {
            continue;
        }
        if (u->g) {
            pg_t sub = *u->g;
            sub.clip = prect_intersect(u->g->clip, prect(x, top, THUMB, LIST_BOTTOM - top));
            sub.clip = prect_intersect(sub.clip, prect(x, y, THUMB, THUMB));
            if (!prect_empty(sub.clip)) {
                pg_fill(&sub, x, y, THUMB, THUMB, OPQ(C_PAD_BG));
                if (!a->pf.media_picture ||
                    !a->pf.media_picture(a->pf.ctx, a->lib_kind, a->files[i].name, 0, &sub, prect(x, y, THUMB, THUMB))) {
                    pg_matrix(&sub, PG_PHOTO, x + THUMB / 2 - 17, y + THUMB / 2 - 17, 4, 3, OPQ(C_FAINT),
                              OPQ(C_FAINT), OPQ(C_DOT_OFF), false);
                }
                if (a->lib_kind == PM_LAPSE) {
                    char n[12];
                    snprintf(n, sizeof(n), "%lu", (unsigned long)a->files[i].size);
                    ui_t uu = {a, &sub};
                    rr(&uu, x + 6, y + THUMB - 34, 64, 28, 14, ARGB(160, 0x000000), 0, 0);
                    TX(&uu, x + 6, y + THUMB - 34, 64, 28, PA_CENTER, num(24, C_INK, n, 0));
                }
                pg_rrect(&sub, x, y, THUMB, THUMB, 12, 0, OPQ(a->pressed == A_ROW0 + i ? C_BRAND : C_LANE_BORDER), 1);
            }
            continue;
        }
        int ty = y < top ? top : y, by = y + THUMB > LIST_BOTTOM ? LIST_BOTTOM : y + THUMB;
        hit(u, x, ty, THUMB, by - ty, 12, K_ROW, (uint16_t)(A_ROW0 + i));
    }
}

void ui_page_photo(ui_t *u)
{
    app_ui_t *a = u->a;
    if (a->file_sel < 0 || a->file_sel >= a->n_files) {
        header(u, NULL, NULL, A_NONE);
        return;
    }
    const app_file_t *f = &a->files[a->file_sel];
    if (u->g) {
        pg_fill(u->g, 0, 0, PG_W, PG_H, OPQ(0x000000));
        int frame = a->lib_kind == PM_LAPSE ? a->lapse_frame : 0;
        if (!a->pf.media_picture ||
            !a->pf.media_picture(a->pf.ctx, a->lib_kind, f->name, frame, u->g, prect(0, 0, PG_W, PG_H))) {
            text1(u, 40, 220, 400, 40, PA_CENTER, title(22, C_DIM, S(a, PS_DR_UNREADABLE), 0));
        }
    }
    hit(u, 8, 80, 112, 320, 0, K_BUTTON, A_BTN1);
    hit(u, 360, 80, 112, 320, 0, K_BUTTON, A_BTN2);
    icon_button(u, 44, 40, "back", C_BACK_BG, C_INK, A_BACK);
    char idx[16];
    snprintf(idx, sizeof(idx), "%d / %d", a->file_sel + 1, a->n_files);
    chip(u, PG_W / 2, 22, idx);
    icon_button(u, 436, 40, "trash", C_BACK_BG, C_INK, A_BTN0);
}

/* ---- dispatch -------------------------------------------------------------------------- */
static void shoot(app_ui_t *a)
{
    if (a->snap.cam != PCAM_LIVE || !a->pf.camera_shoot) {
        return;
    }
    if (a->pf.camera_shoot(a->pf.ctx, a->mirror)) {
        a->shot_ms = a->now;
        ui_toast(a, S(a, PS_CAM_SAVED));
        if (a->pf.rumble) {
            a->pf.rumble(a->pf.ctx, 0, 120, 40);
        }
    } else {
        ui_toast(a, S(a, a->snap.nand_ok ? PS_COMMON_NAND_FULL : PS_COMMON_NAND_MISSING));
    }
    ui_invalidate(a);
}

static void photo_step(app_ui_t *a, int d)
{
    if (a->n_files <= 0) {
        return;
    }
    int cur = a->file_sel < 0 || a->file_sel >= a->n_files ? 0 : a->file_sel;
    int next = (cur + d) % a->n_files;
    a->file_sel = next < 0 ? next + a->n_files : next;
    a->lapse_frame = 0;
    ui_invalidate(a);
}

static void lapse_toggle(app_ui_t *a)
{
    if (!a->pf.camera_lapse) {
        return;
    }
    bool on = !a->snap.lapse_on;
    if (on && a->snap.cam != PCAM_LIVE) {
        return;
    }
    a->pf.camera_lapse(a->pf.ctx, on, a->lapse_every);
}

bool ui_media_click(app_ui_t *a, uint16_t act)
{
    switch (a->page) {
    case P_CAMERA:
        if (act == A_BTN0) {
            shoot(a);
        } else if (act == A_BTN1 && a->pf.camera_stream && a->snap.cam_streams > 1) {
            a->pf.camera_stream(a->pf.ctx, (a->snap.cam_stream + 1) % a->snap.cam_streams);
        } else if (act == A_BTN2) {
            a->lib_kind = PM_PHOTO;
            ui_open(a, P_GALLERY);
        } else if (act == A_BTN3) {
            a->mirror = !a->mirror;
            ui_invalidate(a);
        }
        return true;
    case P_LAPSE:
        if (act == A_BTN0) {
            lapse_toggle(a);
        } else if ((act == A_BTN1 || act == A_BTN2) && !a->snap.lapse_on) {
            int i = 0;
            while (i < LEN(k_every) - 1 && k_every[i] < a->lapse_every) {
                i++;
            }
            i += act == A_BTN2 ? 1 : -1;
            i = i < 0 ? 0 : i >= LEN(k_every) ? LEN(k_every) - 1 : i;
            a->lapse_every = k_every[i];
            ui_invalidate(a);
        }
        return true;
    case P_GALLERY:
        if (act == A_BTN0 || act == A_BTN1) {
            a->lib_kind = act == A_BTN0 ? PM_PHOTO : PM_LAPSE;
            a->scroll = 0;
            ui_lib_reload(a);
            ui_invalidate(a);
        } else if (act >= A_ROW0 && act <= A_ROW_LAST && act - A_ROW0 < a->n_files) {
            a->file_sel = act - A_ROW0;
            ui_open(a, P_PHOTO);
        }
        return true;
    case P_PHOTO:
        if (act == A_BTN0) {
            ui_confirm(a, CF_DELETE_PHOTO);
        } else if (act == A_BTN1 || act == A_BTN2) {
            photo_step(a, act == A_BTN2 ? 1 : -1);
        }
        return true;
    default:
        return false;
    }
}

bool ui_media_input(app_ui_t *a, const app_input_t *ev)
{
    bool key = ev->kind == PI_KEY && ev->key.down;
    uint32_t pressed = ev->kind == PI_PAD ? ev->pad.buttons & ~a->pad_buttons : 0;
    if (a->page == P_CAMERA) {
        if ((!a->focus_on && ((key && (ev->key.usage == KU_SPACE || ev->key.usage == KU_ENTER)) || (pressed & PAD_A))) ||
            (ev->kind == PI_MEDIA && ev->media.down && ev->media.usage == MU_PLAY)) {
            shoot(a);
            return true;
        }
    } else if (a->page == P_PHOTO) {
        int d = 0;
        if (key) {
            d = ev->key.usage == KU_RIGHT ? 1 : ev->key.usage == KU_LEFT ? -1 : 0;
            if (ev->key.usage == KU_DELETE) {
                ui_confirm(a, CF_DELETE_PHOTO);
                return true;
            }
        }
        if (pressed & (PAD_RIGHT | PAD_R1)) {
            d = 1;
        } else if (pressed & (PAD_LEFT | PAD_L1)) {
            d = -1;
        }
        if (d) {
            photo_step(a, d);
            return true;
        }
    } else if (a->page == P_LAPSE && ((!a->focus_on && key && ev->key.usage == KU_SPACE) || (pressed & PAD_START))) {
        lapse_toggle(a);
        return true;
    }
    return false;
}

void ui_media_tick(app_ui_t *a)
{
    const app_snapshot_t *s = &a->snap;
    bool cam = a->page == P_CAMERA || a->page == P_MIRROR || a->page == P_LAPSE;
    if (cam && s->cam_gen != a->cam_gen) {
        a->cam_gen = s->cam_gen;
        ui_inval(a, a->page == P_LAPSE ? prect(20, 84, 440, 248) : prect(0, 0, PG_W, PG_H));
    }
    if (a->page == P_CAMERA && a->shot_ms) {
        ui_inval(a, prect(0, 0, PG_W, PG_H));
        if (a->now - a->shot_ms >= FLASH_MS) {
            a->shot_ms = 0;
        }
    }
    if (a->page == P_PHOTO && a->lib_kind == PM_LAPSE && a->file_sel >= 0 && a->file_sel < a->n_files &&
        a->sheet == SH_NONE) {
        uint32_t frames = a->files[a->file_sel].size;
        int f = frames ? (int)(((a->now - a->page_ms) / LAPSE_FRAME_MS) % frames) : 0;
        if (f != a->lapse_frame) {
            a->lapse_frame = f;
            ui_inval(a, prect(0, 0, PG_W, PG_H));
        }
    }
}

void ui_media_enter(app_ui_t *a, page_t p)
{
    if ((p == P_CAMERA || p == P_MIRROR || p == P_LAPSE) && a->pf.camera_run) {
        a->pf.camera_run(a->pf.ctx, true);
    }
    if (p == P_GALLERY) {
        if (a->lib_kind != PM_LAPSE) {
            a->lib_kind = PM_PHOTO;
        }
        ui_lib_reload(a);
    }
    if (p == P_PHOTO) {
        a->lapse_frame = 0;
        if (a->n_files == 0) {
            if (a->lib_kind != PM_LAPSE) {
                a->lib_kind = PM_PHOTO;
            }
            ui_lib_reload(a);
        } else if (a->file_sel < 0 || a->file_sel >= a->n_files) {
            a->file_sel = 0;
        }
    }
    a->shot_ms = 0;
}

void ui_media_leave(app_ui_t *a, page_t p)
{
    if (p == P_LAPSE && a->snap.lapse_on && a->pf.camera_lapse) {
        a->pf.camera_lapse(a->pf.ctx, false, a->lapse_every);
    }
    if ((p == P_CAMERA || p == P_MIRROR || p == P_LAPSE) && a->pf.camera_run) {
        a->pf.camera_run(a->pf.ctx, false);
    }
}
