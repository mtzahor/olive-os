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
    return (ARect){ 20 + i * (tw + 12), 38, tw, 76 };
}

static ARect pill_rect(i32 w, int i) {
    if (i == 0) return (ARect){ 20, 132, 76, 28 };
    if (i == 1) return (ARect){ 104, 132, 122, 28 };
    if (i == 2) return (ARect){ 234, 132, 108, 28 };
    return (ARect){ w - 20 - 152, 132, 152, 28 };
}

static ARect wp_rect(i32 w, i32 h, int slot) {
    i32 pad = 20, gx = 14, gy = 12, cols = 3;
    i32 grid_y = 172, avail_h = h - 190;
    i32 cw = (w - pad * 2 - gx * (cols - 1)) / cols;
    i32 ch = (avail_h - gy * 2) / 3;
    if (ch > 122) ch = 122;
    if (ch < 84) ch = 84;
    return (ARect){ pad + (slot % cols) * (cw + gx), grid_y + (slot / cols) * (ch + gy), cw, ch };
}

static void ap_draw(i32 w, i32 h) {
    agfx_draw_text(&g_font_ui12, 20, 16, "THEMES", g_th->text_muted);
    for (int i = 0; i < THEME_COUNT; i++) {
        ARect tr = th_rect(w, i);
        bool act = ((int)g_theme_id == i);
        const Theme *t = &g_themes[i];
        agfx_fill_rrect(tr.x, tr.y, tr.w, tr.h, 12, act ? g_th->card_bg_alt : (g_hov_th == i ? g_th->surface_hover : g_th->card_bg));
        agfx_stroke_rrect_thick(tr.x, tr.y, tr.w, tr.h, 12, act ? 2 : 1, act ? g_th->accent : g_th->border_subtle);
        agfx_fill_circle(tr.x + 20, tr.y + 26, 7, t->wp_glow1);
        agfx_fill_circle(tr.x + 31, tr.y + 26, 7, t->wp_glow2);
        agfx_fill_circle(tr.x + 42, tr.y + 26, 7, t->accent);
        const char *m = t->is_light ? "Light" : "Dark";
        agfx_draw_text(&g_font_ui12, tr.x + tr.w - agfx_text_w(&g_font_ui12, m) - 12, tr.y + 18, m, g_th->text_muted);
        agfx_draw_text_trunc(&g_font_ui14, tr.x + 14, tr.y + 44, tr.w - 28, t->name, act ? g_th->accent : g_th->text_primary);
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
}

static const AppCallbacks g_cb = {
    .init = app_ap_init,
    .draw = ap_draw,
    .on_mouse = ap_mouse,
};
const AppCallbacks *app_appearance_cb(void) { return &g_cb; }
