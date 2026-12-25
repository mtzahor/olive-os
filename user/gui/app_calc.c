#include "gui.h"
#include "../olive.h"

static char g_disp[32] = "0";
static char g_expr[48] = "";
static double g_acc = 0.0;
static char g_op = 0;
static bool g_reset_next = true;
static i32  g_hover_btn = -1;

static const char *g_labels[20] = {
    "C", "BS", "%", "/",
    "7", "8",  "9", "*",
    "4", "5",  "6", "-",
    "1", "2",  "3", "+",
    "0", ".",  "+/-", "=",
};

static double parse_disp(void) {
    double val = 0.0, frac = 0.0, div = 10.0;
    bool neg = false, in_frac = false;
    const char *p = g_disp;
    if (*p == '-') { neg = true; p++; }
    while (*p) {
        if (*p == '.') in_frac = true;
        else if (*p >= '0' && *p <= '9') {
            if (!in_frac) val = val * 10.0 + (double)(*p - '0');
            else { frac += (double)(*p - '0') / div; div *= 10.0; }
        }
        p++;
    }
    double r = val + frac;
    return neg ? -r : r;
}

static void fmt_double(double v, char *out, usize cap) {
    if (v != v) { g_strcpy_lim(out, "Error", cap); return; }
    bool neg = v < 0.0;
    if (neg) v = -v;
    if (v > 1e12) { g_strcpy_lim(out, "Overflow", cap); return; }
    u64 ip = (u64)(v + 1e-9);
    double rem = v - (double)ip;
    usize p = 0;
    if (neg && (ip > 0 || rem > 1e-7)) out[p++] = '-';
    p += g_fmt_u64(out + p, cap - p, ip);
    if (rem > 1e-7 && p + 2 < cap) {
        out[p++] = '.';
        char dec[8];
        int dn = 0;
        for (int i = 0; i < 6; i++) {
            rem *= 10.0;
            int d = (int)(rem + 1e-9);
            if (d > 9) d = 9;
            dec[dn++] = (char)('0' + d);
            rem -= (double)d;
            if (rem < 0.0) rem = 0.0;
        }
        while (dn > 0 && dec[dn - 1] == '0') dn--;
        for (int i = 0; i < dn && p + 1 < cap; i++) out[p++] = dec[i];
    }
    out[p] = 0;
}

static double apply_op(double a, double b, char op) {
    switch (op) {
    case '+': return a + b;
    case '-': return a - b;
    case '*': return a * b;
    case '/': return (b == 0.0) ? (0.0 / 0.0) : (a / b);
    default:  return b;
    }
}

static void press_key(int idx) {
    const char *lbl = g_labels[idx];
    if (u_strcmp(lbl, "C") == 0) {
        g_strcpy_lim(g_disp, "0", sizeof(g_disp));
        g_expr[0] = 0;
        g_acc = 0.0;
        g_op = 0;
        g_reset_next = true;
        return;
    }
    if (u_strcmp(lbl, "BS") == 0) {
        usize n = u_strlen(g_disp);
        if (n <= 1 || g_reset_next) { g_strcpy_lim(g_disp, "0", sizeof(g_disp)); g_reset_next = true; }
        else g_disp[n - 1] = 0;
        return;
    }
    if (lbl[0] == '%' && lbl[1] == 0) {
        double v = parse_disp() / 100.0;
        fmt_double(v, g_disp, sizeof(g_disp));
        return;
    }
    if (idx == 18) {
        if (g_disp[0] == '-') {
            for (usize i = 0; g_disp[i]; i++) g_disp[i] = g_disp[i + 1];
        } else if (u_strcmp(g_disp, "0") != 0 && u_strlen(g_disp) + 2 < sizeof(g_disp)) {
            for (usize i = u_strlen(g_disp) + 1; i > 0; i--) g_disp[i] = g_disp[i - 1];
            g_disp[0] = '-';
        }
        return;
    }
    if ((lbl[0] >= '0' && lbl[0] <= '9') || lbl[0] == '.') {
        if (g_reset_next || u_strcmp(g_disp, "0") == 0 || u_strcmp(g_disp, "Error") == 0) {
            if (lbl[0] == '.') g_strcpy_lim(g_disp, "0.", sizeof(g_disp));
            else { g_disp[0] = lbl[0]; g_disp[1] = 0; }
            g_reset_next = false;
        } else if (u_strlen(g_disp) < 14) {
            if (lbl[0] == '.') {
                for (usize i = 0; g_disp[i]; i++) if (g_disp[i] == '.') return;
            }
            usize n = u_strlen(g_disp);
            g_disp[n] = lbl[0];
            g_disp[n + 1] = 0;
        }
        return;
    }
    if (lbl[0] == '+' || lbl[0] == '-' || lbl[0] == '*' || lbl[0] == '/') {
        double cur = parse_disp();
        if (g_op != 0 && !g_reset_next) {
            g_acc = apply_op(g_acc, cur, g_op);
            fmt_double(g_acc, g_disp, sizeof(g_disp));
        } else {
            g_acc = cur;
        }
        g_op = lbl[0];
        usize p = 0;
        g_append(g_expr, &p, sizeof(g_expr), g_disp);
        char op_s[4] = { ' ', g_op, ' ', 0 };
        g_append(g_expr, &p, sizeof(g_expr), op_s);
        g_reset_next = true;
        return;
    }
    if (lbl[0] == '=') {
        if (g_op != 0) {
            double cur = parse_disp();
            double res = apply_op(g_acc, cur, g_op);
            usize p = u_strlen(g_expr);
            g_append(g_expr, &p, sizeof(g_expr), g_disp);
            g_append(g_expr, &p, sizeof(g_expr), " =");
            fmt_double(res, g_disp, sizeof(g_disp));
            g_acc = res;
            g_op = 0;
            g_reset_next = true;
        }
    }
}

void app_calc_init(void) {
    g_strcpy_lim(g_disp, "0", sizeof(g_disp));
    g_expr[0] = 0;
    g_acc = 0.0;
    g_op = 0;
    g_reset_next = true;
}

static void calc_draw(Window *win, i32 cx, i32 cy, i32 cw, i32 ch) {
    (void)win;
    gfx_fill_rect(cx, cy, cw, ch, g_th->win_bg);

    /* Open transparent display area */
    Rect disp = { cx + 14, cy + 12, cw - 28, 86 };
    i32 ew = gfx_text_w(&g_font_ui12, g_expr);
    gfx_draw_text(&g_font_ui12, disp.x + disp.w - ew - 10, disp.y + 16, g_expr, g_th->text_muted);

    i32 dw = gfx_text_w(&g_font_ui28, g_disp);
    gfx_draw_text(&g_font_ui28, disp.x + disp.w - dw - 10, disp.y + 42, g_disp, g_th->text_primary);
    gfx_hline(disp.x + 4, disp.y + disp.h - 2, disp.w - 8, ARGB(22, 255, 255, 255));

    /* 4x5 pill-shaped tactile key grid */
    i32 gx = cx + 14, gy = cy + 112;
    i32 gap = 8;
    i32 bw = (cw - 28 - gap * 3) / 4;
    i32 bh = (ch - 126 - gap * 4) / 5;
    if (bh < 36) bh = 36;
    i32 kr = (bh < bw ? bh : bw) / 2 - 2;
    if (kr < 8) kr = 8;

    for (int i = 0; i < 20; i++) {
        int col = i % 4, row = i / 4;
        Rect br = { gx + col * (bw + gap), gy + row * (bh + gap), bw, bh };
        bool is_eq = (i == 19);
        bool is_op = (col == 3 && !is_eq);
        bool is_fn = (row == 0 && col < 3);
        bool hov = (g_hover_btn == i);

        u32 bg = g_th->card_bg_alt;
        u32 fg = g_th->text_primary;
        if (is_eq) {
            bg = hov ? g_th->accent_hover : g_th->accent;
            fg = g_th->accent_text;
        } else if (is_op) {
            bg = hov ? ARGB(80, (g_th->accent >> 16) & 0xFF, (g_th->accent >> 8) & 0xFF, g_th->accent & 0xFF)
                     : g_th->accent_soft;
            fg = g_th->accent;
        } else if (is_fn) {
            bg = hov ? ARGB(52, 255, 255, 255) : g_th->card_bg;
            fg = g_th->text_secondary;
        } else if (hov) {
            bg = ARGB(60, 255, 255, 255);
        }

        gfx_fill_rrect(br.x, br.y, br.w, br.h, kr, bg);
        if (is_eq) {
            gfx_fill_rrect_vgrad(br.x + 1, br.y + 1, br.w - 2, br.h / 2, kr > 1 ? kr - 1 : 0,
                                 ARGB(55, 255, 255, 255), ARGB(0, 255, 255, 255));
        }
        gfx_stroke_rrect(br.x, br.y, br.w, br.h, kr,
                         is_eq ? ARGB(80, 255, 255, 255) : ARGB(26, 255, 255, 255));
        const char *lbl = (i == 18) ? "+/-" : g_labels[i];
        gfx_draw_text_center(is_fn || i == 18 ? &g_font_ui14 : &g_font_ui17, br, lbl, fg);
    }
}

static int calc_hit(Window *win, i32 lx, i32 ly) {
    i32 cw = win->rect.w - 2;
    i32 ch = win->rect.h - 35;
    i32 gx = 14, gy = 112, gap = 8;
    i32 bw = (cw - 28 - gap * 3) / 4;
    i32 bh = (ch - 126 - gap * 4) / 5;
    if (bh < 36) bh = 36;
    for (int i = 0; i < 20; i++) {
        int col = i % 4, row = i / 4;
        Rect br = { gx + col * (bw + gap), gy + row * (bh + gap), bw, bh };
        if (pt_in_rect(lx, ly, br)) return i;
    }
    return -1;
}

static void calc_on_mouse(Window *win, i32 lx, i32 ly, i32 dx, i32 dy,
                          u32 buttons, u32 evt_type, u32 btn_code, bool pressed) {
    (void)dx; (void)dy; (void)buttons; (void)btn_code;
    int hit = calc_hit(win, lx, ly);
    if (evt_type == OLIVE_EVT_MOUSE_MOVE) {
        g_hover_btn = hit;
        return;
    }
    if (evt_type == OLIVE_EVT_MOUSE_BTN && pressed && hit >= 0) {
        press_key(hit);
    }
}

static void calc_on_key(Window *win, u32 key, u32 mods) {
    (void)win; (void)mods;
    if (key == OLIVE_KEY_ENTER || key == '=') press_key(19);
    else if (key == OLIVE_KEY_BS || key == 127) press_key(1);
    else if (key == OLIVE_KEY_ESC || key == 'c' || key == 'C') press_key(0);
    else if (key == '+') press_key(15);
    else if (key == '-') press_key(11);
    else if (key == '*') press_key(7);
    else if (key == '/') press_key(3);
    else if (key == '%') press_key(2);
    else if (key == '.') press_key(17);
    else if (key >= '0' && key <= '9') {
        for (int i = 0; i < 20; i++) {
            if (g_labels[i][0] == (char)key && g_labels[i][1] == 0) { press_key(i); break; }
        }
    }
}

static const AppVTable g_calc_vt = {
    .draw = calc_draw,
    .on_key = calc_on_key,
    .on_mouse = calc_on_mouse,
    .on_scroll = NULL,
    .on_tick = NULL,
};

const AppVTable *app_calc_vtable(void) { return &g_calc_vt; }
