#include "app_sdk.h"

/* ================= FILES APP (out-of-process, brokered RAMFS) ================= */

static char g_fnames[RAMFS_MAX_FILES][24];
static u32  g_fsizes[RAMFS_MAX_FILES];
static i32  g_fcount = 0;
static i32  g_fsel = 0;
static char g_fprev[RAMFS_MAX_FILE_SZ + 1];
static i32  g_new_idx = 1;

static void files_refresh(void) {
    if (!g_shm->has_ramfs) { g_fcount = 0; return; }
    i32 cnt = rpc_fs_list(g_fnames, g_fsizes, RAMFS_MAX_FILES);
    g_fcount = cnt >= 0 ? cnt : 0;
    if (g_fsel >= g_fcount) g_fsel = g_fcount > 0 ? g_fcount - 1 : 0;
    if (g_fcount > 0) {
        i64 n = rpc_fs_read(g_fnames[g_fsel], g_fprev, sizeof(g_fprev));
        if (n < 0) g_fprev[0] = 0;
    } else g_fprev[0] = 0;
}

static void files_init(void) {
    files_refresh();
    app_set_tick(0);
}

static void files_draw(i32 w, i32 h) {
    i32 sw = 216;
    agfx_fill_rect(0, 0, sw, h, g_th->sidebar_tint);
    agfx_vline(sw, 0, h, g_th->border_subtle);
    agfx_draw_text(&g_font_ui12, 16, 14, "RAMFS FILES", g_th->text_muted);

    for (i32 i = 0; i < g_fcount; i++) {
        ARect ir = { 10, 38 + i * 34, sw - 20, 30 };
        bool sel = (i == g_fsel);
        if (sel) agfx_fill_rrect(ir.x, ir.y, ir.w, ir.h, 8, g_th->sel_bg);
        agfx_draw_text_trunc(&g_font_ui14, ir.x + 10, ir.y + 6, ir.w - 60, g_fnames[i],
                             sel ? g_th->accent_text : g_th->text_primary);
        char sb[16]; usize sp = a_fmt_u64(sb, sizeof(sb), g_fsizes[i]); a_append(sb, &sp, sizeof(sb), "B");
        i32 sw2 = agfx_text_w(&g_font_ui12, sb);
        agfx_draw_text(&g_font_ui12, ir.x + ir.w - sw2 - 8, ir.y + 8, sb, sel ? g_th->accent_text : g_th->text_muted);
    }

    /* Action buttons at bottom of sidebar */
    aui_button((ARect){ 10, h - 42, (sw - 26) / 2, 30 }, "+ New", true, false);
    aui_button((ARect){ 16 + (sw - 26) / 2, h - 42, (sw - 26) / 2, 30 }, "Refresh", false, false);

    /* Right preview pane */
    i32 px = sw + 18, pw = w - sw - 34;
    if (g_fcount == 0) {
        agfx_draw_text_center(&g_font_ui14, (ARect){ px, 0, pw, h }, "No files in RAMFS", g_th->text_muted);
        return;
    }
    agfx_draw_text(&g_font_ui17, px, 16, g_fnames[g_fsel], g_th->text_primary);
    aui_button((ARect){ w - 196, 14, 108, 30 }, "Open in Notes", true, false);
    aui_button((ARect){ w - 80, 14, 62, 30 }, "Delete", false, false);

    aui_card(px, 56, pw, h - 72);
    agfx_set_clip((ARect){ px + 10, 66, pw - 20, h - 92 });
    i32 y = 68;
    const char *p = g_fprev;
    while (*p && y + 16 < h - 22) {
        const char *nl = p;
        while (*nl && *nl != '\n') nl++;
        agfx_draw_textn(&g_font_mono13, px + 14, y, p, (usize)(nl - p), g_th->text_primary);
        y += 17;
        p = (*nl == '\n') ? nl + 1 : nl;
    }
    agfx_reset_clip();
}

static void files_mouse(i32 x, i32 y, i32 dx, i32 dy, u32 buttons, u32 evt_type, u32 btn_code, bool pressed) {
    (void)dx; (void)dy; (void)buttons; (void)btn_code;
    if (evt_type != OLIVE_EVT_MOUSE_BTN || !pressed) return;
    i32 sw = 216;
    if (apt_in(x, y, (ARect){ 10, g_h - 42, (sw - 26) / 2, 30 })) {
        char name[24]; usize np = 0;
        a_append(name, &np, sizeof(name), "DOC");
        np += a_fmt_u64(name + np, sizeof(name) - np, (u64)g_new_idx++);
        a_append(name, &np, sizeof(name), ".TXT");
        const char *body = "New Olive OS document.\nEdit me in Notes!\n";
        if (rpc_fs_write(name, body, u_strlen(body)) == OLIVE_OK) {
            files_refresh();
            app_toast("Created file in ramfs");
        }
        return;
    }
    if (apt_in(x, y, (ARect){ 16 + (sw - 26) / 2, g_h - 42, (sw - 26) / 2, 30 })) {
        files_refresh();
        return;
    }
    for (i32 i = 0; i < g_fcount; i++) {
        if (apt_in(x, y, (ARect){ 10, 38 + i * 34, sw - 20, 30 })) {
            g_fsel = i;
            i64 n = rpc_fs_read(g_fnames[g_fsel], g_fprev, sizeof(g_fprev));
            if (n < 0) g_fprev[0] = 0;
            return;
        }
    }
    if (g_fcount > 0 && apt_in(x, y, (ARect){ g_w - 196, 14, 108, 30 })) {
        app_open_app(APP_NOTES, g_fnames[g_fsel]);
        return;
    }
    if (g_fcount > 0 && apt_in(x, y, (ARect){ g_w - 80, 14, 62, 30 })) {
        rpc_fs_remove(g_fnames[g_fsel]);
        files_refresh();
        app_toast("Deleted file");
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
static char g_note_name[24] = "NOTES.TXT";
static char g_note_buf[NOTE_CAP];
static usize g_note_len = 0;
static bool g_note_dirty = false;

static void notes_load(const char *name) {
    a_strcpy(g_note_name, name, sizeof(g_note_name));
    i64 n = rpc_fs_read(name, g_note_buf, NOTE_CAP);
    if (n >= 0) { g_note_len = (usize)n; g_note_dirty = false; }
    else { g_note_buf[0] = 0; g_note_len = 0; g_note_dirty = true; }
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
    if (rpc_fs_write(g_note_name, g_note_buf, g_note_len) == OLIVE_OK) {
        g_note_dirty = false;
        app_toast("Saved note to RAMFS");
    } else {
        app_toast("Save failed");
    }
}

static void notes_draw(i32 w, i32 h) {
    /* Toolbar */
    agfx_fill_rect(0, 0, w, 42, g_th->card_bg_alt);
    agfx_hline(0, 41, w, g_th->border_subtle);
    char hdr[40]; usize hp = 0;
    a_append(hdr, &hp, sizeof(hdr), g_note_name);
    if (g_note_dirty) a_append(hdr, &hp, sizeof(hdr), " *");
    agfx_draw_text(&g_font_ui14, 16, 12, hdr, g_th->text_primary);
    aui_button((ARect){ w - 160, 7, 70, 28 }, "Clear", false, false);
    aui_button((ARect){ w - 82, 7, 68, 28 }, "Save", true, false);

    /* Text canvas */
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

    /* Status footer */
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
