#pragma once

#include <olive/types.h>
#include <olive/syscall.h>
#include <olive/net.h>

/* All built-in GUI applications run in separate isolated Ring 3 processes
 * spawned from OLIVE_MOD_APPS (apps.elf) with their own PML4, CapTable,
 * stack, and premultiplied-alpha shared-memory surface VMO. */

typedef enum {
    APP_TERMINAL   = 0,
    APP_MONITOR    = 1,
    APP_FILES      = 2,
    APP_NOTES      = 3,
    APP_CALC       = 4,
    APP_BROWSER    = 5,
    APP_APPEARANCE = 6,
    APP_CLOCK      = 7,
    APP_PAINT      = 8,
    APP_CALENDAR   = 9,
    APP_CONVERTER  = 10,
    APP_2048       = 11,
    APP_MINES      = 12,
    APP_SNAKE      = 13,
    APP_CRASHLAB   = 14,
    APP_BENCH3D    = 15,
    APP_WIFI       = 16,
    APP_INSTALLER  = 17,
    APP_COUNT      = 18,
} AppId;

/* Special startup arguments used by init.c / terminal crash-isolation self-tests */
#define APP_ARG_SELFTEST_PF     0xDEAD0001ULL
#define APP_ARG_SELFTEST_DE     0xDEAD0002ULL
#define APP_ARG_SELFTEST_UD     0xDEAD0003ULL
#define APP_ARG_SELFTEST_KPROBE 0xDEAD0004ULL
#define APP_ARG_SELFTEST_RAMFS  0xDEAD0005ULL
#define APP_ARG_SELFTEST_IOKILL 0xDEAD0006ULL
#define APP_ARG_SELFTEST_EC     0xDEAD0007ULL

/* Shared status block for APP_ARG_SELFTEST_IOKILL child processes */
typedef struct {
    u32 vol_id;
    u32 dev_id;
    u32 worker_id;
    u32 round;
    volatile u32 started;
    volatile u32 ops_done;
    volatile u32 write_errs;
} OliveIoKillShm;

/* Well-known capability slots granted to each isolated app process */
#define APP_CAP_CONSOLE  1   /* write-only debug console */
#define APP_CAP_SYSINFO  2   /* optional read-only sysinfo (privileged apps only) */
#define APP_CAP_WM_CHAN  3   /* bidirectional IPC channel to desktop compositor */
#define APP_CAP_SURFACE  4   /* shared memory VMO: OliveAppShm + premul ARGB pixels */

/* Shared VMO layout: header + RPC scratch buffer at [0, 16 KiB), pixels at 16 KiB */
#define OLIVE_SHM_PIXEL_OFF  16384U
#define OLIVE_RPC_BUF_SZ     12288U

/* App entry info in shared memory (visible to both compositor & app) */
typedef struct {
    char title[24];
    char subtitle[20];
    u32  pid;
    u32  open;
    u32  crashed;
    u32  fault_vec;
} OliveAppSummary;

typedef struct {
    u32 fb_width;
    u32 fb_height;
    u32 width;
    u32 height;
    u32 stride;          /* pixels per row in pixel area */
    u32 theme_id;
    u32 cur_wp;
    u32 focused;
    u32 app_pid;
    u32 app_id;
    u32 has_ramfs;
    u32 has_netd;
    u32 has_sysinfo;
    u32 want_tick_ms;    /* 0 = no periodic tick; else desired tick interval in ms */
    u64 boot_ns;

    /* Compositor performance snapshot for Monitor */
    u32 wm_fps;
    u32 wm_frame_us;
    u32 wm_dirty_pct;
    u32 wm_full_frames;
    u32 wm_cursor_frames;
    u32 wm_partial_frames;
    u32 night_light_pct;
    u32 live_blur_on;
    u32 hw_plane2_on;
    u64 evt_moves;
    u64 evt_clicks;

    OliveNetStatus net_status;
    OliveAppSummary apps[APP_COUNT];

    /* Scratch buffer for synchronous RPC payloads (FS read/write, net responses, open arg) */
    char open_arg[64];
    char open_content[1024];
    u32  open_content_len;
    u32  rpc_len;
    u8   rpc_buf[OLIVE_RPC_BUF_SZ];
} OliveAppShm;

_Static_assert(sizeof(OliveAppShm) <= OLIVE_SHM_PIXEL_OFF, "OliveAppShm exceeds pixel offset");

/* Message tags: Compositor -> App */
#define WM_EV_INIT      0x1001U
#define WM_EV_RESIZE    0x1002U
#define WM_EV_KEY       0x1003U
#define WM_EV_MOUSE     0x1004U
#define WM_EV_SCROLL    0x1005U
#define WM_EV_THEME     0x1006U
#define WM_EV_FOCUS     0x1007U
#define WM_EV_TICK      0x1008U
#define WM_EV_OPEN_FILE 0x1009U
#define WM_EV_CLOSE     0x100AU
#define WM_EV_RPC_REP   0x100BU

/* Message tags: App -> Compositor */
#define APP_MSG_COMMIT   0x2001U
#define APP_MSG_TOAST    0x2002U
#define APP_MSG_OPEN_APP 0x2003U
#define APP_MSG_ACTION   0x2004U
#define APP_MSG_RPC_REQ  0x2005U

/* Action codes for APP_MSG_ACTION */
#define ACT_SET_THEME       1U
#define ACT_SET_WALLPAPER   2U
#define ACT_REPLAY_SPLASH   3U
#define ACT_REBOOT          4U
#define ACT_POWEROFF        5U
#define ACT_KILL_APP        6U
#define ACT_RESTART_APP     7U
#define ACT_SET_MONITOR_TAB 8U
#define ACT_SET_SUBTITLE    9U
#define ACT_SET_BRIGHTNESS  10U
#define ACT_SAVELOG         11U
#define ACT_BOOTLOG_TEST    12U
#define ACT_STOR_TEST       13U
#define ACT_STOR_GUARD_TEST 14U
#define ACT_SET_TIMEZONE    15U
#define ACT_SET_WALL_TIME   16U
#define ACT_SET_NIGHT_LIGHT 17U
#define ACT_SET_GPU_OPT     18U /* bit0=live_blur, bit1=hw_plane2 */
#define ACT_SUSPEND         19U /* async s2idle suspend request */

/* RPC ops for APP_MSG_RPC_REQ (brokered by desktop compositor to ramfs/netd) */
#define RPC_FS_LIST    1U
#define RPC_FS_READ    2U
#define RPC_FS_WRITE   3U
#define RPC_FS_REMOVE  4U
#define RPC_NET_STATUS 5U
#define RPC_NET_PING   6U
#define RPC_NET_DNS    7U
#define RPC_NET_DHCP   8U
#define RPC_NET_FETCH  9U   /* caps[0] = shared OLIVE_HTTP_VMO_SIZE VMO */
#define RPC_WIFI_CTL   10U  /* OliveWifiCtl stored in shm->rpc_buf */
#define RPC_FS_LIST_EX 11U
#define RPC_FS_MKDIR   12U
#define RPC_FS_CHMOD   13U
#define RPC_AUDIO_CTL  14U  /* AppAudioCtlReq stored in shm->rpc_buf */
#define RPC_STOR_WRITE 15U  /* AppStorWriteHdr + payload stored in shm->rpc_buf */
#define RPC_STOR_MKDIR 16U  /* OliveStorPathReq stored in shm->rpc_buf */
#define RPC_STOR_UNLINK 17U /* OliveStorPathReq stored in shm->rpc_buf */
#define RPC_STOR_RENAME 18U /* OliveStorRenameReq stored in shm->rpc_buf */
#define RPC_STOR_SYNC  19U  /* OliveStorSyncReq stored in shm->rpc_buf */
/* Installer-exclusive RPC ops (rejected with OLIVE_ERR_ACCESS for other apps) */
#define RPC_STOR_PART_CREATE 20U
#define RPC_STOR_PART_DELETE 21U
#define RPC_STOR_PART_FORMAT 22U
#define RPC_STOR_INIT_GPT    23U
#define RPC_STOR_RESCAN      24U
#define RPC_STOR_INSTALL_MOD 25U
#define RPC_FS_WRITE_MODE    26U
#define RPC_TIME_SET_TZ      27U
#define RPC_TIME_SET_WALL    28U
#define RPC_SSH_OPEN         29U  /* caps[0] = OLIVE_SSH_VMO_SIZE VMO */
#define RPC_SSH_IO           30U  /* caps[0] = OLIVE_SSH_VMO_SIZE VMO */
#define RPC_SSH_CLOSE        31U  /* len = session_id */
#define RPC_SSH_KEYGEN       32U  /* caps[0] = OLIVE_SSH_VMO_SIZE VMO */
/* Compositor-brokered system clipboard (focus-gated except RPC_CLIP_INFO) */
#define RPC_CLIP_SET         33U  /* data in rpc_buf[0..len), mime in arg, flags in mode */
#define RPC_CLIP_GET         34U  /* index in len; reply data in rpc_buf, mime in err, v0=seq, v1=flags */
#define RPC_CLIP_CLEAR       35U  /* mode=1 clears all history, 0 clears active entry */
#define RPC_CLIP_LIST        36U  /* reply OliveClipMeta[] in rpc_buf, v0=count */
#define RPC_CLIP_SELECT      37U  /* index in len, OLIVE_CLIP_SEL_* in mode */
#define RPC_CLIP_INFO        38U  /* reply v0=seq, v1=count, len=active_len (allowed unfocused) */
/* Power management & lid control (sysinfo-only apps) */
#define RPC_PM_CTL           39U  /* mode=sub (0=suspend,1=lid_cfg,2=blank), len=arg0, arg[0..3]=LE arg1; reply OlivePmResult in rpc_buf for sub=0 */

typedef struct {
    u32 vol_id;
    u32 offset;
    u32 len;
    u32 flags;
    char path[128];
} AppStorWriteHdr;

typedef struct {
    u32 vol_id;
    u32 mod_idx;
    char dst_path[128];
} AppStorInstallModReq;

typedef struct {
    u32 op;
    u32 pad;
    u64 arg1;
    u64 arg2;
} AppAudioCtlReq;

/* Compact payloads (all strictly <= OLIVE_MSG_MAX_DATA == 64 bytes) */
typedef struct {
    u32 w, h;
    u32 theme_id;
    u32 cur_wp;
} WmInitPayload;

typedef struct {
    u32 key;
    u32 mods;
} WmKeyPayload;

typedef struct {
    i32 x, y;
    i32 dx, dy;
    u32 buttons;
    u32 evt_type;
    u32 btn_code;
    u32 pressed;
} WmMousePayload;

typedef struct {
    i32 dy;
    i32 pad;
} WmScrollPayload;

typedef struct {
    u32 theme_id;
    u32 cur_wp;
} WmThemePayload;

typedef struct {
    u32 focused;
} WmFocusPayload;

typedef struct {
    u64 now_ns;
} WmTickPayload;

typedef struct {
    i32 x, y, w, h;
    u32 want_tick_ms;
} AppCommitPayload;

typedef struct {
    u32 app_id;
    u32 arg0;
    char open_name[32];
} AppOpenPayload;

typedef struct {
    u32 action;
    i32 val;
    char text[40];
} AppActionPayload;

typedef struct {
    u32 op;
    u32 len;
    u32 mode;
    char arg[48];
} AppRpcReqPayload;

typedef struct {
    i32 status;
    u32 len;
    u32 v0;
    u32 v1;
    char err[40];
} WmRpcRepPayload;

_Static_assert(sizeof(WmInitPayload)    <= OLIVE_MSG_MAX_DATA, "WmInitPayload too big");
_Static_assert(sizeof(WmKeyPayload)     <= OLIVE_MSG_MAX_DATA, "WmKeyPayload too big");
_Static_assert(sizeof(WmMousePayload)   <= OLIVE_MSG_MAX_DATA, "WmMousePayload too big");
_Static_assert(sizeof(WmScrollPayload)  <= OLIVE_MSG_MAX_DATA, "WmScrollPayload too big");
_Static_assert(sizeof(AppCommitPayload) <= OLIVE_MSG_MAX_DATA, "AppCommitPayload too big");
_Static_assert(sizeof(AppOpenPayload)   <= OLIVE_MSG_MAX_DATA, "AppOpenPayload too big");
_Static_assert(sizeof(AppActionPayload) <= OLIVE_MSG_MAX_DATA, "AppActionPayload too big");
_Static_assert(sizeof(AppRpcReqPayload) <= OLIVE_MSG_MAX_DATA, "AppRpcReqPayload too big");
_Static_assert(sizeof(WmRpcRepPayload)  <= OLIVE_MSG_MAX_DATA, "WmRpcRepPayload too big");

/* Static metadata helper for app names/slugs */
typedef struct {
    const char *slug;
    const char *title;
    const char *subtitle;
    const char *category;
    i32 def_w, def_h;
    i32 min_w, min_h;
    u8  needs_sysinfo;
    u8  needs_fs;
    u8  needs_net;
    u8  is_dock_fav;
} OliveAppMeta;
