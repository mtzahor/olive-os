#include "gui.h"
#include "../olive.h"
#include <olive/ramfs.h>

/* ---- Shared RAMFS IPC Client Helpers ---- */

static i64 ramfs_send_op(u64 tag, const void *data, usize len) {
    OliveMsg msg;
    g_memset(&msg, 0, sizeof(msg));
    msg.tag = tag;
    if (len > OLIVE_MSG_MAX_DATA) len = OLIVE_MSG_MAX_DATA;
    msg.data_len = (u32)len;
    if (len > 0) g_memcpy(msg.data, data, len);
    return sys_chan_send(INIT_CAP_RAMFS, &msg);
}

i64 ramfs_list_names(char names[][24], u32 sizes[], i32 max_files) {
    if (!g_has_ramfs) return 0;
    if (ramfs_send_op(RAMFS_OP_LIST, NULL, 0) != OLIVE_OK) return -1;
    i32 cnt = 0;
    for (;;) {
        OliveMsg rx;
        if (sys_chan_recv(INIT_CAP_RAMFS, &rx) != OLIVE_OK) return -1;
        if (rx.tag == RAMFS_TAG_DONE) break;
        if (rx.tag == RAMFS_TAG_ERR) return -1;
        if (rx.tag == RAMFS_TAG_RESP && cnt < max_files) {
            /* Format from ramfs.c: "  <name>     <size> B\n" */
            char line[OLIVE_MSG_MAX_DATA + 1];
            u32 n = rx.data_len < OLIVE_MSG_MAX_DATA ? rx.data_len : OLIVE_MSG_MAX_DATA;
            g_memcpy(line, rx.data, n);
            line[n] = 0;
            const char *p = line;
            while (*p == ' ') p++;
            usize np = 0;
            while (*p && *p != ' ' && np < 22) names[cnt][np++] = *p++;
            names[cnt][np] = 0;
            while (*p == ' ') p++;
            u32 sz = 0;
            while (*p >= '0' && *p <= '9') { sz = sz * 10 + (u32)(*p - '0'); p++; }
            sizes[cnt] = sz;
            cnt++;
        }
    }
    return cnt;
}

i64 ramfs_read_file(const char *name, char *out, usize cap) {
    if (!g_has_ramfs || cap < 2) return -1;
    if (ramfs_send_op(RAMFS_OP_READ, name, u_strlen(name)) != OLIVE_OK) return -1;
    usize pos = 0;
    for (;;) {
        OliveMsg rx;
        if (sys_chan_recv(INIT_CAP_RAMFS, &rx) != OLIVE_OK) return -1;
        if (rx.tag == RAMFS_TAG_DONE) break;
        if (rx.tag == RAMFS_TAG_ERR) return -1;
        if (rx.tag == RAMFS_TAG_RESP) {
            usize copy = rx.data_len;
            if (pos + copy >= cap) copy = cap - 1 - pos;
            if (copy > 0) { g_memcpy(out + pos, rx.data, copy); pos += copy; }
        }
    }
    out[pos] = 0;
    return (i64)pos;
}

i64 ramfs_write_file(const char *name, const char *data, usize len) {
    if (!g_has_ramfs) return -1;
    usize nlen = u_strlen(name);
    if (nlen == 0 || nlen >= RAMFS_MAX_NAME) return -1;
    usize max_chunk = OLIVE_MSG_MAX_DATA - 1 - nlen;
    usize first = len < max_chunk ? len : max_chunk;

    u8 pkt[OLIVE_MSG_MAX_DATA];
    pkt[0] = (u8)nlen;
    g_memcpy(pkt + 1, name, nlen);
    if (first > 0) g_memcpy(pkt + 1 + nlen, data, first);
    if (ramfs_send_op(RAMFS_OP_WRITE, pkt, 1 + nlen + first) != OLIVE_OK) return -1;
    OliveMsg rx;
    if (sys_chan_recv(INIT_CAP_RAMFS, &rx) != OLIVE_OK || rx.tag != RAMFS_TAG_DONE) return -1;

    usize off = first;
    while (off < len) {
        usize chunk = len - off;
        if (chunk > max_chunk) chunk = max_chunk;
        pkt[0] = (u8)nlen;
        g_memcpy(pkt + 1, name, nlen);
        g_memcpy(pkt + 1 + nlen, data + off, chunk);
        if (ramfs_send_op(RAMFS_OP_APPEND, pkt, 1 + nlen + chunk) != OLIVE_OK) return -1;
        if (sys_chan_recv(INIT_CAP_RAMFS, &rx) != OLIVE_OK || rx.tag != RAMFS_TAG_DONE) return -1;
        off += chunk;
    }
    return OLIVE_OK;
}

i64 ramfs_remove_file(const char *name) {
    if (!g_has_ramfs) return -1;
    if (ramfs_send_op(RAMFS_OP_REMOVE, name, u_strlen(name)) != OLIVE_OK) return -1;
    OliveMsg rx;
    if (sys_chan_recv(INIT_CAP_RAMFS, &rx) != OLIVE_OK || rx.tag != RAMFS_TAG_DONE) return -1;
    return OLIVE_OK;
}

/* ================= FILES APP ================= */

static char g_fnames[RAMFS_MAX_FILES][24];
static u32  g_fsizes[RAMFS_MAX_FILES];
static i32  g_fcount = 0;
static i32  g_fsel = 0;
static i32  g_fhover = -1;
static char g_fpreview[RAMFS_MAX_FILE_SZ + 1];
static i64  g_fpreview_len = 0;

void app_files_refresh(void) {
    g_fcount = (i32)ramfs_list_names(g_fnames, g_fsizes, RAMFS_MAX_FILES);
    if (g_fcount < 0) g_fcount = 0;
    if (g_fsel >= g_fcount) g_fsel = g_fcount > 0 ? g_fcount - 1 : 0;
    if (g_fcount > 0) {
        g_fpreview_len = ramfs_read_file(g_fnames[g_fsel], g_fpreview, sizeof(g_fpreview));
        if (g_fpreview_len < 0) { g_fpreview[0] = 0; g_fpreview_len = 0; }
    } else {
        g_fpreview[0] = 0;
        g_fpreview_len = 0;
    }
    wm_request_redraw();
}

void app_files_init(void) {
    g_fcount = 0;
    g_fsel = 0;
    g_fpreview[0] = 0;
    g_fpreview_len = 0;
}

static void files_draw(Window *win, i32 cx, i32 cy, i32 cw, i32 ch) {
    (void)win;
    /* Top toolbar */
    gfx_fill_rect(cx, cy, cw, 40, g_th->card_bg);
    gfx_hline(cx, cy + 39, cw, g_th->border_subtle);

    gfx_fill_rrect(cx + 12, cy + 8, 86, 24, 6, g_th->card_bg_alt);
    gfx_stroke_rrect(cx + 12, cy + 8, 86, 24, 6, g_th->border_subtle);
    gfx_draw_text_center(&g_font_ui12, (Rect){ cx + 12, cy + 8, 86, 24 }, "Refresh", g_th->text_primary);

    gfx_fill_rrect(cx + 106, cy + 8, 112, 24, 6, g_th->accent_soft);
    gfx_draw_text_center(&g_font_ui12, (Rect){ cx + 106, cy + 8, 112, 24 }, "Open in Notes", g_th->accent);

    gfx_fill_rrect(cx + 226, cy + 8, 74, 24, 6, ARGB(40, 239, 98, 92));
    gfx_draw_text_center(&g_font_ui12, (Rect){ cx + 226, cy + 8, 74, 24 }, "Delete", g_th->danger);

    gfx_fill_rrect(cx + 308, cy + 8, 80, 24, 6, g_th->card_bg_alt);
    gfx_stroke_rrect(cx + 308, cy + 8, 80, 24, 6, g_th->border_subtle);
    gfx_draw_text_center(&g_font_ui12, (Rect){ cx + 308, cy + 8, 80, 24 }, "New Note", g_th->text_primary);

    char stat[40];
    usize sp = g_fmt_u64(stat, sizeof(stat), (u64)g_fcount);
    g_append(stat, &sp, sizeof(stat), " files  (ramfs)");
    i32 sw = gfx_text_w(&g_font_ui12, stat);
    gfx_draw_text(&g_font_ui12, cx + cw - sw - 14, cy + 13, stat, g_th->text_muted);

    /* Left pane: file list (rounded cleanly by WM corner mask) */
    i32 side_w = cw > 480 ? 228 : cw / 3;
    i32 body_y = cy + 40;
    i32 body_h = ch - 40;
    gfx_fill_rect(cx, body_y, side_w, body_h, ARGB(90, 0, 0, 0));
    gfx_vline(cx + side_w, body_y, body_h, g_th->border_subtle);

    for (i32 i = 0; i < g_fcount; i++) {
        i32 ry = body_y + 10 + i * 36;
        if (ry + 32 > body_y + body_h) break;
        bool sel = (i == g_fsel);
        bool hov = (i == g_fhover && !sel);
        if (sel) {
            gfx_fill_rrect(cx + 8, ry, side_w - 16, 32, 8, g_th->sel_bg);
        } else if (hov) {
            gfx_fill_rrect(cx + 8, ry, side_w - 16, 32, 8, ARGB(18, 255, 255, 255));
        }
        /* Folded-corner document glyph */
        i32 dx = cx + 18, dy = ry + 9;
        u32 doc_col = sel ? g_th->accent_text : g_th->text_muted;
        gfx_fill_rrect(dx, dy, 12, 14, 2, doc_col);
        static const float fx[3] = { 7.5f, 12.0f, 12.0f };
        static const float fy[3] = { 0.0f, 0.0f, 4.5f };
        gfx_fill_polygon_aa(fx, fy, 3, dx, dy, sel ? g_th->sel_bg : g_th->win_bg);
        gfx_draw_text_trunc(&g_font_ui14, cx + 38, ry + (32 - g_font_ui14.line_height) / 2,
                            side_w - 90, g_fnames[i],
                            sel ? g_th->accent_text : g_th->text_secondary);
        char sb[16];
        usize sbp = g_fmt_u64(sb, sizeof(sb), g_fsizes[i]);
        g_append(sb, &sbp, sizeof(sb), "B");
        i32 sbw = gfx_text_w(&g_font_ui12, sb);
        gfx_draw_text(&g_font_ui12, cx + side_w - 16 - sbw, ry + (32 - g_font_ui12.line_height) / 2,
                      sb, sel ? g_th->accent_text : g_th->text_muted);
    }

    /* Right pane: file preview with word-wrapping */
    i32 px = cx + side_w + 18;
    i32 pw = cw - side_w - 36;
    if (g_fcount == 0) {
        gfx_draw_text(&g_font_ui14, px, body_y + 24, "No files in ramfs.", g_th->text_muted);
        return;
    }
    gfx_draw_text(&g_font_ui17, px, body_y + 14, g_fnames[g_fsel], g_th->text_primary);
    char meta[48];
    usize mp = g_fmt_u64(meta, sizeof(meta), g_fsizes[g_fsel]);
    g_append(meta, &mp, sizeof(meta), " bytes   |   RAMFS (PID 2)");
    gfx_draw_text(&g_font_ui12, px, body_y + 38, meta, g_th->text_muted);

    gfx_fill_rrect(px, body_y + 62, pw, body_h - 80, 9, g_th->term_bg);
    gfx_stroke_rrect(px, body_y + 62, pw, body_h - 80, 9, g_th->border_subtle);
    i32 ty = body_y + 76;
    i32 lh = g_font_mono13.line_height + 5;
    i32 max_chars = (pw - 28) / 8;
    if (max_chars < 16) max_chars = 16;
    if (max_chars > 90) max_chars = 90;
    char line[100];
    usize lp = 0;
    for (usize i = 0; g_fpreview[i]; i++) {
        char c = g_fpreview[i];
        if (c == '\n' || (i32)lp >= max_chars) {
            /* Word wrap cleanly at last space when wrapping mid-line */
            if (c != '\n' && (i32)lp >= max_chars) {
                usize back = lp;
                while (back > 10 && line[back - 1] != ' ') back--;
                if (back > 10 && line[back - 1] == ' ') {
                    usize rewind = lp - back;
                    lp = back;
                    i -= (rewind + 1);
                }
            }
            line[lp] = 0;
            if (ty + lh > body_y + body_h - 28) break;
            gfx_draw_text(&g_font_mono13, px + 14, ty, line, g_th->text_primary);
            ty += lh; lp = 0;
        } else if (c != '\r') {
            line[lp++] = c;
        }
    }
    if (lp > 0 && ty + lh <= body_y + body_h - 28) {
        line[lp] = 0;
        gfx_draw_text(&g_font_mono13, px + 14, ty, line, g_th->text_primary);
    }
}

static void files_on_mouse(Window *win, i32 lx, i32 ly, i32 dx, i32 dy,
                           u32 buttons, u32 evt_type, u32 btn_code, bool pressed) {
    (void)dx; (void)dy; (void)buttons; (void)btn_code;
    i32 side_w = (win->rect.w - 2) > 480 ? 228 : (win->rect.w - 2) / 3;
    if (evt_type == OLIVE_EVT_MOUSE_MOVE) {
        if (lx < side_w && ly >= 50) {
            int idx = (ly - 50) / 36;
            g_fhover = (idx >= 0 && idx < g_fcount) ? idx : -1;
        } else {
            g_fhover = -1;
        }
        return;
    }
    if (evt_type != OLIVE_EVT_MOUSE_BTN || !pressed) return;
    if (ly >= 8 && ly <= 32) {
        if (lx >= 12 && lx <= 98) { app_files_refresh(); return; }
        if (lx >= 106 && lx <= 218 && g_fcount > 0) {
            app_notes_open_file(g_fnames[g_fsel], g_fpreview, (usize)g_fpreview_len);
            wm_open_app(APP_NOTES);
            return;
        }
        if (lx >= 226 && lx <= 300 && g_fcount > 0) {
            ramfs_remove_file(g_fnames[g_fsel]);
            app_files_refresh();
            wm_show_toast("File deleted");
            return;
        }
        if (lx >= 308 && lx <= 388) {
            app_notes_open_file("NOTES.TXT", "", 0);
            wm_open_app(APP_NOTES);
            return;
        }
    }
    if (lx < side_w && ly >= 50) {
        int idx = (ly - 50) / 36;
        if (idx >= 0 && idx < g_fcount) {
            g_fsel = idx;
            g_fpreview_len = ramfs_read_file(g_fnames[g_fsel], g_fpreview, sizeof(g_fpreview));
            if (g_fpreview_len < 0) { g_fpreview[0] = 0; g_fpreview_len = 0; }
        }
    }
}

static const AppVTable g_files_vt = {
    .draw = files_draw,
    .on_key = NULL,
    .on_mouse = files_on_mouse,
    .on_scroll = NULL,
    .on_tick = NULL,
};

const AppVTable *app_files_vtable(void) { return &g_files_vt; }

/* ================= NOTES APP ================= */

static char  g_note_name[24] = "NOTES.TXT";
static char  g_note_buf[2048];
static usize g_note_len = 0;
static bool  g_note_dirty = false;
static char  g_note_status[48] = "Saved";

void app_notes_open_file(const char *name, const char *content, usize len) {
    g_strcpy_lim(g_note_name, name, sizeof(g_note_name));
    if (len >= sizeof(g_note_buf)) len = sizeof(g_note_buf) - 1;
    g_memcpy(g_note_buf, content, len);
    g_note_buf[len] = 0;
    g_note_len = len;
    g_note_dirty = false;
    g_strcpy_lim(g_note_status, "Loaded from ramfs", sizeof(g_note_status));
    wm_request_redraw();
}

void app_notes_init(void) {
    const char *seed = "Welcome to Olive Notes.\n\nType freely and press Save (or Ctrl+S)\nto persist this note to PID 2 ramfs\nover capability-isolated IPC.\n";
    g_strcpy_lim(g_note_name, "NOTES.TXT", sizeof(g_note_name));
    g_strcpy_lim(g_note_buf, seed, sizeof(g_note_buf));
    g_note_len = u_strlen(g_note_buf);
    g_note_dirty = false;
}

static void notes_save(void) {
    if (ramfs_write_file(g_note_name, g_note_buf, g_note_len) == OLIVE_OK) {
        g_note_dirty = false;
        g_strcpy_lim(g_note_status, "Saved to ramfs", sizeof(g_note_status));
        wm_show_toast("Note saved");
        app_files_refresh();
    } else {
        g_strcpy_lim(g_note_status, "Save failed", sizeof(g_note_status));
    }
}

static void notes_draw(Window *win, i32 cx, i32 cy, i32 cw, i32 ch) {
    (void)win;
    gfx_fill_rect(cx, cy, cw, 40, g_th->card_bg);
    gfx_hline(cx, cy + 39, cw, g_th->border_subtle);

    gfx_draw_text(&g_font_ui15b, cx + 14, cy + 12, g_note_name, g_th->text_primary);
    if (g_note_dirty) {
        i32 nw = gfx_text_w(&g_font_ui15b, g_note_name);
        gfx_fill_circle(cx + 14 + nw + 10, cy + 20, 3, g_th->warn);
    }

    gfx_fill_rrect(cx + cw - 150, cy + 8, 66, 24, 6, g_th->card_bg_alt);
    gfx_draw_text_center(&g_font_ui12, (Rect){ cx + cw - 150, cy + 8, 66, 24 }, "Clear", g_th->text_secondary);

    gfx_fill_rrect(cx + cw - 76, cy + 8, 64, 24, 6, g_th->accent);
    gfx_draw_text_center(&g_font_ui12, (Rect){ cx + cw - 76, cy + 8, 64, 24 }, "Save", g_th->accent_text);

    /* Editor area */
    gfx_fill_rect(cx, cy + 40, cw, ch - 66, g_th->term_bg);
    i32 x = cx + 18, y = cy + 54;
    i32 lh = g_font_ui14.line_height + 6;
    char line[120];
    usize lp = 0;
    for (usize i = 0; i <= g_note_len; i++) {
        char c = g_note_buf[i];
        if (c == '\n' || c == 0 || lp + 1 >= sizeof(line)) {
            line[lp] = 0;
            if (y + lh < cy + ch - 26) {
                i32 end_x = gfx_draw_text(&g_font_ui14, x, y, line, g_th->text_primary);
                if (c == 0) {
                    gfx_fill_rrect(end_x + 1, y + 1, 2, lh - 7, 1, g_th->accent);
                }
            }
            y += lh; lp = 0;
            if (c == 0) break;
        } else if (c != '\r') {
            line[lp++] = c;
        }
    }

    /* Footer status bar (rounded cleanly by WM corner mask) */
    gfx_fill_rect(cx, cy + ch - 26, cw, 26, g_th->card_bg);
    gfx_hline(cx, cy + ch - 26, cw, g_th->border_subtle);
    gfx_draw_text(&g_font_ui12, cx + 14, cy + ch - 20, g_note_status, g_th->text_muted);
    char cnt[32];
    usize cp = g_fmt_u64(cnt, sizeof(cnt), g_note_len);
    g_append(cnt, &cp, sizeof(cnt), " chars");
    i32 cw_txt = gfx_text_w(&g_font_ui12, cnt);
    gfx_draw_text(&g_font_ui12, cx + cw - cw_txt - 14, cy + ch - 20, cnt, g_th->text_muted);
}

static void notes_on_key(Window *win, u32 key, u32 mods) {
    (void)win;
    if (key == 19 || ((mods & OLIVE_MOD_CTRL) && (key == 's' || key == 'S'))) {
        notes_save();
        return;
    }
    if (key == OLIVE_KEY_BS || key == 127) {
        if (g_note_len > 0) { g_note_buf[--g_note_len] = 0; g_note_dirty = true; }
        return;
    }
    if (key == OLIVE_KEY_ENTER || key == '\r') {
        if (g_note_len + 1 < sizeof(g_note_buf)) {
            g_note_buf[g_note_len++] = '\n';
            g_note_buf[g_note_len] = 0;
            g_note_dirty = true;
        }
        return;
    }
    if (key >= 0x20 && key <= 0x7E && g_note_len + 1 < sizeof(g_note_buf)) {
        g_note_buf[g_note_len++] = (char)key;
        g_note_buf[g_note_len] = 0;
        g_note_dirty = true;
    }
}

static void notes_on_mouse(Window *win, i32 lx, i32 ly, i32 dx, i32 dy,
                           u32 buttons, u32 evt_type, u32 btn_code, bool pressed) {
    (void)dx; (void)dy; (void)buttons; (void)btn_code;
    if (evt_type != OLIVE_EVT_MOUSE_BTN || !pressed) return;
    i32 cw = win->rect.w - 2;
    if (ly >= 8 && ly <= 32) {
        if (lx >= cw - 76 && lx <= cw - 12) notes_save();
        else if (lx >= cw - 150 && lx <= cw - 84) {
            g_note_buf[0] = 0; g_note_len = 0; g_note_dirty = true;
            g_strcpy_lim(g_note_status, "Cleared", sizeof(g_note_status));
        }
    }
}

static const AppVTable g_notes_vt = {
    .draw = notes_draw,
    .on_key = notes_on_key,
    .on_mouse = notes_on_mouse,
    .on_scroll = NULL,
    .on_tick = NULL,
};

const AppVTable *app_notes_vtable(void) { return &g_notes_vt; }
