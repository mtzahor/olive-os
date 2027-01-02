#include "app_sdk.h"

static double g_acc = 0.0;
static double g_mem = 0.0;
static char   g_disp[32] = "0";
static char   g_expr[48] = "";
static char   g_hist[4][32];
static int    g_hist_cnt = 0;
static char   g_op = 0;
static bool   g_new_entry = true;
static bool   g_err = false;
static int    g_hover_key = -1;

static void calc_init(void) {
    g_acc = 0.0; g_mem = 0.0; g_op = 0; g_new_entry = true; g_err = false; g_hist_cnt = 0;
    a_strcpy(g_disp, "0", sizeof(g_disp));
    g_expr[0] = 0;
    app_set_tick(0);
}

static double parse_disp(void) {
    double val = 0.0, frac = 0.1;
    bool neg = false, in_frac = false;
    for (int i = 0; g_disp[i]; i++) {
        char c = g_disp[i];
        if (c == '-' && i == 0) neg = true;
        else if (c == '.') in_frac = true;
        else if (c >= '0' && c <= '9') {
            int d = c - '0';
            if (!in_frac) val = val * 10.0 + (double)d;
            else { val += (double)d * frac; frac *= 0.1; }
        }
    }
    return neg ? -val : val;
}

static void fmt_double(double v, char *buf, usize cap) {
    if (v != v) { g_err = true; a_strcpy(buf, "Error", cap); return; }
    usize p = 0;
    if (v < 0.0) { a_append(buf, &p, cap, "-"); v = -v; }
    if (v > 1e14) { g_err = true; a_strcpy(buf, "Overflow", cap); return; }
    u64 ip = (u64)v;
    double rem = v - (double)ip;
    u64 fp = (u64)(rem * 1000000.0 + 0.5);
    if (fp >= 1000000ULL) { ip++; fp -= 1000000ULL; }
    p += a_fmt_u64(buf + p, cap - p, ip);
    if (fp > 0) {
        char fb[8];
        for (int i = 5; i >= 0; i--) { fb[i] = (char)('0' + (fp % 10)); fp /= 10; }
        fb[6] = 0;
        int end = 6;
        while (end > 0 && fb[end - 1] == '0') end--;
        if (end > 0) {
            a_append(buf, &p, cap, ".");
            for (int i = 0; i < end && p + 1 < cap; i++) buf[p++] = fb[i];
            buf[p] = 0;
        }
    }
}

static void push_hist(const char *s) {
    for (int i = 3; i > 0; i--) a_strcpy(g_hist[i], g_hist[i - 1], sizeof(g_hist[i]));
    a_strcpy(g_hist[0], s, sizeof(g_hist[0]));
    if (g_hist_cnt < 4) g_hist_cnt++;
}

static void apply_op(double rhs) {
    if (g_op == '+') g_acc += rhs;
    else if (g_op == '-') g_acc -= rhs;
    else if (g_op == '*') g_acc *= rhs;
    else if (g_op == '/') {
        if (rhs == 0.0) { g_err = true; a_strcpy(g_disp, "Div by 0", sizeof(g_disp)); return; }
        g_acc /= rhs;
    } else g_acc = rhs;
    fmt_double(g_acc, g_disp, sizeof(g_disp));
}

static void press_key(const char *lbl) {
    if (u_strcmp(lbl, "AC") == 0) { calc_init(); return; }
    if (g_err) { calc_init(); }
    if (u_strcmp(lbl, "MC") == 0) { g_mem = 0.0; return; }
    if (u_strcmp(lbl, "MR") == 0) { fmt_double(g_mem, g_disp, sizeof(g_disp)); g_new_entry = true; return; }
    if (u_strcmp(lbl, "M+") == 0) { g_mem += parse_disp(); return; }
    if (u_strcmp(lbl, "pi") == 0) { a_strcpy(g_disp, "3.141593", sizeof(g_disp)); g_new_entry = true; return; }
    if (u_strcmp(lbl, "x2") == 0) { double v = parse_disp(); fmt_double(v * v, g_disp, sizeof(g_disp)); g_new_entry = true; return; }
    if (u_strcmp(lbl, "rt") == 0) {
        double v = parse_disp();
        if (v < 0.0) { g_err = true; a_strcpy(g_disp, "Imaginary", sizeof(g_disp)); }
        else fmt_double((double)a_sqrtf((float)v), g_disp, sizeof(g_disp));
        g_new_entry = true;
        return;
    }
    if (u_strcmp(lbl, "1/x") == 0) {
        double v = parse_disp();
        if (v == 0.0) { g_err = true; a_strcpy(g_disp, "Div by 0", sizeof(g_disp)); }
        else fmt_double(1.0 / v, g_disp, sizeof(g_disp));
        g_new_entry = true;
        return;
    }
    if (u_strcmp(lbl, "+/-") == 0) { fmt_double(-parse_disp(), g_disp, sizeof(g_disp)); return; }
    if (u_strcmp(lbl, "%") == 0)   { fmt_double(parse_disp() / 100.0, g_disp, sizeof(g_disp)); g_new_entry = true; return; }
    if (u_strcmp(lbl, "=") == 0) {
        double rhs = parse_disp();
        char hline[32]; usize p = 0;
        a_append(hline, &p, sizeof(hline), g_expr);
        a_append(hline, &p, sizeof(hline), g_disp);
        apply_op(rhs);
        g_op = 0; g_expr[0] = 0; g_new_entry = true;
        if (!g_err) { a_append(hline, &p, sizeof(hline), " = "); a_append(hline, &p, sizeof(hline), g_disp); push_hist(hline); }
        return;
    }
    if (lbl[1] == 0 && (lbl[0] == '+' || lbl[0] == '-' || lbl[0] == '*' || lbl[0] == '/')) {
        double cur = parse_disp();
        if (!g_new_entry && g_op) apply_op(cur); else g_acc = cur;
        g_op = lbl[0]; g_new_entry = true;
        usize p = 0;
        fmt_double(g_acc, g_expr, sizeof(g_expr));
        p = u_strlen(g_expr);
        a_append(g_expr, &p, sizeof(g_expr), " ");
        if (p + 2 < sizeof(g_expr)) { g_expr[p++] = lbl[0]; g_expr[p++] = ' '; g_expr[p] = 0; }
        return;
    }
    if (g_new_entry) {
        if (lbl[0] == '.') a_strcpy(g_disp, "0.", sizeof(g_disp));
        else a_strcpy(g_disp, lbl, sizeof(g_disp));
        g_new_entry = false;
    } else {
        if (lbl[0] == '.') {
            for (usize k = 0; g_disp[k]; k++) if (g_disp[k] == '.') return;
        }
        usize n = u_strlen(g_disp);
        if (n + 1 < 16) {
            if (u_strcmp(g_disp, "0") == 0 && lbl[0] != '.') g_disp[0] = lbl[0];
            else { g_disp[n] = lbl[0]; g_disp[n + 1] = 0; }
        }
    }
}

static const char *g_sci[6] = { "MC", "MR", "M+", "x2", "rt", "pi" };
static const char *g_keys[20] = {
    "AC", "+/-", "%", "/",
    "7", "8", "9", "*",
    "4", "5", "6", "-",
    "1", "2", "3", "+",
    "0", ".", "1/x", "=",
};

static ARect sci_rect(i32 w, int i) {
    i32 gap = 6;
    i32 kw = (w - 28 - 5 * gap) / 6;
    return (ARect){ 14 + i * (kw + gap), 132, kw, 30 };
}

static ARect key_rect(i32 w, i32 h, int idx) {
    i32 gap = 7;
    i32 gy0 = 172;
    i32 kw = (w - 28 - 3 * gap) / 4;
    i32 kh = (h - gy0 - 14 - 4 * gap) / 5;
    int col = idx % 4, row = idx / 4;
    return (ARect){ 14 + col * (kw + gap), gy0 + row * (kh + gap), kw, kh };
}

static void calc_draw(i32 w, i32 h) {
    /* History + Expression + Display */
    aui_card(14, 12, w - 28, 110);
    if (g_hist_cnt > 0) {
        i32 hw = agfx_text_w(&g_font_ui12, g_hist[0]);
        agfx_draw_text(&g_font_ui12, w - 26 - hw, 20, g_hist[0], g_th->text_muted);
    }
    if (g_expr[0]) {
        i32 ew = agfx_text_w(&g_font_ui12, g_expr);
        agfx_draw_text(&g_font_ui12, w - 26 - ew, 42, g_expr, g_th->text_secondary);
    }
    if (g_mem != 0.0) agfx_draw_text(&g_font_ui12, 26, 20, "M", g_th->accent);
    i32 dw = agfx_text_w(&g_font_ui28, g_disp);
    agfx_draw_text(&g_font_ui28, w - 26 - dw, 68, g_disp, g_err ? g_th->danger : g_th->text_primary);

    /* Scientific strip */
    for (int i = 0; i < 6; i++) {
        ARect sr = sci_rect(w, i);
        bool hov = (g_hover_key == 100 + i);
        agfx_fill_rrect(sr.x, sr.y, sr.w, sr.h, 7, hov ? g_th->surface_hover : g_th->pill_bg);
        agfx_draw_text_center(&g_font_ui12, sr, g_sci[i], g_th->text_secondary);
    }

    /* Main keypad */
    for (int i = 0; i < 20; i++) {
        ARect kr = key_rect(w, h, i);
        bool is_op = (i % 4 == 3);
        bool is_fn = (i < 3);
        bool hov = (g_hover_key == i);
        u32 bg = is_op ? (hov ? g_th->accent_hover : g_th->accent)
                       : (is_fn ? (hov ? g_th->surface_hover : g_th->card_bg_alt)
                                : (hov ? g_th->surface_hover : g_th->card_bg));
        u32 fg = is_op ? g_th->accent_text : g_th->text_primary;
        agfx_fill_rrect(kr.x, kr.y, kr.w, kr.h, 10, bg);
        if (!is_op) agfx_stroke_rrect(kr.x, kr.y, kr.w, kr.h, 10, g_th->border_subtle);
        agfx_draw_text_center(&g_font_ui15b, kr, g_keys[i], fg);
    }
}

static void calc_mouse(i32 x, i32 y, i32 dx, i32 dy, u32 buttons, u32 evt_type, u32 btn_code, bool pressed) {
    (void)dx; (void)dy; (void)buttons; (void)btn_code;
    g_hover_key = -1;
    for (int i = 0; i < 6; i++) {
        if (apt_in(x, y, sci_rect(g_w, i))) {
            g_hover_key = 100 + i;
            if (evt_type == OLIVE_EVT_MOUSE_BTN && pressed) press_key(g_sci[i]);
            return;
        }
    }
    for (int i = 0; i < 20; i++) {
        if (apt_in(x, y, key_rect(g_w, g_h, i))) {
            g_hover_key = i;
            if (evt_type == OLIVE_EVT_MOUSE_BTN && pressed) press_key(g_keys[i]);
            return;
        }
    }
}

static void calc_key(u32 key, u32 mods) {
    if (mods & OLIVE_MOD_CTRL) {
        if (key == 'c' || key == 'C') {
            usize dl = u_strlen(g_disp);
            if (dl > 0 && rpc_clip_set(g_disp, dl, "text/plain", 0U) == OLIVE_OK) {
                app_toast("Copied result");
            }
            return;
        }
        if (key == 'v' || key == 'V') {
            char pbuf[64];
            u32 flags = 0U, seq = 0U;
            i64 n = rpc_clip_get(pbuf, sizeof(pbuf), NULL, 0, &flags, &seq);
            if (n > 0) {
                press_key("AC");
                for (i64 i = 0; i < n; i++) {
                    char ch = pbuf[i];
                    if ((ch >= '0' && ch <= '9') || ch == '.') {
                        char s[2] = { ch, 0 };
                        press_key(s);
                    } else if (ch == '-' && i == 0) {
                        press_key("+/-");
                    }
                }
                if (flags & OLIVE_CLIP_FLAG_SENSITIVE) clip_scrub_mem(pbuf, (usize)n);
            }
            return;
        }
    }
    if (key >= '0' && key <= '9') { char s[2] = { (char)key, 0 }; press_key(s); }
    else if (key == '.') press_key(".");
    else if (key == '+') press_key("+");
    else if (key == '-') press_key("-");
    else if (key == '*') press_key("*");
    else if (key == '/') press_key("/");
    else if (key == '\n' || key == '\r' || key == '=') press_key("=");
    else if (key == 'c' || key == 'C' || key == OLIVE_KEY_ESC) press_key("AC");
}

static const AppCallbacks g_cb = {
    .init = calc_init,
    .draw = calc_draw,
    .on_mouse = calc_mouse,
    .on_key = calc_key,
};
const AppCallbacks *app_calc_cb(void) { return &g_cb; }
