#include "vi_editor.h"

/* Freestanding modal vi/view/ex text editor.
 * Zero libc, zero malloc, zero float/SSE, zero large stack frames. */

static void vi_set_status(ViEditor *ed, const char *msg, bool is_err) {
    psh_copy_lim(ed->status_msg, msg ? msg : "", sizeof(ed->status_msg));
    ed->status_is_err = is_err;
}

static void vi_set_status_fmt(ViEditor *ed, const char *p1, i64 num, const char *p2, bool is_err) {
    char buf[128];
    buf[0] = 0;
    if (p1) psh_cat_lim(buf, p1, sizeof(buf));
    char nb[24]; psh_fmt_i64(nb, sizeof(nb), num);
    psh_cat_lim(buf, nb, sizeof(buf));
    if (p2) psh_cat_lim(buf, p2, sizeof(buf));
    vi_set_status(ed, buf, is_err);
}

const char *vi_mode_name(ViMode mode) {
    switch (mode) {
    case VI_MODE_INSERT:      return "INSERT";
    case VI_MODE_REPLACE:     return "REPLACE";
    case VI_MODE_VISUAL:      return "VISUAL";
    case VI_MODE_VISUAL_LINE: return "V-LINE";
    case VI_MODE_COMMAND:     return "COMMAND";
    case VI_MODE_SEARCH:      return "SEARCH";
    default:                  return "NORMAL";
    }
}

static i32 vi_line_len(const ViEditor *ed, i32 row) {
    if (row < 0 || row >= ed->line_count) return 0;
    return (i32)psh_strlen(ed->lines[row]);
}

static void vi_clamp_cursor(ViEditor *ed) {
    if (ed->line_count < 1) {
        ed->line_count = 1;
        ed->lines[0][0] = 0;
    }
    if (ed->cur_row < 0) ed->cur_row = 0;
    if (ed->cur_row >= ed->line_count) ed->cur_row = ed->line_count - 1;
    i32 len = vi_line_len(ed, ed->cur_row);
    i32 max_col = (ed->mode == VI_MODE_INSERT || ed->mode == VI_MODE_REPLACE)
                  ? len : (len > 0 ? len - 1 : 0);
    if (ed->cur_col < 0) ed->cur_col = 0;
    if (ed->cur_col > max_col) ed->cur_col = max_col;
}

void vi_ensure_visible(ViEditor *ed, i32 rows) {
    if (rows < 1) rows = 1;
    ed->view_rows = rows;
    if (ed->cur_row < ed->top_row) ed->top_row = ed->cur_row;
    if (ed->cur_row >= ed->top_row + rows) ed->top_row = ed->cur_row - rows + 1;
    if (ed->top_row < 0) ed->top_row = 0;
    if (ed->top_row >= ed->line_count) ed->top_row = ed->line_count > 0 ? ed->line_count - 1 : 0;
}

void vi_scroll(ViEditor *ed, i32 dy) {
    ed->top_row -= dy;
    if (ed->top_row < 0) ed->top_row = 0;
    if (ed->top_row >= ed->line_count) ed->top_row = ed->line_count > 0 ? ed->line_count - 1 : 0;
}

/* ==================== Undo Journal ==================== */

static void vi_undo_new_group(ViEditor *ed) {
    ed->undo_group++;
    if (ed->undo_group == 0) ed->undo_group = 1;
}

static void vi_undo_push(ViEditor *ed, u8 op, i32 row, const char *text) {
    if (ed->undo_cnt >= VI_UNDO_MAX) {
        for (i32 i = 1; i < VI_UNDO_MAX; i++) {
            psh_memcpy(&ed->undo[i - 1], &ed->undo[i], sizeof(ViUndoRec));
        }
        ed->undo_cnt = VI_UNDO_MAX - 1;
        if (ed->saved_undo_cnt > 0) ed->saved_undo_cnt--;
        else ed->saved_undo_cnt = -1;
    }
    ViUndoRec *r = &ed->undo[ed->undo_cnt++];
    r->group_id = ed->undo_group;
    r->op = op;
    r->row = row;
    r->cur_row = ed->cur_row;
    r->cur_col = ed->cur_col;
    r->was_last_line = (op == VI_UNDO_DELETE_LINE && ed->line_count <= 1);
    psh_copy_lim(r->text, text ? text : "", sizeof(r->text));
}

static bool vi_insert_line_raw(ViEditor *ed, i32 row, const char *text) {
    if (ed->line_count >= VI_MAX_LINES) return false;
    if (row < 0) row = 0;
    if (row > ed->line_count) row = ed->line_count;
    for (i32 i = ed->line_count; i > row; i--) {
        psh_memcpy(ed->lines[i], ed->lines[i - 1], VI_MAX_LINE_LEN);
    }
    psh_copy_lim(ed->lines[row], text ? text : "", VI_MAX_LINE_LEN);
    ed->line_count++;
    return true;
}

static void vi_delete_line_raw(ViEditor *ed, i32 row) {
    if (row < 0 || row >= ed->line_count) return;
    if (ed->line_count <= 1) {
        ed->lines[0][0] = 0;
        return;
    }
    for (i32 i = row; i + 1 < ed->line_count; i++) {
        psh_memcpy(ed->lines[i], ed->lines[i + 1], VI_MAX_LINE_LEN);
    }
    ed->line_count--;
    ed->lines[ed->line_count][0] = 0;
}

static void vi_do_undo(ViEditor *ed) {
    if (ed->undo_cnt <= 0) {
        vi_set_status(ed, "Already at oldest change", false);
        return;
    }
    u32 grp = ed->undo[ed->undo_cnt - 1].group_id;
    i32 steps = 0;
    while (ed->undo_cnt > 0 && ed->undo[ed->undo_cnt - 1].group_id == grp) {
        ViUndoRec *r = &ed->undo[--ed->undo_cnt];
        if (r->op == VI_UNDO_EDIT_LINE) {
            if (r->row >= 0 && r->row < ed->line_count) {
                psh_copy_lim(ed->lines[r->row], r->text, VI_MAX_LINE_LEN);
            }
        } else if (r->op == VI_UNDO_INSERT_LINE) {
            vi_delete_line_raw(ed, r->row);
        } else if (r->op == VI_UNDO_DELETE_LINE) {
            if (r->was_last_line && ed->line_count == 1 && r->row == 0) {
                psh_copy_lim(ed->lines[0], r->text, VI_MAX_LINE_LEN);
            } else {
                (void)vi_insert_line_raw(ed, r->row, r->text);
            }
        }
        ed->cur_row = r->cur_row;
        ed->cur_col = r->cur_col;
        steps++;
    }
    ed->dirty = (ed->undo_cnt != ed->saved_undo_cnt);
    vi_clamp_cursor(ed);
    vi_set_status_fmt(ed, "Undid ", steps, steps == 1 ? " change" : " changes", false);
}

static bool vi_check_writable(ViEditor *ed) {
    if (ed->readonly) {
        vi_set_status(ed, "W10: Warning: Read-only file", true);
        return false;
    }
    return true;
}

/* ==================== Init / Open / Save ==================== */

void vi_init(ViEditor *ed, PosixShell *sh, bool readonly) {
    psh_memset(ed, 0, sizeof(*ed));
    ed->sh = sh;
    ed->line_count = 1;
    ed->view_rows = 20;
    ed->view_cols = 80;
    ed->mode = VI_MODE_NORMAL;
    ed->readonly = readonly;
    ed->show_numbers = true;
    ed->autoindent = true;
    ed->ignorecase = false;
    ed->tabstop = 4;
    ed->undo_group = 1;
    vi_set_status(ed, readonly ? "[RO] Ready (:q to quit)" : "Ready (i=insert, :wq=save&quit, :help)", false);
}

bool vi_open(ViEditor *ed, const char *path) {
    ed->line_count = 1;
    ed->lines[0][0] = 0;
    ed->cur_row = 0;
    ed->cur_col = 0;
    ed->top_row = 0;
    ed->dirty = false;
    ed->undo_cnt = 0;
    ed->saved_undo_cnt = 0;

    if (!path || !path[0]) {
        ed->filepath[0] = 0;
        vi_set_status(ed, "[No Name]", false);
        return true;
    }

    char abs_p[PSH_MAX_PATH];
    psh_resolve_path(ed->sh, path, abs_p, sizeof(abs_p));
    psh_copy_lim(ed->filepath, abs_p, sizeof(ed->filepath));

    if (psh_is_mnt_path(abs_p, NULL, NULL) || psh_strncmp(abs_p, "/dev", 4) == 0) {
        ed->readonly = true;
    }

    PshBuf *tmp = &ed->sh->cmd_tmp_c;
    psh_buf_reset(tmp);
    i64 got = psh_vfs_read(ed->sh, abs_p, tmp->data, PSH_IO_CAP);
    if (got < 0) {
        vi_set_status(ed, ed->readonly ? "[New File, RO]" : "[New File]", false);
        return true;
    }
    tmp->len = (usize)got;

    ed->line_count = 0;
    usize pos = 0;
    while (pos < tmp->len && ed->line_count < VI_MAX_LINES) {
        char *dst = ed->lines[ed->line_count];
        usize col = 0;
        while (pos < tmp->len && tmp->data[pos] != '\n') {
            char c = tmp->data[pos++];
            if (c == '\r') continue;
            if (col + 1 < VI_MAX_LINE_LEN) dst[col++] = c;
        }
        dst[col] = 0;
        ed->line_count++;
        if (pos < tmp->len && tmp->data[pos] == '\n') pos++;
    }
    if (ed->line_count == 0) {
        ed->line_count = 1;
        ed->lines[0][0] = 0;
    }

    char msg[128];
    msg[0] = '"'; msg[1] = 0;
    psh_cat_lim(msg, abs_p, sizeof(msg));
    psh_cat_lim(msg, ed->readonly ? "\" [RO] " : "\" ", sizeof(msg));
    char nb[24]; psh_fmt_i64(nb, sizeof(nb), ed->line_count);
    psh_cat_lim(msg, nb, sizeof(msg));
    psh_cat_lim(msg, "L", sizeof(msg));
    vi_set_status(ed, msg, false);
    return true;
}

bool vi_save(ViEditor *ed, const char *path_opt) {
    char target[PSH_MAX_PATH];
    if (path_opt && path_opt[0]) {
        psh_resolve_path(ed->sh, path_opt, target, sizeof(target));
    } else if (ed->filepath[0]) {
        psh_copy_lim(target, ed->filepath, sizeof(target));
    } else {
        vi_set_status(ed, "E32: No file name", true);
        return false;
    }

    if (psh_is_mnt_path(target, NULL, NULL) || psh_strncmp(target, "/dev", 4) == 0) {
        vi_set_status(ed, "Read-only file system", true);
        return false;
    }

    PshBuf *out = &ed->sh->cmd_tmp_c;
    psh_buf_reset(out);
    for (i32 i = 0; i < ed->line_count; i++) {
        psh_buf_puts(out, ed->lines[i]);
        psh_buf_putc(out, '\n');
    }
    if (out->trunc) {
        vi_set_status(ed, "E512: File exceeds 8 KiB RAMFS limit", true);
        return false;
    }

    PshBuf *err_b = &ed->sh->cmd_tmp_b;
    psh_buf_reset(err_b);
    i64 rc = psh_vfs_write(ed->sh, target, out->data, out->len, false, err_b);
    if (rc < 0) {
        vi_set_status(ed, err_b->len > 0 ? err_b->data : "E212: Cannot write file", true);
        return false;
    }

    psh_copy_lim(ed->filepath, target, sizeof(ed->filepath));
    ed->dirty = false;
    ed->saved_undo_cnt = ed->undo_cnt;
    ed->readonly = false;
    char msg[128];
    msg[0] = '"'; msg[1] = 0;
    psh_cat_lim(msg, target, sizeof(msg));
    psh_cat_lim(msg, "\" ", sizeof(msg));
    char nb[24]; psh_fmt_i64(nb, sizeof(nb), ed->line_count);
    psh_cat_lim(msg, nb, sizeof(msg));
    psh_cat_lim(msg, "L, ", sizeof(msg));
    psh_fmt_u64(nb, sizeof(nb), out->len);
    psh_cat_lim(msg, nb, sizeof(msg));
    psh_cat_lim(msg, "B written", sizeof(msg));
    vi_set_status(ed, msg, false);
    return true;
}

/* ==================== Visual Selection ==================== */

bool vi_cell_selected(const ViEditor *ed, i32 row, i32 col) {
    if (ed->mode == VI_MODE_VISUAL_LINE) {
        i32 r0 = ed->vis_anchor_row, r1 = ed->cur_row;
        if (r0 > r1) { i32 t = r0; r0 = r1; r1 = t; }
        return row >= r0 && row <= r1;
    }
    if (ed->mode == VI_MODE_VISUAL) {
        i32 r0 = ed->vis_anchor_row, c0 = ed->vis_anchor_col;
        i32 r1 = ed->cur_row, c1 = ed->cur_col;
        if (r0 > r1 || (r0 == r1 && c0 > c1)) {
            i32 tr = r0; r0 = r1; r1 = tr;
            i32 tc = c0; c0 = c1; c1 = tc;
        }
        if (row < r0 || row > r1) return false;
        if (r0 == r1) return col >= c0 && col <= c1;
        if (row == r0) return col >= c0;
        if (row == r1) return col <= c1;
        return true;
    }
    return false;
}

/* ==================== Line & Char Edit Helpers ==================== */

static bool vi_ins_char_at(ViEditor *ed, i32 row, i32 col, char ch) {
    char *s = ed->lines[row];
    i32 len = (i32)psh_strlen(s);
    if (len + 1 >= VI_MAX_LINE_LEN) return false;
    if (col < 0) col = 0;
    if (col > len) col = len;
    for (i32 i = len; i >= col; i--) s[i + 1] = s[i];
    s[col] = ch;
    ed->dirty = true;
    return true;
}

static void vi_del_char_at(ViEditor *ed, i32 row, i32 col) {
    char *s = ed->lines[row];
    i32 len = (i32)psh_strlen(s);
    if (col < 0 || col >= len) return;
    for (i32 i = col; i < len; i++) s[i] = s[i + 1];
    ed->dirty = true;
}

static bool is_wch(char c) { return psh_isalnum(c) || c == '_'; }

static void vi_motion_word_fwd(ViEditor *ed, bool big) {
    const char *s = ed->lines[ed->cur_row];
    i32 len = (i32)psh_strlen(s);
    i32 c = ed->cur_col;
    if (c >= len) {
        if (ed->cur_row + 1 < ed->line_count) { ed->cur_row++; ed->cur_col = 0; }
        return;
    }
    if (big) {
        while (c < len && !psh_isspace(s[c])) c++;
    } else if (is_wch(s[c])) {
        while (c < len && is_wch(s[c])) c++;
    } else if (!psh_isspace(s[c])) {
        while (c < len && !is_wch(s[c]) && !psh_isspace(s[c])) c++;
    }
    while (c < len && psh_isspace(s[c])) c++;
    if (c >= len && ed->cur_row + 1 < ed->line_count) {
        ed->cur_row++; ed->cur_col = 0;
        s = ed->lines[ed->cur_row];
        while (s[ed->cur_col] && psh_isspace(s[ed->cur_col])) ed->cur_col++;
    } else {
        ed->cur_col = c;
    }
}

static void vi_motion_word_back(ViEditor *ed, bool big) {
    i32 r = ed->cur_row, c = ed->cur_col;
    if (c == 0) {
        if (r == 0) return;
        r--; c = vi_line_len(ed, r);
    }
    const char *s = ed->lines[r];
    if (c > 0) c--;
    while (c > 0 && psh_isspace(s[c])) c--;
    if (big) {
        while (c > 0 && !psh_isspace(s[c - 1])) c--;
    } else if (is_wch(s[c])) {
        while (c > 0 && is_wch(s[c - 1])) c--;
    } else {
        while (c > 0 && !is_wch(s[c - 1]) && !psh_isspace(s[c - 1])) c--;
    }
    ed->cur_row = r;
    ed->cur_col = c;
}

static void vi_motion_word_end(ViEditor *ed, bool big) {
    const char *s = ed->lines[ed->cur_row];
    i32 len = (i32)psh_strlen(s);
    i32 c = ed->cur_col;
    if (c + 1 >= len) {
        if (ed->cur_row + 1 >= ed->line_count) return;
        ed->cur_row++; s = ed->lines[ed->cur_row]; len = (i32)psh_strlen(s); c = 0;
    } else c++;
    while (c < len && psh_isspace(s[c])) c++;
    if (big) {
        while (c + 1 < len && !psh_isspace(s[c + 1])) c++;
    } else if (c < len && is_wch(s[c])) {
        while (c + 1 < len && is_wch(s[c + 1])) c++;
    } else {
        while (c + 1 < len && !is_wch(s[c + 1]) && !psh_isspace(s[c + 1])) c++;
    }
    ed->cur_col = c;
}

static void vi_motion_first_nonblank(ViEditor *ed) {
    const char *s = ed->lines[ed->cur_row];
    i32 c = 0;
    while (s[c] == ' ' || s[c] == '\t') c++;
    ed->cur_col = c;
}

static bool vi_find_char(ViEditor *ed, char ch, i32 dir, bool till) {
    const char *s = ed->lines[ed->cur_row];
    i32 len = (i32)psh_strlen(s);
    i32 c = ed->cur_col + dir;
    while (c >= 0 && c < len) {
        if (s[c] == ch) {
            ed->cur_col = till ? (c - dir) : c;
            return true;
        }
        c += dir;
    }
    return false;
}

static void vi_match_bracket(ViEditor *ed) {
    const char *s = ed->lines[ed->cur_row];
    char ch = s[ed->cur_col];
    char open = 0, close = 0;
    i32 dir = 0;
    if (ch == '(') { open = '('; close = ')'; dir = 1; }
    else if (ch == ')') { open = ')'; close = '('; dir = -1; }
    else if (ch == '{') { open = '{'; close = '}'; dir = 1; }
    else if (ch == '}') { open = '}'; close = '{'; dir = -1; }
    else if (ch == '[') { open = '['; close = ']'; dir = 1; }
    else if (ch == ']') { open = ']'; close = '['; dir = -1; }
    else return;
    i32 r = ed->cur_row, c = ed->cur_col, depth = 0;
    while (r >= 0 && r < ed->line_count) {
        i32 len = vi_line_len(ed, r);
        while (c >= 0 && c < len) {
            char cur = ed->lines[r][c];
            if (cur == open) depth++;
            else if (cur == close) {
                depth--;
                if (depth == 0) { ed->cur_row = r; ed->cur_col = c; return; }
            }
            c += dir;
        }
        r += dir;
        if (r >= 0 && r < ed->line_count) c = (dir > 0) ? 0 : (vi_line_len(ed, r) - 1);
    }
}

/* ==================== Search ==================== */

static bool vi_search_next(ViEditor *ed, bool reverse) {
    if (!ed->search_pat[0]) {
        vi_set_status(ed, "E35: No previous search pattern", true);
        return false;
    }
    bool back = reverse ? !ed->search_back : ed->search_back;
    i32 dir = back ? -1 : 1;
    for (i32 step = 0; step <= ed->line_count; step++) {
        i32 r = (ed->cur_row + dir * step + ed->line_count * 2) % ed->line_count;
        const char *line = ed->lines[r];
        usize len = psh_strlen(line);
        if (dir > 0) {
            usize start = (step == 0) ? (usize)(ed->cur_col + 1) : 0;
            if (start >= len) continue;
            usize ms = 0, ml = 0;
            if (psh_regex_search(ed->search_pat, line + start, len - start,
                                 ed->ignorecase, false, false, false, &ms, &ml)) {
                i32 col = (i32)(start + ms);
                if (step == ed->line_count && col > ed->cur_col) continue;
                ed->cur_row = r;
                ed->cur_col = col;
                vi_set_status(ed, "/", false);
                psh_cat_lim(ed->status_msg, ed->search_pat, sizeof(ed->status_msg));
                return true;
            }
        } else {
            i32 limit = (step == 0) ? ed->cur_col : (i32)len;
            usize pos = 0, ms = 0, ml = 0;
            i32 best = -1;
            while (pos < len) {
                if (!psh_regex_search(ed->search_pat, line + pos, len - pos,
                                      ed->ignorecase, false, false, false, &ms, &ml)) break;
                i32 col = (i32)(pos + ms);
                if (col < limit) best = col;
                else break;
                pos += ms + (ml > 0 ? ml : 1);
            }
            if (best >= 0) {
                ed->cur_row = r;
                ed->cur_col = best;
                vi_set_status(ed, "?", false);
                psh_cat_lim(ed->status_msg, ed->search_pat, sizeof(ed->status_msg));
                return true;
            }
        }
    }
    vi_set_status(ed, "Pattern not found", true);
    return false;
}

/* ==================== Yank / Delete / Paste ==================== */

static void vi_sync_yank_to_clip(ViEditor *ed) {
    if (!ed || !ed->sh || !ed->sh->ops.clip_set || ed->yank_count <= 0) return;
    PshBuf *b = &ed->sh->cmd_tmp_a;
    b->len = 0; b->trunc = false; b->data[0] = 0;
    for (i32 i = 0; i < ed->yank_count; i++) {
        if (i > 0) psh_buf_putc(b, '\n');
        psh_buf_puts(b, ed->yank_lines[i]);
    }
    if (ed->yank_linewise) psh_buf_putc(b, '\n');
    if (b->len > 0) {
        (void)ed->sh->ops.clip_set(ed->sh->ops.ctx, b->data, b->len, "text/plain", 0U);
    }
}

static void vi_yank_range(ViEditor *ed, i32 r0, i32 r1, bool linewise) {
    if (r0 < 0) r0 = 0;
    if (r1 >= ed->line_count) r1 = ed->line_count - 1;
    if (r1 < r0) return;
    ed->yank_count = 0;
    ed->yank_linewise = linewise;
    for (i32 r = r0; r <= r1 && ed->yank_count < VI_YANK_MAX; r++) {
        psh_copy_lim(ed->yank_lines[ed->yank_count++], ed->lines[r], VI_MAX_LINE_LEN);
    }
    vi_sync_yank_to_clip(ed);
}

static void vi_delete_lines(ViEditor *ed, i32 r0, i32 count) {
    if (!vi_check_writable(ed)) return;
    if (count < 1) count = 1;
    if (r0 + count > ed->line_count) count = ed->line_count - r0;
    vi_yank_range(ed, r0, r0 + count - 1, true);
    vi_undo_new_group(ed);
    for (i32 i = 0; i < count; i++) {
        vi_undo_push(ed, VI_UNDO_DELETE_LINE, r0, ed->lines[r0]);
        vi_delete_line_raw(ed, r0);
    }
    ed->dirty = true;
    ed->cur_row = r0;
    vi_clamp_cursor(ed);
    vi_set_status_fmt(ed, "", count, count == 1 ? " line deleted" : " lines deleted", false);
}

static void vi_paste(ViEditor *ed, bool before) {
    if (!vi_check_writable(ed)) return;
    if (ed->yank_count <= 0) {
        if (!ed->sh || !ed->sh->ops.clip_get) return;
        PshBuf *b = &ed->sh->cmd_tmp_a;
        u32 flags = 0U, seq = 0U;
        char mime[OLIVE_CLIP_MIME_MAX];
        i64 n = ed->sh->ops.clip_get(ed->sh->ops.ctx, 0U, b->data, sizeof(b->data),
                                     mime, sizeof(mime), &flags, &seq);
        if (n <= 0) return;
        ed->yank_count = 0;
        ed->yank_linewise = (n > 0 && b->data[n - 1] == '\n');
        usize p = 0;
        while (p < (usize)n && ed->yank_count < VI_YANK_MAX) {
            usize s = p;
            while (p < (usize)n && b->data[p] != '\n') p++;
            usize l = p - s;
            if (l >= VI_MAX_LINE_LEN) l = VI_MAX_LINE_LEN - 1;
            psh_memcpy(ed->yank_lines[ed->yank_count], b->data + s, l);
            ed->yank_lines[ed->yank_count][l] = 0;
            ed->yank_count++;
            if (p < (usize)n && b->data[p] == '\n') p++;
        }
        if (flags & OLIVE_CLIP_FLAG_SENSITIVE) clip_scrub_mem(b->data, (usize)n);
        if (ed->yank_count <= 0) return;
    }
    vi_undo_new_group(ed);
    if (ed->yank_linewise) {
        i32 at = before ? ed->cur_row : (ed->cur_row + 1);
        for (i32 i = 0; i < ed->yank_count; i++) {
            if (!vi_insert_line_raw(ed, at + i, ed->yank_lines[i])) break;
            vi_undo_push(ed, VI_UNDO_INSERT_LINE, at + i, ed->yank_lines[i]);
        }
        ed->cur_row = at;
        ed->cur_col = 0;
        ed->dirty = true;
    } else {
        vi_undo_push(ed, VI_UNDO_EDIT_LINE, ed->cur_row, ed->lines[ed->cur_row]);
        i32 col = before ? ed->cur_col : (ed->cur_col + 1);
        i32 len = vi_line_len(ed, ed->cur_row);
        if (col > len) col = len;
        const char *ys = ed->yank_lines[0];
        for (usize i = 0; ys[i]; i++) vi_ins_char_at(ed, ed->cur_row, col + (i32)i, ys[i]);
        ed->cur_col = col;
    }
    vi_clamp_cursor(ed);
}

static void vi_shift_line(ViEditor *ed, i32 row, bool right) {
    if (!vi_check_writable(ed)) return;
    vi_undo_push(ed, VI_UNDO_EDIT_LINE, row, ed->lines[row]);
    if (right) {
        for (i32 i = 0; i < ed->tabstop; i++) vi_ins_char_at(ed, row, 0, ' ');
    } else {
        for (i32 i = 0; i < ed->tabstop; i++) {
            if (ed->lines[row][0] == ' ') vi_del_char_at(ed, row, 0);
            else if (ed->lines[row][0] == '\t') { vi_del_char_at(ed, row, 0); break; }
            else break;
        }
    }
    ed->dirty = true;
}

static void vi_join_lines(ViEditor *ed) {
    if (!vi_check_writable(ed) || ed->cur_row + 1 >= ed->line_count) return;
    vi_undo_new_group(ed);
    vi_undo_push(ed, VI_UNDO_EDIT_LINE, ed->cur_row, ed->lines[ed->cur_row]);
    vi_undo_push(ed, VI_UNDO_DELETE_LINE, ed->cur_row + 1, ed->lines[ed->cur_row + 1]);
    char *cur = ed->lines[ed->cur_row];
    const char *nxt = ed->lines[ed->cur_row + 1];
    while (*nxt == ' ' || *nxt == '\t') nxt++;
    usize cl = psh_strlen(cur);
    if (cl > 0 && cur[cl - 1] != ' ' && nxt[0] != 0) psh_cat_lim(cur, " ", VI_MAX_LINE_LEN);
    psh_cat_lim(cur, nxt, VI_MAX_LINE_LEN);
    vi_delete_line_raw(ed, ed->cur_row + 1);
    ed->dirty = true;
}

/* ==================== Ex Command Engine ==================== */

static i32 vi_subst_range(ViEditor *ed, i32 r0, i32 r1, const char *args) {
    if (!args || !args[0]) return 0;
    char delim = args[0];
    const char *p = args + 1;
    char pat[64], rep[64];
    usize pp = 0, rp = 0;
    while (*p && *p != delim && pp + 1 < sizeof(pat)) {
        if (*p == '\\' && p[1] == delim) p++;
        pat[pp++] = *p++;
    }
    pat[pp] = 0;
    if (*p == delim) p++;
    while (*p && *p != delim && rp + 1 < sizeof(rep)) {
        if (*p == '\\' && p[1] == delim) p++;
        rep[rp++] = *p++;
    }
    rep[rp] = 0;
    if (*p == delim) p++;
    bool global = false, icase = ed->ignorecase;
    while (*p) {
        if (*p == 'g') global = true;
        else if (*p == 'i') icase = true;
        p++;
    }
    if (!pat[0]) return 0;

    i32 hits = 0;
    vi_undo_new_group(ed);
    char nbuf[VI_MAX_LINE_LEN];
    for (i32 r = r0; r <= r1 && r < ed->line_count; r++) {
        const char *src = ed->lines[r];
        usize slen = psh_strlen(src);
        usize cur = 0, np = 0;
        bool changed = false;
        while (cur <= slen) {
            usize ms = 0, ml = 0;
            if (!psh_regex_search(pat, src + cur, slen - cur, icase, false, false, false, &ms, &ml)) {
                while (cur < slen && np + 1 < sizeof(nbuf)) nbuf[np++] = src[cur++];
                break;
            }
            changed = true;
            hits++;
            for (usize k = 0; k < ms && np + 1 < sizeof(nbuf); k++) nbuf[np++] = src[cur + k];
            for (usize k = 0; rep[k] && np + 1 < sizeof(nbuf); k++) {
                if (rep[k] == '&') {
                    for (usize m = 0; m < ml && np + 1 < sizeof(nbuf); m++) nbuf[np++] = src[cur + ms + m];
                } else nbuf[np++] = rep[k];
            }
            cur += ms + ml;
            if (ml == 0) {
                if (cur < slen && np + 1 < sizeof(nbuf)) nbuf[np++] = src[cur++];
                else break;
            }
            if (!global) {
                while (cur < slen && np + 1 < sizeof(nbuf)) nbuf[np++] = src[cur++];
                break;
            }
        }
        nbuf[np] = 0;
        if (changed) {
            vi_undo_push(ed, VI_UNDO_EDIT_LINE, r, src);
            psh_copy_lim(ed->lines[r], nbuf, VI_MAX_LINE_LEN);
            ed->dirty = true;
        }
    }
    return hits;
}

bool vi_exec_ex(ViEditor *ed, const char *raw) {
    if (!ed || !raw) return false;
    while (*raw == ':' || *raw == ' ' || *raw == '\t') raw++;
    if (!*raw) return true;

    /* Parse optional range: %, $, N, N,M */
    i32 r0 = -1, r1 = -1;
    const char *p = raw;
    if (*p == '%') {
        r0 = 0; r1 = ed->line_count - 1; p++;
    } else if (*p == '$') {
        r0 = r1 = ed->line_count - 1; p++;
    } else if (psh_isdigit(*p)) {
        i32 n = 0;
        while (psh_isdigit(*p) && n < VI_MAX_LINES * 2) { n = n * 10 + (*p - '0'); p++; }
        r0 = r1 = (n > 0 ? n - 1 : 0);
        if (*p == ',') {
            p++;
            if (*p == '$') { r1 = ed->line_count - 1; p++; }
            else if (psh_isdigit(*p)) {
                i32 m = 0;
                while (psh_isdigit(*p) && m < VI_MAX_LINES * 2) { m = m * 10 + (*p - '0'); p++; }
                r1 = (m > 0 ? m - 1 : 0);
            }
        }
    }
    if (*p == 0 && r0 >= 0) {
        if (r0 >= ed->line_count) r0 = ed->line_count - 1;
        ed->cur_row = r0; ed->cur_col = 0; vi_clamp_cursor(ed);
        return true;
    }

    while (*p == ' ' || *p == '\t') p++;

    /* Split verb and argument (allow non-alpha delimiters after :s, e.g. :s#a#b#) */
    char verb[32]; usize vp = 0;
    while (*p && !psh_isspace(*p) && vp + 1 < sizeof(verb)) {
        if (vp == 1 && verb[0] == 's' && !psh_isalnum(*p) && *p != '!') break;
        if (*p == '/') break;
        verb[vp++] = *p++;
    }
    verb[vp] = 0;
    while (*p == ' ' || *p == '\t') p++;
    const char *arg = p;
    if (r0 >= 0 && r1 >= 0 && r0 > r1) { i32 t = r0; r0 = r1; r1 = t; }

    if (psh_strcmp(verb, "q") == 0) {
        if (ed->dirty) { vi_set_status(ed, "E37: No write since last change (use :q! to override)", true); return false; }
        ed->quit_requested = true; return true;
    }
    if (psh_strcmp(verb, "q!") == 0) { ed->quit_requested = true; return true; }
    if (psh_strcmp(verb, "w") == 0) return vi_save(ed, arg);
    if (psh_strcmp(verb, "wq") == 0 || psh_strcmp(verb, "x") == 0) {
        if (psh_strcmp(verb, "x") == 0 && !ed->dirty) { ed->quit_requested = true; return true; }
        if (!vi_save(ed, arg)) return false;
        ed->quit_requested = true;
        return true;
    }
    if (psh_strcmp(verb, "wq!") == 0) {
        if (!vi_save(ed, arg)) return false;
        ed->quit_requested = true;
        return true;
    }
    if (psh_strcmp(verb, "e!") == 0) return vi_open(ed, arg[0] ? arg : ed->filepath);
    if (psh_strcmp(verb, "e") == 0) {
        if (ed->dirty) { vi_set_status(ed, "E37: Unsaved changes (use :e! to discard)", true); return false; }
        return vi_open(ed, arg);
    }
    if (psh_strcmp(verb, "d") == 0) {
        if (r0 < 0) { r0 = r1 = ed->cur_row; }
        if (r0 >= ed->line_count) r0 = ed->line_count - 1;
        if (r1 >= ed->line_count) r1 = ed->line_count - 1;
        vi_delete_lines(ed, r0, r1 - r0 + 1);
        return true;
    }
    if (psh_strcmp(verb, "s") == 0) {
        if (!vi_check_writable(ed)) return false;
        if (r0 < 0) { r0 = r1 = ed->cur_row; }
        i32 hits = vi_subst_range(ed, r0, r1, arg);
        vi_clamp_cursor(ed);
        vi_set_status_fmt(ed, "Substituted ", hits, hits == 1 ? " match" : " matches", false);
        return true;
    }
    if (psh_strcmp(verb, "a") == 0) {
        if (!vi_check_writable(ed)) return false;
        vi_undo_new_group(ed);
        if (ed->line_count == 1 && ed->lines[0][0] == 0) {
            vi_undo_push(ed, VI_UNDO_EDIT_LINE, 0, ed->lines[0]);
            psh_copy_lim(ed->lines[0], arg, VI_MAX_LINE_LEN);
            ed->cur_row = 0;
        } else {
            i32 at = (r0 >= 0 ? r0 : ed->cur_row) + 1;
            if (at < 0) at = 0;
            if (at > ed->line_count) at = ed->line_count;
            if (vi_insert_line_raw(ed, at, arg)) {
                vi_undo_push(ed, VI_UNDO_INSERT_LINE, at, arg);
                ed->cur_row = at;
            }
        }
        ed->dirty = true;
        vi_clamp_cursor(ed);
        return true;
    }
    if (psh_strcmp(verb, "i") == 0) {
        if (!vi_check_writable(ed)) return false;
        vi_undo_new_group(ed);
        i32 at = (r0 >= 0 ? r0 : ed->cur_row);
        if (at < 0) at = 0;
        if (at > ed->line_count) at = ed->line_count;
        if (vi_insert_line_raw(ed, at, arg)) {
            vi_undo_push(ed, VI_UNDO_INSERT_LINE, at, arg);
            ed->cur_row = at;
            ed->dirty = true;
        }
        vi_clamp_cursor(ed);
        return true;
    }
    if (psh_strcmp(verb, "r") == 0 && arg[0]) {
        if (!vi_check_writable(ed)) return false;
        char abs_p[PSH_MAX_PATH]; psh_resolve_path(ed->sh, arg, abs_p, sizeof(abs_p));
        i64 got = psh_vfs_read(ed->sh, abs_p, ed->sh->cmd_tmp_c.data, PSH_IO_CAP);
        if (got < 0) { vi_set_status(ed, "E484: Cannot open file", true); return false; }
        vi_undo_new_group(ed);
        i32 at = ed->cur_row + 1; usize pos = 0;
        while (pos < (usize)got && ed->line_count < VI_MAX_LINES) {
            char lb[VI_MAX_LINE_LEN]; usize lp = 0;
            while (pos < (usize)got && ed->sh->cmd_tmp_c.data[pos] != '\n') {
                char c = ed->sh->cmd_tmp_c.data[pos++];
                if (c != '\r' && lp + 1 < sizeof(lb)) lb[lp++] = c;
            }
            lb[lp] = 0;
            if (pos < (usize)got && ed->sh->cmd_tmp_c.data[pos] == '\n') pos++;
            if (vi_insert_line_raw(ed, at, lb)) {
                vi_undo_push(ed, VI_UNDO_INSERT_LINE, at, lb);
                at++;
            }
        }
        ed->dirty = true;
        vi_set_status(ed, "Read file into buffer", false);
        return true;
    }
    if (psh_strcmp(verb, "set") == 0) {
        if (!arg[0]) vi_set_status(ed, ed->show_numbers ? "nu" : "nonu", false);
        else if (psh_strcmp(arg, "nu") == 0 || psh_strcmp(arg, "number") == 0) ed->show_numbers = true;
        else if (psh_strcmp(arg, "nonu") == 0 || psh_strcmp(arg, "nonumber") == 0) ed->show_numbers = false;
        else if (psh_strcmp(arg, "ic") == 0 || psh_strcmp(arg, "ignorecase") == 0) ed->ignorecase = true;
        else if (psh_strcmp(arg, "noic") == 0 || psh_strcmp(arg, "noignorecase") == 0) ed->ignorecase = false;
        else if (psh_strcmp(arg, "ai") == 0) ed->autoindent = true;
        else if (psh_strcmp(arg, "noai") == 0) ed->autoindent = false;
        return true;
    }
    if (psh_strcmp(verb, "help") == 0) {
        vi_set_status(ed, "i=ins Esc=norm v=vis /=srch :w :q :q! :wq :%s/a/b/g u=undo dd yy p", false);
        return true;
    }

    vi_set_status(ed, "E492: Not an editor command", true);
    return false;
}

/* ==================== Keyboard State Machine ==================== */

static void handle_insert_key(ViEditor *ed, u32 key, u32 mods) {
    if ((mods & OLIVE_MOD_CTRL) && (key == 'c' || key == 'C' || key == '[')) {
        key = OLIVE_KEY_ESC;
    } else if (mods & OLIVE_MOD_CTRL) {
        return;
    }
    if (key == OLIVE_KEY_ESC) {
        ed->mode = VI_MODE_NORMAL;
        if (ed->cur_col > 0) ed->cur_col--;
        vi_clamp_cursor(ed);
        return;
    }
    if (key == OLIVE_KEY_UP)    { ed->cur_row--; vi_clamp_cursor(ed); return; }
    if (key == OLIVE_KEY_DOWN)  { ed->cur_row++; vi_clamp_cursor(ed); return; }
    if (key == OLIVE_KEY_LEFT)  { ed->cur_col--; vi_clamp_cursor(ed); return; }
    if (key == OLIVE_KEY_RIGHT) { ed->cur_col++; vi_clamp_cursor(ed); return; }
    if (key == OLIVE_KEY_HOME)  { ed->cur_col = 0; return; }
    if (key == OLIVE_KEY_END)   { ed->cur_col = vi_line_len(ed, ed->cur_row); return; }

    if (key == '\n' || key == '\r') {
        if (ed->line_count >= VI_MAX_LINES) return;
        vi_undo_push(ed, VI_UNDO_EDIT_LINE, ed->cur_row, ed->lines[ed->cur_row]);
        char indent[32]; usize ip = 0;
        if (ed->autoindent) {
            while (ed->lines[ed->cur_row][ip] == ' ' && ip + 1 < sizeof(indent)) {
                indent[ip] = ' '; ip++;
            }
        }
        indent[ip] = 0;
        char tail[VI_MAX_LINE_LEN];
        psh_copy_lim(tail, ed->lines[ed->cur_row] + ed->cur_col, sizeof(tail));
        ed->lines[ed->cur_row][ed->cur_col] = 0;
        char next_line[VI_MAX_LINE_LEN];
        psh_copy_lim(next_line, indent, sizeof(next_line));
        psh_cat_lim(next_line, tail, sizeof(next_line));
        (void)vi_insert_line_raw(ed, ed->cur_row + 1, next_line);
        vi_undo_push(ed, VI_UNDO_INSERT_LINE, ed->cur_row + 1, next_line);
        ed->cur_row++;
        ed->cur_col = (i32)ip;
        ed->dirty = true;
        return;
    }
    if (key == '\b' || key == 127) {
        if (ed->cur_col > 0) {
            vi_del_char_at(ed, ed->cur_row, ed->cur_col - 1);
            ed->cur_col--;
        } else if (ed->cur_row > 0) {
            vi_undo_push(ed, VI_UNDO_EDIT_LINE, ed->cur_row - 1, ed->lines[ed->cur_row - 1]);
            vi_undo_push(ed, VI_UNDO_DELETE_LINE, ed->cur_row, ed->lines[ed->cur_row]);
            i32 prev_len = vi_line_len(ed, ed->cur_row - 1);
            psh_cat_lim(ed->lines[ed->cur_row - 1], ed->lines[ed->cur_row], VI_MAX_LINE_LEN);
            vi_delete_line_raw(ed, ed->cur_row);
            ed->cur_row--;
            ed->cur_col = prev_len;
            ed->dirty = true;
        }
        return;
    }
    if (key == OLIVE_KEY_DELETE) {
        vi_del_char_at(ed, ed->cur_row, ed->cur_col);
        return;
    }
    if (key == '\t') {
        for (i32 i = 0; i < ed->tabstop; i++) {
            if (vi_ins_char_at(ed, ed->cur_row, ed->cur_col, ' ')) ed->cur_col++;
        }
        return;
    }
    if ((mods & OLIVE_MOD_CTRL) && (mods & OLIVE_MOD_SHIFT) && (key == 'v' || key == 'V')) {
        if (ed->sh && ed->sh->ops.clip_get) {
            PshBuf *b = &ed->sh->cmd_tmp_a;
            u32 flags = 0U, seq = 0U;
            char mime[OLIVE_CLIP_MIME_MAX];
            i64 n = ed->sh->ops.clip_get(ed->sh->ops.ctx, 0U, b->data, sizeof(b->data),
                                         mime, sizeof(mime), &flags, &seq);
            if (n > 0) {
                for (i64 i = 0; i < n; i++) {
                    char ch = b->data[i];
                    if (ch == '\r') continue;
                    if (ch == '\n') ch = ' ';
                    if (ch >= 0x20 && ch < 0x7F && vi_ins_char_at(ed, ed->cur_row, ed->cur_col, ch)) {
                        ed->cur_col++;
                    }
                }
                if (flags & OLIVE_CLIP_FLAG_SENSITIVE) clip_scrub_mem(b->data, (usize)n);
            }
        }
        return;
    }
    if (key >= 0x20 && key < 0x7F) {
        if (ed->mode == VI_MODE_REPLACE && ed->cur_col < vi_line_len(ed, ed->cur_row)) {
            ed->lines[ed->cur_row][ed->cur_col++] = (char)key;
            ed->dirty = true;
        } else {
            if (vi_ins_char_at(ed, ed->cur_row, ed->cur_col, (char)key)) ed->cur_col++;
        }
    }
}

static void handle_cmd_key(ViEditor *ed, u32 key, u32 mods) {
    if ((mods & OLIVE_MOD_CTRL) && (key == 'c' || key == 'C' || key == '[')) {
        key = OLIVE_KEY_ESC;
    } else if (mods & OLIVE_MOD_CTRL) {
        return;
    }
    if (key == OLIVE_KEY_ESC) {
        ed->mode = VI_MODE_NORMAL;
        ed->cmd_len = 0;
        ed->cmd_buf[0] = 0;
        return;
    }
    if (key == '\n' || key == '\r') {
        ed->cmd_buf[ed->cmd_len] = 0;
        ViMode was = ed->mode;
        ed->mode = VI_MODE_NORMAL;
        if (was == VI_MODE_COMMAND) {
            (void)vi_exec_ex(ed, ed->cmd_buf);
        } else {
            if (ed->cmd_len > 0) psh_copy_lim(ed->search_pat, ed->cmd_buf, sizeof(ed->search_pat));
            (void)vi_search_next(ed, false);
        }
        ed->cmd_len = 0;
        ed->cmd_buf[0] = 0;
        return;
    }
    if (key == '\b' || key == 127) {
        if (ed->cmd_len > 0) ed->cmd_buf[--ed->cmd_len] = 0;
        else ed->mode = VI_MODE_NORMAL;
        return;
    }
    if (key >= 0x20 && key < 0x7F && ed->cmd_len + 1 < VI_CMD_MAX) {
        ed->cmd_buf[ed->cmd_len++] = (char)key;
        ed->cmd_buf[ed->cmd_len] = 0;
    }
}

static void handle_visual_op(ViEditor *ed, char op) {
    i32 r0 = ed->vis_anchor_row, c0 = ed->vis_anchor_col;
    i32 r1 = ed->cur_row, c1 = ed->cur_col;
    if (r0 > r1 || (r0 == r1 && c0 > c1)) {
        i32 tr = r0; r0 = r1; r1 = tr;
        i32 tc = c0; c0 = c1; c1 = tc;
    }
    if (ed->mode == VI_MODE_VISUAL && (op == 'y' || op == 'd' || op == 'c')) {
        if (op == 'y') {
            ed->yank_count = 0;
            ed->yank_linewise = false;
            for (i32 r = r0; r <= r1 && ed->yank_count < VI_YANK_MAX; r++) {
                i32 len = vi_line_len(ed, r);
                i32 s = (r == r0) ? c0 : 0;
                i32 e = (r == r1) ? (c1 + 1) : len;
                if (s < 0) s = 0;
                if (s > len) s = len;
                if (e > len) e = len;
                if (e < s) e = s;
                usize n = (usize)(e - s);
                if (n >= VI_MAX_LINE_LEN) n = VI_MAX_LINE_LEN - 1;
                psh_memcpy(ed->yank_lines[ed->yank_count], ed->lines[r] + s, n);
                ed->yank_lines[ed->yank_count][n] = 0;
                ed->yank_count++;
            }
            vi_sync_yank_to_clip(ed);
            vi_set_status(ed, "Selection yanked", false);
        } else if (vi_check_writable(ed)) {
            vi_undo_new_group(ed);
            if (r0 == r1) {
                vi_undo_push(ed, VI_UNDO_EDIT_LINE, r0, ed->lines[r0]);
                i32 len = vi_line_len(ed, r0);
                i32 s = c0 < 0 ? 0 : (c0 > len ? len : c0);
                i32 e = (c1 + 1) > len ? len : (c1 + 1);
                if (e < s) e = s;
                for (i32 k = s; k < e; k++) vi_del_char_at(ed, r0, s);
                ed->cur_row = r0; ed->cur_col = s;
            } else {
                vi_undo_push(ed, VI_UNDO_EDIT_LINE, r0, ed->lines[r0]);
                for (i32 r = r0 + 1; r <= r1; r++) vi_undo_push(ed, VI_UNDO_DELETE_LINE, r0 + 1, ed->lines[r]);
                i32 l0 = vi_line_len(ed, r0);
                i32 s0 = c0 < 0 ? 0 : (c0 > l0 ? l0 : c0);
                i32 lr = vi_line_len(ed, r1);
                i32 e1 = (c1 + 1) > lr ? lr : (c1 + 1);
                ed->lines[r0][s0] = 0;
                if (e1 < lr) psh_cat_lim(ed->lines[r0], ed->lines[r1] + e1, VI_MAX_LINE_LEN);
                for (i32 r = r0 + 1; r <= r1; r++) vi_delete_line_raw(ed, r0 + 1);
                ed->cur_row = r0; ed->cur_col = s0;
            }
            ed->dirty = true;
            if (op == 'c') { ed->mode = VI_MODE_INSERT; vi_clamp_cursor(ed); return; }
        }
        ed->mode = VI_MODE_NORMAL;
        vi_clamp_cursor(ed);
        return;
    }
    if (op == 'y') {
        vi_yank_range(ed, r0, r1, true);
        vi_set_status_fmt(ed, "", r1 - r0 + 1, " lines yanked", false);
    } else if (op == 'd' || op == 'c') {
        i32 orig_count = ed->line_count;
        i32 del_n = r1 - r0 + 1;
        vi_delete_lines(ed, r0, del_n);
        if (op == 'c' && !ed->readonly) {
            if (orig_count > del_n) {
                if (vi_insert_line_raw(ed, r0, "")) {
                    vi_undo_push(ed, VI_UNDO_INSERT_LINE, r0, "");
                }
            }
            ed->cur_row = r0; ed->cur_col = 0;
            ed->mode = VI_MODE_INSERT;
            vi_clamp_cursor(ed);
            return;
        }
    } else if (op == '>' || op == '<') {
        vi_undo_new_group(ed);
        for (i32 r = r0; r <= r1; r++) vi_shift_line(ed, r, op == '>');
    }
    ed->mode = VI_MODE_NORMAL;
    vi_clamp_cursor(ed);
}

void vi_handle_key(ViEditor *ed, u32 key, u32 mods) {
    if (!ed) return;
    if (ed->mode == VI_MODE_INSERT || ed->mode == VI_MODE_REPLACE) {
        handle_insert_key(ed, key, mods);
        vi_clamp_cursor(ed);
        vi_ensure_visible(ed, ed->view_rows);
        return;
    }
    if (ed->mode == VI_MODE_COMMAND || ed->mode == VI_MODE_SEARCH) {
        handle_cmd_key(ed, key, mods);
        vi_clamp_cursor(ed);
        vi_ensure_visible(ed, ed->view_rows);
        return;
    }

    if (key == OLIVE_KEY_ESC) {
        ed->mode = VI_MODE_NORMAL;
        ed->pending_op = 0;
        ed->count_prefix = 0;
        return;
    }

    /* Ctrl shortcuts */
    if (mods & OLIVE_MOD_CTRL) {
        i32 half = ed->view_rows > 2 ? ed->view_rows / 2 : 5;
        if (key == 'f' || key == 'F') { ed->cur_row += ed->view_rows; vi_clamp_cursor(ed); vi_ensure_visible(ed, ed->view_rows); return; }
        if (key == 'b' || key == 'B') { ed->cur_row -= ed->view_rows; vi_clamp_cursor(ed); vi_ensure_visible(ed, ed->view_rows); return; }
        if (key == 'd' || key == 'D') { ed->cur_row += half; vi_clamp_cursor(ed); vi_ensure_visible(ed, ed->view_rows); return; }
        if (key == 'u' || key == 'U') { ed->cur_row -= half; vi_clamp_cursor(ed); vi_ensure_visible(ed, ed->view_rows); return; }
        if (key == 'g' || key == 'G') {
            char msg[128]; msg[0] = '"'; msg[1] = 0;
            psh_cat_lim(msg, ed->filepath[0] ? ed->filepath : "[No Name]", sizeof(msg));
            psh_cat_lim(msg, "\" line ", sizeof(msg));
            char nb[16]; psh_fmt_i64(nb, sizeof(nb), ed->cur_row + 1); psh_cat_lim(msg, nb, sizeof(msg));
            psh_cat_lim(msg, " of ", sizeof(msg));
            psh_fmt_i64(nb, sizeof(nb), ed->line_count); psh_cat_lim(msg, nb, sizeof(msg));
            vi_set_status(ed, msg, false);
            return;
        }
    }

    /* Pending two-key operator */
    if (ed->pending_op) {
        char op = ed->pending_op;
        i32 cnt = ed->count_prefix > 0 ? ed->count_prefix : 1;
        ed->pending_op = 0;
        ed->count_prefix = 0;

        if (op == 'r' && key >= 0x20 && key < 0x7F) {
            if (vi_check_writable(ed) && ed->cur_col < vi_line_len(ed, ed->cur_row)) {
                vi_undo_new_group(ed);
                vi_undo_push(ed, VI_UNDO_EDIT_LINE, ed->cur_row, ed->lines[ed->cur_row]);
                ed->lines[ed->cur_row][ed->cur_col] = (char)key;
                ed->dirty = true;
            }
            return;
        }
        if (op == 'f' || op == 'F' || op == 't' || op == 'T') {
            if (key >= 0x20 && key < 0x7F) {
                ed->last_find_ch = (char)key;
                ed->last_find_dir = (op == 'f' || op == 't') ? 1 : -1;
                ed->last_find_till = (op == 't' || op == 'T');
                (void)vi_find_char(ed, ed->last_find_ch, ed->last_find_dir, ed->last_find_till);
            }
            return;
        }
        if (op == 'g' && key == 'g') { ed->cur_row = 0; ed->cur_col = 0; vi_ensure_visible(ed, ed->view_rows); return; }
        if (op == 'Z') {
            if (key == 'Z') (void)vi_exec_ex(ed, "wq");
            else if (key == 'Q') ed->quit_requested = true;
            return;
        }
        if (op == 'd' && key == 'd') { vi_delete_lines(ed, ed->cur_row, cnt); return; }
        if (op == 'd' && key == '$') {
            if (!vi_check_writable(ed)) return;
            vi_undo_new_group(ed); vi_undo_push(ed, VI_UNDO_EDIT_LINE, ed->cur_row, ed->lines[ed->cur_row]);
            psh_copy_lim(ed->yank_lines[0], ed->lines[ed->cur_row] + ed->cur_col, VI_MAX_LINE_LEN);
            ed->yank_count = 1; ed->yank_linewise = false;
            ed->lines[ed->cur_row][ed->cur_col] = 0; ed->dirty = true; vi_clamp_cursor(ed); return;
        }
        if (op == 'd' && key == '0') {
            if (!vi_check_writable(ed)) return;
            vi_undo_new_group(ed); vi_undo_push(ed, VI_UNDO_EDIT_LINE, ed->cur_row, ed->lines[ed->cur_row]);
            char rest[VI_MAX_LINE_LEN]; psh_copy_lim(rest, ed->lines[ed->cur_row] + ed->cur_col, sizeof(rest));
            psh_copy_lim(ed->lines[ed->cur_row], rest, VI_MAX_LINE_LEN);
            ed->cur_col = 0; ed->dirty = true; return;
        }
        if (op == 'd' && key == 'w') {
            if (!vi_check_writable(ed)) return;
            vi_undo_new_group(ed); vi_undo_push(ed, VI_UNDO_EDIT_LINE, ed->cur_row, ed->lines[ed->cur_row]);
            i32 start = ed->cur_col; vi_motion_word_fwd(ed, false);
            i32 end = (ed->cur_row == ed->undo[ed->undo_cnt - 1].cur_row) ? ed->cur_col : vi_line_len(ed, ed->undo[ed->undo_cnt - 1].cur_row);
            ed->cur_row = ed->undo[ed->undo_cnt - 1].cur_row;
            ed->cur_col = start;
            for (i32 k = start; k < end; k++) vi_del_char_at(ed, ed->cur_row, start);
            vi_clamp_cursor(ed); return;
        }
        if (op == 'd' && key == 'G') { vi_delete_lines(ed, ed->cur_row, ed->line_count - ed->cur_row); return; }
        if (op == 'y' && key == 'y') { vi_yank_range(ed, ed->cur_row, ed->cur_row + cnt - 1, true); vi_set_status_fmt(ed, "", cnt, " line(s) yanked", false); return; }
        if (op == 'y' && key == '$') {
            psh_copy_lim(ed->yank_lines[0], ed->lines[ed->cur_row] + ed->cur_col, VI_MAX_LINE_LEN);
            ed->yank_count = 1; ed->yank_linewise = false; vi_sync_yank_to_clip(ed); return;
        }
        if (op == 'c' && key == 'c') {
            if (!vi_check_writable(ed)) return;
            vi_undo_new_group(ed); vi_undo_push(ed, VI_UNDO_EDIT_LINE, ed->cur_row, ed->lines[ed->cur_row]);
            ed->lines[ed->cur_row][0] = 0; ed->cur_col = 0; ed->dirty = true; ed->mode = VI_MODE_INSERT; return;
        }
        if (op == 'c' && key == '$') {
            if (!vi_check_writable(ed)) return;
            vi_undo_new_group(ed); vi_undo_push(ed, VI_UNDO_EDIT_LINE, ed->cur_row, ed->lines[ed->cur_row]);
            ed->lines[ed->cur_row][ed->cur_col] = 0; ed->dirty = true; ed->mode = VI_MODE_INSERT; return;
        }
        if (op == 'c' && key == 'w') {
            if (!vi_check_writable(ed)) return;
            vi_undo_new_group(ed); vi_undo_push(ed, VI_UNDO_EDIT_LINE, ed->cur_row, ed->lines[ed->cur_row]);
            char *s = ed->lines[ed->cur_row]; i32 len = vi_line_len(ed, ed->cur_row); i32 e = ed->cur_col;
            if (e < len && is_wch(s[e])) while (e < len && is_wch(s[e])) e++;
            else while (e < len && !psh_isspace(s[e])) e++;
            for (i32 k = ed->cur_col; k < e; k++) vi_del_char_at(ed, ed->cur_row, ed->cur_col);
            ed->mode = VI_MODE_INSERT; return;
        }
        if (op == '>' && key == '>') { vi_undo_new_group(ed); for (i32 k = 0; k < cnt && ed->cur_row + k < ed->line_count; k++) vi_shift_line(ed, ed->cur_row + k, true); vi_clamp_cursor(ed); return; }
        if (op == '<' && key == '<') { vi_undo_new_group(ed); for (i32 k = 0; k < cnt && ed->cur_row + k < ed->line_count; k++) vi_shift_line(ed, ed->cur_row + k, false); vi_clamp_cursor(ed); return; }
        return;
    }

    /* Visual mode operators */
    if ((ed->mode == VI_MODE_VISUAL || ed->mode == VI_MODE_VISUAL_LINE) &&
        (key == 'd' || key == 'y' || key == 'c' || key == '>' || key == '<')) {
        handle_visual_op(ed, (char)key);
        return;
    }

    /* Numeric count prefix */
    if (key >= '1' && key <= '9') {
        if (ed->count_prefix < 1000) ed->count_prefix = ed->count_prefix * 10 + (i32)(key - '0');
        return;
    }
    if (key == '0' && ed->count_prefix > 0) {
        if (ed->count_prefix < 1000) ed->count_prefix = ed->count_prefix * 10;
        return;
    }

    i32 cnt = ed->count_prefix > 0 ? ed->count_prefix : 1;
    bool had_cnt = (ed->count_prefix > 0);
    ed->count_prefix = 0;

    switch (key) {
    case 'h': case OLIVE_KEY_LEFT:  ed->cur_col -= cnt; break;
    case 'l': case OLIVE_KEY_RIGHT: ed->cur_col += cnt; break;
    case 'j': case OLIVE_KEY_DOWN:  ed->cur_row += cnt; break;
    case 'k': case OLIVE_KEY_UP:    ed->cur_row -= cnt; break;
    case '0': case OLIVE_KEY_HOME:  ed->cur_col = 0; break;
    case '^': vi_motion_first_nonblank(ed); break;
    case '$': case OLIVE_KEY_END:   ed->cur_col = vi_line_len(ed, ed->cur_row); break;
    case 'w': for (i32 k = 0; k < cnt; k++) vi_motion_word_fwd(ed, false); break;
    case 'W': for (i32 k = 0; k < cnt; k++) vi_motion_word_fwd(ed, true); break;
    case 'b': for (i32 k = 0; k < cnt; k++) vi_motion_word_back(ed, false); break;
    case 'B': for (i32 k = 0; k < cnt; k++) vi_motion_word_back(ed, true); break;
    case 'e': for (i32 k = 0; k < cnt; k++) vi_motion_word_end(ed, false); break;
    case 'E': for (i32 k = 0; k < cnt; k++) vi_motion_word_end(ed, true); break;
    case 'G': ed->cur_row = had_cnt ? (cnt - 1) : (ed->line_count - 1); ed->cur_col = 0; break;
    case OLIVE_KEY_PGDN: ed->cur_row += ed->view_rows; break;
    case OLIVE_KEY_PGUP: ed->cur_row -= ed->view_rows; break;
    case '%': vi_match_bracket(ed); break;
    case ';': if (ed->last_find_ch) (void)vi_find_char(ed, ed->last_find_ch, ed->last_find_dir, ed->last_find_till); break;
    case '{': while (ed->cur_row > 0) { ed->cur_row--; if (ed->lines[ed->cur_row][0] == 0) break; } break;
    case '}': while (ed->cur_row + 1 < ed->line_count) { ed->cur_row++; if (ed->lines[ed->cur_row][0] == 0) break; } break;

    case 'i': if (vi_check_writable(ed)) { vi_undo_new_group(ed); vi_undo_push(ed, VI_UNDO_EDIT_LINE, ed->cur_row, ed->lines[ed->cur_row]); ed->mode = VI_MODE_INSERT; } break;
    case 'I': if (vi_check_writable(ed)) { vi_undo_new_group(ed); vi_undo_push(ed, VI_UNDO_EDIT_LINE, ed->cur_row, ed->lines[ed->cur_row]); vi_motion_first_nonblank(ed); ed->mode = VI_MODE_INSERT; } break;
    case 'a': if (vi_check_writable(ed)) { vi_undo_new_group(ed); vi_undo_push(ed, VI_UNDO_EDIT_LINE, ed->cur_row, ed->lines[ed->cur_row]); if (ed->cur_col < vi_line_len(ed, ed->cur_row)) ed->cur_col++; ed->mode = VI_MODE_INSERT; } break;
    case 'A': if (vi_check_writable(ed)) { vi_undo_new_group(ed); vi_undo_push(ed, VI_UNDO_EDIT_LINE, ed->cur_row, ed->lines[ed->cur_row]); ed->cur_col = vi_line_len(ed, ed->cur_row); ed->mode = VI_MODE_INSERT; } break;
    case 'R': if (vi_check_writable(ed)) { vi_undo_new_group(ed); vi_undo_push(ed, VI_UNDO_EDIT_LINE, ed->cur_row, ed->lines[ed->cur_row]); ed->mode = VI_MODE_REPLACE; } break;
    case 'o':
        if (vi_check_writable(ed) && vi_insert_line_raw(ed, ed->cur_row + 1, "")) {
            vi_undo_new_group(ed); vi_undo_push(ed, VI_UNDO_INSERT_LINE, ed->cur_row + 1, "");
            ed->cur_row++; ed->cur_col = 0; ed->dirty = true; ed->mode = VI_MODE_INSERT;
        }
        break;
    case 'O':
        if (vi_check_writable(ed) && vi_insert_line_raw(ed, ed->cur_row, "")) {
            vi_undo_new_group(ed); vi_undo_push(ed, VI_UNDO_INSERT_LINE, ed->cur_row, "");
            ed->cur_col = 0; ed->dirty = true; ed->mode = VI_MODE_INSERT;
        }
        break;
    case 'x': case OLIVE_KEY_DELETE:
        if (vi_check_writable(ed)) {
            vi_undo_new_group(ed); vi_undo_push(ed, VI_UNDO_EDIT_LINE, ed->cur_row, ed->lines[ed->cur_row]);
            for (i32 k = 0; k < cnt; k++) vi_del_char_at(ed, ed->cur_row, ed->cur_col);
        }
        break;
    case 'X':
        if (vi_check_writable(ed) && ed->cur_col > 0) {
            vi_undo_new_group(ed); vi_undo_push(ed, VI_UNDO_EDIT_LINE, ed->cur_row, ed->lines[ed->cur_row]);
            for (i32 k = 0; k < cnt && ed->cur_col > 0; k++) { ed->cur_col--; vi_del_char_at(ed, ed->cur_row, ed->cur_col); }
        }
        break;
    case 'D':
        if (vi_check_writable(ed)) {
            vi_undo_new_group(ed); vi_undo_push(ed, VI_UNDO_EDIT_LINE, ed->cur_row, ed->lines[ed->cur_row]);
            ed->lines[ed->cur_row][ed->cur_col] = 0; ed->dirty = true;
        }
        break;
    case 'C':
        if (vi_check_writable(ed)) {
            vi_undo_new_group(ed); vi_undo_push(ed, VI_UNDO_EDIT_LINE, ed->cur_row, ed->lines[ed->cur_row]);
            ed->lines[ed->cur_row][ed->cur_col] = 0; ed->dirty = true; ed->mode = VI_MODE_INSERT;
        }
        break;
    case 's':
        if (vi_check_writable(ed)) {
            vi_undo_new_group(ed); vi_undo_push(ed, VI_UNDO_EDIT_LINE, ed->cur_row, ed->lines[ed->cur_row]);
            vi_del_char_at(ed, ed->cur_row, ed->cur_col); ed->mode = VI_MODE_INSERT;
        }
        break;
    case 'S':
        if (vi_check_writable(ed)) {
            vi_undo_new_group(ed); vi_undo_push(ed, VI_UNDO_EDIT_LINE, ed->cur_row, ed->lines[ed->cur_row]);
            ed->lines[ed->cur_row][0] = 0; ed->cur_col = 0; ed->dirty = true; ed->mode = VI_MODE_INSERT;
        }
        break;
    case '~':
        if (vi_check_writable(ed) && ed->cur_col < vi_line_len(ed, ed->cur_row)) {
            vi_undo_new_group(ed); vi_undo_push(ed, VI_UNDO_EDIT_LINE, ed->cur_row, ed->lines[ed->cur_row]);
            char ch = ed->lines[ed->cur_row][ed->cur_col];
            if (ch >= 'a' && ch <= 'z') ed->lines[ed->cur_row][ed->cur_col] = psh_toupper(ch);
            else if (ch >= 'A' && ch <= 'Z') ed->lines[ed->cur_row][ed->cur_col] = psh_tolower(ch);
            ed->cur_col++; ed->dirty = true;
        }
        break;
    case 'Y': vi_yank_range(ed, ed->cur_row, ed->cur_row + cnt - 1, true); break;
    case 'p': vi_paste(ed, false); break;
    case 'P': vi_paste(ed, true); break;
    case 'J': vi_join_lines(ed); break;
    case 'u': vi_do_undo(ed); break;
    case 'v': ed->mode = VI_MODE_VISUAL; ed->vis_anchor_row = ed->cur_row; ed->vis_anchor_col = ed->cur_col; break;
    case 'V': ed->mode = VI_MODE_VISUAL_LINE; ed->vis_anchor_row = ed->cur_row; ed->vis_anchor_col = 0; break;
    case ':': ed->mode = VI_MODE_COMMAND; ed->cmd_len = 0; ed->cmd_buf[0] = 0; break;
    case '/': ed->mode = VI_MODE_SEARCH; ed->search_back = false; ed->cmd_len = 0; ed->cmd_buf[0] = 0; break;
    case '?': ed->mode = VI_MODE_SEARCH; ed->search_back = true; ed->cmd_len = 0; ed->cmd_buf[0] = 0; break;
    case 'n': (void)vi_search_next(ed, false); break;
    case 'N': (void)vi_search_next(ed, true); break;
    case '*': {
        const char *s = ed->lines[ed->cur_row];
        i32 len = (i32)psh_strlen(s), c = ed->cur_col;
        while (c > 0 && is_wch(s[c - 1])) c--;
        usize wp = 0;
        while (c < len && is_wch(s[c]) && wp + 1 < sizeof(ed->search_pat)) ed->search_pat[wp++] = s[c++];
        ed->search_pat[wp] = 0; ed->search_back = false;
        if (wp > 0) (void)vi_search_next(ed, false);
        break;
    }
    case 'd': case 'c': case 'y': case 'g': case '>': case '<':
    case 'r': case 'f': case 'F': case 't': case 'T': case 'Z':
        ed->pending_op = (char)key;
        ed->count_prefix = had_cnt ? cnt : 0;
        return;
    default: break;
    }
    vi_clamp_cursor(ed);
    vi_ensure_visible(ed, ed->view_rows);
}

/* ==================== Non-Interactive Batch Mode (vi -c / ex) ==================== */

static ViEditor g_batch_vi;

i32 vi_cmd_batch(PosixShell *sh, int argc, char **argv, PshBuf *out, PshBuf *err) {
    bool ro = (psh_strcmp(argv[0], "view") == 0);
    const char *cmds[16];
    int ncmds = 0;
    const char *file = NULL;

    for (int i = 1; i < argc; i++) {
        if (psh_strcmp(argv[i], "-R") == 0) { ro = true; }
        else if (psh_strcmp(argv[i], "-c") == 0 && i + 1 < argc) {
            if (ncmds < 16) cmds[ncmds++] = argv[++i];
        } else if (argv[i][0] != '-') {
            file = argv[i];
        }
    }

    vi_init(&g_batch_vi, sh, ro);
    (void)vi_open(&g_batch_vi, file ? file : "");
    i32 rc = 0;
    for (int i = 0; i < ncmds; i++) {
        if (!vi_exec_ex(&g_batch_vi, cmds[i])) {
            psh_buf_puts(err, g_batch_vi.status_msg);
            psh_buf_putc(err, '\n');
            rc = 1;
            break;
        }
        if (g_batch_vi.quit_requested) break;
    }
    if (rc == 0 && g_batch_vi.status_msg[0]) {
        psh_buf_puts(out, g_batch_vi.status_msg);
        psh_buf_putc(out, '\n');
    }
    return rc;
}
