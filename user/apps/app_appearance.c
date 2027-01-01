#include "app_sdk.h"

/* Out-of-process Appearance Studio: loads OLVW thumbnails from boot module
 * and notifies compositor via APP_MSG_ACTION on theme/wallpaper selection. */

static OliveWpHeader g_wp_hdr;
static const OliveWpEntry *g_wp_entries = NULL;
static u8 *g_wp_pak = NULL;
static usize g_wp_pak_sz = 0;
static int g_filter = 0;
static int g_hov_th = -1, g_hov_wp = -1, g_hov_pill = -1;

static void app_ap_init(void) {
    a_memset(&g_wp_hdr, 0, sizeof(g_wp_hdr));
    if (g_shm->has_sysinfo) {
        u64 sz = 0;
        if (sys_boot_mod_info(APP_CAP_SYSINFO, OLIVE_MOD_WALLPAPERS, &sz) == OLIVE_OK && sz >= sizeof(OliveWpHeader)) {
            i64 vmo = sys_vmo_create((usize)sz);
            if (vmo > 0) {
                u64 va = 0;
                if (sys_vmo_map((u32)vmo, 0, VMO_PROT_READ | VMO_PROT_WRITE, &va) == OLIVE_OK) {
                    if (sys_boot_mod_read(APP_CAP_SYSINFO, OLIVE_MOD_WALLPAPERS, (void *)va, (usize)sz) == (i64)sz) {
                        const OliveWpHeader *h = (const OliveWpHeader *)va;
                        if (h->magic == OLIVE_WP_MAGIC && h->count > 0 && h->count <= OLIVE_WP_MAX_COUNT) {
                            g_wp_hdr = *h;
                            g_wp_pak = (u8 *)va;
                            g_wp_entries = (const OliveWpEntry *)(g_wp_pak + sizeof(OliveWpHeader));
                            g_wp_pak_sz = (usize)sz;
                        }
                    }
                }
            }
        }
    }
    app_set_tick(0);
}

static int collect_wp(int out[OLIVE_WP_MAX_COUNT]) {
    if (!g_wp_entries) return 0;
    int n = 0;
    for (u32 i = 0; i < g_wp_hdr.count && n < OLIVE_WP_MAX_COUNT; i++) {
        if (g_filter == 1 && g_wp_entries[i].category != OLIVE_WP_CAT_OLIVE) continue;
        if (g_filter == 2 && g_wp_entries[i].category != OLIVE_WP_CAT_THEME) continue;
        out[n++] = (int)i;
    }
    return n;
}

static ARect th_rect(i32 w, int i) {
    i32 tw = (w - 40 - 12 * (THEME_COUNT - 1)) / THEME_COUNT;
    return (ARect){ 20 + i * (tw + 12), 38, tw, 84 };
}

static ARect pill_rect(i32 w, int i) {
    if (i == 0) return (ARect){ 20, 136, 76, 28 };
    if (i == 1) return (ARect){ 104, 136, 122, 28 };
    if (i == 2) return (ARect){ 234, 136, 108, 28 };
    return (ARect){ w - 20 - 152, 136, 152, 28 };
}

static ARect wp_rect(i32 w, i32 h, int slot) {
    i32 pad = 20, gx = 14, gy = 12, cols = 3;
    i32 grid_y = 176, avail_h = h - 244;
    i32 cw = (w - pad * 2 - gx * (cols - 1)) / cols;
    i32 ch = (avail_h - gy * 2) / 3;
    if (ch > 114) ch = 114;
    if (ch < 64) ch = 64;
    return (ARect){ pad + (slot % cols) * (cw + gx), grid_y + (slot / cols) * (ch + gy), cw, ch };
}

static ARect nl_btn_rect(i32 h, int i) {
    return (ARect){ 112 + i * 56, h - 38, 50, 24 };
}

static ARect blur_btn_rect(i32 w, i32 h) {
    return (ARect){ w - 236, h - 38, 108, 24 };
}

static ARect plane2_btn_rect(i32 w, i32 h) {
    return (ARect){ w - 120, h - 38, 92, 24 };
}

static void ap_draw(i32 w, i32 h) {
    agfx_draw_text(&g_font_ui12, 20, 16, "THEMES", g_th->text_muted);
    for (int i = 0; i < THEME_COUNT; i++) {
        ARect tr = th_rect(w, i);
        bool act = ((int)g_theme_id == i);
        const Theme *t = &g_themes[i];
        /* Miniature stylized desktop preview swatch */
        agfx_fill_rrect_vgrad(tr.x, tr.y, tr.w, tr.h, 12, t->wp_top, t->wp_base);
        agfx_fill_rrect(tr.x, tr.y, tr.w, 12, 8, t->menubar_bg);
        /* Tiny ambient glow orbs */
        agfx_fill_circle(tr.x + tr.w - 30, tr.y + 30, 22, (t->wp_glow1 & 0x00FFFFFFU) | (74U << 24));
        agfx_fill_circle(tr.x + 28, tr.y + 34, 18, (t->wp_glow2 & 0x00FFFFFFU) | (64U << 24));
        /* Mini floating glass window inside preview */
        i32 wx = tr.x + 12, wy = tr.y + 18, ww = tr.w - 24, wh = 34;
        agfx_fill_rrect(wx, wy, ww, wh, 6, (t->win_bg & 0x00FFFFFFU) | (218U << 24));
        agfx_stroke_rrect(wx, wy, ww, wh, 6, t->win_border);
        agfx_fill_circle(wx + 8, wy + 7, 2, RGB(242, 95, 87));
        agfx_fill_circle(wx + 14, wy + 7, 2, RGB(245, 190, 72));
        agfx_fill_circle(wx + 20, wy + 7, 2, RGB(92, 204, 108));
        agfx_fill_rrect(wx + 8, wy + 15, ww - 36, 4, 2, t->text_muted);
        agfx_fill_rrect(wx + 8, wy + 22, 34, 6, 3, t->accent);
        /* Flat-top bottom scrim with crisp theme name & Active badge */
        u32 scrim = t->is_light ? ARGB(226, 250, 248, 242) : ARGB(202, 10, 14, 12);
        agfx_fill_rrect(tr.x + 1, tr.y + tr.h - 28, tr.w - 2, 27, 10, scrim);
        agfx_fill_rect(tr.x + 1, tr.y + tr.h - 28, tr.w - 2, 11, scrim);
        agfx_hline(tr.x + 1, tr.y + tr.h - 28, tr.w - 2, t->is_light ? ARGB(34, 42, 48, 36) : ARGB(36, 255, 255, 255));
        agfx_draw_text_trunc(&g_font_ui14, tr.x + 10, tr.y + tr.h - 23, tr.w - (act ? 66 : 20),
                             t->name, act ? t->accent : t->text_primary);
        if (act) {
            ARect badge = { tr.x + tr.w - 54, tr.y + tr.h - 23, 46, 17 };
            agfx_fill_rrect(badge.x, badge.y, badge.w, badge.h, 8, t->accent);
            agfx_draw_text_center(&g_font_ui12, badge, "Active", t->accent_text);
        }
        agfx_stroke_rrect_thick(tr.x, tr.y, tr.w, tr.h, 12, act ? 2 : 1,
                                act ? g_th->accent : (g_hov_th == i ? g_th->border_light : g_th->border_subtle));
    }

    static const char *flbls[4] = { "All (9)", "Olive Trees (4)", "Themes (5)", "Replay Boot Tree" };
    for (int i = 0; i < 4; i++) {
        ARect pr = pill_rect(w, i);
        bool sel = (i < 3 && g_filter == i);
        bool replay = (i == 3);
        u32 bg = sel ? g_th->accent : (replay ? g_th->accent_soft : (g_hov_pill == i ? g_th->surface_hover : g_th->pill_bg));
        u32 fg = sel ? g_th->accent_text : (replay ? g_th->accent : g_th->text_secondary);
        agfx_fill_rrect(pr.x, pr.y, pr.w, pr.h, 14, bg);
        if (!sel) agfx_stroke_rrect(pr.x, pr.y, pr.w, pr.h, 14, replay ? g_th->accent : g_th->border_subtle);
        agfx_draw_text_center(&g_font_ui12, pr, flbls[i], fg);
    }

    int idxs[OLIVE_WP_MAX_COUNT];
    int cnt = collect_wp(idxs);
    for (int s = 0; s < cnt; s++) {
        int id = idxs[s];
        const OliveWpEntry *e = &g_wp_entries[id];
        ARect wr = wp_rect(w, h, s);
        bool cur = ((int)g_shm->cur_wp == id);
        usize tbytes = (usize)e->thumb_w * (usize)e->thumb_h * 2U;
        if (g_wp_pak && (usize)e->thumb_off + tbytes <= g_wp_pak_sz) {
            agfx_blit_rgb565_rrect(wr.x, wr.y, wr.w, wr.h, 12,
                                   (const u16 *)(g_wp_pak + e->thumb_off), e->thumb_w, e->thumb_h);
        } else {
            agfx_fill_rrect(wr.x, wr.y, wr.w, wr.h, 12, g_th->card_bg);
        }
        /* Subtle bottom scrim for crisp caption */
        agfx_fill_rrect(wr.x, wr.y + wr.h - 24, wr.w, 24, 8, ARGB(156, 8, 12, 10));
        agfx_draw_text_trunc(&g_font_ui12, wr.x + 10, wr.y + wr.h - 19, wr.w - 20, e->name, RGB(244, 248, 240));
        agfx_stroke_rrect_thick(wr.x, wr.y, wr.w, wr.h, 12, cur ? 3 : 1,
                                cur ? g_th->accent : (g_hov_wp == s ? g_th->border_light : g_th->border_subtle));
    }

    /* Display & GPU Effects bar */
    aui_card(20, h - 46, w - 40, 38);
    agfx_draw_text(&g_font_ui12, 32, h - 33, "NIGHT LIGHT", g_th->text_muted);
    static const char *nl_lbls[4] = { "Off", "30%", "60%", "90%" };
    static const u32 nl_vals[4] = { 0U, 30U, 60U, 90U };
    for (int i = 0; i < 4; i++) {
        ARect br = nl_btn_rect(h, i);
        bool sel = (g_shm->night_light_pct == nl_vals[i]);
        agfx_fill_rrect(br.x, br.y, br.w, br.h, 7, sel ? g_th->accent : g_th->pill_bg);
        if (!sel) agfx_stroke_rrect(br.x, br.y, br.w, br.h, 7, g_th->border_subtle);
        agfx_draw_text_center(&g_font_ui12, br, nl_lbls[i], sel ? g_th->accent_text : g_th->text_secondary);
    }
    ARect bb = blur_btn_rect(w, h);
    bool lb = (g_shm->live_blur_on != 0U);
    agfx_fill_rrect(bb.x, bb.y, bb.w, bb.h, 7, lb ? g_th->accent_soft : g_th->pill_bg);
    agfx_stroke_rrect(bb.x, bb.y, bb.w, bb.h, 7, lb ? g_th->accent : g_th->border_subtle);
    agfx_draw_text_center(&g_font_ui12, bb, lb ? "Live Glass: On" : "Live Glass: Off",
                          lb ? g_th->accent : g_th->text_secondary);
    ARect pb = plane2_btn_rect(w, h);
    bool p2 = (g_shm->hw_plane2_on != 0U);
    agfx_fill_rrect(pb.x, pb.y, pb.w, pb.h, 7, p2 ? g_th->accent_soft : g_th->pill_bg);
    agfx_stroke_rrect(pb.x, pb.y, pb.w, pb.h, 7, p2 ? g_th->ok : g_th->border_subtle);
    agfx_draw_text_center(&g_font_ui12, pb, p2 ? "Plane2: On" : "Plane2: SW",
                          p2 ? g_th->ok : g_th->text_muted);
}

static void ap_mouse(i32 x, i32 y, i32 dx, i32 dy, u32 buttons, u32 evt_type, u32 btn_code, bool pressed) {
    (void)dx; (void)dy; (void)buttons; (void)btn_code;
    g_hov_th = g_hov_wp = g_hov_pill = -1;
    bool click = (evt_type == OLIVE_EVT_MOUSE_BTN && pressed);
    for (int i = 0; i < THEME_COUNT; i++) {
        if (apt_in(x, y, th_rect(g_w, i))) {
            g_hov_th = i;
            if (click) app_send_action(ACT_SET_THEME, i, NULL);
            return;
        }
    }
    for (int i = 0; i < 4; i++) {
        if (apt_in(x, y, pill_rect(g_w, i))) {
            g_hov_pill = i;
            if (click) {
                if (i < 3) g_filter = i;
                else app_send_action(ACT_REPLAY_SPLASH, 0, NULL);
            }
            return;
        }
    }
    int idxs[OLIVE_WP_MAX_COUNT];
    int cnt = collect_wp(idxs);
    for (int s = 0; s < cnt; s++) {
        if (apt_in(x, y, wp_rect(g_w, g_h, s))) {
            g_hov_wp = s;
            if (click) app_send_action(ACT_SET_WALLPAPER, idxs[s], NULL);
            return;
        }
    }
    if (click) {
        static const u32 nl_vals[4] = { 0U, 30U, 60U, 90U };
        for (int i = 0; i < 4; i++) {
            if (apt_in(x, y, nl_btn_rect(g_h, i))) {
                app_send_action(ACT_SET_NIGHT_LIGHT, (i32)nl_vals[i], NULL);
                return;
            }
        }
        if (apt_in(x, y, blur_btn_rect(g_w, g_h))) {
            u32 next = ((g_shm->live_blur_on == 0U) ? 1U : 0U) | (g_shm->hw_plane2_on ? 2U : 0U);
            app_send_action(ACT_SET_GPU_OPT, (i32)next, NULL);
            return;
        }
        if (apt_in(x, y, plane2_btn_rect(g_w, g_h))) {
            u32 next = (g_shm->live_blur_on ? 1U : 0U) | ((g_shm->hw_plane2_on == 0U) ? 2U : 0U);
            app_send_action(ACT_SET_GPU_OPT, (i32)next, NULL);
            return;
        }
    }
}

static const AppCallbacks g_cb = {
    .init = app_ap_init,
    .draw = ap_draw,
    .on_mouse = ap_mouse,
};
const AppCallbacks *app_appearance_cb(void) { return &g_cb; }
