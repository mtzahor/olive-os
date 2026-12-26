#include "gui.h"
#include "../olive.h"
#include <olive/ramfs.h>

OliveSysInfo g_sysinfo;
OliveGpuInfo g_gpu_info;
bool g_has_ramfs = false;
bool g_has_netd = false;
OliveNetStatus g_net_status;
u64  g_boot_ns = 0;

int main(void) {
    u_print("[DESKTOP] Olive GUI compositor starting...\n");
    g_memset(&g_sysinfo, 0, sizeof(g_sysinfo));
    g_memset(&g_gpu_info, 0, sizeof(g_gpu_info));
    g_memset(&g_net_status, 0, sizeof(g_net_status));
    sys_sysinfo(INIT_CAP_SYSINFO, &g_sysinfo);
    sys_gpu_info(INIT_CAP_SYSINFO, &g_gpu_info);
    g_boot_ns = sys_get_time_ns();

    OliveCapStat st;
    if (sys_cap_stat(INIT_CAP_RAMFS, &st) == OLIVE_OK && st.type == CAP_CHANNEL) {
        g_has_ramfs = true;
    }
    if (sys_cap_stat(INIT_CAP_NETD, &st) == OLIVE_OK && st.type == CAP_CHANNEL) {
        g_has_netd = true;
        netd_get_status(&g_net_status);
    }

    OliveFbMapInfo fb;
    if (sys_fb_map(INIT_CAP_SYSINFO, &fb) != OLIVE_OK || fb.virt_base == 0) {
        u_print("[DESKTOP] ERROR: SYS_FB_MAP failed\n");
        sys_exit(1);
    }

    usize buf_bytes = (usize)fb.width * (usize)fb.height * sizeof(u32);
    i64 bb_vmo = sys_vmo_create(buf_bytes);
    i64 wp_vmo = sys_vmo_create(buf_bytes * 3);
    bool has_extra = true;
    if (wp_vmo <= 0) {
        has_extra = false;
        wp_vmo = sys_vmo_create(buf_bytes);
    }
    if (bb_vmo <= 0 || wp_vmo <= 0) {
        u_print("[DESKTOP] ERROR: VMO allocation failed\n");
        sys_exit(2);
    }
    u64 bb_va = 0, wp_va = 0;
    if (sys_vmo_map((u32)bb_vmo, 0, VMO_PROT_READ | VMO_PROT_WRITE, &bb_va) != OLIVE_OK ||
        sys_vmo_map((u32)wp_vmo, 0, VMO_PROT_READ | VMO_PROT_WRITE, &wp_va) != OLIVE_OK) {
        u_print("[DESKTOP] ERROR: VMO map failed\n");
        sys_exit(3);
    }

    usize px_count = (usize)fb.width * (usize)fb.height;
    u32 *wp_cur   = (u32 *)wp_va;
    u32 *wp_prev  = has_extra ? (wp_cur + px_count) : NULL;
    u32 *wp_blur  = has_extra ? (wp_cur + px_count * 2) : NULL;

    wp_init();
    sys_fb_set_gui(INIT_CAP_SYSINFO, true);

    gfx_init((u32 *)bb_va, wp_cur, wp_prev, wp_blur, (volatile u32 *)fb.virt_base,
             fb.width, fb.height, fb.pixels_per_scanline, fb.format);
    if (g_gpu_info.flags & OLIVE_GPU_FLAG_HW_FLIP) {
        u64 fb1_va = 0;
        if (sys_gpu_ctl(INIT_CAP_SYSINFO, OLIVE_GPU_OP_MAP_FLIP_BUF, (u64)&fb1_va, 0) == OLIVE_OK &&
            fb1_va != 0) {
            gfx_enable_hw_flip((volatile u32 *)fb1_va);
        }
    }
    wm_init();

    if (wp_prev) {
        wm_set_hw_cursor_visible(false);
        bootsplash_play(false);
        wm_set_hw_cursor_visible(true);
    }

    /* Wait for out-of-process Terminal to render its first frame */
    host_wait_ready(APP_TERMINAL, 800);
    {
        char pbuf[256];
        g_memset(pbuf, 0, sizeof(pbuf));
        i64 pn = sys_diag_text(INIT_CAP_SYSINFO, OLIVE_DIAG_BOOTLOG, pbuf, sizeof(pbuf) - 1);
        if (pn > 0) {
            const char *needle = "PASS - SURVIVED";
            for (i64 i = 0; i + 15 <= pn; i++) {
                bool match = true;
                for (i64 j = 0; j < 15; j++) {
                    if (pbuf[i + j] != needle[j]) { match = false; break; }
                }
                if (match) {
                    wm_show_toast("RAM marker SURVIVED warm reset!");
                    break;
                }
            }
        }
    }
    wm_request_redraw();
    wm_render();

    u_print("[DESKTOP] Olive GUI online (");
    u_print_u64(fb.width);
    u_print("x");
    u_print_u64(fb.height);
    u_print(", gpu=");
    u_print(g_gpu_info.driver[0] ? g_gpu_info.driver : "gop");
    u_print(gfx_hw_flip_active() ? "+flip" : "");
    u_print((g_gpu_info.flags & OLIVE_GPU_FLAG_HW_CURSOR) ? "+hwcur" : "");
    u_print(", ramfs=");
    u_print(g_has_ramfs ? "yes" : "no");
    u_print(", multi-proc=15)\n");

    OliveInputEvent evs[32];
    for (;;) {
        u64 wait_ms = wm_is_animating() ? 8 : 16;
        i64 n = sys_input_poll(INIT_CAP_CONSOLE, evs, 32, wait_ms);
        u64 now = sys_get_time_ns();
        for (i64 i = 0; i < n; i++) {
            wm_handle_event(&evs[i]);
        }
        host_poll_all(now);
        wm_tick(now);
        wm_render();
    }
}
