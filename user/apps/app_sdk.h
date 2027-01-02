#pragma once

#include <olive/types.h>
#include <olive/input.h>
#include <olive/net.h>
#include <olive/syscall.h>
#include <olive/wm_proto.h>
#include <olive/clipboard.h>
#include <olive/ramfs.h>
#include <olive/wp_pak.h>
#include "../gui/themes_data.h"
#include "../gui/fonts_aa.h"
#include "../olive.h"

typedef struct {
    i32 x, y, w, h;
} ARect;

static inline bool apt_in(i32 px, i32 py, ARect r) {
    return px >= r.x && py >= r.y && px < r.x + r.w && py < r.y + r.h;
}

typedef struct {
    void (*init)(void);
    void (*draw)(i32 w, i32 h);
    void (*on_key)(u32 key, u32 mods);
    void (*on_mouse)(i32 x, i32 y, i32 dx, i32 dy, u32 buttons, u32 evt_type, u32 btn_code, bool pressed);
    void (*on_scroll)(i32 dy);
    void (*on_tick)(u64 now_ns);
    void (*on_open_file)(const char *name, const char *content, u32 len);
    void (*on_theme)(ThemeId tid);
    void (*on_close)(void);
} AppCallbacks;

/* Global app runtime context */
extern OliveAppShm *g_shm;
extern u32 *g_px;
extern i32  g_w;
extern i32  g_h;
extern i32  g_stride;
extern ThemeId g_theme_id;
extern const Theme *g_th;
extern u32  g_want_tick_ms;

/* Fast utilities */
void  a_memset(void *dst, int v, usize n);
void  a_memcpy(void *dst, const void *src, usize n);
void  a_strcpy(char *dst, const char *src, usize cap);
void  a_append(char *buf, usize *pos, usize cap, const char *s);
usize a_fmt_u64(char *buf, usize cap, u64 val);
usize a_fmt_i64(char *buf, usize cap, i64 val);
usize a_fmt_hex(char *buf, usize cap, u64 val, int width);
void  a_fmt_ipv4(u32 ip, char *buf, usize cap);
float a_sqrtf(float x);
float a_sinf(float x);
float a_cosf(float x);
i64   a_abs64(i64 x);
u32   a_rand(void);

/* Premultiplied ARGB graphics primitives */
void agfx_set_clip(ARect r);
void agfx_reset_clip(void);
void agfx_clear(u32 argb);
void agfx_fill_rect(i32 x, i32 y, i32 w, i32 h, u32 argb);
void agfx_fill_rrect(i32 x, i32 y, i32 w, i32 h, i32 r, u32 argb);
void agfx_fill_rrect_vgrad(i32 x, i32 y, i32 w, i32 h, i32 r, u32 top_argb, u32 bot_argb);
void agfx_stroke_rrect(i32 x, i32 y, i32 w, i32 h, i32 r, u32 argb);
void agfx_stroke_rrect_thick(i32 x, i32 y, i32 w, i32 h, i32 r, i32 thick, u32 argb);
void agfx_fill_circle(i32 cx, i32 cy, i32 rad, u32 argb);
void agfx_stroke_circle(i32 cx, i32 cy, i32 rad, u32 argb);
void agfx_draw_line(i32 x0, i32 y0, i32 x1, i32 y1, u32 argb, i32 thick);
void agfx_draw_line_aa(i32 x0, i32 y0, i32 x1, i32 y1, u32 argb);
void agfx_hline(i32 x, i32 y, i32 w, u32 argb);
void agfx_vline(i32 x, i32 y, i32 h, u32 argb);
void agfx_blit_rgb565_rrect(i32 x, i32 y, i32 w, i32 h, i32 r, const u16 *src, i32 sw, i32 sh);
void agfx_blit_argb(i32 x, i32 y, i32 w, i32 h, const u32 *src, i32 sw, i32 sh);

/* Typography */
i32  agfx_text_w(const AaFont *f, const char *s);
i32  agfx_text_wn(const AaFont *f, const char *s, usize len);
i32  agfx_draw_text(const AaFont *f, i32 x, i32 y, const char *s, u32 argb);
i32  agfx_draw_textn(const AaFont *f, i32 x, i32 y, const char *s, usize len, u32 argb);
i32  agfx_draw_text_center(const AaFont *f, ARect r, const char *s, u32 argb);
void agfx_draw_text_trunc(const AaFont *f, i32 x, i32 y, i32 max_w, const char *s, u32 argb);

/* UI helpers */
void aui_card(i32 x, i32 y, i32 w, i32 h);
void aui_button(ARect r, const char *label, bool primary, bool hovered);

/* Compositor IPC helpers */
void app_commit(void);
void app_commit_rect(i32 x, i32 y, i32 w, i32 h);
void app_request_redraw(void);
void app_flush_frame(void);
void app_set_tick(u32 interval_ms);
void app_toast(const char *msg);
void app_open_app(AppId id, const char *open_name);
void app_send_action(u32 action, i32 val, const char *text);
NORETURN void app_clean_exit(i32 code);
bool app_poll_wm_while_busy(bool *out_ctrl_c);

/* Synchronous RPC helpers brokered via compositor */
i32  rpc_fs_list(char names[][24], u32 sizes[], i32 max_files);
i32  rpc_fs_list_ex(RamfsEntry *out, i32 max_entries);
i64  rpc_fs_read(const char *name, char *out, usize cap);
i64  rpc_fs_write(const char *name, const char *data, usize len);
i64  rpc_fs_write_mode(const char *name, const char *data, usize len, u16 mode);
i64  rpc_fs_remove(const char *name);
i64  rpc_fs_mkdir(const char *name);
i64  rpc_fs_chmod(const char *name, u16 mode);
bool rpc_net_status(OliveNetStatus *out);
bool rpc_net_ping(const char *host, u32 *out_ip, u32 *out_rtt_ms, char *err, usize err_cap);
bool rpc_net_dns(const char *host, u32 *out_ip);
bool rpc_net_dhcp(OliveNetStatus *out, char *err, usize err_cap);
bool rpc_net_fetch_vmo(const char *url, u32 vmo_cap, OliveHttpResp *resp_va);
bool rpc_net_fetch_ex_vmo(u32 vmo_cap, OliveHttpResp *resp_va);
bool rpc_ssh_open_vmo(u32 vmo_cap);
bool rpc_ssh_io_vmo(u32 vmo_cap);
bool rpc_ssh_close(u32 sid);
bool rpc_ssh_keygen_vmo(u32 vmo_cap);
i64  rpc_wifi_ctl(OliveWifiCtl *ctl);
i64  rpc_audio_ctl(u32 op, u64 arg1, u64 arg2);
i64  rpc_stor_write(u32 vol_id, const char *path, u32 offset, const void *data, u32 len, u32 flags);
i64  rpc_stor_mkdir(u32 vol_id, const char *path);
i64  rpc_stor_unlink(u32 vol_id, const char *path);
i64  rpc_stor_rename(u32 vol_id, const char *old_path, const char *new_path);
i64  rpc_stor_sync(u32 vol_id, u32 dev_id);
i64  rpc_stor_part_create(const OlivePartCreateReq *req);
i64  rpc_stor_part_delete(u32 dev_id, u32 part_idx);
i64  rpc_stor_part_format(const OlivePartFormatReq *req);
i64  rpc_stor_init_gpt(const OliveInitGptReq *req);
i64  rpc_stor_rescan(u32 dev_id);
i64  rpc_stor_install_mod_ex(u32 vol_id, u32 mod_idx, const char *dst_path, u32 *out_bytes, bool *out_unchanged, char *err, usize err_cap);
i64  rpc_stor_install_mod(u32 vol_id, u32 mod_idx, const char *dst_path, u32 *out_bytes, char *err, usize err_cap);
i64  rpc_time_set_tz(const char *tz_spec);
i64  rpc_time_set_wall(u64 unix_sec);
i64  rpc_clip_set(const char *data, usize len, const char *mime, u32 flags);
i64  rpc_clip_get(char *out, usize cap, char *mime_out, usize mime_cap, u32 *out_flags, u32 *out_seq);
i64  rpc_clip_get_idx(u32 idx, char *out, usize cap, char *mime_out, usize mime_cap, u32 *out_flags, u32 *out_seq);
i64  rpc_clip_clear(bool all_history);
i32  rpc_clip_list(OliveClipMeta *out, i32 max_items);
i64  rpc_clip_select(u32 idx, u32 action);
bool rpc_clip_info(u32 *out_seq, u32 *out_count, u32 *out_len);
i64  rpc_pm_suspend(u32 wake_after_ms, u32 flags, OlivePmResult *out);
i64  rpc_pm_set_lid_cfg(u32 policy, u32 sim_mode);
i64  rpc_pm_display_blank(bool blank);

/* App callback accessors */
const AppCallbacks *app_terminal_cb(void);
const AppCallbacks *app_monitor_cb(void);
const AppCallbacks *app_files_cb(void);
const AppCallbacks *app_notes_cb(void);
const AppCallbacks *app_calc_cb(void);
const AppCallbacks *app_browser_cb(void);
const AppCallbacks *app_appearance_cb(void);
const AppCallbacks *app_clock_cb(void);
const AppCallbacks *app_paint_cb(void);
const AppCallbacks *app_calendar_cb(void);
const AppCallbacks *app_converter_cb(void);
const AppCallbacks *app_2048_cb(void);
const AppCallbacks *app_mines_cb(void);
const AppCallbacks *app_snake_cb(void);
const AppCallbacks *app_crashlab_cb(void);
const AppCallbacks *app_bench3d_cb(void);
const AppCallbacks *app_wifi_cb(void);
const AppCallbacks *app_installer_cb(void);
