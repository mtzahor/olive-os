#pragma once

#include <olive/types.h>
#include <olive/bootinfo.h>
#include <olive/input.h>
#include <olive/net.h>
#include <olive/gpu.h>
#include <olive/acpi.h>
#include <olive/syscall.h>
#include <olive/wp_pak.h>
#include <olive/wm_proto.h>
#include <olive/clipboard.h>
#include <olive/ramfs.h>
#include "themes_data.h"
#include "fonts_aa.h"

typedef struct {
    i32 x, y, w, h;
} Rect;

typedef struct Window Window;

struct Window {
    AppId id;
    const char *title;
    char subtitle[24];
    Rect rect;
    Rect target_rect;
    Rect restore_rect;
    bool open;
    bool minimized;
    bool maximized;
    bool animating_rect;
    float open_anim;  /* 0..1 smooth pop-in / scale */
    i32  min_w;
    i32  min_h;
    i32  z_order;
    bool dragging;
    bool resizing;
    i32  drag_ox, drag_oy;
    i32  resize_sw, resize_sh;
    i32  resize_mx, resize_my;
    u8   hover_ctrl; /* 0=none, 1=close, 2=min, 3=max */

    /* Crash Shield isolation state */
    bool crashed;
    u32  crash_pid;
    u32  crash_vec;
    i64  crash_exit;
    u64  crash_rip;
    u64  crash_cr2;
    u8   hover_crash_btn; /* 0=none, 1=restart, 2=close */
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

extern ThemeId g_theme_id;
extern const Theme *g_th;

/* String/utility helpers */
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
void gfx_blit_premul_surface(i32 dx, i32 dy, i32 w, i32 h, const u32 *src, i32 src_stride);
void gfx_present(Rect dirty);
void gfx_present_vsync(Rect dirty);
void gfx_hw_clear_back_fb(u32 argb);
void gfx_register_gpu_surfaces(u32 bb_vmo, u32 wp_vmo, u32 w, u32 h);
void gfx_set_live_blur(bool enabled);
bool gfx_live_blur_enabled(void);
void gfx_set_night_light_sw(u32 pct);
void gfx_enable_hw_flip(volatile u32 *fb1_hw);
bool gfx_hw_flip_active(void);
void gfx_present_frame(Rect dirty);
void gfx_build_hw_cursor_64(u32 out_argb[OLIVE_GPU_CURSOR_SZ * OLIVE_GPU_CURSOR_SZ]);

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
void gfx_frost_rrect_live(i32 x, i32 y, i32 w, i32 h, i32 r, u32 tint_argb);
void gfx_draw_frost_panel(i32 x, i32 y, i32 w, i32 h, i32 r, u32 tint_argb);
void gfx_draw_arc(i32 cx, i32 cy, i32 rad, i32 thick, float a0, float a1, u32 argb);
void gfx_fill_polygon_aa(const float *px, const float *py, int n, i32 ox, i32 oy, u32 argb);
void gfx_draw_chevron(i32 cx, i32 cy, i32 sz, int dir, u32 argb, i32 thick);
void gfx_fill_circle(i32 cx, i32 cy, i32 rad, u32 argb);
void gfx_stroke_circle(i32 cx, i32 cy, i32 rad, u32 argb);
void gfx_draw_line(i32 x0, i32 y0, i32 x1, i32 y1, u32 argb, i32 thick);
void gfx_draw_line_aa(i32 x0, i32 y0, i32 x1, i32 y1, u32 argb);
void gfx_hline(i32 x, i32 y, i32 w, u32 argb);
void gfx_vline(i32 x, i32 y, i32 h, u32 argb);
void gfx_vline_fade(i32 x, i32 y, i32 h, u32 argb);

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
void gfx_draw_launcher_icon(i32 x, i32 y, i32 size);
void gfx_invalidate_icon_cache(void);
void gfx_set_calendar_day(u32 day);
void gfx_draw_shield_icon(i32 cx, i32 cy, i32 size, u32 col);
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
void wm_open_app_with_arg(AppId id, const char *arg);
void wm_close_app(AppId id);
void wm_restart_app(AppId id);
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
void wm_open_clock_menu(bool open);
void wm_open_clip_menu(bool open);
void wm_clip_init(void);
u32  wm_clip_expire(u64 now_ns);
i64  wm_clip_set(const char *data, usize len, const char *mime, u32 flags, u32 source_app, u32 *out_seq);
i64  wm_clip_get(u32 idx, char *out, usize cap, char *mime_out, usize mime_cap, u32 *out_flags, u32 *out_seq);
u32  wm_clip_list(OliveClipMeta *out, u32 max_items);
i64  wm_clip_select(u32 idx, u32 action);
void wm_clip_clear(bool all_history);
void wm_clip_info(u32 *out_seq, u32 *out_count, u32 *out_len);
i64  wm_set_timezone(const char *tz_spec);
i64  wm_set_wall_time(u64 unix_sec);
NORETURN void wm_shutdown_mode(bool reboot, u64 reboot_mode);
NORETURN void wm_shutdown(bool reboot);
i64  wm_suspend(u32 wake_after_ms, u32 flags, OlivePmResult *out);
i64  wm_set_lid_cfg(u32 policy, u32 sim_mode);
void wm_set_display_blank(bool blank);
void wm_set_brightness(u32 pct);
void wm_set_night_light(u32 pct);
u32  wm_get_night_light(void);
void wm_set_gpu_opt(u32 opt_bits);
bool wm_hw_plane2_enabled(void);
void wm_set_hw_cursor_visible(bool visible);
void wm_toggle_launcher(void);
void wm_set_subtitle(AppId id, const char *sub);
void wm_on_app_crashed(AppId id, const OliveProcStatus *pst);
Rect wm_get_window_rect(AppId id);
bool wm_is_window_open(AppId id);
bool wm_is_window_crashed(AppId id);
u32  wm_get_fault_vec(AppId id);
const OliveAppMeta *wm_app_meta(AppId id);
AppId wm_focused_app(void);
void wm_sync_app_summaries(OliveAppSummary out[APP_COUNT]);

/* Out-of-process App Host (user/gui/app_host.c) */
bool host_init(void);
bool host_spawn(AppId id, i32 cw, i32 ch, const char *open_arg);
void host_close(AppId id);
u32  host_shutdown_all(void);
void host_kill(AppId id, i64 code);
bool host_is_running(AppId id);
u32  host_get_pid(AppId id);
u32  host_get_gpu_surf(AppId id);
const u32 *host_get_pixels(AppId id, u32 *out_w, u32 *out_h, u32 *out_stride);
void host_send_key(AppId id, u32 key, u32 mods);
void host_send_mouse(AppId id, i32 lx, i32 ly, i32 dx, i32 dy, u32 buttons,
                     u32 evt_type, u32 btn_code, bool pressed);
void host_send_scroll(AppId id, i32 dy);
void host_send_resize(AppId id, i32 cw, i32 ch);
void host_send_theme_all(ThemeId tid, int wp);
void host_send_focus(AppId id, bool focused);
void host_send_open_file(AppId id, const char *name, const char *content, usize len);
void host_poll_all(u64 now_ns);
bool host_wait_ready(AppId id, u32 timeout_ms);
void host_broadcast_summaries(void);
void host_request_net_status_refresh(void);
void host_wait_stor_idle(u32 timeout_ms);
const char *wm_fault_name(u32 vec);

/* Shared system state */
extern OliveSysInfo g_sysinfo;
extern OliveGpuInfo g_gpu_info;
extern bool g_has_ramfs;
extern bool g_has_netd;
extern bool g_desktop_wd_armed;
extern OliveNetStatus g_net_status;
extern u64  g_boot_ns;

/* Shared netd & RAMFS IPC helpers (implemented in app_host.c) */
bool netd_get_status(OliveNetStatus *out);
bool netd_dhcp_acquire(OliveNetStatus *out, char *err, usize err_cap);
bool netd_ping_host(const char *host, u32 *out_ip, u32 *out_rtt_ms, char *err, usize err_cap);
bool netd_dns_lookup(const char *host, u32 *out_ip);
bool netd_http_fetch_vmo(const char *url, u32 vmo_cap, OliveHttpResp *resp_va);
void gui_fmt_ipv4(u32 ip, char *buf, usize cap);

i64 ramfs_list_names(u32 caller, char names[][24], u32 sizes[], i32 max_files);
i64 ramfs_list_ex(u32 caller, RamfsEntry *out, i32 max_entries);
i64 ramfs_read_file(u32 caller, const char *name, char *out, usize cap);
i64 ramfs_write_file(u32 caller, const char *name, const char *data, usize len);
i64 ramfs_write_file_mode(u32 caller, const char *name, const char *data, usize len, u16 mode);
i64 ramfs_remove_file(u32 caller, const char *name);
i64 ramfs_mkdir(u32 caller, const char *name);
i64 ramfs_chmod(u32 caller, const char *name, u16 mode);
