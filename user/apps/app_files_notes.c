#include "app_sdk.h"

/* ================= FILES APP (Tree + Multi-Tab + List/Grid/Miller + Clipboard) ================= */

#define FILES_MAX_TABS      6
#define FILES_MAX_ENTRIES   64
#define FILES_MAX_TREE      48
#define FILES_HIST_MAX      16
#define FILES_PATH_MAX      128
#define FILES_NAME_MAX      48
#define FILES_PREV_MAX      4096

#define FILES_VIEW_LIST     0
#define FILES_VIEW_GRID     1
#define FILES_VIEW_COLUMNS  2

#define FILES_SORT_NAME     0
#define FILES_SORT_SIZE     1
#define FILES_SORT_TYPE     2

#define FILES_PROMPT_NONE   0
#define FILES_PROMPT_SEARCH 1
#define FILES_PROMPT_MKDIR  2
#define FILES_PROMPT_NEWF   3
#define FILES_PROMPT_RENAME 4

typedef struct {
    char name[FILES_NAME_MAX];
    char full_path[FILES_PATH_MAX];
    u32  size;
    u16  mode;
    bool is_dir;
    bool readonly;
    u32  child_count;
} FilesItem;

typedef struct {
    char path[FILES_PATH_MAX];
    char name[FILES_NAME_MAX];
    u8   depth;
    bool expanded;
    bool has_children;
} FilesTreeNode;

typedef struct {
    i32  src_vol; /* -1 = RAMFS, >=0 = FAT32 vol_id */
    char path[FILES_PATH_MAX];
    u8   view_mode;
    u8   sort_by;
    bool sort_desc;
    bool show_hidden;
    i32  sel;
    i32  scroll;
    i32  col_parent_sel;
    i32  col_parent_scroll;
    char filter[48];
    usize filter_len;
    i32  hist_vol[FILES_HIST_MAX];
    char hist_path[FILES_HIST_MAX][FILES_PATH_MAX];
    i32  hist_cnt;
    i32  hist_pos;
} FilesTab;

typedef struct {
    bool valid;
    bool is_cut;
    bool is_dir;
    i32  src_vol;
    char full_path[FILES_PATH_MAX];
    char name[FILES_NAME_MAX];
} FilesClip;

typedef struct {
    OliveStorageInfo stor;
    RamfsEntry       ramfs_raw[RAMFS_MAX_FILES];
    i32              ramfs_raw_cnt;
    OliveDirEntry    stor_raw[FILES_MAX_ENTRIES];

    FilesTab         tabs[FILES_MAX_TABS];
    i32              tab_cnt;
    i32              cur_tab;

    /* Active directory listing + Miller parent/child listings */
    FilesItem        items[FILES_MAX_ENTRIES];
    i32              item_cnt;
    FilesItem        parent_items[FILES_MAX_ENTRIES];
    i32              parent_cnt;
    FilesItem        child_items[FILES_MAX_ENTRIES];
    i32              child_cnt;
    char             child_dir_path[FILES_PATH_MAX];

    /* Expandable nested folder tree for RAMFS */
    FilesTreeNode    tree[FILES_MAX_TREE];
    i32              tree_cnt;
    char             expanded_paths[FILES_MAX_TREE][FILES_PATH_MAX];
    i32              expanded_cnt;
    i32              tree_scroll;

    /* Preview / Inspector */
    bool             show_preview;
    u8               prev_buf[FILES_PREV_MAX + 1];
    i32              prev_len;
    bool             prev_bin;
    bool             prev_restricted;
    i32              prev_scroll;
    u32              prev_lines;
    u32              prev_words;
    u32              dir_sub_files;
    u32              dir_sub_dirs;
    u64              dir_sub_bytes;

    /* Clipboard */
    FilesClip        clip;

    /* Inline prompt bar (search, mkdir, new file, rename) */
    u8               prompt_mode;
    char             prompt_buf[64];
    usize            prompt_len;

    /* Transfer & verification buffers (in VMO-backed state, not .bss) */
    u8               io_buf[8192];
    u8               ver_buf[8192];
    bool             test_fail_flush;
    bool             test_fail_verify;

    /* Double-click tracking & misc */
    u64              last_click_ns;
    i32              last_click_idx;
    i32              new_idx;
    i32              crumb_x0[10];
    i32              crumb_x1[10];
    char             crumb_path[10][FILES_PATH_MAX];
    i32              crumb_cnt;
    bool             initialized;
} FilesState;

static u32         g_fstate_vmo = 0;
static u64         g_fstate_va = 0;
static FilesState *g_fs = NULL;

/* ---------- Small string helpers ---------- */

static char f_lower(char c) { return (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c; }

static i32 f_strcasecmp(const char *a, const char *b) {
    while (*a && *b) {
        char ca = f_lower(*a), cb = f_lower(*b);
        if (ca != cb) return (i32)(u8)ca - (i32)(u8)cb;
        a++; b++;
    }
    return (i32)(u8)f_lower(*a) - (i32)(u8)f_lower(*b);
}

static bool f_contains_ci(const char *hay, const char *needle) {
    if (!needle || !needle[0]) return true;
    usize nl = u_strlen(needle);
    usize hl = u_strlen(hay);
    if (nl > hl) return false;
    for (usize i = 0; i + nl <= hl; i++) {
        bool ok = true;
        for (usize j = 0; j < nl; j++) {
            if (f_lower(hay[i + j]) != f_lower(needle[j])) { ok = false; break; }
        }
        if (ok) return true;
    }
    return false;
}

static const char *f_basename_ptr(const char *path) {
    if (!path || !path[0]) return "/";
    usize n = u_strlen(path);
    if (n == 1 && path[0] == '/') return "/";
    while (n > 1 && path[n - 1] == '/') n--;
    const char *last = path;
    for (usize i = 0; i < n; i++) {
        if (path[i] == '/') last = path + i + 1;
    }
    return last;
}

static void f_parent_dir(const char *path, char *out, usize cap) {
    if (!out || cap < 2) return;
    if (!path || !path[0] || u_strcmp(path, "/") == 0) {
        out[0] = '/'; out[1] = 0; return;
    }
    a_strcpy(out, path, cap);
    usize n = u_strlen(out);
    while (n > 1 && out[n - 1] == '/') out[--n] = 0;
    while (n > 1 && out[n - 1] != '/') out[--n] = 0;
    if (n > 1) out[--n] = 0;
    if (out[0] == 0) { out[0] = '/'; out[1] = 0; }
}

static void f_join_path(const char *dir, const char *name, char *out, usize cap) {
    usize p = 0;
    out[0] = 0;
    if (!dir || !dir[0] || u_strcmp(dir, "/") == 0) {
        a_append(out, &p, cap, "/");
        a_append(out, &p, cap, name);
    } else {
        a_append(out, &p, cap, dir);
        if (p > 0 && out[p - 1] != '/') a_append(out, &p, cap, "/");
        a_append(out, &p, cap, name);
    }
}

static const char *f_ramfs_rel(const char *abs_path) {
    if (!abs_path) return "";
    return (abs_path[0] == '/') ? abs_path + 1 : abs_path;
}

static const char *f_ext_tag(const FilesItem *it) {
    if (it->is_dir) return "DIR";
    const char *dot = NULL;
    for (const char *p = it->name; *p; p++) {
        if (*p == '.') dot = p + 1;
    }
    if (!dot || !*dot) return "FILE";
    if (f_strcasecmp(dot, "sh") == 0) return "SH";
    if (f_strcasecmp(dot, "c") == 0 || f_strcasecmp(dot, "h") == 0) return "C";
    if (f_strcasecmp(dot, "txt") == 0 || f_strcasecmp(dot, "md") == 0 || f_strcasecmp(dot, "conf") == 0) return "TXT";
    if (f_strcasecmp(dot, "elf") == 0 || f_strcasecmp(dot, "efi") == 0 || f_strcasecmp(dot, "bin") == 0) return "BIN";
    if (f_strcasecmp(dot, "pak") == 0) return "PAK";
    return "FILE";
}

static void f_fmt_size(u64 bytes, char *out, usize cap) {
    usize p = 0;
    out[0] = 0;
    if (bytes < 1024ULL) {
        p += a_fmt_u64(out + p, cap - p, bytes);
        a_append(out, &p, cap, " B");
    } else if (bytes < 1024ULL * 1024ULL) {
        p += a_fmt_u64(out + p, cap - p, bytes / 1024ULL);
        a_append(out, &p, cap, " KiB");
    } else {
        p += a_fmt_u64(out + p, cap - p, bytes / (1024ULL * 1024ULL));
        a_append(out, &p, cap, " MiB");
    }
}

static void f_fmt_mode(u16 mode, bool is_dir, char out[11]) {
    if (mode == 0) mode = is_dir ? 0755 : 0644;
    out[0] = is_dir ? 'd' : '-';
    out[1] = (mode & 0400) ? 'r' : '-';
    out[2] = (mode & 0200) ? 'w' : '-';
    out[3] = (mode & 0100) ? 'x' : '-';
    out[4] = (mode & 0040) ? 'r' : '-';
    out[5] = (mode & 0020) ? 'w' : '-';
    out[6] = (mode & 0010) ? 'x' : '-';
    out[7] = (mode & 0004) ? 'r' : '-';
    out[8] = (mode & 0002) ? 'w' : '-';
    out[9] = (mode & 0001) ? 'x' : '-';
    out[10] = 0;
}

static bool f_vol_writable(i32 vol) {
    if (vol < 0) return g_shm->has_ramfs != 0;
    if (!g_fs || (u32)vol >= g_fs->stor.vol_count) return false;
    return !g_fs->stor.vols[vol].read_only && !g_fs->stor.vols[vol].is_esp;
}

static FilesTab *f_tab(void) {
    return &g_fs->tabs[g_fs->cur_tab];
}

/* ---------- RAMFS nested folder expansion helpers ---------- */

static bool f_is_expanded(const char *path) {
    if (u_strcmp(path, "/") == 0) return true;
    for (i32 i = 0; i < g_fs->expanded_cnt; i++) {
        if (u_strcmp(g_fs->expanded_paths[i], path) == 0) return true;
    }
    return false;
}

static void f_set_expanded(const char *path, bool exp) {
    if (u_strcmp(path, "/") == 0) return;
    for (i32 i = 0; i < g_fs->expanded_cnt; i++) {
        if (u_strcmp(g_fs->expanded_paths[i], path) == 0) {
            if (!exp) {
                for (i32 j = i + 1; j < g_fs->expanded_cnt; j++) {
                    a_strcpy(g_fs->expanded_paths[j - 1], g_fs->expanded_paths[j], FILES_PATH_MAX);
                }
                g_fs->expanded_cnt--;
            }
            return;
        }
    }
    if (exp && g_fs->expanded_cnt < FILES_MAX_TREE) {
        a_strcpy(g_fs->expanded_paths[g_fs->expanded_cnt++], path, FILES_PATH_MAX);
    }
}

static bool f_tree_has_dir(char all_dirs[][FILES_PATH_MAX], i32 cnt, const char *path) {
    for (i32 i = 0; i < cnt; i++) {
        if (u_strcmp(all_dirs[i], path) == 0) return true;
    }
    return false;
}

static void f_rebuild_tree(void) {
    static char all_dirs[FILES_MAX_TREE][FILES_PATH_MAX];
    i32 dcnt = 0;
    a_strcpy(all_dirs[dcnt++], "/", FILES_PATH_MAX);

    for (i32 i = 0; i < g_fs->ramfs_raw_cnt; i++) {
        const RamfsEntry *re = &g_fs->ramfs_raw[i];
        char cur[FILES_PATH_MAX];
        a_strcpy(cur, re->name, sizeof(cur));
        bool is_dir = (re->flags & RAMFS_FLAG_DIR) != 0;

        /* Add every ancestor directory of this entry */
        usize len = u_strlen(cur);
        for (usize k = 0; k < len; k++) {
            if (cur[k] == '/') {
                char anc[FILES_PATH_MAX];
                anc[0] = '/';
                usize al = k < FILES_PATH_MAX - 2 ? k : FILES_PATH_MAX - 2;
                if (al > 0) a_memcpy(anc + 1, cur, al);
                anc[1 + al] = 0;
                if (dcnt < FILES_MAX_TREE && !f_tree_has_dir(all_dirs, dcnt, anc)) {
                    a_strcpy(all_dirs[dcnt++], anc, FILES_PATH_MAX);
                }
            }
        }
        if (is_dir && len > 0) {
            char selfp[FILES_PATH_MAX];
            f_join_path("/", cur, selfp, sizeof(selfp));
            if (dcnt < FILES_MAX_TREE && !f_tree_has_dir(all_dirs, dcnt, selfp)) {
                a_strcpy(all_dirs[dcnt++], selfp, FILES_PATH_MAX);
            }
        }
    }

    /* Sort all_dirs lexicographically so children immediately follow parents */
    for (i32 i = 1; i < dcnt; i++) {
        char key[FILES_PATH_MAX];
        a_strcpy(key, all_dirs[i], sizeof(key));
        i32 j = i - 1;
        while (j >= 0 && u_strcmp(all_dirs[j], key) > 0) {
            a_strcpy(all_dirs[j + 1], all_dirs[j], FILES_PATH_MAX);
            j--;
        }
        a_strcpy(all_dirs[j + 1], key, FILES_PATH_MAX);
    }

    g_fs->tree_cnt = 0;
    for (i32 i = 0; i < dcnt && g_fs->tree_cnt < FILES_MAX_TREE; i++) {
        const char *dp = all_dirs[i];
        u8 depth = 0;
        if (u_strcmp(dp, "/") != 0) {
            for (const char *p = dp; *p; p++) if (*p == '/') depth++;
        }
        /* Check if all ancestor directories are expanded */
        bool visible = true;
        if (depth > 1) {
            char anc[FILES_PATH_MAX];
            f_parent_dir(dp, anc, sizeof(anc));
            while (u_strcmp(anc, "/") != 0) {
                if (!f_is_expanded(anc)) { visible = false; break; }
                char next[FILES_PATH_MAX];
                f_parent_dir(anc, next, sizeof(next));
                if (u_strcmp(next, anc) == 0) break;
                a_strcpy(anc, next, sizeof(anc));
            }
        }
        if (!visible) continue;

        bool has_ch = false;
        usize dplen = u_strlen(dp);
        for (i32 k = i + 1; k < dcnt; k++) {
            const char *other = all_dirs[k];
            if (u_strcmp(dp, "/") == 0) {
                if (other[0] == '/' && other[1] != 0) { has_ch = true; break; }
            } else if (u_strlen(other) > dplen && other[dplen] == '/') {
                bool pref = true;
                for (usize q = 0; q < dplen; q++) {
                    if (other[q] != dp[q]) { pref = false; break; }
                }
                if (pref) { has_ch = true; break; }
            }
        }

        FilesTreeNode *tn = &g_fs->tree[g_fs->tree_cnt++];
        a_strcpy(tn->path, dp, sizeof(tn->path));
        a_strcpy(tn->name, u_strcmp(dp, "/") == 0 ? "/" : f_basename_ptr(dp), sizeof(tn->name));
        tn->depth = depth;
        tn->expanded = f_is_expanded(dp);
        tn->has_children = has_ch;
    }
}

/* ---------- Unified directory listing & sorting ---------- */

static i32 f_cmp_items(const FilesItem *a, const FilesItem *b, u8 sort_by, bool desc) {
    if (a->is_dir != b->is_dir) return a->is_dir ? -1 : 1;
    i32 r = 0;
    if (sort_by == FILES_SORT_SIZE) {
        if (a->size < b->size) r = -1;
        else if (a->size > b->size) r = 1;
        else r = f_strcasecmp(a->name, b->name);
    } else if (sort_by == FILES_SORT_TYPE) {
        r = f_strcasecmp(f_ext_tag(a), f_ext_tag(b));
        if (r == 0) r = f_strcasecmp(a->name, b->name);
    } else {
        r = f_strcasecmp(a->name, b->name);
    }
    return desc ? -r : r;
}

static void f_sort_items(FilesItem *arr, i32 cnt, u8 sort_by, bool desc) {
    for (i32 i = 1; i < cnt; i++) {
        FilesItem tmp;
        a_memcpy(&tmp, &arr[i], sizeof(tmp));
        i32 j = i - 1;
        while (j >= 0 && f_cmp_items(&arr[j], &tmp, sort_by, desc) > 0) {
            a_memcpy(&arr[j + 1], &arr[j], sizeof(arr[j]));
            j--;
        }
        a_memcpy(&arr[j + 1], &tmp, sizeof(tmp));
    }
}

static i32 f_find_item_named(const FilesItem *arr, i32 cnt, const char *name) {
    for (i32 i = 0; i < cnt; i++) {
        if (u_strcmp(arr[i].name, name) == 0) return i;
    }
    return -1;
}

static i32 f_list_ramfs_dir(const char *abs_dir, const char *filter, bool show_hidden,
                            FilesItem *out, i32 max_out) {
    i32 cnt = 0;
    const char *dir_key = f_ramfs_rel(abs_dir);
    usize dk_len = u_strlen(dir_key);
    bool recursive = (filter && filter[0] == '*' && filter[1] != 0);
    const char *rflt = recursive ? filter + 1 : filter;

    for (i32 i = 0; i < g_fs->ramfs_raw_cnt && cnt < max_out; i++) {
        const RamfsEntry *re = &g_fs->ramfs_raw[i];
        const char *en = re->name;
        const char *child = NULL;
        if (dk_len == 0) {
            child = en;
        } else {
            if (u_strlen(en) <= dk_len || en[dk_len] != '/') continue;
            bool pref = true;
            for (usize k = 0; k < dk_len; k++) if (en[k] != dir_key[k]) { pref = false; break; }
            if (!pref) continue;
            child = en + dk_len + 1;
        }
        if (!child || !child[0]) continue;

        if (recursive) {
            bool is_dir = (re->flags & RAMFS_FLAG_DIR) != 0;
            const char *base = f_basename_ptr(child);
            if (!show_hidden && base[0] == '.') continue;
            if (!f_contains_ci(child, rflt)) continue;
            FilesItem *it = &out[cnt++];
            a_memset(it, 0, sizeof(*it));
            a_strcpy(it->name, child, sizeof(it->name));
            f_join_path("/", en, it->full_path, sizeof(it->full_path));
            it->size = re->size;
            it->mode = re->mode ? re->mode : (is_dir ? 0755 : 0644);
            it->is_dir = is_dir;
            it->readonly = false;
            continue;
        }

        char seg[FILES_NAME_MAX];
        usize sp = 0;
        bool has_slash = false;
        while (child[sp] && sp + 1 < sizeof(seg)) {
            if (child[sp] == '/') { has_slash = true; break; }
            seg[sp] = child[sp];
            sp++;
        }
        seg[sp] = 0;
        if (!seg[0]) continue;
        if (!show_hidden && seg[0] == '.') continue;
        if (rflt && rflt[0] && !f_contains_ci(seg, rflt)) continue;
        i32 ex = f_find_item_named(out, cnt, seg);
        if (ex >= 0) {
            if (has_slash) out[ex].is_dir = true;
            continue;
        }
        FilesItem *it = &out[cnt++];
        a_memset(it, 0, sizeof(*it));
        a_strcpy(it->name, seg, sizeof(it->name));
        f_join_path(abs_dir, seg, it->full_path, sizeof(it->full_path));
        if (has_slash) {
            it->is_dir = true;
            it->mode = 0755;
        } else {
            it->size = re->size;
            it->is_dir = (re->flags & RAMFS_FLAG_DIR) != 0;
            it->mode = re->mode ? re->mode : (it->is_dir ? 0755 : 0644);
        }
        it->readonly = false;
    }

    /* Count direct children for directory items */
    for (i32 i = 0; i < cnt; i++) {
        if (!out[i].is_dir) continue;
        const char *pk = f_ramfs_rel(out[i].full_path);
        usize pkl = u_strlen(pk);
        u32 cc = 0;
        for (i32 k = 0; k < g_fs->ramfs_raw_cnt; k++) {
            const char *en = g_fs->ramfs_raw[k].name;
            if (u_strlen(en) <= pkl || en[pkl] != '/') continue;
            bool pref = true;
            for (usize q = 0; q < pkl; q++) if (en[q] != pk[q]) { pref = false; break; }
            if (pref) cc++;
        }
        out[i].child_count = cc;
    }
    return cnt;
}

static i32 f_list_stor_dir(u32 vol_id, const char *abs_dir, const char *filter, bool show_hidden,
                           FilesItem *out, i32 max_out) {
    if (!g_shm->has_sysinfo || vol_id >= g_fs->stor.vol_count) return 0;
    OliveStorListReq req;
    a_memset(&req, 0, sizeof(req));
    req.vol_id = vol_id;
    req.max_entries = FILES_MAX_ENTRIES;
    req.entries_ptr = (u64)g_fs->stor_raw;
    a_strcpy(req.path, abs_dir, sizeof(req.path));
    i64 got = sys_storage_ctl(APP_CAP_SYSINFO, OLIVE_STOR_OP_LIST, (u64)&req);
    if (got <= 0) return 0;
    bool ro = (g_fs->stor.vols[vol_id].read_only != 0 || g_fs->stor.vols[vol_id].is_esp != 0);
    i32 cnt = 0;
    const char *flt = (filter && filter[0] == '*') ? filter + 1 : filter;
    for (i32 i = 0; i < (i32)got && cnt < max_out; i++) {
        const OliveDirEntry *de = &g_fs->stor_raw[i];
        if (u_strcmp(de->name, ".") == 0 || u_strcmp(de->name, "..") == 0) continue;
        if (!show_hidden && de->name[0] == '.') continue;
        if (flt && flt[0] && !f_contains_ci(de->name, flt)) continue;
        FilesItem *it = &out[cnt++];
        a_memset(it, 0, sizeof(*it));
        a_strcpy(it->name, de->name, sizeof(it->name));
        f_join_path(abs_dir, de->name, it->full_path, sizeof(it->full_path));
        it->size = de->size;
        it->is_dir = de->is_dir != 0;
        it->mode = it->is_dir ? (ro ? 0555 : 0755) : (ro ? 0444 : 0644);
        it->readonly = ro;
    }
    return cnt;
}

static i32 f_list_dir(i32 src_vol, const char *abs_dir, const char *filter, bool show_hidden,
                      u8 sort_by, bool sort_desc, FilesItem *out, i32 max_out) {
    i32 cnt = (src_vol < 0)
                  ? f_list_ramfs_dir(abs_dir, filter, show_hidden, out, max_out)
                  : f_list_stor_dir((u32)src_vol, abs_dir, filter, show_hidden, out, max_out);
    f_sort_items(out, cnt, sort_by, sort_desc);
    return cnt;
}

/* ---------- Preview / Inspector Loader ---------- */

static void f_load_preview(void) {
    g_fs->prev_len = 0;
    g_fs->prev_bin = false;
    g_fs->prev_restricted = false;
    g_fs->prev_scroll = 0;
    g_fs->prev_lines = 0;
    g_fs->prev_words = 0;
    g_fs->dir_sub_files = 0;
    g_fs->dir_sub_dirs = 0;
    g_fs->dir_sub_bytes = 0;
    g_fs->prev_buf[0] = 0;
    g_fs->child_cnt = 0;
    g_fs->child_dir_path[0] = 0;

    FilesTab *t = f_tab();
    if (g_fs->item_cnt <= 0 || t->sel < 0 || t->sel >= g_fs->item_cnt) return;
    const FilesItem *it = &g_fs->items[t->sel];

    if (it->is_dir) {
        a_strcpy(g_fs->child_dir_path, it->full_path, sizeof(g_fs->child_dir_path));
        g_fs->child_cnt = f_list_dir(t->src_vol, it->full_path, NULL, t->show_hidden,
                                     t->sort_by, t->sort_desc, g_fs->child_items, FILES_MAX_ENTRIES);
        for (i32 i = 0; i < g_fs->child_cnt; i++) {
            if (g_fs->child_items[i].is_dir) g_fs->dir_sub_dirs++;
            else { g_fs->dir_sub_files++; g_fs->dir_sub_bytes += g_fs->child_items[i].size; }
        }
        return;
    }

    if (t->src_vol < 0) {
        i64 n = rpc_fs_read(f_ramfs_rel(it->full_path), (char *)g_fs->prev_buf, sizeof(g_fs->prev_buf));
        if (n < 0) {
            if ((it->mode & 0077U) == 0 && it->mode != 0) g_fs->prev_restricted = true;
            return;
        }
        g_fs->prev_len = (i32)n;
    } else if (g_shm->has_sysinfo) {
        OliveStorReadReq req;
        a_memset(&req, 0, sizeof(req));
        req.vol_id = (u32)t->src_vol;
        req.offset = 0;
        req.max_len = FILES_PREV_MAX;
        req.buf_ptr = (u64)g_fs->prev_buf;
        a_strcpy(req.path, it->full_path, sizeof(req.path));
        i64 got = sys_storage_ctl(APP_CAP_SYSINFO, OLIVE_STOR_OP_READ, (u64)&req);
        if (got > 0) g_fs->prev_len = (i32)got;
    }
    g_fs->prev_buf[g_fs->prev_len] = 0;

    i32 non_txt = 0;
    bool in_w = false;
    u32 lines = (g_fs->prev_len > 0) ? 1U : 0U;
    u32 words = 0;
    for (i32 i = 0; i < g_fs->prev_len; i++) {
        u8 c = g_fs->prev_buf[i];
        if (i < 256 && (c == 0 || (c < 0x20 && c != '\n' && c != '\r' && c != '\t'))) non_txt++;
        if (c == '\n') lines++;
        if (c == ' ' || c == '\n' || c == '\r' || c == '\t') in_w = false;
        else if (!in_w) { in_w = true; words++; }
    }
    g_fs->prev_bin = (non_txt > 4);
    g_fs->prev_lines = lines;
    g_fs->prev_words = words;
}

static void f_refresh(void) {
    if (!g_fs) return;
    if (g_shm->has_sysinfo) sys_storage_info(APP_CAP_SYSINFO, &g_fs->stor);
    if (g_shm->has_ramfs) {
        i32 cnt = rpc_fs_list_ex(g_fs->ramfs_raw, RAMFS_MAX_FILES);
        g_fs->ramfs_raw_cnt = cnt >= 0 ? cnt : 0;
        f_rebuild_tree();
    } else {
        g_fs->ramfs_raw_cnt = 0;
        g_fs->tree_cnt = 0;
    }

    FilesTab *t = f_tab();
    if (t->src_vol >= 0 && (u32)t->src_vol >= g_fs->stor.vol_count) {
        t->src_vol = -1;
        a_strcpy(t->path, "/", sizeof(t->path));
    }

    g_fs->item_cnt = f_list_dir(t->src_vol, t->path, t->filter, t->show_hidden,
                                t->sort_by, t->sort_desc, g_fs->items, FILES_MAX_ENTRIES);
    if (t->sel >= g_fs->item_cnt) t->sel = g_fs->item_cnt > 0 ? g_fs->item_cnt - 1 : 0;
    if (t->sel < 0) t->sel = 0;

    char parent[FILES_PATH_MAX];
    f_parent_dir(t->path, parent, sizeof(parent));
    if (u_strcmp(t->path, "/") == 0) {
        g_fs->parent_cnt = g_fs->item_cnt;
        a_memcpy(g_fs->parent_items, g_fs->items, (usize)g_fs->item_cnt * sizeof(FilesItem));
        t->col_parent_sel = t->sel;
    } else {
        g_fs->parent_cnt = f_list_dir(t->src_vol, parent, NULL, t->show_hidden,
                                      t->sort_by, t->sort_desc, g_fs->parent_items, FILES_MAX_ENTRIES);
        const char *bn = f_basename_ptr(t->path);
        t->col_parent_sel = f_find_item_named(g_fs->parent_items, g_fs->parent_cnt, bn);
    }

    f_load_preview();
}

static void f_hist_push(FilesTab *t, i32 vol, const char *path) {
    if (t->hist_pos >= 0 && t->hist_pos < t->hist_cnt &&
        t->hist_vol[t->hist_pos] == vol && u_strcmp(t->hist_path[t->hist_pos], path) == 0) {
        return;
    }
    if (t->hist_pos + 1 < t->hist_cnt) t->hist_cnt = t->hist_pos + 1;
    if (t->hist_cnt >= FILES_HIST_MAX) {
        for (i32 i = 1; i < FILES_HIST_MAX; i++) {
            t->hist_vol[i - 1] = t->hist_vol[i];
            a_strcpy(t->hist_path[i - 1], t->hist_path[i], FILES_PATH_MAX);
        }
        t->hist_cnt = FILES_HIST_MAX - 1;
    }
    t->hist_vol[t->hist_cnt] = vol;
    a_strcpy(t->hist_path[t->hist_cnt], path, FILES_PATH_MAX);
    t->hist_pos = t->hist_cnt;
    t->hist_cnt++;
}

static void f_navigate(i32 vol, const char *path, bool record_hist) {
    FilesTab *t = f_tab();
    t->src_vol = vol;
    a_strcpy(t->path, (path && path[0]) ? path : "/", sizeof(t->path));
    t->sel = 0;
    t->scroll = 0;
    t->filter[0] = 0;
    t->filter_len = 0;
    if (vol < 0) f_set_expanded(t->path, true);
    if (record_hist) f_hist_push(t, t->src_vol, t->path);
    f_refresh();
}

static void f_init_tab(FilesTab *t, i32 vol, const char *path, u8 view) {
    a_memset(t, 0, sizeof(*t));
    t->src_vol = vol;
    a_strcpy(t->path, path, sizeof(t->path));
    t->view_mode = view;
    t->sort_by = FILES_SORT_NAME;
    t->hist_cnt = 0;
    t->hist_pos = -1;
    f_hist_push(t, vol, path);
}

static void f_new_tab(void) {
    if (g_fs->tab_cnt >= FILES_MAX_TABS) { app_toast("Max 6 tabs open"); return; }
    FilesTab *cur = f_tab();
    i32 idx = g_fs->tab_cnt++;
    f_init_tab(&g_fs->tabs[idx], cur->src_vol, cur->path, cur->view_mode);
    g_fs->cur_tab = idx;
    f_refresh();
}

static void f_close_tab(i32 idx) {
    if (g_fs->tab_cnt <= 1 || idx < 0 || idx >= g_fs->tab_cnt) return;
    for (i32 i = idx + 1; i < g_fs->tab_cnt; i++) {
        a_memcpy(&g_fs->tabs[i - 1], &g_fs->tabs[i], sizeof(FilesTab));
    }
    g_fs->tab_cnt--;
    if (g_fs->cur_tab >= g_fs->tab_cnt) g_fs->cur_tab = g_fs->tab_cnt - 1;
    f_refresh();
}

/* ---------- File & Folder Operations ---------- */

static bool f_path_exists(i32 vol_id, const char *path, bool *out_is_dir, u32 *out_size, u16 *out_mode);
static bool f_pick_copy_name(i32 vol_id, const char *dir, const char *orig_name,
                             char *dst_out, usize dst_cap);

static void f_open_in_notes(const FilesItem *it) {
    FilesTab *t = f_tab();
    if (!it || it->is_dir) return;
    if (t->src_vol < 0) {
        app_open_app(APP_NOTES, f_ramfs_rel(it->full_path));
        return;
    }
    if (f_vol_writable(t->src_vol)) {
        char fp[64]; usize pp = 0;
        a_append(fp, &pp, sizeof(fp), "v");
        pp += a_fmt_u64(fp + pp, sizeof(fp) - pp, (u64)t->src_vol);
        a_append(fp, &pp, sizeof(fp), ":");
        a_append(fp, &pp, sizeof(fp), it->full_path);
        app_open_app(APP_NOTES, fp);
        return;
    }
    if (!g_fs->prev_bin && !g_fs->prev_restricted && g_fs->prev_len > 0) {
        char dst[FILES_PATH_MAX];
        f_join_path("/", it->name, dst, sizeof(dst));
        if (f_path_exists(-1, dst, NULL, NULL, NULL)) {
            if (!f_pick_copy_name(-1, "/", it->name, dst, sizeof(dst))) {
                app_toast("Copy exists in RAMFS (not overwritten)");
                return;
            }
        }
        const char *rel = f_ramfs_rel(dst);
        if (rpc_fs_write(rel, (const char *)g_fs->prev_buf, (usize)g_fs->prev_len) == OLIVE_OK) {
            (void)rpc_fs_chmod(rel, 0666);
            app_open_app(APP_NOTES, rel);
            app_toast("Opened copy in RAMFS");
        }
    }
}

static bool f_path_same(i32 vol_a, const char *pa, i32 vol_b, const char *pb) {
    if (vol_a != vol_b) return false;
    if (vol_a < 0) return u_strcmp(pa, pb) == 0;
    return f_strcasecmp(pa, pb) == 0;
}

static i64 f_stat_fat32(u32 vol_id, const char *path, OliveDirEntry *out) {
    if (!g_shm->has_sysinfo || !path || !out) return OLIVE_ERR_ACCESS;
    OliveStorStatReq req;
    a_memset(&req, 0, sizeof(req));
    req.vol_id = vol_id;
    req.entry_ptr = (u64)out;
    a_strcpy(req.path, path, sizeof(req.path));
    return sys_storage_ctl(APP_CAP_SYSINFO, OLIVE_STOR_OP_STAT, (u64)&req);
}

static i64 f_read_fat32_chunk(u32 vol_id, const char *path, u32 offset, u8 *buf, u32 len) {
    if (!g_shm->has_sysinfo || !path || !buf) return OLIVE_ERR_ACCESS;
    OliveStorReadReq req;
    a_memset(&req, 0, sizeof(req));
    req.vol_id = vol_id;
    req.offset = offset;
    req.max_len = len;
    req.buf_ptr = (u64)buf;
    a_strcpy(req.path, path, sizeof(req.path));
    return sys_storage_ctl(APP_CAP_SYSINFO, OLIVE_STOR_OP_READ, (u64)&req);
}

static bool f_path_exists(i32 vol_id, const char *path, bool *out_is_dir, u32 *out_size, u16 *out_mode) {
    if (out_is_dir) *out_is_dir = false;
    if (out_size) *out_size = 0;
    if (out_mode) *out_mode = 0;
    if (!path || !path[0]) return false;
    if (vol_id < 0) {
        const char *rel = f_ramfs_rel(path);
        if (!rel[0]) {
            if (out_is_dir) *out_is_dir = true;
            return true;
        }
        i32 cnt = rpc_fs_list_ex(g_fs->ramfs_raw, RAMFS_MAX_FILES);
        if (cnt < 0) return false;
        g_fs->ramfs_raw_cnt = cnt;
        for (i32 i = 0; i < cnt; i++) {
            if (u_strcmp(g_fs->ramfs_raw[i].name, rel) == 0) {
                if (out_is_dir) *out_is_dir = ((g_fs->ramfs_raw[i].flags & RAMFS_FLAG_DIR) != 0);
                if (out_size) *out_size = g_fs->ramfs_raw[i].size;
                if (out_mode) *out_mode = g_fs->ramfs_raw[i].mode;
                return true;
            }
        }
        return false;
    }
    OliveDirEntry ent;
    a_memset(&ent, 0, sizeof(ent));
    if (f_stat_fat32((u32)vol_id, path, &ent) == OLIVE_OK) {
        if (out_is_dir) *out_is_dir = (ent.is_dir != 0);
        if (out_size) *out_size = ent.size;
        if (out_mode) *out_mode = 0644;
        return true;
    }
    return false;
}

static bool f_pick_copy_name(i32 vol_id, const char *dir, const char *orig_name,
                             char *dst_out, usize dst_cap) {
    for (u32 n = 1; n <= 99; n++) {
        char alt[FILES_NAME_MAX];
        usize ap = 0;
        a_append(alt, &ap, sizeof(alt), "copy");
        if (n >= 2) ap += a_fmt_u64(alt + ap, sizeof(alt) - ap, (u64)n);
        a_append(alt, &ap, sizeof(alt), "_");
        a_append(alt, &ap, sizeof(alt), orig_name);
        if (ap >= FILES_NAME_MAX - 1) return false;
        char cand[FILES_PATH_MAX];
        f_join_path(dir, alt, cand, sizeof(cand));
        if (vol_id < 0 && u_strlen(f_ramfs_rel(cand)) >= RAMFS_MAX_NAME) return false;
        if (!f_path_exists(vol_id, cand, NULL, NULL, NULL)) {
            a_strcpy(dst_out, cand, dst_cap);
            return true;
        }
    }
    return false;
}

static bool f_verify_ramfs_copy(const char *dst_rel, const u8 *expected, u32 expected_len) {
    i64 vgot = rpc_fs_read(dst_rel, (char *)g_fs->ver_buf, RAMFS_MAX_FILE_SZ);
    if (vgot != (i64)expected_len) return false;
    for (u32 i = 0; i < expected_len; i++) {
        if (g_fs->ver_buf[i] != expected[i]) return false;
    }
    return true;
}

static bool f_create_dir(const char *name) {
    if (!name || !name[0]) return false;
    FilesTab *t = f_tab();
    if (!f_vol_writable(t->src_vol)) { app_toast("Volume is read-only"); return false; }
    char fp[FILES_PATH_MAX];
    f_join_path(t->path, name, fp, sizeof(fp));
    if (t->src_vol < 0) {
        if (rpc_fs_mkdir(f_ramfs_rel(fp)) == OLIVE_OK) {
            f_set_expanded(t->path, true);
            f_refresh();
            app_toast("Folder created");
            return true;
        }
    } else {
        if (rpc_stor_mkdir((u32)t->src_vol, fp) == OLIVE_OK) {
            (void)rpc_stor_sync((u32)t->src_vol, 0);
            f_refresh();
            app_toast("Folder created on FAT32");
            return true;
        }
    }
    app_toast("Create folder failed");
    return false;
}

static bool f_create_file(const char *name) {
    if (!name || !name[0]) return false;
    FilesTab *t = f_tab();
    if (!f_vol_writable(t->src_vol)) { app_toast("Volume is read-only"); return false; }
    char fp[FILES_PATH_MAX];
    f_join_path(t->path, name, fp, sizeof(fp));
    if (f_path_exists(t->src_vol, fp, NULL, NULL, NULL)) {
        app_toast("File already exists");
        return false;
    }
    const char *body = "New Olive OS document.\n";
    if (t->src_vol < 0) {
        if (rpc_fs_write(f_ramfs_rel(fp), body, u_strlen(body)) == OLIVE_OK) {
            (void)rpc_fs_chmod(f_ramfs_rel(fp), 0666);
            f_refresh();
            app_toast("Created file");
            return true;
        }
    } else {
        if (rpc_stor_write((u32)t->src_vol, fp, 0, body, (u32)u_strlen(body),
                           OLIVE_WRITE_CREATE | OLIVE_WRITE_TRUNC) >= 0) {
            (void)rpc_stor_sync((u32)t->src_vol, 0);
            f_refresh();
            app_toast("Created file on FAT32");
            return true;
        }
    }
    app_toast("Create file failed");
    return false;
}

static bool f_rename_selected(const char *new_name) {
    if (!new_name || !new_name[0] || g_fs->item_cnt <= 0) return false;
    FilesTab *t = f_tab();
    if (!f_vol_writable(t->src_vol)) { app_toast("Volume is read-only"); return false; }
    FilesItem it;
    a_memcpy(&it, &g_fs->items[t->sel], sizeof(it));
    char dst[FILES_PATH_MAX];
    f_join_path(t->path, new_name, dst, sizeof(dst));
    if (u_strcmp(dst, it.full_path) == 0) return true;
    if (!f_path_same(t->src_vol, it.full_path, t->src_vol, dst) &&
        f_path_exists(t->src_vol, dst, NULL, NULL, NULL)) {
        app_toast("Destination exists (not overwritten)");
        return false;
    }

    if (t->src_vol >= 0) {
        if (rpc_stor_rename((u32)t->src_vol, it.full_path, dst) == OLIVE_OK) {
            if (rpc_stor_sync((u32)t->src_vol, 0) != OLIVE_OK) {
                app_toast("Rename flush failed");
                return false;
            }
            f_refresh();
            app_toast("Renamed on FAT32");
            return true;
        }
        app_toast("Rename failed");
        return false;
    }

    if (it.is_dir) {
        app_toast("Rename directory: move files manually");
        return false;
    }
    i64 got = rpc_fs_read(f_ramfs_rel(it.full_path), (char *)g_fs->io_buf, RAMFS_MAX_FILE_SZ);
    if (got < 0) { app_toast("Permission denied"); return false; }
    if (rpc_fs_write_mode(f_ramfs_rel(dst), (const char *)g_fs->io_buf, (usize)got,
                          it.mode ? it.mode : 0644) != OLIVE_OK) {
        app_toast("Rename failed");
        return false;
    }
    if (g_fs->test_fail_flush || g_fs->test_fail_verify ||
        !f_verify_ramfs_copy(f_ramfs_rel(dst), g_fs->io_buf, (u32)got)) {
        (void)rpc_fs_remove(f_ramfs_rel(dst));
        app_toast("Rename verify failed - source kept");
        return false;
    }
    if (rpc_fs_remove(f_ramfs_rel(it.full_path)) != OLIVE_OK) {
        app_toast("Renamed copy kept; source remove failed");
        f_refresh();
        return false;
    }
    f_refresh();
    app_toast("Renamed file");
    return true;
}

static void f_copy_clip(bool is_cut) {
    FilesTab *t = f_tab();
    if (g_fs->item_cnt <= 0 || t->sel < 0 || t->sel >= g_fs->item_cnt) return;
    const FilesItem *it = &g_fs->items[t->sel];
    if (it->is_dir) { app_toast("Select a file to copy/cut"); return; }
    g_fs->clip.valid = true;
    g_fs->clip.is_cut = is_cut;
    g_fs->clip.is_dir = it->is_dir;
    g_fs->clip.src_vol = t->src_vol;
    a_strcpy(g_fs->clip.full_path, it->full_path, sizeof(g_fs->clip.full_path));
    a_strcpy(g_fs->clip.name, it->name, sizeof(g_fs->clip.name));
    usize pl = u_strlen(it->full_path);
    if (pl > 0) (void)rpc_clip_set(it->full_path, pl, "text/uri-list", 0U);
    app_toast(is_cut ? "Cut to clipboard" : "Copied to clipboard");
}

static bool f_transfer_file(i32 src_vol, const char *src_path, const char *src_name,
                            i32 dst_vol, const char *dst_dir, bool is_cut) {
    if (!f_vol_writable(dst_vol)) { app_toast("Destination is read-only"); return false; }

    char dst[FILES_PATH_MAX];
    f_join_path(dst_dir, src_name, dst, sizeof(dst));
    if (f_path_same(src_vol, src_path, dst_vol, dst)) {
        if (is_cut) {
            g_fs->clip.valid = false;
            app_toast("Already in this folder");
            return true;
        }
        if (!f_pick_copy_name(dst_vol, dst_dir, src_name, dst, sizeof(dst))) {
            app_toast("Destination exists (not overwritten)");
            return false;
        }
    } else if (f_path_exists(dst_vol, dst, NULL, NULL, NULL)) {
        app_toast("Destination exists (not overwritten)");
        return false;
    }

    /* Inspect source type, size, and mode before writing anything */
    bool src_is_dir = false;
    u32 src_size = 0;
    u16 src_mode = 0644;
    if (src_vol < 0) {
        if (!f_path_exists(-1, src_path, &src_is_dir, NULL, &src_mode) || src_is_dir) {
            app_toast("Source unavailable");
            return false;
        }
        i64 got = rpc_fs_read(f_ramfs_rel(src_path), (char *)g_fs->io_buf, RAMFS_MAX_FILE_SZ);
        if (got < 0) { app_toast("Permission denied"); return false; }
        src_size = (u32)got;
    } else {
        OliveDirEntry st;
        a_memset(&st, 0, sizeof(st));
        if (f_stat_fat32((u32)src_vol, src_path, &st) != OLIVE_OK || st.is_dir) {
            app_toast("Source stat failed");
            return false;
        }
        src_size = st.size;
        src_mode = 0644;
    }

    if (dst_vol < 0) {
        if (src_size > RAMFS_MAX_FILE_SZ) {
            app_toast("Too large for RAMFS (max 8 KiB)");
            return false;
        }
        if (u_strlen(f_ramfs_rel(dst)) >= RAMFS_MAX_NAME) {
            app_toast("Destination name too long");
            return false;
        }
    }

    bool dst_created = false;
    const char *fail_msg = "Copy failed - source kept";

    /* Stream the entire file into destination in 8 KiB chunks */
    if (dst_vol < 0) {
        if (src_vol >= 0 && src_size > 0) {
            i64 got = f_read_fat32_chunk((u32)src_vol, src_path, 0, g_fs->io_buf, src_size);
            if (got != (i64)src_size) { fail_msg = "Read failed - source kept"; goto fail_cleanup; }
        }
        if (rpc_fs_write_mode(f_ramfs_rel(dst), (const char *)g_fs->io_buf,
                              (usize)src_size, src_mode ? src_mode : 0644) != OLIVE_OK) {
            goto fail_cleanup;
        }
        dst_created = true;
    } else {
        if (src_size == 0) {
            if (rpc_stor_write((u32)dst_vol, dst, 0, g_fs->io_buf, 0,
                               OLIVE_WRITE_CREATE | OLIVE_WRITE_TRUNC) != 0) {
                goto fail_cleanup;
            }
            dst_created = true;
        } else {
            for (u32 off = 0; off < src_size; ) {
                u32 chunk = src_size - off;
                if (chunk > 8192U) chunk = 8192U;
                const u8 *wp = g_fs->io_buf;
                if (src_vol >= 0) {
                    i64 rg = f_read_fat32_chunk((u32)src_vol, src_path, off, g_fs->io_buf, chunk);
                    if (rg != (i64)chunk) { fail_msg = "Read failed - source kept"; goto fail_cleanup; }
                } else {
                    wp = g_fs->io_buf + off;
                }
                u32 wflags = (off == 0) ? (OLIVE_WRITE_CREATE | OLIVE_WRITE_TRUNC) : 0U;
                i64 wg = rpc_stor_write((u32)dst_vol, dst, off, wp, chunk, wflags);
                if (wg != (i64)chunk) goto fail_cleanup;
                dst_created = true;
                off += chunk;
            }
        }
    }

    /* Flush destination before verification or deleting source */
    if (g_fs->test_fail_flush) {
        fail_msg = "Flush failed - source kept";
        goto fail_cleanup;
    }
    if (dst_vol >= 0 && rpc_stor_sync((u32)dst_vol, 0) != OLIVE_OK) {
        fail_msg = "Flush failed - source kept";
        goto fail_cleanup;
    }

    /* Verify destination size and full byte-for-byte content */
    if (g_fs->test_fail_verify) {
        fail_msg = "Verify failed - source kept";
        goto fail_cleanup;
    }
    if (dst_vol < 0) {
        if (!f_verify_ramfs_copy(f_ramfs_rel(dst), g_fs->io_buf, src_size)) {
            fail_msg = "Verify failed - source kept";
            goto fail_cleanup;
        }
    } else {
        OliveDirEntry dst_st;
        a_memset(&dst_st, 0, sizeof(dst_st));
        if (f_stat_fat32((u32)dst_vol, dst, &dst_st) != OLIVE_OK ||
            dst_st.is_dir || dst_st.size != src_size) {
            fail_msg = "Verify failed - source kept";
            goto fail_cleanup;
        }
        for (u32 off = 0; off < src_size; ) {
            u32 chunk = src_size - off;
            if (chunk > 8192U) chunk = 8192U;
            i64 dg = f_read_fat32_chunk((u32)dst_vol, dst, off, g_fs->ver_buf, chunk);
            if (dg != (i64)chunk) { fail_msg = "Verify failed - source kept"; goto fail_cleanup; }
            const u8 *sp = g_fs->io_buf;
            if (src_vol >= 0) {
                i64 sg = f_read_fat32_chunk((u32)src_vol, src_path, off, g_fs->io_buf, chunk);
                if (sg != (i64)chunk) { fail_msg = "Verify failed - source kept"; goto fail_cleanup; }
            } else {
                sp = g_fs->io_buf + off;
            }
            for (u32 i = 0; i < chunk; i++) {
                if (sp[i] != g_fs->ver_buf[i]) {
                    fail_msg = "Verify failed - source kept";
                    goto fail_cleanup;
                }
            }
            off += chunk;
        }
    }

    /* Delete source ONLY AFTER full stream, flush, and content verification succeed */
    if (is_cut) {
        bool rm_ok = false;
        if (src_vol < 0) {
            rm_ok = (rpc_fs_remove(f_ramfs_rel(src_path)) == OLIVE_OK);
        } else {
            rm_ok = (rpc_stor_unlink((u32)src_vol, src_path) == OLIVE_OK &&
                     rpc_stor_sync((u32)src_vol, 0) == OLIVE_OK);
        }
        if (!rm_ok) {
            f_refresh();
            app_toast("Verified copy saved; source delete failed");
            return false;
        }
        g_fs->clip.valid = false;
    }

    f_refresh();
    app_toast(is_cut ? "Moved & verified file" : "Copied & verified file");
    return true;

fail_cleanup:
    if (dst_created) {
        if (dst_vol < 0) (void)rpc_fs_remove(f_ramfs_rel(dst));
        else {
            (void)rpc_stor_unlink((u32)dst_vol, dst);
            (void)rpc_stor_sync((u32)dst_vol, 0);
        }
    }
    f_refresh();
    app_toast(fail_msg);
    return false;
}

static bool f_paste_clip(void) {
    if (!g_fs->clip.valid || g_fs->clip.is_dir) return false;
    FilesTab *t = f_tab();
    return f_transfer_file(g_fs->clip.src_vol, g_fs->clip.full_path, g_fs->clip.name,
                           t->src_vol, t->path, g_fs->clip.is_cut);
}

static void f_delete_selected(void) {
    FilesTab *t = f_tab();
    if (!f_vol_writable(t->src_vol)) { app_toast("Volume is read-only"); return; }
    if (g_fs->item_cnt <= 0 || t->sel < 0 || t->sel >= g_fs->item_cnt) return;
    const FilesItem *it = &g_fs->items[t->sel];
    if (t->src_vol < 0) {
        if (rpc_fs_remove(f_ramfs_rel(it->full_path)) == OLIVE_OK) {
            f_refresh();
            app_toast("Deleted");
        } else {
            app_toast(it->is_dir ? "Directory not empty" : "Delete failed");
        }
    } else {
        if (rpc_stor_unlink((u32)t->src_vol, it->full_path) == OLIVE_OK) {
            (void)rpc_stor_sync((u32)t->src_vol, 0);
            f_refresh();
            app_toast("Deleted from FAT32");
        } else {
            app_toast("Delete failed");
        }
    }
}

/* ---------- Non-destructive Selftest (`open files selftest`) ---------- */

static void f_run_selftest(void) {
    u32 fail_mask = 0;
    /* 1. Multi-tab create/switch/close */
    i32 orig_tabs = g_fs->tab_cnt;
    f_new_tab();
    if (g_fs->tab_cnt != orig_tabs + 1) fail_mask |= (1U << 0);
    f_navigate(-1, "/home", true);
    if (u_strcmp(f_tab()->path, "/home") != 0) fail_mask |= (1U << 1);
    f_tab()->view_mode = FILES_VIEW_COLUMNS;
    f_refresh();
    if (!(g_fs->parent_cnt > 0 && g_fs->tree_cnt >= 2)) fail_mask |= (1U << 2);

    /* 2. Mkdir, create, non-overwriting copy/rename, flush/verify fail safety in /tmp/filestest */
    f_navigate(-1, "/tmp", true);
    if (!f_create_dir("filestest")) fail_mask |= (1U << 3);
    f_navigate(-1, "/tmp/filestest", true);
    if (!f_create_file("alpha.txt")) fail_mask |= (1U << 4);
    f_tab()->sel = f_find_item_named(g_fs->items, g_fs->item_cnt, "alpha.txt");
    if (f_tab()->sel < 0) fail_mask |= (1U << 5);
    f_copy_clip(false);
    if (!f_paste_clip()) fail_mask |= (1U << 6);
    /* Second copy in same dir must create copy2_alpha.txt, never overwrite copy_alpha.txt */
    if (!f_paste_clip()) fail_mask |= (1U << 9);
    if (!f_path_exists(-1, "/tmp/filestest/copy_alpha.txt", NULL, NULL, NULL) ||
        !f_path_exists(-1, "/tmp/filestest/copy2_alpha.txt", NULL, NULL, NULL)) {
        fail_mask |= (1U << 9);
    }
    /* Rename onto existing file must fail and keep both */
    f_tab()->sel = f_find_item_named(g_fs->items, g_fs->item_cnt, "alpha.txt");
    if (f_rename_selected("copy_alpha.txt")) fail_mask |= (1U << 10);
    if (!f_rename_selected("beta.txt")) fail_mask |= (1U << 7);

    /* Cross-dir overwrite refusal + simulated flush/verify failure keep source intact */
    if (!f_create_dir("sub")) fail_mask |= (1U << 11);
    if (rpc_fs_write("tmp/filestest/sub/beta.txt", "KEEP", 4) != OLIVE_OK) fail_mask |= (1U << 11);
    f_tab()->sel = f_find_item_named(g_fs->items, g_fs->item_cnt, "beta.txt");
    f_copy_clip(true);
    f_navigate(-1, "/tmp/filestest/sub", true);
    if (f_paste_clip()) fail_mask |= (1U << 12); /* must refuse overwrite */
    if (!f_path_exists(-1, "/tmp/filestest/beta.txt", NULL, NULL, NULL)) fail_mask |= (1U << 12);
    char keep_chk[16];
    i64 kr = rpc_fs_read("tmp/filestest/sub/beta.txt", keep_chk, sizeof(keep_chk));
    if (kr != 4 || u_strcmp(keep_chk, "KEEP") != 0) fail_mask |= (1U << 12);
    if (rpc_fs_remove("tmp/filestest/sub/beta.txt") != OLIVE_OK) fail_mask |= (1U << 12);

    g_fs->test_fail_flush = true;
    if (f_paste_clip()) fail_mask |= (1U << 13);
    g_fs->test_fail_flush = false;
    if (!f_path_exists(-1, "/tmp/filestest/beta.txt", NULL, NULL, NULL) ||
        f_path_exists(-1, "/tmp/filestest/sub/beta.txt", NULL, NULL, NULL)) fail_mask |= (1U << 13);

    g_fs->test_fail_verify = true;
    if (f_paste_clip()) fail_mask |= (1U << 14);
    g_fs->test_fail_verify = false;
    if (!f_path_exists(-1, "/tmp/filestest/beta.txt", NULL, NULL, NULL) ||
        f_path_exists(-1, "/tmp/filestest/sub/beta.txt", NULL, NULL, NULL)) fail_mask |= (1U << 14);

    if (!f_paste_clip()) fail_mask |= (1U << 15); /* real move succeeds */
    if (f_path_exists(-1, "/tmp/filestest/beta.txt", NULL, NULL, NULL) ||
        !f_path_exists(-1, "/tmp/filestest/sub/beta.txt", NULL, NULL, NULL)) fail_mask |= (1U << 15);

    /* 3. Cross-process mode 0600 check for SSH private key if present */
    for (i32 i = 0; i < g_fs->ramfs_raw_cnt; i++) {
        if (u_strcmp(g_fs->ramfs_raw[i].name, "home/.ssh/id_ed25519") == 0) {
            char kbuf[64];
            if (rpc_fs_read("home/.ssh/id_ed25519", kbuf, sizeof(kbuf)) >= 0) {
                fail_mask |= (1U << 8);
            }
            for (volatile usize zi = 0; zi < sizeof(kbuf); zi++) ((volatile char *)kbuf)[zi] = 0;
            break;
        }
    }

    /* 4. Disposable FAT32 24 KiB streaming copy/move/verify/no-overwrite test */
    bool fat_tested = false;
    if (g_shm->has_sysinfo && sys_storage_info(APP_CAP_SYSINFO, &g_fs->stor) == OLIVE_OK) {
        i32 tvol = -1;
        for (u32 vi = 0; vi < g_fs->stor.vol_count; vi++) {
            if (g_fs->stor.vols[vi].read_only) continue;
            char tag[48]; a_memset(tag, 0, sizeof(tag));
            i64 tn = f_read_fat32_chunk(vi, "/FILES.TAG", 0, (u8 *)tag, sizeof(tag) - 1);
            if (tn > 0 && u_strcmp(tag, "OLIVE_FILES_TEST_DISPOSABLE\n") == 0) {
                tvol = (i32)vi;
                break;
            }
        }
        if (tvol >= 0) {
            OliveDirEntry bst; a_memset(&bst, 0, sizeof(bst));
            const u32 expect_sz = 24576U;
            if (f_stat_fat32((u32)tvol, "/BIGTEST.BIN", &bst) != OLIVE_OK || bst.size != expect_sz) {
                fail_mask |= (1U << 16);
            } else {
                fat_tested = true;
                (void)rpc_stor_mkdir((u32)tvol, "/FILESTST");
                (void)rpc_stor_mkdir((u32)tvol, "/FILESTST/SUB");
                (void)rpc_stor_sync((u32)tvol, 0);

                /* Copy 24 KiB FAT32 -> FAT32 and verify full size + content */
                if (!f_transfer_file(tvol, "/BIGTEST.BIN", "BIGTEST.BIN", tvol, "/FILESTST", false)) {
                    fail_mask |= (1U << 17);
                }
                /* Refuse overwrite of existing /FILESTST/BIGTEST.BIN */
                if (f_transfer_file(tvol, "/BIGTEST.BIN", "BIGTEST.BIN", tvol, "/FILESTST", false)) {
                    fail_mask |= (1U << 18);
                }
                /* Refuse >8 KiB copy into RAMFS and leave no file behind */
                if (f_transfer_file(tvol, "/BIGTEST.BIN", "BIGTEST.BIN", -1, "/tmp/filestest", false) ||
                    f_path_exists(-1, "/tmp/filestest/BIGTEST.BIN", NULL, NULL, NULL)) {
                    fail_mask |= (1U << 19);
                }
                /* Simulated flush failure on FAT32 Cut+Paste keeps source intact */
                g_fs->test_fail_flush = true;
                if (f_transfer_file(tvol, "/FILESTST/BIGTEST.BIN", "BIGTEST.BIN", tvol, "/FILESTST/SUB", true)) {
                    fail_mask |= (1U << 20);
                }
                g_fs->test_fail_flush = false;
                if (!f_path_exists(tvol, "/FILESTST/BIGTEST.BIN", NULL, NULL, NULL) ||
                    f_path_exists(tvol, "/FILESTST/SUB/BIGTEST.BIN", NULL, NULL, NULL)) {
                    fail_mask |= (1U << 20);
                }
                /* Real FAT32 move succeeds, verifies all 24 KiB, and deletes source */
                if (!f_transfer_file(tvol, "/FILESTST/BIGTEST.BIN", "BIGTEST.BIN", tvol, "/FILESTST/SUB", true)) {
                    fail_mask |= (1U << 21);
                }
                OliveDirEntry mst; a_memset(&mst, 0, sizeof(mst));
                if (f_path_exists(tvol, "/FILESTST/BIGTEST.BIN", NULL, NULL, NULL) ||
                    f_stat_fat32((u32)tvol, "/FILESTST/SUB/BIGTEST.BIN", &mst) != OLIVE_OK ||
                    mst.size != expect_sz) {
                    fail_mask |= (1U << 21);
                }
                for (u32 off = 0; off < expect_sz; off += 8192U) {
                    u32 chunk = expect_sz - off; if (chunk > 8192U) chunk = 8192U;
                    if (f_read_fat32_chunk((u32)tvol, "/BIGTEST.BIN", off, g_fs->io_buf, chunk) != (i64)chunk ||
                        f_read_fat32_chunk((u32)tvol, "/FILESTST/SUB/BIGTEST.BIN", off, g_fs->ver_buf, chunk) != (i64)chunk) {
                        fail_mask |= (1U << 21);
                        break;
                    }
                    for (u32 i = 0; i < chunk; i++) {
                        if (g_fs->io_buf[i] != g_fs->ver_buf[i]) { fail_mask |= (1U << 21); break; }
                    }
                }
                (void)rpc_stor_unlink((u32)tvol, "/FILESTST/SUB/BIGTEST.BIN");
                (void)rpc_stor_unlink((u32)tvol, "/FILESTST/SUB");
                (void)rpc_stor_unlink((u32)tvol, "/FILESTST");
                (void)rpc_stor_sync((u32)tvol, 0);
            }
        }
    }

    /* 5. Cleanup RAMFS */
    (void)rpc_fs_remove("tmp/filestest/sub/beta.txt");
    (void)rpc_fs_remove("tmp/filestest/sub");
    (void)rpc_fs_remove("tmp/filestest/copy_alpha.txt");
    (void)rpc_fs_remove("tmp/filestest/copy2_alpha.txt");
    (void)rpc_fs_remove("tmp/filestest");
    g_fs->clip.valid = false;
    f_close_tab(g_fs->cur_tab);
    f_navigate(-1, "/", false);
    if (fail_mask == 0) {
        const char *msg = fat_tested
            ? "[FILES] Selftest PASS (tree, tabs, miller, mkdir/copy/move/verify/no-overwrite, fat32-24k)\n"
            : "[FILES] Selftest PASS (tree, tabs, miller, mkdir/copy/move/verify/no-overwrite)\n";
        sys_debug_write(APP_CAP_CONSOLE, msg, u_strlen(msg));
        app_toast("Files selftest PASS");
    } else {
        char msg[80]; usize mp = 0;
        a_append(msg, &mp, sizeof(msg), "[FILES] Selftest FAIL (mask=0x");
        mp += a_fmt_hex(msg + mp, sizeof(msg) - mp, fail_mask, 6);
        a_append(msg, &mp, sizeof(msg), ")\n");
        sys_debug_write(APP_CAP_CONSOLE, msg, mp);
        app_toast("Files selftest FAIL");
    }
}

/* ---------- Lifecycle Callbacks ---------- */

static void files_init(void) {
    if (!g_fs) {
        i64 v = sys_vmo_create((sizeof(FilesState) + 4095U) & ~4095ULL);
        if (v > 0) {
            u64 va = 0;
            if (sys_vmo_map((u32)v, 0, VMO_PROT_READ | VMO_PROT_WRITE, &va) == OLIVE_OK && va != 0) {
                g_fstate_vmo = (u32)v;
                g_fstate_va = va;
                g_fs = (FilesState *)va;
            } else {
                sys_cap_close((u32)v);
            }
        }
    }
    if (!g_fs) return;
    a_memset(g_fs, 0, sizeof(*g_fs));
    g_fs->tab_cnt = 1;
    g_fs->cur_tab = 0;
    g_fs->show_preview = true;
    g_fs->new_idx = 1;
    g_fs->last_click_idx = -1;
    f_init_tab(&g_fs->tabs[0], -1, "/", FILES_VIEW_LIST);
    f_set_expanded("/", true);
    f_set_expanded("/home", true);
    g_fs->initialized = true;
    f_refresh();
    app_set_tick(0);
}

static void files_on_close(void) {
    if (g_fstate_va && g_fs) {
        sys_vmo_unmap(g_fstate_va, (sizeof(FilesState) + 4095U) & ~4095ULL);
        g_fstate_va = 0;
        g_fs = NULL;
    }
    if (g_fstate_vmo) {
        sys_cap_close(g_fstate_vmo);
        g_fstate_vmo = 0;
    }
}

static void files_on_open(const char *name, const char *content, u32 len) {
    (void)content; (void)len;
    if (!name || !name[0]) return;
    if (!g_fs) {
        if (u_strcmp(name, "selftest") == 0) {
            const char *msg = "[FILES] Selftest FAIL (no state)\n";
            sys_debug_write(APP_CAP_CONSOLE, msg, u_strlen(msg));
        }
        return;
    }
    if (u_strcmp(name, "selftest") == 0) {
        f_run_selftest();
        return;
    }
    if (name[0] == '/') f_navigate(-1, name, true);
}

/* ---------- Drawing ---------- */

static u32 f_badge_col(const FilesItem *it) {
    if (it->is_dir) return g_th->info;
    const char *ext = f_ext_tag(it);
    if (u_strcmp(ext, "SH") == 0) return g_th->ok;
    if (u_strcmp(ext, "C") == 0) return g_th->accent;
    if (u_strcmp(ext, "BIN") == 0) return g_th->warn;
    return g_th->text_muted;
}

static void draw_hex_preview(i32 x, i32 y, i32 w, i32 h) {
    agfx_set_clip((ARect){ x, y, w, h });
    i32 max_rows = h / 15;
    if (max_rows > 28) max_rows = 28;
    for (i32 r = 0; r < max_rows; r++) {
        i32 off = (g_fs->prev_scroll + r) * 8;
        if (off >= g_fs->prev_len) break;
        char line[72]; usize p = 0;
        p += a_fmt_hex(line + p, sizeof(line) - p, (u64)off, 4);
        a_append(line, &p, sizeof(line), " ");
        for (i32 c = 0; c < 8; c++) {
            if (off + c < g_fs->prev_len) {
                p += a_fmt_hex(line + p, sizeof(line) - p, g_fs->prev_buf[off + c], 2);
                a_append(line, &p, sizeof(line), " ");
            } else {
                a_append(line, &p, sizeof(line), "   ");
            }
        }
        for (i32 c = 0; c < 8 && off + c < g_fs->prev_len; c++) {
            u8 ch = g_fs->prev_buf[off + c];
            if (p + 1 < sizeof(line)) line[p++] = (ch >= 0x20 && ch < 0x7F) ? (char)ch : '.';
        }
        line[p] = 0;
        agfx_draw_text(&g_font_mono13, x, y + r * 15, line, g_th->text_secondary);
    }
    agfx_reset_clip();
}

static void draw_vector_item_icon(i32 x, i32 y, i32 sz, const FilesItem *it) {
    u32 col = f_badge_col(it);
    if (it->is_dir) {
        agfx_fill_rrect(x, y + 6, sz, sz - 8, 5, col);
        agfx_fill_rrect(x, y + 2, sz * 45 / 100, 8, 3, col);
        agfx_fill_rrect(x + 2, y + 9, sz - 4, sz - 13, 3, ARGB(42, 255, 255, 255));
    } else {
        agfx_fill_rrect(x + 4, y + 2, sz - 8, sz - 4, 4, g_th->card_bg_alt);
        agfx_stroke_rrect(x + 4, y + 2, sz - 8, sz - 4, 4, col);
        agfx_fill_rect(x + 9, y + 10, sz - 18, 2, col);
        agfx_fill_rect(x + 9, y + 15, sz - 22, 2, g_th->text_muted);
        agfx_fill_rect(x + 9, y + 20, sz - 20, 2, g_th->text_muted);
    }
}

static void draw_inspector(i32 px, i32 py, i32 pw, i32 ph) {
    FilesTab *t = f_tab();
    agfx_fill_rect(px, py, pw, ph, g_th->sidebar_tint);
    agfx_vline(px, py, ph, g_th->border_subtle);
    if (g_fs->item_cnt == 0 || t->sel < 0 || t->sel >= g_fs->item_cnt) {
        agfx_draw_text_center(&g_font_ui12, (ARect){ px, py, pw, ph }, "Nothing selected", g_th->text_muted);
        return;
    }
    const FilesItem *it = &g_fs->items[t->sel];
    i32 y = py + 12;
    draw_vector_item_icon(px + 12, y, 32, it);
    agfx_draw_text_trunc(&g_font_ui14, px + 52, y + 2, pw - 62, it->name, g_th->text_primary);
    char mstr[11]; f_fmt_mode(it->mode, it->is_dir, mstr);
    char meta[48]; usize mp = 0;
    a_append(meta, &mp, sizeof(meta), f_ext_tag(it));
    a_append(meta, &mp, sizeof(meta), "  ");
    a_append(meta, &mp, sizeof(meta), mstr);
    agfx_draw_text(&g_font_mono13, px + 52, y + 20, meta, g_th->text_muted);
    y += 42;
    agfx_hline(px + 12, y, pw - 24, g_th->border_subtle);
    y += 8;

    /* Metadata rows */
    char sz_s[24];
    if (it->is_dir) {
        usize sp = 0;
        sp += a_fmt_u64(sz_s + sp, sizeof(sz_s) - sp, g_fs->dir_sub_dirs + g_fs->dir_sub_files);
        a_append(sz_s, &sp, sizeof(sz_s), " items");
    } else {
        f_fmt_size(it->size, sz_s, sizeof(sz_s));
    }
    agfx_draw_text(&g_font_ui12, px + 12, y, "Size", g_th->text_muted);
    agfx_draw_text(&g_font_ui12, px + 68, y, sz_s, g_th->text_primary);
    y += 17;
    if (!it->is_dir && !g_fs->prev_bin && !g_fs->prev_restricted) {
        char lw[40]; usize lp = 0;
        lp += a_fmt_u64(lw + lp, sizeof(lw) - lp, g_fs->prev_lines);
        a_append(lw, &lp, sizeof(lw), "L  ");
        lp += a_fmt_u64(lw + lp, sizeof(lw) - lp, g_fs->prev_words);
        a_append(lw, &lp, sizeof(lw), "W");
        agfx_draw_text(&g_font_ui12, px + 12, y, "Stats", g_th->text_muted);
        agfx_draw_text(&g_font_ui12, px + 68, y, lw, g_th->text_primary);
        y += 17;
    } else if (it->is_dir) {
        char ds[36]; f_fmt_size(g_fs->dir_sub_bytes, ds, sizeof(ds));
        agfx_draw_text(&g_font_ui12, px + 12, y, "Data", g_th->text_muted);
        agfx_draw_text(&g_font_ui12, px + 68, y, ds, g_th->text_primary);
        y += 17;
    }

    /* Quick action buttons */
    bool rw = f_vol_writable(t->src_vol);
    i32 bw = (pw - 30) / 2;
    if (!it->is_dir) {
        aui_button((ARect){ px + 12, y + 2, bw, 24 }, "Open", true, false);
        aui_button((ARect){ px + 18 + bw, y + 2, bw, 24 }, "Copy", false, false);
        y += 30;
    }
    if (rw) {
        aui_button((ARect){ px + 12, y + 2, bw, 24 }, "Rename", false, false);
        aui_button((ARect){ px + 18 + bw, y + 2, bw, 24 }, "Delete", false, false);
        y += 30;
    }

    agfx_hline(px + 12, y + 2, pw - 24, g_th->border_subtle);
    y += 10;
    i32 rem_h = (py + ph) - y - 8;
    if (rem_h < 20) return;

    if (it->is_dir) {
        agfx_set_clip((ARect){ px + 10, y, pw - 20, rem_h });
        i32 ry = y;
        for (i32 i = 0; i < g_fs->child_cnt && ry + 18 < py + ph - 6; i++) {
            const FilesItem *ch = &g_fs->child_items[i];
            agfx_draw_text_trunc(&g_font_ui12, px + 14, ry, pw - 28,
                                 ch->name, ch->is_dir ? g_th->info : g_th->text_secondary);
            ry += 18;
        }
        if (g_fs->child_cnt == 0) agfx_draw_text(&g_font_ui12, px + 14, ry, "(empty)", g_th->text_muted);
        agfx_reset_clip();
    } else if (g_fs->prev_restricted) {
        agfx_draw_text(&g_font_ui12, px + 14, y, "[Restricted (mode 0600)]", g_th->warn);
    } else if (g_fs->prev_bin) {
        draw_hex_preview(px + 10, y, pw - 20, rem_h);
    } else {
        agfx_set_clip((ARect){ px + 10, y, pw - 20, rem_h });
        const char *p = (const char *)g_fs->prev_buf;
        i32 row = 0;
        while (*p) {
            const char *nl = p; while (*nl && *nl != '\n') nl++;
            if (row >= g_fs->prev_scroll) {
                i32 ty = y + (row - g_fs->prev_scroll) * 15;
                if (ty + 14 >= py + ph - 6) break;
                agfx_draw_textn(&g_font_mono13, px + 12, ty, p, (usize)(nl - p), g_th->text_primary);
            }
            row++;
            p = (*nl == '\n') ? nl + 1 : nl;
        }
        agfx_reset_clip();
    }
}

static void draw_miller_col(i32 x, i32 y, i32 w, i32 h, const FilesItem *arr, i32 cnt, i32 sel, i32 scroll, bool active) {
    agfx_set_clip((ARect){ x, y, w, h });
    i32 row_h = 26;
    for (i32 i = scroll; i < cnt && y + (i - scroll) * row_h < y + h; i++) {
        i32 ry = y + (i - scroll) * row_h + 2;
        bool is_sel = (i == sel);
        if (is_sel) agfx_fill_rrect(x + 4, ry, w - 8, row_h - 2, 6, active ? g_th->sel_bg : g_th->card_bg_alt);
        agfx_draw_text_trunc(&g_font_ui12, x + 12, ry + 6, w - 34, arr[i].name,
                             is_sel && active ? g_th->accent_text : (arr[i].is_dir ? g_th->info : g_th->text_primary));
        if (arr[i].is_dir) {
            agfx_draw_text(&g_font_ui12, x + w - 18, ry + 6, ">", is_sel && active ? g_th->accent_text : g_th->text_muted);
        }
    }
    if (cnt == 0) agfx_draw_text(&g_font_ui12, x + 12, y + 10, "(empty)", g_th->text_muted);
    agfx_reset_clip();
}

static void files_draw(i32 w, i32 h) {
    if (!g_fs || !g_fs->initialized) {
        agfx_fill_rect(0, 0, w, h, g_th->win_bg);
        agfx_draw_text_center(&g_font_ui14, (ARect){ 0, 0, w, h }, "Files unavailable", g_th->danger);
        return;
    }
    FilesTab *t = f_tab();
    const i32 tabbar_h = 30;
    const i32 toolbar_h = 36;
    const i32 status_h = 24;
    const i32 prompt_h = (g_fs->prompt_mode != FILES_PROMPT_NONE) ? 30 : 0;
    const i32 sw = 196;
    const i32 top_y = tabbar_h + toolbar_h;
    const i32 body_h = h - top_y - status_h - prompt_h;

    agfx_fill_rect(0, 0, w, h, g_th->win_bg);

    /* 1. Tab bar */
    agfx_fill_rect(0, 0, w, tabbar_h, g_th->card_bg_alt);
    agfx_hline(0, tabbar_h - 1, w, g_th->border_subtle);
    i32 tx = 8;
    i32 tw = (w - 50) / (g_fs->tab_cnt > 0 ? g_fs->tab_cnt : 1);
    if (tw > 152) tw = 152;
    if (tw < 76) tw = 76;
    for (i32 i = 0; i < g_fs->tab_cnt; i++) {
        FilesTab *tb = &g_fs->tabs[i];
        bool act = (i == g_fs->cur_tab);
        ARect tr = { tx, 4, tw - 4, tabbar_h - 6 };
        agfx_fill_rrect(tr.x, tr.y, tr.w, tr.h, 6, act ? g_th->sel_bg : g_th->card_bg);
        char lbl[32]; usize lp = 0;
        if (tb->src_vol >= 0 && (u32)tb->src_vol < g_fs->stor.vol_count) {
            a_append(lbl, &lp, sizeof(lbl), g_fs->stor.vols[tb->src_vol].label);
            if (u_strcmp(tb->path, "/") != 0) {
                a_append(lbl, &lp, sizeof(lbl), ":");
                a_append(lbl, &lp, sizeof(lbl), f_basename_ptr(tb->path));
            }
        } else {
            a_append(lbl, &lp, sizeof(lbl), u_strcmp(tb->path, "/") == 0 ? "RAMFS /" : f_basename_ptr(tb->path));
        }
        agfx_draw_text_trunc(&g_font_ui12, tr.x + 8, tr.y + 5, tr.w - (g_fs->tab_cnt > 1 ? 26 : 14),
                             lbl, act ? g_th->accent_text : g_th->text_secondary);
        if (g_fs->tab_cnt > 1) {
            agfx_draw_text(&g_font_ui12, tr.x + tr.w - 15, tr.y + 5, "x",
                           act ? g_th->accent_text : g_th->text_muted);
        }
        tx += tw;
    }
    if (g_fs->tab_cnt < FILES_MAX_TABS) {
        agfx_fill_rrect(tx + 2, 5, 22, 20, 6, g_th->card_bg);
        agfx_draw_text_center(&g_font_ui12, (ARect){ tx + 2, 5, 22, 20 }, "+", g_th->text_primary);
    }

    /* 2. Toolbar + clickable breadcrumbs */
    agfx_fill_rect(0, tabbar_h, w, toolbar_h, g_th->card_bg);
    agfx_hline(0, top_y - 1, w, g_th->border_subtle);
    aui_button((ARect){ 8, tabbar_h + 6, 24, 24 }, "<", false, false);
    aui_button((ARect){ 35, tabbar_h + 6, 24, 24 }, ">", false, false);
    aui_button((ARect){ 62, tabbar_h + 6, 24, 24 }, "^", false, false);

    /* Right-side view/sort/toggle controls */
    i32 rx = w - 8;
    rx -= 38; aui_button((ARect){ rx, tabbar_h + 6, 38, 24 }, "Info", g_fs->show_preview, false);
    rx -= 28; aui_button((ARect){ rx, tabbar_h + 6, 25, 24 }, ".*", t->show_hidden, false);
    const char *slbl = (t->sort_by == FILES_SORT_SIZE) ? "Sz" : (t->sort_by == FILES_SORT_TYPE ? "Tp" : "Nm");
    rx -= 36; aui_button((ARect){ rx, tabbar_h + 6, 33, 24 }, slbl, false, false);
    rx -= 40; aui_button((ARect){ rx, tabbar_h + 6, 37, 24 }, "Cols", t->view_mode == FILES_VIEW_COLUMNS, false);
    rx -= 38; aui_button((ARect){ rx, tabbar_h + 6, 35, 24 }, "Grid", t->view_mode == FILES_VIEW_GRID, false);
    rx -= 38; aui_button((ARect){ rx, tabbar_h + 6, 35, 24 }, "List", t->view_mode == FILES_VIEW_LIST, false);
    rx -= 34; aui_button((ARect){ rx, tabbar_h + 6, 31, 24 }, "Find", t->filter_len > 0 || g_fs->prompt_mode == FILES_PROMPT_SEARCH, false);

    /* Breadcrumb pill bar in [94, rx - 6) */
    i32 bx = 94, bw = rx - 6 - bx;
    if (bw > 60) {
        agfx_fill_rrect(bx, tabbar_h + 6, bw, 24, 6, g_th->term_bg);
        agfx_set_clip((ARect){ bx + 4, tabbar_h + 6, bw - 8, 24 });
        g_fs->crumb_cnt = 0;
        i32 cx = bx + 8;
        const char *root_lbl = (t->src_vol < 0) ? "RAMFS" : g_fs->stor.vols[t->src_vol].label;
        i32 rw_px = agfx_text_w(&g_font_ui12, root_lbl);
        agfx_draw_text(&g_font_ui12, cx, tabbar_h + 11, root_lbl, g_th->accent);
        if (g_fs->crumb_cnt < 10) {
            g_fs->crumb_x0[g_fs->crumb_cnt] = cx - 2;
            g_fs->crumb_x1[g_fs->crumb_cnt] = cx + rw_px + 2;
            a_strcpy(g_fs->crumb_path[g_fs->crumb_cnt], "/", FILES_PATH_MAX);
            g_fs->crumb_cnt++;
        }
        cx += rw_px + 4;
        if (u_strcmp(t->path, "/") != 0) {
            char acc[FILES_PATH_MAX]; acc[0] = 0;
            const char *p = t->path;
            while (*p == '/') p++;
            while (*p && cx < bx + bw - 16) {
                char seg[FILES_NAME_MAX]; usize sp = 0;
                while (*p && *p != '/' && sp + 1 < sizeof(seg)) seg[sp++] = *p++;
                seg[sp] = 0;
                while (*p == '/') p++;
                char next[FILES_PATH_MAX];
                f_join_path(acc[0] ? acc : "/", seg, next, sizeof(next));
                a_strcpy(acc, next, sizeof(acc));
                cx = agfx_draw_text(&g_font_ui12, cx, tabbar_h + 11, "/", g_th->text_muted) + 3;
                i32 sw_px = agfx_text_w(&g_font_ui12, seg);
                agfx_draw_text(&g_font_ui12, cx, tabbar_h + 11, seg, *p ? g_th->text_secondary : g_th->text_primary);
                if (g_fs->crumb_cnt < 10) {
                    g_fs->crumb_x0[g_fs->crumb_cnt] = cx - 2;
                    g_fs->crumb_x1[g_fs->crumb_cnt] = cx + sw_px + 2;
                    a_strcpy(g_fs->crumb_path[g_fs->crumb_cnt], acc, FILES_PATH_MAX);
                    g_fs->crumb_cnt++;
                }
                cx += sw_px + 4;
            }
        }
        agfx_reset_clip();
    }

    /* 3. Left sidebar: Locations + nested expandable Folder Tree + Places */
    agfx_fill_rect(0, top_y, sw, body_h, g_th->sidebar_tint);
    agfx_vline(sw, top_y, body_h, g_th->border_subtle);
    i32 sy = top_y + 10;
    agfx_draw_text(&g_font_ui12, 12, sy, "LOCATIONS", g_th->text_muted);
    sy += 18;
    ARect rr = { 8, sy, sw - 16, 24 };
    agfx_fill_rrect(rr.x, rr.y, rr.w, rr.h, 6, t->src_vol < 0 ? g_th->sel_bg : g_th->card_bg);
    agfx_draw_text(&g_font_ui12, rr.x + 8, rr.y + 5, "RAMFS (rw)",
                   t->src_vol < 0 ? g_th->accent_text : g_th->text_primary);
    sy += 27;
    u32 max_v = g_fs->stor.vol_count > 3U ? 3U : g_fs->stor.vol_count;
    for (u32 v = 0; v < max_v; v++) {
        ARect vr = { 8, sy, sw - 16, 24 };
        bool act = (t->src_vol == (i32)v);
        agfx_fill_rrect(vr.x, vr.y, vr.w, vr.h, 6, act ? g_th->sel_bg : g_th->card_bg);
        char lbl[32]; usize lp = 0;
        a_append(lbl, &lp, sizeof(lbl), g_fs->stor.vols[v].label);
        a_append(lbl, &lp, sizeof(lbl), g_fs->stor.vols[v].read_only ? " (RO)" : (g_fs->stor.vols[v].is_esp ? " (ESP)" : " (RW)"));
        agfx_draw_text_trunc(&g_font_ui12, vr.x + 8, vr.y + 5, vr.w - 14, lbl,
                             act ? g_th->accent_text : g_th->text_primary);
        sy += 27;
    }

    sy += 6;
    agfx_hline(10, sy, sw - 20, g_th->border_subtle);
    sy += 8;
    agfx_draw_text(&g_font_ui12, 12, sy, "FOLDER TREE", g_th->text_muted);
    sy += 18;
    i32 tree_bot = top_y + body_h - 44;
    agfx_set_clip((ARect){ 0, sy, sw, tree_bot - sy });
    for (i32 i = g_fs->tree_scroll; i < g_fs->tree_cnt && sy + 22 < tree_bot; i++) {
        const FilesTreeNode *tn = &g_fs->tree[i];
        bool act = (t->src_vol < 0 && u_strcmp(t->path, tn->path) == 0);
        i32 ind = 8 + (i32)tn->depth * 12;
        if (act) agfx_fill_rrect(6, sy, sw - 12, 21, 5, g_th->sel_bg);
        if (tn->has_children) {
            agfx_draw_text(&g_font_ui12, ind, sy + 4, tn->expanded ? "v" : ">",
                           act ? g_th->accent_text : g_th->text_muted);
        }
        agfx_draw_text_trunc(&g_font_ui12, ind + 12, sy + 4, sw - ind - 20, tn->name,
                             act ? g_th->accent_text : g_th->info);
        sy += 22;
    }
    agfx_reset_clip();

    /* Bottom sidebar create buttons */
    if (f_vol_writable(t->src_vol)) {
        aui_button((ARect){ 8, top_y + body_h - 34, (sw - 20) / 2, 26 }, "+ File", true, false);
        aui_button((ARect){ 12 + (sw - 20) / 2, top_y + body_h - 34, (sw - 20) / 2, 26 }, "+ Dir", false, false);
    } else {
        agfx_fill_rrect(8, top_y + body_h - 32, sw - 16, 24, 6, g_th->accent_soft);
        agfx_draw_text_center(&g_font_ui12, (ARect){ 8, top_y + body_h - 32, sw - 16, 24 }, "Protected / RO", g_th->accent);
    }

    /* 4. Main content area */
    i32 main_x = sw + 1;
    i32 insp_w = (g_fs->show_preview && t->view_mode != FILES_VIEW_COLUMNS && w >= 680) ? 236 : 0;
    i32 main_w = w - main_x - insp_w;

    if (t->view_mode == FILES_VIEW_COLUMNS) {
        i32 c1 = main_w * 28 / 100;
        i32 c2 = main_w * 34 / 100;
        i32 c3 = main_w - c1 - c2;
        draw_miller_col(main_x, top_y, c1, body_h, g_fs->parent_items, g_fs->parent_cnt,
                        t->col_parent_sel, t->col_parent_scroll, false);
        agfx_vline(main_x + c1, top_y, body_h, g_th->border_subtle);
        draw_miller_col(main_x + c1 + 1, top_y, c2 - 1, body_h, g_fs->items, g_fs->item_cnt,
                        t->sel, t->scroll, true);
        agfx_vline(main_x + c1 + c2, top_y, body_h, g_th->border_subtle);
        if (g_fs->item_cnt > 0 && t->sel >= 0 && t->sel < g_fs->item_cnt && g_fs->items[t->sel].is_dir) {
            draw_miller_col(main_x + c1 + c2 + 1, top_y, c3 - 1, body_h,
                            g_fs->child_items, g_fs->child_cnt, -1, 0, false);
        } else {
            draw_inspector(main_x + c1 + c2 + 1, top_y, c3 - 1, body_h);
        }
    } else if (t->view_mode == FILES_VIEW_GRID) {
        agfx_set_clip((ARect){ main_x, top_y, main_w, body_h });
        i32 cell_w = 108, cell_h = 86;
        i32 cols = (main_w - 16) / cell_w;
        if (cols < 1) cols = 1;
        for (i32 i = t->scroll * cols; i < g_fs->item_cnt; i++) {
            i32 idx = i - t->scroll * cols;
            i32 r = idx / cols, c = idx % cols;
            i32 cx = main_x + 10 + c * cell_w;
            i32 cy = top_y + 10 + r * cell_h;
            if (cy >= top_y + body_h) break;
            bool sel = (i == t->sel);
            ARect card = { cx, cy, cell_w - 8, cell_h - 8 };
            agfx_fill_rrect(card.x, card.y, card.w, card.h, 9, sel ? g_th->sel_bg : g_th->card_bg);
            if (sel) agfx_stroke_rrect(card.x, card.y, card.w, card.h, 9, g_th->accent);
            draw_vector_item_icon(card.x + (card.w - 34) / 2, card.y + 8, 34, &g_fs->items[i]);
            agfx_draw_text_trunc(&g_font_ui12, card.x + 6, card.y + 48, card.w - 12,
                                 g_fs->items[i].name, sel ? g_th->accent_text : g_th->text_primary);
            char sb[16];
            if (g_fs->items[i].is_dir) a_strcpy(sb, "Folder", sizeof(sb));
            else f_fmt_size(g_fs->items[i].size, sb, sizeof(sb));
            agfx_draw_text(&g_font_ui12, card.x + 6, card.y + 62, sb,
                           sel ? g_th->accent_text : g_th->text_muted);
        }
        if (g_fs->item_cnt == 0) agfx_draw_text_center(&g_font_ui14, (ARect){ main_x, top_y, main_w, body_h }, "Empty folder", g_th->text_muted);
        agfx_reset_clip();
    } else {
        /* List view with column headers */
        agfx_fill_rect(main_x, top_y, main_w, 24, g_th->card_bg_alt);
        agfx_hline(main_x, top_y + 23, main_w, g_th->border_subtle);
        agfx_draw_text(&g_font_ui12, main_x + 48, top_y + 5, "NAME", g_th->text_muted);
        agfx_draw_text(&g_font_ui12, main_x + main_w - 150, top_y + 5, "MODE", g_th->text_muted);
        agfx_draw_text(&g_font_ui12, main_x + main_w - 64, top_y + 5, "SIZE", g_th->text_muted);

        agfx_set_clip((ARect){ main_x, top_y + 24, main_w, body_h - 24 });
        i32 row_h = 28;
        for (i32 i = t->scroll; i < g_fs->item_cnt; i++) {
            i32 ry = top_y + 26 + (i - t->scroll) * row_h;
            if (ry >= top_y + body_h) break;
            const FilesItem *it = &g_fs->items[i];
            bool sel = (i == t->sel);
            if (sel) agfx_fill_rrect(main_x + 6, ry, main_w - 12, row_h - 2, 6, g_th->sel_bg);
            u32 bcol = f_badge_col(it);
            agfx_fill_rrect(main_x + 12, ry + 5, 30, 16, 4, ARGB(52, (bcol >> 16) & 255, (bcol >> 8) & 255, bcol & 255));
            agfx_draw_text_center(&g_font_ui12, (ARect){ main_x + 12, ry + 5, 30, 16 }, f_ext_tag(it), bcol);
            agfx_draw_text_trunc(&g_font_ui12, main_x + 48, ry + 6, main_w - 206, it->name,
                                 sel ? g_th->accent_text : (it->is_dir ? g_th->info : g_th->text_primary));
            char mstr[11]; f_fmt_mode(it->mode, it->is_dir, mstr);
            agfx_draw_text(&g_font_mono13, main_x + main_w - 150, ry + 6, mstr,
                           sel ? g_th->accent_text : g_th->text_muted);
            char sb[20];
            if (it->is_dir) {
                usize sp = 0;
                if (t->src_vol < 0) {
                    sp += a_fmt_u64(sb + sp, sizeof(sb) - sp, it->child_count);
                    a_append(sb, &sp, sizeof(sb), " it");
                } else a_strcpy(sb, "<DIR>", sizeof(sb));
            } else {
                f_fmt_size(it->size, sb, sizeof(sb));
            }
            agfx_draw_text(&g_font_ui12, main_x + main_w - 64, ry + 6, sb,
                           sel ? g_th->accent_text : g_th->text_secondary);
        }
        if (g_fs->item_cnt == 0) agfx_draw_text_center(&g_font_ui14, (ARect){ main_x, top_y + 24, main_w, body_h - 24 }, "Empty folder", g_th->text_muted);
        agfx_reset_clip();
    }

    if (insp_w > 0) draw_inspector(w - insp_w, top_y, insp_w, body_h);

    /* 5. Optional inline prompt bar */
    i32 st_y = h - status_h;
    if (prompt_h > 0) {
        i32 py = st_y - prompt_h;
        agfx_fill_rect(0, py, w, prompt_h, g_th->card_bg);
        agfx_hline(0, py, w, g_th->accent);
        const char *plbl = (g_fs->prompt_mode == FILES_PROMPT_SEARCH) ? "Filter (*=recursive): "
                         : (g_fs->prompt_mode == FILES_PROMPT_MKDIR)  ? "New folder name: "
                         : (g_fs->prompt_mode == FILES_PROMPT_NEWF)   ? "New file name: "
                                                                      : "Rename to: ";
        i32 px = agfx_draw_text(&g_font_ui12, 12, py + 8, plbl, g_th->accent);
        px = agfx_draw_textn(&g_font_mono13, px, py + 7, g_fs->prompt_buf, g_fs->prompt_len, g_th->text_primary);
        agfx_fill_rect(px + 2, py + 8, 6, 14, g_th->accent);
    }

    /* 6. Status bar */
    agfx_fill_rect(0, st_y, w, status_h, g_th->card_bg_alt);
    agfx_hline(0, st_y, w, g_th->border_subtle);
    char foot[128]; usize fp = 0;
    fp += a_fmt_u64(foot + fp, sizeof(foot) - fp, (u64)g_fs->item_cnt);
    a_append(foot, &fp, sizeof(foot), " item(s)");
    if (t->filter_len > 0) {
        a_append(foot, &fp, sizeof(foot), "  |  filter: ");
        a_append(foot, &fp, sizeof(foot), t->filter);
    }
    if (g_fs->clip.valid) {
        a_append(foot, &fp, sizeof(foot), g_fs->clip.is_cut ? "  |  cut: " : "  |  copied: ");
        a_append(foot, &fp, sizeof(foot), g_fs->clip.name);
    }
    agfx_draw_text(&g_font_ui12, 12, st_y + 5, foot, g_th->text_secondary);
    const char *hints = "Ctrl+T tab  Ctrl+F find  Ctrl+C/X/V  Ctrl+R rename";
    i32 hw = agfx_text_w(&g_font_ui12, hints);
    if (hw + 220 < w) agfx_draw_text(&g_font_ui12, w - hw - 12, st_y + 5, hints, g_th->text_muted);
}

/* ---------- Input Handling ---------- */

static void f_activate_item(i32 idx) {
    FilesTab *t = f_tab();
    if (idx < 0 || idx >= g_fs->item_cnt) return;
    t->sel = idx;
    const FilesItem *it = &g_fs->items[idx];
    if (it->is_dir) {
        f_navigate(t->src_vol, it->full_path, true);
    } else {
        f_open_in_notes(it);
    }
}

static void f_go_back(void) {
    FilesTab *t = f_tab();
    if (t->hist_pos > 0) {
        t->hist_pos--;
        f_navigate(t->hist_vol[t->hist_pos], t->hist_path[t->hist_pos], false);
    }
}

static void f_go_fwd(void) {
    FilesTab *t = f_tab();
    if (t->hist_pos + 1 < t->hist_cnt) {
        t->hist_pos++;
        f_navigate(t->hist_vol[t->hist_pos], t->hist_path[t->hist_pos], false);
    }
}

static void f_go_up(void) {
    FilesTab *t = f_tab();
    if (u_strcmp(t->path, "/") == 0) return;
    char par[FILES_PATH_MAX];
    f_parent_dir(t->path, par, sizeof(par));
    f_navigate(t->src_vol, par, true);
}

static void f_open_prompt(u8 mode, const char *initial) {
    g_fs->prompt_mode = mode;
    a_strcpy(g_fs->prompt_buf, initial ? initial : "", sizeof(g_fs->prompt_buf));
    g_fs->prompt_len = u_strlen(g_fs->prompt_buf);
}

static void files_key(u32 key, u32 mods) {
    if (!g_fs || !g_fs->initialized) return;
    FilesTab *t = f_tab();

    if (g_fs->prompt_mode != FILES_PROMPT_NONE) {
        if (key == OLIVE_KEY_ESC) {
            g_fs->prompt_mode = FILES_PROMPT_NONE;
            return;
        }
        if (key == '\n' || key == '\r') {
            g_fs->prompt_buf[g_fs->prompt_len] = 0;
            u8 pm = g_fs->prompt_mode;
            g_fs->prompt_mode = FILES_PROMPT_NONE;
            if (pm == FILES_PROMPT_SEARCH) {
                a_strcpy(t->filter, g_fs->prompt_buf, sizeof(t->filter));
                t->filter_len = u_strlen(t->filter);
                t->sel = 0; t->scroll = 0;
                f_refresh();
            } else if (pm == FILES_PROMPT_MKDIR) {
                (void)f_create_dir(g_fs->prompt_buf);
            } else if (pm == FILES_PROMPT_NEWF) {
                (void)f_create_file(g_fs->prompt_buf);
            } else if (pm == FILES_PROMPT_RENAME) {
                (void)f_rename_selected(g_fs->prompt_buf);
            }
            return;
        }
        if (key == '\b' || key == 127) {
            if (g_fs->prompt_len > 0) g_fs->prompt_buf[--g_fs->prompt_len] = 0;
            if (g_fs->prompt_mode == FILES_PROMPT_SEARCH) {
                a_strcpy(t->filter, g_fs->prompt_buf, sizeof(t->filter));
                t->filter_len = g_fs->prompt_len;
                f_refresh();
            }
            return;
        }
        if (key >= 0x20 && key < 0x7F && g_fs->prompt_len + 1 < sizeof(g_fs->prompt_buf)) {
            g_fs->prompt_buf[g_fs->prompt_len++] = (char)key;
            g_fs->prompt_buf[g_fs->prompt_len] = 0;
            if (g_fs->prompt_mode == FILES_PROMPT_SEARCH) {
                a_strcpy(t->filter, g_fs->prompt_buf, sizeof(t->filter));
                t->filter_len = g_fs->prompt_len;
                f_refresh();
            }
        }
        return;
    }

    if (mods & OLIVE_MOD_CTRL) {
        if (key == 't' || key == 'T') { f_new_tab(); return; }
        if (key == 'w' || key == 'W') { f_close_tab(g_fs->cur_tab); return; }
        if (key == OLIVE_KEY_TAB) { g_fs->cur_tab = (g_fs->cur_tab + 1) % g_fs->tab_cnt; f_refresh(); return; }
        if (key >= '1' && key <= '6') {
            i32 idx = (i32)(key - '1');
            if (idx < g_fs->tab_cnt) { g_fs->cur_tab = idx; f_refresh(); }
            return;
        }
        if (key == 'f' || key == 'F') { f_open_prompt(FILES_PROMPT_SEARCH, t->filter); return; }
        if (key == 'n' || key == 'N') {
            if (mods & OLIVE_MOD_SHIFT) f_open_prompt(FILES_PROMPT_MKDIR, "newdir");
            else f_open_prompt(FILES_PROMPT_NEWF, "note.txt");
            return;
        }
        if (key == 'r' || key == 'R') {
            if (g_fs->item_cnt > 0) f_open_prompt(FILES_PROMPT_RENAME, g_fs->items[t->sel].name);
            return;
        }
        if (key == 'c' || key == 'C') {
            if ((mods & OLIVE_MOD_SHIFT) && g_fs->item_cnt > 0 && t->sel >= 0 && t->sel < g_fs->item_cnt) {
                const char *fp = g_fs->items[t->sel].full_path;
                usize fpl = u_strlen(fp);
                if (fpl > 0 && rpc_clip_set(fp, fpl, "text/plain", 0U) == OLIVE_OK) {
                    app_toast("Copied path");
                }
                return;
            }
            f_copy_clip(false);
            return;
        }
        if (key == 'x' || key == 'X') { f_copy_clip(true); return; }
        if (key == 'v' || key == 'V') { (void)f_paste_clip(); return; }
        if (key == 'h' || key == 'H') { t->show_hidden = !t->show_hidden; f_refresh(); return; }
    }

    if (key == '/') { f_open_prompt(FILES_PROMPT_SEARCH, t->filter); return; }
    if (key == OLIVE_KEY_UP && t->sel > 0) { t->sel--; f_load_preview(); return; }
    if (key == OLIVE_KEY_DOWN && t->sel + 1 < g_fs->item_cnt) { t->sel++; f_load_preview(); return; }
    if (key == OLIVE_KEY_LEFT) { f_go_up(); return; }
    if (key == OLIVE_KEY_RIGHT && g_fs->item_cnt > 0 && g_fs->items[t->sel].is_dir) {
        f_navigate(t->src_vol, g_fs->items[t->sel].full_path, true);
        return;
    }
    if (key == '\n' || key == '\r') { f_activate_item(t->sel); return; }
    if (key == '\b' || key == 127) { f_go_up(); return; }
    if (key == OLIVE_KEY_DELETE) { f_delete_selected(); return; }
}

static void files_scroll(i32 dy) {
    if (!g_fs || !g_fs->initialized) return;
    FilesTab *t = f_tab();
    t->scroll += dy;
    if (t->scroll < 0) t->scroll = 0;
    if (t->scroll > g_fs->item_cnt) t->scroll = g_fs->item_cnt > 0 ? g_fs->item_cnt - 1 : 0;
}

static void files_mouse(i32 x, i32 y, i32 dx, i32 dy, u32 buttons, u32 evt_type, u32 btn_code, bool pressed) {
    (void)dx; (void)dy; (void)buttons; (void)btn_code;
    if (!g_fs || !g_fs->initialized || evt_type != OLIVE_EVT_MOUSE_BTN || !pressed) return;
    FilesTab *t = f_tab();
    const i32 tabbar_h = 30, toolbar_h = 36, status_h = 24;
    const i32 prompt_h = (g_fs->prompt_mode != FILES_PROMPT_NONE) ? 30 : 0;
    const i32 sw = 196, top_y = tabbar_h + toolbar_h;
    const i32 body_h = g_h - top_y - status_h - prompt_h;

    /* 1. Tab bar clicks */
    if (y < tabbar_h) {
        i32 tx = 8;
        i32 tw = (g_w - 50) / (g_fs->tab_cnt > 0 ? g_fs->tab_cnt : 1);
        if (tw > 152) tw = 152;
        if (tw < 76) tw = 76;
        for (i32 i = 0; i < g_fs->tab_cnt; i++) {
            ARect tr = { tx, 4, tw - 4, tabbar_h - 6 };
            if (apt_in(x, y, tr)) {
                if (g_fs->tab_cnt > 1 && x >= tr.x + tr.w - 20) f_close_tab(i);
                else { g_fs->cur_tab = i; f_refresh(); }
                return;
            }
            tx += tw;
        }
        if (g_fs->tab_cnt < FILES_MAX_TABS && apt_in(x, y, (ARect){ tx + 2, 5, 22, 20 })) {
            f_new_tab();
        }
        return;
    }

    /* 2. Toolbar clicks */
    if (y < top_y) {
        if (apt_in(x, y, (ARect){ 8, tabbar_h + 6, 24, 24 })) { f_go_back(); return; }
        if (apt_in(x, y, (ARect){ 35, tabbar_h + 6, 24, 24 })) { f_go_fwd(); return; }
        if (apt_in(x, y, (ARect){ 62, tabbar_h + 6, 24, 24 })) { f_go_up(); return; }
        i32 rx = g_w - 8;
        rx -= 38; if (apt_in(x, y, (ARect){ rx, tabbar_h + 6, 38, 24 })) { g_fs->show_preview = !g_fs->show_preview; return; }
        rx -= 28; if (apt_in(x, y, (ARect){ rx, tabbar_h + 6, 25, 24 })) { t->show_hidden = !t->show_hidden; f_refresh(); return; }
        rx -= 36; if (apt_in(x, y, (ARect){ rx, tabbar_h + 6, 33, 24 })) {
            if (t->sort_by == FILES_SORT_NAME) t->sort_by = FILES_SORT_SIZE;
            else if (t->sort_by == FILES_SORT_SIZE) t->sort_by = FILES_SORT_TYPE;
            else { t->sort_by = FILES_SORT_NAME; t->sort_desc = !t->sort_desc; }
            f_refresh(); return;
        }
        rx -= 40; if (apt_in(x, y, (ARect){ rx, tabbar_h + 6, 37, 24 })) { t->view_mode = FILES_VIEW_COLUMNS; f_refresh(); return; }
        rx -= 38; if (apt_in(x, y, (ARect){ rx, tabbar_h + 6, 35, 24 })) { t->view_mode = FILES_VIEW_GRID; return; }
        rx -= 38; if (apt_in(x, y, (ARect){ rx, tabbar_h + 6, 35, 24 })) { t->view_mode = FILES_VIEW_LIST; return; }
        rx -= 34; if (apt_in(x, y, (ARect){ rx, tabbar_h + 6, 31, 24 })) { f_open_prompt(FILES_PROMPT_SEARCH, t->filter); return; }
        for (i32 i = 0; i < g_fs->crumb_cnt; i++) {
            if (x >= g_fs->crumb_x0[i] && x <= g_fs->crumb_x1[i]) {
                f_navigate(t->src_vol, g_fs->crumb_path[i], true);
                return;
            }
        }
        return;
    }

    /* 3. Sidebar clicks */
    if (x < sw) {
        i32 sy = top_y + 28;
        if (apt_in(x, y, (ARect){ 8, sy, sw - 16, 24 })) { f_navigate(-1, "/", true); return; }
        sy += 27;
        u32 max_v = g_fs->stor.vol_count > 3U ? 3U : g_fs->stor.vol_count;
        for (u32 v = 0; v < max_v; v++) {
            if (apt_in(x, y, (ARect){ 8, sy, sw - 16, 24 })) { f_navigate((i32)v, "/", true); return; }
            sy += 27;
        }
        sy += 32;
        if (f_vol_writable(t->src_vol) && y >= top_y + body_h - 34) {
            if (x < sw / 2) {
                char def[24]; usize np = 0;
                a_append(def, &np, sizeof(def), "DOC");
                np += a_fmt_u64(def + np, sizeof(def) - np, (u64)g_fs->new_idx++);
                a_append(def, &np, sizeof(def), ".TXT");
                f_open_prompt(FILES_PROMPT_NEWF, def);
            } else {
                f_open_prompt(FILES_PROMPT_MKDIR, "newdir");
            }
            return;
        }
        for (i32 i = g_fs->tree_scroll; i < g_fs->tree_cnt && sy + 22 < top_y + body_h - 44; i++) {
            if (y >= sy && y < sy + 22) {
                FilesTreeNode *tn = &g_fs->tree[i];
                i32 ind = 8 + (i32)tn->depth * 12;
                if (tn->has_children && x >= ind - 2 && x <= ind + 14) {
                    f_set_expanded(tn->path, !tn->expanded);
                    f_rebuild_tree();
                } else {
                    f_navigate(-1, tn->path, true);
                }
                return;
            }
            sy += 22;
        }
        return;
    }

    /* 4. Inspector action buttons */
    i32 main_x = sw + 1;
    i32 insp_w = (g_fs->show_preview && t->view_mode != FILES_VIEW_COLUMNS && g_w >= 680) ? 236 : 0;
    i32 main_w = g_w - main_x - insp_w;
    if (insp_w > 0 && x >= g_w - insp_w && g_fs->item_cnt > 0) {
        i32 px = g_w - insp_w;
        i32 bw = (insp_w - 30) / 2;
        const FilesItem *it = &g_fs->items[t->sel];
        i32 by = top_y + ((it->is_dir || (!g_fs->prev_bin && !g_fs->prev_restricted)) ? 96 : 79);
        if (!it->is_dir) {
            if (apt_in(x, y, (ARect){ px + 12, by, bw, 24 })) { f_open_in_notes(it); return; }
            if (apt_in(x, y, (ARect){ px + 18 + bw, by, bw, 24 })) { f_copy_clip(false); return; }
            by += 30;
        }
        if (f_vol_writable(t->src_vol)) {
            if (apt_in(x, y, (ARect){ px + 12, by, bw, 24 })) { f_open_prompt(FILES_PROMPT_RENAME, it->name); return; }
            if (apt_in(x, y, (ARect){ px + 18 + bw, by, bw, 24 })) { f_delete_selected(); return; }
        }
        return;
    }

    /* 5. Main view item clicks */
    u64 now = sys_get_time_ns();
    i32 hit = -1;
    if (t->view_mode == FILES_VIEW_COLUMNS) {
        i32 c1 = main_w * 28 / 100;
        i32 c2 = main_w * 34 / 100;
        i32 row = (y - top_y) / 26;
        if (x < main_x + c1) {
            i32 idx = t->col_parent_scroll + row;
            if (idx >= 0 && idx < g_fs->parent_cnt) {
                if (g_fs->parent_items[idx].is_dir) f_navigate(t->src_vol, g_fs->parent_items[idx].full_path, true);
            }
            return;
        }
        if (x < main_x + c1 + c2) {
            i32 idx = t->scroll + row;
            if (idx >= 0 && idx < g_fs->item_cnt) hit = idx;
        } else if (g_fs->item_cnt > 0 && g_fs->items[t->sel].is_dir) {
            i32 idx = row;
            if (idx >= 0 && idx < g_fs->child_cnt) {
                if (g_fs->child_items[idx].is_dir) f_navigate(t->src_vol, g_fs->child_items[idx].full_path, true);
                else f_open_in_notes(&g_fs->child_items[idx]);
            }
            return;
        }
    } else if (t->view_mode == FILES_VIEW_GRID) {
        i32 cell_w = 108, cell_h = 86;
        i32 cols = (main_w - 16) / cell_w;
        if (cols < 1) cols = 1;
        i32 c = (x - (main_x + 10)) / cell_w;
        i32 r = (y - (top_y + 10)) / cell_h;
        if (c >= 0 && c < cols && r >= 0) {
            i32 idx = (t->scroll + r) * cols + c;
            if (idx >= 0 && idx < g_fs->item_cnt) hit = idx;
        }
    } else if (y >= top_y + 26) {
        i32 idx = t->scroll + (y - (top_y + 26)) / 28;
        if (idx >= 0 && idx < g_fs->item_cnt) hit = idx;
    }

    if (hit >= 0) {
        bool dbl = (hit == g_fs->last_click_idx && now - g_fs->last_click_ns <= 450000000ULL);
        g_fs->last_click_idx = hit;
        g_fs->last_click_ns = now;
        t->sel = hit;
        if (dbl) {
            f_activate_item(hit);
        } else {
            f_load_preview();
        }
    }
}

static const AppCallbacks g_files_cb = {
    .init = files_init,
    .draw = files_draw,
    .on_key = files_key,
    .on_mouse = files_mouse,
    .on_scroll = files_scroll,
    .on_open_file = files_on_open,
    .on_close = files_on_close,
};
const AppCallbacks *app_files_cb(void) { return &g_files_cb; }

/* ================= NOTES APP (upgraded editor w/ word/line count) ================= */

#define NOTE_CAP 2048
static char g_note_name[64] = "NOTES.TXT";
static char g_note_buf[NOTE_CAP];
static usize g_note_len = 0;
static bool g_note_dirty = false;
static usize g_note_cur = 0;
static isize g_note_sel_a = -1;
static isize g_note_sel_b = -1;
static char g_note_clip_tmp[NOTE_CAP];

static void notes_sel_clear(void) { g_note_sel_a = -1; g_note_sel_b = -1; }
static bool notes_has_sel(void) {
    return g_note_sel_a >= 0 && g_note_sel_b >= 0 && g_note_sel_a != g_note_sel_b;
}
static void notes_sel_bounds(usize *out_a, usize *out_b) {
    isize a = g_note_sel_a, b = g_note_sel_b;
    if (a > b) { isize t = a; a = b; b = t; }
    if (a < 0) a = 0;
    if ((usize)b > g_note_len) b = (isize)g_note_len;
    *out_a = (usize)a;
    *out_b = (usize)b;
}
static void notes_copy(bool cut) {
    usize a = 0, b = g_note_len;
    if (notes_has_sel()) notes_sel_bounds(&a, &b);
    if (b <= a) return;
    if (rpc_clip_set(g_note_buf + a, b - a, "text/plain", 0U) == OLIVE_OK) {
        app_toast(cut ? "Cut to clipboard" : "Copied to clipboard");
    }
    if (cut) {
        usize rem = g_note_len - b;
        for (usize i = 0; i < rem; i++) g_note_buf[a + i] = g_note_buf[b + i];
        g_note_len = a + rem;
        g_note_buf[g_note_len] = 0;
        g_note_cur = a;
        notes_sel_clear();
        g_note_dirty = true;
    }
}
static void notes_paste(void) {
    u32 flags = 0U, seq = 0U;
    i64 got = rpc_clip_get(g_note_clip_tmp, sizeof(g_note_clip_tmp), NULL, 0, &flags, &seq);
    if (got <= 0) return;
    if (notes_has_sel()) {
        usize a = 0, b = 0; notes_sel_bounds(&a, &b);
        usize rem = g_note_len - b;
        for (usize i = 0; i < rem; i++) g_note_buf[a + i] = g_note_buf[b + i];
        g_note_len = a + rem;
        g_note_buf[g_note_len] = 0;
        g_note_cur = a;
        notes_sel_clear();
    }
    usize ins = (usize)got;
    if (g_note_len + ins >= NOTE_CAP) ins = NOTE_CAP - 1 - g_note_len;
    if (ins > 0) {
        if (g_note_cur > g_note_len) g_note_cur = g_note_len;
        for (usize i = g_note_len; i > g_note_cur; i--) g_note_buf[i + ins - 1] = g_note_buf[i - 1];
        a_memcpy(g_note_buf + g_note_cur, g_note_clip_tmp, ins);
        g_note_len += ins;
        g_note_cur += ins;
        g_note_buf[g_note_len] = 0;
        g_note_dirty = true;
    }
    if (flags & OLIVE_CLIP_FLAG_SENSITIVE) clip_scrub_mem(g_note_clip_tmp, (usize)got);
}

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
    g_note_cur = g_note_len;
    notes_sel_clear();
    g_note_dirty = false;
    app_set_tick(0);
}

static void notes_open_file(const char *name, const char *content, u32 len) {
    if (name && name[0]) {
        if (u_strcmp(name, "selftest") == 0) {
            char in_buf[128]; in_buf[0] = 0;
            u32 flags = 0U, seq = 0U;
            i64 got = rpc_clip_get(in_buf, sizeof(in_buf), NULL, 0, &flags, &seq);
            static const char k_out[] = "notes-to-term-clip";
            i64 wrc = rpc_clip_set(k_out, sizeof(k_out) - 1, "text/plain", 0U);
            char rb[64]; rb[0] = 0;
            i64 rbn = rpc_clip_get(rb, sizeof(rb), NULL, 0, &flags, &seq);
            if (got >= 0 && wrc == OLIVE_OK && rbn == (i64)(sizeof(k_out) - 1) && u_strcmp(rb, k_out) == 0) {
                char msg[192]; usize mp = 0;
                a_append(msg, &mp, sizeof(msg), "[NOTES] Clipboard selftest PASS (in=");
                a_append(msg, &mp, sizeof(msg), in_buf);
                a_append(msg, &mp, sizeof(msg), " out=");
                a_append(msg, &mp, sizeof(msg), rb);
                a_append(msg, &mp, sizeof(msg), ")\n");
                u_print(msg);
            } else {
                u_print("[NOTES] Clipboard selftest FAIL\n");
            }
            return;
        }
        if (len > 0 && content) {
            a_strcpy(g_note_name, name, sizeof(g_note_name));
            usize n = len < NOTE_CAP - 1 ? len : NOTE_CAP - 1;
            a_memcpy(g_note_buf, content, n);
            g_note_buf[n] = 0;
            g_note_len = n;
            g_note_cur = n;
            notes_sel_clear();
            g_note_dirty = false;
            app_send_action(ACT_SET_SUBTITLE, 0, g_note_name);
        } else {
            notes_load(name);
            g_note_cur = g_note_len;
            notes_sel_clear();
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
    aui_button((ARect){ w - 296, 7, 60, 28 }, "Copy", false, false);
    aui_button((ARect){ w - 230, 7, 62, 28 }, "Paste", false, false);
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
    bool has_sel = notes_has_sel();
    usize sa = 0, sb = 0;
    if (has_sel) notes_sel_bounds(&sa, &sb);
    while (y + 18 < h - 34) {
        const char *nl = p;
        while (*nl && *nl != '\n') nl++;
        usize ls = (usize)(p - g_note_buf);
        usize le = (usize)(nl - g_note_buf);
        if (has_sel && sb > ls && sa < le) {
            usize hs = sa > ls ? sa : ls;
            usize he = sb < le ? sb : le;
            i32 sx0 = 18 + agfx_text_wn(&g_font_mono13, p, hs - ls);
            i32 sx1 = 18 + agfx_text_wn(&g_font_mono13, p, he - ls);
            agfx_fill_rect(sx0, y - 1, sx1 > sx0 ? (sx1 - sx0) : 4, 17, g_th->accent_soft);
        }
        agfx_draw_textn(&g_font_mono13, 18, y, p, (usize)(nl - p), g_th->text_primary);
        if (g_note_cur >= ls && g_note_cur <= le) {
            i32 cx = 18 + agfx_text_wn(&g_font_mono13, p, g_note_cur - ls);
            agfx_fill_rect(cx + 1, y + 1, 2, 16, g_th->accent);
        }
        if (!*nl) break;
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
    if (mods & OLIVE_MOD_CTRL) {
        if (key == 's' || key == 'S') { notes_save(); return; }
        if (key == 'a' || key == 'A') { g_note_sel_a = 0; g_note_sel_b = (isize)g_note_len; g_note_cur = g_note_len; return; }
        if (key == 'c' || key == 'C') { notes_copy(false); return; }
        if (key == 'x' || key == 'X') { notes_copy(true); return; }
        if (key == 'v' || key == 'V') { notes_paste(); return; }
        return;
    }
    if (key == OLIVE_KEY_LEFT) { if (g_note_cur > 0) g_note_cur--; notes_sel_clear(); return; }
    if (key == OLIVE_KEY_RIGHT) { if (g_note_cur < g_note_len) g_note_cur++; notes_sel_clear(); return; }
    if (key == OLIVE_KEY_HOME) { g_note_cur = 0; notes_sel_clear(); return; }
    if (key == OLIVE_KEY_END) { g_note_cur = g_note_len; notes_sel_clear(); return; }
    if (key == '\b' || key == 127) {
        if (notes_has_sel()) {
            usize a = 0, b = 0; notes_sel_bounds(&a, &b);
            usize rem = g_note_len - b;
            for (usize i = 0; i < rem; i++) g_note_buf[a + i] = g_note_buf[b + i];
            g_note_len = a + rem; g_note_buf[g_note_len] = 0; g_note_cur = a;
            notes_sel_clear(); g_note_dirty = true;
        } else if (g_note_cur > 0) {
            for (usize i = g_note_cur - 1; i + 1 < g_note_len; i++) g_note_buf[i] = g_note_buf[i + 1];
            g_note_len--; g_note_cur--; g_note_buf[g_note_len] = 0; g_note_dirty = true;
        }
    } else if (key == '\n' || key == '\r' || (key >= 0x20 && key < 0x7F)) {
        char ch = (key == '\n' || key == '\r') ? '\n' : (char)key;
        if (notes_has_sel()) {
            usize a = 0, b = 0; notes_sel_bounds(&a, &b);
            usize rem = g_note_len - b;
            for (usize i = 0; i < rem; i++) g_note_buf[a + i] = g_note_buf[b + i];
            g_note_len = a + rem; g_note_cur = a; notes_sel_clear();
        }
        if (g_note_len + 1 < NOTE_CAP) {
            if (g_note_cur > g_note_len) g_note_cur = g_note_len;
            for (usize i = g_note_len; i > g_note_cur; i--) g_note_buf[i] = g_note_buf[i - 1];
            g_note_buf[g_note_cur++] = ch;
            g_note_len++;
            g_note_buf[g_note_len] = 0;
            g_note_dirty = true;
        }
    }
}

static void notes_mouse(i32 x, i32 y, i32 dx, i32 dy, u32 buttons, u32 evt_type, u32 btn_code, bool pressed) {
    (void)dx; (void)dy; (void)buttons; (void)btn_code;
    if (evt_type != OLIVE_EVT_MOUSE_BTN || !pressed) return;
    if (apt_in(x, y, (ARect){ g_w - 82, 7, 68, 28 })) notes_save();
    else if (apt_in(x, y, (ARect){ g_w - 160, 7, 70, 28 })) { g_note_buf[0] = 0; g_note_len = 0; g_note_cur = 0; notes_sel_clear(); g_note_dirty = true; }
    else if (apt_in(x, y, (ARect){ g_w - 230, 7, 62, 28 })) notes_paste();
    else if (apt_in(x, y, (ARect){ g_w - 296, 7, 60, 28 })) notes_copy(false);
}

static const AppCallbacks g_notes_cb = {
    .init = notes_init,
    .draw = notes_draw,
    .on_key = notes_key,
    .on_mouse = notes_mouse,
    .on_open_file = notes_open_file,
};
const AppCallbacks *app_notes_cb(void) { return &g_notes_cb; }
