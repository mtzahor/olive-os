#include "app_sdk.h"

static int g_tab = 0; /* 0=Temp, 1=Length, 2=Data, 3=Base */
static char g_input[24] = "256";
static usize g_len = 3;

static void conv_init(void) {
    g_tab = 0;
    a_strcpy(g_input, "25", sizeof(g_input));
    g_len = 2;
}

static i64 parse_input_dec(void) {
    i64 val = 0;
    bool neg = false;
    usize i = 0;
    if (g_input[0] == '-') { neg = true; i = 1; }
    for (; i < g_len; i++) {
        if (g_input[i] >= '0' && g_input[i] <= '9') val = val * 10 + (g_input[i] - '0');
    }
    return neg ? -val : val;
}

static void fmt_fixed1(char *buf, usize cap, double v) {
    usize p = 0;
    if (v < 0.0) { a_append(buf, &p, cap, "-"); v = -v; }
    u64 ip = (u64)v;
    u64 fp = (u64)((v - (double)ip) * 100.0 + 0.5);
    if (fp >= 100) { ip++; fp -= 100; }
    p += a_fmt_u64(buf + p, cap - p, ip);
    a_append(buf, &p, cap, ".");
    if (fp < 10) a_append(buf, &p, cap, "0");
    p += a_fmt_u64(buf + p, cap - p, fp);
}

static void fmt_bin(char *buf, usize cap, u64 val) {
    usize p = 0;
    if (val == 0) { a_strcpy(buf, "0b0", cap); return; }
    a_append(buf, &p, cap, "0b");
    bool started = false;
    for (int i = 31; i >= 0 && p + 1 < cap; i--) {
        int b = (int)((val >> i) & 1U);
        if (b) started = true;
        if (started) buf[p++] = b ? '1' : '0';
    }
    buf[p] = 0;
}

static void draw_row(i32 x, i32 y, i32 w, const char *label, const char *val, bool accent) {
    aui_card(x, y, w, 46);
    agfx_draw_text(&g_font_ui12, x + 14, y + 16, label, g_th->text_muted);
    i32 vw = agfx_text_w(&g_font_mono13, val);
    agfx_draw_text(&g_font_mono13, x + w - 16 - vw, y + 14, val, accent ? g_th->accent : g_th->text_primary);
}

static ARect tab_r(i32 w, int i) {
    i32 tw = (w - 40 - 18) / 4;
    return (ARect){ 20 + i * (tw + 6), 14, tw, 30 };
}

static void conv_draw(i32 w, i32 h) {
    (void)h;
    static const char *tabs[4] = { "Temp", "Length", "Data", "Base" };
    for (int i = 0; i < 4; i++) {
        ARect tr = tab_r(w, i);
        bool act = (g_tab == i);
        agfx_fill_rrect(tr.x, tr.y, tr.w, tr.h, 8, act ? g_th->accent : g_th->pill_bg);
        if (!act) agfx_stroke_rrect(tr.x, tr.y, tr.w, tr.h, 8, g_th->border_subtle);
        agfx_draw_text_center(&g_font_ui12, tr, tabs[i], act ? g_th->accent_text : g_th->text_secondary);
    }

    /* Input display */
    aui_card(20, 56, w - 40, 54);
    const char *unit_in = (g_tab == 0) ? "Celsius" : (g_tab == 1 ? "Meters" : (g_tab == 2 ? "MiB" : "Decimal"));
    agfx_draw_text(&g_font_ui12, 34, 75, unit_in, g_th->text_muted);
    i32 vw = agfx_text_w(&g_font_ui28, g_input);
    agfx_draw_text(&g_font_ui28, w - 36 - vw, 66, g_input, g_th->text_primary);

    i64 iv = parse_input_dec();
    double dv = (double)iv;
    char b0[64], b1[64], b2[64], b3[64];

    if (g_tab == 0) {
        fmt_fixed1(b0, sizeof(b0), dv);
        fmt_fixed1(b1, sizeof(b1), dv * 9.0 / 5.0 + 32.0);
        fmt_fixed1(b2, sizeof(b2), dv + 273.15);
        draw_row(20, 126, w - 40, "Celsius (C)", b0, true);
        draw_row(20, 180, w - 40, "Fahrenheit (F)", b1, false);
        draw_row(20, 234, w - 40, "Kelvin (K)", b2, false);
    } else if (g_tab == 1) {
        fmt_fixed1(b0, sizeof(b0), dv * 100.0);
        fmt_fixed1(b1, sizeof(b1), dv / 1000.0);
        fmt_fixed1(b2, sizeof(b2), dv * 3.28084);
        fmt_fixed1(b3, sizeof(b3), dv * 0.000621371);
        draw_row(20, 126, w - 40, "Centimeters (cm)", b0, false);
        draw_row(20, 180, w - 40, "Kilometers (km)", b1, false);
        draw_row(20, 234, w - 40, "Feet (ft)", b2, true);
        draw_row(20, 288, w - 40, "Miles (mi)", b3, false);
    } else if (g_tab == 2) {
        u64 v = iv > 0 ? (u64)iv : 0;
        a_fmt_u64(b0, sizeof(b0), v * 1024ULL * 1024ULL);
        a_fmt_u64(b1, sizeof(b1), v * 1024ULL);
        fmt_fixed1(b2, sizeof(b2), dv / 1024.0);
        fmt_fixed1(b3, sizeof(b3), dv * 1.048576);
        draw_row(20, 126, w - 40, "Bytes (B)", b0, false);
        draw_row(20, 180, w - 40, "KiB", b1, false);
        draw_row(20, 234, w - 40, "GiB", b2, true);
        draw_row(20, 288, w - 40, "MB (decimal)", b3, false);
    } else {
        u64 v = (u64)iv;
        a_fmt_u64(b0, sizeof(b0), v);
        usize hp = 0; a_append(b1, &hp, sizeof(b1), "0x"); hp += a_fmt_hex(b1 + hp, sizeof(b1) - hp, v, 8);
        fmt_bin(b2, sizeof(b2), v);
        draw_row(20, 126, w - 40, "Decimal (DEC)", b0, false);
        draw_row(20, 180, w - 40, "Hexadecimal (HEX)", b1, true);
        draw_row(20, 234, w - 40, "Binary (BIN)", b2, false);
    }

    agfx_draw_text_center(&g_font_ui12, (ARect){ 20, h - 32, w - 40, 20 },
                          "Type digits (or Backspace / C) to convert live", g_th->text_muted);
}

static void conv_mouse(i32 x, i32 y, i32 dx, i32 dy, u32 buttons, u32 evt_type, u32 btn_code, bool pressed) {
    (void)dx; (void)dy; (void)buttons; (void)btn_code;
    if (evt_type != OLIVE_EVT_MOUSE_BTN || !pressed) return;
    for (int i = 0; i < 4; i++) {
        if (apt_in(x, y, tab_r(g_w, i))) { g_tab = i; return; }
    }
}

static void conv_key(u32 key, u32 mods) {
    (void)mods;
    if (key == '\b' || key == 127) {
        if (g_len > 1) g_input[--g_len] = 0;
        else { g_input[0] = '0'; g_input[1] = 0; g_len = 1; }
    } else if (key == 'c' || key == 'C') {
        g_input[0] = '0'; g_input[1] = 0; g_len = 1;
    } else if (key == '-' && g_tab == 0 && g_input[0] != '-') {
        for (usize i = g_len + 1; i > 0; i--) g_input[i] = g_input[i - 1];
        g_input[0] = '-'; g_len++;
    } else if (key >= '0' && key <= '9' && g_len + 1 < 12) {
        if (g_len == 1 && g_input[0] == '0') { g_input[0] = (char)key; }
        else { g_input[g_len++] = (char)key; g_input[g_len] = 0; }
    }
}

static const AppCallbacks g_cb = {
    .init = conv_init,
    .draw = conv_draw,
    .on_mouse = conv_mouse,
    .on_key = conv_key,
};
const AppCallbacks *app_converter_cb(void) { return &g_cb; }
