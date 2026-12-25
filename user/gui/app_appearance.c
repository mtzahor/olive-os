#include "gui.h"
#include "../olive.h"

/* ================= APPEARANCE STUDIO =================
 * Interactive Theme & Wallpaper Gallery powered by OLVW thumbnails.
 * Top row: 4 Theme cards (Olive Grove, Midnight Aurora, Desert Dusk, Ivory Terrace)
 * Filter pills: All / Olive Trees / Themes + "Replay Boot Tree" button
 * Main gallery: 3x3 rounded live thumbnail cards with instant 320ms crossfade. */

static int g_filter = 0; /* 0=All, 1=Olive Trees, 2=Themes */
static int g_hover_theme = -1;
static int g_hover_wp = -1;
static int g_hover_pill = -1; /* 0..2=filters, 3=replay boot tree */

void app_appearance_init(void) {
    g_filter = 0;
    g_hover_theme = -1;
    g_hover_wp = -1;
    g_hover_pill = -1;
}

static int collect_filtered(int out_idxs[OLIVE_WP_MAX_COUNT]) {
    int total = wp_count();
    int n = 0;
    for (int i = 0; i < total && n < OLIVE_WP_MAX_COUNT; i++) {
        const OliveWpEntry *e = wp_meta(i);
        if (!e) continue;
        if (g_filter == 1 && e->category != OLIVE_WP_CAT_OLIVE) continue;
        if (g_filter == 2 && e->category != OLIVE_WP_CAT_THEME) continue;
        out_idxs[n++] = i;
    }
    return n;
}

static void theme_card_rect(i32 cx, i32 cy, i32 cw, int i, Rect *out) {
    i32 pad = 20;
    i32 gap = 12;
    i32 tw = (cw - pad * 2 - gap * (THEME_COUNT - 1)) / THEME_COUNT;
    *out = (Rect){ cx + pad + i * (tw + gap), cy + 38, tw, 76 };
}

static void filter_pill_rect(i32 cx, i32 cy, i32 cw, int idx, Rect *out) {
    i32 y = cy + 132;
    if (idx == 0) { *out = (Rect){ cx + 20, y, 76, 28 }; return; }
    if (idx == 1) { *out = (Rect){ cx + 104, y, 122, 28 }; return; }
    if (idx == 2) { *out = (Rect){ cx + 234, y, 108, 28 }; return; }
    /* idx == 3: Replay Boot Tree button right-aligned */
    *out = (Rect){ cx + cw - 20 - 152, y, 152, 28 };
}

static void wp_card_rect(i32 cx, i32 cy, i32 cw, i32 ch, int slot, Rect *out) {
    i32 pad = 20;
    i32 gx = 14, gy = 14;
    i32 cols = 3;
    i32 grid_y = cy + 178;
    i32 avail_h = ch - (178 + 20);
    i32 card_w = (cw - pad * 2 - gx * (cols - 1)) / cols;
    i32 card_h = (avail_h - gy * 2) / 3;
    if (card_h > 134) card_h = 134;
    if (card_h < 96) card_h = 96;
    int col = slot % cols;
    int row = slot / cols;
    *out = (Rect){ cx + pad + col * (card_w + gx), grid_y + row * (card_h + gy), card_w, card_h };
}

static void app_draw(Window *win, i32 cx, i32 cy, i32 cw, i32 ch) {
    (void)win;
    /* Subtle section label */
    gfx_draw_text(&g_font_ui12, cx + 20, cy + 16, "THEMES", g_th->text_muted);

    /* Top row: 4 cohesive Theme Cards */
    for (int i = 0; i < THEME_COUNT; i++) {
        Rect tr;
        theme_card_rect(cx, cy, cw, i, &tr);
        bool active = ((int)g_theme_id == i);
        bool hov = (g_hover_theme == i);
        const Theme *t = &g_themes[i];

        gfx_fill_rrect(tr.x, tr.y, tr.w, tr.h, 12,
                       active ? g_th->card_bg_alt : (hov ? g_th->surface_hover : g_th->card_bg));
        gfx_stroke_rrect_thick(tr.x, tr.y, tr.w, tr.h, 12, active ? 2 : 1,
                               active ? g_th->accent : g_th->border_subtle);

        /* Mini overlapping palette dots */
        gfx_fill_circle(tr.x + 20, tr.y + 26, 7, t->wp_glow1);
        gfx_fill_circle(tr.x + 31, tr.y + 26, 7, t->wp_glow2);
        gfx_fill_circle(tr.x + 42, tr.y + 26, 7, t->accent);
        gfx_stroke_circle(tr.x + 42, tr.y + 26, 7, g_th->border_light);

        /* Mode badge ("Dark" / "Light") */
        const char *mode = t->is_light ? "Light" : "Dark";
        i32 mw = gfx_text_w(&g_font_ui12, mode);
        gfx_draw_text(&g_font_ui12, tr.x + tr.w - mw - 12, tr.y + 18, mode, g_th->text_muted);

        gfx_draw_text_trunc(&g_font_ui14, tr.x + 14, tr.y + 44, tr.w - 28, t->name,
                            active ? g_th->accent : g_th->text_primary);
    }

    /* Filter pills + Replay Boot Tree button */
    static const char *flbls[4] = { "All (9)", "Olive Trees (4)", "Themes (5)", "Replay Boot Tree" };
    for (int p = 0; p < 4; p++) {
        Rect pr;
        filter_pill_rect(cx, cy, cw, p, &pr);
        bool sel = (p < 3 && g_filter == p);
        bool hov = (g_hover_pill == p);
        bool replay = (p == 3);
        u32 bg = sel ? g_th->accent
                     : (replay ? (hov ? g_th->accent : g_th->accent_soft)
                               : (hov ? g_th->surface_hover : g_th->pill_bg));
        u32 fg = sel ? g_th->accent_text
                     : (replay ? (hov ? g_th->accent_text : g_th->accent)
                               : g_th->text_secondary);
        gfx_fill_rrect(pr.x, pr.y, pr.w, pr.h, 14, bg);
        if (!sel) gfx_stroke_rrect(pr.x, pr.y, pr.w, pr.h, 14, replay ? g_th->accent : g_th->border_subtle);
        gfx_draw_text_center(&g_font_ui12, pr, flbls[p], fg);
    }

    /* Main gallery: 3x3 rounded live wallpaper thumbnail cards */
    int idxs[OLIVE_WP_MAX_COUNT];
    int count = collect_filtered(idxs);
    int active_wp = wm_get_wallpaper();

    if (count == 0) {
        gfx_draw_text(&g_font_ui14, cx + 24, cy + 210,
                      "No wallpapers loaded (WALLPAPR.PAK missing — using procedural gradients).",
                      g_th->text_muted);
        return;
    }

    for (int s = 0; s < count && s < 9; s++) {
        int wp_i = idxs[s];
        const OliveWpEntry *e = wp_meta(wp_i);
        if (!e) continue;
        Rect cr;
        wp_card_rect(cx, cy, cw, ch, s, &cr);
        bool active = (wp_i == active_wp);
        bool hov = (g_hover_wp == s);

        /* Soft focus ring shadow when active or hovered */
        if (active) {
            gfx_draw_shadow_ex(cr.x, cr.y, cr.w, cr.h, 12, 10, g_th->is_light ? 44 : 80, 3);
        }

        /* Card frame */
        gfx_fill_rrect(cr.x, cr.y, cr.w, cr.h, 12,
                       active ? g_th->card_bg_alt : (hov ? g_th->surface_hover : g_th->card_bg));

        /* Rounded RGB565 thumbnail occupying upper portion with hairline inset border */
        i32 th_h = cr.h - 38;
        if (th_h < 50) th_h = 50;
        wp_draw_thumb(wp_i, cr.x + 4, cr.y + 4, cr.w - 8, th_h, 9);
        gfx_stroke_rrect(cr.x + 4, cr.y + 4, cr.w - 8, th_h, 9, g_th->border_subtle);

        /* Tiny accent indicator dot on top-right of active thumbnail */
        if (active) {
            gfx_fill_circle(cr.x + cr.w - 16, cr.y + 16, 8, g_th->accent);
            i32 kx = cr.x + cr.w - 16, ky = cr.y + 16;
            gfx_draw_line(kx - 3, ky, kx - 1, ky + 3, g_th->accent_text, 2);
            gfx_draw_line(kx - 1, ky + 3, kx + 4, ky - 3, g_th->accent_text, 2);
        }

        /* Name & subtitle cleanly centered/aligned in lower caption strip */
        gfx_draw_text_trunc(&g_font_ui12, cr.x + 10, cr.y + th_h + 7, cr.w - 20,
                            e->name, active ? g_th->accent : g_th->text_primary);
        gfx_draw_text_trunc(&g_font_ui12, cr.x + 10, cr.y + th_h + 21, cr.w - 20,
                            e->subtitle, g_th->text_muted);

        gfx_stroke_rrect_thick(cr.x, cr.y, cr.w, cr.h, 12, active ? 2 : 1,
                               active ? g_th->accent : (hov ? g_th->border_light : g_th->border_subtle));
    }
}

static void app_on_mouse(Window *win, i32 lx, i32 ly, i32 dx, i32 dy,
                         u32 buttons, u32 evt_type, u32 btn_code, bool pressed) {
    (void)dx; (void)dy; (void)buttons; (void)btn_code;
    i32 cw = win->rect.w - 2;
    i32 ch = win->rect.h - 39;

    int ht = -1, hp = -1, hw = -1;
    for (int i = 0; i < THEME_COUNT; i++) {
        Rect tr; theme_card_rect(0, 0, cw, i, &tr);
        if (pt_in_rect(lx, ly, tr)) { ht = i; break; }
    }
    for (int p = 0; p < 4; p++) {
        Rect pr; filter_pill_rect(0, 0, cw, p, &pr);
        if (pt_in_rect(lx, ly, pr)) { hp = p; break; }
    }
    int idxs[OLIVE_WP_MAX_COUNT];
    int count = collect_filtered(idxs);
    for (int s = 0; s < count && s < 9; s++) {
        Rect cr; wp_card_rect(0, 0, cw, ch, s, &cr);
        if (pt_in_rect(lx, ly, cr)) { hw = s; break; }
    }

    if (evt_type == OLIVE_EVT_MOUSE_MOVE) {
        g_hover_theme = ht;
        g_hover_pill = hp;
        g_hover_wp = hw;
        return;
    }

    if (evt_type == OLIVE_EVT_MOUSE_BTN && pressed) {
        if (ht >= 0) {
            wm_set_theme((ThemeId)ht);
            return;
        }
        if (hp >= 0) {
            if (hp < 3) { g_filter = hp; wm_request_redraw(); }
            else wm_play_bootsplash();
            return;
        }
        if (hw >= 0) {
            wm_set_wallpaper(idxs[hw]);
            return;
        }
    }
}

static const AppVTable g_appearance_vt = {
    .draw = app_draw,
    .on_key = NULL,
    .on_mouse = app_on_mouse,
    .on_scroll = NULL,
    .on_tick = NULL,
};

const AppVTable *app_appearance_vtable(void) { return &g_appearance_vt; }
