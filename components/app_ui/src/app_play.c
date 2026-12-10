// SPDX-License-Identifier: Apache-2.0
// PAINT (mouse or finger, saved to the Gallery), COMET (a gamepad game whose
// hits rumble the pad and the board's motor) and PAD TEST.
#include <math.h>
#include <stdlib.h>

#include "app_draw.h"

static const uint32_t k_inks[] = {C_INK, C_BRAND, 0xF5D547, 0x5EC8E5, C_OK};
#define N_INKS ((int)(sizeof(k_inks) / sizeof(k_inks[0])))
/* the swatches, centred 102 + 56 i, with the chosen one's ring (radius 21) */
#define INK_STRIP prect(78, 16, 56 * (N_INKS - 1) + 48, 48)
#define PAINT_HINT_MS 4000

#define FIELD_Y 80
#define FIELD_H (PG_H - FIELD_Y)
#define SHIP_R 12.f
#define LIVES 3

static uint16_t rgb565(uint32_t rgb)
{
    return (uint16_t)(((rgb >> 8) & 0xF800) | ((rgb >> 5) & 0x07E0) | ((rgb >> 3) & 0x001F));
}

/* ---- PAINT ------------------------------------------------------------------------ */
static void canvas_clear(app_ui_t *a)
{
    if (!a->canvas) {
        return;
    }
    uint16_t bg = rgb565(C_BLACK);
    for (int i = 0; i < PAINT_W * PAINT_H; i++) {
        a->canvas[i] = bg;
    }
    ui_inval(a, prect(PAINT_X, PAINT_Y, PAINT_W, PAINT_H));
}

static void stroke(app_ui_t *a, int x0, int y0, int x1, int y1, float r, uint32_t rgb)
{
    if (!a->canvas) {
        return;
    }
    pg_t g = {a->canvas, PAINT_W, prect(0, 0, PAINT_W, PAINT_H)};
    x0 -= PAINT_X;
    x1 -= PAINT_X;
    y0 -= PAINT_Y;
    y1 -= PAINT_Y;
    pg_capsule(&g, (float)x0, (float)y0, (float)x1, (float)y1, r, OPQ(rgb));
    int pad = (int)r + 2;
    int lx = x0 < x1 ? x0 : x1, ly = y0 < y1 ? y0 : y1;
    ui_inval(a, prect(lx - pad + PAINT_X, ly - pad + PAINT_Y, abs(x1 - x0) + 2 * pad, abs(y1 - y0) + 2 * pad));
}

void ui_page_paint(ui_t *u)
{
    app_ui_t *a = u->a;
    icon_button(u, 44, 40, "back", C_BACK_BG, C_INK, A_BACK);
    /* swatches; the chosen one shows the pen size as a black dot in its middle */
    for (int i = 0; i < N_INKS; i++) {
        int cx = 102 + i * 56;
        if (u->g) {
            if (a->ink == i) {
                pg_ring(u->g, cx, 40, 20, 2.5f, OPQ(C_BRAND));
            }
            pg_circle(u->g, cx, 40, 14, OPQ(k_inks[i]));
            if (a->ink == i) {
                float r = a->pen_size / 4.f + 1.5f;
                pg_circle(u->g, cx, 40, r > 10 ? 10 : r, OPQ(C_BLACK));
            }
        }
        hit(u, cx - 22, 18, 44, 44, 22, K_HEADER, (uint16_t)(A_BTN0 + 2 + i));
    }
    ui_icon(u, "trash", 369, 27, 26, C_INK);
    hit(u, 360, 18, 44, 44, 22, K_HEADER, A_BTN1);
    ui_icon(u, "save", 425, 27, 26, C_INK);
    hit(u, 416, 18, 44, 44, 22, K_HEADER, A_BTN0);
    if (u->g && a->canvas) {
        pg_blit(u->g, a->canvas, PAINT_W, PAINT_X, PAINT_Y, PAINT_W, PAINT_H);
    } else if (!a->canvas) {
        text1(u, 40, 240, 400, 40, PA_CENTER, title(22, C_BRAND, S(a, PS_COMMON_NAND_FULL), 0));
    }
    if (a->now - a->page_ms < PAINT_HINT_MS) {
        text1(u, 20, PG_H - 44, 440, 32, PA_CENTER, body(C_FAINT, S(a, PS_PA_HINT), 0));
    }
    hit(u, PAINT_X, PAINT_Y, PAINT_W, PAINT_H, 0, K_SURFACE, A_SURFACE);
}

/* ---- COMET ------------------------------------------------------------------------- */
static float frand(app_ui_t *a, float lo, float hi)
{
    return lo + (hi - lo) * (float)(ui_rand(a) % 10000) / 10000.f;
}

static void game_reset(app_ui_t *a)
{
    a->ship_x = PG_W / 2.f;
    a->ship_y = PG_H - 70.f;
    memset(a->rocks, 0, sizeof(a->rocks));
    memset(a->sparks, 0, sizeof(a->sparks));
    a->score = 0;
    a->lives = LIVES;
    a->spawn_ms = a->now;
    a->hit_ms = 0;
}

static void buzz(app_ui_t *a, uint8_t strength, uint16_t ms)
{
    if (!a->pf.rumble) {
        return;
    }
    a->pf.rumble(a->pf.ctx, 0, strength, ms);
    const app_dev_t *pad = ui_first(a, PK_GAMEPAD);
    if (pad && (pad->caps & PCAP_RUMBLE)) {
        a->pf.rumble(a->pf.ctx, pad->addr, strength, ms);
    }
}

void ui_paint_pointer(app_ui_t *a, int x, int y, bool down)
{
    if (a->page == P_GAME) {
        if (down && a->game_state != 1) {
            a->game_state = 1;
            game_reset(a);
        }
        if (down) {
            a->ship_x = (float)x;
            a->ship_y = (float)(y - 40 < FIELD_Y + 20 ? FIELD_Y + 20 : y - 40);
        }
        return;
    }
    if (down && !a->pen_down) {
        a->pen_x = (int16_t)x;
        a->pen_y = (int16_t)y;
    }
    if (down) {
        stroke(a, a->pen_x, a->pen_y, x, y, a->pen_size / 2.f + 0.5f, k_inks[a->ink]);
        a->pen_x = (int16_t)x;
        a->pen_y = (int16_t)y;
    }
    a->pen_down = down;
}

static void game_step(app_ui_t *a, float dt)
{
    /* move: left stick, D-pad or arrow keys */
    float vx = a->pad.pad.lx / 127.f, vy = a->pad.pad.ly / 127.f;
    if (fabsf(vx) < 0.15f) {
        vx = 0;
    }
    if (fabsf(vy) < 0.15f) {
        vy = 0;
    }
    uint32_t b = a->pad.pad.buttons;
    vx += ((b & PAD_RIGHT) || (a->arrows & 2) ? 1.f : 0.f) - ((b & PAD_LEFT) || (a->arrows & 1) ? 1.f : 0.f);
    vy += ((b & PAD_DOWN) || (a->arrows & 8) ? 1.f : 0.f) - ((b & PAD_UP) || (a->arrows & 4) ? 1.f : 0.f);
    a->ship_x += vx * 0.32f * dt;
    a->ship_y += vy * 0.32f * dt;
    a->ship_x = a->ship_x < 16 ? 16 : a->ship_x > PG_W - 16 ? PG_W - 16 : a->ship_x;
    a->ship_y = a->ship_y < FIELD_Y + 20 ? FIELD_Y + 20 : a->ship_y > PG_H - 20 ? PG_H - 20 : a->ship_y;
    /* rocks come faster as the score grows */
    float level = 1.f + a->score / 25.f;
    uint32_t every = (uint32_t)(700.f / level);
    every = every < 160 ? 160 : every;
    if (a->now - a->spawn_ms >= every) {
        a->spawn_ms = a->now;
        for (int i = 0; i < ROCKS; i++) {
            if (!a->rocks[i].live) {
                rock_t *r = &a->rocks[i];
                r->live = true;
                r->r = frand(a, 10, 26);
                r->x = frand(a, r->r, PG_W - r->r);
                r->y = FIELD_Y - r->r;
                r->vx = frand(a, -0.04f, 0.04f);
                r->vy = frand(a, 0.10f, 0.20f) * (level > 3 ? 3 : level);
                break;
            }
        }
    }
    bool invulnerable = a->hit_ms && a->now - a->hit_ms < 1200;
    for (int i = 0; i < ROCKS; i++) {
        rock_t *r = &a->rocks[i];
        if (!r->live) {
            continue;
        }
        r->x += r->vx * dt;
        r->y += r->vy * dt;
        if (r->y - r->r > PG_H) {
            r->live = false;
            a->score++;
            continue;
        }
        float dx = r->x - a->ship_x, dy = r->y - a->ship_y;
        if (!invulnerable && dx * dx + dy * dy < (r->r + SHIP_R) * (r->r + SHIP_R)) {
            r->live = false;
            a->hit_ms = a->now;
            for (int s = 0; s < LEN(a->sparks); s++) {
                float ang = s * 6.2832f / LEN(a->sparks);
                a->sparks[s] = (spark_t){(int16_t)a->ship_x, (int16_t)a->ship_y, cosf(ang) * 0.25f, sinf(ang) * 0.25f};
            }
            buzz(a, a->lives > 1 ? 180 : 255, a->lives > 1 ? 220 : 500);
            if (a->pf.tone) {
                a->pf.tone(a->pf.ctx, a->lives > 1 ? 140 : 90, a->lives > 1 ? 160 : 420, 70);
            }
            if (--a->lives == 0) {
                a->game_state = 2;
                a->best = a->score > a->best ? a->score : a->best;
            }
        }
    }
}

static void draw_ship(pg_t *g, float x, float y, uint32_t rgb)
{
    pg_capsule(g, x, y - 14, x - 11, y + 10, 2.5f, OPQ(rgb));
    pg_capsule(g, x, y - 14, x + 11, y + 10, 2.5f, OPQ(rgb));
    pg_capsule(g, x - 11, y + 10, x + 11, y + 10, 2.5f, OPQ(rgb));
    pg_circle(g, x, y + 2, 3.5f, OPQ(C_BRAND));
}

void ui_page_game(ui_t *u)
{
    app_ui_t *a = u->a;
    icon_button(u, 44, 40, "back", C_BACK_BG, C_INK, A_BACK);
    char sc[16], best[16];
    snprintf(sc, sizeof(sc), "%lu", (unsigned long)a->score);
    snprintf(best, sizeof(best), "%lu", (unsigned long)a->best);
    TX(u, 84, 16, 160, 48, PA_LEFT, label(u, C_DIM, S(a, PS_GM_SCORE), 0), num(32, C_INK, sc, 10));
    TX(u, 250, 16, 140, 48, PA_RIGHT, label(u, C_DIM, S(a, PS_GM_BEST), 0), num(24, C_DIM, best, 8));
    for (int i = 0; i < LIVES; i++) {
        fill(u, 412 + i * 18, 34, 12, 12, OPQ(i < a->lives ? C_BRAND : C_DOT_OFF));
    }
    fill(u, 0, FIELD_Y - 1, PG_W, 1, OPQ(C_RULE));
    hit(u, 0, FIELD_Y, PG_W, FIELD_H, 0, K_SURFACE, A_SURFACE);
    if (!u->g) {
        return;
    }
    /* rocks enter from above the field: keep them off the header */
    pg_t field = *u->g, *g = &field;
    field.clip = prect_intersect(u->g->clip, prect(0, FIELD_Y, PG_W, FIELD_H));
    /* fixed stars */
    for (int i = 0; i < 40; i++) {
        int sx = (int)((i * 7919u) % PG_W), sy = FIELD_Y + (int)((i * 104729u + a->star_ms / 40) % FIELD_H);
        pg_fill(g, sx, sy, 2, 2, OPQ(i % 5 ? C_DOT_OFF : C_FAINT));
    }
    for (int i = 0; i < ROCKS; i++) {
        const rock_t *r = &a->rocks[i];
        if (r->live) {
            pg_circle(g, r->x, r->y, r->r, OPQ(0x3A3D39));
            pg_circle(g, r->x - r->r * 0.3f, r->y - r->r * 0.3f, r->r * 0.35f, OPQ(0x50544F));
        }
    }
    uint32_t since = a->hit_ms ? a->now - a->hit_ms : 99999;
    for (int s = 0; s < LEN(a->sparks) && since < 600; s++) {
        float t = (float)since;
        pg_fill(g, (int)(a->sparks[s].x + a->sparks[s].vx * t), (int)(a->sparks[s].y + a->sparks[s].vy * t), 5, 5,
                ARGB(255 - since * 255 / 600, C_BRAND));
    }
    if (a->game_state == 1 && !(since < 1200 && (since / 100) % 2)) {
        draw_ship(g, a->ship_x, a->ship_y, C_INK);
    }
    if (a->game_state != 1) {
        pg_rrect(g, 60, 170, 360, 200, 26, OPQ(0x141714), OPQ(C_LANE_BORDER), 1);
        ui_t uu = {a, g};
        if (a->game_state == 2) {
            text1(&uu, 60, 190, 360, 44, PA_CENTER, title(28, C_BRAND, S(a, PS_GM_OVER), 0));
            TX(&uu, 60, 236, 360, 56, PA_CENTER, num(44, C_INK, sc, 0));
        } else {
            draw_ship(g, PG_W / 2.f, 230, C_INK);
        }
        bool pad = ui_has(a, PK_GAMEPAD);
        text1(&uu, 60, 296, 360, 36, PA_CENTER, title(22, C_INK, S(a, pad ? PS_GM_START : PS_GM_TOUCH), 0));
        text1(&uu, 60, 330, 360, 30, PA_CENTER, body(C_DIM, S(a, pad ? PS_GM_TOUCH : PS_INSERT_GAMEPAD), 0));
    }
}

/* ---- PAD TEST ------------------------------------------------------------------------- */
static void stick(ui_t *u, int cx, int cy, int8_t x, int8_t y, bool pressed)
{
    if (!u->g) {
        return;
    }
    pg_circle(u->g, cx, cy, 42, OPQ(C_PAD_BG));
    pg_ring(u->g, cx, cy, 42, pressed ? 3.f : 1.5f, OPQ(pressed ? C_BRAND : C_LANE_BORDER));
    pg_circle(u->g, cx + x * 30 / 127.f, cy + y * 30 / 127.f, 12, OPQ(C_INK));
}

static void pad_key(ui_t *u, int x, int y, int w, int h, bool on, const char *l)
{
    rr(u, x, y, w, h, h / 2.f, OPQ(on ? C_BRAND : C_LANE_BG), OPQ(on ? C_BRAND : C_LANE_BORDER), 1);
    if (l) {
        TX(u, x, y, w, h, PA_CENTER, title(20, on ? C_BLACK : C_SEC, l, 0));
    }
}

void ui_page_padtest(ui_t *u)
{
    app_ui_t *a = u->a;
    const app_dev_t *d = ui_first(a, PK_GAMEPAD);
    header(u, d ? ui_dev_name(a, d) : S(a, PS_APP_PADTEST_NAME), NULL, A_NONE);
    if (!d) {
        tile(u, PG_GAMEPAD, 200, 170, 80, false);
        text1(u, 40, 270, 400, 40, PA_CENTER, title(22, C_DIM, S(a, PS_INSERT_GAMEPAD), 0));
        return;
    }
    uint32_t b = a->pad_seen ? a->pad.pad.buttons : 0;
    /* shoulders and triggers */
    pad_key(u, 28, 92, 96, 34, b & PAD_L1, "L1");
    pad_key(u, 356, 92, 96, 34, b & PAD_R1, "R1");
    cells(u, 136, 104, 8, 10, 3, a->pad.pad.lt * 100 / 255, C_BRAND);
    cells(u, 252, 104, 8, 10, 3, a->pad.pad.rt * 100 / 255, C_BRAND);
    pad_key(u, 196, 140, 40, 26, b & PAD_SELECT, NULL);
    pad_key(u, 244, 140, 40, 26, b & PAD_START, NULL);
    pad_key(u, 224, 176, 32, 32, b & PAD_HOME, NULL);
    /* D-pad */
    int dx = 96, dy = 210;
    pad_key(u, dx - 18, dy - 58, 36, 40, b & PAD_UP, NULL);
    pad_key(u, dx - 18, dy + 18, 36, 40, b & PAD_DOWN, NULL);
    pad_key(u, dx - 58, dy - 18, 40, 36, b & PAD_LEFT, NULL);
    pad_key(u, dx + 18, dy - 18, 40, 36, b & PAD_RIGHT, NULL);
    /* face buttons */
    int fx = 384, fy = 210;
    pad_key(u, fx - 20, fy - 62, 40, 40, b & PAD_Y, "Y");
    pad_key(u, fx - 20, fy + 22, 40, 40, b & PAD_A, "A");
    pad_key(u, fx - 62, fy - 20, 40, 40, b & PAD_X, "X");
    pad_key(u, fx + 22, fy - 20, 40, 40, b & PAD_B, "B");
    /* sticks */
    stick(u, 164, 322, a->pad.pad.lx, a->pad.pad.ly, b & PAD_L3);
    stick(u, 316, 322, a->pad.pad.rx, a->pad.pad.ry, b & PAD_R3);
    /* the device's own button bits, or how to start until the pad has spoken */
    if (a->pad_seen) {
        int n = a->pad.pad.raw_count ? a->pad.pad.raw_count : 16;
        n = n > 24 ? 24 : n;
        for (int i = 0; i < n; i++) {
            fill(u, 240 - n * 7 + i * 14, 380, 10, 10, OPQ((a->pad.pad.raw >> i) & 1 ? C_BRAND : C_DOT_OFF));
        }
    } else {
        text1(u, 40, 372, 400, 26, PA_CENTER, body(C_DIM, S(a, PS_PT_HINT), 0));
    }
    if (d->caps & PCAP_RUMBLE) {
        button(u, 150, 404, 180, 60, S(a, PS_PT_RUMBLE), 22, B_OUTLINE, A_BTN0);
    }
}

/* ---- dispatch ---------------------------------------------------------------------------- */
bool ui_play_input(app_ui_t *a, const app_input_t *ev)
{
    if (ev->kind == PI_PAD && (a->page == P_GAME || a->page == P_PADTEST)) {
        uint32_t pressed = ev->pad.buttons & ~a->pad.pad.buttons;
        a->pad = *ev;
        a->pad_seen = true;
        if (a->page == P_PADTEST) {
            ui_inval(a, prect(0, HEADER_H, PG_W, PG_H - HEADER_H));
            /* B leaves only after a moment, so it can be tested */
            if ((pressed & PAD_HOME) || ((pressed & PAD_B) && (ev->pad.buttons & PAD_SELECT))) {
                ui_back(a);
            }
            return true;
        }
        if ((pressed & (PAD_A | PAD_START)) && a->game_state != 1) {
            a->game_state = 1;
            game_reset(a);
        } else if ((pressed & PAD_B) && a->game_state != 1) {
            ui_back(a);
        }
        return true;
    }
    if (ev->kind == PI_KEY && a->page == P_GAME) {
        static const uint8_t k_arrow[4] = {KU_LEFT, KU_RIGHT, KU_UP, KU_DOWN};
        for (int i = 0; i < 4; i++) {
            if (ev->key.usage == k_arrow[i]) {
                a->arrows = ev->key.down ? a->arrows | (uint8_t)(1u << i) : a->arrows & (uint8_t)~(1u << i);
                return true;
            }
        }
        if (ev->key.usage == KU_SPACE || ev->key.usage == KU_ENTER) {
            if (ev->key.down && a->game_state != 1) {
                a->game_state = 1;
                game_reset(a);
            }
            return true;
        }
        return false;
    }
    if (ev->kind == PI_MOUSE && a->page == P_PAINT) {
        if (ev->mouse.wheel) {
            int s = a->pen_size + ev->mouse.wheel * 2;
            a->pen_size = (uint8_t)(s < 2 ? 2 : s > 40 ? 40 : s);
            ui_inval(a, INK_STRIP);
        }
        bool right = (ev->mouse.buttons & 2) != 0;
        if (right && a->cur_y >= PAINT_Y) {
            int sx = a->erasing ? a->erase_x : a->cur_x;
            int sy = a->erasing ? a->erase_y : a->cur_y;
            stroke(a, sx, sy, a->cur_x, a->cur_y, a->pen_size * 1.5f, C_BLACK);
            a->erasing = true;
        } else {
            a->erasing = false;
        }
        a->erase_x = a->cur_x;
        a->erase_y = a->cur_y;
        return true;
    }
    return false;
}

bool ui_play_click(app_ui_t *a, uint16_t act)
{
    switch (a->page) {
    case P_PAINT:
        if (act == A_BTN0) {
            if (a->canvas && a->pf.drawing_save && a->pf.drawing_save(a->pf.ctx, a->canvas, PAINT_W, PAINT_H, PAINT_W)) {
                ui_toast(a, S(a, PS_PA_SAVED));
            } else {
                ui_toast(a, S(a, a->snap.nand_ok ? PS_COMMON_NAND_FULL : PS_COMMON_NAND_MISSING));
            }
        } else if (act == A_BTN1) {
            canvas_clear(a);
        } else if (act >= A_BTN0 + 2 && act < A_BTN0 + 2 + N_INKS) {
            a->ink = (uint8_t)(act - A_BTN0 - 2);
            ui_inval(a, INK_STRIP);
        }
        return true;
    case P_PADTEST:
        if (act == A_BTN0 && a->pf.rumble) {
            const app_dev_t *d = ui_first(a, PK_GAMEPAD);
            if (d) {
                a->pf.rumble(a->pf.ctx, d->addr, 255, 500);
            }
            a->pf.rumble(a->pf.ctx, 0, 255, 300);
        }
        return true;
    default:
        return false;
    }
}

void ui_play_tick(app_ui_t *a)
{
    if (a->page == P_PAINT) {
        bool hint = a->now - a->page_ms < PAINT_HINT_MS;
        if (hint != a->paint_hint) {
            a->paint_hint = hint;
            ui_inval(a, prect(20, PG_H - 44, 440, 32));
        }
    }
    if (a->page != P_GAME || a->sheet != SH_NONE) {
        a->frame_ms = a->now;
        return;
    }
    uint32_t dt = a->now - a->frame_ms;
    a->frame_ms = a->now;
    dt = dt > 50 ? 50 : dt;
    if (a->game_state == 1) {
        game_step(a, (float)dt);
        a->star_ms += dt;
        ui_inval(a, prect(0, 0, PG_W, PG_H));
    } else if (a->hit_ms && a->now - a->hit_ms < 700) {
        ui_inval(a, prect(0, FIELD_Y, PG_W, FIELD_H));
    }
}

void ui_play_enter(app_ui_t *a, page_t p)
{
    if (p == P_PAINT && !a->canvas) {
        a->canvas = malloc(PAINT_W * PAINT_H * sizeof(uint16_t));
        canvas_clear(a);
    }
    if (p == P_GAME) {
        a->game_state = 0;
        a->arrows = 0;
        a->frame_ms = a->now;
        memset(&a->pad, 0, sizeof(a->pad));
        game_reset(a);
    }
    if (p == P_PADTEST) {
        a->pad_seen = false;
        memset(&a->pad, 0, sizeof(a->pad));
    }
}

void ui_play_leave(app_ui_t *a, page_t p)
{
    if (p == P_PAINT) {
        a->pen_down = false;
        a->erasing = false;
    }
    if (p == P_GAME) {
        a->game_state = 0;
    }
}
