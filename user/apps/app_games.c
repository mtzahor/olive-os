#include "app_sdk.h"

/* ================= 2048 ================= */

static int g_2048[4][4];
static u32 g_2048_score = 0;
static u32 g_2048_best = 0;
static bool g_2048_over = false;

static void g2048_spawn(void) {
    int empty[16][2], n = 0;
    for (int r = 0; r < 4; r++)
        for (int c = 0; c < 4; c++)
            if (g_2048[r][c] == 0) { empty[n][0] = r; empty[n][1] = c; n++; }
    if (n == 0) return;
    int pick = (int)(a_rand() % (u32)n);
    g_2048[empty[pick][0]][empty[pick][1]] = ((a_rand() % 10) == 0) ? 4 : 2;
}

static void g2048_reset(void) {
    a_memset(g_2048, 0, sizeof(g_2048));
    g_2048_score = 0;
    g_2048_over = false;
    /* Seed two attractive starting tiles + a third for visual polish */
    g_2048[0][0] = 2;
    g_2048[1][2] = 4;
    g_2048[2][1] = 8;
    g2048_spawn();
}

static bool slide_line(int line[4]) {
    int orig[4];
    for (int i = 0; i < 4; i++) orig[i] = line[i];
    int out[4] = { 0, 0, 0, 0 }, p = 0;
    for (int i = 0; i < 4; i++) if (line[i]) out[p++] = line[i];
    for (int i = 0; i < 3; i++) {
        if (out[i] && out[i] == out[i + 1]) {
            out[i] *= 2;
            g_2048_score += (u32)out[i];
            if (g_2048_score > g_2048_best) g_2048_best = g_2048_score;
            for (int j = i + 1; j < 3; j++) out[j] = out[j + 1];
            out[3] = 0;
        }
    }
    bool moved = false;
    for (int i = 0; i < 4; i++) {
        if (out[i] != orig[i]) moved = true;
        line[i] = out[i];
    }
    return moved;
}

static void g2048_move(int dir) {
    if (g_2048_over) return;
    bool moved = false;
    int line[4];
    for (int i = 0; i < 4; i++) {
        if (dir == 0) { /* left */
            for (int c = 0; c < 4; c++) line[c] = g_2048[i][c];
            if (slide_line(line)) moved = true;
            for (int c = 0; c < 4; c++) g_2048[i][c] = line[c];
        } else if (dir == 1) { /* right */
            for (int c = 0; c < 4; c++) line[c] = g_2048[i][3 - c];
            if (slide_line(line)) moved = true;
            for (int c = 0; c < 4; c++) g_2048[i][3 - c] = line[c];
        } else if (dir == 2) { /* up */
            for (int r = 0; r < 4; r++) line[r] = g_2048[r][i];
            if (slide_line(line)) moved = true;
            for (int r = 0; r < 4; r++) g_2048[r][i] = line[r];
        } else { /* down */
            for (int r = 0; r < 4; r++) line[r] = g_2048[3 - r][i];
            if (slide_line(line)) moved = true;
            for (int r = 0; r < 4; r++) g_2048[3 - r][i] = line[r];
        }
    }
    if (moved) {
        g2048_spawn();
        bool any = false;
        for (int r = 0; r < 4; r++)
            for (int c = 0; c < 4; c++) {
                if (g_2048[r][c] == 0) any = true;
                if (c < 3 && g_2048[r][c] == g_2048[r][c + 1]) any = true;
                if (r < 3 && g_2048[r][c] == g_2048[r + 1][c]) any = true;
            }
        if (!any) g_2048_over = true;
    }
}

static u32 tile_bg(int v) {
    switch (v) {
    case 0:    return g_th->term_bg;
    case 2:    return RGB(238, 228, 218);
    case 4:    return RGB(237, 224, 200);
    case 8:    return RGB(242, 177, 121);
    case 16:   return RGB(245, 149, 99);
    case 32:   return RGB(246, 124, 95);
    case 64:   return RGB(246, 94, 59);
    case 128:  return RGB(237, 207, 114);
    case 256:  return RGB(237, 204, 97);
    case 512:  return RGB(168, 212, 96);
    case 1024: return RGB(114, 192, 238);
    default:   return RGB(96, 182, 255);
    }
}

static void g2048_draw(i32 w, i32 h) {
    /* Header */
    agfx_draw_text(&g_font_ui28, 18, 14, "2048", g_th->accent);
    char sb[24], bb[24];
    a_fmt_u64(sb, sizeof(sb), g_2048_score);
    a_fmt_u64(bb, sizeof(bb), g_2048_best);

    aui_card(w - 178, 12, 74, 42);
    agfx_draw_text_center(&g_font_ui12, (ARect){ w - 178, 14, 74, 16 }, "SCORE", g_th->text_muted);
    agfx_draw_text_center(&g_font_ui14, (ARect){ w - 178, 30, 74, 22 }, sb, g_th->text_primary);

    aui_card(w - 94, 12, 74, 42);
    agfx_draw_text_center(&g_font_ui12, (ARect){ w - 94, 14, 74, 16 }, "BEST", g_th->text_muted);
    agfx_draw_text_center(&g_font_ui14, (ARect){ w - 94, 30, 74, 22 }, bb, g_th->accent);

    /* Board */
    i32 bsz = w - 36;
    if (bsz > h - 122) bsz = h - 122;
    i32 bx = (w - bsz) / 2, by = 68;
    agfx_fill_rrect(bx, by, bsz, bsz, 12, g_th->card_bg_alt);
    agfx_stroke_rrect(bx, by, bsz, bsz, 12, g_th->border_subtle);

    i32 gap = 8;
    i32 csz = (bsz - gap * 5) / 4;
    for (int r = 0; r < 4; r++) {
        for (int c = 0; c < 4; c++) {
            int v = g_2048[r][c];
            ARect tr = { bx + gap + c * (csz + gap), by + gap + r * (csz + gap), csz, csz };
            agfx_fill_rrect(tr.x, tr.y, tr.w, tr.h, 8, tile_bg(v));
            if (v > 0) {
                char vs[12];
                a_fmt_u64(vs, sizeof(vs), (u64)v);
                u32 fg = (v <= 4) ? RGB(54, 48, 42) : RGB(252, 252, 248);
                agfx_draw_text_center(v >= 1000 ? &g_font_ui15b : &g_font_ui28, tr, vs, fg);
            }
        }
    }

    aui_button((ARect){ bx, h - 44, 108, 30 }, "New Game", true, false);
    agfx_draw_text(&g_font_ui12, bx + 118, h - 35, g_2048_over ? "Game Over!" : "Arrows / WASD", g_2048_over ? g_th->danger : g_th->text_muted);
}

static void g2048_key(u32 key, u32 mods) {
    (void)mods;
    if (key == OLIVE_KEY_LEFT || key == 'a' || key == 'A') g2048_move(0);
    else if (key == OLIVE_KEY_RIGHT || key == 'd' || key == 'D') g2048_move(1);
    else if (key == OLIVE_KEY_UP || key == 'w' || key == 'W') g2048_move(2);
    else if (key == OLIVE_KEY_DOWN || key == 's' || key == 'S') g2048_move(3);
    else if (key == 'r' || key == 'R') g2048_reset();
}

static void g2048_mouse(i32 x, i32 y, i32 dx, i32 dy, u32 buttons, u32 evt_type, u32 btn_code, bool pressed) {
    (void)dx; (void)dy; (void)buttons; (void)btn_code;
    if (evt_type != OLIVE_EVT_MOUSE_BTN || !pressed) return;
    i32 bsz = g_w - 36; if (bsz > g_h - 122) bsz = g_h - 122;
    i32 bx = (g_w - bsz) / 2;
    if (apt_in(x, y, (ARect){ bx, g_h - 44, 108, 30 })) g2048_reset();
}

static const AppCallbacks g_2048_cb = {
    .init = g2048_reset,
    .draw = g2048_draw,
    .on_key = g2048_key,
    .on_mouse = g2048_mouse,
};
const AppCallbacks *app_2048_cb(void) { return &g_2048_cb; }

/* ================= MINESWEEPER ================= */

#define MS_N 10
#define MS_MINES 14

static u8   g_ms_mine[MS_N][MS_N];
static u8   g_ms_state[MS_N][MS_N]; /* 0=hidden, 1=open, 2=flagged */
static u8   g_ms_adj[MS_N][MS_N];
static bool g_ms_started = false;
static bool g_ms_lost = false;
static bool g_ms_won = false;
static bool g_ms_flag_mode = false;
static u64  g_ms_start_ns = 0;
static u32  g_ms_elapsed_s = 0;

static void ms_reset(void) {
    a_memset(g_ms_mine, 0, sizeof(g_ms_mine));
    a_memset(g_ms_state, 0, sizeof(g_ms_state));
    a_memset(g_ms_adj, 0, sizeof(g_ms_adj));
    g_ms_started = false;
    g_ms_lost = false;
    g_ms_won = false;
    g_ms_elapsed_s = 0;
    app_set_tick(1000);
}

static void ms_place_mines(int sr, int sc) {
    int placed = 0;
    while (placed < MS_MINES) {
        int r = (int)(a_rand() % MS_N);
        int c = (int)(a_rand() % MS_N);
        if (g_ms_mine[r][c]) continue;
        if (r >= sr - 1 && r <= sr + 1 && c >= sc - 1 && c <= sc + 1) continue;
        g_ms_mine[r][c] = 1;
        placed++;
    }
    for (int r = 0; r < MS_N; r++) {
        for (int c = 0; c < MS_N; c++) {
            u8 cnt = 0;
            for (int dr = -1; dr <= 1; dr++)
                for (int dc = -1; dc <= 1; dc++) {
                    int nr = r + dr, nc = c + dc;
                    if (nr >= 0 && nr < MS_N && nc >= 0 && nc < MS_N && g_ms_mine[nr][nc]) cnt++;
                }
            g_ms_adj[r][c] = cnt;
        }
    }
    g_ms_started = true;
    g_ms_start_ns = sys_get_time_ns();
}

static void ms_reveal(int r, int c) {
    if (r < 0 || r >= MS_N || c < 0 || c >= MS_N) return;
    if (g_ms_state[r][c] != 0) return;
    g_ms_state[r][c] = 1;
    if (g_ms_mine[r][c]) {
        g_ms_lost = true;
        return;
    }
    if (g_ms_adj[r][c] == 0) {
        for (int dr = -1; dr <= 1; dr++)
            for (int dc = -1; dc <= 1; dc++)
                if (dr || dc) ms_reveal(r + dr, c + dc);
    }
    /* Check win */
    int hidden_safe = 0;
    for (int rr = 0; rr < MS_N; rr++)
        for (int cc = 0; cc < MS_N; cc++)
            if (!g_ms_mine[rr][cc] && g_ms_state[rr][cc] != 1) hidden_safe++;
    if (hidden_safe == 0) g_ms_won = true;
}

static void ms_tick(u64 now_ns) {
    if (g_ms_started && !g_ms_lost && !g_ms_won) {
        g_ms_elapsed_s = (u32)((now_ns - g_ms_start_ns) / 1000000000ULL);
        app_request_redraw();
    }
}

static void ms_draw(i32 w, i32 h) {
    int flags = 0;
    for (int r = 0; r < MS_N; r++)
        for (int c = 0; c < MS_N; c++)
            if (g_ms_state[r][c] == 2) flags++;

    char top[48];
    usize tp = 0;
    a_append(top, &tp, sizeof(top), "Mines: ");
    tp += a_fmt_i64(top + tp, sizeof(top) - tp, (i64)MS_MINES - flags);
    a_append(top, &tp, sizeof(top), "   Time: ");
    tp += a_fmt_u64(top + tp, sizeof(top) - tp, g_ms_elapsed_s);
    a_append(top, &tp, sizeof(top), "s");
    agfx_draw_text(&g_font_ui14, 18, 18, top, g_th->text_primary);

    aui_button((ARect){ w - 156, 12, 68, 28 }, g_ms_flag_mode ? "Flag ON" : "Flag", g_ms_flag_mode, false);
    aui_button((ARect){ w - 82, 12, 64, 28 }, "New", true, false);

    i32 bsz = w - 36;
    if (bsz > h - 88) bsz = h - 88;
    i32 csz = bsz / MS_N;
    i32 ox = (w - csz * MS_N) / 2;
    i32 oy = 52;

    static const u32 num_cols[9] = {
        0, RGB(88, 168, 250), RGB(118, 208, 112), RGB(242, 98, 92), RGB(164, 126, 240),
        RGB(242, 164, 72), RGB(76, 204, 198), RGB(230, 230, 230), RGB(150, 150, 150),
    };
    for (int r = 0; r < MS_N; r++) {
        for (int c = 0; c < MS_N; c++) {
            ARect cr = { ox + c * csz + 1, oy + r * csz + 1, csz - 2, csz - 2 };
            u8 st = g_ms_state[r][c];
            if (st == 0) {
                agfx_fill_rrect(cr.x, cr.y, cr.w, cr.h, 4, g_th->card_bg_alt);
                agfx_stroke_rrect(cr.x, cr.y, cr.w, cr.h, 4, g_th->border_subtle);
                if (g_ms_lost && g_ms_mine[r][c]) agfx_fill_circle(cr.x + cr.w / 2, cr.y + cr.h / 2, cr.w / 4, g_th->danger);
            } else if (st == 2) {
                agfx_fill_rrect(cr.x, cr.y, cr.w, cr.h, 4, g_th->accent_soft);
                agfx_draw_text_center(&g_font_ui14, cr, "F", g_th->warn);
            } else {
                agfx_fill_rrect(cr.x, cr.y, cr.w, cr.h, 4, g_th->term_bg);
                if (g_ms_mine[r][c]) {
                    agfx_fill_circle(cr.x + cr.w / 2, cr.y + cr.h / 2, cr.w / 3, g_th->danger);
                } else if (g_ms_adj[r][c] > 0) {
                    char ns[4];
                    ns[0] = (char)('0' + g_ms_adj[r][c]);
                    ns[1] = 0;
                    agfx_draw_text_center(&g_font_ui15b, cr, ns, num_cols[g_ms_adj[r][c]]);
                }
            }
        }
    }

    if (g_ms_lost || g_ms_won) {
        agfx_draw_text_center(&g_font_ui14, (ARect){ 0, h - 30, w, 24 },
                              g_ms_won ? "You Cleared the Field!" : "Boom! Hit New to retry",
                              g_ms_won ? g_th->ok : g_th->danger);
    }
}

static void ms_mouse(i32 x, i32 y, i32 dx, i32 dy, u32 buttons, u32 evt_type, u32 btn_code, bool pressed) {
    (void)dx; (void)dy; (void)buttons;
    if (evt_type != OLIVE_EVT_MOUSE_BTN || !pressed) return;
    if (apt_in(x, y, (ARect){ g_w - 156, 12, 68, 28 })) { g_ms_flag_mode = !g_ms_flag_mode; return; }
    if (apt_in(x, y, (ARect){ g_w - 82, 12, 64, 28 })) { ms_reset(); return; }
    if (g_ms_lost || g_ms_won) return;

    i32 bsz = g_w - 36; if (bsz > g_h - 88) bsz = g_h - 88;
    i32 csz = bsz / MS_N;
    i32 ox = (g_w - csz * MS_N) / 2, oy = 52;
    i32 c = (x - ox) / csz, r = (y - oy) / csz;
    if (x < ox || y < oy || c < 0 || c >= MS_N || r < 0 || r >= MS_N) return;

    bool do_flag = (btn_code == OLIVE_BTN_RIGHT) || g_ms_flag_mode;
    if (do_flag) {
        if (g_ms_state[r][c] == 0) g_ms_state[r][c] = 2;
        else if (g_ms_state[r][c] == 2) g_ms_state[r][c] = 0;
    } else {
        if (!g_ms_started) ms_place_mines(r, c);
        if (g_ms_state[r][c] == 0) ms_reveal(r, c);
    }
}

static const AppCallbacks g_mines_cb = {
    .init = ms_reset,
    .draw = ms_draw,
    .on_mouse = ms_mouse,
    .on_tick = ms_tick,
};
const AppCallbacks *app_mines_cb(void) { return &g_mines_cb; }

/* ================= SNAKE ================= */

#define SN_W 22
#define SN_H 16

static i32 g_sn_x[SN_W * SN_H];
static i32 g_sn_y[SN_W * SN_H];
static int g_sn_len = 4;
static int g_sn_dir = 0; /* 0=R, 1=D, 2=L, 3=U */
static int g_sn_next_dir = 0;
static i32 g_food_x = 14, g_food_y = 8;
static u32 g_sn_score = 0, g_sn_best = 0;
static bool g_sn_paused = false;
static bool g_sn_dead = false;

static void sn_spawn_food(void) {
    for (int tries = 0; tries < 200; tries++) {
        i32 fx = (i32)(a_rand() % SN_W);
        i32 fy = (i32)(a_rand() % SN_H);
        bool hit = false;
        for (int i = 0; i < g_sn_len; i++) if (g_sn_x[i] == fx && g_sn_y[i] == fy) { hit = true; break; }
        if (!hit) { g_food_x = fx; g_food_y = fy; return; }
    }
}

static void sn_reset(void) {
    g_sn_len = 4;
    for (int i = 0; i < g_sn_len; i++) { g_sn_x[i] = 4 - i; g_sn_y[i] = 8; }
    g_sn_dir = g_sn_next_dir = 0;
    g_sn_score = 0;
    g_sn_paused = false;
    g_sn_dead = false;
    sn_spawn_food();
    app_set_tick(160);
}

static void sn_tick(u64 now_ns) {
    (void)now_ns;
    if (g_sn_paused || g_sn_dead) return;
    g_sn_dir = g_sn_next_dir;
    i32 nx = g_sn_x[0] + (g_sn_dir == 0 ? 1 : (g_sn_dir == 2 ? -1 : 0));
    i32 ny = g_sn_y[0] + (g_sn_dir == 1 ? 1 : (g_sn_dir == 3 ? -1 : 0));
    if (nx < 0 || nx >= SN_W || ny < 0 || ny >= SN_H) { g_sn_dead = true; app_request_redraw(); return; }
    for (int i = 0; i < g_sn_len; i++) {
        if (g_sn_x[i] == nx && g_sn_y[i] == ny) { g_sn_dead = true; app_request_redraw(); return; }
    }
    bool eat = (nx == g_food_x && ny == g_food_y);
    if (eat && g_sn_len < SN_W * SN_H - 1) {
        g_sn_len++;
        g_sn_score += 10;
        if (g_sn_score > g_sn_best) g_sn_best = g_sn_score;
    }
    for (int i = g_sn_len - 1; i > 0; i--) { g_sn_x[i] = g_sn_x[i - 1]; g_sn_y[i] = g_sn_y[i - 1]; }
    g_sn_x[0] = nx; g_sn_y[0] = ny;
    if (eat) sn_spawn_food();
    app_request_redraw();
}

static void sn_draw(i32 w, i32 h) {
    char top[64];
    usize tp = 0;
    a_append(top, &tp, sizeof(top), "Score: ");
    tp += a_fmt_u64(top + tp, sizeof(top) - tp, g_sn_score);
    a_append(top, &tp, sizeof(top), "   Best: ");
    tp += a_fmt_u64(top + tp, sizeof(top) - tp, g_sn_best);
    agfx_draw_text(&g_font_ui14, 18, 16, top, g_th->text_primary);
    aui_button((ARect){ w - 154, 10, 66, 28 }, g_sn_paused ? "Resume" : "Pause", false, false);
    aui_button((ARect){ w - 80, 10, 62, 28 }, "Reset", true, false);

    i32 cw = (w - 32) / SN_W;
    i32 ch = (h - 86) / SN_H;
    i32 cs = cw < ch ? cw : ch;
    if (cs < 8) cs = 8;
    i32 ox = (w - cs * SN_W) / 2;
    i32 oy = 50;

    agfx_fill_rrect(ox - 2, oy - 2, cs * SN_W + 4, cs * SN_H + 4, 8, g_th->term_bg);
    agfx_stroke_rrect(ox - 2, oy - 2, cs * SN_W + 4, cs * SN_H + 4, 8, g_th->border_subtle);

    /* Food */
    agfx_fill_circle(ox + g_food_x * cs + cs / 2, oy + g_food_y * cs + cs / 2, cs / 2 - 2, g_th->danger);
    /* Serpent */
    for (int i = g_sn_len - 1; i >= 0; i--) {
        u32 col = (i == 0) ? g_th->accent_hover : g_th->accent;
        agfx_fill_rrect(ox + g_sn_x[i] * cs + 1, oy + g_sn_y[i] * cs + 1, cs - 2, cs - 2, 4, col);
    }

    agfx_draw_text_center(&g_font_ui12, (ARect){ 0, h - 28, w, 20 },
                          g_sn_dead ? "Game Over! Press R or Reset" : "Arrows / WASD  -  Space Pause",
                          g_sn_dead ? g_th->danger : g_th->text_muted);
}

static void sn_key(u32 key, u32 mods) {
    (void)mods;
    if ((key == OLIVE_KEY_RIGHT || key == 'd' || key == 'D') && g_sn_dir != 2) g_sn_next_dir = 0;
    else if ((key == OLIVE_KEY_DOWN || key == 's' || key == 'S') && g_sn_dir != 3) g_sn_next_dir = 1;
    else if ((key == OLIVE_KEY_LEFT || key == 'a' || key == 'A') && g_sn_dir != 0) g_sn_next_dir = 2;
    else if ((key == OLIVE_KEY_UP || key == 'w' || key == 'W') && g_sn_dir != 1) g_sn_next_dir = 3;
    else if (key == ' ') g_sn_paused = !g_sn_paused;
    else if (key == 'r' || key == 'R') sn_reset();
}

static void sn_mouse(i32 x, i32 y, i32 dx, i32 dy, u32 buttons, u32 evt_type, u32 btn_code, bool pressed) {
    (void)dx; (void)dy; (void)buttons; (void)btn_code;
    if (evt_type != OLIVE_EVT_MOUSE_BTN || !pressed) return;
    if (apt_in(x, y, (ARect){ g_w - 154, 10, 66, 28 })) g_sn_paused = !g_sn_paused;
    else if (apt_in(x, y, (ARect){ g_w - 80, 10, 62, 28 })) sn_reset();
}

static const AppCallbacks g_snake_cb = {
    .init = sn_reset,
    .draw = sn_draw,
    .on_key = sn_key,
    .on_mouse = sn_mouse,
    .on_tick = sn_tick,
};
const AppCallbacks *app_snake_cb(void) { return &g_snake_cb; }
