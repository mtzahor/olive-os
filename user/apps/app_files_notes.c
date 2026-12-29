#include "app_sdk.h"

/* ================= FILES APP (RAMFS + Read-Only FAT32 Disk Browser) ================= */

static RamfsEntry g_fents[RAMFS_MAX_FILES];
static i32  g_fcount = 0;
static i32  g_fsel = 0;
static char g_fprev[RAMFS_MAX_FILE_SZ + 1];
static i32  g_new_idx = 1;

/* Read-only disk volume state */
static OliveStorageInfo g_stor;
static i32  g_src_vol = -1; /* -1 = RAMFS, >=0 = mounted FAT32 vol_id */
static char g_disk_path[128] = "/";
static OliveDirEntry g_dents[48];
static i32  g_dcount = 0;
static i32  g_dsel = 0;
static u8   g_dprev[2048];
static i32  g_dprev_len = 0;
static bool g_dprev_bin = false;

static void disk_load_preview(void) {
    g_dprev_len = 0;
    g_dprev_bin = false;
    g_dprev[0] = 0;
    if (g_src_vol < 0 || g_dsel < 0 || g_dsel >= g_dcount || g_dents[g_dsel].is_dir) return;
    OliveStorReadReq req;
    a_memset(&req, 0, sizeof(req));
    req.vol_id = (u32)g_src_vol;
    req.offset = 0;
    req.max_len = sizeof(g_dprev) - 1;
    req.buf_ptr = (u64)g_dprev;
    usize pp = 0;
    a_append(req.path, &pp, sizeof(req.path), g_disk_path);
    if (pp > 1 && req.path[pp - 1] != '/') a_append(req.path, &pp, sizeof(req.path), "/");
    a_append(req.path, &pp, sizeof(req.path), g_dents[g_dsel].name);
    i64 got = sys_storage_ctl(APP_CAP_SYSINFO, OLIVE_STOR_OP_READ, (u64)&req);
    if (got > 0) {
        g_dprev_len = (i32)got;
        g_dprev[got] = 0;
        i32 non_txt = 0;
        for (i32 i = 0; i < g_dprev_len && i < 256; i++) {
            u8 c = g_dprev[i];
            if (c == 0 || (c < 0x20 && c != '\n' && c != '\r' && c != '\t')) non_txt++;
        }
        g_dprev_bin = (non_txt > 4);
    }
}

static void disk_refresh(void) {
    if (!g_shm->has_sysinfo) { g_stor.vol_count = 0; g_dcount = 0; return; }
    sys_storage_info(APP_CAP_SYSINFO, &g_stor);
    if (g_src_vol < 0) return;
    if ((u32)g_src_vol >= g_stor.vol_count) { g_src_vol = -1; return; }
    OliveStorListReq req;
    a_memset(&req, 0, sizeof(req));
    req.vol_id = (u32)g_src_vol;
    req.max_entries = 48;
    req.entries_ptr = (u64)g_dents;
    a_strcpy(req.path, g_disk_path, sizeof(req.path));
    i64 cnt = sys_storage_ctl(APP_CAP_SYSINFO, OLIVE_STOR_OP_LIST, (u64)&req);
    g_dcount = cnt > 0 ? (i32)cnt : 0;
    if (g_dsel >= g_dcount) g_dsel = g_dcount > 0 ? g_dcount - 1 : 0;
    disk_load_preview();
}

static void files_read_selected(void) {
    if (g_fcount <= 0) { g_fprev[0] = 0; return; }
    if (g_fents[g_fsel].flags & RAMFS_FLAG_DIR) {
        a_strcpy(g_fprev, "[Directory]\n", sizeof(g_fprev));
        return;
    }
    i64 n = rpc_fs_read(g_fents[g_fsel].name, g_fprev, sizeof(g_fprev));
    if (n < 0) {
        if ((g_fents[g_fsel].mode & 0077U) == 0 && g_fents[g_fsel].mode != 0) {
            a_strcpy(g_fprev, "[Restricted (mode 0600)]\n", sizeof(g_fprev));
        } else {
            g_fprev[0] = 0;
        }
    }
}

static void files_refresh(void) {
    if (g_shm->has_sysinfo) sys_storage_info(APP_CAP_SYSINFO, &g_stor);
    if (g_src_vol >= 0) { disk_refresh(); return; }
    if (!g_shm->has_ramfs) { g_fcount = 0; return; }
    i32 cnt = rpc_fs_list_ex(g_fents, RAMFS_MAX_FILES);
    g_fcount = cnt >= 0 ? cnt : 0;
    if (g_fsel >= g_fcount) g_fsel = g_fcount > 0 ? g_fcount - 1 : 0;
    files_read_selected();
}

static void files_init(void) {
    a_memset(&g_stor, 0, sizeof(g_stor));
    g_src_vol = -1;
    a_strcpy(g_disk_path, "/", sizeof(g_disk_path));
    files_refresh();
    app_set_tick(0);
}

static void draw_hex_preview(i32 x, i32 y, i32 w, i32 h) {
    agfx_set_clip((ARect){ x, y, w, h });
    i32 max_rows = h / 16;
    if (max_rows > 24) max_rows = 24;
    for (i32 r = 0; r < max_rows; r++) {
        i32 off = r * 12;
        if (off >= g_dprev_len) break;
        char line[96]; usize p = 0;
        p += a_fmt_hex(line + p, sizeof(line) - p, (u64)off, 4);
        a_append(line, &p, sizeof(line), "  ");
        for (i32 c = 0; c < 12; c++) {
            if (off + c < g_dprev_len) {
                p += a_fmt_hex(line + p, sizeof(line) - p, g_dprev[off + c], 2);
                a_append(line, &p, sizeof(line), " ");
            } else {
                a_append(line, &p, sizeof(line), "   ");
            }
        }
        a_append(line, &p, sizeof(line), " ");
        for (i32 c = 0; c < 12 && off + c < g_dprev_len; c++) {
            u8 ch = g_dprev[off + c];
            if (p + 1 < sizeof(line)) line[p++] = (ch >= 0x20 && ch < 0x7F) ? (char)ch : '.';
        }
        line[p] = 0;
        agfx_draw_text(&g_font_mono13, x, y + r * 16, line, g_th->text_secondary);
    }
    agfx_reset_clip();
}

static void files_draw(i32 w, i32 h) {
    i32 sw = 216;
    agfx_fill_rect(0, 0, sw, h, g_th->sidebar_tint);
    agfx_vline(sw, 0, h, g_th->border_subtle);

    /* Volume switcher chips */
    i32 sy = 10;
    agfx_draw_text(&g_font_ui12, 14, sy, "LOCATIONS", g_th->text_muted);
    sy += 20;
    ARect rr = { 10, sy, sw - 20, 26 };
    agfx_fill_rrect(rr.x, rr.y, rr.w, rr.h, 7, g_src_vol < 0 ? g_th->sel_bg : g_th->card_bg);
    agfx_draw_text(&g_font_ui12, rr.x + 10, rr.y + 6, "RAMFS (rw)",
                   g_src_vol < 0 ? g_th->accent_text : g_th->text_primary);
    sy += 30;
    u32 max_v = g_stor.vol_count > 3U ? 3U : g_stor.vol_count;
    for (u32 v = 0; v < max_v; v++) {
        ARect vr = { 10, sy, sw - 20, 26 };
        bool act = (g_src_vol == (i32)v);
        agfx_fill_rrect(vr.x, vr.y, vr.w, vr.h, 7, act ? g_th->sel_bg : g_th->card_bg);
        char lbl[32]; usize lp = 0;
        a_append(lbl, &lp, sizeof(lbl), g_stor.vols[v].label);
        a_append(lbl, &lp, sizeof(lbl), " (");
        a_append(lbl, &lp, sizeof(lbl), g_stor.vols[v].dev_name);
        a_append(lbl, &lp, sizeof(lbl), g_stor.vols[v].read_only ? " RO)" : (g_stor.vols[v].is_esp ? " ESP)" : " RW)"));
        agfx_draw_text_trunc(&g_font_ui12, vr.x + 10, vr.y + 6, vr.w - 16, lbl,
                             act ? g_th->accent_text : g_th->text_primary);
        sy += 30;
    }

    sy += 8;
    agfx_hline(12, sy - 4, sw - 24, g_th->border_subtle);

    if (g_src_vol < 0) {
        agfx_draw_text(&g_font_ui12, 14, sy, "RAMFS FILES", g_th->text_muted);
        sy += 20;
        for (i32 i = 0; i < g_fcount && sy + 30 < h - 50; i++) {
            ARect ir = { 10, sy, sw - 20, 28 };
            bool sel = (i == g_fsel);
            bool is_dir = (g_fents[i].flags & RAMFS_FLAG_DIR) != 0;
            if (sel) agfx_fill_rrect(ir.x, ir.y, ir.w, ir.h, 7, g_th->sel_bg);
            char lbl[64]; usize lp = 0;
            if (is_dir) a_append(lbl, &lp, sizeof(lbl), "[D] ");
            a_append(lbl, &lp, sizeof(lbl), g_fents[i].name);
            agfx_draw_text_trunc(&g_font_ui14, ir.x + 10, ir.y + 5, ir.w - 54, lbl,
                                 sel ? g_th->accent_text : (is_dir ? g_th->info : g_th->text_primary));
            if (!is_dir) {
                char sb[16]; usize sp = a_fmt_u64(sb, sizeof(sb), g_fents[i].size); a_append(sb, &sp, sizeof(sb), "B");
                i32 sw2 = agfx_text_w(&g_font_ui12, sb);
                agfx_draw_text(&g_font_ui12, ir.x + ir.w - sw2 - 6, ir.y + 7, sb, sel ? g_th->accent_text : g_th->text_muted);
            }
            sy += 31;
        }
        aui_button((ARect){ 10, h - 42, (sw - 26) / 2, 30 }, "+ New", true, false);
        aui_button((ARect){ 16 + (sw - 26) / 2, h - 42, (sw - 26) / 2, 30 }, "Refresh", false, false);

        i32 px = sw + 18, pw = w - sw - 34;
        if (g_fcount == 0) {
            agfx_draw_text_center(&g_font_ui14, (ARect){ px, 0, pw, h }, "No files in RAMFS", g_th->text_muted);
            return;
        }
        agfx_draw_text_trunc(&g_font_ui17, px, 16, pw - 210, g_fents[g_fsel].name, g_th->text_primary);
        aui_button((ARect){ w - 196, 14, 108, 30 }, "Open in Notes", true, false);
        aui_button((ARect){ w - 80, 14, 62, 30 }, "Delete", false, false);
        aui_card(px, 56, pw, h - 72);
        agfx_set_clip((ARect){ px + 10, 66, pw - 20, h - 92 });
        i32 y = 68; const char *p = g_fprev;
        while (*p && y + 16 < h - 22) {
            const char *nl = p; while (*nl && *nl != '\n') nl++;
            agfx_draw_textn(&g_font_mono13, px + 14, y, p, (usize)(nl - p), g_th->text_primary);
            y += 17; p = (*nl == '\n') ? nl + 1 : nl;
        }
        agfx_reset_clip();
        return;
    }

    /* Read-only FAT32 disk volume view */
    agfx_draw_text_trunc(&g_font_ui12, 14, sy, sw - 28, g_disk_path, g_th->text_muted);
    sy += 20;
    for (i32 i = 0; i < g_dcount && sy + 30 < h - 50; i++) {
        ARect ir = { 10, sy, sw - 20, 28 };
        bool sel = (i == g_dsel);
        if (sel) agfx_fill_rrect(ir.x, ir.y, ir.w, ir.h, 7, g_th->sel_bg);
        char label[72]; usize lp = 0;
        if (g_dents[i].is_dir) a_append(label, &lp, sizeof(label), "[D] ");
        a_append(label, &lp, sizeof(label), g_dents[i].name);
        agfx_draw_text_trunc(&g_font_ui12, ir.x + 8, ir.y + 7, ir.w - 14, label,
                             sel ? g_th->accent_text : (g_dents[i].is_dir ? g_th->info : g_th->text_primary));
        sy += 30;
    }
    if (u_strcmp(g_disk_path, "/") != 0) {
        aui_button((ARect){ 10, h - 42, (sw - 26) / 2, 30 }, "Up", false, false);
        aui_button((ARect){ 16 + (sw - 26) / 2, h - 42, (sw - 26) / 2, 30 }, "Refresh", false, false);
    } else if (!g_stor.vols[g_src_vol].read_only && !g_stor.vols[g_src_vol].is_esp) {
        aui_button((ARect){ 10, h - 42, (sw - 26) / 2, 30 }, "+ New", true, false);
        aui_button((ARect){ 16 + (sw - 26) / 2, h - 42, (sw - 26) / 2, 30 }, "Refresh", false, false);
    } else {
        agfx_fill_rrect(10, h - 40, sw - 20, 26, 7, g_th->accent_soft);
        agfx_draw_text_center(&g_font_ui12, (ARect){ 10, h - 40, sw - 20, 26 },
                              g_stor.vols[g_src_vol].is_esp ? "ESP (Protected)" : "Read-Only Volume", g_th->accent);
    }

    i32 px = sw + 18, pw = w - sw - 34;
    if (g_dcount == 0) {
        agfx_draw_text_center(&g_font_ui14, (ARect){ px, 0, pw, h }, "Empty directory", g_th->text_muted);
        return;
    }
    const OliveDirEntry *de = &g_dents[g_dsel];
    bool disk_rw = (!g_stor.vols[g_src_vol].read_only && !g_stor.vols[g_src_vol].is_esp);
    agfx_draw_text_trunc(&g_font_ui17, px, 16, pw - 210, de->name, g_th->text_primary);
    if (!de->is_dir && !g_dprev_bin && g_dprev_len > 0) {
        aui_button((ARect){ w - (disk_rw ? 196 : 124), 14, 108, 30 }, "Open in Notes", true, false);
    }
    if (disk_rw) {
        aui_button((ARect){ w - 80, 14, 62, 30 }, "Delete", false, false);
    }
    aui_card(px, 56, pw, h - 72);
    if (de->is_dir) {
        agfx_draw_text_center(&g_font_ui14, (ARect){ px, 56, pw, h - 72 }, "Click folder to open", g_th->text_muted);
    } else if (g_dprev_bin) {
        draw_hex_preview(px + 12, 66, pw - 24, h - 92);
    } else {
        agfx_set_clip((ARect){ px + 10, 66, pw - 20, h - 92 });
        i32 y = 68; const char *p = (const char *)g_dprev;
        while (*p && y + 16 < h - 22) {
            const char *nl = p; while (*nl && *nl != '\n') nl++;
            agfx_draw_textn(&g_font_mono13, px + 14, y, p, (usize)(nl - p), g_th->text_primary);
            y += 17; p = (*nl == '\n') ? nl + 1 : nl;
        }
        agfx_reset_clip();
    }
}

static void disk_go_up(void) {
    usize n = u_strlen(g_disk_path);
    while (n > 1 && g_disk_path[n - 1] == '/') g_disk_path[--n] = 0;
    while (n > 1 && g_disk_path[n - 1] != '/') g_disk_path[--n] = 0;
    if (n > 1) g_disk_path[--n] = 0;
    if (g_disk_path[0] == 0) { g_disk_path[0] = '/'; g_disk_path[1] = 0; }
    g_dsel = 0;
    disk_refresh();
}

static void files_mouse(i32 x, i32 y, i32 dx, i32 dy, u32 buttons, u32 evt_type, u32 btn_code, bool pressed) {
    (void)dx; (void)dy; (void)buttons; (void)btn_code;
    if (evt_type != OLIVE_EVT_MOUSE_BTN || !pressed) return;
    i32 sw = 216;

    /* Volume switcher clicks */
    i32 sy = 30;
    if (apt_in(x, y, (ARect){ 10, sy, sw - 20, 26 })) {
        g_src_vol = -1;
        files_refresh();
        return;
    }
    sy += 30;
    u32 max_v = g_stor.vol_count > 3U ? 3U : g_stor.vol_count;
    for (u32 v = 0; v < max_v; v++) {
        if (apt_in(x, y, (ARect){ 10, sy, sw - 20, 26 })) {
            g_src_vol = (i32)v;
            a_strcpy(g_disk_path, "/", sizeof(g_disk_path));
            g_dsel = 0;
            disk_refresh();
            return;
        }
        sy += 30;
    }
    sy += 28;

    if (g_src_vol < 0) {
        if (apt_in(x, y, (ARect){ 10, g_h - 42, (sw - 26) / 2, 30 })) {
            char name[24]; usize np = 0;
            a_append(name, &np, sizeof(name), "DOC");
            np += a_fmt_u64(name + np, sizeof(name) - np, (u64)g_new_idx++);
            a_append(name, &np, sizeof(name), ".TXT");
            const char *body = "New Olive OS document.\nEdit me in Notes!\n";
            if (rpc_fs_write(name, body, u_strlen(body)) == OLIVE_OK) {
                (void)rpc_fs_chmod(name, 0666);
                files_refresh();
                app_toast("Created file in ramfs");
            }
            return;
        }
        if (apt_in(x, y, (ARect){ 16 + (sw - 26) / 2, g_h - 42, (sw - 26) / 2, 30 })) {
            files_refresh();
            return;
        }
        for (i32 i = 0; i < g_fcount && sy + 30 < g_h - 50; i++) {
            if (apt_in(x, y, (ARect){ 10, sy, sw - 20, 28 })) {
                g_fsel = i;
                files_read_selected();
                return;
            }
            sy += 31;
        }
        if (g_fcount > 0 && apt_in(x, y, (ARect){ g_w - 196, 14, 108, 30 })) {
            if (!(g_fents[g_fsel].flags & RAMFS_FLAG_DIR)) {
                app_open_app(APP_NOTES, g_fents[g_fsel].name);
            }
            return;
        }
        if (g_fcount > 0 && apt_in(x, y, (ARect){ g_w - 80, 14, 62, 30 })) {
            if (rpc_fs_remove(g_fents[g_fsel].name) == OLIVE_OK) {
                files_refresh();
                app_toast("Deleted file");
            } else {
                app_toast("Delete failed");
            }
        }
        return;
    }

    /* Disk volume clicks */
    bool disk_rw = (!g_stor.vols[g_src_vol].read_only && !g_stor.vols[g_src_vol].is_esp);
    if (u_strcmp(g_disk_path, "/") != 0) {
        if (apt_in(x, y, (ARect){ 10, g_h - 42, (sw - 26) / 2, 30 })) { disk_go_up(); return; }
        if (apt_in(x, y, (ARect){ 16 + (sw - 26) / 2, g_h - 42, (sw - 26) / 2, 30 })) { disk_refresh(); return; }
    } else if (disk_rw) {
        if (apt_in(x, y, (ARect){ 10, g_h - 42, (sw - 26) / 2, 30 })) {
            char fp[96]; usize pp = 0;
            a_append(fp, &pp, sizeof(fp), "/NOTE");
            pp += a_fmt_u64(fp + pp, sizeof(fp) - pp, (u64)g_new_idx++);
            a_append(fp, &pp, sizeof(fp), ".TXT");
            const char *body = "Saved persistently on FAT32!\n";
            if (rpc_stor_write((u32)g_src_vol, fp, 0, body, (u32)u_strlen(body),
                               OLIVE_WRITE_CREATE | OLIVE_WRITE_TRUNC) >= 0) {
                (void)rpc_stor_sync((u32)g_src_vol, 0);
                disk_refresh();
                app_toast("Created file on FAT32");
            }
            return;
        }
        if (apt_in(x, y, (ARect){ 16 + (sw - 26) / 2, g_h - 42, (sw - 26) / 2, 30 })) { disk_refresh(); return; }
    }
    for (i32 i = 0; i < g_dcount && sy + 30 < g_h - 50; i++) {
        if (apt_in(x, y, (ARect){ 10, sy, sw - 20, 28 })) {
            g_dsel = i;
            if (g_dents[i].is_dir) {
                if (u_strcmp(g_dents[i].name, "..") == 0) {
                    disk_go_up();
                } else {
                    usize dp = u_strlen(g_disk_path);
                    if (dp > 1 && g_disk_path[dp - 1] != '/') a_append(g_disk_path, &dp, sizeof(g_disk_path), "/");
                    a_append(g_disk_path, &dp, sizeof(g_disk_path), g_dents[i].name);
                    g_dsel = 0;
                    disk_refresh();
                }
            } else {
                disk_load_preview();
            }
            return;
        }
        sy += 30;
    }
    if (g_dcount > 0 && disk_rw && apt_in(x, y, (ARect){ g_w - 80, 14, 62, 30 })) {
        char fp[160]; usize pp = 0;
        a_append(fp, &pp, sizeof(fp), g_disk_path);
        if (pp > 1 && fp[pp - 1] != '/') a_append(fp, &pp, sizeof(fp), "/");
        a_append(fp, &pp, sizeof(fp), g_dents[g_dsel].name);
        if (rpc_stor_unlink((u32)g_src_vol, fp) == OLIVE_OK) {
            (void)rpc_stor_sync((u32)g_src_vol, 0);
            disk_refresh();
            app_toast("Deleted from FAT32");
        } else {
            app_toast("Delete failed");
        }
        return;
    }
    if (g_dcount > 0 && !g_dents[g_dsel].is_dir && !g_dprev_bin && g_dprev_len > 0 &&
        apt_in(x, y, (ARect){ g_w - (disk_rw ? 196 : 124), 14, 108, 30 })) {
        if (disk_rw) {
            char fp[64]; usize pp = 0;
            a_append(fp, &pp, sizeof(fp), "v");
            pp += a_fmt_u64(fp + pp, sizeof(fp) - pp, (u64)g_src_vol);
            a_append(fp, &pp, sizeof(fp), ":");
            a_append(fp, &pp, sizeof(fp), g_disk_path);
            if (pp > 1 && fp[pp - 1] != '/') a_append(fp, &pp, sizeof(fp), "/");
            a_append(fp, &pp, sizeof(fp), g_dents[g_dsel].name);
            app_open_app(APP_NOTES, fp);
        } else if (rpc_fs_write(g_dents[g_dsel].name, (const char *)g_dprev, (usize)g_dprev_len) == OLIVE_OK) {
            (void)rpc_fs_chmod(g_dents[g_dsel].name, 0666);
            app_open_app(APP_NOTES, g_dents[g_dsel].name);
            app_toast("Opened copy in RAMFS");
        }
    }
}

static const AppCallbacks g_files_cb = {
    .init = files_init,
    .draw = files_draw,
    .on_mouse = files_mouse,
};
const AppCallbacks *app_files_cb(void) { return &g_files_cb; }

/* ================= NOTES APP (upgraded editor w/ word/line count) ================= */

#define NOTE_CAP 2048
static char g_note_name[64] = "NOTES.TXT";
static char g_note_buf[NOTE_CAP];
static usize g_note_len = 0;
static bool g_note_dirty = false;

static bool notes_parse_disk_target(const char *name, u32 *out_vol, const char **out_sub) {
    if (!name || name[0] != 'v' || name[1] < '0' || name[1] > '9' || name[2] != ':') return false;
    *out_vol = (u32)(name[1] - '0');
    *out_sub = name + 3;
    return (*out_sub)[0] == '/';
}

static void notes_load(const char *name) {
    a_strcpy(g_note_name, name, sizeof(g_note_name));
    u32 dv = 0; const char *sub = NULL;
    if (notes_parse_disk_target(name, &dv, &sub) && g_shm->has_sysinfo) {
        OliveStorReadReq req; a_memset(&req, 0, sizeof(req));
        req.vol_id = dv; req.offset = 0; req.max_len = NOTE_CAP - 1; req.buf_ptr = (u64)g_note_buf;
        a_strcpy(req.path, sub, sizeof(req.path));
        i64 got = sys_storage_ctl(APP_CAP_SYSINFO, OLIVE_STOR_OP_READ, (u64)&req);
        if (got >= 0) { g_note_len = (usize)got; g_note_buf[got] = 0; g_note_dirty = false; }
        else { g_note_buf[0] = 0; g_note_len = 0; g_note_dirty = true; }
    } else {
        i64 n = rpc_fs_read(name, g_note_buf, NOTE_CAP);
        if (n >= 0) { g_note_len = (usize)n; g_note_dirty = false; }
        else { g_note_buf[0] = 0; g_note_len = 0; g_note_dirty = true; }
    }
    app_send_action(ACT_SET_SUBTITLE, 0, g_note_name);
}

static void notes_init(void) {
    const char *def = "Welcome to Olive OS Notes.\n\nThis editor runs in its own isolated Ring 3 process!\nPress Ctrl+S or click Save to persist to RAMFS.\n";
    a_strcpy(g_note_buf, def, NOTE_CAP);
    g_note_len = u_strlen(g_note_buf);
    g_note_dirty = false;
    app_set_tick(0);
}

static void notes_open_file(const char *name, const char *content, u32 len) {
    if (name && name[0]) {
        if (len > 0 && content) {
            a_strcpy(g_note_name, name, sizeof(g_note_name));
            usize n = len < NOTE_CAP - 1 ? len : NOTE_CAP - 1;
            a_memcpy(g_note_buf, content, n);
            g_note_buf[n] = 0;
            g_note_len = n;
            g_note_dirty = false;
            app_send_action(ACT_SET_SUBTITLE, 0, g_note_name);
        } else {
            notes_load(name);
        }
    }
}

static void notes_save(void) {
    u32 dv = 0; const char *sub = NULL;
    if (notes_parse_disk_target(g_note_name, &dv, &sub)) {
        if (rpc_stor_write(dv, sub, 0, g_note_buf, (u32)g_note_len,
                           OLIVE_WRITE_CREATE | OLIVE_WRITE_TRUNC) >= 0) {
            (void)rpc_stor_sync(dv, 0);
            g_note_dirty = false;
            app_toast("Saved note to FAT32");
        } else {
            app_toast("FAT32 save failed");
        }
        return;
    }
    if (rpc_fs_write(g_note_name, g_note_buf, g_note_len) == OLIVE_OK) {
        g_note_dirty = false;
        app_toast("Saved note to RAMFS");
    } else {
        app_toast("Save failed");
    }
}

static void notes_draw(i32 w, i32 h) {
    agfx_fill_rect(0, 0, w, 42, g_th->card_bg_alt);
    agfx_hline(0, 41, w, g_th->border_subtle);
    char hdr[40]; usize hp = 0;
    a_append(hdr, &hp, sizeof(hdr), g_note_name);
    if (g_note_dirty) a_append(hdr, &hp, sizeof(hdr), " *");
    agfx_draw_text(&g_font_ui14, 16, 12, hdr, g_th->text_primary);
    aui_button((ARect){ w - 160, 7, 70, 28 }, "Clear", false, false);
    aui_button((ARect){ w - 82, 7, 68, 28 }, "Save", true, false);

    agfx_set_clip((ARect){ 14, 52, w - 28, h - 86 });
    i32 y = 56, lines = 1, words = 0;
    bool in_w = false;
    const char *p = g_note_buf;
    for (usize i = 0; i < g_note_len; i++) {
        char c = g_note_buf[i];
        if (c == '\n') lines++;
        if (c == ' ' || c == '\n' || c == '\t') in_w = false;
        else if (!in_w) { in_w = true; words++; }
    }
    while (y + 18 < h - 34) {
        const char *nl = p;
        while (*nl && *nl != '\n') nl++;
        agfx_draw_textn(&g_font_mono13, 18, y, p, (usize)(nl - p), g_th->text_primary);
        if (!*nl) {
            i32 cx = 18 + agfx_text_wn(&g_font_mono13, p, (usize)(nl - p));
            agfx_fill_rect(cx + 1, y + 1, 2, 16, g_th->accent);
            break;
        }
        y += 20;
        p = nl + 1;
    }
    agfx_reset_clip();

    agfx_fill_rect(0, h - 28, w, 28, g_th->card_bg_alt);
    agfx_hline(0, h - 28, w, g_th->border_subtle);
    char foot[72]; usize fp = 0;
    a_append(foot, &fp, sizeof(foot), "Lines: ");
    fp += a_fmt_u64(foot + fp, sizeof(foot) - fp, (u64)lines);
    a_append(foot, &fp, sizeof(foot), "   Words: ");
    fp += a_fmt_u64(foot + fp, sizeof(foot) - fp, (u64)words);
    a_append(foot, &fp, sizeof(foot), "   Chars: ");
    fp += a_fmt_u64(foot + fp, sizeof(foot) - fp, (u64)g_note_len);
    agfx_draw_text(&g_font_ui12, 16, h - 20, foot, g_th->text_muted);
}

static void notes_key(u32 key, u32 mods) {
    if ((mods & OLIVE_MOD_CTRL) && (key == 's' || key == 'S')) { notes_save(); return; }
    if (key == '\b' || key == 127) {
        if (g_note_len > 0) { g_note_buf[--g_note_len] = 0; g_note_dirty = true; }
    } else if (key == '\n' || key == '\r') {
        if (g_note_len + 1 < NOTE_CAP) { g_note_buf[g_note_len++] = '\n'; g_note_buf[g_note_len] = 0; g_note_dirty = true; }
    } else if (key >= 0x20 && key < 0x7F && g_note_len + 1 < NOTE_CAP) {
        g_note_buf[g_note_len++] = (char)key;
        g_note_buf[g_note_len] = 0;
        g_note_dirty = true;
    }
}

static void notes_mouse(i32 x, i32 y, i32 dx, i32 dy, u32 buttons, u32 evt_type, u32 btn_code, bool pressed) {
    (void)dx; (void)dy; (void)buttons; (void)btn_code;
    if (evt_type != OLIVE_EVT_MOUSE_BTN || !pressed) return;
    if (apt_in(x, y, (ARect){ g_w - 82, 7, 68, 28 })) notes_save();
    else if (apt_in(x, y, (ARect){ g_w - 160, 7, 70, 28 })) { g_note_buf[0] = 0; g_note_len = 0; g_note_dirty = true; }
}

static const AppCallbacks g_notes_cb = {
    .init = notes_init,
    .draw = notes_draw,
    .on_key = notes_key,
    .on_mouse = notes_mouse,
    .on_open_file = notes_open_file,
};
const AppCallbacks *app_notes_cb(void) { return &g_notes_cb; }
