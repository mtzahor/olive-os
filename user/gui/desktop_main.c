#include "gui.h"
#include "../olive.h"
#include <olive/ramfs.h>

OliveSysInfo g_sysinfo;
bool g_has_ramfs = false;
bool g_has_netd = false;
OliveNetStatus g_net_status;
u64  g_boot_ns = 0;

int main(void) {
    u_print("[DESKTOP] Olive GUI compositor starting...\n");
    g_memset(&g_sysinfo, 0, sizeof(g_sysinfo));
    g_memset(&g_net_status, 0, sizeof(g_net_status));
    sys_sysinfo(INIT_CAP_SYSINFO, &g_sysinfo);
    g_boot_ns = sys_get_time_ns();

    /* Probe whether PID 2 ramfs and PID 4 netd channel handles are present */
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
    bool has_blur = true;
    i64 wp_vmo = sys_vmo_create(buf_bytes * 2);
    if (wp_vmo <= 0) {
        has_blur = false;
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

    u32 *wall_blur = has_blur ? ((u32 *)wp_va + (usize)fb.width * (usize)fb.height) : NULL;

    /* Take ownership of the GOP framebuffer (suppresses kernel console writes) */
    sys_fb_set_gui(INIT_CAP_SYSINFO, true);

    gfx_init((u32 *)bb_va, (u32 *)wp_va, wall_blur, (volatile u32 *)fb.virt_base,
             fb.width, fb.height, fb.pixels_per_scanline, fb.format);
    wm_init();
    wm_render();

    u_print("[DESKTOP] Olive GUI online (");
    u_print_u64(fb.width);
    u_print("x");
    u_print_u64(fb.height);
    u_print(", ramfs=");
    u_print(g_has_ramfs ? "yes" : "no");
    u_print(")\n");

    OliveInputEvent evs[32];
    for (;;) {
        i64 n = sys_input_poll(INIT_CAP_CONSOLE, evs, 32, 30);
        for (i64 i = 0; i < n; i++) {
            wm_handle_event(&evs[i]);
        }
        wm_tick(sys_get_time_ns());
        wm_render();
    }
}
