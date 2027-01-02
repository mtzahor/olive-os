#include "gui.h"
#include "../olive.h"
#include "../lib/acpi_user.h"

static inline i32 wm_menubar_h(void)   { return (g_fb_w >= 1600U) ? 34 : 30; }
static inline i32 wm_dock_h(void)      { return (g_fb_w >= 1600U) ? 74 : 68; }
static inline i32 wm_dock_icon_sz(void){ return (g_fb_w >= 1600U) ? 50 : 44; }
#define MENUBAR_H      wm_menubar_h()
#define TITLEBAR_H     38
#define DOCK_H         wm_dock_h()
#define DOCK_ICON_SZ   wm_dock_icon_sz()
#define DOCK_PAD       12
#define DOCK_MARGIN_B  12
#define DOCK_GAP       9
#define WIN_RADIUS     16
#define DOCK_RADIUS    22

#define CUR_SAVE_SZ    32
#define MAX_DOCK_SLOTS (APP_COUNT + 2) /* launcher + up to 15 apps + power */

static const OliveAppMeta g_app_meta[APP_COUNT] = {
    [APP_TERMINAL]   = { "terminal",   "Terminal",          "olive-sh",     "System",   760, 500, 480, 320, 1, 1, 1, 1 },
    [APP_MONITOR]    = { "monitor",    "System Monitor",    "isolated",     "System",   560, 488, 380, 320, 1, 0, 1, 1 },
    [APP_FILES]      = { "files",      "Files",             "files & disks","System",   860, 540, 560, 360, 1, 1, 0, 1 },
    [APP_NOTES]      = { "notes",      "Notes",             "NOTES.TXT",    "Work",     580, 444, 380, 280, 0, 1, 0, 1 },
    [APP_CALC]       = { "calc",       "Calculator",        "sci",          "Work",     304, 480, 290, 440, 0, 0, 0, 1 },
    [APP_BROWSER]    = { "browser",    "Olive Browser",     "TLS 1.3",      "Internet", 880, 572, 560, 380, 1, 0, 1, 1 },
    [APP_APPEARANCE] = { "appearance", "Appearance Studio", "themes",       "System",   820, 580, 640, 460, 1, 0, 0, 1 },
    [APP_CLOCK]      = { "clock",      "Clock",             "timer",        "Work",     430, 458, 360, 390, 0, 0, 0, 0 },
    [APP_PAINT]      = { "paint",      "Paint Studio",      "canvas",       "Create",   680, 496, 460, 340, 0, 0, 0, 0 },
    [APP_CALENDAR]   = { "calendar",   "Calendar",          "monthly",      "Work",     580, 462, 440, 360, 0, 0, 0, 0 },
    [APP_CONVERTER]  = { "converter",  "Converter",         "units & hex",  "Work",     480, 442, 380, 360, 0, 0, 0, 0 },
    [APP_2048]       = { "2048",       "2048",              "puzzle",       "Games",    376, 480, 320, 410, 0, 0, 0, 0 },
    [APP_MINES]      = { "mines",      "Minesweeper",       "classic",      "Games",    396, 476, 330, 400, 0, 0, 0, 0 },
    [APP_SNAKE]      = { "snake",      "Snake",             "arcade",       "Games",    476, 462, 380, 360, 0, 0, 0, 0 },
    [APP_CRASHLAB]   = { "crashlab",   "Crash Lab",         "sandbox",      "System",   560, 450, 420, 360, 1, 0, 0, 0 },
    [APP_BENCH3D]    = { "bench3d",    "Xe 3D Bench",       "3D + Xe HW",   "System",   920, 560, 660, 460, 1, 0, 0, 1 },
    [APP_WIFI]       = { "wifi",       "Wi-Fi",             "networks",     "Internet", 780, 520, 580, 400, 1, 1, 1, 1 },
    [APP_INSTALLER]  = { "installer",  "Install Olive OS",  "dual-boot",    "System",   880, 580, 740, 500, 1, 1, 0, 1 },
};

const OliveAppMeta *wm_app_meta(AppId id) {
    if (id >= APP_COUNT) return NULL;
    return &g_app_meta[id];
}

static Window g_wins[APP_COUNT];
static AppId  g_focused = APP_TERMINAL;
static i32    g_next_z = 10;

static i32    g_cur_x = 640;
static i32    g_cur_y = 400;
static i32    g_drawn_cur_x = -100;
static i32    g_drawn_cur_y = -100;
static bool   g_cur_saved = false;
static bool   g_hw_cursor_active = false;
static bool   g_hw_plane2_enabled = true;
static bool   g_plane2_active = false;
static u32    g_night_light_pct = 0;
static u32    g_cur_under[CUR_SAVE_SZ * CUR_SAVE_SZ];
static u32    g_cur_btns = 0;
static u64    g_evt_moves = 0;
static u64    g_evt_clicks = 0;

static bool   g_dirty_all = true;
static Rect   g_dirty_rect = { 0, 0, 0, 0 };
static bool   g_dirty_cursor_only = false;

static bool   g_power_menu = false;
static bool   g_theme_menu = false;
static bool   g_battery_menu = false;
static bool   g_clock_menu = false;
static bool   g_clip_menu = false;
static bool   g_ctx_menu = false;
static OliveClipStore g_clip;
static i32    g_clock_pill_w = 140;
static bool   g_launcher_open = false;
static char   g_launcher_query[24];
static usize  g_launcher_qlen = 0;
static int    g_launcher_hover = -1;
static int    g_launcher_list[APP_COUNT];
static int    g_launcher_cnt = 0;

static i32    g_ctx_x = 0, g_ctx_y = 0;
static i32    g_hover_dock = -1;
static i32    g_hover_menu_idx = -1;
static float  s_dock_scale[MAX_DOCK_SLOTS];
static u32    s_corner[4][(WIN_RADIUS + 1) * (WIN_RADIUS + 1)];
static u8     s_corner_valid[4][(WIN_RADIUS + 1) * (WIN_RADIUS + 1)];

static int    g_snap_zone = 0;

static int    g_cur_wp = 0;
static bool   g_wp_fading = false;
static u64    g_wp_fade_start_ns = 0;
static u32   *g_wp_target_buf = NULL;
static usize  g_wp_target_px = 0;

static char   g_toast[64];
static u64    g_toast_until_ns = 0;
static u64    g_toast_start_ns = 0;

static u64    g_last_title_click_ns = 0;
static AppId  g_last_title_click_app = APP_COUNT;

static char   g_input_badge[24] = "PS/2 + USB";
static u64    g_last_sec = 0;
static u64    g_last_tick_ns = 0;

static WmPerfStats g_perf;
static OliveAudioInfo g_audio_info;
static OliveAcpiTelemetry g_acpi_tel;
static UAcpiState g_acpi_state;
static UAcpiBattery g_battery;
static OlivePmInfo g_pm_info;
static u8     g_lid_last_state = OLIVE_LID_UNKNOWN;
static u8     g_lid_close_debounce = 0;
static u64    g_last_lid_poll_ns = 0;
static bool   g_lid_blanked = false;
static OliveWifiCtl g_wifi_status;
static u64    g_perf_win_ns = 0;
static u32    g_perf_frames_sec = 0;

/* Dock dynamic layout: [Launcher=-1] | [apps...] | [Power=-2] */
static int g_dock_ids[MAX_DOCK_SLOTS];
static int g_dock_count = 0;

static inline float wm_absf(float x) { return x < 0.0f ? -x : x; }
static inline float wm_sqrtf(float x) {
    if (x <= 0.0f) return 0.0f;
    float r;
    __asm__ volatile("sqrtss %1, %0" : "=x"(r) : "x"(x));
    return r;
}
static inline float wm_expf_neg(float x) {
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

static char to_lower_c(char c) {
    return (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c;
}
static bool str_contains_ci(const char *hay, const char *needle) {
    if (!needle || !needle[0]) return true;
    for (usize i = 0; hay[i]; i++) {
        usize j = 0;
        while (needle[j] && hay[i + j] && to_lower_c(hay[i + j]) == to_lower_c(needle[j])) j++;
        if (!needle[j]) return true;
    }
    return false;
}

static void rebuild_dock_list(void) {
    int n = 0;
    g_dock_ids[n++] = -1; /* Launcher */
    /* Core 7 favorites */
    for (int i = 0; i < APP_COUNT; i++) {
        if (g_app_meta[i].is_dock_fav) g_dock_ids[n++] = i;
    }
    /* Plus any currently open non-favorite app */
    for (int i = 0; i < APP_COUNT; i++) {
        if (!g_app_meta[i].is_dock_fav && g_wins[i].open) {
            g_dock_ids[n++] = i;
        }
    }
    g_dock_ids[n++] = -2; /* Power */
    g_dock_count = n;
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
    rebuild_dock_list();
    i32 n = g_dock_count;
    i32 gap_extra = 28; /* 2 dividers */
    i32 w = DOCK_PAD * 2 + n * DOCK_ICON_SZ + (n - 1) * DOCK_GAP + gap_extra;
    i32 x = ((i32)g_fb_w - w) / 2;
    i32 y = (i32)g_fb_h - DOCK_H - DOCK_MARGIN_B;
    return (Rect){ x, y, w, DOCK_H };
}

static Rect dock_item_rect(int slot) {
    Rect d = dock_rect();
    i32 extra = 0;
    if (slot >= 1) extra += 14;
    if (slot == g_dock_count - 1) extra += 14;
    i32 x = d.x + DOCK_PAD + slot * (DOCK_ICON_SZ + DOCK_GAP) + extra;
    i32 y = d.y + (DOCK_H - DOCK_ICON_SZ) / 2 - 2;
    return (Rect){ x, y, DOCK_ICON_SZ, DOCK_ICON_SZ };
}

static Rect dock_redraw_rect(void) {
    Rect d = dock_rect();
    return (Rect){ d.x - 40, d.y - 68, d.w + 80, d.h + 84 };
}

static Rect menubar_battery_btn_rect(void) { i32 h = MENUBAR_H; return (Rect){ (i32)g_fb_w - 142, (h - 22) / 2, 68, 22 }; }
static Rect menubar_clip_btn_rect(void) { i32 h = MENUBAR_H; return (Rect){ (i32)g_fb_w - 174, (h - 22) / 2, 26, 22 }; }
static Rect clip_menu_rect(void) {
    i32 w = 328;
    u32 vis = g_clip.count;
    if (vis > 8U) vis = 8U;
    i32 h = 44 + (vis > 0 ? (i32)vis * 40 : 42) + 8;
    i32 x = (i32)g_fb_w - w - 12;
    if (x < 8) x = 8;
    return (Rect){ x, MENUBAR_H + 6, w, h };
}
static Rect menubar_clock_pill_rect(void) {
    i32 h = MENUBAR_H;
    i32 w = g_clock_pill_w + 18;
    return (Rect){ ((i32)g_fb_w - w) / 2, (h - 24) / 2, w, 24 };
}
static Rect clock_menu_rect(void) {
    i32 w = 340, h = 382;
    i32 x = ((i32)g_fb_w - w) / 2;
    if (x < 8) x = 8;
    return (Rect){ x, MENUBAR_H + 6, w, h };
}
static const char *const k_quick_tz[6] = {
    "UTC", "America/New_York", "Europe/London",
    "Europe/Berlin", "Asia/Jerusalem", "Asia/Tokyo"
};
static const char *const k_quick_tz_lbl[6] = {
    "UTC", "New York", "London", "Berlin", "Jerusalem", "Tokyo"
};
static Rect menubar_theme_btn_rect(void) { i32 h = MENUBAR_H; return (Rect){ (i32)g_fb_w - 68, (h - 22) / 2, 26, 22 }; }
static Rect menubar_power_btn_rect(void) { i32 h = MENUBAR_H; return (Rect){ (i32)g_fb_w - 36, (h - 22) / 2, 26, 22 }; }
static Rect menubar_net_pill_rect(void) {
    i32 ilw = gfx_text_w(&g_font_ui12, g_input_badge);
    i32 ix = (i32)g_fb_w - 188 - ilw - 14;
    i32 h = MENUBAR_H;
    return (Rect){ ix - 146, (h - 22) / 2, 138, 22 };
}
static Rect menubar_gpu_pill_rect(void) {
    Rect np = menubar_net_pill_rect();
    return (Rect){ np.x - 122, np.y, 114, np.h };
}
static Rect battery_menu_rect(void) { return (Rect){ (i32)g_fb_w - 310, MENUBAR_H + 6, 298, 344 }; }
static Rect power_menu_rect(void) { return (Rect){ (i32)g_fb_w - 180, MENUBAR_H + 6, 170, 12 + 3 * 36 }; }
static Rect theme_menu_rect(void) {
    i32 extra = ((g_gpu_info.flags & OLIVE_GPU_FLAG_BACKLIGHT) ? 44 : 0) +
                ((g_audio_info.flags & OLIVE_AUDIO_FLAG_PRESENT) ? 44 : 0);
    return (Rect){ (i32)g_fb_w - 266, MENUBAR_H + 6, 236, 12 + (THEME_COUNT + 1) * 34 + extra };
}
static Rect ctx_menu_rect(void)   { return (Rect){ g_ctx_x, g_ctx_y, 228, 12 + 6 * 32 }; }
static Rect launcher_rect(void) {
    i32 w = g_fb_w >= 1600U ? 920 : (g_fb_w >= 860 ? 780 : (i32)g_fb_w - 48);
    i32 h = g_fb_w >= 1600U ? 600 : (g_fb_h >= 680 ? 540 : (i32)g_fb_h - 110);
    return (Rect){ ((i32)g_fb_w - w) / 2, ((i32)g_fb_h - h) / 2 - 14, w, h };
}
static Rect snap_rect_for_zone(int zone) {
    i32 top = MENUBAR_H + 10;
    i32 bot = (i32)g_fb_h - DOCK_H - DOCK_MARGIN_B - 10;
    i32 h = bot - top;
    if (zone == 1) return (Rect){ 12, top, ((i32)g_fb_w - 32) / 2, h };
    if (zone == 2) return (Rect){ 12 + ((i32)g_fb_w - 32) / 2 + 8, top, ((i32)g_fb_w - 32) / 2, h };
    return (Rect){ 12, top, (i32)g_fb_w - 24, h };
}

static void crash_btn_rects(const Window *w, Rect *out_restart, Rect *out_close) {
    i32 cx = w->rect.x + 1, cy = w->rect.y + TITLEBAR_H;
    i32 cw = w->rect.w - 2, ch = w->rect.h - TITLEBAR_H - 1;
    i32 card_h = 248;
    if (card_h > ch - 20) card_h = ch - 20;
    i32 card_y = cy + (ch - card_h) / 2;
    i32 bw = 138, bh = 36, gap = 14;
    i32 bx = cx + (cw - (bw * 2 + gap)) / 2;
    i32 by = card_y + card_h - bh - 24;
    *out_restart = (Rect){ bx, by, bw, bh };
    *out_close = (Rect){ bx + bw + gap, by, bw, bh };
}

void wm_request_redraw(void) { g_dirty_all = true; }
void wm_request_redraw_rect(Rect r) {
    if (g_dirty_all) return;
    g_dirty_rect = rect_union(g_dirty_rect, r);
}
void wm_show_toast(const char *msg) {
    g_strcpy_lim(g_toast, msg, sizeof(g_toast));
    u64 now = sys_get_time_ns();
    g_toast_start_ns = now;
    g_toast_until_ns = now + 2400000000ULL;
    g_dirty_all = true;
}
void wm_clip_init(void) { clip_init(&g_clip); }
u32  wm_clip_expire(u64 now_ns) { return clip_expire(&g_clip, now_ns); }
i64  wm_clip_set(const char *data, usize len, const char *mime, u32 flags, u32 source_app, u32 *out_seq) {
    return clip_set(&g_clip, data, len, mime, flags, source_app, sys_get_time_ns(), out_seq);
}
i64  wm_clip_get(u32 idx, char *out, usize cap, char *mime_out, usize mime_cap, u32 *out_flags, u32 *out_seq) {
    return clip_get(&g_clip, idx, out, cap, mime_out, mime_cap, out_flags, out_seq, sys_get_time_ns());
}
u32  wm_clip_list(OliveClipMeta *out, u32 max_items) {
    return clip_list(&g_clip, out, max_items, sys_get_time_ns());
}
i64  wm_clip_select(u32 idx, u32 action) {
    return clip_select(&g_clip, idx, action, sys_get_time_ns());
}
void wm_clip_clear(bool all_history) { clip_clear(&g_clip, all_history); }
void wm_clip_info(u32 *out_seq, u32 *out_count, u32 *out_len) {
    clip_info(&g_clip, sys_get_time_ns(), out_seq, out_count, out_len);
}

void wm_open_power_menu(bool open) {
    g_power_menu = open;
    if (open) { g_theme_menu = false; g_battery_menu = false; g_clock_menu = false; g_clip_menu = false; g_ctx_menu = false; g_launcher_open = false; }
    g_dirty_all = true;
}
void wm_open_theme_menu(bool open) {
    g_theme_menu = open;
    if (open) { g_power_menu = false; g_battery_menu = false; g_clock_menu = false; g_clip_menu = false; g_ctx_menu = false; g_launcher_open = false; }
    g_dirty_all = true;
}
void wm_open_battery_menu(bool open) {
    g_battery_menu = open;
    if (open) {
        g_power_menu = false;
        g_theme_menu = false;
        g_clock_menu = false;
        g_clip_menu = false;
        g_ctx_menu = false;
        g_launcher_open = false;
        (void)sys_acpi_ctl(INIT_CAP_SYSINFO, OLIVE_ACPI_OP_TELEMETRY, (u64)&g_acpi_tel, 0);
        g_acpi_state.tel = g_acpi_tel;
        uacpi_read_battery(INIT_CAP_SYSINFO, &g_acpi_state, &g_battery);
        (void)uacpi_pm_get_info(INIT_CAP_SYSINFO, &g_pm_info);
    }
    g_dirty_all = true;
}
void wm_open_clock_menu(bool open) {
    g_clock_menu = open;
    if (open) {
        g_power_menu = false;
        g_theme_menu = false;
        g_battery_menu = false;
        g_clip_menu = false;
        g_ctx_menu = false;
        g_launcher_open = false;
    }
    g_dirty_all = true;
}
void wm_open_clip_menu(bool open) {
    g_clip_menu = open;
    if (open) {
        (void)clip_expire(&g_clip, sys_get_time_ns());
        g_power_menu = false;
        g_theme_menu = false;
        g_battery_menu = false;
        g_clock_menu = false;
        g_ctx_menu = false;
        g_launcher_open = false;
    }
    g_dirty_all = true;
}

static bool wm_find_olive_data_vol(u32 *out_vol_id) {
    OliveStorageInfo si;
    g_memset(&si, 0, sizeof(si));
    if (sys_storage_info(INIT_CAP_SYSINFO, &si) != OLIVE_OK) return false;
    for (u32 i = 0; i < si.vol_count; i++) {
        if (!si.vols[i].read_only && !si.vols[i].is_esp &&
            str_contains_ci(si.vols[i].label, "OLIVE")) {
            *out_vol_id = i;
            return true;
        }
    }
    return false;
}

static void wm_load_persisted_timezone(void) {
    char tzbuf[40];
    g_memset(tzbuf, 0, sizeof(tzbuf));
    bool loaded = false;

    u32 dvol = 0;
    if (wm_find_olive_data_vol(&dvol)) {
        OliveStorReadReq rr;
        g_memset(&rr, 0, sizeof(rr));
        rr.vol_id = dvol;
        rr.max_len = sizeof(tzbuf) - 1;
        rr.buf_ptr = (u64)tzbuf;
        g_strcpy_lim(rr.path, "/TIMEZONE.CFG", sizeof(rr.path));
        i64 got = sys_storage_ctl(INIT_CAP_SYSINFO, OLIVE_STOR_OP_READ, (u64)&rr);
        if (got > 0) {
            tzbuf[got] = 0;
            for (i64 i = 0; i < got; i++) {
                if (tzbuf[i] == '\n' || tzbuf[i] == '\r') { tzbuf[i] = 0; break; }
            }
            if (tzbuf[0] && sys_set_timezone(INIT_CAP_SYSINFO, tzbuf) == OLIVE_OK) {
                loaded = true;
            }
        }
    }
    if (!loaded && g_has_ramfs) {
        g_memset(tzbuf, 0, sizeof(tzbuf));
        i64 got = ramfs_read_file(0, "etc/timezone", tzbuf, sizeof(tzbuf));
        if (got > 0) {
            for (usize i = 0; tzbuf[i]; i++) {
                if (tzbuf[i] == '\n' || tzbuf[i] == '\r') { tzbuf[i] = 0; break; }
            }
            if (tzbuf[0] && sys_set_timezone(INIT_CAP_SYSINFO, tzbuf) == OLIVE_OK) {
                loaded = true;
            }
        }
    }
    if (g_has_ramfs) {
        OliveTimeInfo ti;
        g_memset(&ti, 0, sizeof(ti));
        if (sys_get_time_info(&ti) == OLIVE_OK && ti.tz_name[0]) {
            char line[40];
            usize p = 0;
            g_append(line, &p, sizeof(line), ti.tz_name);
            g_append(line, &p, sizeof(line), "\n");
            (void)ramfs_write_file_mode(0, "etc/timezone", line, p, 0644);
        }
    }
}

i64 wm_set_timezone(const char *tz_spec) {
    i64 rc = sys_set_timezone(INIT_CAP_SYSINFO, tz_spec);
    if (rc != OLIVE_OK) return rc;

    OliveTimeInfo ti;
    g_memset(&ti, 0, sizeof(ti));
    if (sys_get_time_info(&ti) == OLIVE_OK && ti.tz_name[0]) {
        char line[40];
        usize p = 0;
        g_append(line, &p, sizeof(line), ti.tz_name);
        g_append(line, &p, sizeof(line), "\n");
        if (g_has_ramfs) {
            (void)ramfs_write_file_mode(0, "etc/timezone", line, p, 0644);
        }
        u32 dvol = 0;
        if (wm_find_olive_data_vol(&dvol)) {
            OliveStorWriteReq wr;
            g_memset(&wr, 0, sizeof(wr));
            wr.vol_id = dvol;
            wr.offset = 0;
            wr.len = (u32)p;
            wr.flags = OLIVE_WRITE_CREATE | OLIVE_WRITE_TRUNC;
            wr.buf_ptr = (u64)line;
            g_strcpy_lim(wr.path, "/TIMEZONE.CFG", sizeof(wr.path));
            (void)sys_storage_ctl(INIT_CAP_SYSINFO, OLIVE_STOR_OP_WRITE, (u64)&wr);
        }
        bool is_dst = false;
        olive_tz_effective_offset(ti.tz_offset_min, ti.tz_dst_rule, ti.unix_sec, &is_dst);
        char msg[64];
        usize mp = 0;
        g_append(msg, &mp, sizeof(msg), "Timezone: ");
        g_append(msg, &mp, sizeof(msg), ti.tz_name);
        g_append(msg, &mp, sizeof(msg), " (");
        g_append(msg, &mp, sizeof(msg), is_dst ? ti.tz_dst_abbr : ti.tz_std_abbr);
        g_append(msg, &mp, sizeof(msg), ")");
        wm_show_toast(msg);
    }
    g_dirty_all = true;
    return OLIVE_OK;
}

i64 wm_set_wall_time(u64 unix_sec) {
    i64 rc = sys_set_wall_time(INIT_CAP_SYSINFO, unix_sec);
    if (rc != OLIVE_OK) return rc;
    wm_show_toast("System clock updated");
    g_dirty_all = true;
    return OLIVE_OK;
}
void wm_set_brightness(u32 pct) {
    if (pct < 5U) pct = 5U;
    if (pct > 100U) pct = 100U;
    if (g_gpu_info.flags & OLIVE_GPU_FLAG_BACKLIGHT) {
        if (sys_gpu_ctl(INIT_CAP_SYSINFO, OLIVE_GPU_OP_SET_BRIGHTNESS, pct, 0) == OLIVE_OK) {
            g_gpu_info.brightness_pct = pct;
            char msg[32];
            usize p = 0;
            g_append(msg, &p, sizeof(msg), "Brightness: ");
            p += g_fmt_u64(msg + p, sizeof(msg) - p, pct);
            g_append(msg, &p, sizeof(msg), "%");
            wm_show_toast(msg);
        }
    }
    g_dirty_all = true;
}

void wm_set_night_light(u32 pct) {
    if (pct > 100U) pct = 100U;
    g_night_light_pct = pct;
    if (g_gpu_info.flags & OLIVE_GPU_FLAG_HW_COLOR) {
        OliveGpuColorCfg cfg = { .night_light_pct = pct, .contrast_pct = 100U, .flags = 0U, .reserved = 0U };
        if (sys_gpu_ctl(INIT_CAP_SYSINFO, OLIVE_GPU_OP_SET_COLOR, (u64)&cfg, 0) == OLIVE_OK) {
            gfx_set_night_light_sw(0U);
        } else {
            gfx_set_night_light_sw(pct);
        }
    } else {
        gfx_set_night_light_sw(pct);
    }
    char msg[36]; usize p = 0;
    g_append(msg, &p, sizeof(msg), pct == 0U ? "Night Light: Off" : "Night Light: ");
    if (pct > 0U) {
        p += g_fmt_u64(msg + p, sizeof(msg) - p, pct);
        g_append(msg, &p, sizeof(msg), "%");
    }
    wm_show_toast(msg);
    g_dirty_all = true;
}

u32 wm_get_night_light(void) { return g_night_light_pct; }

void wm_set_gpu_opt(u32 opt_bits) {
    gfx_set_live_blur((opt_bits & 1U) != 0U);
    g_hw_plane2_enabled = (opt_bits & 2U) != 0U;
    if (!g_hw_plane2_enabled && g_plane2_active) {
        OliveGpuPlaneReq off;
        g_memset(&off, 0, sizeof(off));
        (void)sys_gpu_ctl(INIT_CAP_SYSINFO, OLIVE_GPU_OP_PLANE_SET, (u64)&off, 0);
        g_plane2_active = false;
    }
    g_dirty_all = true;
}

bool wm_hw_plane2_enabled(void) {
    return g_hw_plane2_enabled && ((g_gpu_info.flags & OLIVE_GPU_FLAG_HW_PLANE2) != 0U);
}
void wm_toggle_launcher(void) {
    g_launcher_open = !g_launcher_open;
    if (g_launcher_open) {
        g_power_menu = g_theme_menu = g_battery_menu = g_clock_menu = g_ctx_menu = false;
        g_launcher_qlen = 0;
        g_launcher_query[0] = 0;
        g_launcher_hover = -1;
    }
    g_dirty_all = true;
}
void wm_get_cursor(i32 *x, i32 *y, u32 *btns) {
    if (x) *x = g_cur_x; if (y) *y = g_cur_y; if (btns) *btns = g_cur_btns;
}
u64 wm_get_event_counts(u64 *out_moves, u64 *out_clicks) {
    if (out_moves) *out_moves = g_evt_moves;
    if (out_clicks) *out_clicks = g_evt_clicks;
    return g_evt_moves + g_evt_clicks;
}
void wm_get_perf_stats(WmPerfStats *out) { if (out) *out = g_perf; }
int  wm_get_wallpaper(void) { return g_cur_wp; }
Rect wm_get_window_rect(AppId id) { return (id < APP_COUNT) ? g_wins[id].rect : (Rect){ 0, 0, 0, 0 }; }
bool wm_is_window_open(AppId id) { return (id < APP_COUNT) && g_wins[id].open; }
bool wm_is_window_crashed(AppId id) { return (id < APP_COUNT) && g_wins[id].crashed; }
u32  wm_get_fault_vec(AppId id) { return (id < APP_COUNT) ? g_wins[id].crash_vec : 0; }
AppId wm_focused_app(void) { return g_focused; }

void wm_set_subtitle(AppId id, const char *sub) {
    if (id >= APP_COUNT || !sub) return;
    g_strcpy_lim(g_wins[id].subtitle, sub, sizeof(g_wins[id].subtitle));
    wm_request_redraw_rect((Rect){ g_wins[id].rect.x, g_wins[id].rect.y, g_wins[id].rect.w, TITLEBAR_H + 2 });
}

void wm_sync_app_summaries(OliveAppSummary out[APP_COUNT]) {
    for (int i = 0; i < APP_COUNT; i++) {
        g_memset(&out[i], 0, sizeof(OliveAppSummary));
        g_strcpy_lim(out[i].title, g_app_meta[i].title, sizeof(out[i].title));
        g_strcpy_lim(out[i].subtitle, g_wins[i].subtitle, sizeof(out[i].subtitle));
        out[i].pid = g_wins[i].crashed ? g_wins[i].crash_pid : host_get_pid((AppId)i);
        out[i].open = g_wins[i].open ? 1U : 0U;
        out[i].crashed = g_wins[i].crashed ? 1U : 0U;
        out[i].fault_vec = g_wins[i].crash_vec;
    }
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
        g_memcpy(g_wallpaper, g_wp_target_buf, g_wp_target_px * 4);
        gfx_build_blur();
        g_memcpy(g_wallpaper, g_wp_prev, g_wp_target_px * 4);
    } else {
        apply_wallpaper_immediate(idx);
    }
    host_send_theme_all(g_theme_id, g_cur_wp);
    if (meta) wm_show_toast(meta->name);
    g_dirty_all = true;
}

void wm_set_theme(ThemeId id) {
    if (id >= THEME_COUNT) return;
    g_theme_id = id;
    g_th = &g_themes[id];
    gfx_invalidate_icon_cache();
    int def_wp = (int)g_th->default_wp;
    if (wp_count() > 0 && def_wp < wp_count()) wm_set_wallpaper(def_wp);
    else gfx_build_wallpaper(g_th);
    host_send_theme_all(g_theme_id, g_cur_wp);
    wm_show_toast(g_th->name);
    g_dirty_all = true;
}

void wm_set_hw_cursor_visible(bool visible) {
    if (g_hw_cursor_active) {
        sys_gpu_ctl(INIT_CAP_SYSINFO, OLIVE_GPU_OP_CURSOR_ENABLE, visible ? 1ULL : 0ULL, 0);
    }
}

void wm_play_bootsplash(void) {
    if (g_wp_prev) {
        if (g_hw_cursor_active) {
            sys_gpu_ctl(INIT_CAP_SYSINFO, OLIVE_GPU_OP_CURSOR_ENABLE, 0, 0);
        }
        g_cur_saved = false;
        bootsplash_play(false);
        if (g_hw_cursor_active) {
            sys_gpu_ctl(INIT_CAP_SYSINFO, OLIVE_GPU_OP_CURSOR_ENABLE, 1, 0);
        }
        g_dirty_all = true;
    }
}

void wm_focus_app(AppId id) {
    if (id >= APP_COUNT) return;
    if (g_focused != id) {
        host_send_focus(g_focused, false);
        g_focused = id;
        host_send_focus(g_focused, true);
    }
    g_wins[id].z_order = g_next_z++;
    g_dirty_all = true;
}

void wm_open_app_with_arg(AppId id, const char *arg) {
    if (id >= APP_COUNT) return;
    Window *w = &g_wins[id];
    g_launcher_open = false;
    if (w->crashed) {
        w->crashed = false;
        w->open = true;
        w->minimized = false;
        w->open_anim = 0.80f;
        host_spawn(id, w->rect.w - 2, w->rect.h - TITLEBAR_H - 1, arg);
    } else if (!w->open) {
        w->open = true;
        w->minimized = false;
        w->open_anim = 0.80f;
        if (!host_is_running(id)) {
            host_spawn(id, w->rect.w - 2, w->rect.h - TITLEBAR_H - 1, arg);
        }
    } else {
        w->minimized = false;
        if (!host_is_running(id)) {
            host_spawn(id, w->rect.w - 2, w->rect.h - TITLEBAR_H - 1, arg);
        } else if (arg && arg[0]) {
            host_send_open_file(id, arg, NULL, 0);
        }
    }
    wm_focus_app(id);
    host_broadcast_summaries();
    g_dirty_all = true;
}

void wm_open_app(AppId id) {
    wm_open_app_with_arg(id, NULL);
}

NORETURN void wm_shutdown_mode(bool reboot, u64 reboot_mode) {
    wm_show_toast(reboot ? "Rebooting - closing apps..." : "Shutting down - closing apps...");
    wm_render();
    u32 reaped = host_shutdown_all();
    host_wait_stor_idle(5000);
    for (int i = 0; i < APP_COUNT; i++) {
        g_wins[i].open = false;
        g_wins[i].minimized = false;
        g_wins[i].dragging = false;
        g_wins[i].resizing = false;
        g_wins[i].animating_rect = false;
    }
    u_print("[DESKTOP] Reaped ");
    u_print_u64((u64)reaped);
    u_print(reboot ? " GUI app(s) before reboot\n" : " GUI app(s) before poweroff\n");
    if (g_has_ramfs) {
        g_has_ramfs = false;
        sys_cap_close(INIT_CAP_RAMFS);
    }
    if (g_has_netd) {
        g_has_netd = false;
        sys_cap_close(INIT_CAP_NETD);
    }
    if (reboot) sys_reboot_mode(INIT_CAP_SYSINFO, reboot_mode);
    sys_poweroff(INIT_CAP_SYSINFO);
}

NORETURN void wm_shutdown(bool reboot) {
    wm_shutdown_mode(reboot, OLIVE_REBOOT_NORMAL);
}

static void wm_draw_blank_overlay(const char *msg) {
    Rect full = { 0, 0, (i32)g_fb_w, (i32)g_fb_h };
    gfx_set_clip(full);
    gfx_fill_rect(0, 0, (i32)g_fb_w, (i32)g_fb_h, RGB(0, 0, 0));
    if (msg && msg[0]) {
        gfx_draw_text_center(&g_font_ui15b, full, msg, RGB(196, 206, 188));
    }
    gfx_present_frame(full);
}

void wm_set_display_blank(bool blank) {
    (void)sys_acpi_ctl(INIT_CAP_SYSINFO, OLIVE_ACPI_OP_DISPLAY_BLANK, blank ? 1ULL : 0ULL, 0);
    g_lid_blanked = blank;
    g_pm_info.display_blanked = blank ? 1U : 0U;
    if (blank) {
        wm_set_hw_cursor_visible(false);
        wm_draw_blank_overlay("");
    } else {
        wm_set_hw_cursor_visible(true);
        g_dirty_all = true;
        wm_render();
    }
}

i64 wm_set_lid_cfg(u32 policy, u32 sim_mode) {
    i64 rc = sys_acpi_ctl(INIT_CAP_SYSINFO, OLIVE_ACPI_OP_LID_SET_CFG, (u64)policy, (u64)sim_mode);
    if (rc == OLIVE_OK) {
        (void)uacpi_pm_get_info(INIT_CAP_SYSINFO, &g_pm_info);
        if (g_battery_menu) wm_request_redraw_rect(battery_menu_rect());
    }
    return rc;
}

static void wm_refresh_audio(void);

i64 wm_suspend(u32 wake_after_ms, u32 flags, OlivePmResult *out) {
    g_power_menu = false;
    g_theme_menu = false;
    g_battery_menu = false;
    g_clock_menu = false;
    g_clip_menu = false;
    g_ctx_menu = false;
    g_launcher_open = false;

    wm_set_hw_cursor_visible(false);
    wm_draw_blank_overlay("Suspending Olive OS...");

    OlivePmSuspendReq req;
    g_memset(&req, 0, sizeof(req));
    req.mode = OLIVE_PM_MODE_S2IDLE;
    req.wake_after_ms = wake_after_ms;
    req.wake_mask = OLIVE_WAKE_DEFAULT;
    req.flags = flags;

    OlivePmResult res;
    g_memset(&res, 0, sizeof(res));
    i64 rc = sys_acpi_ctl(INIT_CAP_SYSINFO, OLIVE_ACPI_OP_PM_SUSPEND,
                          (u64)(uintptr_t)&req, (u64)(uintptr_t)&res);

    (void)sys_watchdog_pet(INIT_CAP_SYSINFO, 0);
    g_last_tick_ns = sys_get_time_ns();
    g_lid_blanked = false;
    wm_set_hw_cursor_visible(true);
    sys_gpu_info(INIT_CAP_SYSINFO, &g_gpu_info);
    wm_refresh_audio();
    (void)sys_acpi_ctl(INIT_CAP_SYSINFO, OLIVE_ACPI_OP_TELEMETRY, (u64)&g_acpi_tel, 0);
    g_acpi_state.tel = g_acpi_tel;
    uacpi_read_battery(INIT_CAP_SYSINFO, &g_acpi_state, &g_battery);
    (void)uacpi_pm_get_info(INIT_CAP_SYSINFO, &g_pm_info);
    g_lid_last_state = g_pm_info.lid_state;
    g_lid_close_debounce = 0;

    g_dirty_all = true;
    wm_render();

    if (rc == OLIVE_OK) {
        if (out) g_memcpy(out, &res, sizeof(res));
        char msg[64]; usize mp = 0;
        g_append(msg, &mp, sizeof(msg), "Resumed (");
        g_append(msg, &mp, sizeof(msg), uacpi_wake_reason_name(res.wake_reason));
        g_append(msg, &mp, sizeof(msg), ", ");
        mp += g_fmt_u64(msg + mp, sizeof(msg) - mp, res.slept_ms);
        g_append(msg, &mp, sizeof(msg), "ms)");
        wm_show_toast(msg);
    } else {
        wm_show_toast("Suspend unavailable or busy");
    }
    g_dirty_all = true;
    return rc;
}

void wm_close_app(AppId id) {
    if (id >= APP_COUNT) return;
    host_close(id);
    g_wins[id].open = false;
    g_wins[id].minimized = false;
    g_wins[id].crashed = false;
    if (g_wins[id].dragging) g_snap_zone = 0;
    g_wins[id].dragging = false;
    g_wins[id].resizing = false;
    g_wins[id].animating_rect = false;
    if (g_focused == id) {
        for (int i = 0; i < APP_COUNT; i++) {
            if (g_wins[i].open && !g_wins[i].minimized) {
                wm_focus_app((AppId)i);
                break;
            }
        }
    }
    host_broadcast_summaries();
    g_dirty_all = true;
}

void wm_restart_app(AppId id) {
    if (id >= APP_COUNT) return;
    host_close(id);
    g_wins[id].crashed = false;
    g_wins[id].open = true;
    g_wins[id].minimized = false;
    g_wins[id].open_anim = 0.78f;
    host_spawn(id, g_wins[id].rect.w - 2, g_wins[id].rect.h - TITLEBAR_H - 1, NULL);
    wm_focus_app(id);
    host_broadcast_summaries();
    wm_show_toast("App restarted in fresh process");
    g_dirty_all = true;
}

void wm_on_app_crashed(AppId id, const OliveProcStatus *pst) {
    if (id >= APP_COUNT || !pst) return;
    Window *w = &g_wins[id];
    w->open = true;
    w->minimized = false;
    w->crashed = true;
    if (w->dragging) g_snap_zone = 0;
    w->dragging = false;
    w->resizing = false;
    w->animating_rect = false;
    w->crash_pid = pst->pid;
    w->crash_vec = pst->fault_vec;
    w->crash_exit = pst->exit_code;
    w->crash_rip = pst->fault_rip;
    w->crash_cr2 = pst->fault_cr2;
    w->hover_crash_btn = 0;

    char msg[64];
    usize p = 0;
    g_append(msg, &p, sizeof(msg), g_app_meta[id].title);
    g_append(msg, &p, sizeof(msg), " crashed - isolated safely");
    wm_show_toast(msg);
    host_broadcast_summaries();
    g_dirty_all = true;
}

static void layout_default_windows(void) {
    i32 sw = (i32)g_fb_w;
    i32 sh = (i32)g_fb_h;
    i32 work_top = MENUBAR_H + 20;
    i32 work_bot = sh - DOCK_H - DOCK_MARGIN_B - 20;
    i32 work_h = work_bot - work_top;
    if (work_h < 340) work_h = 340;

    /* Staggered balanced defaults so opening several apps looks curated */
    for (int i = 0; i < APP_COUNT; i++) {
        const OliveAppMeta *m = &g_app_meta[i];
        i32 w = m->def_w;
        i32 h = m->def_h;
        if (w > sw - 36) w = sw - 36;
        if (h > work_h) h = work_h;
        i32 x = (sw - w) / 2 + ((i % 5) - 2) * 34;
        i32 y = work_top + (work_h - h) / 2 + ((i % 3) - 1) * 18;
        if (x < 16) x = 16;
        if (y < MENUBAR_H + 8) y = MENUBAR_H + 8;
        if (x + w > sw - 16) x = sw - w - 16;
        if (y + h > work_bot) y = work_bot - h;

        g_wins[i] = (Window){
            .id = (AppId)i,
            .title = m->title,
            .rect = { x, y, w, h },
            .target_rect = { x, y, w, h },
            .open = false,
            .open_anim = 1.0f,
            .min_w = m->min_w,
            .min_h = m->min_h,
            .z_order = 0,
        };
        g_strcpy_lim(g_wins[i].subtitle, m->subtitle, sizeof(g_wins[i].subtitle));
    }

    /* Editorial default: single airy frosted Terminal on the left */
    i32 tw = (sw * 54) / 100;
    i32 th = (work_h * 78) / 100;
    if (tw < 560) tw = 560;
    if (th < 400) th = 400;
    i32 tx = sw >= 1100 ? 58 : 24;
    i32 ty = work_top + (work_h - th) / 2 - 8;
    g_wins[APP_TERMINAL].rect = (Rect){ tx, ty, tw, th };
    g_wins[APP_TERMINAL].target_rect = (Rect){ tx, ty, tw, th };
    g_wins[APP_TERMINAL].open = true;
    g_wins[APP_TERMINAL].z_order = 2;

    /* Curated placements for multi-app showcases (1080p ergonomic vs 1280x800) */
    if (sw >= 1600) {
        g_wins[APP_TERMINAL].rect = (Rect){ 72, work_top + 48, 860, 580 };
        g_wins[APP_TERMINAL].target_rect = g_wins[APP_TERMINAL].rect;
        g_wins[APP_MONITOR].rect = (Rect){ sw - 696, work_top + 28, 660, 640 };
        g_wins[APP_BROWSER].rect = (Rect){ (sw - 1120) / 2, work_top + 42, 1120, 720 };
        g_wins[APP_APPEARANCE].rect = (Rect){ (sw - 960) / 2, work_top + 60, 960, 640 };
        g_wins[APP_PAINT].rect = (Rect){ sw - 880, work_top + 46, 840, 580 };
        g_wins[APP_CRASHLAB].rect = (Rect){ 72, work_top + 60, 620, 490 };
        g_wins[APP_BENCH3D].rect = (Rect){ (sw - 1060) / 2, work_top + 38, 1060, 660 };
        g_wins[APP_WIFI].rect = (Rect){ (sw - 860) / 2, work_top + 68, 860, 560 };
        g_wins[APP_INSTALLER].rect = (Rect){ (sw - 920) / 2, work_top + 48, 920, 600 };
    } else {
        g_wins[APP_MONITOR].rect = (Rect){ sw - 540, work_top + 12, 512, work_h - 24 };
        g_wins[APP_CLOCK].rect = (Rect){ 48, work_top + 38, 430, 458 };
        g_wins[APP_PAINT].rect = (Rect){ sw - 708, work_top + 22, 672, 496 };
        g_wins[APP_CALENDAR].rect = (Rect){ 36, work_top + 42, 494, 456 };
        g_wins[APP_CONVERTER].rect = (Rect){ 548, work_top + 42, 376, 456 };
        g_wins[APP_CALC].rect = (Rect){ sw - 338, work_top + 30, 304, 480 };
        g_wins[APP_2048].rect = (Rect){ 36, work_top + 28, 376, 480 };
        g_wins[APP_MINES].rect = (Rect){ 432, work_top + 28, 396, 480 };
        g_wins[APP_SNAKE].rect = (Rect){ 848, work_top + 28, 396, 480 };
        g_wins[APP_CRASHLAB].rect = (Rect){ 54, work_top + 40, 560, 450 };
        g_wins[APP_BENCH3D].rect = (Rect){ (sw - 920) / 2, work_top + 24, 920, 560 };
        g_wins[APP_WIFI].rect = (Rect){ (sw - 780) / 2, work_top + 32, 780, 512 };
        g_wins[APP_INSTALLER].rect = (Rect){ (sw - 880) / 2, work_top + 18, 880, 564 };
    }
}

static void wm_refresh_audio(void) {
    g_memset(&g_audio_info, 0, sizeof(g_audio_info));
    sys_audio_info(INIT_CAP_SYSINFO, &g_audio_info);
}

static void wm_set_volume(u32 pct) {
    if (pct > 100U) pct = 100U;
    if (sys_audio_ctl(INIT_CAP_SYSINFO, OLIVE_AUDIO_OP_SET_VOLUME, pct, 0) == OLIVE_OK) {
        wm_refresh_audio();
        char msg[40]; usize p = 0;
        g_append(msg, &p, sizeof(msg), "Volume: ");
        p += g_fmt_u64(msg + p, sizeof(msg) - p, g_audio_info.volume_pct);
        g_append(msg, &p, sizeof(msg), "%");
        wm_show_toast(msg);
        g_dirty_all = true;
    }
}

static void wm_toggle_mute(void) {
    u32 nm = (g_audio_info.flags & OLIVE_AUDIO_FLAG_MUTED) ? 0U : 1U;
    if (sys_audio_ctl(INIT_CAP_SYSINFO, OLIVE_AUDIO_OP_SET_MUTE, nm, 0) == OLIVE_OK) {
        wm_refresh_audio();
        wm_show_toast(nm ? "Audio Muted" : "Audio Unmuted");
        g_dirty_all = true;
    }
}

static void wm_refresh_wifi_status(void) {
    g_memset(&g_wifi_status, 0, sizeof(g_wifi_status));
    g_wifi_status.op = OLIVE_WIFI_OP_STATUS;
    (void)sys_wifi_ctl(INIT_CAP_SYSINFO, &g_wifi_status);
}

void wm_init(void) {
    g_cur_x = (i32)g_fb_w / 2;
    g_cur_y = (i32)g_fb_h / 2;
    g_cur_btns = 0;
    g_cur_saved = false;
    g_last_tick_ns = sys_get_time_ns();
    g_perf_win_ns = g_last_tick_ns;
    wm_clip_init();
    wm_refresh_audio();
    wm_refresh_wifi_status();
    wm_load_persisted_timezone();
    (void)uacpi_query(INIT_CAP_SYSINFO, &g_acpi_state);
    g_acpi_tel = g_acpi_state.tel;
    uacpi_read_battery(INIT_CAP_SYSINFO, &g_acpi_state, &g_battery);
    (void)uacpi_sync_lid_map_to_kernel(INIT_CAP_SYSINFO, &g_acpi_state);
    (void)uacpi_pm_get_info(INIT_CAP_SYSINFO, &g_pm_info);
    g_lid_last_state = g_pm_info.lid_state;
    g_last_lid_poll_ns = g_last_tick_ns;

    apply_wallpaper_immediate((int)g_th->default_wp);
    layout_default_windows();
    refresh_input_badge();
    for (int i = 0; i < MAX_DOCK_SLOTS; i++) s_dock_scale[i] = 1.0f;
    g_focused = APP_TERMINAL;
    g_dirty_all = true;

    if (g_gpu_info.flags & OLIVE_GPU_FLAG_HW_CURSOR) {
        static u32 s_hw_cursor[OLIVE_GPU_CURSOR_SZ * OLIVE_GPU_CURSOR_SZ];
        gfx_build_hw_cursor_64(s_hw_cursor);
        u64 pos = ((u64)(u32)g_cur_y << 32) | (u32)g_cur_x;
        if (sys_gpu_ctl(INIT_CAP_SYSINFO, OLIVE_GPU_OP_CURSOR_IMG, (u64)s_hw_cursor, 0) == OLIVE_OK &&
            sys_gpu_ctl(INIT_CAP_SYSINFO, OLIVE_GPU_OP_CURSOR_POS, pos, 0) == OLIVE_OK &&
            sys_gpu_ctl(INIT_CAP_SYSINFO, OLIVE_GPU_OP_CURSOR_ENABLE, 1, 0) == OLIVE_OK) {
            g_hw_cursor_active = true;
        }
    }

    host_init();
    host_spawn(APP_TERMINAL, g_wins[APP_TERMINAL].rect.w - 2,
               g_wins[APP_TERMINAL].rect.h - TITLEBAR_H - 1, NULL);
}

static void animate_window_to(Window *w, Rect target) {
    w->target_rect = target;
    w->animating_rect = true;
    host_send_resize(w->id, target.w - 2, target.h - TITLEBAR_H - 1);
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

static void launcher_rebuild_list(void) {
    g_launcher_cnt = 0;
    for (int i = 0; i < APP_COUNT; i++) {
        if (str_contains_ci(g_app_meta[i].title, g_launcher_query) ||
            str_contains_ci(g_app_meta[i].category, g_launcher_query) ||
            str_contains_ci(g_app_meta[i].slug, g_launcher_query)) {
            g_launcher_list[g_launcher_cnt++] = i;
        }
    }
}

static Rect launcher_card_rect(int slot) {
    Rect lr = launcher_rect();
    const int cols = 5;
    i32 pad = 28;
    i32 gap_x = 12, gap_y = 10;
    i32 cw = (lr.w - pad * 2 - gap_x * (cols - 1)) / cols;
    i32 ch = g_fb_w >= 1600U ? 104 : 94;
    i32 gx = slot % cols;
    i32 gy = slot / cols;
    return (Rect){ lr.x + pad + gx * (cw + gap_x), lr.y + 76 + gy * (ch + gap_y), cw, ch };
}

bool wm_is_animating(void) {
    if (g_wp_fading || g_toast_until_ns != 0) return true;
    for (int i = 0; i < APP_COUNT; i++) {
        if (g_wins[i].dragging || g_wins[i].resizing || g_wins[i].animating_rect) return true;
        if (g_wins[i].open && g_wins[i].open_anim < 0.998f) return true;
    }
    for (int i = 0; i < g_dock_count; i++) {
        float target = 1.0f;
        if (g_hover_dock >= 0) {
            Rect ir = dock_item_rect(i);
            i32 cx = ir.x + DOCK_ICON_SZ / 2;
            float dist = wm_absf((float)(g_cur_x - cx)) / 68.0f;
            target = 1.0f + 0.22f * wm_expf_neg(dist * dist * 1.4f);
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

        if (g_launcher_open) {
            launcher_rebuild_list();
            int h = -1;
            for (int i = 0; i < g_launcher_cnt; i++) {
                if (pt_in_rect(ev->x, ev->y, launcher_card_rect(i))) { h = i; break; }
            }
            if (h != g_launcher_hover) { g_launcher_hover = h; g_dirty_all = true; }
            else g_dirty_cursor_only = true;
            return;
        }

        for (int i = 0; i < APP_COUNT; i++) {
            Window *w = &g_wins[i];
            if (!w->open) continue;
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
                host_send_resize(w->id, nw - 2, nh - TITLEBAR_H - 1);
                g_dirty_all = true;
                return;
            }
        }

        bool need_scene = false;
        Rect dzone = dock_rect();
        dzone.x -= 16; dzone.w += 32; dzone.y -= 18; dzone.h += 24;
        int new_dock = -1;
        if (pt_in_rect(ev->x, ev->y, dzone)) {
            i32 best_d = 9999;
            for (int i = 0; i < g_dock_count; i++) {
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

        int hmi = -1;
        if (g_power_menu && pt_in_rect(ev->x, ev->y, power_menu_rect())) hmi = (ev->y - power_menu_rect().y - 6) / 36;
        else if (g_theme_menu && pt_in_rect(ev->x, ev->y, theme_menu_rect())) hmi = (ev->y - theme_menu_rect().y - 6) / 34;
        else if (g_ctx_menu && pt_in_rect(ev->x, ev->y, ctx_menu_rect())) hmi = (ev->y - ctx_menu_rect().y - 6) / 32;
        else if (g_battery_menu && pt_in_rect(ev->x, ev->y, battery_menu_rect())) {
            Rect br = battery_menu_rect();
            i32 ry = ev->y - br.y;
            i32 rx = ev->x - br.x;
            if (ry >= 246 && ry < 280 && rx >= 134 && rx < 286) {
                hmi = 10;
            } else if (ry >= 294 && ry < 328) {
                if (rx >= 12 && rx < 76) hmi = 0;
                else if (rx >= 82 && rx < 146) hmi = 1;
                else if (rx >= 152 && rx < 216) hmi = 2;
                else if (rx >= 222 && rx < 286) hmi = 3;
            }
        } else if (g_clock_menu && pt_in_rect(ev->x, ev->y, clock_menu_rect())) {
            Rect cr = clock_menu_rect();
            i32 ry = ev->y - cr.y;
            i32 rx = ev->x - cr.x;
            if (ry >= 268 && ry < 330 && rx >= 12 && rx < cr.w - 12) {
                int col = (rx - 12) / 106;
                int row = (ry - 268) / 32;
                if (col >= 0 && col < 3 && row >= 0 && row < 2) hmi = row * 3 + col;
            } else if (ry >= 338 && ry < 370) {
                if (rx >= 12 && rx < 214) hmi = 10;
                else if (rx >= 222 && rx < 328) hmi = 11;
            }
        }
        if (hmi != g_hover_menu_idx) { g_hover_menu_idx = hmi; need_scene = true; g_dirty_all = true; }

        for (int i = 0; i < APP_COUNT; i++) {
            Window *w = &g_wins[i];
            if (!w->open || w->minimized) continue;
            u8 hc = (u8)hit_win_ctrl(w, ev->x, ev->y);
            if (hc != w->hover_ctrl) {
                w->hover_ctrl = hc;
                wm_request_redraw_rect((Rect){ w->rect.x, w->rect.y, 120, TITLEBAR_H + 4 });
                need_scene = true;
            }
            if (w->crashed) {
                Rect rb, cb;
                crash_btn_rects(w, &rb, &cb);
                u8 hb = pt_in_rect(ev->x, ev->y, rb) ? 1 : (pt_in_rect(ev->x, ev->y, cb) ? 2 : 0);
                if (hb != w->hover_crash_btn) {
                    w->hover_crash_btn = hb;
                    wm_request_redraw_rect(w->rect);
                    need_scene = true;
                }
            }
        }

        Window *tw = top_window_at(ev->x, ev->y);
        if (tw && !tw->crashed && host_is_running(tw->id)) {
            Rect cr = { tw->rect.x + 1, tw->rect.y + TITLEBAR_H, tw->rect.w - 2, tw->rect.h - TITLEBAR_H - 1 };
            if (pt_in_rect(ev->x, ev->y, cr)) {
                host_send_mouse(tw->id, ev->x - cr.x, ev->y - cr.y, ev->dx, ev->dy,
                                ev->buttons, OLIVE_EVT_MOUSE_MOVE, 0, false);
            }
        }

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
            Window *tw = top_window_at(ev->x, ev->y);
            if (tw && !tw->crashed && host_is_running(tw->id)) {
                Rect cr = { tw->rect.x + 1, tw->rect.y + TITLEBAR_H, tw->rect.w - 2, tw->rect.h - TITLEBAR_H - 1 };
                host_send_mouse(tw->id, ev->x - cr.x, ev->y - cr.y, 0, 0, ev->buttons,
                                OLIVE_EVT_MOUSE_BTN, ev->code, false);
            }
            return;
        }

        if (g_launcher_open) {
            Rect lr = launcher_rect();
            if (pt_in_rect(ev->x, ev->y, lr)) {
                launcher_rebuild_list();
                for (int i = 0; i < g_launcher_cnt; i++) {
                    if (pt_in_rect(ev->x, ev->y, launcher_card_rect(i))) {
                        wm_open_app((AppId)g_launcher_list[i]);
                        return;
                    }
                }
                return;
            }
            g_launcher_open = false;
            g_dirty_all = true;
            return;
        }

        if (g_clock_menu) {
            Rect cr = clock_menu_rect();
            if (pt_in_rect(ev->x, ev->y, cr)) {
                i32 ry = ev->y - cr.y;
                i32 rx = ev->x - cr.x;
                if (ry >= 268 && ry < 330 && rx >= 12 && rx < cr.w - 12) {
                    int col = (rx - 12) / 106;
                    int row = (ry - 268) / 32;
                    if (col >= 0 && col < 3 && row >= 0 && row < 2) {
                        (void)wm_set_timezone(k_quick_tz[row * 3 + col]);
                    }
                    return;
                }
                if (ry >= 338 && ry < 370) {
                    g_clock_menu = false;
                    if (rx >= 12 && rx < 214) wm_open_app_with_arg(APP_CLOCK, "tz");
                    else if (rx >= 222 && rx < 328) wm_open_app(APP_CALENDAR);
                    g_dirty_all = true;
                }
                return;
            }
            g_clock_menu = false;
            g_dirty_all = true;
        }
        if (g_battery_menu) {
            Rect br = battery_menu_rect();
            if (pt_in_rect(ev->x, ev->y, br)) {
                i32 ry = ev->y - br.y;
                i32 rx = ev->x - br.x;
                if (ry >= 246 && ry < 280 && rx >= 134 && rx < 286) {
                    u32 next_pol = (g_pm_info.lid_policy + 1U) % 4U;
                    (void)wm_set_lid_cfg(next_pol, OLIVE_LID_SIM_KEEP);
                    wm_request_redraw_rect(br);
                    return;
                }
                if (ry >= 294 && ry < 328) {
                    g_battery_menu = false;
                    if (rx >= 12 && rx < 76) {
                        (void)wm_suspend(0U, 0U, NULL);
                    } else if (rx >= 82 && rx < 146) {
                        wm_open_app(APP_MONITOR);
                    } else if (rx >= 152 && rx < 216) {
                        wm_shutdown(true);
                    } else if (rx >= 222 && rx < 286) {
                        wm_shutdown(false);
                    }
                    g_dirty_all = true;
                }
                return;
            }
            g_battery_menu = false;
            g_dirty_all = true;
        }
        if (g_power_menu) {
            Rect pr = power_menu_rect();
            if (pt_in_rect(ev->x, ev->y, pr)) {
                int idx = (ev->y - pr.y - 6) / 36;
                g_power_menu = false;
                if (idx == 0) { (void)wm_suspend(0U, 0U, NULL); }
                else if (idx == 1) { wm_shutdown(true); }
                else if (idx == 2) { wm_shutdown(false); }
                g_dirty_all = true;
                return;
            }
            g_power_menu = false;
            g_dirty_all = true;
        }
        if (g_theme_menu) {
            Rect tr = theme_menu_rect();
            if (pt_in_rect(ev->x, ev->y, tr)) {
                int rel_y = ev->y - tr.y - 6;
                int bl_top = (THEME_COUNT + 1) * 34;
                bool has_bl = (g_gpu_info.flags & OLIVE_GPU_FLAG_BACKLIGHT) != 0;
                bool has_au = (g_audio_info.flags & OLIVE_AUDIO_FLAG_PRESENT) != 0;
                int au_top = bl_top + (has_bl ? 44 : 0);
                if (has_au && rel_y >= au_top) {
                    i32 rx = ev->x - tr.x;
                    if (rx >= 10 && rx < 34) {
                        wm_toggle_mute();
                    } else if (rx >= 38 && rx < 62) {
                        u32 cur = g_audio_info.volume_pct > 10U ? g_audio_info.volume_pct - 10U : 0U;
                        wm_set_volume(cur);
                    } else if (rx >= 66 && rx <= tr.w - 86) {
                        i32 bw = tr.w - 152;
                        u32 pct = (u32)(((rx - 66) * 100) / (bw > 0 ? bw : 1));
                        wm_set_volume(pct);
                    } else if (rx > tr.w - 86 && rx < tr.w - 58) {
                        u32 cur = g_audio_info.volume_pct < 90U ? g_audio_info.volume_pct + 10U : 100U;
                        wm_set_volume(cur);
                    } else {
                        sys_audio_ctl(INIT_CAP_SYSINFO, OLIVE_AUDIO_OP_PLAY_CHIME, 0, 0);
                        wm_show_toast("Audio Chime");
                    }
                    return;
                }
                if (has_bl && rel_y >= bl_top) {
                    i32 rx = ev->x - (tr.x + 10);
                    i32 bar_x = 34, bar_w = tr.w - 110;
                    if (rx < bar_x) {
                        u32 cur = g_gpu_info.brightness_pct > 15U ? g_gpu_info.brightness_pct - 10U : 5U;
                        wm_set_brightness(cur);
                    } else if (rx >= bar_x && rx <= bar_x + bar_w) {
                        u32 pct = 5U + (u32)(((rx - bar_x) * 95) / (bar_w > 0 ? bar_w : 1));
                        wm_set_brightness(pct);
                    } else {
                        u32 cur = g_gpu_info.brightness_pct < 90U ? g_gpu_info.brightness_pct + 10U : 100U;
                        wm_set_brightness(cur);
                    }
                    return;
                }
                int idx = rel_y / 34;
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
                if (idx == 0) wm_toggle_launcher();
                else if (idx == 1) wm_open_app(APP_TERMINAL);
                else if (idx == 2) wm_open_app(APP_PAINT);
                else if (idx == 3) wm_open_app(APP_CRASHLAB);
                else if (idx == 4) wm_open_app(APP_APPEARANCE);
                else if (idx == 5) wm_set_theme((ThemeId)((g_theme_id + 1) % THEME_COUNT));
                g_dirty_all = true;
                return;
            }
            g_ctx_menu = false;
            g_dirty_all = true;
        }

        if (g_clip_menu) {
            Rect cr = clip_menu_rect();
            if (pt_in_rect(ev->x, ev->y, cr)) {
                i32 rx = ev->x - cr.x;
                i32 ry = ev->y - cr.y;
                if (ry < 38 && rx >= cr.w - 86 && rx < cr.w - 10) {
                    wm_clip_clear(true);
                    wm_show_toast("Clipboard cleared");
                    g_dirty_all = true;
                    return;
                }
                u32 vis = g_clip.count > 8U ? 8U : g_clip.count;
                if (vis > 0 && ry >= 40) {
                    i32 idx = (ry - 40) / 40;
                    if (idx >= 0 && (u32)idx < vis) {
                        if (rx >= cr.w - 34 && rx < cr.w - 10) {
                            (void)wm_clip_select((u32)idx, OLIVE_CLIP_SEL_DELETE);
                        } else if (rx >= cr.w - 72 && rx < cr.w - 38) {
                            if (wm_clip_select((u32)idx, OLIVE_CLIP_SEL_PIN) != OLIVE_OK) {
                                wm_show_toast("Cannot pin sensitive item");
                            }
                        } else {
                            (void)wm_clip_select((u32)idx, OLIVE_CLIP_SEL_PROMOTE);
                            g_clip_menu = false;
                            wm_show_toast("Moved to top of clipboard");
                        }
                        g_dirty_all = true;
                        return;
                    }
                }
                return;
            }
            g_clip_menu = false;
            g_dirty_all = true;
        }
        if (ev->y < MENUBAR_H) {
            if (pt_in_rect(ev->x, ev->y, menubar_power_btn_rect())) { wm_open_power_menu(!g_power_menu); return; }
            if (pt_in_rect(ev->x, ev->y, menubar_theme_btn_rect())) { wm_open_theme_menu(!g_theme_menu); return; }
            if (pt_in_rect(ev->x, ev->y, menubar_battery_btn_rect())) { wm_open_battery_menu(!g_battery_menu); return; }
            if (pt_in_rect(ev->x, ev->y, menubar_clip_btn_rect())) { wm_open_clip_menu(!g_clip_menu); return; }
            if (pt_in_rect(ev->x, ev->y, menubar_clock_pill_rect())) { wm_open_clock_menu(!g_clock_menu); return; }
            if (g_fb_w >= 1400U && pt_in_rect(ev->x, ev->y, menubar_gpu_pill_rect())) { wm_open_app(APP_MONITOR); return; }
            if (pt_in_rect(ev->x, ev->y, menubar_net_pill_rect())) { wm_open_app(APP_WIFI); return; }
            return;
        }

        if (pt_in_rect(ev->x, ev->y, dock_rect())) {
            for (int i = 0; i < g_dock_count; i++) {
                Rect ir = dock_item_rect(i);
                ir.x -= 4; ir.w += 8; ir.y -= 6; ir.h += 12;
                if (pt_in_rect(ev->x, ev->y, ir)) {
                    int id = g_dock_ids[i];
                    if (id == -1) wm_toggle_launcher();
                    else if (id == -2) wm_open_power_menu(true);
                    else {
                        Window *dw = &g_wins[id];
                        if (dw->open && !dw->minimized && g_focused == (AppId)id && !dw->crashed) {
                            dw->minimized = true;
                        } else {
                            wm_open_app((AppId)id);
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
                if (ctrl == 1) { wm_close_app(w->id); return; }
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

            if (w->crashed) {
                Rect rb, cb;
                crash_btn_rects(w, &rb, &cb);
                if (pt_in_rect(ev->x, ev->y, rb)) { wm_restart_app(w->id); return; }
                if (pt_in_rect(ev->x, ev->y, cb)) { wm_close_app(w->id); return; }
                return;
            }

            if (host_is_running(w->id)) {
                Rect cr = { w->rect.x + 1, w->rect.y + TITLEBAR_H, w->rect.w - 2, w->rect.h - TITLEBAR_H - 1 };
                host_send_mouse(w->id, ev->x - cr.x, ev->y - cr.y, 0, 0, ev->buttons,
                                OLIVE_EVT_MOUSE_BTN, ev->code, true);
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
        if (w && !w->crashed && host_is_running(w->id)) {
            host_send_scroll(w->id, ev->dy);
        }
        return;
    }

    if (ev->type == OLIVE_EVT_KEY_DOWN) {
        if ((ev->mods & OLIVE_MOD_ALT) && ev->code == ' ') {
            wm_toggle_launcher();
            return;
        }
        if ((ev->mods & OLIVE_MOD_ALT) && ev->code == OLIVE_KEY_TAB) {
            cycle_focus_next();
            return;
        }
        if (ev->mods & OLIVE_MOD_ALT) {
            if (ev->code >= '1' && ev->code <= '7') { wm_open_app((AppId)(ev->code - '1')); return; }
            if (ev->code == '8') { wm_open_app(APP_CLOCK); return; }
            if (ev->code == '9') { wm_open_app(APP_PAINT); return; }
            if (ev->code == '0') { wm_open_app(APP_CRASHLAB); return; }
            if (ev->code == 't' || ev->code == 'T') { wm_set_theme((ThemeId)((g_theme_id + 1) % THEME_COUNT)); return; }
            if (ev->code == 'p' || ev->code == 'P') { wm_open_power_menu(!g_power_menu); return; }
            if (ev->code == 'b' || ev->code == 'B') { wm_open_battery_menu(!g_battery_menu); return; }
            if (ev->code == 'c' || ev->code == 'C') { wm_open_clock_menu(!g_clock_menu); return; }
            if (ev->code == 'v' || ev->code == 'V') { wm_open_clip_menu(!g_clip_menu); return; }
            if (ev->code == 'w' || ev->code == 'W') { wm_open_app(APP_WIFI); return; }
            if (ev->code == 'i' || ev->code == 'I') { wm_open_app(APP_INSTALLER); return; }
            if (ev->code == '-' && (g_gpu_info.flags & OLIVE_GPU_FLAG_BACKLIGHT)) {
                u32 cur = g_gpu_info.brightness_pct > 15U ? g_gpu_info.brightness_pct - 10U : 5U;
                wm_set_brightness(cur);
                return;
            }
            if ((ev->code == '=' || ev->code == '+') && (g_gpu_info.flags & OLIVE_GPU_FLAG_BACKLIGHT)) {
                u32 cur = g_gpu_info.brightness_pct < 90U ? g_gpu_info.brightness_pct + 10U : 100U;
                wm_set_brightness(cur);
                return;
            }
            if (ev->code == '[' && (g_audio_info.flags & OLIVE_AUDIO_FLAG_PRESENT)) {
                u32 cur = g_audio_info.volume_pct > 10U ? g_audio_info.volume_pct - 10U : 0U;
                wm_set_volume(cur);
                return;
            }
            if (ev->code == ']' && (g_audio_info.flags & OLIVE_AUDIO_FLAG_PRESENT)) {
                u32 cur = g_audio_info.volume_pct < 90U ? g_audio_info.volume_pct + 10U : 100U;
                wm_set_volume(cur);
                return;
            }
            if ((ev->code == 'm' || ev->code == 'M') && (g_audio_info.flags & OLIVE_AUDIO_FLAG_PRESENT)) {
                wm_toggle_mute();
                return;
            }
        }
        if (ev->code == OLIVE_KEY_ESC && (g_power_menu || g_theme_menu || g_battery_menu || g_clock_menu || g_clip_menu || g_ctx_menu || g_launcher_open)) {
            g_power_menu = g_theme_menu = g_battery_menu = g_clock_menu = g_clip_menu = g_ctx_menu = g_launcher_open = false;
            g_dirty_all = true;
            return;
        }
        if (g_launcher_open) {
            if (ev->code == '\n' || ev->code == '\r') {
                launcher_rebuild_list();
                if (g_launcher_cnt > 0) wm_open_app((AppId)g_launcher_list[0]);
            } else if (ev->code == '\b' || ev->code == 127) {
                if (g_launcher_qlen > 0) g_launcher_query[--g_launcher_qlen] = 0;
            } else if (ev->code >= 0x20 && ev->code < 0x7F && g_launcher_qlen + 1 < sizeof(g_launcher_query)) {
                g_launcher_query[g_launcher_qlen++] = (char)ev->code;
                g_launcher_query[g_launcher_qlen] = 0;
            }
            g_dirty_all = true;
            return;
        }
        Window *fw = &g_wins[g_focused];
        if (fw->open && !fw->minimized && !fw->crashed && host_is_running(fw->id)) {
            host_send_key(fw->id, ev->code, ev->mods);
        }
    }
}

void wm_tick(u64 now_ns) {
    float dt = (float)(now_ns - g_last_tick_ns) / 1000000000.0f;
    g_last_tick_ns = now_ns;
    if (dt < 0.001f) dt = 0.001f;
    if (dt > 0.08f) dt = 0.08f;

    if (now_ns - g_last_lid_poll_ns >= 250000000ULL) {
        g_last_lid_poll_ns = now_ns;
        if (uacpi_pm_get_info(INIT_CAP_SYSINFO, &g_pm_info)) {
            u8 cur_lid = g_pm_info.lid_state;
            if (cur_lid == OLIVE_LID_CLOSED) {
                if (g_lid_last_state == OLIVE_LID_OPEN) {
                    g_lid_close_debounce++;
                    if (g_lid_close_debounce >= 2 || g_pm_info.lid_simulated) {
                        g_lid_close_debounce = 0;
                        g_lid_last_state = OLIVE_LID_CLOSED;
                        if (g_pm_info.lid_policy == OLIVE_LID_ACT_SUSPEND) {
                            (void)wm_suspend(0U, OLIVE_PM_SUSP_LID_CLOSED, NULL);
                        } else if (g_pm_info.lid_policy == OLIVE_LID_ACT_BLANK) {
                            wm_set_display_blank(true);
                        } else if (g_pm_info.lid_policy == OLIVE_LID_ACT_POWEROFF) {
                            wm_shutdown(false);
                        } else {
                            wm_show_toast("Lid closed (ignored)");
                        }
                    }
                } else {
                    g_lid_last_state = OLIVE_LID_CLOSED;
                    g_lid_close_debounce = 0;
                }
            } else if (cur_lid == OLIVE_LID_OPEN) {
                g_lid_close_debounce = 0;
                if (g_lid_last_state == OLIVE_LID_CLOSED && g_lid_blanked) {
                    wm_set_display_blank(false);
                    wm_show_toast("Lid opened - display restored");
                }
                g_lid_last_state = OLIVE_LID_OPEN;
            }
        }
    }

    u64 sec = (now_ns - g_boot_ns) / 1000000000ULL;
    if (sec != g_last_sec) {
        g_last_sec = sec;
        sys_sysinfo(INIT_CAP_SYSINFO, &g_sysinfo);
        u32 btn_ev = uacpi_poll_buttons(INIT_CAP_SYSINFO, &g_acpi_tel);
        if (btn_ev & OLIVE_WAKE_PWRBTN) {
            wm_shutdown(false);
        } else if (btn_ev & OLIVE_WAKE_SLPBTN) {
            (void)wm_suspend(0U, 0U, NULL);
        }
        g_acpi_state.tel = g_acpi_tel;
        if (sec % 3 == 0) {
            uacpi_read_battery(INIT_CAP_SYSINFO, &g_acpi_state, &g_battery);
            if (g_battery_menu) wm_request_redraw_rect(battery_menu_rect());
        }
        if (sec % 2 == 0) {
            wm_refresh_wifi_status();
            if (g_has_netd) host_request_net_status_refresh();
        }
        if (wm_clip_expire(now_ns) > 0U) {
            wm_show_toast("Sensitive clipboard item expired");
            g_dirty_all = true;
        }
        if (g_clip_menu) wm_request_redraw_rect(clip_menu_rect());
        if (g_clock_menu) wm_request_redraw_rect(clock_menu_rect());
        wm_request_redraw_rect((Rect){ 0, 0, (i32)g_fb_w, MENUBAR_H + 2 });
    }

    if (now_ns - g_perf_win_ns >= 1000000000ULL) {
        g_perf.fps = g_perf_frames_sec;
        g_perf_frames_sec = 0;
        g_perf_win_ns = now_ns;
    }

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

    float k_dock = 1.0f - wm_expf_neg(dt * 18.0f);
    rebuild_dock_list();
    for (int i = 0; i < g_dock_count; i++) {
        float target = 1.0f;
        if (g_hover_dock >= 0) {
            Rect ir = dock_item_rect(i);
            i32 cx = ir.x + DOCK_ICON_SZ / 2;
            float dist = wm_absf((float)(g_cur_x - cx)) / 68.0f;
            target = 1.0f + 0.22f * wm_expf_neg(dist * dist * 1.4f);
        }
        float diff = target - s_dock_scale[i];
        if (wm_absf(diff) > 0.004f) {
            s_dock_scale[i] += diff * k_dock;
            wm_request_redraw_rect(dock_redraw_rect());
        } else {
            s_dock_scale[i] = target;
        }
    }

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
                i32 sx = (i32)((float)dx * k_win);
                i32 sy = (i32)((float)dy * k_win);
                i32 sw = (i32)((float)dw * k_win);
                i32 sh = (i32)((float)dh * k_win);
                if (dx != 0 && sx == 0) sx = (dx > 0) ? 1 : -1;
                if (dy != 0 && sy == 0) sy = (dy > 0) ? 1 : -1;
                if (dw != 0 && sw == 0) sw = (dw > 0) ? 1 : -1;
                if (dh != 0 && sh == 0) sh = (dh > 0) ? 1 : -1;
                w->rect.x += sx;
                w->rect.y += sy;
                w->rect.w += sw;
                w->rect.h += sh;
            }
            g_dirty_all = true;
        }
    }

    if (g_toast_until_ns != 0 && now_ns > g_toast_until_ns) {
        g_toast_until_ns = 0;
        g_dirty_all = true;
    }
}

static u32 battery_accent_color(void) {
    if (g_battery.has_battery && g_battery.pct_valid) {
        if (g_battery.charging) return g_th->ok;
        if (g_battery.pct < 20U) return g_th->danger;
        if (g_battery.pct < 40U) return g_th->warn;
        return g_th->ok;
    }
    if (g_battery.has_battery || !g_battery.ac_online) return g_th->text_muted;
    return g_th->accent;
}

static void draw_bolt_glyph(i32 cx, i32 cy, i32 h, u32 col) {
    if (h >= 16) {
        gfx_draw_line(cx + 2, cy - 7, cx - 3, cy + 1, col, 2);
        gfx_draw_line(cx - 3, cy + 1, cx + 3, cy + 1, col, 2);
        gfx_draw_line(cx + 3, cy + 1, cx - 2, cy + 7, col, 2);
    } else {
        gfx_draw_line(cx + 1, cy - 4, cx - 2, cy, col, 2);
        gfx_draw_line(cx - 2, cy, cx + 2, cy, col, 1);
        gfx_draw_line(cx + 2, cy, cx - 1, cy + 4, col, 2);
    }
}

/* pct >= 0: proportional battery fill (0..100), pct == -1: unknown battery (hollow), pct == -2: AC plug */
static void draw_battery_glyph(i32 x, i32 y, i32 w, i32 h, i32 nub_w, i32 nub_h, u32 fill_col, i32 pct, bool charging) {
    if (pct == -2) {
        /* Crisp AC power adapter plug / bolt glyph */
        i32 cx = x + w / 2;
        i32 cy = y + h / 2;
        i32 r = h / 2 + 1;
        gfx_stroke_circle(cx, cy, r, fill_col);
        draw_bolt_glyph(cx, cy, h, fill_col);
        return;
    }
    i32 rad = h >= 18 ? 5 : 3;
    gfx_stroke_rrect(x, y, w, h, rad, pct < 0 ? g_th->text_muted : g_th->text_secondary);
    gfx_fill_rrect(x + w + 1, y + (h - nub_h) / 2, nub_w, nub_h, 1,
                   pct < 0 ? g_th->text_muted : g_th->text_secondary);
    if (pct < 0) {
        /* Battery detected but EC percentage unreadable: hollow shell + subtle center mark */
        i32 cx = x + w / 2;
        i32 cy = y + h / 2;
        gfx_fill_circle(cx - (h >= 18 ? 5 : 3), cy, h >= 18 ? 2 : 1, g_th->text_muted);
        gfx_fill_circle(cx, cy, h >= 18 ? 2 : 1, g_th->text_muted);
        gfx_fill_circle(cx + (h >= 18 ? 5 : 3), cy, h >= 18 ? 2 : 1, g_th->text_muted);
        return;
    }
    i32 pad = h >= 18 ? 3 : 2;
    i32 iw = w - pad * 2;
    i32 ih = h - pad * 2;
    if (pct > 100) pct = 100;
    i32 fw = (iw * pct) / 100;
    if (fw < 2 && pct > 0) fw = 2;
    if (fw > 0 && ih > 0) {
        gfx_fill_rrect(x + pad, y + pad, fw, ih, rad > 2 ? 3 : 1, fill_col);
    }
    if (charging) {
        draw_bolt_glyph(x + w / 2, y + h / 2, h, g_th->is_light ? RGB(255, 255, 255) : RGB(12, 18, 14));
    }
}

static void draw_menubar(void) {
    gfx_frost_rrect(0, 0, (i32)g_fb_w, MENUBAR_H, 0, g_th->glass_tint);
    gfx_hline(0, MENUBAR_H - 1, (i32)g_fb_w, g_th->border_subtle);
    if (!g_th->is_light) gfx_hline(0, MENUBAR_H, (i32)g_fb_w, ARGB(14, 255, 255, 255));

    gfx_draw_olive_logo_sz(18, MENUBAR_H / 2, 16, g_th->accent);
    i32 x = 34;
    x = gfx_draw_text(&g_font_ui15b, x, (MENUBAR_H - g_font_ui15b.line_height) / 2, "Olive", g_th->text_primary);
    x += 16;
    if (g_wins[g_focused].open) {
        x = gfx_draw_text(&g_font_ui14, x, (MENUBAR_H - g_font_ui14.line_height) / 2,
                          g_wins[g_focused].title, g_th->text_secondary);
        x += 14;
        u32 fpid = g_wins[g_focused].crashed ? g_wins[g_focused].crash_pid : host_get_pid(g_focused);
        if (fpid > 0 && g_fb_w >= 1024) {
            char pb[20];
            usize pp = 0;
            g_append(pb, &pp, sizeof(pb), "pid ");
            pp += g_fmt_u64(pb + pp, sizeof(pb) - pp, fpid);
            x = gfx_draw_text(&g_font_ui12, x, (MENUBAR_H - g_font_ui12.line_height) / 2, pb, g_th->text_muted);
            x += 16;
        }
    }
    if (g_fb_w >= 960) {
        gfx_vline_fade(x - 9, 6, MENUBAR_H - 12, g_th->border_subtle);
        int running = 0;
        for (int i = 0; i < APP_COUNT; i++) if (host_is_running((AppId)i)) running++;
        char info[64];
        usize p = 0;
        p += g_fmt_u64(info + p, sizeof(info) - p, g_sysinfo.cpu_count);
        g_append(info, &p, sizeof(info), "c  ");
        u64 used_mb = (g_sysinfo.total_mem_bytes - g_sysinfo.free_mem_bytes) / (1024 * 1024);
        u64 total_mb = g_sysinfo.total_mem_bytes / (1024 * 1024);
        p += g_fmt_u64(info + p, sizeof(info) - p, used_mb);
        g_append(info, &p, sizeof(info), "/");
        p += g_fmt_u64(info + p, sizeof(info) - p, total_mb);
        g_append(info, &p, sizeof(info), " MiB  ");
        p += g_fmt_u64(info + p, sizeof(info) - p, (u64)running);
        g_append(info, &p, sizeof(info), " apps");
        if (g_acpi_tel.pkg_temp_valid || g_acpi_tel.cpu_temp_valid) {
            i32 tc = g_acpi_tel.pkg_temp_valid ? g_acpi_tel.pkg_temp_c : g_acpi_tel.cpu_temp_c;
            g_append(info, &p, sizeof(info), "  ");
            p += g_fmt_u64(info + p, sizeof(info) - p, (u64)(tc > 0 ? tc : 0));
            g_append(info, &p, sizeof(info), "C");
        }
        gfx_draw_text(&g_font_ui12, x, (MENUBAR_H - g_font_ui12.line_height) / 2, info, g_th->text_muted);
    }

    OliveTimeInfo ti;
    g_memset(&ti, 0, sizeof(ti));
    char clk[40];
    if (sys_get_time_info(&ti) == OLIVE_OK && ti.wall_valid) {
        OliveDateTime dt;
        olive_unix_to_datetime(ti.unix_sec, &ti, &dt);
        gfx_set_calendar_day(dt.day);
        if (g_fb_w >= 1100U) {
            olive_format_datetime(&dt, ti.unix_sec, "%a %b %e  %H:%M %Z", clk, sizeof(clk));
        } else {
            olive_format_datetime(&dt, ti.unix_sec, "%b %e  %H:%M", clk, sizeof(clk));
        }
    } else {
        u64 secs = (sys_get_time_ns() - g_boot_ns) / 1000000000ULL;
        u64 mins = secs / 60, hrs = mins / 60;
        usize cp = 0;
        if (hrs > 0) { if (hrs < 10) g_append(clk, &cp, sizeof(clk), "0"); cp += g_fmt_u64(clk + cp, sizeof(clk) - cp, hrs); g_append(clk, &cp, sizeof(clk), ":"); }
        u64 dm = mins % 60, ds = secs % 60;
        if (dm < 10) g_append(clk, &cp, sizeof(clk), "0");
        cp += g_fmt_u64(clk + cp, sizeof(clk) - cp, dm);
        g_append(clk, &cp, sizeof(clk), ":");
        if (ds < 10) g_append(clk, &cp, sizeof(clk), "0");
        cp += g_fmt_u64(clk + cp, sizeof(clk) - cp, ds);
    }
    i32 lw = gfx_text_w(&g_font_ui15b, clk);
    g_clock_pill_w = lw;
    Rect cpill = menubar_clock_pill_rect();
    if (g_clock_menu || pt_in_rect(g_cur_x, g_cur_y, cpill)) {
        gfx_fill_rrect(cpill.x, cpill.y, cpill.w, cpill.h, 7, g_th->surface_hover);
        gfx_stroke_rrect(cpill.x, cpill.y, cpill.w, cpill.h, 7, g_th->border_subtle);
    }
    gfx_draw_text(&g_font_ui15b, ((i32)g_fb_w - lw) / 2, (MENUBAR_H - g_font_ui15b.line_height) / 2, clk,
                  g_clock_menu ? g_th->accent : g_th->text_primary);

    i32 ilw = gfx_text_w(&g_font_ui12, g_input_badge);
    i32 ix = (i32)g_fb_w - 188 - ilw - 14;
    if (g_fb_w >= 1400U) {
        Rect gp = menubar_gpu_pill_rect();
        if (pt_in_rect(g_cur_x, g_cur_y, gp)) {
            gfx_fill_rrect(gp.x, gp.y, gp.w, gp.h, 6, g_th->surface_hover);
            gfx_stroke_rrect(gp.x, gp.y, gp.w, gp.h, 6, g_th->border_subtle);
        }
        char gtxt[28];
        usize gpos = 0;
        gpos += g_fmt_u64(gtxt + gpos, sizeof(gtxt) - gpos, g_fb_w);
        g_append(gtxt, &gpos, sizeof(gtxt), "x");
        gpos += g_fmt_u64(gtxt + gpos, sizeof(gtxt) - gpos, g_fb_h);
        g_append(gtxt, &gpos, sizeof(gtxt),
                 (g_gpu_info.flags & OLIVE_GPU_FLAG_INTEL_XE) ? " Xe" : " GOP");
        gfx_draw_text_center(&g_font_ui12, gp, gtxt,
                             (g_gpu_info.flags & OLIVE_GPU_FLAG_INTEL_XE) ? g_th->accent : g_th->text_muted);
    }
    if (g_fb_w >= 1000 && (g_has_netd || g_wifi_status.hw_found)) {
        Rect np = menubar_net_pill_rect();
        if (pt_in_rect(g_cur_x, g_cur_y, np)) gfx_fill_rrect(np.x, np.y, np.w, np.h, 6, g_th->surface_hover);
        char ip_s[24];
        u32 net_col = g_th->warn;
        if (g_wifi_status.connected && g_wifi_status.ssid[0]) {
            g_strcpy_lim(ip_s, g_wifi_status.ssid, sizeof(ip_s));
            net_col = g_net_status.dhcp_ok ? g_th->ok : g_th->warn;
        } else if (g_net_status.dhcp_ok && g_net_status.ip) {
            gui_fmt_ipv4(g_net_status.ip, ip_s, sizeof(ip_s));
            net_col = g_th->ok;
        } else if (g_wifi_status.hw_found) {
            g_strcpy_lim(ip_s, "Wi-Fi", sizeof(ip_s));
            net_col = g_th->text_muted;
        } else if (g_net_status.has_nic) {
            g_strcpy_lim(ip_s, "No DHCP", sizeof(ip_s));
        } else {
            g_strcpy_lim(ip_s, "No Link", sizeof(ip_s));
        }
        i32 ipw = gfx_text_w(&g_font_ui12, ip_s);
        if (ipw > 98) ipw = 98;
        i32 ip_x = ix - ipw - 22;
        i32 gx = ip_x - 14, gy = MENUBAR_H / 2 + 5;
        gfx_draw_arc(gx, gy, 9, 2, 0.875f, 0.125f, net_col);
        gfx_draw_arc(gx, gy, 5, 2, 0.875f, 0.125f, net_col);
        gfx_fill_circle(gx, gy - 1, 2, net_col);
        gfx_draw_text_trunc(&g_font_ui12, ip_x, (MENUBAR_H - g_font_ui12.line_height) / 2, 98, ip_s, g_th->text_secondary);
    }
    gfx_fill_circle(ix, MENUBAR_H / 2, 3, g_th->ok);
    gfx_draw_text(&g_font_ui12, ix + 9, (MENUBAR_H - g_font_ui12.line_height) / 2, g_input_badge, g_th->text_secondary);

    Rect cb = menubar_clip_btn_rect();
    if (g_clip_menu || pt_in_rect(g_cur_x, g_cur_y, cb)) {
        gfx_fill_rrect(cb.x, cb.y, cb.w, cb.h, 6, g_th->surface_hover);
        gfx_stroke_rrect(cb.x, cb.y, cb.w, cb.h, 6, g_th->border_subtle);
    }
    u32 ccol = g_clip_menu ? g_th->accent : g_th->text_secondary;
    gfx_stroke_rrect(cb.x + 7, cb.y + 6, 12, 12, 2, ccol);
    gfx_fill_rrect(cb.x + 10, cb.y + 4, 6, 4, 1, ccol);
    gfx_hline(cb.x + 10, cb.y + 11, 6, ccol);
    gfx_hline(cb.x + 10, cb.y + 14, 4, ccol);
    if (g_clip.count > 0U) {
        gfx_fill_circle(cb.x + 20, cb.y + 6, 2, g_th->accent);
    }

    Rect bb = menubar_battery_btn_rect();
    if (g_battery_menu || pt_in_rect(g_cur_x, g_cur_y, bb)) {
        gfx_fill_rrect(bb.x, bb.y, bb.w, bb.h, 6, g_th->surface_hover);
    }
    u32 bcol = battery_accent_color();
    i32 bpct = (g_battery.has_battery && g_battery.pct_valid) ? (i32)g_battery.pct
               : ((g_battery.has_battery || !g_battery.ac_online) ? -1 : -2);
    draw_battery_glyph(bb.x + 6, bb.y + (bb.h - 11) / 2, 20, 11, 2, 5, bcol, bpct, g_battery.charging != 0);
    char btxt[12]; usize bp = 0;
    if (g_battery.has_battery && g_battery.pct_valid) {
        bp += g_fmt_u64(btxt + bp, sizeof(btxt) - bp, g_battery.pct);
        g_append(btxt, &bp, sizeof(btxt), "%");
    } else if (g_battery.has_battery) {
        g_append(btxt, &bp, sizeof(btxt), "BAT?");
    } else if (!g_battery.ac_online) {
        g_append(btxt, &bp, sizeof(btxt), "PWR?");
    } else {
        g_append(btxt, &bp, sizeof(btxt), "AC");
    }
    gfx_draw_text(&g_font_ui12, bb.x + 31, (MENUBAR_H - g_font_ui12.line_height) / 2, btxt,
                  ((g_battery.has_battery && !g_battery.pct_valid) || !g_battery.ac_online) ? g_th->text_muted : g_th->text_secondary);

    Rect tb = menubar_theme_btn_rect();
    if (g_theme_menu || pt_in_rect(g_cur_x, g_cur_y, tb)) {
        gfx_fill_rrect(tb.x, tb.y, tb.w, tb.h, 6, g_th->surface_hover);
        gfx_stroke_rrect(tb.x, tb.y, tb.w, tb.h, 6, g_th->border_subtle);
    }
    /* Dual-tone ringed theme orb */
    i32 tcx = tb.x + tb.w / 2, tcy = tb.y + tb.h / 2;
    gfx_fill_circle(tcx, tcy, 6, g_th->wp_glow1);
    gfx_fill_circle(tcx + 1, tcy - 1, 4, g_th->accent);
    gfx_stroke_circle(tcx, tcy, 6, g_th->border_light);

    Rect pb = menubar_power_btn_rect();
    if (g_power_menu || pt_in_rect(g_cur_x, g_cur_y, pb)) {
        gfx_fill_rrect(pb.x, pb.y, pb.w, pb.h, 6, ARGB(56, 239, 98, 92));
        gfx_stroke_rrect(pb.x, pb.y, pb.w, pb.h, 6, ARGB(92, 239, 98, 92));
    }
    gfx_draw_power_icon(pb.x + pb.w / 2, pb.y + pb.h / 2, g_power_menu ? g_th->danger : g_th->text_primary);
}

static void draw_crash_shield(Window *w, i32 cx, i32 cy, i32 cw, i32 ch) {
    i32 card_w = cw - 48;
    if (card_w > 460) card_w = 460;
    i32 card_h = 248;
    if (card_h > ch - 20) card_h = ch - 20;
    i32 card_x = cx + (cw - card_w) / 2;
    i32 card_y = cy + (ch - card_h) / 2;

    gfx_draw_shadow_ex(card_x, card_y, card_w, card_h, 16, 18, g_th->is_light ? 38 : 80, 6);
    gfx_fill_rrect(card_x, card_y, card_w, card_h, 16, g_th->card_bg_alt);
    gfx_stroke_rrect(card_x, card_y, card_w, card_h, 16, g_th->warn);

    gfx_draw_shield_icon(card_x + card_w / 2, card_y + 38, 40, g_th->ok);

    Rect t_r = { card_x + 16, card_y + 66, card_w - 32, 26 };
    gfx_draw_text_center(&g_font_ui15b, t_r, "Process Isolated by Olive Crash Shield", g_th->text_primary);

    Rect s_r = { card_x + 16, card_y + 92, card_w - 32, 20 };
    gfx_draw_text_center(&g_font_ui12, s_r, "Kernel, compositor, and other apps remain completely safe.", g_th->text_secondary);

    /* Technical fault summary pill */
    Rect info_r = { card_x + 24, card_y + 122, card_w - 48, 52 };
    gfx_fill_rrect(info_r.x, info_r.y, info_r.w, info_r.h, 10, g_th->term_bg);
    gfx_stroke_rrect(info_r.x, info_r.y, info_r.w, info_r.h, 10, g_th->border_subtle);

    char l1[96], l2[96];
    usize p1 = 0, p2 = 0;
    g_append(l1, &p1, sizeof(l1), g_app_meta[w->id].title);
    g_append(l1, &p1, sizeof(l1), " (PID ");
    p1 += g_fmt_u64(l1 + p1, sizeof(l1) - p1, w->crash_pid);
    g_append(l1, &p1, sizeof(l1), ")  -  ");
    g_append(l1, &p1, sizeof(l1), w->crash_vec || w->crash_exit <= -128 ? wm_fault_name(w->crash_vec) : "Terminated");

    g_append(l2, &p2, sizeof(l2), "exit=");
    p2 += g_fmt_i64(l2 + p2, sizeof(l2) - p2, w->crash_exit);
    g_append(l2, &p2, sizeof(l2), "  RIP=0x");
    p2 += g_fmt_hex(l2 + p2, sizeof(l2) - p2, w->crash_rip, 8);
    g_append(l2, &p2, sizeof(l2), "  CR2=0x");
    p2 += g_fmt_hex(l2 + p2, sizeof(l2) - p2, w->crash_cr2, 8);

    gfx_draw_text_trunc(&g_font_ui12, info_r.x + 12, info_r.y + 8, info_r.w - 24, l1, g_th->warn);
    gfx_draw_text_trunc(&g_font_mono13, info_r.x + 12, info_r.y + 28, info_r.w - 24, l2, g_th->text_muted);

    Rect rb, cb;
    crash_btn_rects(w, &rb, &cb);
    gfx_fill_rrect(rb.x, rb.y, rb.w, rb.h, 10, w->hover_crash_btn == 1 ? g_th->accent_hover : g_th->accent);
    gfx_draw_text_center(&g_font_ui14, rb, "Restart App", g_th->accent_text);

    gfx_fill_rrect(cb.x, cb.y, cb.w, cb.h, 10, w->hover_crash_btn == 2 ? g_th->surface_hover : g_th->pill_bg);
    gfx_stroke_rrect(cb.x, cb.y, cb.w, cb.h, 10, g_th->border_subtle);
    gfx_draw_text_center(&g_font_ui14, cb, "Close", g_th->text_primary);
}

static void draw_window(Window *w, bool use_live_blur, bool skip_content_blit) {
    bool active = (w->id == g_focused);
    Rect r = w->rect;

    gfx_draw_shadow_ex(r.x, r.y, r.w, r.h, WIN_RADIUS, active ? 34 : 22,
                       active ? (g_th->is_light ? 64 : 112) : (g_th->is_light ? 34 : 62), active ? 14 : 8);
    gfx_draw_shadow_ex(r.x, r.y, r.w, r.h, WIN_RADIUS, 6,
                       active ? (g_th->is_light ? 38 : 76) : (g_th->is_light ? 20 : 40), 2);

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

    if (use_live_blur) {
        gfx_frost_rrect_live(r.x, r.y, r.w, r.h, WIN_RADIUS,
                             active ? g_th->win_glass : (g_th->win_glass & 0x00FFFFFFU) | (218U << 24));
    } else {
        gfx_frost_rrect(r.x, r.y, r.w, r.h, WIN_RADIUS,
                        active ? g_th->win_glass : (g_th->win_glass & 0x00FFFFFFU) | (218U << 24));
    }

    Rect prev_clip = gfx_get_clip();
    gfx_set_clip(rect_intersect((Rect){ r.x, r.y, r.w, TITLEBAR_H }, prev_clip));
    gfx_fill_rrect_vgrad(r.x, r.y, r.w, TITLEBAR_H + WIN_RADIUS, WIN_RADIUS,
                         active ? g_th->title_top : g_th->win_title_idle,
                         active ? g_th->win_title_active : g_th->win_title_idle);
    gfx_set_clip(prev_clip);
    gfx_hline(r.x + 1, r.y + TITLEBAR_H - 1, r.w - 2, g_th->border_subtle);

    i32 cy = r.y + TITLEBAR_H / 2;
    u32 idle_dot = g_th->is_light ? RGB(204, 200, 192) : RGB(62, 66, 64);
    u32 cols[3] = {
        active ? RGB(242, 95, 87)  : idle_dot,
        active ? RGB(245, 190, 72) : idle_dot,
        active ? RGB(92, 204, 108) : idle_dot,
    };
    for (int i = 0; i < 3; i++) {
        i32 cx = r.x + 20 + i * 20;
        gfx_fill_circle(cx, cy, 6, cols[i]);
        gfx_stroke_circle(cx, cy, 6, ARGB(g_th->is_light ? 48 : 78, 0, 0, 0));
        if (active && w->hover_ctrl == 0) {
            gfx_blend_px(cx - 2, cy - 2, 0xFFFFFFU, 130);
            gfx_blend_px(cx - 1, cy - 2, 0xFFFFFFU, 72);
        }
        if (w->hover_ctrl > 0) {
            u32 gc = ARGB(215, 24, 24, 24);
            if (i == 0) { gfx_draw_line_aa(cx - 2, cy - 2, cx + 2, cy + 2, gc); gfx_draw_line_aa(cx + 2, cy - 2, cx - 2, cy + 2, gc); }
            else if (i == 1) gfx_hline(cx - 3, cy, 6, gc);
            else gfx_draw_line_aa(cx - 2, cy + 2, cx + 2, cy - 2, gc);
        }
    }

    i32 tw = gfx_text_w(&g_font_ui15b, w->title);
    bool show_ico = (r.w >= 260);
    i32 ico_sz = 18;
    i32 block_w = show_ico ? (ico_sz + 7 + tw) : tw;
    i32 bx = r.x + (r.w - block_w) / 2;
    if (show_ico) {
        gfx_draw_app_icon(w->id, bx, r.y + (TITLEBAR_H - ico_sz) / 2, ico_sz);
        bx += ico_sz + 7;
    }
    gfx_draw_text(&g_font_ui15b, bx, r.y + (TITLEBAR_H - g_font_ui15b.line_height) / 2,
                  w->title, active ? g_th->text_primary : g_th->text_secondary);

    /* Subtle right-side subtitle + isolated PID pill badge */
    char sub[36];
    usize sp = 0;
    if (w->crashed) {
        g_append(sub, &sp, sizeof(sub), "crashed");
    } else {
        g_append(sub, &sp, sizeof(sub), w->subtitle);
        u32 pid = host_get_pid(w->id);
        if (pid > 0 && r.w >= 340) {
            if (sp > 0) g_append(sub, &sp, sizeof(sub), "  #");
            else g_append(sub, &sp, sizeof(sub), "#");
            sp += g_fmt_u64(sub + sp, sizeof(sub) - sp, pid);
        }
    }
    if (sub[0]) {
        i32 sw = gfx_text_w(&g_font_ui12, sub);
        if (r.w >= 380) {
            i32 pw = sw + 14;
            i32 ph = 20;
            i32 px_r = r.x + r.w - pw - 10;
            i32 py_r = r.y + (TITLEBAR_H - ph) / 2;
            u32 pbg = w->crashed ? ARGB(44, 242, 188, 78) : g_th->pill_bg;
            gfx_fill_rrect(px_r, py_r, pw, ph, 6, pbg);
            gfx_stroke_rrect(px_r, py_r, pw, ph, 6, w->crashed ? g_th->warn : g_th->border_subtle);
            gfx_draw_text_center(&g_font_ui12, (Rect){ px_r, py_r, pw, ph }, sub,
                                 w->crashed ? g_th->warn : g_th->text_muted);
        } else {
            gfx_draw_text(&g_font_ui12, r.x + r.w - sw - 14,
                          r.y + (TITLEBAR_H - g_font_ui12.line_height) / 2,
                          sub, w->crashed ? g_th->warn : g_th->text_muted);
        }
    }

    Rect content = rect_intersect((Rect){ r.x + 1, r.y + TITLEBAR_H, r.w - 2, r.h - TITLEBAR_H - 1 }, prev_clip);
    if (content.w > 0 && content.h > 0) {
        gfx_set_clip(content);
        if (w->crashed) {
            draw_crash_shield(w, r.x + 1, r.y + TITLEBAR_H, r.w - 2, r.h - TITLEBAR_H - 1);
        } else if (!skip_content_blit) {
            u32 sw = 0, sh = 0, sstride = 0;
            const u32 *px = host_get_pixels(w->id, &sw, &sh, &sstride);
            if (px) {
                i32 bw = (i32)sw < (r.w - 2) ? (i32)sw : (r.w - 2);
                i32 bh = (i32)sh < (r.h - TITLEBAR_H - 1) ? (i32)sh : (r.h - TITLEBAR_H - 1);
                gfx_blit_premul_surface(r.x + 1, r.y + TITLEBAR_H, bw, bh, px, (i32)sstride);
            } else {
                gfx_draw_text_center(&g_font_ui12, (Rect){ r.x + 1, r.y + TITLEBAR_H, r.w - 2, r.h - TITLEBAR_H - 1 },
                                     "Starting isolated process...", g_th->text_muted);
            }
        }
        gfx_set_clip(prev_clip);
    }

    gfx_stroke_rrect(r.x, r.y, r.w, r.h, WIN_RADIUS, w->crashed ? g_th->warn : (active ? g_th->win_border : g_th->border_subtle));
    gfx_hline(r.x + WIN_RADIUS, r.y, r.w - 2 * WIN_RADIUS, active ? g_th->glass_hi : g_th->border_subtle);

    float fcx = (float)r.x + (float)r.w * 0.5f;
    float fcy = (float)r.y + (float)r.h * 0.5f;
    float hw = (float)r.w * 0.5f, hh = (float)r.h * 0.5f, fr = (float)WIN_RADIUS;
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
    Rect d = dock_rect();
    gfx_draw_shadow_ex(d.x, d.y, d.w, d.h, DOCK_RADIUS, 28, g_th->is_light ? 56 : 108, 12);
    gfx_draw_shadow_ex(d.x, d.y, d.w, d.h, DOCK_RADIUS, 6, g_th->is_light ? 30 : 62, 3);
    gfx_draw_frost_panel(d.x, d.y, d.w, d.h, DOCK_RADIUS, g_th->glass_tint);

    i32 hov_top = d.y, hov_cx = d.x;
    const char *hov_lbl = NULL;

    for (int i = 0; i < g_dock_count; i++) {
        int id = g_dock_ids[i];
        Rect ir = dock_item_rect(i);
        float sc = s_dock_scale[i];
        i32 sz = (i32)((float)DOCK_ICON_SZ * sc);
        i32 cx_slot = ir.x + DOCK_ICON_SZ / 2;
        i32 ix = cx_slot - sz / 2;
        i32 iy = (ir.y + DOCK_ICON_SZ) - sz;
        /* Grounded soft contact shadow under every dock icon */
        gfx_draw_shadow_ex(ix + 3, iy + sz - 4, sz - 6, 4, 2,
                           sc > 1.04f ? 9 : 6,
                           g_th->is_light ? (sc > 1.04f ? 42 : 28) : (sc > 1.04f ? 84 : 58),
                           2);

        if (id == -1) {
            gfx_draw_launcher_icon(ix, iy, sz);
            gfx_vline_fade(ir.x + DOCK_ICON_SZ + 11, d.y + 12, d.h - 24, g_th->border_light);
            if (g_hover_dock == i) { hov_top = iy; hov_cx = cx_slot; hov_lbl = "All Apps (Alt+Space)"; }
            if (g_launcher_open) {
                gfx_fill_rrect(cx_slot - 8, d.y + d.h - 8, 16, 5, 2, g_th->accent_soft);
                gfx_fill_rrect(cx_slot - 6, d.y + d.h - 7, 12, 3, 2, g_th->accent);
            }
        } else if (id == -2) {
            gfx_vline_fade(ir.x - 11, d.y + 12, d.h - 24, g_th->border_light);
            gfx_draw_dock_power_icon(ix, iy, sz);
            if (g_hover_dock == i) { hov_top = iy; hov_cx = cx_slot; hov_lbl = "Power"; }
        } else {
            gfx_draw_app_icon((AppId)id, ix, iy, sz);
            if (g_hover_dock == i) { hov_top = iy; hov_cx = cx_slot; hov_lbl = g_app_meta[id].title; }
            if (g_wins[id].open) {
                if (g_wins[id].crashed) {
                    gfx_fill_circle(cx_slot, d.y + d.h - 6, 3, g_th->warn);
                } else if (g_focused == (AppId)id && !g_wins[id].minimized) {
                    gfx_fill_rrect(cx_slot - 8, d.y + d.h - 8, 16, 5, 2, g_th->accent_soft);
                    gfx_fill_rrect(cx_slot - 6, d.y + d.h - 7, 12, 3, 2, g_th->accent);
                } else {
                    gfx_fill_circle(cx_slot, d.y + d.h - 6, 2, g_th->text_muted);
                }
            }
        }
    }

    if (hov_lbl) {
        i32 tw = gfx_text_w(&g_font_ui12, hov_lbl) + 22;
        i32 tx = hov_cx - tw / 2;
        i32 ty = hov_top - 16 - 26;
        if (ty < MENUBAR_H + 4) ty = d.y - 40;
        gfx_draw_shadow_ex(tx, ty, tw, 26, 10, 12, g_th->is_light ? 48 : 92, 4);
        gfx_draw_frost_panel(tx, ty, tw, 26, 10, (g_th->glass_tint & 0x00FFFFFFU) | (222U << 24));
        /* Delicate downward caret pointing to hovered icon */
        float cpx[3] = { -5.0f, 5.0f, 0.0f };
        float cpy[3] = { 0.0f, 0.0f, 5.0f };
        gfx_fill_polygon_aa(cpx, cpy, 3, hov_cx, ty + 25,
                            (g_th->glass_tint & 0x00FFFFFFU) | (222U << 24));
        gfx_draw_text_center(&g_font_ui12, (Rect){ tx, ty, tw, 26 }, hov_lbl, g_th->text_primary);
    }
}

static void draw_launcher(void) {
    Rect lr = launcher_rect();
    gfx_fill_rect(0, MENUBAR_H, (i32)g_fb_w, (i32)g_fb_h - MENUBAR_H, ARGB(g_th->is_light ? 64 : 112, 0, 0, 0));
    gfx_draw_shadow_ex(lr.x, lr.y, lr.w, lr.h, 24, 34, g_th->is_light ? 64 : 120, 12);
    gfx_draw_frost_panel(lr.x, lr.y, lr.w, lr.h, 24, (g_th->glass_tint & 0x00FFFFFFU) | (222U << 24));

    /* Search box with magnifying glass icon */
    Rect sb = { lr.x + 28, lr.y + 24, lr.w - 56, 42 };
    gfx_fill_rrect(sb.x, sb.y, sb.w, sb.h, 13, g_th->term_bg);
    gfx_stroke_rrect(sb.x, sb.y, sb.w, sb.h, 13, g_launcher_qlen > 0 ? g_th->accent : g_th->border_subtle);
    gfx_stroke_circle(sb.x + 21, sb.y + 19, 6, g_th->text_muted);
    gfx_draw_line_aa(sb.x + 25, sb.y + 23, sb.x + 30, sb.y + 28, g_th->text_muted);
    if (g_launcher_qlen == 0) {
        char hint[72]; usize hp = 0;
        g_append(hint, &hp, sizeof(hint), "Search ");
        hp += g_fmt_u64(hint + hp, sizeof(hint) - hp, APP_COUNT);
        g_append(hint, &hp, sizeof(hint), " isolated Olive OS apps... (type to filter, Esc to close)");
        gfx_draw_text(&g_font_ui14, sb.x + 40, sb.y + (sb.h - g_font_ui14.line_height) / 2,
                      hint, g_th->text_muted);
    } else {
        gfx_draw_text(&g_font_ui14, sb.x + 40, sb.y + (sb.h - g_font_ui14.line_height) / 2,
                      g_launcher_query, g_th->text_primary);
    }

    launcher_rebuild_list();
    for (int i = 0; i < g_launcher_cnt; i++) {
        int id = g_launcher_list[i];
        Rect cr = launcher_card_rect(i);
        bool hov = (g_launcher_hover == i);
        if (hov) {
            gfx_fill_rrect_vgrad(cr.x, cr.y, cr.w, cr.h, 14,
                                 g_th->is_light ? ARGB(34, 42, 48, 36) : ARGB(38, 255, 255, 255),
                                 g_th->surface_hover);
            gfx_stroke_rrect(cr.x, cr.y, cr.w, cr.h, 14, g_th->border_light);
        }
        i32 isz = g_fb_w >= 1600U ? 52 : 48;
        i32 ix = cr.x + (cr.w - isz) / 2;
        i32 iy = cr.y + 6;
        gfx_draw_shadow_ex(ix + 4, iy + isz - 4, isz - 8, 4, 2, 7, g_th->is_light ? 30 : 62, 3);
        gfx_draw_app_icon((AppId)id, ix, iy, isz);

        /* Ringed status dot (green = running, amber = crashed) */
        if (g_wins[id].crashed || host_is_running((AppId)id)) {
            u32 dot_c = g_wins[id].crashed ? g_th->warn : g_th->ok;
            gfx_fill_circle(ix + isz - 3, iy + 3, 5, g_th->is_light ? RGB(248, 246, 240) : RGB(18, 22, 18));
            gfx_fill_circle(ix + isz - 3, iy + 3, 3, dot_c);
        }

        Rect tr = { cr.x + 4, cr.y + isz + 10, cr.w - 8, 18 };
        gfx_draw_text_center(&g_font_ui12, tr, g_app_meta[id].title, g_th->text_primary);
        Rect sr = { cr.x + 4, cr.y + isz + 26, cr.w - 8, 16 };
        gfx_draw_text_center(&g_font_ui12, sr, g_app_meta[id].category, g_th->text_muted);
    }

    /* Footer count */
    char foot[72];
    usize fp = 0;
    fp += g_fmt_u64(foot + fp, sizeof(foot) - fp, (u64)g_launcher_cnt);
    g_append(foot, &fp, sizeof(foot), " isolated Ring 3 processes  -  hardware CR3 & Crash Shield active");
    Rect fr = { lr.x + 28, lr.y + lr.h - 32, lr.w - 56, 20 };
    gfx_draw_text_center(&g_font_ui12, fr, foot, g_th->text_muted);
}

static void draw_menus(void) {
    u32 menu_tint = (g_th->glass_tint & 0x00FFFFFFU) | (218U << 24);
    if (g_clock_menu) {
        Rect r = clock_menu_rect();
        gfx_draw_shadow_ex(r.x, r.y, r.w, r.h, 14, 20, g_th->is_light ? 56 : 118, 8);
        gfx_draw_frost_panel(r.x, r.y, r.w, r.h, 14, menu_tint);

        OliveTimeInfo ti;
        g_memset(&ti, 0, sizeof(ti));
        bool valid = (sys_get_time_info(&ti) == OLIVE_OK && ti.wall_valid);
        OliveDateTime dt;
        olive_tz_zero(&dt, sizeof(dt));
        if (valid) {
            olive_unix_to_datetime(ti.unix_sec, &ti, &dt);
        } else {
            dt.year = 2026; dt.month = 12; dt.day = 25;
            olive_tz_copy(dt.tz_abbr, "UTC", sizeof(dt.tz_abbr));
        }

        /* Hero time + date card */
        i32 hx = r.x + 12, hy = r.y + 12, hw = r.w - 24;
        gfx_fill_rrect(hx, hy, hw, 82, 10, g_th->card_bg_alt);
        gfx_stroke_rrect(hx, hy, hw, 82, 10, g_th->border_subtle);
        char tbuf[16], dbuf[48], zbadge[28];
        if (valid) {
            olive_format_datetime(&dt, ti.unix_sec, "%H:%M:%S", tbuf, sizeof(tbuf));
            olive_format_datetime(&dt, ti.unix_sec, "%A, %B %e, %Y", dbuf, sizeof(dbuf));
        } else {
            g_strcpy_lim(tbuf, "--:--:--", sizeof(tbuf));
            g_strcpy_lim(dbuf, "Wall clock unavailable", sizeof(dbuf));
        }
        gfx_draw_text(&g_font_ui28, hx + 12, hy + 10, tbuf, g_th->text_primary);
        gfx_draw_text_trunc(&g_font_ui12, hx + 12, hy + 52, hw - 24, dbuf, g_th->text_secondary);

        char obuf[8];
        olive_format_offset(dt.tz_offset_min, true, obuf, sizeof(obuf));
        usize zp = 0;
        g_append(zbadge, &zp, sizeof(zbadge), dt.tz_abbr[0] ? dt.tz_abbr : "UTC");
        g_append(zbadge, &zp, sizeof(zbadge), " UTC");
        g_append(zbadge, &zp, sizeof(zbadge), obuf);
        i32 zw = gfx_text_w(&g_font_ui12, zbadge) + 14;
        Rect zr = { hx + hw - zw - 10, hy + 14, zw, 22 };
        gfx_fill_rrect(zr.x, zr.y, zr.w, zr.h, 6, g_th->accent_soft);
        gfx_draw_text_center(&g_font_ui12, zr, zbadge, g_th->accent);

        /* Mini month calendar */
        i32 cy = r.y + 104, ch = 152;
        gfx_fill_rrect(hx, cy, hw, ch, 10, g_th->card_bg_alt);
        gfx_stroke_rrect(hx, cy, hw, ch, 10, g_th->border_subtle);
        char mhdr[32];
        olive_format_datetime(&dt, ti.unix_sec, "%B %Y", mhdr, sizeof(mhdr));
        gfx_draw_text(&g_font_ui12, hx + 12, cy + 8, mhdr, g_th->text_primary);
        static const char *const wds[7] = { "S","M","T","W","T","F","S" };
        i32 cell_w = (hw - 16) / 7;
        for (int i = 0; i < 7; i++) {
            gfx_draw_text_center(&g_font_ui12, (Rect){ hx + 8 + i * cell_w, cy + 26, cell_w, 16 },
                                 wds[i], g_th->text_muted);
        }
        i64 first_day = olive_days_from_civil(dt.year, dt.month, 1U);
        u32 start_wd = olive_weekday_from_days(first_day);
        u32 dim = olive_days_in_month(dt.year, dt.month);
        for (u32 day = 1U; day <= dim; day++) {
            u32 slot = start_wd + (day - 1U);
            i32 col = (i32)(slot % 7U), row = (i32)(slot / 7U);
            Rect dr = { hx + 8 + col * cell_w + 3, cy + 44 + row * 17, cell_w - 6, 16 };
            bool is_today = valid && (day == dt.day);
            if (is_today) gfx_fill_rrect(dr.x, dr.y, dr.w, dr.h, 5, g_th->accent);
            char ds[4];
            g_fmt_u64(ds, sizeof(ds), day);
            gfx_draw_text_center(&g_font_ui12, dr, ds, is_today ? g_th->accent_text : g_th->text_secondary);
        }

        /* Quick Time Zone 2x3 chips */
        for (int i = 0; i < 6; i++) {
            int col = i % 3, row = i / 3;
            Rect qr = { hx + col * 106, r.y + 268 + row * 32, 100, 26 };
            bool cur = (ti.tz_name[0] && olive_tz_streq_ci(ti.tz_name, k_quick_tz[i]));
            bool hov = (g_hover_menu_idx == i);
            u32 bg = cur ? g_th->accent : (hov ? g_th->sel_bg : g_th->pill_bg);
            u32 fg = (cur || hov) ? g_th->accent_text : g_th->text_secondary;
            gfx_fill_rrect(qr.x, qr.y, qr.w, qr.h, 7, bg);
            if (!cur && !hov) gfx_stroke_rrect(qr.x, qr.y, qr.w, qr.h, 7, g_th->border_subtle);
            gfx_draw_text_center(&g_font_ui12, qr, k_quick_tz_lbl[i], fg);
        }

        /* Footer action buttons */
        Rect b_tz = { hx, r.y + 338, 202, 32 };
        Rect b_cal = { hx + 210, r.y + 338, 106, 32 };
        gfx_fill_rrect(b_tz.x, b_tz.y, b_tz.w, b_tz.h, 8, g_hover_menu_idx == 10 ? g_th->sel_bg : g_th->pill_bg);
        gfx_stroke_rrect(b_tz.x, b_tz.y, b_tz.w, b_tz.h, 8, g_th->border_subtle);
        gfx_draw_text_center(&g_font_ui12, b_tz, "Clock & Time Zones",
                             g_hover_menu_idx == 10 ? g_th->accent_text : g_th->text_primary);
        gfx_fill_rrect(b_cal.x, b_cal.y, b_cal.w, b_cal.h, 8, g_hover_menu_idx == 11 ? g_th->sel_bg : g_th->pill_bg);
        gfx_stroke_rrect(b_cal.x, b_cal.y, b_cal.w, b_cal.h, 8, g_th->border_subtle);
        gfx_draw_text_center(&g_font_ui12, b_cal, "Calendar",
                             g_hover_menu_idx == 11 ? g_th->accent_text : g_th->text_primary);
    }
    if (g_battery_menu) {
        Rect r = battery_menu_rect();
        gfx_draw_shadow_ex(r.x, r.y, r.w, r.h, 14, 20, g_th->is_light ? 56 : 118, 8);
        gfx_draw_frost_panel(r.x, r.y, r.w, r.h, 14, menu_tint);

        /* Hero Battery Card */
        i32 hx = r.x + 12, hy = r.y + 12, hw = r.w - 24, hh = 84;
        gfx_fill_rrect(hx, hy, hw, hh, 10, g_th->card_bg_alt);
        gfx_stroke_rrect(hx, hy, hw, hh, 10, g_th->border_subtle);
        gfx_draw_text(&g_font_ui14, hx + 12, hy + 10, "Battery & Power", g_th->text_primary);

        const char *prof = uacpi_profile_name(g_acpi_state.info.preferred_pm_profile);
        if (prof[0] == 'U') prof = "ACPI";
        i32 pw = gfx_text_w(&g_font_ui12, prof) + 16;
        Rect pr = { hx + hw - pw - 10, hy + 9, pw, 20 };
        gfx_fill_rrect(pr.x, pr.y, pr.w, pr.h, 6, g_th->accent_soft);
        gfx_draw_text_center(&g_font_ui12, pr, prof, g_th->accent);

        u32 bcol = battery_accent_color();
        i32 bpct = (g_battery.has_battery && g_battery.pct_valid) ? (i32)g_battery.pct
                   : ((g_battery.has_battery || !g_battery.ac_online) ? -1 : -2);
        draw_battery_glyph(hx + 12, hy + 44, 44, 22, 3, 10, bcol, bpct, g_battery.charging != 0);

        char hero[28]; usize hp = 0;
        if (g_battery.has_battery && g_battery.pct_valid) {
            hp += g_fmt_u64(hero + hp, sizeof(hero) - hp, g_battery.pct);
            g_append(hero, &hp, sizeof(hero), "%");
        } else if (g_battery.has_battery || !g_battery.ac_online) {
            g_append(hero, &hp, sizeof(hero), "Unknown");
        } else {
            g_append(hero, &hp, sizeof(hero), "AC Power");
        }
        gfx_draw_text(&g_font_ui15b, hx + 68, hy + 38, hero, g_th->text_primary);
        char bsub[48]; usize bsp = 0;
        g_append(bsub, &bsp, sizeof(bsub), g_battery.status_text);
        if (g_battery.cap_valid) {
            g_append(bsub, &bsp, sizeof(bsub), "  ");
            bsp += g_fmt_u64(bsub + bsp, sizeof(bsub) - bsp, g_battery.rem_cap);
            g_append(bsub, &bsp, sizeof(bsub), "/");
            bsp += g_fmt_u64(bsub + bsp, sizeof(bsub) - bsp, g_battery.full_cap);
        } else if (g_battery.volt_valid) {
            g_append(bsub, &bsp, sizeof(bsub), "  ");
            bsp += g_fmt_u64(bsub + bsp, sizeof(bsub) - bsp, g_battery.voltage_mv);
            g_append(bsub, &bsp, sizeof(bsub), " mV");
        }
        gfx_draw_text_trunc(&g_font_ui12, hx + 68, hy + 59, hw - 80, bsub, g_th->text_muted);

        /* 2-Column Live Telemetry Cards */
        i32 ty = r.y + 106, th = 78, cw = (hw - 10) / 2;
        gfx_fill_rrect(hx, ty, cw, th, 10, g_th->card_bg_alt);
        gfx_stroke_rrect(hx, ty, cw, th, 10, g_th->border_subtle);
        gfx_draw_text(&g_font_ui12, hx + 10, ty + 9, "THERMAL", g_th->text_muted);
        char tval[24]; usize tp = 0;
        if (g_acpi_tel.pkg_temp_valid || g_acpi_tel.cpu_temp_valid) {
            i32 tc = g_acpi_tel.pkg_temp_valid ? g_acpi_tel.pkg_temp_c : g_acpi_tel.cpu_temp_c;
            tp += g_fmt_u64(tval + tp, sizeof(tval) - tp, (u64)(tc > 0 ? tc : 0));
            g_append(tval, &tp, sizeof(tval), " C");
        } else {
            g_append(tval, &tp, sizeof(tval), "DTS n/a");
        }
        gfx_draw_text(&g_font_ui15b, hx + 10, ty + 30, tval, g_th->text_primary);
        char tsub[28]; usize tsp = 0;
        if (g_acpi_tel.tj_max_c > 0) {
            g_append(tsub, &tsp, sizeof(tsub), "TjMax ");
            tsp += g_fmt_u64(tsub + tsp, sizeof(tsub) - tsp, (u64)g_acpi_tel.tj_max_c);
            g_append(tsub, &tsp, sizeof(tsub), " C");
        } else {
            g_append(tsub, &tsp, sizeof(tsub), g_acpi_tel.hwp_supported ? "HWP active" : "No Intel DTS");
        }
        gfx_draw_text(&g_font_ui12, hx + 10, ty + 54, tsub, g_th->text_secondary);

        i32 fx = hx + cw + 10;
        gfx_fill_rrect(fx, ty, cw, th, 10, g_th->card_bg_alt);
        gfx_stroke_rrect(fx, ty, cw, th, 10, g_th->border_subtle);
        gfx_draw_text(&g_font_ui12, fx + 10, ty + 9, "ACPI / EC", g_th->text_muted);
        char fval[24]; usize fp = 0;
        fp += g_fmt_u64(fval + fp, sizeof(fval) - fp, g_acpi_state.info.table_count);
        g_append(fval, &fp, sizeof(fval), " tables");
        gfx_draw_text(&g_font_ui15b, fx + 10, ty + 30, fval, g_th->text_primary);
        char fsub[36]; usize fsp = 0;
        if (g_battery.diag_reg[0]) {
            g_append(fsub, &fsp, sizeof(fsub), g_battery.diag_reg);
        } else if (g_battery.has_ec) {
            g_append(fsub, &fsp, sizeof(fsub), "EC 0x");
            fsp += g_fmt_hex(fsub + fsp, sizeof(fsub) - fsp, g_battery.ec_status, 2);
        } else if (g_acpi_tel.pm_timer_valid) {
            g_append(fsub, &fsp, sizeof(fsub), "PM 3.58 MHz");
        } else {
            g_append(fsub, &fsp, sizeof(fsub), "EC none");
        }
        gfx_draw_text_trunc(&g_font_ui12, fx + 10, ty + 54, cw - 16, fsub, g_th->text_secondary);

        /* Sleep States & Devices Strip */
        i32 sy = r.y + 194, sh = 42;
        gfx_fill_rrect(hx, sy, hw, sh, 10, g_th->card_bg_alt);
        gfx_stroke_rrect(hx, sy, hw, sh, 10, g_th->border_subtle);
        static const int s_list[3] = { 3, 4, 5 };
        for (int k = 0; k < 3; k++) {
            int s = s_list[k];
            bool pres = g_acpi_state.aml.sleep[s].present || (s == 5 && g_acpi_state.info.has_s5);
            Rect sr = { hx + 10 + k * 42, sy + 10, 36, 22 };
            gfx_fill_rrect(sr.x, sr.y, sr.w, sr.h, 6, pres ? g_th->accent_soft : g_th->term_bg);
            char sl[4] = { 'S', (char)('0' + s), 0, 0 };
            gfx_draw_text_center(&g_font_ui12, sr, sl, pres ? g_th->accent : g_th->text_muted);
        }
        char devs[24]; usize dp = 0;
        dp += g_fmt_u64(devs + dp, sizeof(devs) - dp, g_acpi_state.aml.dev_count);
        g_append(devs, &dp, sizeof(devs), " AML devs");
        i32 dw = gfx_text_w(&g_font_ui12, devs);
        gfx_draw_text(&g_font_ui12, hx + hw - dw - 12, sy + 13, devs, g_th->text_secondary);

        /* Laptop Lid Switch & Close Policy Row */
        i32 ly = r.y + 246, lh = 34;
        gfx_fill_rrect(hx, ly, hw, lh, 8, g_th->card_bg_alt);
        gfx_stroke_rrect(hx, ly, hw, lh, 8, g_th->border_subtle);
        char ltxt[32]; usize ltp = 0;
        g_append(ltxt, &ltp, sizeof(ltxt), "Lid: ");
        g_append(ltxt, &ltp, sizeof(ltxt),
                 g_pm_info.lid_state == OLIVE_LID_OPEN ? "Open" :
                 (g_pm_info.lid_state == OLIVE_LID_CLOSED ? "Closed" : "n/a"));
        gfx_draw_text(&g_font_ui12, hx + 10, ly + 10, ltxt, g_th->text_secondary);
        Rect lpol = { r.x + 134, ly + 4, 152, 26 };
        gfx_fill_rrect(lpol.x, lpol.y, lpol.w, lpol.h, 6,
                       g_hover_menu_idx == 10 ? g_th->sel_bg : g_th->pill_bg);
        char ptxt[32]; usize ptp = 0;
        g_append(ptxt, &ptp, sizeof(ptxt), "Close: ");
        g_append(ptxt, &ptp, sizeof(ptxt), uacpi_lid_policy_name(g_pm_info.lid_policy));
        gfx_draw_text_center(&g_font_ui12, lpol, ptxt,
                             g_hover_menu_idx == 10 ? g_th->accent_text : g_th->text_primary);

        /* Action Buttons Row */
        static const char *btns[4] = { "Sleep", "Monitor", "Restart", "Shut Down" };
        for (int k = 0; k < 4; k++) {
            Rect br = { hx + k * 70, r.y + 294, 64, 34 };
            bool hov = (g_hover_menu_idx == k);
            u32 bg = (k == 3)
                ? (hov ? ARGB(220, 224, 82, 76) : ARGB(42, 239, 98, 92))
                : (k == 0
                    ? (hov ? g_th->accent : g_th->accent_soft)
                    : (hov ? g_th->sel_bg : g_th->pill_bg));
            u32 fg = (k == 3)
                ? (hov ? RGB(255, 255, 255) : g_th->danger)
                : (k == 0
                    ? (hov ? g_th->accent_text : g_th->accent)
                    : (hov ? g_th->accent_text : g_th->text_primary));
            gfx_fill_rrect(br.x, br.y, br.w, br.h, 8, bg);
            if (!hov && k != 3 && k != 0) gfx_stroke_rrect(br.x, br.y, br.w, br.h, 8, g_th->border_subtle);
            gfx_draw_text_center(&g_font_ui12, br, btns[k], fg);
        }
    }
    if (g_clip_menu) {
        static OliveClipMeta s_cm[OLIVE_CLIP_HIST_MAX];
        u32 cnt = wm_clip_list(s_cm, 8U);
        Rect r = clip_menu_rect();
        gfx_draw_shadow_ex(r.x, r.y, r.w, r.h, 14, 22, g_th->is_light ? 56 : 116, 8);
        gfx_draw_frost_panel(r.x, r.y, r.w, r.h, 14, menu_tint);

        char hdr[40]; usize hp = 0;
        g_append(hdr, &hp, sizeof(hdr), "Clipboard (");
        hp += g_fmt_u64(hdr + hp, sizeof(hdr) - hp, g_clip.count);
        g_append(hdr, &hp, sizeof(hdr), ")");
        gfx_draw_text(&g_font_ui14, r.x + 14, r.y + 10, hdr, g_th->text_primary);
        Rect clrb = { r.x + r.w - 84, r.y + 8, 72, 22 };
        gfx_fill_rrect(clrb.x, clrb.y, clrb.w, clrb.h, 6, g_th->pill_bg);
        gfx_draw_text_center(&g_font_ui12, clrb, "Clear All", g_th->danger);
        gfx_hline(r.x + 10, r.y + 36, r.w - 20, g_th->border_subtle);

        if (cnt == 0U) {
            gfx_draw_text_center(&g_font_ui12, (Rect){ r.x, r.y + 44, r.w, 34 },
                                 "Clipboard is empty (Alt+V)", g_th->text_muted);
        } else {
            for (u32 i = 0U; i < cnt; i++) {
                const OliveClipMeta *m = &s_cm[i];
                Rect ir = { r.x + 8, r.y + 40 + (i32)i * 40, r.w - 16, 36 };
                gfx_fill_rrect(ir.x, ir.y, ir.w, ir.h, 8, (i == 0U) ? g_th->accent_soft : g_th->card_bg_alt);
                u32 pcol = (m->flags & OLIVE_CLIP_FLAG_SENSITIVE) ? g_th->warn : g_th->text_primary;
                gfx_draw_text_trunc(&g_font_mono13, ir.x + 10, ir.y + 4, ir.w - 84, m->preview, pcol);
                char meta[96]; usize mp = 0;
                if (m->source_app < APP_COUNT) g_append(meta, &mp, sizeof(meta), g_app_meta[m->source_app].title);
                else g_append(meta, &mp, sizeof(meta), "System");
                g_append(meta, &mp, sizeof(meta), " - ");
                mp += g_fmt_u64(meta + mp, sizeof(meta) - mp, m->len);
                g_append(meta, &mp, sizeof(meta), "B ");
                g_append(meta, &mp, sizeof(meta), m->mime);
                if (m->flags & OLIVE_CLIP_FLAG_SENSITIVE) {
                    g_append(meta, &mp, sizeof(meta), " (");
                    mp += g_fmt_u64(meta + mp, sizeof(meta) - mp, m->ttl_left_sec);
                    g_append(meta, &mp, sizeof(meta), "s)");
                }
                gfx_draw_text_trunc(&g_font_ui12, ir.x + 10, ir.y + 20, ir.w - 84, meta, g_th->text_muted);

                Rect pinb = { r.x + r.w - 72, ir.y + 8, 34, 20 };
                bool is_pin = (m->flags & OLIVE_CLIP_FLAG_PINNED) != 0;
                gfx_fill_rrect(pinb.x, pinb.y, pinb.w, pinb.h, 5, is_pin ? g_th->accent : g_th->pill_bg);
                gfx_draw_text_center(&g_font_ui12, pinb, "Pin", is_pin ? g_th->accent_text : g_th->text_secondary);
                Rect delb = { r.x + r.w - 34, ir.y + 8, 22, 20 };
                gfx_fill_rrect(delb.x, delb.y, delb.w, delb.h, 5, g_th->pill_bg);
                gfx_draw_text_center(&g_font_ui12, delb, "X", g_th->danger);
            }
        }
    }
    if (g_power_menu) {
        Rect r = power_menu_rect();
        gfx_draw_shadow_ex(r.x, r.y, r.w, r.h, 12, 18, g_th->is_light ? 56 : 112, 8);
        gfx_draw_frost_panel(r.x, r.y, r.w, r.h, 12, menu_tint);
        static const char *items[3] = { "Sleep (Suspend)", "Restart Olive", "Shut Down..." };
        for (int i = 0; i < 3; i++) {
            Rect ir = { r.x + 6, r.y + 6 + i * 36, r.w - 12, 34 };
            bool hov = (g_hover_menu_idx == i);
            if (hov) gfx_fill_rrect(ir.x, ir.y, ir.w, ir.h, 7, i == 2 ? ARGB(220, 224, 82, 76) : g_th->sel_bg);
            u32 fg = hov ? (i == 2 ? RGB(255, 255, 255) : g_th->accent_text) : (i == 2 ? g_th->danger : g_th->text_primary);
            gfx_draw_text(&g_font_ui14, ir.x + 12, ir.y + (ir.h - g_font_ui14.line_height) / 2, items[i], fg);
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
        }
        Rect ar = { r.x + 6, r.y + 6 + THEME_COUNT * 34, r.w - 12, 32 };
        gfx_hline(r.x + 12, ar.y - 1, r.w - 24, g_th->border_subtle);
        if (g_hover_menu_idx == THEME_COUNT) gfx_fill_rrect(ar.x, ar.y, ar.w, ar.h, 7, g_th->sel_bg);
        gfx_draw_text(&g_font_ui14, ar.x + 12, ar.y + (ar.h - g_font_ui14.line_height) / 2,
                      "Wallpapers & Studio...", g_hover_menu_idx == THEME_COUNT ? g_th->accent_text : g_th->accent);
        if (g_gpu_info.flags & OLIVE_GPU_FLAG_BACKLIGHT) {
            i32 by = r.y + 6 + (THEME_COUNT + 1) * 34 + 6;
            gfx_hline(r.x + 12, by - 4, r.w - 24, g_th->border_subtle);
            Rect mbtn = { r.x + 10, by + 4, 24, 24 };
            Rect pbtn = { r.x + r.w - 72, by + 4, 24, 24 };
            gfx_fill_rrect(mbtn.x, mbtn.y, mbtn.w, mbtn.h, 6, g_th->pill_bg);
            gfx_fill_rrect(pbtn.x, pbtn.y, pbtn.w, pbtn.h, 6, g_th->pill_bg);
            gfx_draw_text_center(&g_font_ui14, mbtn, "-", g_th->text_primary);
            gfx_draw_text_center(&g_font_ui14, pbtn, "+", g_th->text_primary);
            i32 bx = r.x + 42, bw = r.w - 122;
            gfx_fill_rrect(bx, by + 13, bw, 6, 3, g_th->term_bg);
            u32 pct = g_gpu_info.brightness_pct;
            if (pct < 5U) pct = 5U;
            if (pct > 100U) pct = 100U;
            i32 fw = (bw * (i32)pct) / 100;
            if (fw > 0) gfx_fill_rrect(bx, by + 13, fw, 6, 3, g_th->accent);
            char ps[12];
            usize pp = 0;
            pp += g_fmt_u64(ps + pp, sizeof(ps) - pp, pct);
            g_append(ps, &pp, sizeof(ps), "%");
            gfx_draw_text(&g_font_ui12, r.x + r.w - 42, by + 8, ps, g_th->text_secondary);
        }
        if (g_audio_info.flags & OLIVE_AUDIO_FLAG_PRESENT) {
            i32 extra_bl = (g_gpu_info.flags & OLIVE_GPU_FLAG_BACKLIGHT) ? 44 : 0;
            i32 ay = r.y + 6 + (THEME_COUNT + 1) * 34 + extra_bl + 6;
            gfx_hline(r.x + 12, ay - 4, r.w - 24, g_th->border_subtle);
            bool muted = (g_audio_info.flags & OLIVE_AUDIO_FLAG_MUTED) != 0;
            Rect muteb = { r.x + 10, ay + 4, 24, 24 };
            Rect vdec  = { r.x + 38, ay + 4, 22, 24 };
            Rect vinc  = { r.x + r.w - 82, ay + 4, 22, 24 };
            Rect testb = { r.x + r.w - 54, ay + 4, 44, 24 };
            gfx_fill_rrect(muteb.x, muteb.y, muteb.w, muteb.h, 6, muted ? g_th->danger : g_th->pill_bg);
            gfx_fill_rrect(vdec.x, vdec.y, vdec.w, vdec.h, 6, g_th->pill_bg);
            gfx_fill_rrect(vinc.x, vinc.y, vinc.w, vinc.h, 6, g_th->pill_bg);
            gfx_fill_rrect(testb.x, testb.y, testb.w, testb.h, 6, g_th->accent_soft);
            gfx_draw_text_center(&g_font_ui12, muteb, "M", muted ? RGB(255,255,255) : g_th->text_primary);
            gfx_draw_text_center(&g_font_ui14, vdec, "-", g_th->text_primary);
            gfx_draw_text_center(&g_font_ui14, vinc, "+", g_th->text_primary);
            char vs[12]; usize vp = 0;
            if (muted) g_append(vs, &vp, sizeof(vs), "Mute");
            else { vp += g_fmt_u64(vs + vp, sizeof(vs) - vp, g_audio_info.volume_pct); g_append(vs, &vp, sizeof(vs), "%"); }
            gfx_draw_text_center(&g_font_ui12, testb, vs, g_th->accent);
            i32 bx = r.x + 66, bw = r.w - 152;
            gfx_fill_rrect(bx, ay + 13, bw, 6, 3, g_th->term_bg);
            u32 pct = muted ? 0U : (g_audio_info.volume_pct > 100U ? 100U : g_audio_info.volume_pct);
            i32 fw = (bw * (i32)pct) / 100;
            if (fw > 0) gfx_fill_rrect(bx, ay + 13, fw, 6, 3, g_th->info);
        }
    }
    if (g_ctx_menu) {
        Rect r = ctx_menu_rect();
        gfx_draw_shadow_ex(r.x, r.y, r.w, r.h, 12, 18, g_th->is_light ? 56 : 112, 8);
        gfx_draw_frost_panel(r.x, r.y, r.w, r.h, 12, menu_tint);
        static const char *items[6] = {
            "All Apps...", "Open Terminal", "Paint Studio", "Crash Lab", "Change Wallpaper", "Next Theme"
        };
        static const char *hints[6] = { "Alt+Spc", "Alt+1", "Alt+9", "Alt+0", "Alt+7", "Alt+T" };
        for (int i = 0; i < 6; i++) {
            Rect ir = { r.x + 6, r.y + 6 + i * 32, r.w - 12, 30 };
            bool hov = (g_hover_menu_idx == i);
            if (hov) gfx_fill_rrect(ir.x, ir.y, ir.w, ir.h, 7, g_th->sel_bg);
            gfx_draw_text(&g_font_ui14, ir.x + 12, ir.y + (ir.h - g_font_ui14.line_height) / 2,
                          items[i], hov ? g_th->accent_text : g_th->text_primary);
            i32 hw = gfx_text_w(&g_font_ui12, hints[i]);
            gfx_draw_text(&g_font_ui12, ir.x + ir.w - hw - 10, ir.y + (ir.h - g_font_ui12.line_height) / 2,
                          hints[i], hov ? g_th->accent_text : g_th->text_muted);
        }
    }
}

static void save_cursor_under(i32 x, i32 y) {
    for (i32 dy = 0; dy < CUR_SAVE_SZ; dy++) {
        i32 py = y + dy;
        for (i32 dx = 0; dx < CUR_SAVE_SZ; dx++) {
            i32 px = x + dx;
            if (px >= 0 && py >= 0 && px < (i32)g_fb_w && py < (i32)g_fb_h)
                g_cur_under[dy * CUR_SAVE_SZ + dx] = g_backbuf[(usize)py * g_fb_w + px];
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
    if (g_lid_blanked) {
        g_dirty_all = false;
        g_dirty_rect = (Rect){ 0, 0, 0, 0 };
        g_dirty_cursor_only = false;
        return;
    }
    bool full_scene = g_dirty_all;
    bool partial_scene = (!full_scene && g_dirty_rect.w > 0 && g_dirty_rect.h > 0);
    if (!full_scene && !partial_scene && !g_dirty_cursor_only) return;

    u64 t0 = sys_get_time_ns();
    if (!full_scene && !partial_scene && g_dirty_cursor_only) {
        if (g_hw_cursor_active) {
            u64 pos = ((u64)(u32)g_cur_y << 32) | (u32)g_cur_x;
            sys_gpu_ctl(INIT_CAP_SYSINFO, OLIVE_GPU_OP_CURSOR_POS, pos, 0);
            g_drawn_cur_x = g_cur_x;
            g_drawn_cur_y = g_cur_y;
            g_dirty_cursor_only = false;
            g_perf.cursor_frames++;
            g_perf.frame_time_us = (u32)((sys_get_time_ns() - t0) / 1000ULL);
            g_perf.dirty_pct = 0;
            g_perf_frames_sec++;
            return;
        }
        Rect old_r = { g_drawn_cur_x - 2, g_drawn_cur_y - 2, CUR_SAVE_SZ + 2, CUR_SAVE_SZ + 2 };
        Rect new_r = { g_cur_x - 2, g_cur_y - 2, CUR_SAVE_SZ + 2, CUR_SAVE_SZ + 2 };
        restore_cursor_under();
        save_cursor_under(g_cur_x, g_cur_y);
        gfx_reset_clip();
        gfx_draw_cursor(g_cur_x, g_cur_y, g_th->accent);
        if (gfx_hw_flip_active()) {
            i32 ux0 = old_r.x < new_r.x ? old_r.x : new_r.x;
            i32 uy0 = old_r.y < new_r.y ? old_r.y : new_r.y;
            i32 ux1 = (old_r.x + old_r.w) > (new_r.x + new_r.w) ? (old_r.x + old_r.w) : (new_r.x + new_r.w);
            i32 uy1 = (old_r.y + old_r.h) > (new_r.y + new_r.h) ? (old_r.y + old_r.h) : (new_r.y + new_r.h);
            gfx_present_frame((Rect){ ux0, uy0, ux1 - ux0, uy1 - uy0 });
        } else {
            gfx_present(old_r);
            gfx_present(new_r);
        }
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

    Rect old_c = { g_drawn_cur_x - 2, g_drawn_cur_y - 2, CUR_SAVE_SZ + 2, CUR_SAVE_SZ + 2 };
    Rect new_c = { g_cur_x - 2, g_cur_y - 2, CUR_SAVE_SZ + 2, CUR_SAVE_SZ + 2 };
    bool had_cur = g_cur_saved;
    bool cur_moved = (g_cur_x != g_drawn_cur_x || g_cur_y != g_drawn_cur_y);
    if (!g_hw_cursor_active) {
        restore_cursor_under();
    }

    gfx_set_clip(clip);
    gfx_blit_wallpaper(clip);

    if (g_snap_zone > 0) {
        Rect sr = snap_rect_for_zone(g_snap_zone);
        gfx_draw_frost_panel(sr.x, sr.y, sr.w, sr.h, WIN_RADIUS, g_th->accent_soft);
        gfx_stroke_rrect_thick(sr.x, sr.y, sr.w, sr.h, WIN_RADIUS, 2, g_th->accent);
    }

    int order[APP_COUNT];
    int n = 0;
    for (int i = 0; i < APP_COUNT; i++) if (g_wins[i].open && !g_wins[i].minimized) order[n++] = i;
    for (int i = 0; i < n; i++)
        for (int j = i + 1; j < n; j++)
            if (g_wins[order[j]].z_order < g_wins[order[i]].z_order) { int tmp = order[i]; order[i] = order[j]; order[j] = tmp; }

    /* Check if the topmost focused window can be promoted to Display Ver 13 HW Plane 2 */
    bool want_p2 = false;
    OliveGpuPlaneReq p2_req;
    g_memset(&p2_req, 0, sizeof(p2_req));
    AppId p2_app = APP_COUNT;
    if (n > 0 && g_hw_plane2_enabled && (g_gpu_info.flags & OLIVE_GPU_FLAG_HW_PLANE2) &&
        !g_launcher_open && !g_power_menu && !g_theme_menu && !g_battery_menu &&
        !g_clock_menu && !g_ctx_menu && g_toast_until_ns == 0 && g_snap_zone == 0) {
        Window *top = &g_wins[order[n - 1]];
        u32 surf_id = host_get_gpu_surf(top->id);
        u32 sw = 0, sh = 0, sstride = 0;
        if (top->id == g_focused && !top->crashed && !top->animating_rect &&
            surf_id >= OLIVE_GPU_SURF_USER_BASE && host_get_pixels(top->id, &sw, &sh, &sstride) != NULL) {
            i32 cx = top->rect.x + 1;
            i32 cy = top->rect.y + TITLEBAR_H;
            i32 bw = (i32)sw < (top->rect.w - 2) ? (i32)sw : (top->rect.w - 2);
            i32 bh = (i32)sh < (top->rect.h - TITLEBAR_H - 1) ? (i32)sh : (top->rect.h - TITLEBAR_H - 1);
            i32 safe_bot = (i32)g_fb_h - DOCK_H - DOCK_MARGIN_B - 4;
            if (cx >= 0 && cy >= MENUBAR_H && bw >= 16 && bh >= 16 &&
                cx + bw <= (i32)g_fb_w && cy + bh <= safe_bot) {
                want_p2 = true;
                p2_app = top->id;
                p2_req.enable = 1U;
                p2_req.surf_id = surf_id;
                p2_req.dst_x = cx; p2_req.dst_y = cy;
                p2_req.dst_w = (u32)bw; p2_req.dst_h = (u32)bh;
                p2_req.src_x = 0U; p2_req.src_y = 0U;
                p2_req.src_w = (u32)bw; p2_req.src_h = (u32)bh;
            }
        }
    }
    if (!want_p2 && g_plane2_active) {
        OliveGpuPlaneReq off;
        g_memset(&off, 0, sizeof(off));
        (void)sys_gpu_ctl(INIT_CAP_SYSINFO, OLIVE_GPU_OP_PLANE_SET, (u64)&off, 0);
        g_plane2_active = false;
    }

    for (int i = 0; i < n; i++) {
        Window *w = &g_wins[order[i]];
        Rect wr = { w->rect.x - 36, w->rect.y - 36, w->rect.w + 72, w->rect.h + 72 };
        bool skip_blit = want_p2 && (w->id == p2_app);
        if (full_scene || rect_intersect(wr, clip).w > 0) draw_window(w, i > 0, skip_blit);
    }

    if (full_scene || clip.y <= MENUBAR_H + 2) draw_menubar();
    if (full_scene || rect_intersect(dock_redraw_rect(), clip).w > 0) draw_dock();
    if (g_launcher_open) draw_launcher();
    if (g_power_menu || g_theme_menu || g_battery_menu || g_clock_menu || g_clip_menu || g_ctx_menu) draw_menus();

    if (g_toast_until_ns != 0) {
        u64 now = sys_get_time_ns();
        float age = (float)(now - g_toast_start_ns) / 220000000.0f;
        if (age > 1.0f) age = 1.0f;
        i32 slide = (i32)((1.0f - age) * 18.0f);
        i32 tw = gfx_text_w(&g_font_ui14, g_toast) + 46;
        i32 tx = ((i32)g_fb_w - tw) / 2;
        i32 ty = (i32)g_fb_h - DOCK_H - DOCK_MARGIN_B - 50 + slide;
        gfx_draw_shadow_ex(tx, ty, tw, 34, 17, 14, g_th->is_light ? 44 : 96, 5);
        gfx_draw_frost_panel(tx, ty, tw, 34, 17, (g_th->glass_tint & 0x00FFFFFFU) | (216U << 24));
        gfx_fill_circle(tx + 16, ty + 17, 3, g_th->accent);
        gfx_draw_text(&g_font_ui14, tx + 27, ty + (34 - g_font_ui14.line_height) / 2, g_toast, g_th->text_primary);
    }

    gfx_reset_clip();
    if (g_hw_cursor_active) {
        gfx_present_frame(clip);
        if (cur_moved) {
            u64 pos = ((u64)(u32)g_cur_y << 32) | (u32)g_cur_x;
            sys_gpu_ctl(INIT_CAP_SYSINFO, OLIVE_GPU_OP_CURSOR_POS, pos, 0);
            g_drawn_cur_x = g_cur_x;
            g_drawn_cur_y = g_cur_y;
        }
    } else {
        save_cursor_under(g_cur_x, g_cur_y);
        gfx_draw_cursor(g_cur_x, g_cur_y, g_th->accent);
        if (gfx_hw_flip_active()) {
            Rect flip_r = full_scene ? full : clip;
            if (!full_scene) {
                if (had_cur && cur_moved) flip_r = rect_union(flip_r, old_c);
                if (cur_moved || rect_intersect(new_c, clip).w > 0) flip_r = rect_union(flip_r, new_c);
            }
            gfx_present_frame(flip_r);
        } else {
            gfx_present(clip);
            if (!full_scene) {
                if (had_cur && cur_moved) gfx_present(old_c);
                if (cur_moved || rect_intersect(new_c, clip).w > 0) gfx_present(new_c);
            }
        }
    }
    if (want_p2) {
        if (sys_gpu_ctl(INIT_CAP_SYSINFO, OLIVE_GPU_OP_PLANE_SET, (u64)&p2_req, 0) == OLIVE_OK) {
            g_plane2_active = true;
        } else {
            g_plane2_active = false;
        }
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
