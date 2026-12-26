#include "app_sdk.h"

#define PAINT_MAX_W 680
#define PAINT_MAX_H 420
#define TOOL_BAR_H  46

/* Compact canvas stored in VMO-mapped BSS (max ~1.1 MiB) */
static u32 g_canvas[PAINT_MAX_W * PAINT_MAX_H];
static i32 g_cw = 640, g_ch = 390;

static const u32 g_palette[8] = {
    RGB(24, 28, 24),   RGB(248, 248, 244), RGB(144, 198, 76), RGB(82, 168, 244),
    RGB(244, 96, 88),  RGB(248, 192, 72),  RGB(178, 114, 232), RGB(76, 204, 178),
};

static int g_col_idx = 2; /* olive green */
static int g_brush = 4;   /* 2, 4, 8 */
static int g_tool = 0;    /* 0=Brush, 1=Eraser, 2=Line, 3=Rect, 4=Circle */
static bool g_drawing = false;
static i32 g_sx = 0, g_sy = 0, g_lx = 0, g_ly = 0, g_cx = 0, g_cy = 0;

static u32 canvas_bg(void) { return RGB(250, 249, 245); }

static void paint_clear(void) {
    u32 bg = canvas_bg();
    for (int i = 0; i < PAINT_MAX_W * PAINT_MAX_H; i++) g_canvas[i] = bg;
}

static void canvas_plot(i32 x, i32 y, i32 r, u32 col) {
    for (i32 dy = -r; dy <= r; dy++) {
        i32 py = y + dy;
        if (py < 0 || py >= g_ch) continue;
        for (i32 dx = -r; dx <= r; dx++) {
            i32 px = x + dx;
            if (px < 0 || px >= g_cw) continue;
            if (dx * dx + dy * dy <= r * r + r / 2) {
                g_canvas[py * PAINT_MAX_W + px] = col;
            }
        }
    }
}

static void canvas_line(i32 x0, i32 y0, i32 x1, i32 y1, i32 r, u32 col) {
    i32 dx = x1 - x0, dy = y1 - y0;
    i32 steps = (dx < 0 ? -dx : dx);
    i32 ady = (dy < 0 ? -dy : dy);
    if (ady > steps) steps = ady;
    if (steps == 0) { canvas_plot(x0, y0, r, col); return; }
    for (i32 i = 0; i <= steps; i++) {
        i32 px = x0 + (dx * i) / steps;
        i32 py = y0 + (dy * i) / steps;
        canvas_plot(px, py, r, col);
    }
}

static void canvas_rect(i32 x0, i32 y0, i32 x1, i32 y1, i32 r, u32 col) {
    canvas_line(x0, y0, x1, y0, r, col);
    canvas_line(x1, y0, x1, y1, r, col);
    canvas_line(x1, y1, x0, y1, r, col);
    canvas_line(x0, y1, x0, y0, r, col);
}

static void canvas_circle(i32 x0, i32 y0, i32 x1, i32 y1, i32 r, u32 col) {
    i32 cx = (x0 + x1) / 2, cy = (y0 + y1) / 2;
    i32 dx = x1 - x0, dy = y1 - y0;
    i32 rad = (i32)(a_sqrtf((float)(dx * dx + dy * dy)) * 0.5f);
    if (rad < 2) return;
    int segs = rad * 4;
    if (segs < 24) segs = 24;
    if (segs > 180) segs = 180;
    for (int i = 0; i < segs; i++) {
        float ang = (float)i * (6.2831853f / (float)segs);
        canvas_plot(cx + (i32)(a_cosf(ang) * rad), cy + (i32)(a_sinf(ang) * rad), r, col);
    }
}

static void canvas_ellipse_fill(i32 cx, i32 cy, float rx, float ry, float ang, u32 col) {
    float ca = a_cosf(ang), sa = a_sinf(ang);
    i32 rad = (i32)((rx > ry ? rx : ry)) + 2;
    for (i32 dy = -rad; dy <= rad; dy++) {
        i32 py = cy + dy;
        if (py < 0 || py >= g_ch) continue;
        for (i32 dx = -rad; dx <= rad; dx++) {
            i32 px = cx + dx;
            if (px < 0 || px >= g_cw) continue;
            float u = (float)dx * ca + (float)dy * sa;
            float v = -(float)dx * sa + (float)dy * ca;
            if ((u * u) / (rx * rx) + (v * v) / (ry * ry) <= 1.0f) {
                g_canvas[py * PAINT_MAX_W + px] = col;
            }
        }
    }
}

static void paint_init(void) {
    paint_clear();
    /* Clean botanical olive branch illustration */
    canvas_ellipse_fill(328, 200, 128.0f, 92.0f, -0.15f, RGB(236, 241, 228));
    canvas_line(208, 262, 434, 144, 4, RGB(112, 92, 62));
    canvas_line(292, 218, 304, 152, 2, RGB(112, 92, 62));
    canvas_line(352, 186, 404, 218, 2, RGB(112, 92, 62));
    /* Lush olive leaves */
    canvas_ellipse_fill(252, 198, 42.0f, 15.0f, -0.82f, RGB(116, 156, 70));
    canvas_ellipse_fill(294, 250, 44.0f, 15.0f, -0.10f, RGB(136, 178, 82));
    canvas_ellipse_fill(336, 150, 46.0f, 16.0f, -0.58f, RGB(154, 194, 92));
    canvas_ellipse_fill(384, 178, 42.0f, 14.0f,  0.42f, RGB(104, 144, 64));
    canvas_ellipse_fill(418, 134, 38.0f, 13.0f, -0.68f, RGB(126, 168, 76));
    /* Dark olives with tiny highlight */
    canvas_ellipse_fill(304, 184, 13.0f, 16.0f,  0.25f, RGB(74, 96, 42));
    canvas_ellipse_fill(299, 179,  4.0f,  5.0f,  0.25f, RGB(164, 192, 118));
    canvas_ellipse_fill(362, 224, 14.0f, 17.0f, -0.30f, RGB(58, 72, 46));
    canvas_ellipse_fill(357, 219,  4.0f,  5.0f, -0.30f, RGB(134, 148, 122));
    app_set_tick(0);
}

static void paint_draw(i32 w, i32 h) {
    /* Toolbar */
    agfx_fill_rect(0, 0, w, TOOL_BAR_H, g_th->card_bg_alt);
    agfx_hline(0, TOOL_BAR_H - 1, w, g_th->border_subtle);

    /* Color swatches */
    for (int i = 0; i < 8; i++) {
        i32 sx = 14 + i * 26;
        agfx_fill_circle(sx + 9, TOOL_BAR_H / 2, 9, g_palette[i]);
        if (i == g_col_idx) agfx_stroke_circle(sx + 9, TOOL_BAR_H / 2, 11, g_th->accent);
        else agfx_stroke_circle(sx + 9, TOOL_BAR_H / 2, 9, g_th->border_subtle);
    }

    /* Tools */
    static const char *tlabels[5] = { "Pen", "Erase", "Line", "Box", "Circ" };
    i32 tx = 232;
    for (int i = 0; i < 5; i++) {
        ARect tr = { tx + i * 50, 9, 46, 28 };
        bool act = (g_tool == i);
        agfx_fill_rrect(tr.x, tr.y, tr.w, tr.h, 7, act ? g_th->accent : g_th->pill_bg);
        agfx_draw_text_center(&g_font_ui12, tr, tlabels[i], act ? g_th->accent_text : g_th->text_primary);
    }

    /* Brush sizes */
    static const int bsizes[3] = { 2, 4, 8 };
    i32 bx = w - 156;
    for (int i = 0; i < 3; i++) {
        ARect br = { bx + i * 28, 9, 24, 28 };
        if (g_brush == bsizes[i]) agfx_fill_rrect(br.x, br.y, br.w, br.h, 6, g_th->surface_hover);
        agfx_fill_circle(br.x + 12, br.y + 14, bsizes[i] / 2 + 2, g_th->text_primary);
    }

    /* Clear button */
    aui_button((ARect){ w - 66, 9, 54, 28 }, "Clear", false, false);

    /* Canvas */
    i32 ox = 12, oy = TOOL_BAR_H + 10;
    g_cw = w - 24;
    g_ch = h - TOOL_BAR_H - 22;
    if (g_cw > PAINT_MAX_W) g_cw = PAINT_MAX_W;
    if (g_ch > PAINT_MAX_H) g_ch = PAINT_MAX_H;
    if (g_cw < 64) g_cw = 64;
    if (g_ch < 64) g_ch = 64;

    i32 bw = g_cw;
    if (ox + bw > w) bw = w - ox;
    i32 bh = g_ch;
    if (oy + bh > h) bh = h - oy;
    if (bw > 0 && bh > 0) {
        for (i32 py = 0; py < bh; py++) {
            u32 *dst = g_px + (usize)(oy + py) * (usize)g_stride + ox;
            u32 *src = g_canvas + (usize)py * PAINT_MAX_W;
            a_memcpy(dst, src, (usize)bw * 4);
        }
        agfx_stroke_rrect(ox - 1, oy - 1, bw + 2, bh + 2, 4, g_th->border_subtle);
    }

    /* Live preview for shape tools while dragging */
    if (g_drawing && g_tool >= 2) {
        u32 col = g_palette[g_col_idx];
        if (g_tool == 2) agfx_draw_line(ox + g_sx, oy + g_sy, ox + g_cx, oy + g_cy, col, g_brush);
        else if (g_tool == 3) agfx_stroke_rrect(ox + (g_sx < g_cx ? g_sx : g_cx), oy + (g_sy < g_cy ? g_sy : g_cy),
                                                (g_cx > g_sx ? g_cx - g_sx : g_sx - g_cx),
                                                (g_cy > g_sy ? g_cy - g_sy : g_sy - g_cy), 2, col);
        else if (g_tool == 4) {
            i32 cx = ox + (g_sx + g_cx) / 2, cy = oy + (g_sy + g_cy) / 2;
            i32 dx = g_cx - g_sx, dy = g_cy - g_sy;
            agfx_stroke_circle(cx, cy, (i32)(a_sqrtf((float)(dx * dx + dy * dy)) * 0.5f), col);
        }
    }
}

static void paint_mouse(i32 x, i32 y, i32 dx, i32 dy, u32 buttons, u32 evt_type, u32 btn_code, bool pressed) {
    (void)dx; (void)dy; (void)btn_code;
    if (y < TOOL_BAR_H && evt_type == OLIVE_EVT_MOUSE_BTN && pressed) {
        for (int i = 0; i < 8; i++) {
            i32 sx = 14 + i * 26;
            if (x >= sx && x <= sx + 22) { g_col_idx = i; return; }
        }
        for (int i = 0; i < 5; i++) {
            if (apt_in(x, y, (ARect){ 232 + i * 50, 9, 46, 28 })) { g_tool = i; return; }
        }
        static const int bsizes[3] = { 2, 4, 8 };
        i32 bx = g_w - 156;
        for (int i = 0; i < 3; i++) {
            if (apt_in(x, y, (ARect){ bx + i * 28, 9, 24, 28 })) { g_brush = bsizes[i]; return; }
        }
        if (apt_in(x, y, (ARect){ g_w - 66, 9, 54, 28 })) { paint_clear(); return; }
        return;
    }

    i32 ox = 12, oy = TOOL_BAR_H + 10;
    i32 lx = x - ox, ly = y - oy;
    if (evt_type == OLIVE_EVT_MOUSE_BTN && pressed) {
        if (lx >= 0 && ly >= 0 && lx < g_cw && ly < g_ch) {
            g_drawing = true;
            g_sx = g_lx = g_cx = lx;
            g_sy = g_ly = g_cy = ly;
            if (g_tool <= 1) {
                canvas_plot(lx, ly, g_tool == 1 ? g_brush + 4 : g_brush,
                            g_tool == 1 ? canvas_bg() : g_palette[g_col_idx]);
            }
        }
    } else if (evt_type == OLIVE_EVT_MOUSE_BTN && !pressed) {
        if (g_drawing && g_tool >= 2) {
            u32 col = g_palette[g_col_idx];
            if (g_tool == 2) canvas_line(g_sx, g_sy, lx, ly, g_brush / 2, col);
            else if (g_tool == 3) canvas_rect(g_sx, g_sy, lx, ly, g_brush / 2, col);
            else if (g_tool == 4) canvas_circle(g_sx, g_sy, lx, ly, g_brush / 2, col);
        }
        g_drawing = false;
    } else if (evt_type == OLIVE_EVT_MOUSE_MOVE && g_drawing && (buttons & 1)) {
        g_cx = lx; g_cy = ly;
        if (g_tool <= 1) {
            canvas_line(g_lx, g_ly, lx, ly, g_tool == 1 ? g_brush + 4 : g_brush,
                        g_tool == 1 ? canvas_bg() : g_palette[g_col_idx]);
            g_lx = lx; g_ly = ly;
        }
    }
}

static const AppCallbacks g_cb = {
    .init = paint_init,
    .draw = paint_draw,
    .on_mouse = paint_mouse,
};
const AppCallbacks *app_paint_cb(void) { return &g_cb; }
