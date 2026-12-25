#pragma once

#include <olive/types.h>
#include <olive/bootinfo.h>
#include <olive/input.h>
#include <olive/net.h>
#include <olive/syscall.h>
#include <olive/wp_pak.h>
#include "fonts_aa.h"

/* ARGB color helper (0xAARRGGBB) */
#define ARGB(a, r, g, b) (((u32)(a) << 24) | ((u32)(r) << 16) | ((u32)(g) << 8) | ((u32)(b)))
#define RGB(r, g, b)     ARGB(255, r, g, b)

typedef struct {
    i32 x, y, w, h;
} Rect;

typedef struct {
    const char *name;
    bool is_light;
    u8   default_wp;
    /* Fallback procedural gradient colors */
    u32 wp_base;
    u32 wp_top;
    u32 wp_glow1;
    u32 wp_glow2;
    u32 wp_glow3;
    u32 wp_glow4;
    /* Chrome & glass */
    u32 menubar_bg;       /* semi-transparent */
    u32 dock_bg;          /* semi-transparent */
    u32 glass_tint;       /* ARGB tint over blurred wallpaper */
    u32 glass_hi;         /* top specular rim/sheen */
    u32 glass_border;     /* crisp hairline border */
    u32 glass_shadow;     /* shadow base RGB (0x00RRGGBB) */
    u32 border_light;     /* strong highlight edge */
    u32 border_subtle;    /* hairline divider */
    /* Windows & surfaces */
    u32 win_bg;           /* opaque/high-alpha fallback surface */
    u32 win_glass;        /* translucent tint blended over blurred wallpaper */
    u32 win_border;       /* outer hairline */
    u32 win_title_active;
    u32 win_title_idle;
    u32 title_top;
    u32 sidebar_tint;     /* translucent inner sidebar tint */
    u32 card_bg;
    u32 card_bg_alt;
    u32 term_bg;          /* ARGB terminal/code pane */
    u32 surface_hover;    /* neutral hover overlay */
    u32 track_bg;         /* slider/progress/pill track */
    u32 pill_bg;          /* subtle neutral pill fill */
    /* Typography */
    u32 text_primary;
    u32 text_secondary;
    u32 text_muted;
    /* Brand accent */
    u32 accent;
    u32 accent_soft;      /* translucent tint */
    u32 accent_hover;
    u32 accent_text;      /* text drawn on accent bg */
    u32 sel_bg;           /* menu/list active selection fill */
    /* Semantic */
    u32 danger;
    u32 warn;
    u32 ok;
    u32 info;
} Theme;

typedef enum {
    THEME_OBSIDIAN = 0, /* Olive Grove (dark botanical) */
    THEME_SLATE    = 1, /* Midnight Aurora (cool dark) */
    THEME_AMBER    = 2, /* Desert Dusk (warm dark) */
    THEME_IVORY    = 3, /* Ivory Terrace (light glass) */
    THEME_COUNT    = 4,
} ThemeId;

typedef enum {
    APP_TERMINAL   = 0,
    APP_MONITOR    = 1,
    APP_FILES      = 2,
    APP_NOTES      = 3,
    APP_CALC       = 4,
    APP_BROWSER    = 5,
    APP_APPEARANCE = 6,
    APP_COUNT      = 7,
} AppId;

typedef struct Window Window;

typedef struct {
    void (*draw)(Window *win, i32 cx, i32 cy, i32 cw, i32 ch);
    void (*on_key)(Window *win, u32 key, u32 mods);
    void (*on_mouse)(Window *win, i32 lx, i32 ly, i32 dx, i32 dy, u32 buttons, u32 evt_type, u32 btn_code, bool pressed);
    void (*on_scroll)(Window *win, i32 dy);
    void (*on_tick)(Window *win, u64 now_ns);
} AppVTable;

struct Window {
    AppId id;
    const char *title;
    const char *subtitle;
    Rect rect;
    Rect target_rect;
    Rect restore_rect;
    bool open;
    bool minimized;
    bool maximized;
    bool animating_rect;
    float open_anim;  /* 0..1 smooth pop-in / scale */
    float open_vel;
    i32  min_w;
    i32  min_h;
    i32  z_order;
    bool dragging;
    bool resizing;
    i32  drag_ox, drag_oy;
    i32  resize_sw, resize_sh;
    i32  resize_mx, resize_my;
    u8   hover_ctrl; /* 0=none, 1=close, 2=min, 3=max */
    const AppVTable *vt;
};

/* Global graphics surface */
extern u32 *g_backbuf;
extern u32 *g_wallpaper;
extern u32 *g_wp_prev;
extern u32 *g_wallblur;
extern u32  g_fb_w;
extern u32  g_fb_h;
extern u32  g_fb_stride;
extern u32  g_fb_format; /* OLIVE_FB_BGRX / OLIVE_FB_RGBX */
extern volatile u32 *g_fb_hw;

extern const Theme g_themes[THEME_COUNT];
extern ThemeId g_theme_id;
extern const Theme *g_th;

/* String/utility helpers (freestanding, fast word/SSE2 copy) */
void  g_memset(void *dst, int v, usize n);
void  g_memcpy(void *dst, const void *src, usize n);
void  g_strcpy_lim(char *dst, const char *src, usize cap);
usize g_fmt_u64(char *buf, usize cap, u64 val);
usize g_fmt_i64(char *buf, usize cap, i64 val);
usize g_fmt_hex(char *buf, usize cap, u64 val, int width);
void  g_append(char *buf, usize *pos, usize cap, const char *s);

/* Rect helpers */
static inline bool pt_in_rect(i32 px, i32 py, Rect r) {
    return px >= r.x && py >= r.y && px < r.x + r.w && py < r.y + r.h;
}
Rect rect_intersect(Rect a, Rect b);
Rect rect_union(Rect a, Rect b);

/* Rendering API */
void gfx_init(u32 *backbuf, u32 *wallpaper, u32 *wp_prev, u32 *wall_blur, volatile u32 *hw,
              u32 w, u32 h, u32 stride, u32 fmt);
void gfx_set_clip(Rect r);
void gfx_reset_clip(void);
Rect gfx_get_clip(void);
void gfx_build_wallpaper(const Theme *th);
void gfx_build_blur(void);
void gfx_blit_wallpaper(Rect r);
void gfx_blend_wallpapers(u32 *dst, const u32 *a, const u32 *b, u32 t256, usize count);
void gfx_blit_rgb565_rrect(i32 x, i32 y, i32 w, i32 h, i32 r, const u16 *src, i32 sw, i32 sh);
void gfx_present(Rect dirty);

void gfx_blend_px(i32 x, i32 y, u32 col, u8 alpha);
void gfx_fill_rect(i32 x, i32 y, i32 w, i32 h, u32 argb);
void gfx_fill_rrect(i32 x, i32 y, i32 w, i32 h, i32 r, u32 argb);
void gfx_fill_rrect_bottom(i32 x, i32 y, i32 w, i32 h, i32 r, u32 argb);
void gfx_fill_rrect_vgrad(i32 x, i32 y, i32 w, i32 h, i32 r, u32 top_argb, u32 bot_argb);
void gfx_stroke_rrect(i32 x, i32 y, i32 w, i32 h, i32 r, u32 argb);
void gfx_stroke_rrect_thick(i32 x, i32 y, i32 w, i32 h, i32 r, i32 thick, u32 argb);
void gfx_draw_shadow(i32 x, i32 y, i32 w, i32 h, i32 r, i32 spread, u8 max_alpha);
void gfx_draw_shadow_ex(i32 x, i32 y, i32 w, i32 h, i32 r, i32 spread, u8 max_alpha, i32 off_y);
void gfx_draw_glass_panel(i32 x, i32 y, i32 w, i32 h, i32 r, u32 tint_argb, u32 border_argb, u32 top_spec_argb);
void gfx_frost_rrect(i32 x, i32 y, i32 w, i32 h, i32 r, u32 tint_argb);
void gfx_draw_frost_panel(i32 x, i32 y, i32 w, i32 h, i32 r, u32 tint_argb);
void gfx_draw_arc(i32 cx, i32 cy, i32 rad, i32 thick, float a0, float a1, u32 argb);
void gfx_fill_polygon_aa(const float *px, const float *py, int n, i32 ox, i32 oy, u32 argb);
void gfx_draw_chevron(i32 cx, i32 cy, i32 sz, int dir, u32 argb, i32 thick);
void ui_card(i32 x, i32 y, i32 w, i32 h);
void gfx_fill_circle(i32 cx, i32 cy, i32 rad, u32 argb);
void gfx_stroke_circle(i32 cx, i32 cy, i32 rad, u32 argb);
void gfx_draw_line(i32 x0, i32 y0, i32 x1, i32 y1, u32 argb, i32 thick);
void gfx_draw_line_aa(i32 x0, i32 y0, i32 x1, i32 y1, u32 argb);
void gfx_hline(i32 x, i32 y, i32 w, u32 argb);
void gfx_vline(i32 x, i32 y, i32 h, u32 argb);

/* Typography */
i32  gfx_text_w(const AaFont *f, const char *s);
i32  gfx_text_wn(const AaFont *f, const char *s, usize len);
i32  gfx_draw_text(const AaFont *f, i32 x, i32 y, const char *s, u32 rgb);
i32  gfx_draw_textn(const AaFont *f, i32 x, i32 y, const char *s, usize len, u32 rgb);
i32  gfx_draw_text_center(const AaFont *f, Rect r, const char *s, u32 rgb);
void gfx_draw_text_trunc(const AaFont *f, i32 x, i32 y, i32 max_w, const char *s, u32 rgb);

/* Vector icons & cursor */
void gfx_draw_olive_logo(i32 cx, i32 cy, u32 accent, u32 berry);
void gfx_draw_olive_logo_sz(i32 cx, i32 cy, i32 size, u32 accent);
void gfx_draw_app_icon(AppId id, i32 x, i32 y, i32 size);
void gfx_draw_dock_power_icon(i32 x, i32 y, i32 size);
void gfx_draw_power_icon(i32 cx, i32 cy, u32 rgb);
void gfx_draw_power_icon_sz(i32 cx, i32 cy, i32 size, u32 rgb);
void gfx_draw_cursor(i32 x, i32 y, u32 accent);

/* OLVW Wallpaper Gallery Codec */
void wp_init(void);
int  wp_count(void);
const OliveWpEntry *wp_meta(int idx);
void wp_draw_thumb(int idx, i32 x, i32 y, i32 w, i32 h, i32 r);
bool wp_decode_to(int idx, u32 *dst_argb, u32 dst_w, u32 dst_h);

/* Ring 3 Growing Olive Tree Boot Splash */
void bootsplash_play(bool fast_fade);

/* Display Server / WM API */
typedef struct {
    u32 fps;
    u32 frame_time_us;
    u32 dirty_pct;
    u32 full_frames;
    u32 cursor_frames;
    u32 partial_frames;
} WmPerfStats;

void wm_init(void);
void wm_set_theme(ThemeId id);
void wm_set_wallpaper(int idx);
int  wm_get_wallpaper(void);
void wm_play_bootsplash(void);
void wm_open_app(AppId id);
void wm_focus_app(AppId id);
void wm_request_redraw(void);
void wm_request_redraw_rect(Rect r);
void wm_handle_event(const OliveInputEvent *ev);
void wm_tick(u64 now_ns);
void wm_render(void);
bool wm_is_animating(void);
void wm_get_cursor(i32 *x, i32 *y, u32 *btns);
u64  wm_get_event_counts(u64 *out_moves, u64 *out_clicks);
void wm_get_perf_stats(WmPerfStats *out);
void wm_show_toast(const char *msg);
void wm_open_power_menu(bool open);
void wm_open_theme_menu(bool open);

/* System info snapshot shared across Monitor, Menubar, Terminal */
extern OliveSysInfo g_sysinfo;
extern bool g_has_ramfs;
extern bool g_has_netd;
extern OliveNetStatus g_net_status;
extern u64  g_boot_ns;

/* App init & vtables */
void app_terminal_init(void);
const AppVTable *app_terminal_vtable(void);
void app_terminal_exec_serial(char c);
void app_terminal_print(const char *s);

void app_monitor_init(void);
const AppVTable *app_monitor_vtable(void);
void app_monitor_set_tab(int tab);

void app_files_init(void);
const AppVTable *app_files_vtable(void);
void app_files_refresh(void);

void app_notes_init(void);
const AppVTable *app_notes_vtable(void);
void app_notes_open_file(const char *name, const char *content, usize len);

void app_calc_init(void);
const AppVTable *app_calc_vtable(void);

void app_browser_init(void);
const AppVTable *app_browser_vtable(void);
void app_browser_navigate(const char *url);

void app_appearance_init(void);
const AppVTable *app_appearance_vtable(void);

/* Shared netd IPC helpers */
bool netd_get_status(OliveNetStatus *out);
bool netd_dhcp_acquire(OliveNetStatus *out, char *err, usize err_cap);
bool netd_ping_host(const char *host, u32 *out_ip, u32 *out_rtt_ms, char *err, usize err_cap);
bool netd_dns_lookup(const char *host, u32 *out_ip);
bool netd_http_fetch_vmo(const char *url, u32 vmo_cap, OliveHttpResp *resp_va);
void gui_fmt_ipv4(u32 ip, char *buf, usize cap);

/* Shared RAMFS IPC helpers */
i64 ramfs_list_names(char names[][24], u32 sizes[], i32 max_files);
i64 ramfs_read_file(const char *name, char *out, usize cap);
i64 ramfs_write_file(const char *name, const char *data, usize len);
i64 ramfs_remove_file(const char *name);
