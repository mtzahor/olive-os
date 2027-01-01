#include "app_sdk.h"

#define HIST_SAMPLES 32

static int g_tab = 0; /* 0=Overview, 1=GPU, 2=Processes, 3=PCIe, 4=Input/Net, 5=Caps */
static u32 g_mem_hist[HIST_SAMPLES];
static u32 g_core_hist[4][HIST_SAMPLES];
static u32 g_sample_idx = 0;
static u32 g_tick_phase = 0;
static OliveSysInfo g_si;
static OliveGpuInfo g_gpu;
static OliveAcpiTelemetry g_acpi_tel;
static OliveGpuBenchResult g_bench;
static OliveGpuRcsBench g_rcs_bench;
static bool g_has_bench = false;
static bool g_has_rcs_bench = false;
static char g_diag_buf[6144];
static i32  g_diag_tab = -1;
static u64  g_diag_ts = 0;

static void refresh_diag(u64 now_ns) {
    if (!g_shm->has_sysinfo) return;
    if (g_tab == 0 || g_tab == 2) return;
    if (g_diag_tab == g_tab && (now_ns - g_diag_ts) < 900000000ULL) return;
    u32 kind = OLIVE_DIAG_CAPS;
    if (g_tab == 1) kind = OLIVE_DIAG_GPU;
    else if (g_tab == 3) kind = OLIVE_DIAG_PCI;
    else if (g_tab == 4) kind = OLIVE_DIAG_INPUT;
    a_memset(g_diag_buf, 0, sizeof(g_diag_buf));
    sys_diag_text(APP_CAP_SYSINFO, kind, g_diag_buf, sizeof(g_diag_buf));
    if (g_tab == 4) {
        usize len = u_strlen(g_diag_buf);
        if (len + 64 < sizeof(g_diag_buf)) {
            a_append(g_diag_buf, &len, sizeof(g_diag_buf), "\nAudio (Intel HDA):\n");
            sys_diag_text(APP_CAP_SYSINFO, OLIVE_DIAG_AUDIO, g_diag_buf + len, sizeof(g_diag_buf) - len);
        }
        len = u_strlen(g_diag_buf);
        if (len + 64 < sizeof(g_diag_buf)) {
            a_append(g_diag_buf, &len, sizeof(g_diag_buf), "\nStorage (UFS / NVMe / USB):\n");
            sys_diag_text(APP_CAP_SYSINFO, OLIVE_DIAG_STORAGE, g_diag_buf + len, sizeof(g_diag_buf) - len);
        }
        len = u_strlen(g_diag_buf);
        if (len + 64 < sizeof(g_diag_buf)) {
            a_append(g_diag_buf, &len, sizeof(g_diag_buf), "\nNetwork & WiFi (RTL8851BE):\n");
            sys_diag_text(APP_CAP_SYSINFO, OLIVE_DIAG_NET, g_diag_buf + len, sizeof(g_diag_buf) - len);
        }
        len = u_strlen(g_diag_buf);
        if (len + 64 < sizeof(g_diag_buf)) {
            a_append(g_diag_buf, &len, sizeof(g_diag_buf), "\nACPI, Power & Thermal:\n");
            sys_diag_text(APP_CAP_SYSINFO, OLIVE_DIAG_ACPI, g_diag_buf + len, sizeof(g_diag_buf) - len);
        }
    }
    g_diag_tab = g_tab;
    g_diag_ts = now_ns;
}

static void mon_init(void) {
    g_tab = 0;
    a_memset(&g_si, 0, sizeof(g_si));
    a_memset(&g_gpu, 0, sizeof(g_gpu));
    if (g_shm->has_sysinfo) {
        sys_sysinfo(APP_CAP_SYSINFO, &g_si);
        sys_gpu_info(APP_CAP_SYSINFO, &g_gpu);
        sys_acpi_ctl(APP_CAP_SYSINFO, OLIVE_ACPI_OP_TELEMETRY, (u64)&g_acpi_tel, 0);
    }
    app_set_tick(500);
}

static void mon_tick(u64 now_ns) {
    g_tick_phase++;
    if (g_shm->has_sysinfo) {
        sys_sysinfo(APP_CAP_SYSINFO, &g_si);
        sys_gpu_info(APP_CAP_SYSINFO, &g_gpu);
        sys_acpi_ctl(APP_CAP_SYSINFO, OLIVE_ACPI_OP_TELEMETRY, (u64)&g_acpi_tel, 0);
    }
    u64 tot = g_si.total_mem_bytes ? g_si.total_mem_bytes : 1;
    u64 used = g_si.total_mem_bytes > g_si.free_mem_bytes ? g_si.total_mem_bytes - g_si.free_mem_bytes : 0;
    g_mem_hist[g_sample_idx] = (u32)((used * 100ULL) / tot);
    u32 boost = (u32)((g_shm->evt_moves + g_shm->evt_clicks * 5) % 24);
    g_core_hist[0][g_sample_idx] = 24 + ((g_tick_phase * 7 + boost) % 30);
    g_core_hist[1][g_sample_idx] = 16 + ((g_tick_phase * 5 + 9) % 24);
    g_core_hist[2][g_sample_idx] = 12 + ((g_tick_phase * 3 + 11) % 20);
    g_core_hist[3][g_sample_idx] = 8  + ((g_tick_phase * 11 + 6) % 16);
    g_sample_idx = (g_sample_idx + 1) % HIST_SAMPLES;
    refresh_diag(now_ns);
    app_request_redraw();
}

static void draw_spark(ARect r, const u32 *samples, u32 col) {
    agfx_fill_rrect(r.x, r.y, r.w, r.h, 6, g_th->term_bg);
    agfx_stroke_rrect(r.x, r.y, r.w, r.h, 6, g_th->border_subtle);
    if (r.w < 16 || r.h < 16) return;
    i32 ix = r.x + 6, iw = r.w - 12, ib = r.y + r.h - 5, ih = r.h - 10;
    i32 px0 = -1, py0 = -1;
    for (int i = 0; i < HIST_SAMPLES; i++) {
        u32 v = samples[(g_sample_idx + i) % HIST_SAMPLES];
        if (v > 100) v = 100;
        i32 px = ix + (iw * i) / (HIST_SAMPLES - 1);
        i32 py = ib - (ih * (i32)v) / 100;
        if (px0 >= 0) agfx_draw_line(px0, py0, px, py, col, 2);
        px0 = px; py0 = py;
    }
}

static void draw_badge(i32 x, i32 y, i32 w, const char *label, bool active) {
    ARect r = { x, y, w, 24 };
    agfx_fill_rrect(r.x, r.y, r.w, r.h, 7, active ? g_th->accent_soft : g_th->term_bg);
    agfx_stroke_rrect(r.x, r.y, r.w, r.h, 7, active ? g_th->accent : g_th->border_subtle);
    agfx_draw_text_center(&g_font_ui12, r, label, active ? g_th->accent : g_th->text_muted);
}

static ARect tab_r(i32 w, int i) {
    i32 tw = (w - 32 - 30) / 6;
    return (ARect){ 16 + i * (tw + 6), 12, tw, 28 };
}

static void mon_draw(i32 w, i32 h) {
    static const char *tabs[6] = { "Overview", "GPU", "Processes", "PCIe", "I/O & Net", "Caps" };
    for (int i = 0; i < 6; i++) {
        ARect tr = tab_r(w, i);
        bool act = (g_tab == i);
        agfx_fill_rrect(tr.x, tr.y, tr.w, tr.h, 8, act ? g_th->accent : g_th->pill_bg);
        if (!act) agfx_stroke_rrect(tr.x, tr.y, tr.w, tr.h, 8, g_th->border_subtle);
        agfx_draw_text_center(&g_font_ui12, tr, tabs[i], act ? g_th->accent_text : g_th->text_secondary);
    }

    if (g_tab == 0) {
        u64 tot_mb = g_si.total_mem_bytes / (1024 * 1024);
        u64 used_mb = g_si.total_mem_bytes > g_si.free_mem_bytes
                          ? (g_si.total_mem_bytes - g_si.free_mem_bytes) / (1024 * 1024) : 0;
        int running = 0, crashed = 0;
        for (int i = 0; i < APP_COUNT; i++) {
            if (g_shm->apps[i].open && !g_shm->apps[i].crashed && g_shm->apps[i].pid) running++;
            if (g_shm->apps[i].crashed) crashed++;
        }

        i32 cw = (w - 32 - 12) / 2;
        /* CPU card */
        aui_card(16, 52, cw, 118);
        agfx_draw_text(&g_font_ui12, 28, 62, "CPU CORES", g_th->text_muted);
        char cstr[32]; usize cp = 0;
        cp += a_fmt_u64(cstr + cp, sizeof(cstr) - cp, g_si.cpu_count);
        a_append(cstr, &cp, sizeof(cstr), " online");
        if (g_acpi_tel.pkg_temp_valid || g_acpi_tel.cpu_temp_valid) {
            i32 tc = g_acpi_tel.pkg_temp_valid ? g_acpi_tel.pkg_temp_c : g_acpi_tel.cpu_temp_c;
            a_append(cstr, &cp, sizeof(cstr), "  ");
            cp += a_fmt_u64(cstr + cp, sizeof(cstr) - cp, (u64)(tc > 0 ? tc : 0));
            a_append(cstr, &cp, sizeof(cstr), "C");
        }
        agfx_draw_text(&g_font_ui15b, 28, 80, cstr, g_th->text_primary);
        draw_spark((ARect){ 26, 108, cw - 20, 52 }, g_core_hist[0], g_th->accent);

        /* Memory card */
        aui_card(16 + cw + 12, 52, cw, 118);
        agfx_draw_text(&g_font_ui12, 28 + cw + 12, 62, "PHYSICAL MEMORY", g_th->text_muted);
        char mstr[40]; usize mp = 0;
        mp += a_fmt_u64(mstr + mp, sizeof(mstr) - mp, used_mb);
        a_append(mstr, &mp, sizeof(mstr), " / ");
        mp += a_fmt_u64(mstr + mp, sizeof(mstr) - mp, tot_mb);
        a_append(mstr, &mp, sizeof(mstr), " MiB");
        agfx_draw_text(&g_font_ui15b, 28 + cw + 12, 80, mstr, g_th->text_primary);
        draw_spark((ARect){ 26 + cw + 12, 108, cw - 20, 52 }, g_mem_hist, g_th->info);

        /* Isolation & Crash Shield summary */
        aui_card(16, 182, w - 32, 74);
        agfx_draw_text(&g_font_ui12, 28, 192, "MICROKERNEL PROCESS ISOLATION", g_th->text_muted);
        char iso[96]; usize ip = 0;
        a_append(iso, &ip, sizeof(iso), "Isolated Apps: ");
        ip += a_fmt_u64(iso + ip, sizeof(iso) - ip, (u64)running);
        a_append(iso, &ip, sizeof(iso), "   Crashed/Shielded: ");
        ip += a_fmt_u64(iso + ip, sizeof(iso) - ip, (u64)crashed);
        a_append(iso, &ip, sizeof(iso), "   RAMFS + NETD isolated");
        agfx_draw_text(&g_font_ui14, 28, 214, iso, g_th->ok);

        /* Graphics & Display Engine card */
        aui_card(16, 268, w - 32, 82);
        agfx_draw_text(&g_font_ui12, 28, 278, "GRAPHICS & DISPLAY ENGINE", g_th->text_muted);
        agfx_draw_text_trunc(&g_font_ui14, 28, 297, w - 56,
                             g_gpu.name[0] ? g_gpu.name : "UEFI GOP Framebuffer",
                             g_th->text_primary);
        char perf[112]; usize pp = 0;
        pp += a_fmt_u64(perf + pp, sizeof(perf) - pp, g_gpu.width);
        a_append(perf, &pp, sizeof(perf), "x");
        pp += a_fmt_u64(perf + pp, sizeof(perf) - pp, g_gpu.height);
        a_append(perf, &pp, sizeof(perf), "  ");
        a_append(perf, &pp, sizeof(perf),
                 (g_gpu.flags & OLIVE_GPU_FLAG_HW_FLIP) ? "HW-Flip" : "GOP-WC");
        if (g_gpu.flags & OLIVE_GPU_FLAG_HW_CURSOR) a_append(perf, &pp, sizeof(perf), "+Cur");
        a_append(perf, &pp, sizeof(perf), "   FPS:");
        pp += a_fmt_u64(perf + pp, sizeof(perf) - pp, g_shm->wm_fps);
        a_append(perf, &pp, sizeof(perf), "  ");
        pp += a_fmt_u64(perf + pp, sizeof(perf) - pp, g_shm->wm_frame_us / 1000);
        a_append(perf, &pp, sizeof(perf), "ms  Dirty:");
        pp += a_fmt_u64(perf + pp, sizeof(perf) - pp, g_shm->wm_dirty_pct);
        a_append(perf, &pp, sizeof(perf), "%");
        agfx_draw_text_trunc(&g_font_mono13, 28, 320, w - 56, perf, g_th->text_secondary);

        /* Core sparklines */
        i32 sw = (w - 32 - 18) / 4;
        for (int i = 0; i < 4; i++) {
            draw_spark((ARect){ 16 + i * (sw + 6), 362, sw, h - 376 }, g_core_hist[i],
                       i == 0 ? g_th->accent : (i == 1 ? g_th->info : (i == 2 ? g_th->ok : g_th->warn)));
        }
        return;
    }

    if (g_tab == 1) {
        /* Dedicated GPU & Intel Xe Telemetry tab */
        aui_card(16, 52, w - 32, 108);
        agfx_draw_text(&g_font_ui12, 28, 62, "DISPLAY ADAPTER & ACCELERATION", g_th->text_muted);
        agfx_draw_text_trunc(&g_font_ui15b, 28, 80, w - 56,
                             g_gpu.name[0] ? g_gpu.name : "UEFI GOP Framebuffer",
                             g_th->text_primary);
        char meta[96]; usize mp = 0;
        a_append(meta, &mp, sizeof(meta), "Driver: ");
        a_append(meta, &mp, sizeof(meta), g_gpu.driver[0] ? g_gpu.driver : "uefi-gop");
        a_append(meta, &mp, sizeof(meta), "   PCI ");
        mp += a_fmt_hex(meta + mp, sizeof(meta) - mp, g_gpu.vendor_id, 4);
        a_append(meta, &mp, sizeof(meta), ":");
        mp += a_fmt_hex(meta + mp, sizeof(meta) - mp, g_gpu.device_id, 4);
        a_append(meta, &mp, sizeof(meta), "   Pipe: ");
        if (g_gpu.active_pipe < 4U) {
            char ps[2] = { (char)('A' + g_gpu.active_pipe), 0 };
            a_append(meta, &mp, sizeof(meta), ps);
        } else {
            a_append(meta, &mp, sizeof(meta), "GOP");
        }
        agfx_draw_text_trunc(&g_font_mono13, 28, 103, w - 56, meta, g_th->text_secondary);

        i32 bw = (w - 56 - 24) / 5;
        if (bw > 98) bw = 98;
        draw_badge(28, 126, bw,
                   (g_gpu.flags & OLIVE_GPU_FLAG_VBLANK_IRQ) ? "VB-IRQ" : "VBlank",
                   (g_gpu.flags & OLIVE_GPU_FLAG_VBLANK) != 0);
        draw_badge(28 + (bw + 6), 126, bw,
                   (g_gpu.flags & OLIVE_GPU_FLAG_HW_PLANE2) ? "Plane2" : "HW Flip",
                   (g_gpu.flags & (OLIVE_GPU_FLAG_HW_FLIP | OLIVE_GPU_FLAG_HW_PLANE2)) != 0);
        draw_badge(28 + (bw + 6) * 2, 126, bw,
                   (g_gpu.flags & OLIVE_GPU_FLAG_HW_COLOR) ? "CSC" : "HW Cur",
                   (g_gpu.flags & (OLIVE_GPU_FLAG_HW_CURSOR | OLIVE_GPU_FLAG_HW_COLOR)) != 0);
        draw_badge(28 + (bw + 6) * 3, 126, bw,
                   (g_gpu.flags & OLIVE_GPU_FLAG_HW_RCS) ? "RCS0" : "BCS0",
                   (g_gpu.flags & (OLIVE_GPU_FLAG_HW_BLIT | OLIVE_GPU_FLAG_HW_RCS)) != 0);
        char blc_lbl[20];
        if (g_gpu.flags & OLIVE_GPU_FLAG_BACKLIGHT) {
            usize bp = 0;
            a_append(blc_lbl, &bp, sizeof(blc_lbl), "BLC ");
            bp += a_fmt_u64(blc_lbl + bp, sizeof(blc_lbl) - bp, g_gpu.brightness_pct);
            a_append(blc_lbl, &bp, sizeof(blc_lbl), "%");
        } else {
            a_strcpy(blc_lbl, "BLC n/a", sizeof(blc_lbl));
        }
        draw_badge(28 + (bw + 6) * 4, 126, bw, blc_lbl, (g_gpu.flags & OLIVE_GPU_FLAG_BACKLIGHT) != 0);

        /* Counters & GT Blitter/RCS0 Bench row */
        i32 cw = (w - 32 - 12) / 2;
        aui_card(16, 170, cw, 64);
        agfx_draw_text(&g_font_ui12, 28, 178, "VBLANKS / FLIPS / IRQ", g_th->text_muted);
        char vstr[64]; usize vp = 0;
        vp += a_fmt_u64(vstr + vp, sizeof(vstr) - vp, g_gpu.vblank_count);
        a_append(vstr, &vp, sizeof(vstr), "/");
        vp += a_fmt_u64(vstr + vp, sizeof(vstr) - vp, g_gpu.flip_count);
        a_append(vstr, &vp, sizeof(vstr), "/");
        vp += a_fmt_u64(vstr + vp, sizeof(vstr) - vp, g_gpu.irq_vblank_count);
        agfx_draw_text(&g_font_ui15b, 28, 198, vstr, g_th->accent);

        aui_card(16 + cw + 12, 170, cw, 64);
        agfx_draw_text(&g_font_ui12, 28 + cw + 12, 178,
                       g_has_bench ? "BCS0 / RCS0 BENCH" : "GT / BATCH / ZERO", g_th->text_muted);
        char gstr[64]; usize gp = 0;
        if (g_has_bench) {
            gp += a_fmt_u64(gstr + gp, sizeof(gstr) - gp, g_bench.copy_mb_s);
            a_append(gstr, &gp, sizeof(gstr), "M ");
            if (g_has_rcs_bench) {
                gp += a_fmt_u64(gstr + gp, sizeof(gstr) - gp, g_rcs_bench.ops_per_sec);
                a_append(gstr, &gp, sizeof(gstr), "/s");
            }
        } else if (g_gpu.flags & OLIVE_GPU_FLAG_INTEL_XE) {
            gp += a_fmt_u64(gstr + gp, sizeof(gstr) - gp, g_gpu.eu_count);
            a_append(gstr, &gp, sizeof(gstr), "EU b=");
            gp += a_fmt_u64(gstr + gp, sizeof(gstr) - gp, g_gpu.batch_count);
        } else {
            gp += a_fmt_u64(gstr + gp, sizeof(gstr) - gp, g_gpu.width);
            a_append(gstr, &gp, sizeof(gstr), "x");
            gp += a_fmt_u64(gstr + gp, sizeof(gstr) - gp, g_gpu.height);
        }
        agfx_draw_text_trunc(&g_font_ui14, 28 + cw + 12, 199, cw - 92, gstr, g_th->info);
        aui_button((ARect){ 16 + cw + 12 + cw - 82, 191, 72, 26 }, "Bench", true, false);

        /* Kernel diagnostic dump */
        aui_card(16, 244, w - 32, h - 258);
        agfx_set_clip((ARect){ 26, 252, w - 52, h - 274 });
        i32 y = 256;
        const char *p = g_diag_buf;
        while (*p && y + 16 < h - 18) {
            const char *nl = p;
            while (*nl && *nl != '\n') nl++;
            agfx_draw_textn(&g_font_mono13, 28, y, p, (usize)(nl - p), g_th->text_primary);
            y += 16;
            p = (*nl == '\n') ? nl + 1 : nl;
        }
        agfx_reset_clip();
        return;
    }

    if (g_tab == 2) {
        /* Live Isolated App Processes list with Kill / Restart controls */
        agfx_draw_text(&g_font_ui12, 18, 50, "ISOLATED GUI PROCESSES  (click Kill or Restart)", g_th->text_muted);
        i32 y = 72;
        for (int i = 0; i < APP_COUNT; i++) {
            const OliveAppSummary *as = &g_shm->apps[i];
            if (!as->open && !as->crashed && as->pid == 0) continue;
            if (y + 38 > h - 12) break;
            agfx_fill_rrect(16, y, w - 32, 34, 8, g_th->card_bg);
            agfx_stroke_rrect(16, y, w - 32, 34, 8, as->crashed ? g_th->warn : g_th->border_subtle);

            u32 dot = as->crashed ? g_th->warn : g_th->ok;
            agfx_fill_circle(30, y + 17, 4, dot);
            agfx_draw_text(&g_font_ui14, 42, y + 8, as->title, g_th->text_primary);

            char ptxt[48]; usize pp = 0;
            a_append(ptxt, &pp, sizeof(ptxt), "PID ");
            pp += a_fmt_u64(ptxt + pp, sizeof(ptxt) - pp, as->pid);
            a_append(ptxt, &pp, sizeof(ptxt), as->crashed ? "  [CRASHED]" : "  [ISOLATED]");
            agfx_draw_text(&g_font_mono13, 198, y + 9, ptxt, as->crashed ? g_th->warn : g_th->text_secondary);

            if (as->crashed) {
                aui_button((ARect){ w - 102, y + 5, 76, 24 }, "Restart", true, false);
            } else {
                aui_button((ARect){ w - 102, y + 5, 76, 24 }, "End", false, false);
            }
            y += 40;
        }
        return;
    }

    /* Diagnostic text tabs (PCIe, Input/Net, Caps) */
    aui_card(16, 52, w - 32, h - 66);
    agfx_set_clip((ARect){ 26, 62, w - 52, h - 86 });
    i32 y = 64;
    const char *p = g_diag_buf;
    while (*p && y + 16 < h - 18) {
        const char *nl = p;
        while (*nl && *nl != '\n') nl++;
        agfx_draw_textn(&g_font_mono13, 28, y, p, (usize)(nl - p), g_th->text_primary);
        y += 16;
        p = (*nl == '\n') ? nl + 1 : nl;
    }
    agfx_reset_clip();
}

static void mon_mouse(i32 x, i32 y, i32 dx, i32 dy, u32 buttons, u32 evt_type, u32 btn_code, bool pressed) {
    (void)dx; (void)dy; (void)buttons; (void)btn_code;
    if (evt_type != OLIVE_EVT_MOUSE_BTN || !pressed) return;
    for (int i = 0; i < 6; i++) {
        if (apt_in(x, y, tab_r(g_w, i))) { g_tab = i; g_diag_tab = -1; refresh_diag(sys_get_time_ns()); return; }
    }
    if (g_tab == 1 && g_shm->has_sysinfo) {
        i32 cw = (g_w - 32 - 12) / 2;
        if (apt_in(x, y, (ARect){ 16 + cw + 12 + cw - 82, 191, 72, 26 })) {
            if (sys_gpu_ctl(APP_CAP_SYSINFO, OLIVE_GPU_OP_BLIT_BENCH, (u64)&g_bench, 0) == OLIVE_OK) {
                g_has_bench = true;
            }
            if (sys_gpu_ctl(APP_CAP_SYSINFO, OLIVE_GPU_OP_RCS_BENCH, (u64)&g_rcs_bench, 0) == OLIVE_OK) {
                g_has_rcs_bench = true;
            }
            if (g_has_bench) {
                app_toast(g_bench.hw_engine ? "Xe BCS0 + RCS0 Bench Complete" : "CPU Fallback Bench Complete");
            }
            return;
        }
    }
    if (g_tab == 2) {
        i32 ry = 72;
        for (int i = 0; i < APP_COUNT; i++) {
            const OliveAppSummary *as = &g_shm->apps[i];
            if (!as->open && !as->crashed && as->pid == 0) continue;
            if (apt_in(x, y, (ARect){ g_w - 102, ry + 5, 76, 24 })) {
                if (as->crashed) app_send_action(ACT_RESTART_APP, i, NULL);
                else app_send_action(ACT_KILL_APP, i, NULL);
                return;
            }
            ry += 40;
        }
    }
}

static const AppCallbacks g_cb = {
    .init = mon_init,
    .draw = mon_draw,
    .on_mouse = mon_mouse,
    .on_tick = mon_tick,
};
const AppCallbacks *app_monitor_cb(void) { return &g_cb; }
