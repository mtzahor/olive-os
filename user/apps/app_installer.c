#include "app_sdk.h"
#include <olive/install_probe.h>

/* ================= OLIVE OS SAFE DUAL-BOOT INSTALLER & PARTITION MANAGER =================
 * Isolated Ring 3 wizard (APP_INSTALLER). All mutating disk & partition calls
 * are brokered exclusively for APP_INSTALLER through desktop -> kernel, where
 * hard guards unconditionally protect Linux, Swap, LVM, LUKS, Windows, ESP,
 * and non-Olive /EFI/BOOT/BOOTX64.EFI binaries. */

enum {
    INST_STEP_WELCOME    = 0,
    INST_STEP_PARTITIONS = 1,
    INST_STEP_DUALBOOT   = 2,
    INST_STEP_CONFIRM    = 3,
    INST_STEP_INSTALL    = 4,
};

enum {
    INST_MODE_DUAL_FULL  = 0, /* Existing ESP + Olive Data partition */
    INST_MODE_ESP_ONLY   = 1, /* Zero repartitioning: /EFI/OLIVE/ only */
    INST_MODE_BLANK_DISK = 2, /* Initialize genuinely blank disk */
};

typedef struct {
    u32 mod_idx;
    const char *dst_path;
    const char *label;
} InstallModEntry;

static const InstallModEntry k_install_mods[] = {
    { OLIVE_MOD_BOOTX64,    "/EFI/OLIVE/BOOTX64.EFI",  "UEFI Bootloader" },
    { OLIVE_MOD_KERNEL,     "/EFI/OLIVE/KERNEL.ELF",   "Olive Microkernel" },
    { OLIVE_MOD_INIT,       "/EFI/OLIVE/INIT.ELF",     "Root Server (init)" },
    { OLIVE_MOD_SHELL,      "/EFI/OLIVE/SHELL.ELF",    "POSIX Serial Shell" },
    { OLIVE_MOD_RAMFS,      "/EFI/OLIVE/RAMFS.ELF",    "RAMFS Server" },
    { OLIVE_MOD_DESKTOP,    "/EFI/OLIVE/DESKTOP.ELF",  "Display Compositor" },
    { OLIVE_MOD_APPS,       "/EFI/OLIVE/APPS.ELF",     "Built-in Apps Suite" },
    { OLIVE_MOD_NETD,       "/EFI/OLIVE/NETD.ELF",     "Network & TLS Stack" },
    { OLIVE_MOD_RTW_FW,     "/EFI/OLIVE/RTW8851B.BIN", "RTL8851BE Wi-Fi FW" },
    { OLIVE_MOD_WALLPAPERS, "/EFI/OLIVE/WALLPAPR.PAK", "Wallpaper Pack" },
    { OLIVE_MOD_BUILDID,    "/EFI/OLIVE/BUILDID.TXT",  "Build Identifier" },
};

#define INSTALL_MOD_CNT ((u32)(sizeof(k_install_mods) / sizeof(k_install_mods[0])))
#define MAX_LOG_LINES   28

/* State (static to avoid large Ring 3 stack frames) */
static OliveStorageInfo  g_si;
static OliveDiskLayout   g_lay;
static OliveInstallProbe g_probe;
static i32  g_step = INST_STEP_WELCOME;
static u32  g_sel_disk = 0;
static bool g_sel_is_gap = false;
static i32  g_sel_idx = 0; /* partition index into g_lay.parts or gap index into g_lay.gaps */
static u64  g_new_size_mb = 512;
static bool g_confirm_del = false;

static i32  g_mode = INST_MODE_ESP_ONLY;
static u32  g_action = OLIVE_ACT_INSTALL;
static u32  g_opt_systemd = 0;
static u32  g_opt_grub_guide = 1;
static u32  g_opt_fallback = 0;

static bool g_safety_checked = false;
static char g_confirm_text[16];
static usize g_confirm_len = 0;

static bool g_installing = false;
static bool g_install_done = false;
static bool g_install_ok = false;
static u32  g_install_phase = 0;
static u32  g_install_total = INSTALL_MOD_CNT + 5U;
static u32  g_target_esp_vol = 0xFFFFFFFFU;
static u32  g_target_data_vol = 0xFFFFFFFFU;
static u32  g_mod_present_cnt = 0;
static u64  g_mod_total_bytes = 0;
static char g_status_msg[96];
static char g_log[MAX_LOG_LINES][80];
static i32  g_log_cnt = 0;
static u32  g_log_ok[MAX_LOG_LINES];

/* Dynamic hit rects populated cleanly during draw() */
static ARect g_r_next, g_r_back, g_r_refresh;
static ARect g_r_quick_act;
static ARect g_r_act_choice[2];
static ARect g_r_disk[OLIVE_BLK_MAX_DEVS];
static ARect g_r_seg_part[OLIVE_BLK_MAX_PARTS];
static ARect g_r_seg_gap[OLIVE_BLK_MAX_GAPS];
static ARect g_r_row_part[OLIVE_BLK_MAX_PARTS];
static ARect g_r_row_gap[OLIVE_BLK_MAX_GAPS];
static ARect g_r_sz[6];
static ARect g_r_act1, g_r_act2, g_r_act3;
static ARect g_r_mode[3];
static ARect g_r_chk_sd, g_r_chk_grub, g_r_chk_fb;
static ARect g_r_safety_chk, g_r_typebox;
static ARect g_r_done_files, g_r_done_reboot;

static void log_push(const char *msg, u32 ok_kind) {
    if (g_log_cnt >= MAX_LOG_LINES) {
        for (i32 i = 1; i < MAX_LOG_LINES; i++) {
            a_strcpy(g_log[i - 1], g_log[i], sizeof(g_log[0]));
            g_log_ok[i - 1] = g_log_ok[i];
        }
        g_log_cnt = MAX_LOG_LINES - 1;
    }
    a_strcpy(g_log[g_log_cnt], msg, sizeof(g_log[0]));
    g_log_ok[g_log_cnt] = ok_kind; /* 0=info, 1=ok, 2=err, 3=skip */
    g_log_cnt++;
}

static void scan_modules(void) {
    g_mod_present_cnt = 0;
    g_mod_total_bytes = 0;
    if (!g_shm->has_sysinfo) return;
    for (u32 i = 0; i < INSTALL_MOD_CNT; i++) {
        u64 sz = 0;
        if (sys_boot_mod_info(APP_CAP_SYSINFO, k_install_mods[i].mod_idx, &sz) == OLIVE_OK && sz > 0) {
            g_mod_present_cnt++;
            g_mod_total_bytes += sz;
        }
    }
}

static void sync_action_for_probe(void) {
    if (g_probe.state == OLIVE_INST_CORRUPT) {
        g_action = OLIVE_ACT_REPAIR;
    } else if (g_probe.state == OLIVE_INST_UPGRADE) {
        if (g_action != OLIVE_ACT_UPGRADE && g_action != OLIVE_ACT_REPAIR) {
            g_action = OLIVE_ACT_UPGRADE;
        }
    } else if (g_probe.state == OLIVE_INST_CURRENT) {
        g_action = OLIVE_ACT_REPAIR;
    } else {
        g_action = OLIVE_ACT_INSTALL;
    }
}

static bool inst_stat_exists(u32 vol_id, const char *path, u32 *size_out) {
    if (vol_id == 0xFFFFFFFFU || !path || !g_shm->has_sysinfo) return false;
    OliveDirEntry st;
    a_memset(&st, 0, sizeof(st));
    if (!ipr_stat(APP_CAP_SYSINFO, vol_id, path, &st) || st.is_dir) return false;
    if (size_out) *size_out = st.size;
    return true;
}

static void refresh_storage(void) {
    g_confirm_del = false;
    a_memset(&g_si, 0, sizeof(g_si));
    a_memset(&g_lay, 0, sizeof(g_lay));
    a_memset(&g_probe, 0, sizeof(g_probe));
    if (!g_shm->has_sysinfo) return;
    sys_storage_info(APP_CAP_SYSINFO, &g_si);
    if (g_si.disk_count == 0) return;
    if (g_sel_disk >= g_si.disk_count) g_sel_disk = 0;

    OliveStorLayoutReq lr = { .dev_id = g_sel_disk, .pad = 0, .layout_ptr = (u64)&g_lay };
    (void)sys_storage_ctl(APP_CAP_SYSINFO, OLIVE_STOR_OP_DISK_LAYOUT, (u64)&lr);

    /* Choose sensible default selection */
    if (!g_sel_is_gap && g_sel_idx >= (i32)g_lay.part_count) g_sel_idx = 0;
    if (g_sel_is_gap && g_sel_idx >= (i32)g_lay.gap_count) { g_sel_is_gap = false; g_sel_idx = 0; }
    if (g_lay.part_count == 0 && g_lay.gap_count > 0) { g_sel_is_gap = true; g_sel_idx = 0; }

    /* Clamp default size preset to fit disk sector rule */
    if (g_lay.sector_size == 4096U && g_new_size_mb < 320U) g_new_size_mb = 320U;

    /* Update target vols & dual-boot defaults */
    g_target_esp_vol = 0xFFFFFFFFU;
    g_target_data_vol = 0xFFFFFFFFU;
    for (u32 v = 0; v < g_si.vol_count; v++) {
        if (g_si.vols[v].dev_id != g_sel_disk) continue;
        if (g_si.vols[v].is_esp && g_target_esp_vol == 0xFFFFFFFFU) g_target_esp_vol = v;
        if (g_si.vols[v].is_olive_data && g_target_data_vol == 0xFFFFFFFFU) g_target_data_vol = v;
    }
    if (g_lay.is_blank) {
        g_mode = INST_MODE_BLANK_DISK;
    } else if (g_target_esp_vol != 0xFFFFFFFFU && g_target_data_vol != 0xFFFFFFFFU) {
        g_mode = INST_MODE_DUAL_FULL;
    } else {
        g_mode = INST_MODE_ESP_ONLY;
    }

    olive_probe_existing_install(APP_CAP_SYSINFO, g_target_esp_vol, g_target_data_vol, &g_probe);
    g_action = OLIVE_ACT_INSTALL;
    sync_action_for_probe();

    g_opt_systemd = (g_lay.esp_has_systemd_boot || g_probe.has_systemd_entry) ? 1U : 0U;
    if (g_lay.esp_bootx64_is_non_olive) g_opt_fallback = 0U;
}

static void inst_init(void) {
    g_step = INST_STEP_WELCOME;
    g_sel_disk = 0;
    g_sel_is_gap = false;
    g_sel_idx = 0;
    g_new_size_mb = 512;
    g_confirm_del = false;
    g_safety_checked = false;
    g_confirm_text[0] = 0;
    g_confirm_len = 0;
    g_installing = false;
    g_install_done = false;
    g_install_ok = false;
    g_log_cnt = 0;
    g_status_msg[0] = 0;
    scan_modules();
    refresh_storage();
    /* Prefer first writable disk with Linux/ESP (matches N150 UFS layout) */
    for (u32 i = 0; i < g_si.disk_count; i++) {
        if (!g_si.disks[i].read_only && (g_si.disks[i].has_linux || g_si.disks[i].has_esp)) {
            g_sel_disk = i;
            refresh_storage();
            break;
        }
    }
    app_set_tick(0);
}

static u32 part_color(u32 kind) {
    switch (kind) {
    case OLIVE_PART_ESP:        return g_th->info;
    case OLIVE_PART_OLIVE_DATA: return g_th->accent;
    case OLIVE_PART_FAT32_DATA: return g_th->ok;
    case OLIVE_PART_LINUX_FS:   return g_th->danger;
    case OLIVE_PART_LINUX_SWAP:
    case OLIVE_PART_LINUX_LVM:
    case OLIVE_PART_LUKS:       return g_th->warn;
    case OLIVE_PART_WINDOWS:    return g_th->warn;
    default:                    return g_th->text_muted;
    }
}

static const char *part_kind_label(u32 kind) {
    switch (kind) {
    case OLIVE_PART_ESP:        return "EFI System";
    case OLIVE_PART_LINUX_FS:   return "Linux FS";
    case OLIVE_PART_LINUX_SWAP: return "Linux Swap";
    case OLIVE_PART_LINUX_LVM:  return "Linux LVM";
    case OLIVE_PART_LUKS:       return "Encrypted LUKS";
    case OLIVE_PART_WINDOWS:    return "Windows";
    case OLIVE_PART_OLIVE_DATA: return "Olive OS Data";
    case OLIVE_PART_FAT32_DATA: return "FAT32 Data";
    default:                    return "Protected";
    }
}

static const char *confirm_keyword(void) {
    if (g_action == OLIVE_ACT_REPAIR) return "REPAIR";
    if (g_action == OLIVE_ACT_UPGRADE) return "UPGRADE";
    return "INSTALL";
}

static bool confirm_word_ok(void) {
    return u_strcmp(g_confirm_text, confirm_keyword()) == 0 ||
           u_strcmp(g_confirm_text, "INSTALL") == 0;
}

static bool confirm_is_ready(void) {
    return g_safety_checked && confirm_word_ok();
}

static void draw_stepper(i32 w) {
    static const char *names[5] = { "1 Welcome", "2 Partitions", "3 Dual-Boot", "4 Confirm", "5 Install" };
    agfx_fill_rect(0, 0, w, 46, g_th->card_bg_alt);
    agfx_hline(0, 45, w, g_th->border_subtle);
    i32 gap = 10;
    i32 pw = (w - 32 - gap * 4) / 5;
    for (i32 i = 0; i < 5; i++) {
        i32 x = 16 + i * (pw + gap);
        bool active = (i == g_step);
        bool done = (i < g_step || (i == 4 && g_install_done && g_install_ok));
        u32 bg = active ? g_th->accent : (done ? g_th->accent_soft : g_th->card_bg);
        u32 fg = active ? g_th->accent_text : (done ? g_th->accent : g_th->text_muted);
        agfx_fill_rrect(x, 9, pw, 28, 8, bg);
        if (!active) agfx_stroke_rrect(x, 9, pw, 28, 8, done ? g_th->accent : g_th->border_subtle);
        agfx_draw_text_center(&g_font_ui12, (ARect){ x, 9, pw, 28 }, names[i], fg);
    }
}

static void draw_footer(i32 w, i32 h, bool show_back, bool show_next, const char *next_lbl, bool next_en) {
    agfx_fill_rect(0, h - 54, w, 54, g_th->card_bg_alt);
    agfx_hline(0, h - 54, w, g_th->border_subtle);
    g_r_back = (ARect){ 0, 0, 0, 0 };
    g_r_next = (ARect){ 0, 0, 0, 0 };
    if (g_status_msg[0]) {
        agfx_draw_text_trunc(&g_font_ui12, 118, h - 34, w - 300, g_status_msg, g_th->text_secondary);
    }
    if (show_back) {
        g_r_back = (ARect){ 16, h - 42, 92, 32 };
        aui_button(g_r_back, "< Back", false, false);
    }
    if (show_next) {
        i32 nw = 156;
        g_r_next = (ARect){ w - nw - 16, h - 42, nw, 32 };
        if (next_en) aui_button(g_r_next, next_lbl, true, false);
        else {
            agfx_fill_rrect(g_r_next.x, g_r_next.y, g_r_next.w, g_r_next.h, 8, g_th->card_bg);
            agfx_stroke_rrect(g_r_next.x, g_r_next.y, g_r_next.w, g_r_next.h, 8, g_th->border_subtle);
            agfx_draw_text_center(&g_font_ui12, g_r_next, next_lbl, g_th->text_muted);
        }
    }
}

static void draw_step_welcome(i32 w, i32 h) {
    g_r_quick_act = (ARect){ 0, 0, 0, 0 };
    i32 x = 22, cw = w - 44;
    aui_card(x, 58, cw, 118);
    agfx_fill_rrect(x + 20, 74, 54, 54, 14, g_th->accent_soft);
    agfx_fill_rrect(x + 33, 86, 28, 30, 7, g_th->accent);
    agfx_fill_rect(x + 41, 94, 12, 10, g_th->accent_text);
    agfx_fill_rect(x + 45, 102, 4, 8, g_th->accent_text);

    agfx_draw_text(&g_font_ui17, x + 90, 72, "Install Olive OS Safely in Dual-Boot", g_th->text_primary);
    agfx_draw_text(&g_font_ui14, x + 90, 99,
                   "Install alongside Linux without shrinking, formatting, or overwriting", g_th->text_secondary);
    agfx_draw_text(&g_font_ui14, x + 90, 118,
                   "your Linux partitions, LUKS/LVM volumes, GRUB, or systemd-boot.", g_th->text_secondary);

    char sum[96]; usize sp = 0;
    a_append(sum, &sp, sizeof(sum), "Detected ");
    sp += a_fmt_u64(sum + sp, sizeof(sum) - sp, g_si.disk_count);
    a_append(sum, &sp, sizeof(sum), " disk(s)   |   ");
    sp += a_fmt_u64(sum + sp, sizeof(sum) - sp, g_mod_present_cnt);
    a_append(sum, &sp, sizeof(sum), " boot modules in RAM (");
    sp += a_fmt_u64(sum + sp, sizeof(sum) - sp, g_mod_total_bytes / (1024ULL * 1024ULL));
    a_append(sum, &sp, sizeof(sum), " MiB)");
    agfx_draw_text(&g_font_ui12, x + 90, 146, sum, g_th->accent);

    /* 3 safety pillar cards */
    i32 gap = 14, sw = (cw - gap * 2) / 3, sy = 190, sh = 132;
    static const char *ptitles[3] = { "Linux Always Locked", "Zero Forced Repartition", "Read-Back Verified" };
    static const char *pline1[3]  = { "Kernel unconditionally refuses", "Installs into /EFI/OLIVE/ on", "Every ELF & firmware image is" };
    static const char *pline2[3]  = { "to delete or format Linux, Swap,", "your existing ESP. Only free", "read back from disk and checked" };
    static const char *pline3[3]  = { "LVM, LUKS, Windows, or ESP.", "unallocated gaps can be used.", "byte-for-byte before finishing." };
    for (i32 i = 0; i < 3; i++) {
        i32 px = x + i * (sw + gap);
        aui_card(px, sy, sw, sh);
        u32 col = (i == 0) ? g_th->danger : ((i == 1) ? g_th->info : g_th->ok);
        agfx_fill_rrect(px + 14, sy + 14, 34, 8, 4, col);
        agfx_draw_text(&g_font_ui14, px + 14, sy + 30, ptitles[i], g_th->text_primary);
        agfx_draw_text(&g_font_ui12, px + 14, sy + 58, pline1[i], g_th->text_secondary);
        agfx_draw_text(&g_font_ui12, px + 14, sy + 78, pline2[i], g_th->text_secondary);
        agfx_draw_text(&g_font_ui12, px + 14, sy + 98, pline3[i], g_th->text_secondary);
    }

    i32 by = 336, bh = h - by - 68;
    if (bh < 108) bh = 108;
    if (g_probe.state != OLIVE_INST_NONE) {
        u32 bcol = (g_probe.state == OLIVE_INST_CORRUPT) ? g_th->warn : g_th->ok;
        agfx_fill_rrect(x, by, cw, bh, 12, g_th->card_bg);
        agfx_stroke_rrect_thick(x, by, cw, bh, 12, 2, bcol);
        const char *etitle = (g_probe.state == OLIVE_INST_CORRUPT)
            ? "Partial / Corrupted Olive OS Installation Detected"
            : ((g_probe.state == OLIVE_INST_UPGRADE)
                ? "Older Olive OS Image Detected - Upgrade Available"
                : "Olive OS Already Installed & Up To Date");
        const char *esub = (g_probe.state == OLIVE_INST_CORRUPT)
            ? "Repair mode is enabled automatically across all install modes. Linux & user data stay untouched."
            : ((g_probe.state == OLIVE_INST_UPGRADE)
                ? "Upgrade updates /EFI/OLIVE/ binaries in place while keeping your Linux & Olive Data files intact."
                : "All boot binaries are verified. You can still run a Repair / Reinstall if needed.");
        const char *qbtn = (g_probe.state == OLIVE_INST_CORRUPT)
            ? "Repair Install ->"
            : ((g_probe.state == OLIVE_INST_UPGRADE) ? "Upgrade Olive OS ->" : "Repair / Reinstall ->");
        agfx_fill_rrect(x + 16, by + 16, 8, 22, 4, bcol);
        agfx_draw_text(&g_font_ui14, x + 32, by + 18, etitle, bcol);
        agfx_draw_text_trunc(&g_font_ui12, x + 16, by + 48, cw - 210, g_probe.summary, g_th->text_primary);
        agfx_draw_text_trunc(&g_font_ui12, x + 16, by + 70, cw - 210, esub, g_th->text_secondary);
        if (!g_lay.read_only && g_target_esp_vol != 0xFFFFFFFFU) {
            g_r_quick_act = (ARect){ x + cw - 186, by + 46, 170, 34 };
            aui_button(g_r_quick_act, qbtn, true, false);
        }
        if (bh >= 114) {
            agfx_draw_text_trunc(&g_font_ui12, x + 16, by + 94, cw - 32,
                                 "Use the button on the right to jump to confirmation, or click below to review partitions.",
                                 g_th->text_muted);
        }
    } else {
        aui_card(x, by, cw, bh);
        agfx_draw_text(&g_font_ui14, x + 16, by + 14, "Before You Begin", g_th->text_primary);
        agfx_draw_text(&g_font_ui12, x + 16, by + 40,
                       "1. On your Intel N150 laptop, Olive OS never overwrites a non-Olive /EFI/BOOT/BOOTX64.EFI.",
                       g_th->text_secondary);
        agfx_draw_text(&g_font_ui12, x + 16, by + 62,
                       "2. For a dedicated persistent data partition, leave free unallocated space (or shrink once in Linux GParted).",
                       g_th->text_secondary);
        agfx_draw_text(&g_font_ui12, x + 16, by + 84,
                       "3. After install, pick Olive OS from systemd-boot, GRUB, or your UEFI boot menu (Esc / F12).",
                       g_th->text_secondary);
    }

    const char *nlabel = (g_probe.state == OLIVE_INST_CORRUPT)
        ? "Choose Mode / Repair ->"
        : ((g_probe.state == OLIVE_INST_UPGRADE) ? "Customize / Upgrade ->" : "Get Started ->");
    draw_footer(w, h, false, true, nlabel, g_si.disk_count > 0 && g_shm->has_sysinfo);
}

static void draw_step_partitions(i32 w, i32 h) {
    a_memset(g_r_disk, 0, sizeof(g_r_disk));
    a_memset(g_r_seg_part, 0, sizeof(g_r_seg_part));
    a_memset(g_r_seg_gap, 0, sizeof(g_r_seg_gap));
    a_memset(g_r_row_part, 0, sizeof(g_r_row_part));
    a_memset(g_r_row_gap, 0, sizeof(g_r_row_gap));
    a_memset(g_r_sz, 0, sizeof(g_r_sz));
    g_r_act1 = g_r_act2 = g_r_act3 = (ARect){ 0, 0, 0, 0 };

    i32 x = 18, cw = w - 36;
    /* Disk tab strip */
    i32 dx = x;
    for (u32 i = 0; i < g_si.disk_count && i < 5; i++) {
        char lbl[32]; usize lp = 0;
        a_append(lbl, &lp, sizeof(lbl), g_si.disks[i].name);
        a_append(lbl, &lp, sizeof(lbl), " (");
        lp += a_fmt_u64(lbl + lp, sizeof(lbl) - lp, g_si.disks[i].size_mb);
        a_append(lbl, &lp, sizeof(lbl), "M)");
        i32 tw = agfx_text_w(&g_font_ui12, lbl) + 22;
        bool act = (i == g_sel_disk);
        g_r_disk[i] = (ARect){ dx, 58, tw, 28 };
        agfx_fill_rrect(dx, 58, tw, 28, 7, act ? g_th->sel_bg : g_th->card_bg);
        agfx_stroke_rrect(dx, 58, tw, 28, 7, act ? g_th->accent : g_th->border_subtle);
        agfx_draw_text_center(&g_font_ui12, g_r_disk[i], lbl, act ? g_th->accent_text : g_th->text_primary);
        dx += tw + 8;
    }
    g_r_refresh = (ARect){ w - 102, 58, 84, 28 };
    aui_button(g_r_refresh, "Refresh", false, false);

    /* Proportional color-coded GPT partition bar */
    aui_card(x, 96, cw, 62);
    u32 total_segs = g_lay.part_count + g_lay.gap_count;
    i32 bx = x + 12, bw = cw - 24, by = 110, bh = 34;
    if (g_lay.is_blank) {
        agfx_fill_rrect(bx, by, bw, bh, 7, g_th->accent_soft);
        agfx_stroke_rrect(bx, by, bw, bh, 7, g_th->accent);
        agfx_draw_text_center(&g_font_ui12, (ARect){ bx, by, bw, bh },
                              "BLANK UNPARTITIONED DISK (Ready for GPT ESP + Olive Data)", g_th->accent);
    } else if (total_segs == 0) {
        agfx_fill_rrect(bx, by, bw, bh, 7, g_th->card_bg_alt);
        agfx_draw_text_center(&g_font_ui12, (ARect){ bx, by, bw, bh },
                              "No GPT partitions detected", g_th->text_muted);
    } else {
        u64 sum_mb = 0;
        for (u32 i = 0; i < g_lay.part_count; i++) sum_mb += (g_lay.parts[i].size_mb ? g_lay.parts[i].size_mb : 1);
        for (u32 i = 0; i < g_lay.gap_count; i++) sum_mb += (g_lay.gaps[i].size_mb ? g_lay.gaps[i].size_mb : 1);
        i32 cx = bx, rem_w = bw;
        for (u32 i = 0; i < g_lay.part_count; i++) {
            u64 mb = g_lay.parts[i].size_mb ? g_lay.parts[i].size_mb : 1;
            i32 sw = (i + 1 == g_lay.part_count && g_lay.gap_count == 0) ? rem_w : (i32)((mb * (u64)bw) / sum_mb);
            if (sw < 54) sw = 54;
            if (sw > rem_w) sw = rem_w;
            bool sel = (!g_sel_is_gap && g_sel_idx == (i32)i);
            g_r_seg_part[i] = (ARect){ cx, by, sw - 2, bh };
            u32 col = part_color(g_lay.parts[i].kind);
            agfx_fill_rrect(cx, by, sw - 2, bh, 6, col);
            if (sel) agfx_stroke_rrect_thick(cx - 1, by - 1, sw, bh + 2, 7, 2, g_th->text_primary);
            char sl[24]; usize slp = 0;
            a_append(sl, &slp, sizeof(sl), "p"); slp += a_fmt_u64(sl + slp, sizeof(sl) - slp, g_lay.parts[i].part_idx);
            if (sw > 88) { a_append(sl, &slp, sizeof(sl), " "); a_append(sl, &slp, sizeof(sl), g_lay.parts[i].fs_hint); }
            agfx_draw_text_center(&g_font_ui12, g_r_seg_part[i], sl, RGB(255, 255, 255));
            cx += sw; rem_w -= sw;
        }
        for (u32 i = 0; i < g_lay.gap_count; i++) {
            i32 sw = (i + 1 == g_lay.gap_count) ? rem_w : (i32)((g_lay.gaps[i].size_mb * (u64)bw) / sum_mb);
            if (sw < 64 && rem_w >= 64) sw = 64;
            if (sw > rem_w) sw = rem_w;
            if (sw <= 4) continue;
            bool sel = (g_sel_is_gap && g_sel_idx == (i32)i);
            g_r_seg_gap[i] = (ARect){ cx, by, sw - 2, bh };
            agfx_fill_rrect(cx, by, sw - 2, bh, 6, g_th->accent_soft);
            agfx_stroke_rrect_thick(cx, by, sw - 2, bh, 6, sel ? 2 : 1, g_th->accent);
            agfx_draw_text_center(&g_font_ui12, g_r_seg_gap[i], "FREE", g_th->accent);
            cx += sw; rem_w -= sw;
        }
    }

    /* Partition / free gap list on left, inspector card on right */
    i32 lw = (cw * 58) / 100;
    i32 rx = x + lw + 12, rw = cw - lw - 12;
    i32 list_y = 170, list_h = h - 236;
    aui_card(x, list_y, lw, list_h);
    i32 ry = list_y + 10;
    for (u32 i = 0; i < g_lay.part_count && ry + 32 < list_y + list_h; i++) {
        const OlivePartEntry *pe = &g_lay.parts[i];
        bool sel = (!g_sel_is_gap && g_sel_idx == (i32)i);
        g_r_row_part[i] = (ARect){ x + 8, ry, lw - 16, 30 };
        if (sel) agfx_fill_rrect(x + 8, ry, lw - 16, 30, 7, g_th->sel_bg);
        agfx_fill_rrect(x + 14, ry + 8, 8, 14, 3, part_color(pe->kind));
        char line[64]; usize lp = 0;
        a_append(line, &lp, sizeof(line), "p"); lp += a_fmt_u64(line + lp, sizeof(line) - lp, pe->part_idx);
        a_append(line, &lp, sizeof(line), "  "); a_append(line, &lp, sizeof(line), pe->fs_hint);
        a_append(line, &lp, sizeof(line), "  "); lp += a_fmt_u64(line + lp, sizeof(line) - lp, pe->size_mb);
        a_append(line, &lp, sizeof(line), " MiB");
        agfx_draw_text_trunc(&g_font_ui12, x + 28, ry + 8, lw - 110, line,
                             sel ? g_th->accent_text : g_th->text_primary);
        const char *tag = pe->is_protected ? "LOCKED" : "OLIVE";
        i32 tw = agfx_text_w(&g_font_ui12, tag) + 12;
        agfx_fill_rrect(x + lw - tw - 14, ry + 6, tw, 18, 5,
                        pe->is_protected ? g_th->card_bg_alt : g_th->accent_soft);
        agfx_draw_text_center(&g_font_ui12, (ARect){ x + lw - tw - 14, ry + 6, tw, 18 }, tag,
                              pe->is_protected ? g_th->text_muted : g_th->accent);
        ry += 34;
    }
    for (u32 i = 0; i < g_lay.gap_count && ry + 32 < list_y + list_h; i++) {
        const OliveFreeGap *g = &g_lay.gaps[i];
        bool sel = (g_sel_is_gap && g_sel_idx == (i32)i);
        g_r_row_gap[i] = (ARect){ x + 8, ry, lw - 16, 30 };
        if (sel) agfx_fill_rrect(x + 8, ry, lw - 16, 30, 7, g_th->sel_bg);
        char line[64]; usize lp = 0;
        a_append(line, &lp, sizeof(line), "Free Space  ");
        lp += a_fmt_u64(line + lp, sizeof(line) - lp, g->size_mb);
        a_append(line, &lp, sizeof(line), " MiB unallocated");
        agfx_draw_text_trunc(&g_font_ui12, x + 16, ry + 8, lw - 30, line,
                             sel ? g_th->accent_text : g_th->accent);
        ry += 34;
    }

    /* Right Inspector Card */
    aui_card(rx, list_y, rw, list_h);
    i32 ix = rx + 14, iw = rw - 28, iy = list_y + 14;
    if (g_lay.read_only) {
        agfx_draw_text(&g_font_ui14, ix, iy, "Read-Only Disk", g_th->warn);
        agfx_draw_text(&g_font_ui12, ix, iy + 28, "This drive is write-protected.", g_th->text_secondary);
        agfx_draw_text(&g_font_ui12, ix, iy + 48, "Select a writable disk tab above.", g_th->text_secondary);
    } else if (g_lay.is_blank) {
        agfx_draw_text(&g_font_ui14, ix, iy, "Blank Disk Detected", g_th->accent);
        agfx_draw_text(&g_font_ui12, ix, iy + 28, "No MBR, GPT, or filesystem found.", g_th->text_secondary);
        agfx_draw_text(&g_font_ui12, ix, iy + 48, "Creates GPT with 64 MiB ESP +", g_th->text_secondary);
        agfx_draw_text(&g_font_ui12, ix, iy + 66, "Olive OS Data (FAT32).", g_th->text_secondary);
        g_r_act1 = (ARect){ ix, iy + 104, iw, 34 };
        aui_button(g_r_act1, "Initialize Blank GPT Disk", true, false);
    } else if (g_sel_is_gap && g_sel_idx < (i32)g_lay.gap_count) {
        const OliveFreeGap *g = &g_lay.gaps[g_sel_idx];
        agfx_draw_text(&g_font_ui14, ix, iy, "Create Olive Data Partition", g_th->text_primary);
        char gl[48]; usize gp = 0;
        a_append(gl, &gp, sizeof(gl), "Available: ");
        gp += a_fmt_u64(gl + gp, sizeof(gl) - gp, g->size_mb);
        a_append(gl, &gp, sizeof(gl), " MiB");
        agfx_draw_text(&g_font_ui12, ix, iy + 24, gl, g_th->text_secondary);

        static const u64 k_sz[6] = { 128, 256, 512, 1024, 2048, 0 };
        static const char *k_sn[6] = { "128M", "256M", "512M", "1G", "2G", "Max" };
        i32 bw2 = (iw - 10) / 3;
        for (i32 s = 0; s < 6; s++) {
            i32 sx = ix + (s % 3) * (bw2 + 5);
            i32 sy = iy + 52 + (s / 3) * 32;
            g_r_sz[s] = (ARect){ sx, sy, bw2, 26 };
            bool act = (g_new_size_mb == k_sz[s]);
            agfx_fill_rrect(sx, sy, bw2, 26, 6, act ? g_th->sel_bg : g_th->card_bg_alt);
            agfx_stroke_rrect(sx, sy, bw2, 26, 6, act ? g_th->accent : g_th->border_subtle);
            agfx_draw_text_center(&g_font_ui12, g_r_sz[s], k_sn[s], act ? g_th->accent_text : g_th->text_primary);
        }
        g_r_act1 = (ARect){ ix, iy + 128, iw, 34 };
        aui_button(g_r_act1, "Create FAT32 Partition", true, false);
        if (g_lay.sector_size == 4096U) {
            agfx_draw_text(&g_font_ui12, ix, iy + 174, "4Kn UFS: >= 320 MiB recommended", g_th->text_muted);
        }
    } else if (!g_sel_is_gap && g_sel_idx < (i32)g_lay.part_count) {
        const OlivePartEntry *pe = &g_lay.parts[g_sel_idx];
        agfx_draw_text(&g_font_ui14, ix, iy, part_kind_label(pe->kind), g_th->text_primary);
        char pl[64]; usize pp = 0;
        a_append(pl, &pp, sizeof(pl), "Partition p"); pp += a_fmt_u64(pl + pp, sizeof(pl) - pp, pe->part_idx);
        a_append(pl, &pp, sizeof(pl), "  |  "); pp += a_fmt_u64(pl + pp, sizeof(pl) - pp, pe->size_mb);
        a_append(pl, &pp, sizeof(pl), " MiB");
        agfx_draw_text(&g_font_ui12, ix, iy + 24, pl, g_th->text_secondary);
        if (pe->is_protected) {
            agfx_fill_rrect(ix, iy + 54, iw, 68, 8, g_th->accent_soft);
            agfx_draw_text(&g_font_ui12, ix + 10, iy + 66, "Kernel-Protected Partition", g_th->accent);
            agfx_draw_text(&g_font_ui12, ix + 10, iy + 86, "Cannot be formatted or deleted.", g_th->text_secondary);
            agfx_draw_text(&g_font_ui12, ix + 10, iy + 104, "Safe alongside Linux!", g_th->text_secondary);
        } else {
            g_r_act1 = (ARect){ ix, iy + 56, iw, 32 };
            aui_button(g_r_act1, "Use This Partition", true, false);
            g_r_act2 = (ARect){ ix, iy + 96, iw, 30 };
            aui_button(g_r_act2, "Re-Format FAT32", false, false);
            g_r_act3 = (ARect){ ix, iy + 134, iw, 30 };
            aui_button(g_r_act3, g_confirm_del ? "Click Again to Delete" : "Delete Olive Partition", false, false);
        }
        if (g_lay.has_linux && g_lay.gap_count == 0) {
            agfx_draw_text(&g_font_ui12, ix, list_y + list_h - 46, "No free gap: ESP Coexist works", g_th->info);
            agfx_draw_text(&g_font_ui12, ix, list_y + list_h - 28, "with zero repartitioning!", g_th->text_muted);
        }
    }

    bool can_continue = (!g_lay.read_only && g_lay.has_esp && g_target_esp_vol != 0xFFFFFFFFU);
    draw_footer(w, h, true, true, "Dual-Boot ->", can_continue);
}

static void draw_step_dualboot(i32 w, i32 h) {
    g_r_quick_act = (ARect){ 0, 0, 0, 0 };
    g_r_act_choice[0] = g_r_act_choice[1] = (ARect){ 0, 0, 0, 0 };
    i32 x = 22, cw = w - 44;
    aui_card(x, 58, cw, 74);
    char el[96]; usize ep = 0;
    a_append(el, &ep, sizeof(el), "Target ESP: ");
    a_append(el, &ep, sizeof(el), g_si.disks[g_sel_disk].name);
    a_append(el, &ep, sizeof(el), " p");
    ep += a_fmt_u64(el + ep, sizeof(el) - ep, g_lay.esp_part_idx);
    a_append(el, &ep, sizeof(el), "  |  Existing bootloaders: ");
    a_append(el, &ep, sizeof(el), g_lay.esp_bootloaders[0] ? g_lay.esp_bootloaders : "(empty)");
    agfx_draw_text(&g_font_ui14, x + 16, 72, el, g_th->text_primary);
    agfx_draw_text(&g_font_ui12, x + 16, 100,
                   g_lay.esp_bootx64_is_non_olive
                       ? "Non-Olive /EFI/BOOT/BOOTX64.EFI detected — fallback overwrite is LOCKED OFF for Linux safety."
                       : "Existing ESP boot entries stay untouched. Olive installs cleanly into /EFI/OLIVE/.",
                   g_lay.esp_bootx64_is_non_olive ? g_th->warn : g_th->ok);

    /* Mode cards */
    i32 gap = 12, mw = (cw - gap * 2) / 3, my = 144;
    static const char *mt[3] = { "Dual-Boot + Data", "ESP Coexist Only", "Dedicated Blank Disk" };
    static const char *md[3] = { "ESP /EFI/OLIVE/ + Olive FAT32", "Zero repartition; /EFI/OLIVE/", "Only for empty new disks" };
    bool men[3] = {
        (g_target_esp_vol != 0xFFFFFFFFU && g_target_data_vol != 0xFFFFFFFFU),
        (g_target_esp_vol != 0xFFFFFFFFU),
        (g_lay.is_blank != 0)
    };
    for (i32 i = 0; i < 3; i++) {
        i32 mx = x + i * (mw + gap);
        g_r_mode[i] = (ARect){ mx, my, mw, 72 };
        bool act = (g_mode == i);
        agfx_fill_rrect(mx, my, mw, 72, 10, act ? g_th->sel_bg : g_th->card_bg);
        agfx_stroke_rrect_thick(mx, my, mw, 72, 10, act ? 2 : 1, act ? g_th->accent : g_th->border_subtle);
        agfx_draw_text(&g_font_ui14, mx + 14, my + 16, mt[i], men[i] ? (act ? g_th->accent_text : g_th->text_primary) : g_th->text_muted);
        agfx_draw_text(&g_font_ui12, mx + 14, my + 42, md[i], g_th->text_secondary);
    }

    i32 opt_y = 228;
    if (g_probe.state != OLIVE_INST_NONE) {
        u32 strip_col = (g_probe.state == OLIVE_INST_CORRUPT) ? g_th->warn : g_th->ok;
        agfx_fill_rrect(x, 228, cw, 50, 10, g_th->card_bg);
        agfx_stroke_rrect(x, 228, cw, 50, 10, strip_col);
        if (g_probe.state == OLIVE_INST_CORRUPT) {
            agfx_draw_text(&g_font_ui12, x + 14, 237,
                           "Repair Active (all modes): corrupted/missing Olive files will be unlinked and rewritten.",
                           g_th->warn);
            agfx_draw_text_trunc(&g_font_ui12, x + 14, 255, cw - 28, g_probe.summary, g_th->text_secondary);
        } else if (g_probe.state == OLIVE_INST_UPGRADE) {
            agfx_draw_text_trunc(&g_font_ui12, x + 14, 245, cw - 360, g_probe.summary, g_th->ok);
            g_r_act_choice[0] = (ARect){ x + cw - 344, 238, 162, 30 };
            g_r_act_choice[1] = (ARect){ x + cw - 174, 238, 160, 30 };
            aui_button(g_r_act_choice[0], "Upgrade Older Image", g_action == OLIVE_ACT_UPGRADE, false);
            aui_button(g_r_act_choice[1], "Repair / Reinstall", g_action == OLIVE_ACT_REPAIR, false);
        } else {
            agfx_draw_text(&g_font_ui12, x + 14, 237,
                           "Current build already installed - proceeding will verify & repair /EFI/OLIVE/.",
                           g_th->ok);
            agfx_draw_text_trunc(&g_font_ui12, x + 14, 255, cw - 28, g_probe.summary, g_th->text_secondary);
        }
        opt_y = 288;
    }

    /* Bootloader toggles */
    i32 opt_h = h - opt_y - 66;
    if (opt_h < 168) opt_h = 168;
    aui_card(x, opt_y, cw, opt_h);
    agfx_draw_text(&g_font_ui14, x + 16, opt_y + 12, "Bootloader & Entry Options", g_th->text_primary);

    struct { const char *lbl; bool on; bool locked; ARect *rect; } opts[4] = {
        { "[x]  Install Olive OS binaries into /EFI/OLIVE/ (always required)", true, true, NULL },
        { "Add systemd-boot entry (/loader/entries/olive-os.conf)", g_opt_systemd != 0, false, &g_r_chk_sd },
        { "Write GRUB 40_custom & efibootmgr guide (/EFI/OLIVE/GRUB_40.TXT)", g_opt_grub_guide != 0, false, &g_r_chk_grub },
        { g_lay.esp_bootx64_is_non_olive
              ? "Write /EFI/BOOT/BOOTX64.EFI fallback (LOCKED — Linux owns it)"
              : "Write /EFI/BOOT/BOOTX64.EFI fallback (only if empty/Olive)",
          g_opt_fallback != 0, g_lay.esp_bootx64_is_non_olive != 0, &g_r_chk_fb },
    };
    for (i32 i = 0; i < 4; i++) {
        i32 oy = opt_y + 42 + i * 32;
        if (opts[i].rect) {
            *opts[i].rect = (ARect){ x + 16, oy, cw - 32, 26 };
            agfx_fill_rrect(x + 16, oy + 4, 18, 18, 4, opts[i].on ? g_th->accent : g_th->card_bg_alt);
            agfx_stroke_rrect(x + 16, oy + 4, 18, 18, 4, opts[i].locked ? g_th->text_muted : g_th->accent);
            if (opts[i].on) agfx_draw_text_center(&g_font_ui12, (ARect){ x + 16, oy + 4, 18, 18 }, "x", g_th->accent_text);
            agfx_draw_text(&g_font_ui12, x + 44, oy + 6, opts[i].lbl, opts[i].locked ? g_th->text_muted : g_th->text_primary);
        } else {
            agfx_draw_text(&g_font_ui12, x + 16, oy + 6, opts[i].lbl, g_th->ok);
        }
    }

    draw_footer(w, h, true, true, "Review Plan ->", g_target_esp_vol != 0xFFFFFFFFU);
}

static void draw_step_confirm(i32 w, i32 h) {
    g_r_quick_act = (ARect){ 0, 0, 0, 0 };
    g_r_act_choice[0] = g_r_act_choice[1] = (ARect){ 0, 0, 0, 0 };
    i32 x = 22, cw = w - 44, gap = 14, colw = (cw - gap) / 2;
    aui_card(x, 62, colw, 250);
    const char *whead = (g_action == OLIVE_ACT_REPAIR)
        ? "Will Be Repaired"
        : ((g_action == OLIVE_ACT_UPGRADE) ? "Will Be Upgraded" : "Will Be Written");
    agfx_draw_text(&g_font_ui14, x + 16, 78, whead, g_th->accent);
    i32 wy = 108;
    if (g_action == OLIVE_ACT_REPAIR) {
        agfx_draw_text(&g_font_ui12, x + 16, wy, "- Clean stale/corrupt /EFI/OLIVE/ files", g_th->text_primary); wy += 22;
        agfx_draw_text(&g_font_ui12, x + 16, wy, "- Rewrite & verify all 11 boot files", g_th->text_primary); wy += 22;
    } else if (g_action == OLIVE_ACT_UPGRADE) {
        char chg[64]; usize cp = 0;
        a_append(chg, &cp, sizeof(chg), "- Upgrade ");
        a_append(chg, &cp, sizeof(chg), g_probe.installed_commit[0] ? g_probe.installed_commit : "old");
        a_append(chg, &cp, sizeof(chg), " -> ");
        a_append(chg, &cp, sizeof(chg), g_probe.running_commit[0] ? g_probe.running_commit : "current");
        agfx_draw_text_trunc(&g_font_ui12, x + 16, wy, colw - 28, chg, g_th->ok); wy += 22;
        agfx_draw_text(&g_font_ui12, x + 16, wy, "- Update & verify all 11 /EFI/OLIVE/ files", g_th->text_primary); wy += 22;
    } else {
        agfx_draw_text(&g_font_ui12, x + 16, wy, "- /EFI/OLIVE/ (11 boot files, verified)", g_th->text_primary); wy += 22;
    }
    if (g_opt_systemd) {
        agfx_draw_text(&g_font_ui12, x + 16, wy,
                       g_action == OLIVE_ACT_REPAIR ? "- Repair /loader/entries/olive-os.conf" : "- /loader/entries/olive-os.conf",
                       g_th->text_primary);
        wy += 22;
    }
    if (g_opt_grub_guide) { agfx_draw_text(&g_font_ui12, x + 16, wy, "- /EFI/OLIVE/GRUB_40.TXT", g_th->text_primary); wy += 22; }
    if (g_opt_fallback && !g_lay.esp_bootx64_is_non_olive) {
        agfx_draw_text(&g_font_ui12, x + 16, wy, "- /EFI/BOOT/BOOTX64.EFI", g_th->text_primary); wy += 22;
    }
    if (g_mode == INST_MODE_DUAL_FULL && g_target_data_vol != 0xFFFFFFFFU) {
        const char *dline = (g_action == OLIVE_ACT_REPAIR)
            ? "- Restore /OLIVEOS.TAG (keep user files)"
            : ((g_action == OLIVE_ACT_UPGRADE) ? "- Keep Olive Data user files intact" : "- Olive Data /WELCOME.TXT marker");
        agfx_draw_text(&g_font_ui12, x + 16, wy, dline, g_th->text_primary);
    }

    aui_card(x + colw + gap, 62, colw, 250);
    agfx_draw_text(&g_font_ui14, x + colw + gap + 16, 78, "Untouched & Protected", g_th->ok);
    i32 py = 108;
    for (u32 i = 0; i < g_lay.part_count && py < 270; i++) {
        const OlivePartEntry *pe = &g_lay.parts[i];
        if (!pe->is_protected) continue;
        char pl[64]; usize pp = 0;
        a_append(pl, &pp, sizeof(pl), "- p"); pp += a_fmt_u64(pl + pp, sizeof(pl) - pp, pe->part_idx);
        a_append(pl, &pp, sizeof(pl), " "); a_append(pl, &pp, sizeof(pl), pe->fs_hint);
        a_append(pl, &pp, sizeof(pl), " ("); pp += a_fmt_u64(pl + pp, sizeof(pl) - pp, pe->size_mb);
        a_append(pl, &pp, sizeof(pl), " MiB)");
        agfx_draw_text(&g_font_ui12, x + colw + gap + 16, py, pl, g_th->text_secondary);
        py += 22;
    }
    if (g_lay.esp_bootx64_is_non_olive) {
        agfx_draw_text(&g_font_ui12, x + colw + gap + 16, py, "- Existing /EFI/BOOT/BOOTX64.EFI", g_th->text_secondary);
        py += 22;
    }
    if (g_target_data_vol != 0xFFFFFFFFU && g_action != OLIVE_ACT_INSTALL && py < 292) {
        agfx_draw_text(&g_font_ui12, x + colw + gap + 16, py, "- Your files in Olive Data partition", g_th->ok);
    }

    /* Confirmation gate */
    aui_card(x, 330, cw, 134);
    g_r_safety_chk = (ARect){ x + 16, 348, cw - 32, 26 };
    agfx_fill_rrect(x + 16, 352, 18, 18, 4, g_safety_checked ? g_th->accent : g_th->card_bg_alt);
    agfx_stroke_rrect(x + 16, 352, 18, 18, 4, g_th->accent);
    if (g_safety_checked) agfx_draw_text_center(&g_font_ui12, (ARect){ x + 16, 352, 18, 18 }, "x", g_th->accent_text);
    agfx_draw_text(&g_font_ui12, x + 44, 354,
                   "I verified my Linux partitions above are protected and will remain untouched.", g_th->text_primary);

    char prompt[64]; usize prp = 0;
    a_append(prompt, &prp, sizeof(prompt), "Type ");
    a_append(prompt, &prp, sizeof(prompt), confirm_keyword());
    if (g_action != OLIVE_ACT_INSTALL) a_append(prompt, &prp, sizeof(prompt), " (or INSTALL)");
    a_append(prompt, &prp, sizeof(prompt), " below to confirm:");
    agfx_draw_text(&g_font_ui12, x + 16, 392, prompt, g_th->text_secondary);
    g_r_typebox = (ARect){ x + 16, 414, 220, 32 };
    agfx_fill_rrect(g_r_typebox.x, g_r_typebox.y, g_r_typebox.w, g_r_typebox.h, 7, g_th->card_bg_alt);
    agfx_stroke_rrect(g_r_typebox.x, g_r_typebox.y, g_r_typebox.w, g_r_typebox.h, 7,
                      confirm_word_ok() ? g_th->ok : g_th->accent);
    agfx_draw_text(&g_font_mono13, g_r_typebox.x + 10, g_r_typebox.y + 8,
                   g_confirm_len ? g_confirm_text : "", g_th->text_primary);

    const char *blbl = (g_action == OLIVE_ACT_REPAIR)
        ? "Repair Olive OS"
        : ((g_action == OLIVE_ACT_UPGRADE) ? "Upgrade Olive OS" : "Install Olive OS");
    draw_footer(w, h, true, true, blbl, confirm_is_ready());
}

static void draw_step_install(i32 w, i32 h) {
    i32 x = 22, cw = w - 44;
    g_r_done_files = g_r_done_reboot = (ARect){ 0, 0, 0, 0 };

    aui_card(x, 62, cw, 74);
    const char *hdr = NULL;
    if (g_install_done) {
        if (g_install_ok) {
            hdr = (g_action == OLIVE_ACT_REPAIR)
                ? "Olive OS Repaired & Verified!"
                : ((g_action == OLIVE_ACT_UPGRADE) ? "Olive OS Upgraded & Verified!" : "Olive OS Installed & Verified!");
        } else {
            hdr = (g_action == OLIVE_ACT_REPAIR)
                ? "Repair Stopped With Error"
                : ((g_action == OLIVE_ACT_UPGRADE) ? "Upgrade Stopped With Error" : "Installation Stopped With Error");
        }
    } else {
        hdr = (g_action == OLIVE_ACT_REPAIR)
            ? "Repairing Olive OS (Byte-for-Byte Verified)..."
            : ((g_action == OLIVE_ACT_UPGRADE)
                ? "Upgrading Olive OS (Byte-for-Byte Verified)..."
                : "Installing Olive OS (Byte-for-Byte Verified)...");
    }
    agfx_draw_text(&g_font_ui17, x + 16, 76, hdr,
                   g_install_done ? (g_install_ok ? g_th->ok : g_th->danger) : g_th->text_primary);
    i32 pbw = cw - 32;
    agfx_fill_rrect(x + 16, 110, pbw, 10, 5, g_th->card_bg_alt);
    i32 fw = (pbw * (i32)g_install_phase) / (i32)(g_install_total ? g_install_total : 1);
    if (fw > pbw) fw = pbw;
    if (fw > 4) agfx_fill_rrect(x + 16, 110, fw, 10, 5, g_install_ok || !g_install_done ? g_th->accent : g_th->danger);

    i32 log_h = h - 294;
    aui_card(x, 150, cw, log_h);
    i32 max_vis = (log_h - 20) / 16;
    if (max_vis < 1) max_vis = 1;
    i32 start_i = (g_log_cnt > max_vis) ? (g_log_cnt - max_vis) : 0;
    i32 ly = 162;
    for (i32 i = start_i; i < g_log_cnt && ly + 16 < 150 + log_h; i++) {
        u32 c = (g_log_ok[i] == 1) ? g_th->ok : ((g_log_ok[i] == 2) ? g_th->danger : g_th->text_secondary);
        agfx_draw_text_trunc(&g_font_mono13, x + 14, ly, cw - 28, g_log[i], c);
        ly += 16;
    }

    if (g_install_done && g_install_ok) {
        aui_card(x, h - 134, cw, 70);
        agfx_draw_text(&g_font_ui12, x + 14, h - 122,
                       g_opt_systemd
                           ? "Next: Reboot and choose 'Olive OS' in your systemd-boot menu!"
                           : "Next: See /EFI/OLIVE/GRUB_40.TXT for efibootmgr / GRUB 40_custom entry.",
                       g_th->text_primary);
        g_r_done_files = (ARect){ x + 14, h - 98, 136, 26 };
        g_r_done_reboot = (ARect){ x + 162, h - 98, 126, 26 };
        aui_button(g_r_done_files, "Open in Files", false, false);
        aui_button(g_r_done_reboot, "Reboot Now", true, false);
    }

    draw_footer(w, h, g_install_done && !g_install_ok, false, "", false);
}

static void inst_draw(i32 w, i32 h) {
    agfx_fill_rect(0, 0, w, h, g_th->card_bg_alt);
    draw_stepper(w);
    switch (g_step) {
    case INST_STEP_WELCOME:    draw_step_welcome(w, h);    break;
    case INST_STEP_PARTITIONS: draw_step_partitions(w, h); break;
    case INST_STEP_DUALBOOT:   draw_step_dualboot(w, h);   break;
    case INST_STEP_CONFIRM:    draw_step_confirm(w, h);    break;
    case INST_STEP_INSTALL:    draw_step_install(w, h);    break;
    default: break;
    }
}

static void inst_step_tick(u64 now_ns) {
    (void)now_ns;
    if (!g_installing || g_install_done) return;

    u32 ph = g_install_phase;
    if (ph == 0) {
        (void)rpc_stor_mkdir(g_target_esp_vol, "/EFI");
        (void)rpc_stor_mkdir(g_target_esp_vol, "/EFI/OLIVE");
        if (g_action == OLIVE_ACT_REPAIR || g_probe.state == OLIVE_INST_CORRUPT) {
            log_push("[INFO] Repair mode: removing stale/corrupt /EFI/OLIVE/ files...", 0);
            for (u32 i = 0; i < INSTALL_MOD_CNT; i++) {
                (void)rpc_stor_unlink(g_target_esp_vol, k_install_mods[i].dst_path);
            }
            (void)rpc_stor_unlink(g_target_esp_vol, "/EFI/OLIVE/GRUB_40.TXT");
            if (g_opt_systemd || g_probe.systemd_corrupt) {
                (void)rpc_stor_unlink(g_target_esp_vol, "/loader/entries/olive-os.conf");
            }
            if (g_opt_fallback && !g_lay.esp_bootx64_is_non_olive) {
                (void)rpc_stor_unlink(g_target_esp_vol, "/EFI/BOOT/BOOTX64.EFI");
            }
            log_push("[OK]   Cleaned stale Olive boot files for repair", 1);
        } else if (g_action == OLIVE_ACT_UPGRADE) {
            char uline[80]; usize up = 0;
            a_append(uline, &up, sizeof(uline), "[INFO] Upgrading Olive OS (");
            a_append(uline, &up, sizeof(uline), g_probe.installed_commit[0] ? g_probe.installed_commit : "old");
            a_append(uline, &up, sizeof(uline), " -> ");
            a_append(uline, &up, sizeof(uline), g_probe.running_commit[0] ? g_probe.running_commit : "current");
            a_append(uline, &up, sizeof(uline), ") in /EFI/OLIVE/");
            log_push(uline, 0);
        } else {
            log_push("[OK]   Prepared /EFI/OLIVE/ on ESP", 1);
        }
    } else if (ph >= 1 && ph <= INSTALL_MOD_CNT) {
        app_flush_frame();
        const InstallModEntry *me = &k_install_mods[ph - 1];
        u32 bytes = 0;
        char err[40]; err[0] = 0;
        i64 rc = rpc_stor_install_mod(g_target_esp_vol, me->mod_idx, me->dst_path, &bytes, err, sizeof(err));
        char line[80]; usize lp = 0;
        if (rc == OLIVE_OK) {
            a_append(line, &lp, sizeof(line), "[OK]   ");
            a_append(line, &lp, sizeof(line), me->dst_path);
            a_append(line, &lp, sizeof(line), " (");
            if (bytes < 1024U) {
                lp += a_fmt_u64(line + lp, sizeof(line) - lp, bytes);
                a_append(line, &lp, sizeof(line), " B verified)");
            } else {
                lp += a_fmt_u64(line + lp, sizeof(line) - lp, bytes / 1024U);
                a_append(line, &lp, sizeof(line), " KiB verified)");
            }
            log_push(line, 1);
        } else if (rc == OLIVE_ERR_NOTFOUND &&
                   (me->mod_idx == OLIVE_MOD_RTW_FW ||
                    me->mod_idx == OLIVE_MOD_WALLPAPERS ||
                    me->mod_idx == OLIVE_MOD_BUILDID)) {
            a_append(line, &lp, sizeof(line), "[SKIP] ");
            a_append(line, &lp, sizeof(line), me->label);
            a_append(line, &lp, sizeof(line), " not present");
            log_push(line, 3);
        } else {
            a_append(line, &lp, sizeof(line), "[FAIL] ");
            a_append(line, &lp, sizeof(line), me->dst_path);
            a_append(line, &lp, sizeof(line), ": ");
            a_append(line, &lp, sizeof(line), err[0] ? err : "error");
            log_push(line, 2);
            g_installing = false;
            g_install_done = true;
            g_install_ok = false;
            app_set_tick(0);
            return;
        }
    } else if (ph == INSTALL_MOD_CNT + 1) {
        if (g_opt_systemd) {
            (void)rpc_stor_mkdir(g_target_esp_vol, "/loader");
            (void)rpc_stor_mkdir(g_target_esp_vol, "/loader/entries");
            const char *sd = "title   Olive OS\nefi     /EFI/OLIVE/BOOTX64.EFI\n";
            if (rpc_stor_write(g_target_esp_vol, "/loader/entries/olive-os.conf", 0,
                               sd, (u32)u_strlen(sd), OLIVE_WRITE_CREATE | OLIVE_WRITE_TRUNC) >= 0) {
                log_push("[OK]   Wrote /loader/entries/olive-os.conf", 1);
            } else {
                log_push("[SKIP] Could not write systemd-boot entry", 3);
            }
        } else {
            log_push("[SKIP] systemd-boot entry not requested", 3);
        }
    } else if (ph == INSTALL_MOD_CNT + 2) {
        if (g_opt_grub_guide) {
            const char *guide =
                "# Add to /etc/grub.d/40_custom on Linux, then run sudo update-grub:\n"
                "menuentry \"Olive OS\" {\n"
                "    insmod part_gpt\n"
                "    insmod fat\n"
                "    search --no-floppy --file --set=root /EFI/OLIVE/BOOTX64.EFI\n"
                "    chainloader /EFI/OLIVE/BOOTX64.EFI\n"
                "}\n"
                "# Or register directly in UEFI NVRAM from Linux:\n"
                "# sudo efibootmgr -c -d /dev/sda -p 1 -L \"Olive OS\" -l \"\\EFI\\OLIVE\\BOOTX64.EFI\"\n";
            (void)rpc_stor_write(g_target_esp_vol, "/EFI/OLIVE/GRUB_40.TXT", 0,
                                 guide, (u32)u_strlen(guide), OLIVE_WRITE_CREATE | OLIVE_WRITE_TRUNC);
            log_push("[OK]   Wrote /EFI/OLIVE/GRUB_40.TXT", 1);
        } else {
            log_push("[SKIP] GRUB guide skipped", 3);
        }
    } else if (ph == INSTALL_MOD_CNT + 3) {
        if (g_opt_fallback && !g_lay.esp_bootx64_is_non_olive) {
            (void)rpc_stor_mkdir(g_target_esp_vol, "/EFI/BOOT");
            u32 b = 0; char err[40];
            i64 rc = rpc_stor_install_mod(g_target_esp_vol, OLIVE_MOD_BOOTX64,
                                          "/EFI/BOOT/BOOTX64.EFI", &b, err, sizeof(err));
            log_push(rc == OLIVE_OK ? "[OK]   Wrote /EFI/BOOT/BOOTX64.EFI" : "[SKIP] Kept existing BOOTX64.EFI",
                     rc == OLIVE_OK ? 1 : 3);
        } else {
            log_push("[OK]   Protected existing /EFI/BOOT/BOOTX64.EFI", 1);
        }
    } else if (ph == INSTALL_MOD_CNT + 4) {
        if (g_mode == INST_MODE_DUAL_FULL && g_target_data_vol != 0xFFFFFFFFU) {
            u32 tsz = 0;
            if (!inst_stat_exists(g_target_data_vol, "/OLIVEOS.TAG", &tsz) || tsz == 0) {
                const char *tag = "OLIVE_OS_DATA_PARTITION\n";
                (void)rpc_stor_write(g_target_data_vol, "/OLIVEOS.TAG", 0,
                                     tag, (u32)u_strlen(tag), OLIVE_WRITE_CREATE | OLIVE_WRITE_TRUNC);
                log_push("[OK]   Restored /OLIVEOS.TAG on Olive Data", 1);
            }
            u32 wsz = 0;
            if (!inst_stat_exists(g_target_data_vol, "/WELCOME.TXT", &wsz)) {
                const char *welcome = "Welcome to persistent Olive OS storage!\nFiles in /mnt/olive survive reboots.\n";
                (void)rpc_stor_write(g_target_data_vol, "/WELCOME.TXT", 0,
                                     welcome, (u32)u_strlen(welcome), OLIVE_WRITE_CREATE | OLIVE_WRITE_TRUNC);
            }
        }
        app_flush_frame();
        i64 sy = rpc_stor_sync(0xFFFFFFFFU, g_sel_disk);
        bool ok_final = (sy == OLIVE_OK);
        if (sy == OLIVE_OK) {
            olive_probe_existing_install(APP_CAP_SYSINFO, g_target_esp_vol, g_target_data_vol, &g_probe);
            if (g_probe.state == OLIVE_INST_CURRENT) {
                if (g_action == OLIVE_ACT_REPAIR) {
                    log_push("[OK]   Repaired & verified (Linux & data untouched!)", 1);
                } else if (g_action == OLIVE_ACT_UPGRADE) {
                    log_push("[OK]   Upgraded & verified (Linux & data untouched!)", 1);
                } else {
                    log_push("[OK]   Flushed disk cache (Linux partitions untouched!)", 1);
                }
            } else {
                log_push("[OK]   Flushed disk cache (Linux partitions untouched!)", 1);
                if (g_probe.summary[0]) log_push(g_probe.summary, 0);
            }
        } else {
            char sline[80]; usize sp = 0;
            a_append(sline, &sp, sizeof(sline), "[FAIL] sync failed (rc=");
            sp += a_fmt_i64(sline + sp, sizeof(sline) - sp, sy);
            a_append(sline, &sp, sizeof(sline), ")");
            log_push(sline, 2);
            u_print("[INSTALLER] ");
            u_print(sline);
            u_print("\n");
        }
        g_installing = false;
        g_install_done = true;
        g_install_ok = ok_final;
        app_set_tick(0);
    }

    g_install_phase++;
    app_request_redraw();
}

static void start_install_now(void) {
    g_step = INST_STEP_INSTALL;
    g_installing = true;
    g_install_done = false;
    g_install_ok = false;
    g_install_phase = 0;
    g_log_cnt = 0;
    app_set_tick(60);
}

static void inst_key(u32 key, u32 mods) {
    (void)mods;
    if (g_step == INST_STEP_WELCOME && (key == '\n' || key == '\r')) {
        if (g_si.disk_count > 0 && g_shm->has_sysinfo) g_step = INST_STEP_PARTITIONS;
        return;
    }
    if (g_step != INST_STEP_CONFIRM) return;
    if (key == '\n' || key == '\r') {
        if (confirm_is_ready()) start_install_now();
        return;
    }
    if (key == '\b' || key == 127) {
        if (g_confirm_len > 0) g_confirm_text[--g_confirm_len] = 0;
    } else if (key >= 'a' && key <= 'z' && g_confirm_len + 1 < sizeof(g_confirm_text)) {
        g_confirm_text[g_confirm_len++] = (char)(key - 32);
        g_confirm_text[g_confirm_len] = 0;
    } else if (key >= 'A' && key <= 'Z' && g_confirm_len + 1 < sizeof(g_confirm_text)) {
        g_confirm_text[g_confirm_len++] = (char)key;
        g_confirm_text[g_confirm_len] = 0;
    }
}

static void inst_mouse(i32 x, i32 y, i32 dx, i32 dy, u32 buttons, u32 evt_type, u32 btn_code, bool pressed) {
    (void)dx; (void)dy; (void)buttons; (void)btn_code;
    if (evt_type != OLIVE_EVT_MOUSE_BTN || !pressed) return;

    if (g_r_back.w > 0 && apt_in(x, y, g_r_back)) {
        if (g_step > INST_STEP_WELCOME) g_step--;
        g_install_done = false;
        return;
    }
    if (g_step == INST_STEP_WELCOME && g_r_quick_act.w > 0 && apt_in(x, y, g_r_quick_act)) {
        if (!g_lay.read_only && g_target_esp_vol != 0xFFFFFFFFU) {
            if (g_probe.state == OLIVE_INST_UPGRADE) g_action = OLIVE_ACT_UPGRADE;
            else g_action = OLIVE_ACT_REPAIR;
            g_safety_checked = false;
            g_confirm_text[0] = 0;
            g_confirm_len = 0;
            g_step = INST_STEP_CONFIRM;
        }
        return;
    }
    if (g_r_next.w > 0 && apt_in(x, y, g_r_next)) {
        if (g_step == INST_STEP_WELCOME && g_si.disk_count > 0) g_step = INST_STEP_PARTITIONS;
        else if (g_step == INST_STEP_PARTITIONS && !g_lay.read_only && g_target_esp_vol != 0xFFFFFFFFU) g_step = INST_STEP_DUALBOOT;
        else if (g_step == INST_STEP_DUALBOOT && g_target_esp_vol != 0xFFFFFFFFU) {
            sync_action_for_probe();
            g_safety_checked = false;
            g_confirm_text[0] = 0;
            g_confirm_len = 0;
            g_step = INST_STEP_CONFIRM;
        } else if (g_step == INST_STEP_CONFIRM && confirm_is_ready()) {
            start_install_now();
        }
        return;
    }

    if (g_step == INST_STEP_PARTITIONS) {
        if (apt_in(x, y, g_r_refresh)) { refresh_storage(); return; }
        for (u32 i = 0; i < g_si.disk_count && i < 5; i++) {
            if (g_r_disk[i].w > 0 && apt_in(x, y, g_r_disk[i])) {
                g_sel_disk = i; g_sel_is_gap = false; g_sel_idx = 0;
                refresh_storage(); return;
            }
        }
        for (u32 i = 0; i < g_lay.part_count; i++) {
            if ((g_r_seg_part[i].w > 0 && apt_in(x, y, g_r_seg_part[i])) ||
                (g_r_row_part[i].w > 0 && apt_in(x, y, g_r_row_part[i]))) {
                g_sel_is_gap = false; g_sel_idx = (i32)i; g_confirm_del = false; return;
            }
        }
        for (u32 i = 0; i < g_lay.gap_count; i++) {
            if ((g_r_seg_gap[i].w > 0 && apt_in(x, y, g_r_seg_gap[i])) ||
                (g_r_row_gap[i].w > 0 && apt_in(x, y, g_r_row_gap[i]))) {
                g_sel_is_gap = true; g_sel_idx = (i32)i; g_confirm_del = false; return;
            }
        }
        static const u64 k_sz[6] = { 128, 256, 512, 1024, 2048, 0 };
        for (i32 s = 0; s < 6; s++) {
            if (g_r_sz[s].w > 0 && apt_in(x, y, g_r_sz[s])) { g_new_size_mb = k_sz[s]; return; }
        }
        if (g_r_act1.w > 0 && apt_in(x, y, g_r_act1)) {
            if (g_lay.is_blank) {
                a_strcpy(g_status_msg, "Initializing GPT disk...", sizeof(g_status_msg));
                app_flush_frame();
                OliveInitGptReq ig; a_memset(&ig, 0, sizeof(ig));
                ig.dev_id = g_sel_disk; ig.esp_size_mb = 64;
                a_strcpy(ig.data_label, "OLIVE-DATA", sizeof(ig.data_label));
                i64 rc = rpc_stor_init_gpt(&ig);
                a_strcpy(g_status_msg, rc == OLIVE_OK ? "Initialized blank GPT disk!" : "Init GPT failed", sizeof(g_status_msg));
                refresh_storage();
            } else if (g_sel_is_gap && g_sel_idx < (i32)g_lay.gap_count) {
                a_strcpy(g_status_msg, "Creating & formatting partition...", sizeof(g_status_msg));
                app_flush_frame();
                OlivePartCreateReq pc; a_memset(&pc, 0, sizeof(pc));
                pc.dev_id = g_sel_disk; pc.format_fat32 = 1;
                pc.start_lba = g_lay.gaps[g_sel_idx].first_lba;
                pc.size_mb = (g_new_size_mb > 0 && g_new_size_mb > g_lay.gaps[g_sel_idx].size_mb)
                                 ? 0 : g_new_size_mb;
                a_strcpy(pc.name, "Olive OS Data", sizeof(pc.name));
                a_strcpy(pc.label, "OLIVE-DATA", sizeof(pc.label));
                i64 rc = rpc_stor_part_create(&pc);
                a_strcpy(g_status_msg, rc > 0 ? "Created Olive OS Data partition!" : "Create partition failed", sizeof(g_status_msg));
                refresh_storage();
            } else if (!g_sel_is_gap && g_sel_idx < (i32)g_lay.part_count &&
                       !g_lay.parts[g_sel_idx].is_protected) {
                const OlivePartEntry *sp = &g_lay.parts[g_sel_idx];
                u32 matched_vol = 0xFFFFFFFFU;
                for (u32 vi = 0; vi < g_si.vol_count; vi++) {
                    if (g_si.vols[vi].dev_id == g_sel_disk &&
                        g_si.vols[vi].part_idx == sp->part_idx &&
                        g_si.vols[vi].fs_type == OLIVE_FS_FAT32 &&
                        !g_si.vols[vi].read_only) {
                        matched_vol = vi;
                        break;
                    }
                }
                if (g_target_esp_vol == 0xFFFFFFFFU) {
                    a_strcpy(g_status_msg, "No writable EFI System Partition found on disk", sizeof(g_status_msg));
                    return;
                }
                if (matched_vol != 0xFFFFFFFFU) g_target_data_vol = matched_vol;
                g_mode = INST_MODE_DUAL_FULL;
                g_step = INST_STEP_DUALBOOT;
            }
            return;
        }
        if (g_r_act2.w > 0 && apt_in(x, y, g_r_act2) && !g_sel_is_gap && g_sel_idx < (i32)g_lay.part_count) {
            a_strcpy(g_status_msg, "Formatting partition...", sizeof(g_status_msg));
            app_flush_frame();
            OlivePartFormatReq pf; a_memset(&pf, 0, sizeof(pf));
            pf.dev_id = g_sel_disk; pf.part_idx = g_lay.parts[g_sel_idx].part_idx;
            a_strcpy(pf.label, "OLIVE-DATA", sizeof(pf.label));
            i64 rc = rpc_stor_part_format(&pf);
            a_strcpy(g_status_msg, rc == OLIVE_OK ? "Formatted Olive partition!" : "Format refused", sizeof(g_status_msg));
            refresh_storage();
            return;
        }
        if (g_r_act3.w > 0 && apt_in(x, y, g_r_act3) && !g_sel_is_gap && g_sel_idx < (i32)g_lay.part_count) {
            if (!g_confirm_del) { g_confirm_del = true; return; }
            a_strcpy(g_status_msg, "Deleting partition...", sizeof(g_status_msg));
            app_flush_frame();
            i64 rc = rpc_stor_part_delete(g_sel_disk, g_lay.parts[g_sel_idx].part_idx);
            a_strcpy(g_status_msg, rc == OLIVE_OK ? "Deleted Olive partition!" : "Delete refused", sizeof(g_status_msg));
            g_confirm_del = false;
            refresh_storage();
            return;
        }
    } else if (g_step == INST_STEP_DUALBOOT) {
        if (apt_in(x, y, g_r_mode[0]) && g_target_esp_vol != 0xFFFFFFFFU && g_target_data_vol != 0xFFFFFFFFU) {
            g_mode = 0;
            sync_action_for_probe();
        } else if (apt_in(x, y, g_r_mode[1]) && g_target_esp_vol != 0xFFFFFFFFU) {
            g_mode = 1;
            sync_action_for_probe();
        } else if (apt_in(x, y, g_r_mode[2]) && g_lay.is_blank) {
            g_mode = 2;
            sync_action_for_probe();
        } else if (g_probe.state == OLIVE_INST_UPGRADE && g_r_act_choice[0].w > 0 && apt_in(x, y, g_r_act_choice[0])) {
            g_action = OLIVE_ACT_UPGRADE;
        } else if (g_probe.state == OLIVE_INST_UPGRADE && g_r_act_choice[1].w > 0 && apt_in(x, y, g_r_act_choice[1])) {
            g_action = OLIVE_ACT_REPAIR;
        } else if (apt_in(x, y, g_r_chk_sd)) g_opt_systemd ^= 1U;
        else if (apt_in(x, y, g_r_chk_grub)) g_opt_grub_guide ^= 1U;
        else if (apt_in(x, y, g_r_chk_fb) && !g_lay.esp_bootx64_is_non_olive) g_opt_fallback ^= 1U;
    } else if (g_step == INST_STEP_CONFIRM) {
        if (apt_in(x, y, g_r_safety_chk)) g_safety_checked = !g_safety_checked;
    } else if (g_step == INST_STEP_INSTALL && g_install_done && g_install_ok) {
        if (g_r_done_files.w > 0 && apt_in(x, y, g_r_done_files)) app_open_app(APP_FILES, NULL);
        else if (g_r_done_reboot.w > 0 && apt_in(x, y, g_r_done_reboot)) app_send_action(ACT_REBOOT, 0, NULL);
    }
}

static const AppCallbacks g_installer_cb = {
    .init = inst_init,
    .draw = inst_draw,
    .on_key = inst_key,
    .on_mouse = inst_mouse,
    .on_tick = inst_step_tick,
};
const AppCallbacks *app_installer_cb(void) { return &g_installer_cb; }
