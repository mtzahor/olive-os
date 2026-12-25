#include "gui.h"
#include "../olive.h"

#define MENUBAR_H      30
#define TITLEBAR_H     38
#define DOCK_H         68
#define DOCK_ICON_SZ   46
#define DOCK_PAD       12
#define DOCK_MARGIN_B  12
#define DOCK_GAP       10
#define WIN_RADIUS     16
#define DOCK_RADIUS    22

#define CUR_SAVE_SZ    32

static Window g_wins[APP_COUNT];
static AppId  g_focused = APP_TERMINAL;
static i32    g_next_z = 10;

static i32    g_cur_x = 640;
static i32    g_cur_y = 400;
static i32    g_drawn_cur_x = -100;
static i32    g_drawn_cur_y = -100;
static bool   g_cur_saved = false;
static u32    g_cur_under[CUR_SAVE_SZ * CUR_SAVE_SZ];
static u32    g_cur_btns = 0;
static u64    g_evt_moves = 0;
static u64    g_evt_clicks = 0;

static bool   g_dirty_all = true;
static Rect   g_dirty_rect = { 0, 0, 0, 0 };
static bool   g_dirty_cursor_only = false;

static bool   g_power_menu = false;
static bool   g_theme_menu = false;
static bool   g_ctx_menu = false;
static i32    g_ctx_x = 0, g_ctx_y = 0;
static i32    g_hover_dock = -1; /* 0..APP_COUNT-1, APP_COUNT=power */
static i32    g_hover_menu_idx = -1;
static float  s_dock_scale[APP_COUNT + 1];
static u32    s_corner[4][(WIN_RADIUS + 1) * (WIN_RADIUS + 1)];
static u8     s_corner_valid[4][(WIN_RADIUS + 1) * (WIN_RADIUS + 1)];

/* Edge snap preview while dragging: 0=none, 1=left, 2=right, 3=maximize */
static int    g_snap_zone = 0;

/* Wallpaper management & smooth crossfade */
static int    g_cur_wp = 0;
static bool   g_wp_fading = false;
static u64    g_wp_fade_start_ns = 0;
static u32   *g_wp_target_buf = NULL; /* VMO-backed target during crossfade */
static usize  g_wp_target_px = 0;

static char   g_toast[64];
static u64    g_toast_until_ns = 0;
static u64    g_toast_start_ns = 0;

static u64    g_last_title_click_ns = 0;
static AppId  g_last_title_click_app = APP_COUNT;

static char   g_input_badge[24] = "PS/2 + USB";
static u64    g_last_sec = 0;
static u64    g_last_tick_ns = 0;

/* Display server performance telemetry */
static WmPerfStats g_perf;
static u64    g_perf_win_ns = 0;
static u32    g_perf_frames_sec = 0;

static inline float wm_absf(float x) { return x < 0.0f ? -x : x; }

static inline float wm_sqrtf(float x) {
    if (x <= 0.0f) return 0.0f;
    float r;
    __asm__ volatile("sqrtss %1, %0" : "=x"(r) : "x"(x));
    return r;
}

static inline float wm_expf_neg(float x) {
    /* Fast smooth Gaussian approximation exp(-x) for x >= 0 */
    if (x <= 0.0f) return 1.0f;
    if (x >= 6.0f) return 0.0f;
    float d = 1.0f + x * 0.5f + x * x * 0.125f + x * x * x * 0.025f;
    return 1.0f / (d * d);
}

static inline u32 wm_lerp_rgb(u32 a, u32 b, u32 t256) {
    u32 it = 256U - t256;
    u32 rb = (((a & 0x00FF00FFU) * it) + ((b & 0x00FF00FFU) * t256)) >> 8;
    u32 g  = (((a & 0x0000FF00U) * it) + ((b & 0x0000FF00U) * t256)) >> 8;
    return 0xFF000000U | (rb & 0x00FF00FFU) | (g & 0x0000FF00U);
}

static void refresh_input_badge(void) {
    char buf[512];
    g_memset(buf, 0, sizeof(buf));
    i64 n = sys_diag_text(INIT_CAP_SYSINFO, OLIVE_DIAG_INPUT, buf, sizeof(buf));
    if (n <= 0) return;
    bool has_ps2 = false, has_usb = false, has_i2c = false;
    for (i64 i = 0; i + 4 < n; i++) {
        if (buf[i] == '[' && buf[i + 1] == 'P' && buf[i + 2] == 'S') has_ps2 = true;
        if (buf[i] == '[' && buf[i + 1] == 'U' && buf[i + 2] == 'S') has_usb = true;
        if (buf[i] == '[' && buf[i + 1] == 'I' && buf[i + 2] == '2') has_i2c = true;
    }
    if (has_i2c && has_usb) g_strcpy_lim(g_input_badge, "I2C + USB", sizeof(g_input_badge));
    else if (has_i2c) g_strcpy_lim(g_input_badge, "I2C-HID", sizeof(g_input_badge));
    else if (has_ps2 && has_usb) g_strcpy_lim(g_input_badge, "PS/2 + USB", sizeof(g_input_badge));
    else if (has_usb) g_strcpy_lim(g_input_badge, "USB HID", sizeof(g_input_badge));
    else if (has_ps2) g_strcpy_lim(g_input_badge, "PS/2", sizeof(g_input_badge));
}

static Rect dock_rect(void) {
    i32 items = APP_COUNT + 1; /* 7 apps + divider + power */
    i32 w = DOCK_PAD * 2 + items * DOCK_ICON_SZ + (items - 1) * DOCK_GAP + 16;
    i32 x = ((i32)g_fb_w - w) / 2;
    i32 y = (i32)g_fb_h - DOCK_H - DOCK_MARGIN_B;
    return (Rect){ x, y, w, DOCK_H };
}

static Rect dock_item_rect(int idx) {
    Rect d = dock_rect();
    i32 extra = (idx == APP_COUNT) ? 16 : 0;
    i32 x = d.x + DOCK_PAD + idx * (DOCK_ICON_SZ + DOCK_GAP) + extra;
    i32 y = d.y + (DOCK_H - DOCK_ICON_SZ) / 2 - 2;
    return (Rect){ x, y, DOCK_ICON_SZ, DOCK_ICON_SZ };
}

static Rect dock_redraw_rect(void) {
    Rect d = dock_rect();
    return (Rect){ d.x - 36, d.y - 68, d.w + 72, d.h + 84 };
}

static Rect menubar_theme_btn_rect(void) {
    return (Rect){ (i32)g_fb_w - 68, 4, 26, 22 };
}

static Rect menubar_power_btn_rect(void) {
    return (Rect){ (i32)g_fb_w - 36, 4, 26, 22 };
}

static Rect menubar_net_pill_rect(void) {
    i32 ilw = gfx_text_w(&g_font_ui12, g_input_badge);
    i32 ix = (i32)g_fb_w - 82 - ilw - 14;
    return (Rect){ ix - 140, 4, 132, 22 };
}

static Rect power_menu_rect(void) {
    return (Rect){ (i32)g_fb_w - 180, MENUBAR_H + 6, 170, 12 + 2 * 36 };
}

static Rect theme_menu_rect(void) {
    return (Rect){ (i32)g_fb_w - 252, MENUBAR_H + 6, 212, 12 + (THEME_COUNT + 1) * 34 };
}

static Rect ctx_menu_rect(void) {
    return (Rect){ g_ctx_x, g_ctx_y, 214, 12 + 6 * 32 };
}

static Rect snap_rect_for_zone(int zone) {
    i32 top = MENUBAR_H + 10;
    i32 bot = (i32)g_fb_h - DOCK_H - DOCK_MARGIN_B - 10;
    i32 h = bot - top;
    if (zone == 1) return (Rect){ 12, top, ((i32)g_fb_w - 32) / 2, h };
    if (zone == 2) return (Rect){ 12 + ((i32)g_fb_w - 32) / 2 + 8, top, ((i32)g_fb_w - 32) / 2, h };
    return (Rect){ 12, top, (i32)g_fb_w - 24, h };
}

void wm_request_redraw(void) {
    g_dirty_all = true;
}

void wm_request_redraw_rect(Rect r) {
    if (g_dirty_all) return;
    g_dirty_rect = rect_union(g_dirty_rect, r);
}

void wm_show_toast(const char *msg) {
    g_strcpy_lim(g_toast, msg, sizeof(g_toast));
    u64 now = sys_get_time_ns();
    g_toast_start_ns = now;
    g_toast_until_ns = now + 2200000000ULL;
    g_dirty_all = true;
}

void wm_open_power_menu(bool open) {
    g_power_menu = open;
    if (open) { g_theme_menu = false; g_ctx_menu = false; }
    g_dirty_all = true;
}

void wm_open_theme_menu(bool open) {
    g_theme_menu = open;
    if (open) { g_power_menu = false; g_ctx_menu = false; }
    g_dirty_all = true;
}

void wm_get_cursor(i32 *x, i32 *y, u32 *btns) {
    if (x) *x = g_cur_x;
    if (y) *y = g_cur_y;
    if (btns) *btns = g_cur_btns;
}

u64 wm_get_event_counts(u64 *out_moves, u64 *out_clicks) {
    if (out_moves) *out_moves = g_evt_moves;
    if (out_clicks) *out_clicks = g_evt_clicks;
    return g_evt_moves + g_evt_clicks;
}

void wm_get_perf_stats(WmPerfStats *out) {
    if (out) *out = g_perf;
}

int wm_get_wallpaper(void) {
    return g_cur_wp;
}

static bool ensure_wp_target_buf(void) {
    usize px = (usize)g_fb_w * (usize)g_fb_h;
    if (g_wp_target_buf && g_wp_target_px == px) return true;
    i64 vmo = sys_vmo_create(px * 4);
    if (vmo <= 0) return false;
    u64 va = 0;
    if (sys_vmo_map((u32)vmo, 0, VMO_PROT_READ | VMO_PROT_WRITE, &va) != OLIVE_OK) {
        sys_cap_close((u32)vmo);
        return false;
    }
    g_wp_target_buf = (u32 *)va;
    g_wp_target_px = px;
    return true;
}

static void apply_wallpaper_immediate(int idx) {
    if (wp_count() > 0 && idx >= 0 && idx < wp_count()) {
        if (wp_decode_to(idx, g_wallpaper, g_fb_w, g_fb_h)) {
            g_cur_wp = idx;
            gfx_build_blur();
            return;
        }
    }
    gfx_build_wallpaper(g_th);
}

void wm_set_wallpaper(int idx) {
    if (wp_count() <= 0 || idx < 0 || idx >= wp_count()) {
        gfx_build_wallpaper(g_th);
        g_dirty_all = true;
        return;
    }
    if (idx == g_cur_wp && !g_wp_fading) return;

    const OliveWpEntry *meta = wp_meta(idx);
    if (g_wp_prev && ensure_wp_target_buf()) {
        if (!wp_decode_to(idx, g_wp_target_buf, g_fb_w, g_fb_h)) return;
        g_memcpy(g_wp_prev, g_wallpaper, g_wp_target_px * 4);
        g_cur_wp = idx;
        g_wp_fading = true;
        g_wp_fade_start_ns = sys_get_time_ns();
        /* Immediately update blur to target so glass shifts harmoniously during fade */
        g_memcpy(g_wallpaper, g_wp_target_buf, g_wp_target_px * 4);
        gfx_build_blur();
        g_memcpy(g_wallpaper, g_wp_prev, g_wp_target_px * 4);
    } else {
        apply_wallpaper_immediate(idx);
    }
    if (meta) wm_show_toast(meta->name);
    g_dirty_all = true;
}

void wm_set_theme(ThemeId id) {
    if (id >= THEME_COUNT) return;
    g_theme_id = id;
    g_th = &g_themes[id];
    int def_wp = (int)g_th->default_wp;
    if (wp_count() > 0 && def_wp < wp_count()) {
        wm_set_wallpaper(def_wp);
    } else {
        gfx_build_wallpaper(g_th);
    }
    wm_show_toast(g_th->name);
    g_dirty_all = true;
}

void wm_play_bootsplash(void) {
    if (g_wp_prev) {
        g_cur_saved = false;
        bootsplash_play(false);
        g_dirty_all = true;
    }
}

void wm_focus_app(AppId id) {
    if (id >= APP_COUNT) return;
    g_wins[id].z_order = g_next_z++;
    g_focused = id;
    g_dirty_all = true;
}

void wm_open_app(AppId id) {
    if (id >= APP_COUNT) return;
    Window *w = &g_wins[id];
    if (!w->open || w->minimized) {
        w->open = true;
        w->minimized = false;
        w->open_anim = 0.78f;
        w->open_vel = 0.0f;
    }
    wm_focus_app(id);
    if (id == APP_FILES) app_files_refresh();
}

static void layout_default_windows(void) {
    i32 sw = (i32)g_fb_w;
    i32 sh = (i32)g_fb_h;
    i32 work_top = MENUBAR_H + 22;
    i32 work_bot = sh - DOCK_H - DOCK_MARGIN_B - 24;
    i32 work_h = work_bot - work_top;
    if (work_h < 340) work_h = 340;

    /* Airy editorial default: single crisp frosted Terminal so >45% of
     * the Ancient Olive Grove wallpaper breathes openly around it. */
    i32 term_w = (sw * 54) / 100;
    i32 term_h = (work_h * 76) / 100;
    if (term_w < 540) term_w = 540;
    if (term_h < 380) term_h = 380;
    i32 term_x = sw >= 1100 ? 64 : 24;
    i32 term_y = work_top + (work_h - term_h) / 2 - 10;

    g_wins[APP_TERMINAL] = (Window){
        .id = APP_TERMINAL,
        .title = "Terminal",
        .subtitle = "olive-sh",
        .rect = { term_x, term_y, term_w, term_h },
        .target_rect = { term_x, term_y, term_w, term_h },
        .open = true,
        .open_anim = 1.0f,
        .min_w = 400, .min_h = 280,
        .z_order = 2,
        .vt = app_terminal_vtable(),
    };
    g_wins[APP_MONITOR] = (Window){
        .id = APP_MONITOR,
        .title = "System Monitor",
        .subtitle = "live",
        .rect = { sw - 468, work_top + 6, 434, work_h - 12 },
        .target_rect = { sw - 468, work_top + 6, 434, work_h - 12 },
        .open = false,
        .open_anim = 1.0f,
        .min_w = 340, .min_h = 300,
        .z_order = 1,
        .vt = app_monitor_vtable(),
    };
    g_wins[APP_FILES] = (Window){
        .id = APP_FILES,
        .title = "Files",
        .subtitle = "ramfs",
        .rect = { (sw - 700) / 2, work_top + 28, 700, 456 },
        .target_rect = { (sw - 700) / 2, work_top + 28, 700, 456 },
        .open = false,
        .open_anim = 1.0f,
        .min_w = 460, .min_h = 300,
        .z_order = 0,
        .vt = app_files_vtable(),
    };
    g_wins[APP_NOTES] = (Window){
        .id = APP_NOTES,
        .title = "Notes",
        .subtitle = "NOTES.TXT",
        .rect = { 96, work_top + 48, 560, 432 },
        .target_rect = { 96, work_top + 48, 560, 432 },
        .open = false,
        .open_anim = 1.0f,
        .min_w = 380, .min_h = 280,
        .z_order = 0,
        .vt = app_notes_vtable(),
    };
    g_wins[APP_CALC] = (Window){
        .id = APP_CALC,
        .title = "Calculator",
        .subtitle = "",
        .rect = { sw - 344, work_top + 56, 304, 436 },
        .target_rect = { sw - 344, work_top + 56, 304, 436 },
        .open = false,
        .open_anim = 1.0f,
        .min_w = 270, .min_h = 390,
        .z_order = 0,
        .vt = app_calc_vtable(),
    };
    i32 bw = sw >= 1000 ? 920 : sw - 40;
    i32 bh = sh >= 720 ? 592 : sh - 130;
    g_wins[APP_BROWSER] = (Window){
        .id = APP_BROWSER,
        .title = "Olive Browser",
        .subtitle = "TLS 1.3",
        .rect = { (sw - bw) / 2, work_top + 10, bw, bh },
        .target_rect = { (sw - bw) / 2, work_top + 10, bw, bh },
        .open = false,
        .open_anim = 1.0f,
        .min_w = 560, .min_h = 380,
        .z_order = 0,
        .vt = app_browser_vtable(),
    };
    i32 aw = sw >= 1000 ? 840 : sw - 48;
    i32 ah = sh >= 720 ? 600 : sh - 136;
    g_wins[APP_APPEARANCE] = (Window){
        .id = APP_APPEARANCE,
        .title = "Appearance Studio",
        .subtitle = "themes & walls",
        .rect = { (sw - aw) / 2, work_top + 8, aw, ah },
        .target_rect = { (sw - aw) / 2, work_top + 8, aw, ah },
        .open = false,
        .open_anim = 1.0f,
        .min_w = 640, .min_h = 460,
        .z_order = 0,
        .vt = app_appearance_vtable(),
    };
}

void wm_init(void) {
    g_cur_x = (i32)g_fb_w / 2;
    g_cur_y = (i32)g_fb_h / 2;
    g_cur_btns = 0;
    g_cur_saved = false;
    g_last_tick_ns = sys_get_time_ns();
    g_perf_win_ns = g_last_tick_ns;

    apply_wallpaper_immediate((int)g_th->default_wp);

    app_terminal_init();
    app_monitor_init();
    app_files_init();
    app_notes_init();
    app_calc_init();
    app_browser_init();
    app_appearance_init();

    layout_default_windows();
    refresh_input_badge();
    for (int i = 0; i <= APP_COUNT; i++) s_dock_scale[i] = 1.0f;
    g_focused = APP_TERMINAL;
    g_dirty_all = true;
}

static void animate_window_to(Window *w, Rect target) {
    w->target_rect = target;
    w->animating_rect = true;
    g_dirty_all = true;
}

static void toggle_maximize(Window *w) {
    if (!w->maximized) {
        w->restore_rect = w->rect;
        w->maximized = true;
        animate_window_to(w, snap_rect_for_zone(3));
    } else {
        w->maximized = false;
        animate_window_to(w, w->restore_rect);
    }
}

static Window *top_window_at(i32 px, i32 py) {
    Window *best = NULL;
    for (int i = 0; i < APP_COUNT; i++) {
        Window *w = &g_wins[i];
        if (!w->open || w->minimized) continue;
        if (pt_in_rect(px, py, w->rect)) {
            if (!best || w->z_order > best->z_order) best = w;
        }
    }
    return best;
}

static int hit_win_ctrl(const Window *w, i32 px, i32 py) {
    i32 cy = w->rect.y + TITLEBAR_H / 2;
    for (int i = 0; i < 3; i++) {
        i32 cx = w->rect.x + 20 + i * 20;
        i32 dx = px - cx, dy = py - cy;
        if (dx * dx + dy * dy <= 8 * 8) return i + 1;
    }
    return 0;
}

static void cycle_focus_next(void) {
    for (int step = 1; step <= APP_COUNT; step++) {
        AppId cand = (AppId)((g_focused + step) % APP_COUNT);
        if (g_wins[cand].open && !g_wins[cand].minimized) {
            wm_focus_app(cand);
            return;
        }
    }
}

bool wm_is_animating(void) {
    if (g_wp_fading) return true;
    if (g_toast_until_ns != 0) return true;
    for (int i = 0; i < APP_COUNT; i++) {
        if (g_wins[i].dragging || g_wins[i].resizing || g_wins[i].animating_rect) return true;
        if (g_wins[i].open && g_wins[i].open_anim < 0.998f) return true;
    }
    for (int i = 0; i <= APP_COUNT; i++) {
        float target = 1.0f;
        if (g_hover_dock >= 0) {
            Rect ir = dock_item_rect(i);
            i32 cx = ir.x + DOCK_ICON_SZ / 2;
            float dist = wm_absf((float)(g_cur_x - cx)) / 68.0f;
            target = 1.0f + 0.24f * wm_expf_neg(dist * dist * 1.4f);
        }
        if (wm_absf(target - s_dock_scale[i]) > 0.004f) return true;
    }
    return false;
}

void wm_handle_event(const OliveInputEvent *ev) {
    if (ev->type == OLIVE_EVT_MOUSE_MOVE) {
        g_cur_x = ev->x;
        g_cur_y = ev->y;
        g_evt_moves++;

        /* Dragging or resizing window */
        for (int i = 0; i < APP_COUNT; i++) {
            Window *w = &g_wins[i];
            if (w->dragging) {
                w->animating_rect = false;
                w->rect.x = ev->x - w->drag_ox;
                w->rect.y = ev->y - w->drag_oy;
                if (w->rect.y < MENUBAR_H) w->rect.y = MENUBAR_H;
                if (w->rect.y > (i32)g_fb_h - 48) w->rect.y = (i32)g_fb_h - 48;
                if (w->rect.x < -w->rect.w + 80) w->rect.x = -w->rect.w + 80;
                if (w->rect.x > (i32)g_fb_w - 80) w->rect.x = (i32)g_fb_w - 80;
                w->target_rect = w->rect;

                int zone = 0;
                if (ev->x <= 8) zone = 1;
                else if (ev->x >= (i32)g_fb_w - 8) zone = 2;
                else if (ev->y <= MENUBAR_H + 4) zone = 3;
                g_snap_zone = zone;
                g_dirty_all = true;
                return;
            }
            if (w->resizing) {
                w->animating_rect = false;
                i32 nw = w->resize_sw + (ev->x - w->resize_mx);
                i32 nh = w->resize_sh + (ev->y - w->resize_my);
                if (nw < w->min_w) nw = w->min_w;
                if (nh < w->min_h) nh = w->min_h;
                if (nw > (i32)g_fb_w - 20) nw = (i32)g_fb_w - 20;
                if (nh > (i32)g_fb_h - MENUBAR_H - 20) nh = (i32)g_fb_h - MENUBAR_H - 20;
                w->rect.w = nw;
                w->rect.h = nh;
                w->target_rect = w->rect;
                g_dirty_all = true;
                return;
            }
        }

        bool need_scene = false;

        /* Dock hover band */
        Rect dzone = dock_rect();
        dzone.x -= 16; dzone.w += 32; dzone.y -= 18; dzone.h += 24;
        int new_dock = -1;
        if (pt_in_rect(ev->x, ev->y, dzone)) {
            i32 best_d = 9999;
            for (int i = 0; i <= APP_COUNT; i++) {
                Rect ir = dock_item_rect(i);
                i32 cx = ir.x + DOCK_ICON_SZ / 2;
                i32 d = ev->x > cx ? ev->x - cx : cx - ev->x;
                if (d < best_d) { best_d = d; new_dock = i; }
            }
        }
        if (new_dock != g_hover_dock || g_hover_dock >= 0) {
            g_hover_dock = new_dock;
            wm_request_redraw_rect(dock_redraw_rect());
            need_scene = true;
        }

        /* Hover states on open menus */
        int hmi = -1;
        if (g_power_menu && pt_in_rect(ev->x, ev->y, power_menu_rect())) {
            hmi = (ev->y - power_menu_rect().y - 6) / 36;
        } else if (g_theme_menu && pt_in_rect(ev->x, ev->y, theme_menu_rect())) {
            hmi = (ev->y - theme_menu_rect().y - 6) / 34;
        } else if (g_ctx_menu && pt_in_rect(ev->x, ev->y, ctx_menu_rect())) {
            hmi = (ev->y - ctx_menu_rect().y - 6) / 32;
        }
        if (hmi != g_hover_menu_idx) {
            g_hover_menu_idx = hmi;
            need_scene = true;
            g_dirty_all = true;
        }

        /* Hover state on window traffic lights */
        for (int i = 0; i < APP_COUNT; i++) {
            Window *w = &g_wins[i];
            if (!w->open || w->minimized) continue;
            u8 hc = (u8)hit_win_ctrl(w, ev->x, ev->y);
            if (hc != w->hover_ctrl) {
                w->hover_ctrl = hc;
                wm_request_redraw_rect((Rect){ w->rect.x, w->rect.y, 120, TITLEBAR_H + 4 });
                need_scene = true;
            }
        }

        /* Forward hover moves to top window content (only dirty window if needed) */
        Window *tw = top_window_at(ev->x, ev->y);
        if (tw && tw->vt && tw->vt->on_mouse) {
            Rect cr = { tw->rect.x, tw->rect.y + TITLEBAR_H, tw->rect.w, tw->rect.h - TITLEBAR_H };
            if (pt_in_rect(ev->x, ev->y, cr)) {
                tw->vt->on_mouse(tw, ev->x - cr.x, ev->y - cr.y, ev->dx, ev->dy, ev->buttons,
                                 OLIVE_EVT_MOUSE_MOVE, 0, false);
                if (tw->id == APP_MONITOR || tw->id == APP_APPEARANCE || tw->id == APP_CALC ||
                    tw->id == APP_FILES || tw->id == APP_BROWSER) {
                    wm_request_redraw_rect(tw->rect);
                    need_scene = true;
                }
            }
        }

        /* Pure pointer movement uses instant cursor-under blit (<0.05 ms!) */
        if (!need_scene && !g_dirty_all && g_dirty_rect.w <= 0) {
            g_dirty_cursor_only = true;
        }
        return;
    }

    if (ev->type == OLIVE_EVT_MOUSE_BTN) {
        bool pressed = (ev->mods != 0);
        g_cur_x = ev->x;
        g_cur_y = ev->y;
        g_cur_btns = ev->buttons;
        if (pressed) g_evt_clicks++;

        if (!pressed) {
            for (int i = 0; i < APP_COUNT; i++) {
                Window *w = &g_wins[i];
                if (w->dragging && g_snap_zone > 0) {
                    w->restore_rect = w->rect;
                    w->maximized = (g_snap_zone == 3);
                    animate_window_to(w, snap_rect_for_zone(g_snap_zone));
                }
                w->dragging = false;
                w->resizing = false;
            }
            if (g_snap_zone != 0) { g_snap_zone = 0; g_dirty_all = true; }
            return;
        }

        if (g_power_menu) {
            Rect pr = power_menu_rect();
            if (pt_in_rect(ev->x, ev->y, pr)) {
                int idx = (ev->y - pr.y - 6) / 36;
                g_power_menu = false;
                if (idx == 0) {
                    app_terminal_print("\n[system] rebooting...\n");
                    wm_render();
                    sys_reboot(INIT_CAP_SYSINFO);
                } else if (idx == 1) {
                    app_terminal_print("\n[system] shutting down...\n");
                    wm_render();
                    sys_poweroff(INIT_CAP_SYSINFO);
                }
                g_dirty_all = true;
                return;
            }
            g_power_menu = false;
            g_dirty_all = true;
        }
        if (g_theme_menu) {
            Rect tr = theme_menu_rect();
            if (pt_in_rect(ev->x, ev->y, tr)) {
                int idx = (ev->y - tr.y - 6) / 34;
                g_theme_menu = false;
                if (idx >= 0 && idx < THEME_COUNT) wm_set_theme((ThemeId)idx);
                else if (idx == THEME_COUNT) wm_open_app(APP_APPEARANCE);
                return;
            }
            g_theme_menu = false;
            g_dirty_all = true;
        }
        if (g_ctx_menu) {
            Rect cr = ctx_menu_rect();
            if (pt_in_rect(ev->x, ev->y, cr)) {
                int idx = (ev->y - cr.y - 6) / 32;
                g_ctx_menu = false;
                if (idx == 0) wm_open_app(APP_TERMINAL);
                else if (idx == 1) wm_open_app(APP_BROWSER);
                else if (idx == 2) wm_open_app(APP_FILES);
                else if (idx == 3) wm_open_app(APP_NOTES);
                else if (idx == 4) wm_open_app(APP_APPEARANCE);
                else if (idx == 5) wm_set_theme((ThemeId)((g_theme_id + 1) % THEME_COUNT));
                g_dirty_all = true;
                return;
            }
            g_ctx_menu = false;
            g_dirty_all = true;
        }

        if (ev->y < MENUBAR_H) {
            if (pt_in_rect(ev->x, ev->y, menubar_power_btn_rect())) {
                wm_open_power_menu(!g_power_menu);
                return;
            }
            if (pt_in_rect(ev->x, ev->y, menubar_theme_btn_rect())) {
                wm_open_theme_menu(!g_theme_menu);
                return;
            }
            if (pt_in_rect(ev->x, ev->y, menubar_net_pill_rect())) {
                wm_open_app(APP_BROWSER);
                app_browser_navigate("olive://network");
                return;
            }
            return;
        }

        if (pt_in_rect(ev->x, ev->y, dock_rect())) {
            for (int i = 0; i <= APP_COUNT; i++) {
                Rect ir = dock_item_rect(i);
                ir.x -= 4; ir.w += 8; ir.y -= 6; ir.h += 12;
                if (pt_in_rect(ev->x, ev->y, ir)) {
                    if (i == APP_COUNT) {
                        wm_open_power_menu(true);
                    } else {
                        Window *dw = &g_wins[i];
                        if (dw->open && !dw->minimized && g_focused == (AppId)i) {
                            dw->minimized = true;
                        } else {
                            wm_open_app((AppId)i);
                        }
                        g_dirty_all = true;
                    }
                    return;
                }
            }
            return;
        }

        Window *w = top_window_at(ev->x, ev->y);
        if (w) {
            wm_focus_app(w->id);

            Rect grip = { w->rect.x + w->rect.w - 18, w->rect.y + w->rect.h - 18, 18, 18 };
            if (!w->maximized && pt_in_rect(ev->x, ev->y, grip)) {
                w->resizing = true;
                w->resize_sw = w->rect.w;
                w->resize_sh = w->rect.h;
                w->resize_mx = ev->x;
                w->resize_my = ev->y;
                return;
            }

            if (ev->y < w->rect.y + TITLEBAR_H) {
                int ctrl = hit_win_ctrl(w, ev->x, ev->y);
                if (ctrl == 1) { w->open = false; g_dirty_all = true; return; }
                if (ctrl == 2) { w->minimized = true; g_dirty_all = true; return; }
                if (ctrl == 3) { toggle_maximize(w); return; }

                u64 now = sys_get_time_ns();
                if (g_last_title_click_app == w->id && (now - g_last_title_click_ns) < 350000000ULL) {
                    toggle_maximize(w);
                    g_last_title_click_ns = 0;
                    return;
                }
                g_last_title_click_app = w->id;
                g_last_title_click_ns = now;

                if (!w->maximized) {
                    w->dragging = true;
                    w->drag_ox = ev->x - w->rect.x;
                    w->drag_oy = ev->y - w->rect.y;
                }
                return;
            }

            if (w->vt && w->vt->on_mouse) {
                Rect cr = { w->rect.x, w->rect.y + TITLEBAR_H, w->rect.w, w->rect.h - TITLEBAR_H };
                w->vt->on_mouse(w, ev->x - cr.x, ev->y - cr.y, 0, 0, ev->buttons,
                                OLIVE_EVT_MOUSE_BTN, ev->code, true);
                wm_request_redraw_rect(w->rect);
            }
            return;
        }

        if (ev->code == OLIVE_BTN_RIGHT) {
            Rect cm = ctx_menu_rect();
            g_ctx_x = ev->x;
            g_ctx_y = ev->y;
            if (g_ctx_x + cm.w + 8 > (i32)g_fb_w) g_ctx_x = (i32)g_fb_w - cm.w - 8;
            if (g_ctx_y + cm.h + 8 > (i32)g_fb_h - DOCK_H - DOCK_MARGIN_B) {
                g_ctx_y = (i32)g_fb_h - DOCK_H - DOCK_MARGIN_B - cm.h - 8;
            }
            g_ctx_menu = true;
            g_dirty_all = true;
        }
        return;
    }

    if (ev->type == OLIVE_EVT_MOUSE_SCROLL) {
        Window *w = top_window_at(g_cur_x, g_cur_y);
        if (w && w->vt && w->vt->on_scroll) {
            w->vt->on_scroll(w, ev->dy);
            wm_request_redraw_rect(w->rect);
        }
        return;
    }

    if (ev->type == OLIVE_EVT_KEY_DOWN) {
        if ((ev->mods & OLIVE_MOD_ALT) && ev->code == OLIVE_KEY_TAB) {
            cycle_focus_next();
            return;
        }
        if (ev->mods & OLIVE_MOD_ALT) {
            if (ev->code >= '1' && ev->code <= '7') {
                wm_open_app((AppId)(ev->code - '1'));
                return;
            }
            if (ev->code == 't' || ev->code == 'T') {
                wm_set_theme((ThemeId)((g_theme_id + 1) % THEME_COUNT));
                return;
            }
            if (ev->code == 'p' || ev->code == 'P') {
                wm_open_power_menu(!g_power_menu);
                return;
            }
        }
        if (ev->code == OLIVE_KEY_ESC && (g_power_menu || g_theme_menu || g_ctx_menu)) {
            g_power_menu = g_theme_menu = g_ctx_menu = false;
            g_dirty_all = true;
            return;
        }
        Window *fw = &g_wins[g_focused];
        if (fw->open && !fw->minimized && fw->vt && fw->vt->on_key) {
            fw->vt->on_key(fw, ev->code, ev->mods);
            wm_request_redraw_rect(fw->rect);
        }
    }
}

void wm_tick(u64 now_ns) {
    float dt = (float)(now_ns - g_last_tick_ns) / 1000000000.0f;
    g_last_tick_ns = now_ns;
    if (dt < 0.001f) dt = 0.001f;
    if (dt > 0.08f) dt = 0.08f;

    u64 sec = (now_ns - g_boot_ns) / 1000000000ULL;
    if (sec != g_last_sec) {
        g_last_sec = sec;
        sys_sysinfo(INIT_CAP_SYSINFO, &g_sysinfo);
        if (g_has_netd && (sec % 2 == 0)) netd_get_status(&g_net_status);
        /* Only repaint menubar strip for clock tick! */
        wm_request_redraw_rect((Rect){ 0, 0, (i32)g_fb_w, MENUBAR_H + 2 });
    }

    /* Update rolling 1-second FPS telemetry */
    if (now_ns - g_perf_win_ns >= 1000000000ULL) {
        g_perf.fps = g_perf_frames_sec;
        g_perf_frames_sec = 0;
        g_perf_win_ns = now_ns;
    }

    /* Wallpaper smooth 320ms crossfade */
    if (g_wp_fading && g_wp_prev && g_wp_target_buf) {
        float t = (float)(now_ns - g_wp_fade_start_ns) / 320000000.0f;
        if (t >= 1.0f) {
            g_memcpy(g_wallpaper, g_wp_target_buf, g_wp_target_px * 4);
            g_wp_fading = false;
        } else {
            float e = 1.0f - (1.0f - t) * (1.0f - t) * (1.0f - t);
            gfx_blend_wallpapers(g_wallpaper, g_wp_prev, g_wp_target_buf, (u32)(e * 256.0f), g_wp_target_px);
        }
        g_dirty_all = true;
    }

    /* Continuous Gaussian dock magnification wave */
    float k_dock = 1.0f - wm_expf_neg(dt * 18.0f);
    for (int i = 0; i <= APP_COUNT; i++) {
        float target = 1.0f;
        if (g_hover_dock >= 0) {
            Rect ir = dock_item_rect(i);
            i32 cx = ir.x + DOCK_ICON_SZ / 2;
            float dist = wm_absf((float)(g_cur_x - cx)) / 68.0f;
            target = 1.0f + 0.24f * wm_expf_neg(dist * dist * 1.4f);
        }
        float diff = target - s_dock_scale[i];
        if (wm_absf(diff) > 0.004f) {
            s_dock_scale[i] += diff * k_dock;
            wm_request_redraw_rect(dock_redraw_rect());
        } else {
            s_dock_scale[i] = target;
        }
    }

    /* Smooth window rect & pop-in spring animations */
    float k_win = 1.0f - wm_expf_neg(dt * 20.0f);
    for (int i = 0; i < APP_COUNT; i++) {
        Window *w = &g_wins[i];
        if (w->open && w->open_anim < 1.0f) {
            w->open_anim += (1.0f - w->open_anim) * k_win;
            if (w->open_anim > 0.996f) w->open_anim = 1.0f;
            g_dirty_all = true;
        }
        if (w->animating_rect) {
            i32 dx = w->target_rect.x - w->rect.x;
            i32 dy = w->target_rect.y - w->rect.y;
            i32 dw = w->target_rect.w - w->rect.w;
            i32 dh = w->target_rect.h - w->rect.h;
            if (dx > -2 && dx < 2 && dy > -2 && dy < 2 &&
                dw > -2 && dw < 2 && dh > -2 && dh < 2) {
                w->rect = w->target_rect;
                w->animating_rect = false;
            } else {
                w->rect.x += (i32)((float)dx * k_win);
                w->rect.y += (i32)((float)dy * k_win);
                w->rect.w += (i32)((float)dw * k_win);
                w->rect.h += (i32)((float)dh * k_win);
            }
            g_dirty_all = true;
        }
        if (w->open && !w->minimized && w->vt && w->vt->on_tick) {
            w->vt->on_tick(w, now_ns);
        }
    }

    if (g_toast_until_ns != 0 && now_ns > g_toast_until_ns) {
        g_toast_until_ns = 0;
        g_dirty_all = true;
    }
}

static void draw_menubar(void) {
    gfx_frost_rrect(0, 0, (i32)g_fb_w, MENUBAR_H, 0, g_th->glass_tint);
    gfx_hline(0, MENUBAR_H - 1, (i32)g_fb_w, g_th->border_subtle);
    if (!g_th->is_light) gfx_hline(0, MENUBAR_H, (i32)g_fb_w, ARGB(14, 255, 255, 255));

    /* Left: Olive mark + wordmark + focused app title + calm telemetry */
    gfx_draw_olive_logo_sz(18, MENUBAR_H / 2, 16, g_th->accent);
    i32 x = 34;
    x = gfx_draw_text(&g_font_ui15b, x, (MENUBAR_H - g_font_ui15b.line_height) / 2, "Olive", g_th->text_primary);
    x += 16;
    if (g_wins[g_focused].open) {
        x = gfx_draw_text(&g_font_ui14, x, (MENUBAR_H - g_font_ui14.line_height) / 2,
                          g_wins[g_focused].title, g_th->text_secondary);
        x += 18;
    }
    if (g_fb_w >= 960) {
        char info[56];
        usize p = 0;
        p += g_fmt_u64(info + p, sizeof(info) - p, g_sysinfo.cpu_count);
        g_append(info, &p, sizeof(info), "c  ");
        u64 total_mb = g_sysinfo.total_mem_bytes / (1024 * 1024);
        u64 used_mb = (g_sysinfo.total_mem_bytes - g_sysinfo.free_mem_bytes) / (1024 * 1024);
        p += g_fmt_u64(info + p, sizeof(info) - p, used_mb);
        g_append(info, &p, sizeof(info), "/");
        p += g_fmt_u64(info + p, sizeof(info) - p, total_mb);
        g_append(info, &p, sizeof(info), " MiB");
        gfx_draw_text(&g_font_ui12, x, (MENUBAR_H - g_font_ui12.line_height) / 2,
                      info, g_th->text_muted);
    }

    /* Center: Uptime clock */
    u64 secs = (sys_get_time_ns() - g_boot_ns) / 1000000000ULL;
    u64 mins = secs / 60;
    u64 hrs = mins / 60;
    char clk[32];
    usize cp = 0;
    if (hrs > 0) {
        if (hrs < 10) g_append(clk, &cp, sizeof(clk), "0");
        cp += g_fmt_u64(clk + cp, sizeof(clk) - cp, hrs);
        g_append(clk, &cp, sizeof(clk), ":");
    }
    u64 dm = mins % 60, ds = secs % 60;
    if (dm < 10) g_append(clk, &cp, sizeof(clk), "0");
    cp += g_fmt_u64(clk + cp, sizeof(clk) - cp, dm);
    g_append(clk, &cp, sizeof(clk), ":");
    if (ds < 10) g_append(clk, &cp, sizeof(clk), "0");
    cp += g_fmt_u64(clk + cp, sizeof(clk) - cp, ds);
    i32 lw = gfx_text_w(&g_font_ui15b, clk);
    gfx_draw_text(&g_font_ui15b, ((i32)g_fb_w - lw) / 2, (MENUBAR_H - g_font_ui15b.line_height) / 2,
                  clk, g_th->text_primary);

    /* Right: clickable Net/WiFi pill + Input badge + Theme button + Power button */
    i32 ilw = gfx_text_w(&g_font_ui12, g_input_badge);
    i32 ix = (i32)g_fb_w - 82 - ilw - 14;
    if (g_fb_w >= 1000 && g_has_netd) {
        Rect np = menubar_net_pill_rect();
        if (pt_in_rect(g_cur_x, g_cur_y, np)) {
            gfx_fill_rrect(np.x, np.y, np.w, np.h, 6, g_th->surface_hover);
        }
        char ip_s[24];
        if (g_net_status.dhcp_ok && g_net_status.ip) gui_fmt_ipv4(g_net_status.ip, ip_s, sizeof(ip_s));
        else if (g_net_status.has_nic) g_strcpy_lim(ip_s, "No DHCP", sizeof(ip_s));
        else g_strcpy_lim(ip_s, "No Link", sizeof(ip_s));
        i32 ipw = gfx_text_w(&g_font_ui12, ip_s);
        i32 ip_x = ix - ipw - 22;
        u32 net_col = g_net_status.dhcp_ok ? g_th->ok : g_th->warn;
        i32 gx = ip_x - 14, gy = MENUBAR_H / 2 + 5;
        gfx_draw_arc(gx, gy, 9, 2, 0.875f, 0.125f, net_col);
        gfx_draw_arc(gx, gy, 5, 2, 0.875f, 0.125f, net_col);
        gfx_fill_circle(gx, gy - 1, 2, net_col);
        gfx_draw_text(&g_font_ui12, ip_x, (MENUBAR_H - g_font_ui12.line_height) / 2,
                      ip_s, g_th->text_secondary);
    }
    gfx_fill_circle(ix, MENUBAR_H / 2, 3, g_th->ok);
    gfx_draw_text(&g_font_ui12, ix + 9, (MENUBAR_H - g_font_ui12.line_height) / 2,
                  g_input_badge, g_th->text_secondary);

    Rect tb = menubar_theme_btn_rect();
    if (g_theme_menu || pt_in_rect(g_cur_x, g_cur_y, tb)) {
        gfx_fill_rrect(tb.x, tb.y, tb.w, tb.h, 6, g_th->surface_hover);
    }
    gfx_fill_circle(tb.x + tb.w / 2, tb.y + tb.h / 2, 6, g_th->accent);
    gfx_stroke_circle(tb.x + tb.w / 2, tb.y + tb.h / 2, 6, g_th->border_light);

    Rect pb = menubar_power_btn_rect();
    if (g_power_menu || pt_in_rect(g_cur_x, g_cur_y, pb)) {
        gfx_fill_rrect(pb.x, pb.y, pb.w, pb.h, 6, ARGB(52, 239, 98, 92));
    }
    gfx_draw_power_icon(pb.x + pb.w / 2, pb.y + pb.h / 2,
                        g_power_menu ? g_th->danger : g_th->text_primary);
}

static void draw_window(Window *w) {
    bool active = (w->id == g_focused);
    Rect r = w->rect;

    /* Two-tier fast 9-slice Gaussian shadow */
    gfx_draw_shadow_ex(r.x, r.y, r.w, r.h, WIN_RADIUS, active ? 32 : 22,
                       active ? (g_th->is_light ? 62 : 108) : (g_th->is_light ? 38 : 66),
                       active ? 14 : 9);
    gfx_draw_shadow_ex(r.x, r.y, r.w, r.h, WIN_RADIUS, 5,
                       active ? (g_th->is_light ? 38 : 74) : (g_th->is_light ? 22 : 42), 2);

    /* Save 4 corner background patches so AA rounded mask clips apps cleanly */
    const i32 ps = WIN_RADIUS + 1;
    i32 qx[4] = { r.x, r.x + r.w - ps, r.x, r.x + r.w - ps };
    i32 qy[4] = { r.y, r.y, r.y + r.h - ps, r.y + r.h - ps };
    for (int q = 0; q < 4; q++) {
        for (i32 dy = 0; dy < ps; dy++) {
            i32 py = qy[q] + dy;
            for (i32 dx = 0; dx < ps; dx++) {
                i32 px = qx[q] + dx;
                i32 idx = dy * ps + dx;
                if (px >= 0 && py >= 0 && px < (i32)g_fb_w && py < (i32)g_fb_h) {
                    s_corner[q][idx] = g_backbuf[(usize)py * g_fb_w + px];
                    s_corner_valid[q][idx] = 1;
                } else {
                    s_corner_valid[q][idx] = 0;
                }
            }
        }
    }

    /* True frosted translucent glass window surface over blurred wallpaper */
    gfx_frost_rrect(r.x, r.y, r.w, r.h, WIN_RADIUS,
                    active ? g_th->win_glass : (g_th->win_glass & 0x00FFFFFFU) | (218U << 24));

    /* Unified frosted titlebar strip */
    Rect prev_clip = gfx_get_clip();
    gfx_set_clip(rect_intersect((Rect){ r.x, r.y, r.w, TITLEBAR_H }, prev_clip));
    gfx_fill_rrect_vgrad(r.x, r.y, r.w, TITLEBAR_H + WIN_RADIUS, WIN_RADIUS,
                         active ? g_th->title_top : g_th->win_title_idle,
                         active ? g_th->win_title_active : g_th->win_title_idle);
    gfx_set_clip(prev_clip);
    gfx_hline(r.x + 1, r.y + TITLEBAR_H - 1, r.w - 2, g_th->border_subtle);

    /* Refined traffic-light window controls */
    i32 cy = r.y + TITLEBAR_H / 2;
    u32 idle_dot = g_th->is_light ? RGB(204, 200, 192) : RGB(62, 66, 64);
    u32 cols[3] = {
        active ? RGB(242, 95, 87)  : idle_dot,
        active ? RGB(245, 190, 72) : idle_dot,
        active ? RGB(92, 204, 108) : idle_dot,
    };
    u32 hi_cols[3] = {
        ARGB(115, 255, 178, 170),
        ARGB(115, 255, 236, 168),
        ARGB(115, 176, 248, 186),
    };
    for (int i = 0; i < 3; i++) {
        i32 cx = r.x + 20 + i * 20;
        u32 fill = (w->hover_ctrl == i + 1)
                       ? (i == 0 ? RGB(255, 118, 110) : (i == 1 ? RGB(255, 208, 96) : RGB(118, 224, 130)))
                       : cols[i];
        gfx_fill_circle(cx, cy, 6, fill);
        if (active || w->hover_ctrl == i + 1) gfx_fill_circle(cx, cy - 2, 3, hi_cols[i]);
        gfx_stroke_circle(cx, cy, 6, ARGB(g_th->is_light ? 44 : 68, 0, 0, 0));
        if (w->hover_ctrl > 0) {
            u32 gc = ARGB(205, 24, 24, 24);
            if (i == 0) {
                gfx_draw_line(cx - 2, cy - 2, cx + 2, cy + 2, gc, 1);
                gfx_draw_line(cx + 2, cy - 2, cx - 2, cy + 2, gc, 1);
            } else if (i == 1) {
                gfx_hline(cx - 3, cy, 6, gc);
            } else {
                gfx_draw_line(cx - 2, cy + 2, cx + 2, cy - 2, gc, 1);
            }
        }
    }

    /* Clean centered title + quiet subtle subtitle (no heavy pill box) */
    i32 tw = gfx_text_w(&g_font_ui15b, w->title);
    i32 tx = r.x + (r.w - tw) / 2;
    gfx_draw_text(&g_font_ui15b, tx, r.y + (TITLEBAR_H - g_font_ui15b.line_height) / 2,
                  w->title, active ? g_th->text_primary : g_th->text_secondary);
    if (w->subtitle && w->subtitle[0]) {
        i32 sw = gfx_text_w(&g_font_ui12, w->subtitle);
        gfx_draw_text(&g_font_ui12, r.x + r.w - sw - 16,
                      r.y + (TITLEBAR_H - g_font_ui12.line_height) / 2,
                      w->subtitle, g_th->text_muted);
    }

    /* Content clipped cleanly inside window bounds */
    Rect content = rect_intersect((Rect){ r.x + 1, r.y + TITLEBAR_H, r.w - 2, r.h - TITLEBAR_H - 1 }, prev_clip);
    if (content.w > 0 && content.h > 0) {
        gfx_set_clip(content);
        if (w->vt && w->vt->draw) {
            w->vt->draw(w, r.x + 1, r.y + TITLEBAR_H, r.w - 2, r.h - TITLEBAR_H - 1);
        }
        gfx_set_clip(prev_clip);
    }

    /* Crisp dual-rim border + top specular highlight */
    gfx_stroke_rrect(r.x, r.y, r.w, r.h, WIN_RADIUS, active ? g_th->win_border : g_th->border_subtle);
    gfx_hline(r.x + WIN_RADIUS, r.y, r.w - 2 * WIN_RADIUS,
              active ? g_th->glass_hi : g_th->border_subtle);

    /* Apply exact AA rounded corner mask over all 4 corners */
    float fcx = (float)r.x + (float)r.w * 0.5f;
    float fcy = (float)r.y + (float)r.h * 0.5f;
    float hw = (float)r.w * 0.5f;
    float hh = (float)r.h * 0.5f;
    float fr = (float)WIN_RADIUS;
    for (int q = 0; q < 4; q++) {
        for (i32 dy = 0; dy < ps; dy++) {
            i32 py = qy[q] + dy;
            float fy = (float)py + 0.5f;
            for (i32 dx = 0; dx < ps; dx++) {
                i32 idx = dy * ps + dx;
                if (!s_corner_valid[q][idx]) continue;
                i32 px = qx[q] + dx;
                float fx = (float)px + 0.5f;
                float qpx = (fx > fcx ? fx - fcx : fcx - fx) - (hw - fr);
                float qpy = (fy > fcy ? fy - fcy : fcy - fy) - (hh - fr);
                float ox = qpx > 0.0f ? qpx : 0.0f;
                float oy = qpy > 0.0f ? qpy : 0.0f;
                float ins = qpx > qpy ? qpx : qpy;
                if (ins > 0.0f) ins = 0.0f;
                float d = wm_sqrtf(ox * ox + oy * oy) + ins - fr;
                float cov = 0.5f - d;
                if (cov < 0.0f) cov = 0.0f;
                if (cov < 1.0f) {
                    u32 t = (u32)(cov * 256.0f);
                    u32 *dst = &g_backbuf[(usize)py * g_fb_w + px];
                    *dst = (t == 0) ? s_corner[q][idx] : wm_lerp_rgb(s_corner[q][idx], *dst, t);
                }
            }
        }
    }

    if (!w->maximized && active) {
        gfx_draw_line_aa(r.x + r.w - 11, r.y + r.h - 4, r.x + r.w - 4, r.y + r.h - 11, g_th->border_light);
        gfx_draw_line_aa(r.x + r.w - 7,  r.y + r.h - 4, r.x + r.w - 4, r.y + r.h - 7,  g_th->border_light);
    }
}

static void draw_dock(void) {
    static const char *labels[APP_COUNT + 1] = {
        "Terminal", "Monitor", "Files", "Notes", "Calculator", "Browser", "Appearance", "Power"
    };
    Rect d = dock_rect();
    gfx_draw_shadow_ex(d.x, d.y, d.w, d.h, DOCK_RADIUS, 24, g_th->is_light ? 52 : 96, 10);
    gfx_draw_frost_panel(d.x, d.y, d.w, d.h, DOCK_RADIUS, g_th->glass_tint);

    i32 hov_top = d.y;
    i32 hov_cx = d.x;

    for (int i = 0; i < APP_COUNT; i++) {
        Rect ir = dock_item_rect(i);
        float sc = s_dock_scale[i];
        i32 sz = (i32)((float)DOCK_ICON_SZ * sc);
        i32 cx_slot = ir.x + DOCK_ICON_SZ / 2;
        i32 ix = cx_slot - sz / 2;
        i32 iy = (ir.y + DOCK_ICON_SZ) - sz;
        if (sc > 1.04f) {
            gfx_draw_shadow_ex(ix, iy, sz, sz, (i32)((float)sz * 0.26f), 10, g_th->is_light ? 44 : 78, 5);
        }
        gfx_draw_app_icon((AppId)i, ix, iy, sz);

        if (g_hover_dock == i) { hov_top = iy; hov_cx = cx_slot; }

        if (g_wins[i].open) {
            bool is_f = (g_focused == (AppId)i && !g_wins[i].minimized);
            if (is_f) {
                gfx_fill_rrect(cx_slot - 6, d.y + d.h - 7, 12, 3, 2, g_th->accent);
            } else {
                gfx_fill_circle(cx_slot, d.y + d.h - 6, 2, g_th->text_muted);
            }
        }
    }

    Rect pr = dock_item_rect(APP_COUNT);
    gfx_vline(pr.x - 13, d.y + 14, d.h - 28, g_th->border_subtle);
    float psc = s_dock_scale[APP_COUNT];
    i32 psz = (i32)((float)DOCK_ICON_SZ * psc);
    i32 pcx = pr.x + DOCK_ICON_SZ / 2;
    i32 pix = pcx - psz / 2;
    i32 piy = (pr.y + DOCK_ICON_SZ) - psz;
    if (psc > 1.04f) {
        gfx_draw_shadow_ex(pix, piy, psz, psz, (i32)((float)psz * 0.26f), 10, g_th->is_light ? 44 : 78, 5);
    }
    gfx_draw_dock_power_icon(pix, piy, psz);
    if (g_hover_dock == APP_COUNT) { hov_top = piy; hov_cx = pcx; }

    if (g_hover_dock >= 0 && g_hover_dock <= APP_COUNT) {
        const char *txt = labels[g_hover_dock];
        i32 tw = gfx_text_w(&g_font_ui12, txt) + 20;
        i32 tx = hov_cx - tw / 2;
        i32 ty = hov_top - 14 - 26;
        if (ty < MENUBAR_H + 4) ty = d.y - 38;
        gfx_draw_shadow_ex(tx, ty, tw, 26, 10, 10, g_th->is_light ? 46 : 86, 4);
        gfx_draw_frost_panel(tx, ty, tw, 26, 10, (g_th->glass_tint & 0x00FFFFFFU) | (212U << 24));
        gfx_draw_text_center(&g_font_ui12, (Rect){ tx, ty, tw, 26 }, txt, g_th->text_primary);
    }
}

static void draw_menus(void) {
    u32 menu_tint = (g_th->glass_tint & 0x00FFFFFFU) | (218U << 24);
    if (g_power_menu) {
        Rect r = power_menu_rect();
        gfx_draw_shadow_ex(r.x, r.y, r.w, r.h, 12, 18, g_th->is_light ? 56 : 112, 8);
        gfx_draw_frost_panel(r.x, r.y, r.w, r.h, 12, menu_tint);
        static const char *items[2] = { "Restart Olive", "Shut Down..." };
        for (int i = 0; i < 2; i++) {
            Rect ir = { r.x + 6, r.y + 6 + i * 36, r.w - 12, 34 };
            bool hov = (g_hover_menu_idx == i);
            if (hov) {
                gfx_fill_rrect(ir.x, ir.y, ir.w, ir.h, 7,
                               i == 1 ? ARGB(220, 224, 82, 76) : g_th->sel_bg);
            }
            u32 fg = hov ? (i == 1 ? RGB(255, 255, 255) : g_th->accent_text)
                         : (i == 1 ? g_th->danger : g_th->text_primary);
            gfx_draw_text(&g_font_ui14, ir.x + 12, ir.y + (ir.h - g_font_ui14.line_height) / 2,
                          items[i], fg);
        }
    }
    if (g_theme_menu) {
        Rect r = theme_menu_rect();
        gfx_draw_shadow_ex(r.x, r.y, r.w, r.h, 12, 18, g_th->is_light ? 56 : 112, 8);
        gfx_draw_frost_panel(r.x, r.y, r.w, r.h, 12, menu_tint);
        for (int i = 0; i < THEME_COUNT; i++) {
            Rect ir = { r.x + 6, r.y + 6 + i * 34, r.w - 12, 32 };
            bool hov = (g_hover_menu_idx == i);
            bool cur = ((int)g_theme_id == i);
            if (hov) gfx_fill_rrect(ir.x, ir.y, ir.w, ir.h, 7, g_th->sel_bg);
            else if (cur) gfx_fill_rrect(ir.x, ir.y, ir.w, ir.h, 7, g_th->surface_hover);
            gfx_fill_circle(ir.x + 14, ir.y + 16, 4, g_themes[i].wp_glow1);
            gfx_fill_circle(ir.x + 20, ir.y + 16, 4, g_themes[i].wp_glow2);
            gfx_fill_circle(ir.x + 26, ir.y + 16, 4, g_themes[i].accent);
            gfx_draw_text(&g_font_ui14, ir.x + 38, ir.y + (ir.h - g_font_ui14.line_height) / 2,
                          g_themes[i].name, hov ? g_th->accent_text : g_th->text_primary);
            if (cur) {
                u32 chk = hov ? g_th->accent_text : g_th->accent;
                i32 cx = ir.x + ir.w - 18, cy = ir.y + 16;
                gfx_draw_line_aa(cx - 4, cy, cx - 1, cy + 3, chk);
                gfx_draw_line_aa(cx - 1, cy + 3, cx + 5, cy - 4, chk);
            }
        }
        Rect ar = { r.x + 6, r.y + 6 + THEME_COUNT * 34, r.w - 12, 32 };
        gfx_hline(r.x + 12, ar.y - 1, r.w - 24, g_th->border_subtle);
        bool ah = (g_hover_menu_idx == THEME_COUNT);
        if (ah) gfx_fill_rrect(ar.x, ar.y, ar.w, ar.h, 7, g_th->sel_bg);
        gfx_draw_text(&g_font_ui14, ar.x + 12, ar.y + (ar.h - g_font_ui14.line_height) / 2,
                      "Wallpapers & Studio...", ah ? g_th->accent_text : g_th->accent);
    }
    if (g_ctx_menu) {
        Rect r = ctx_menu_rect();
        gfx_draw_shadow_ex(r.x, r.y, r.w, r.h, 12, 18, g_th->is_light ? 56 : 112, 8);
        gfx_draw_frost_panel(r.x, r.y, r.w, r.h, 12, menu_tint);
        static const char *items[6] = {
            "Open Terminal", "Open Browser", "Open Files", "New Note", "Change Wallpaper", "Next Theme"
        };
        static const char *hints[6] = { "Alt+1", "Alt+6", "Alt+3", "Alt+4", "Alt+7", "Alt+T" };
        for (int i = 0; i < 6; i++) {
            Rect ir = { r.x + 6, r.y + 6 + i * 32, r.w - 12, 30 };
            bool hov = (g_hover_menu_idx == i);
            if (hov) gfx_fill_rrect(ir.x, ir.y, ir.w, ir.h, 7, g_th->sel_bg);
            gfx_draw_text(&g_font_ui14, ir.x + 12, ir.y + (ir.h - g_font_ui14.line_height) / 2,
                          items[i], hov ? g_th->accent_text : g_th->text_primary);
            i32 hw = gfx_text_w(&g_font_ui12, hints[i]);
            gfx_draw_text(&g_font_ui12, ir.x + ir.w - hw - 10,
                          ir.y + (ir.h - g_font_ui12.line_height) / 2,
                          hints[i], hov ? g_th->accent_text : g_th->text_muted);
        }
    }
}

static void save_cursor_under(i32 x, i32 y) {
    for (i32 dy = 0; dy < CUR_SAVE_SZ; dy++) {
        i32 py = y + dy;
        for (i32 dx = 0; dx < CUR_SAVE_SZ; dx++) {
            i32 px = x + dx;
            if (px >= 0 && py >= 0 && px < (i32)g_fb_w && py < (i32)g_fb_h) {
                g_cur_under[dy * CUR_SAVE_SZ + dx] = g_backbuf[(usize)py * g_fb_w + px];
            }
        }
    }
    g_drawn_cur_x = x;
    g_drawn_cur_y = y;
    g_cur_saved = true;
}

static void restore_cursor_under(void) {
    if (!g_cur_saved) return;
    for (i32 dy = 0; dy < CUR_SAVE_SZ; dy++) {
        i32 py = g_drawn_cur_y + dy;
        if (py < 0 || py >= (i32)g_fb_h) continue;
        for (i32 dx = 0; dx < CUR_SAVE_SZ; dx++) {
            i32 px = g_drawn_cur_x + dx;
            if (px < 0 || px >= (i32)g_fb_w) continue;
            g_backbuf[(usize)py * g_fb_w + px] = g_cur_under[dy * CUR_SAVE_SZ + dx];
        }
    }
    g_cur_saved = false;
}

void wm_render(void) {
    bool full_scene = g_dirty_all;
    bool partial_scene = (!full_scene && g_dirty_rect.w > 0 && g_dirty_rect.h > 0);
    if (!full_scene && !partial_scene && !g_dirty_cursor_only) return;

    u64 t0 = sys_get_time_ns();

    /* Fast path: cursor-only update (zero scene re-render!) */
    if (!full_scene && !partial_scene && g_dirty_cursor_only) {
        Rect old_r = { g_drawn_cur_x - 2, g_drawn_cur_y - 2, CUR_SAVE_SZ + 2, CUR_SAVE_SZ + 2 };
        Rect new_r = { g_cur_x - 2, g_cur_y - 2, CUR_SAVE_SZ + 2, CUR_SAVE_SZ + 2 };
        restore_cursor_under();
        save_cursor_under(g_cur_x, g_cur_y);
        gfx_reset_clip();
        gfx_draw_cursor(g_cur_x, g_cur_y, g_th->accent);
        gfx_present(old_r);
        gfx_present(new_r);
        g_dirty_cursor_only = false;
        g_perf.cursor_frames++;
        g_perf.frame_time_us = (u32)((sys_get_time_ns() - t0) / 1000ULL);
        g_perf.dirty_pct = 1;
        g_perf_frames_sec++;
        return;
    }

    Rect full = { 0, 0, (i32)g_fb_w, (i32)g_fb_h };
    Rect clip = full_scene ? full : rect_intersect(g_dirty_rect, full);
    if (clip.w <= 0 || clip.h <= 0) {
        g_dirty_all = false;
        g_dirty_rect = (Rect){ 0, 0, 0, 0 };
        g_dirty_cursor_only = false;
        return;
    }

    /* Restore old cursor-under without inflating partial dirty clip */
    Rect old_c = { g_drawn_cur_x - 2, g_drawn_cur_y - 2, CUR_SAVE_SZ + 2, CUR_SAVE_SZ + 2 };
    Rect new_c = { g_cur_x - 2, g_cur_y - 2, CUR_SAVE_SZ + 2, CUR_SAVE_SZ + 2 };
    bool had_cur = g_cur_saved;
    bool cur_moved = (g_cur_x != g_drawn_cur_x || g_cur_y != g_drawn_cur_y);
    restore_cursor_under();

    gfx_set_clip(clip);
    gfx_blit_wallpaper(clip);

    /* Snap-zone frosted preview overlay when dragging to screen edges */
    if (g_snap_zone > 0) {
        Rect sr = snap_rect_for_zone(g_snap_zone);
        gfx_draw_frost_panel(sr.x, sr.y, sr.w, sr.h, WIN_RADIUS, g_th->accent_soft);
        gfx_stroke_rrect_thick(sr.x, sr.y, sr.w, sr.h, WIN_RADIUS, 2, g_th->accent);
    }

    /* Sort open visible windows by ascending z_order */
    int order[APP_COUNT];
    int n = 0;
    for (int i = 0; i < APP_COUNT; i++) {
        if (g_wins[i].open && !g_wins[i].minimized) order[n++] = i;
    }
    for (int i = 0; i < n; i++) {
        for (int j = i + 1; j < n; j++) {
            if (g_wins[order[j]].z_order < g_wins[order[i]].z_order) {
                int tmp = order[i]; order[i] = order[j]; order[j] = tmp;
            }
        }
    }
    for (int i = 0; i < n; i++) {
        Window *w = &g_wins[order[i]];
        Rect wr = { w->rect.x - 36, w->rect.y - 36, w->rect.w + 72, w->rect.h + 72 };
        if (full_scene || rect_intersect(wr, clip).w > 0) {
            draw_window(w);
        }
    }

    if (full_scene || clip.y <= MENUBAR_H + 2) draw_menubar();
    if (full_scene || rect_intersect(dock_redraw_rect(), clip).w > 0) draw_dock();
    if (g_power_menu || g_theme_menu || g_ctx_menu) draw_menus();

    /* Smooth animated frosted toast pill */
    if (g_toast_until_ns != 0) {
        u64 now = sys_get_time_ns();
        float age = (float)(now - g_toast_start_ns) / 220000000.0f;
        if (age > 1.0f) age = 1.0f;
        i32 slide = (i32)((1.0f - age) * 18.0f);
        i32 tw = gfx_text_w(&g_font_ui14, g_toast) + 46;
        i32 tx = ((i32)g_fb_w - tw) / 2;
        i32 ty = (i32)g_fb_h - DOCK_H - DOCK_MARGIN_B - 50 + slide;
        gfx_draw_shadow_ex(tx, ty, tw, 34, 17, 14, g_th->is_light ? 44 : 96, 5);
        gfx_draw_frost_panel(tx, ty, tw, 34, 17, (g_th->glass_tint & 0x00FFFFFFU) | (212U << 24));
        gfx_fill_circle(tx + 16, ty + 17, 3, g_th->accent);
        gfx_draw_text(&g_font_ui14, tx + 27, ty + (34 - g_font_ui14.line_height) / 2,
                      g_toast, g_th->text_primary);
    }

    gfx_reset_clip();
    save_cursor_under(g_cur_x, g_cur_y);
    gfx_draw_cursor(g_cur_x, g_cur_y, g_th->accent);

    gfx_present(clip);
    if (!full_scene) {
        if (had_cur && cur_moved) gfx_present(old_c);
        if (cur_moved || rect_intersect(new_c, clip).w > 0) gfx_present(new_c);
    }

    u64 dt_us = (sys_get_time_ns() - t0) / 1000ULL;
    g_perf.frame_time_us = (u32)dt_us;
    u64 full_px = (u64)g_fb_w * (u64)g_fb_h;
    g_perf.dirty_pct = full_px ? (u32)(((u64)clip.w * (u64)clip.h * 100ULL) / full_px) : 100;
    if (full_scene) g_perf.full_frames++;
    else g_perf.partial_frames++;
    g_perf_frames_sec++;

    g_dirty_all = false;
    g_dirty_rect = (Rect){ 0, 0, 0, 0 };
    g_dirty_cursor_only = false;
}
