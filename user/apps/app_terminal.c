#include "app_sdk.h"
#include "../lib/acpi_user.h"
#include "../lib/posix_sh.h"
#include "../lib/vi_editor.h"

#define TERM_MAX_LINES 320
#define TERM_MAX_COLS  120
#define HIST_MAX       32
#define TERM_INPUT_MAX 512

typedef struct {
    char text[TERM_MAX_COLS];
    u8   color; /* 0=primary, 1=accent, 2=muted, 3=info, 4=warn, 5=danger */
} TermLine;

static TermLine g_lines[TERM_MAX_LINES];
static u32 g_line_count = 0;
static i32 g_scroll = 0;
static char g_input[TERM_INPUT_MAX];
static usize g_in_len = 0;
static usize g_cursor = 0;
static char g_hist[HIST_MAX][TERM_INPUT_MAX];
static i32  g_hist_cnt = 0;
static i32  g_hist_pos = -1;
static bool g_blink_on = true;
static u64  g_last_blink = 0;
static bool g_mirror_serial = true;
static u32  g_curl_vmo = 0;
static u64  g_curl_va = 0;
static u32  g_ssh_vmo = 0;
static u64  g_ssh_va = 0;
static PosixShell g_sh;
static PshBuf *g_hook_out = NULL;
static PshBuf *g_hook_err = NULL;
static ViEditor g_vi;
static bool g_vi_active = false;
static void exec_cmd(const char *raw);
static void push_line(const char *s, u8 color);
static void term_println_c(const char *s, u8 color);

/* ================= TMUX MULTIPLEXER + SSH CLIENT STATE ================= */

#define TMUX_MAX_WINS   4
#define TMUX_MAX_NODES  7
#define TMUX_PANE_POOL  8
#define PANE_MAX_LINES  128
#define PANE_HIST_MAX   12
#define TMUX_VMO_SIZE   (512 * 1024)

typedef struct {
    bool            used;
    u32             id;
    char            title[24];
    TermLine        lines[PANE_MAX_LINES];
    u32             line_count;
    i32             scroll;
    char            input[TERM_INPUT_MAX];
    usize           in_len;
    usize           cursor;
    char            hist[PANE_HIST_MAX][TERM_INPUT_MAX];
    i32             hist_cnt;
    i32             hist_pos;
    PshSessionState sh_state;

    /* Per-pane SSH session & ANSI state */
    i32             ssh_sid;
    char            ssh_label[48];
    u8              ansi_state; /* 0=norm, 1=esc, 2=csi */
    u8              ansi_color;
    char            ansi_csi[24];
    u8              ansi_csi_len;
    bool            ssh_at_line_start;
    bool            ssh_tilde_pending;
    u16             last_cols;
    u16             last_rows;

    /* Copy / scrollback mode */
    bool            copy_mode;
    i32             copy_row;
} TermPane;

typedef struct {
    bool used;
    bool is_leaf;
    bool split_horiz; /* true = top/bottom, false = left/right */
    i32  ratio_pct;   /* 20..80 */
    i32  pane_idx;
    i32  left_node;
    i32  right_node;
} TmuxNode;

typedef struct {
    bool     used;
    char     name[20];
    TmuxNode nodes[TMUX_MAX_NODES];
    i32      root_node;
    i32      active_pane;
    bool     zoomed;
} TmuxWin;

typedef struct {
    char     session_name[20];
    bool     prefix_armed;
    bool     rename_mode;
    char     rename_buf[20];
    usize    rename_len;
    char     paste_buf[512];
    u32      next_pane_id;
    i32      active_win;
    TmuxWin  wins[TMUX_MAX_WINS];
    TermPane panes[TMUX_PANE_POOL];

    /* Last drawn hitboxes for mouse focus & tab bar clicks */
    i32      tab_x0[TMUX_MAX_WINS];
    i32      tab_x1[TMUX_MAX_WINS];
    ARect    pane_rects[TMUX_PANE_POOL];
    bool     pane_visible[TMUX_PANE_POOL];
} TermMux;

_Static_assert(sizeof(TermMux) <= TMUX_VMO_SIZE, "TermMux must fit in 512 KiB VMO");

static u32      g_mux_vmo = 0;
static u64      g_mux_va = 0;
static TermMux *g_mux = NULL;
static i32      g_cur_pane_idx = -1;
static PshSessionState g_default_sh_state;
static bool     g_has_default_sh = false;

static bool     g_ssh_prompt_pass = false;
static bool     g_ssh_prompt_tofu = false;
static char     g_ssh_pending_host[128];
static char     g_ssh_pending_user[64];
static char     g_ssh_pending_key[64];
static u16      g_ssh_pending_port = 22;
static u8       g_ssh_pending_strict = 1;
static u8       g_ssh_pending_hk[640];
static u32      g_ssh_pending_hk_len = 0;
static char     g_ssh_pending_fp[64];

static void mux_save_active(void) {
    if (!g_mux || g_cur_pane_idx < 0 || g_cur_pane_idx >= TMUX_PANE_POOL) return;
    TermPane *p = &g_mux->panes[g_cur_pane_idx];
    if (!p->used) return;
    u32 keep = g_line_count < PANE_MAX_LINES ? g_line_count : PANE_MAX_LINES;
    u32 src_off = g_line_count > PANE_MAX_LINES ? g_line_count - PANE_MAX_LINES : 0;
    for (u32 i = 0; i < keep; i++) p->lines[i] = g_lines[src_off + i];
    p->line_count = keep;
    p->scroll = g_scroll;
    a_memcpy(p->input, g_input, TERM_INPUT_MAX);
    p->in_len = g_in_len;
    p->cursor = g_cursor;
    i32 hkeep = g_hist_cnt < PANE_HIST_MAX ? g_hist_cnt : PANE_HIST_MAX;
    i32 hsrc = g_hist_cnt > PANE_HIST_MAX ? g_hist_cnt - PANE_HIST_MAX : 0;
    for (i32 i = 0; i < hkeep; i++) a_strcpy(p->hist[i], g_hist[hsrc + i], TERM_INPUT_MAX);
    p->hist_cnt = hkeep;
    p->hist_pos = g_hist_pos < hkeep ? g_hist_pos : -1;
    psh_state_save(&g_sh, &p->sh_state);
}

static void mux_load_active(i32 pane_idx) {
    if (!g_mux || pane_idx < 0 || pane_idx >= TMUX_PANE_POOL) return;
    TermPane *p = &g_mux->panes[pane_idx];
    if (!p->used) return;
    g_cur_pane_idx = pane_idx;
    g_line_count = p->line_count;
    for (u32 i = 0; i < p->line_count; i++) g_lines[i] = p->lines[i];
    g_scroll = p->scroll;
    a_memcpy(g_input, p->input, TERM_INPUT_MAX);
    g_in_len = p->in_len;
    g_cursor = p->cursor;
    if (g_cursor > g_in_len) g_cursor = g_in_len;
    g_hist_cnt = p->hist_cnt;
    for (i32 i = 0; i < p->hist_cnt; i++) a_strcpy(g_hist[i], p->hist[i], TERM_INPUT_MAX);
    g_hist_pos = p->hist_pos;
    psh_state_load(&g_sh, &p->sh_state);
}

static void mux_switch_pane(i32 pane_idx) {
    if (!g_mux || pane_idx < 0 || pane_idx >= TMUX_PANE_POOL || !g_mux->panes[pane_idx].used) return;
    if (pane_idx == g_cur_pane_idx) return;
    mux_save_active();
    mux_load_active(pane_idx);
    g_mux->wins[g_mux->active_win].active_pane = pane_idx;
}

static TermPane *mux_cur_pane(void) {
    if (!g_mux || g_cur_pane_idx < 0 || g_cur_pane_idx >= TMUX_PANE_POOL) return NULL;
    return &g_mux->panes[g_cur_pane_idx];
}

static i32 mux_alloc_pane(void) {
    if (!g_mux) return -1;
    for (i32 i = 0; i < TMUX_PANE_POOL; i++) {
        if (!g_mux->panes[i].used) {
            TermPane *p = &g_mux->panes[i];
            a_memset(p, 0, sizeof(*p));
            p->used = true;
            p->id = g_mux->next_pane_id++;
            p->ssh_sid = -1;
            p->ssh_at_line_start = true;
            a_strcpy(p->title, "olive-sh", sizeof(p->title));
            if (g_has_default_sh) psh_memcpy(&p->sh_state, &g_default_sh_state, sizeof(PshSessionState));
            else psh_state_save(&g_sh, &p->sh_state);
            return i;
        }
    }
    return -1;
}

static i32 mux_alloc_node(TmuxWin *w) {
    for (i32 i = 0; i < TMUX_MAX_NODES; i++) {
        if (!w->nodes[i].used) {
            a_memset(&w->nodes[i], 0, sizeof(w->nodes[i]));
            w->nodes[i].used = true;
            w->nodes[i].ratio_pct = 50;
            w->nodes[i].pane_idx = -1;
            w->nodes[i].left_node = -1;
            w->nodes[i].right_node = -1;
            return i;
        }
    }
    return -1;
}

static i32 mux_find_leaf(TmuxWin *w, i32 pane_idx) {
    for (i32 i = 0; i < TMUX_MAX_NODES; i++) {
        if (w->nodes[i].used && w->nodes[i].is_leaf && w->nodes[i].pane_idx == pane_idx) return i;
    }
    return -1;
}

static i32 mux_find_parent(TmuxWin *w, i32 node_idx) {
    for (i32 i = 0; i < TMUX_MAX_NODES; i++) {
        if (w->nodes[i].used && !w->nodes[i].is_leaf &&
            (w->nodes[i].left_node == node_idx || w->nodes[i].right_node == node_idx)) {
            return i;
        }
    }
    return -1;
}

static i32 mux_win_pane_count(TmuxWin *w) {
    i32 c = 0;
    for (i32 i = 0; i < TMUX_MAX_NODES; i++) {
        if (w->nodes[i].used && w->nodes[i].is_leaf) c++;
    }
    return c;
}

static void mux_collect_panes(TmuxWin *w, i32 node_idx, i32 out[TMUX_MAX_NODES], i32 *cnt) {
    if (node_idx < 0 || node_idx >= TMUX_MAX_NODES || !w->nodes[node_idx].used) return;
    TmuxNode *n = &w->nodes[node_idx];
    if (n->is_leaf) {
        if (*cnt < TMUX_MAX_NODES) out[(*cnt)++] = n->pane_idx;
        return;
    }
    mux_collect_panes(w, n->left_node, out, cnt);
    mux_collect_panes(w, n->right_node, out, cnt);
}

static bool mux_any_ssh_active(void) {
    if (!g_mux) return false;
    for (i32 i = 0; i < TMUX_PANE_POOL; i++) {
        if (g_mux->panes[i].used && g_mux->panes[i].ssh_sid >= 0) return true;
    }
    return false;
}

static void mux_update_tick(void) {
    app_set_tick(mux_any_ssh_active() ? 30 : 500);
}

static bool mux_split_active(bool horiz) {
    if (!g_mux) return false;
    TmuxWin *w = &g_mux->wins[g_mux->active_win];
    if (mux_win_pane_count(w) >= 4) { term_println_c("tmux: max 4 panes per window", 4); return false; }
    i32 leaf = mux_find_leaf(w, w->active_pane);
    if (leaf < 0) return false;
    i32 np = mux_alloc_pane();
    i32 ln = mux_alloc_node(w);
    i32 rn = mux_alloc_node(w);
    if (np < 0 || ln < 0 || rn < 0) {
        if (np >= 0) g_mux->panes[np].used = false;
        if (ln >= 0) w->nodes[ln].used = false;
        if (rn >= 0) w->nodes[rn].used = false;
        term_println_c("tmux: no free pane slots", 4);
        return false;
    }
    mux_save_active();
    i32 old_p = w->nodes[leaf].pane_idx;
    w->nodes[ln].is_leaf = true;
    w->nodes[ln].pane_idx = old_p;
    w->nodes[rn].is_leaf = true;
    w->nodes[rn].pane_idx = np;
    w->nodes[leaf].is_leaf = false;
    w->nodes[leaf].split_horiz = horiz;
    w->nodes[leaf].ratio_pct = 50;
    w->nodes[leaf].left_node = ln;
    w->nodes[leaf].right_node = rn;
    w->nodes[leaf].pane_idx = -1;
    w->zoomed = false;
    /* Inherit cwd of parent pane */
    a_strcpy(g_mux->panes[np].sh_state.cwd, g_mux->panes[old_p].sh_state.cwd, PSH_MAX_PATH);
    mux_switch_pane(np);
    return true;
}

static bool mux_new_window(const char *name) {
    if (!g_mux) return false;
    i32 wi = -1;
    for (i32 i = 0; i < TMUX_MAX_WINS; i++) {
        if (!g_mux->wins[i].used) { wi = i; break; }
    }
    if (wi < 0) { term_println_c("tmux: max 4 windows open", 4); return false; }
    i32 np = mux_alloc_pane();
    if (np < 0) { term_println_c("tmux: no free pane slots", 4); return false; }
    mux_save_active();
    TmuxWin *w = &g_mux->wins[wi];
    a_memset(w, 0, sizeof(*w));
    w->used = true;
    a_strcpy(w->name, (name && name[0]) ? name : "olive-sh", sizeof(w->name));
    i32 rn = mux_alloc_node(w);
    w->nodes[rn].is_leaf = true;
    w->nodes[rn].pane_idx = np;
    w->root_node = rn;
    w->active_pane = np;
    g_mux->active_win = wi;
    mux_load_active(np);
    return true;
}

static void mux_kill_pane(i32 pane_idx) {
    if (!g_mux || pane_idx < 0 || pane_idx >= TMUX_PANE_POOL) return;
    TmuxWin *w = &g_mux->wins[g_mux->active_win];
    if (g_mux->panes[pane_idx].ssh_sid >= 0) {
        (void)rpc_ssh_close((u32)g_mux->panes[pane_idx].ssh_sid);
        g_mux->panes[pane_idx].ssh_sid = -1;
        mux_update_tick();
    }
    i32 leaf = mux_find_leaf(w, pane_idx);
    if (leaf < 0) return;
    i32 par = mux_find_parent(w, leaf);
    if (par < 0) {
        /* Last pane in this window: close window if another exists, else clear pane */
        i32 other_w = -1;
        for (i32 i = 0; i < TMUX_MAX_WINS; i++) {
            if (i != g_mux->active_win && g_mux->wins[i].used) { other_w = i; break; }
        }
        if (other_w >= 0) {
            g_mux->panes[pane_idx].used = false;
            w->used = false;
            g_mux->active_win = other_w;
            mux_load_active(g_mux->wins[other_w].active_pane);
        } else {
            g_line_count = 0; g_scroll = 0; g_in_len = 0; g_cursor = 0; g_input[0] = 0;
        }
        return;
    }
    i32 sib = (w->nodes[par].left_node == leaf) ? w->nodes[par].right_node : w->nodes[par].left_node;
    TmuxNode keep = w->nodes[sib];
    w->nodes[par] = keep;
    w->nodes[leaf].used = false;
    w->nodes[sib].used = false;
    g_mux->panes[pane_idx].used = false;
    w->zoomed = false;
    i32 list[TMUX_MAX_NODES]; i32 cnt = 0;
    mux_collect_panes(w, w->root_node, list, &cnt);
    if (cnt > 0) {
        w->active_pane = list[0];
        mux_load_active(list[0]);
    }
}

static void mux_select_win(i32 wi) {
    if (!g_mux || wi < 0 || wi >= TMUX_MAX_WINS || !g_mux->wins[wi].used) return;
    if (wi == g_mux->active_win) return;
    mux_save_active();
    g_mux->active_win = wi;
    mux_load_active(g_mux->wins[wi].active_pane);
}

static void mux_cycle_win(i32 dir) {
    if (!g_mux) return;
    for (i32 step = 1; step <= TMUX_MAX_WINS; step++) {
        i32 wi = (g_mux->active_win + dir * step + TMUX_MAX_WINS * 2) % TMUX_MAX_WINS;
        if (g_mux->wins[wi].used) { mux_select_win(wi); return; }
    }
}

static void mux_cycle_pane(i32 dir) {
    if (!g_mux) return;
    TmuxWin *w = &g_mux->wins[g_mux->active_win];
    i32 list[TMUX_MAX_NODES]; i32 cnt = 0;
    mux_collect_panes(w, w->root_node, list, &cnt);
    if (cnt <= 1) return;
    i32 cur = 0;
    for (i32 i = 0; i < cnt; i++) if (list[i] == w->active_pane) cur = i;
    i32 nxt = list[(cur + dir + cnt * 2) % cnt];
    mux_switch_pane(nxt);
}

static void mux_resize_active(i32 delta) {
    if (!g_mux) return;
    TmuxWin *w = &g_mux->wins[g_mux->active_win];
    i32 leaf = mux_find_leaf(w, w->active_pane);
    if (leaf < 0) return;
    i32 par = mux_find_parent(w, leaf);
    if (par < 0) return;
    i32 nr = w->nodes[par].ratio_pct + delta;
    if (nr < 20) nr = 20;
    if (nr > 80) nr = 80;
    w->nodes[par].ratio_pct = nr;
}

static void mux_kill_window(i32 wi) {
    if (!g_mux || wi < 0 || wi >= TMUX_MAX_WINS || !g_mux->wins[wi].used) return;
    i32 other = -1;
    for (i32 i = 0; i < TMUX_MAX_WINS; i++) {
        if (i != wi && g_mux->wins[i].used) { other = i; break; }
    }
    if (other < 0) { term_println_c("tmux: cannot kill last window", 4); return; }
    TmuxWin *w = &g_mux->wins[wi];
    for (i32 i = 0; i < TMUX_MAX_NODES; i++) {
        if (w->nodes[i].used && w->nodes[i].is_leaf) {
            i32 pi = w->nodes[i].pane_idx;
            if (pi >= 0 && pi < TMUX_PANE_POOL) {
                if (g_mux->panes[pi].ssh_sid >= 0) (void)rpc_ssh_close((u32)g_mux->panes[pi].ssh_sid);
                g_mux->panes[pi].used = false;
            }
        }
    }
    w->used = false;
    g_mux->active_win = other;
    mux_load_active(g_mux->wins[other].active_pane);
    mux_update_tick();
}

static void mux_layout_node(TmuxWin *w, i32 node_idx, ARect r) {
    if (node_idx < 0 || node_idx >= TMUX_MAX_NODES || !w->nodes[node_idx].used) return;
    TmuxNode *n = &w->nodes[node_idx];
    if (n->is_leaf) {
        if (n->pane_idx >= 0 && n->pane_idx < TMUX_PANE_POOL) {
            g_mux->pane_rects[n->pane_idx] = r;
            g_mux->pane_visible[n->pane_idx] = true;
        }
        return;
    }
    if (n->split_horiz) {
        i32 h1 = (r.h * n->ratio_pct) / 100;
        if (h1 < 60) h1 = 60;
        if (h1 > r.h - 60) h1 = r.h / 2;
        mux_layout_node(w, n->left_node, (ARect){ r.x, r.y, r.w, h1 - 1 });
        mux_layout_node(w, n->right_node, (ARect){ r.x, r.y + h1 + 1, r.w, r.h - h1 - 1 });
    } else {
        i32 w1 = (r.w * n->ratio_pct) / 100;
        if (w1 < 120) w1 = 120;
        if (w1 > r.w - 120) w1 = r.w / 2;
        mux_layout_node(w, n->left_node, (ARect){ r.x, r.y, w1 - 1, r.h });
        mux_layout_node(w, n->right_node, (ARect){ r.x + w1 + 1, r.y, r.w - w1 - 1, r.h });
    }
}

static void mux_paste_into_active(void) {
    if (!g_mux) return;
    static char s_clip_paste[1024];
    u32 flags = 0U, seq = 0U;
    i64 got = rpc_clip_get(s_clip_paste, sizeof(s_clip_paste), NULL, 0, &flags, &seq);
    const char *src = (got > 0) ? s_clip_paste : g_mux->paste_buf;
    if (!src || !src[0]) return;
    TermPane *p = mux_cur_pane();
    if (p && p->ssh_sid >= 0 && g_ssh_va) {
        OliveSshIoMsg *io = &((OliveSshVmo *)g_ssh_va)->io;
        a_memset(io, 0, sizeof(*io));
        io->session_id = p->ssh_sid;
        usize n = (got > 0) ? (usize)got : u_strlen(src);
        if (n > sizeof(io->tx_data)) n = sizeof(io->tx_data);
        a_memcpy(io->tx_data, src, n);
        io->tx_len = (u32)n;
        (void)rpc_ssh_io_vmo(g_ssh_vmo);
        if (got > 0 && (flags & OLIVE_CLIP_FLAG_SENSITIVE)) clip_scrub_mem(s_clip_paste, (usize)got);
        return;
    }
    for (usize i = 0; src[i] && g_in_len + 1 < sizeof(g_input); i++) {
        char ch = src[i];
        if (ch < 0x20 || ch >= 0x7F) continue;
        for (usize k = g_in_len; k > g_cursor; k--) g_input[k] = g_input[k - 1];
        g_input[g_cursor++] = ch;
        g_in_len++;
        g_input[g_in_len] = 0;
    }
    if (got > 0 && (flags & OLIVE_CLIP_FLAG_SENSITIVE)) clip_scrub_mem(s_clip_paste, (usize)got);
}

static void cmd_tmux(int argc, char **argv) {
    if (!g_mux) { term_println_c("tmux: unavailable", 5); return; }
    const char *sub = (argc >= 2) ? argv[1] : "new";
    if (u_strcmp(sub, "new") == 0 || u_strcmp(sub, "new-session") == 0) {
        for (int i = 2; i + 1 < argc; i++) {
            if (u_strcmp(argv[i], "-s") == 0) a_strcpy(g_mux->session_name, argv[i + 1], sizeof(g_mux->session_name));
        }
        char msg[64]; usize mp = 0;
        a_append(msg, &mp, sizeof(msg), "[tmux] session=");
        a_append(msg, &mp, sizeof(msg), g_mux->session_name);
        term_println_c(msg, 1);
    } else if (u_strcmp(sub, "split-window") == 0 || u_strcmp(sub, "splitw") == 0) {
        bool horiz = true; /* tmux default -v = stacked top/bottom */
        if (argc >= 3 && u_strcmp(argv[2], "-h") == 0) horiz = false;
        if (mux_split_active(horiz)) term_println_c("[tmux] split pane created", 1);
    } else if (u_strcmp(sub, "new-window") == 0 || u_strcmp(sub, "neww") == 0) {
        const char *wn = "shell";
        for (int i = 2; i + 1 < argc; i++) if (u_strcmp(argv[i], "-n") == 0) wn = argv[i + 1];
        if (mux_new_window(wn)) {
            char msg[64]; usize mp = 0;
            a_append(msg, &mp, sizeof(msg), "[tmux] new window: ");
            a_append(msg, &mp, sizeof(msg), wn);
            term_println_c(msg, 1);
        }
    } else if (u_strcmp(sub, "select-window") == 0 || u_strcmp(sub, "selectw") == 0) {
        for (int i = 2; i + 1 < argc; i++) {
            if (u_strcmp(argv[i], "-t") == 0) {
                i32 idx = argv[i + 1][0] - '0';
                mux_select_win(idx);
            }
        }
    } else if (u_strcmp(sub, "next-window") == 0 || u_strcmp(sub, "next") == 0) {
        mux_cycle_win(1);
    } else if (u_strcmp(sub, "previous-window") == 0 || u_strcmp(sub, "prev") == 0) {
        mux_cycle_win(-1);
    } else if (u_strcmp(sub, "select-pane") == 0 || u_strcmp(sub, "selectp") == 0) {
        if (argc >= 3 && u_strcmp(argv[2], "-t") == 0 && argc >= 4) {
            u32 target = (u32)(argv[3][0] - '0');
            for (i32 i = 0; i < TMUX_PANE_POOL; i++) {
                if (g_mux->panes[i].used && g_mux->panes[i].id == target) {
                    mux_switch_pane(i); break;
                }
            }
        } else {
            mux_cycle_pane((argc >= 3 && (u_strcmp(argv[2], "-L") == 0 || u_strcmp(argv[2], "-U") == 0)) ? -1 : 1);
        }
    } else if (u_strcmp(sub, "resize-pane") == 0 || u_strcmp(sub, "resizep") == 0 || u_strcmp(sub, "zoom") == 0) {
        if (u_strcmp(sub, "zoom") == 0 || (argc >= 3 && u_strcmp(argv[2], "-Z") == 0)) {
            g_mux->wins[g_mux->active_win].zoomed = !g_mux->wins[g_mux->active_win].zoomed;
        } else if (argc >= 3 && (u_strcmp(argv[2], "-L") == 0 || u_strcmp(argv[2], "-U") == 0)) {
            mux_resize_active(-8);
        } else {
            mux_resize_active(8);
        }
    } else if (u_strcmp(sub, "kill-pane") == 0 || u_strcmp(sub, "killp") == 0) {
        mux_kill_pane(g_cur_pane_idx);
    } else if (u_strcmp(sub, "kill-window") == 0 || u_strcmp(sub, "killw") == 0) {
        mux_kill_window(g_mux->active_win);
    } else if (u_strcmp(sub, "rename-window") == 0 || u_strcmp(sub, "renamew") == 0) {
        if (argc >= 3) a_strcpy(g_mux->wins[g_mux->active_win].name, argv[2], sizeof(g_mux->wins[0].name));
    } else if (u_strcmp(sub, "list-sessions") == 0 || u_strcmp(sub, "ls") == 0) {
        i32 wc = 0;
        for (i32 i = 0; i < TMUX_MAX_WINS; i++) if (g_mux->wins[i].used) wc++;
        char line[96]; usize lp = 0;
        a_append(line, &lp, sizeof(line), g_mux->session_name);
        a_append(line, &lp, sizeof(line), ": ");
        lp += a_fmt_u64(line + lp, sizeof(line) - lp, (u64)wc);
        a_append(line, &lp, sizeof(line), " windows (attached)");
        term_println_c(line, 0);
    } else if (u_strcmp(sub, "list-windows") == 0 || u_strcmp(sub, "lsw") == 0) {
        for (i32 i = 0; i < TMUX_MAX_WINS; i++) {
            if (!g_mux->wins[i].used) continue;
            char line[96]; usize lp = 0;
            lp += a_fmt_u64(line + lp, sizeof(line) - lp, (u64)i);
            a_append(line, &lp, sizeof(line), ": ");
            a_append(line, &lp, sizeof(line), g_mux->wins[i].name);
            if (i == g_mux->active_win) a_append(line, &lp, sizeof(line), "*");
            a_append(line, &lp, sizeof(line), " (");
            lp += a_fmt_u64(line + lp, sizeof(line) - lp, (u64)mux_win_pane_count(&g_mux->wins[i]));
            a_append(line, &lp, sizeof(line), " panes)");
            term_println_c(line, i == g_mux->active_win ? 1 : 0);
        }
    } else if (u_strcmp(sub, "list-panes") == 0 || u_strcmp(sub, "lsp") == 0) {
        TmuxWin *w = &g_mux->wins[g_mux->active_win];
        i32 list[TMUX_MAX_NODES]; i32 cnt = 0;
        mux_collect_panes(w, w->root_node, list, &cnt);
        for (i32 i = 0; i < cnt; i++) {
            TermPane *p = &g_mux->panes[list[i]];
            char line[96]; usize lp = 0;
            lp += a_fmt_u64(line + lp, sizeof(line) - lp, (u64)p->id);
            a_append(line, &lp, sizeof(line), ": ");
            a_append(line, &lp, sizeof(line), list[i] == g_cur_pane_idx ? g_sh.cwd : p->sh_state.cwd);
            if (list[i] == g_cur_pane_idx) a_append(line, &lp, sizeof(line), " (active)");
            if (p->ssh_sid >= 0) { a_append(line, &lp, sizeof(line), " [ssh:"); a_append(line, &lp, sizeof(line), p->ssh_label); a_append(line, &lp, sizeof(line), "]"); }
            term_println_c(line, list[i] == g_cur_pane_idx ? 1 : 0);
        }
    } else if (u_strcmp(sub, "set-buffer") == 0) {
        usize pp = 0; g_mux->paste_buf[0] = 0;
        for (int i = 2; i < argc; i++) {
            if (i > 2) a_append(g_mux->paste_buf, &pp, sizeof(g_mux->paste_buf), " ");
            a_append(g_mux->paste_buf, &pp, sizeof(g_mux->paste_buf), argv[i]);
        }
        if (pp > 0) (void)rpc_clip_set(g_mux->paste_buf, pp, "text/plain", 0U);
    } else if (u_strcmp(sub, "show-buffer") == 0) {
        term_println_c(g_mux->paste_buf, 0);
    } else if (u_strcmp(sub, "paste-buffer") == 0) {
        mux_paste_into_active();
    } else if (u_strcmp(sub, "send-keys") == 0) {
        i32 orig = g_cur_pane_idx;
        i32 start = 2;
        if (argc >= 4 && u_strcmp(argv[2], "-t") == 0) {
            u32 target = (u32)(argv[3][0] - '0');
            start = 4;
            for (i32 i = 0; i < TMUX_PANE_POOL; i++) {
                if (g_mux->panes[i].used && g_mux->panes[i].id == target) {
                    mux_switch_pane(i); break;
                }
            }
        }
        char cmdbuf[256]; usize cp = 0; cmdbuf[0] = 0;
        bool do_enter = false;
        for (int i = start; i < argc; i++) {
            if (u_strcmp(argv[i], "Enter") == 0) { do_enter = true; break; }
            if (cp > 0) a_append(cmdbuf, &cp, sizeof(cmdbuf), " ");
            a_append(cmdbuf, &cp, sizeof(cmdbuf), argv[i]);
        }
        if (do_enter && cmdbuf[0]) exec_cmd(cmdbuf);
        else if (cmdbuf[0]) {
            a_strcpy(g_input, cmdbuf, sizeof(g_input));
            g_in_len = u_strlen(g_input);
            g_cursor = g_in_len;
        }
        if (orig != g_cur_pane_idx) mux_switch_pane(orig);
    } else {
        term_println_c("  usage: tmux [new -s name|split-window [-h|-v]|new-window -n name|list-windows|list-panes|select-window|select-pane|resize-pane|kill-pane|kill-window|set-buffer|show-buffer|send-keys]", 3);
    }
}

/* ================= SSH COMMANDS & ANSI RENDERER ================= */

static bool ssh_ensure_vmo(void) {
    if (g_ssh_vmo != 0 && g_ssh_va != 0) return true;
    i64 v = sys_vmo_create(OLIVE_SSH_VMO_SIZE);
    if (v <= 0) return false;
    u64 va = 0;
    if (sys_vmo_map((u32)v, 0, VMO_PROT_READ | VMO_PROT_WRITE, &va) != OLIVE_OK || va == 0) {
        sys_cap_close((u32)v);
        return false;
    }
    g_ssh_vmo = (u32)v;
    g_ssh_va = va;
    return true;
}

static char ssh_hex_ch(u8 v) { return (char)(v < 10 ? ('0' + v) : ('a' + (v - 10))); }
static int ssh_hex_val(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static void ssh_emit_bytes(const u8 *data, usize len, bool is_err) {
    TermPane *p = mux_cur_pane();
    if (g_hook_out) {
        PshBuf *dst = (is_err && g_hook_err) ? g_hook_err : g_hook_out;
        psh_buf_putn(dst, (const char *)data, len);
        return;
    }
    u8 cur_col = is_err ? 5 : (p ? p->ansi_color : 0);
    for (usize i = 0; i < len; i++) {
        u8 ch = data[i];
        if (p) {
            if (p->ansi_state == 1) {
                if (ch == '[') { p->ansi_state = 2; p->ansi_csi_len = 0; }
                else p->ansi_state = 0;
                continue;
            }
            if (p->ansi_state == 2) {
                if (ch >= 0x40 && ch <= 0x7E) {
                    p->ansi_csi[p->ansi_csi_len] = 0;
                    if (ch == 'J' && p->ansi_csi[0] == '2') { g_line_count = 0; g_scroll = 0; }
                    else if (ch == 'K' && g_line_count > 0) { g_lines[g_line_count - 1].text[0] = 0; }
                    else if (ch == 'm') {
                        if (p->ansi_csi[0] == 0 || p->ansi_csi[0] == '0') cur_col = 0;
                        else if (p->ansi_csi[0] == '3' && p->ansi_csi[1] >= '1' && p->ansi_csi[1] <= '6') {
                            u8 c = (u8)(p->ansi_csi[1] - '0');
                            cur_col = (c == 1) ? 5 : (c == 2 ? 1 : (c == 3 ? 4 : 3));
                        }
                        p->ansi_color = cur_col;
                    }
                    p->ansi_state = 0;
                } else if (p->ansi_csi_len + 1 < sizeof(p->ansi_csi)) {
                    p->ansi_csi[p->ansi_csi_len++] = (char)ch;
                }
                continue;
            }
            if (ch == 27) { p->ansi_state = 1; continue; }
        }
        if (ch == '\r') continue;
        if (ch == '\n') {
            push_line("", cur_col);
            continue;
        }
        if (ch == '\b') {
            if (g_line_count > 0) {
                usize l = u_strlen(g_lines[g_line_count - 1].text);
                if (l > 0) g_lines[g_line_count - 1].text[l - 1] = 0;
            }
            continue;
        }
        if (ch >= 0x20 && ch < 0x7F) {
            if (g_line_count == 0) push_line("", cur_col);
            TermLine *ln = &g_lines[g_line_count - 1];
            usize l = u_strlen(ln->text);
            if (l + 1 >= TERM_MAX_COLS) { push_line("", cur_col); ln = &g_lines[g_line_count - 1]; l = 0; }
            ln->text[l] = (char)ch;
            ln->text[l + 1] = 0;
            ln->color = cur_col;
        }
    }
    g_scroll = 0;
}

static bool ssh_known_hosts_lookup(const char *host, u16 port, u8 *out_blob, u32 *out_len) {
    char buf[4096];
    i64 n = rpc_fs_read("home/.ssh/known_hosts", buf, sizeof(buf));
    if (n <= 0) return false;
    char match[144]; usize mp = 0;
    a_append(match, &mp, sizeof(match), host);
    a_append(match, &mp, sizeof(match), ":");
    mp += a_fmt_u64(match + mp, sizeof(match) - mp, port);
    a_append(match, &mp, sizeof(match), " ");
    const char *p = buf;
    while (*p) {
        const char *nl = p; while (*nl && *nl != '\n') nl++;
        if (u_strncmp(p, match, mp) == 0) {
            const char *hx = p + mp;
            u32 len = 0;
            while (hx + 1 < nl && len < 640) {
                int hi = ssh_hex_val(hx[0]), lo = ssh_hex_val(hx[1]);
                if (hi < 0 || lo < 0) break;
                out_blob[len++] = (u8)((hi << 4) | lo);
                hx += 2;
            }
            if (len > 0) { *out_len = len; return true; }
        }
        p = (*nl == '\n') ? nl + 1 : nl;
    }
    return false;
}

static void ssh_known_hosts_save(const char *host, u16 port, const u8 *blob, u32 blob_len) {
    (void)rpc_fs_mkdir("home/.ssh");
    char buf[4096];
    i64 n = rpc_fs_read("home/.ssh/known_hosts", buf, sizeof(buf) - 1600);
    usize p = (n > 0) ? (usize)n : 0;
    if (p > 0 && buf[p - 1] != '\n' && p + 1 < sizeof(buf)) buf[p++] = '\n';
    a_append(buf, &p, sizeof(buf), host);
    a_append(buf, &p, sizeof(buf), ":");
    p += a_fmt_u64(buf + p, sizeof(buf) - p, port);
    a_append(buf, &p, sizeof(buf), " ");
    for (u32 i = 0; i < blob_len && p + 3 < sizeof(buf); i++) {
        buf[p++] = ssh_hex_ch(blob[i] >> 4);
        buf[p++] = ssh_hex_ch(blob[i] & 0x0F);
    }
    if (p + 1 < sizeof(buf)) buf[p++] = '\n';
    buf[p] = 0;
    (void)rpc_fs_write_mode("home/.ssh/known_hosts", buf, p, 0644);
}

static bool ssh_load_privkey(const char *path, u8 seed[32]) {
    const char *rel = (path && path[0] == '/') ? path + 1 : (path ? path : "home/.ssh/id_ed25519");
    char buf[160];
    i64 n = rpc_fs_read(rel, buf, sizeof(buf));
    if (n <= 0) return false;
    const char *p = buf;
    if (u_strncmp(p, "OLIVE-ED25519-KEY\n", 18) == 0) p += 18;
    for (int i = 0; i < 32; i++) {
        int hi = ssh_hex_val(p[i * 2]), lo = ssh_hex_val(p[i * 2 + 1]);
        if (hi < 0 || lo < 0) return false;
        seed[i] = (u8)((hi << 4) | lo);
    }
    for (volatile usize zi = 0; zi < sizeof(buf); zi++) ((volatile char *)buf)[zi] = 0;
    return true;
}

static void cmd_ssh_keygen(int argc, char **argv) {
    const char *path = "/home/.ssh/id_ed25519";
    for (int i = 1; i + 1 < argc; i++) {
        if (u_strcmp(argv[i], "-f") == 0) path = argv[++i];
    }
    if (!ssh_ensure_vmo()) { term_println_c("ssh-keygen: VMO alloc failed", 5); return; }
    if (!rpc_ssh_keygen_vmo(g_ssh_vmo)) { term_println_c("ssh-keygen: netd unavailable", 5); return; }
    OliveSshKeygenResp *kr = &((OliveSshVmo *)g_ssh_va)->keygen;
    if (kr->status != OLIVE_SSH_OK) { term_println_c("ssh-keygen: failed", 5); return; }

    (void)rpc_fs_mkdir("home/.ssh");
    char priv[128]; usize pp = 0;
    a_append(priv, &pp, sizeof(priv), "OLIVE-ED25519-KEY\n");
    for (int i = 0; i < 32 && pp + 2 < sizeof(priv); i++) {
        priv[pp++] = ssh_hex_ch(kr->seed[i] >> 4);
        priv[pp++] = ssh_hex_ch(kr->seed[i] & 0x0F);
    }
    priv[pp++] = '\n'; priv[pp] = 0;

    const char *rel = (path[0] == '/') ? path + 1 : path;
    char pub_rel[128]; usize prp = 0;
    a_append(pub_rel, &prp, sizeof(pub_rel), rel);
    a_append(pub_rel, &prp, sizeof(pub_rel), ".pub");

    char pub_line[180]; usize plp = 0;
    a_append(pub_line, &plp, sizeof(pub_line), kr->openssh_pub);
    a_append(pub_line, &plp, sizeof(pub_line), "\n");

    i64 w1 = rpc_fs_write_mode(rel, priv, pp, 0600);
    i64 w2 = rpc_fs_write_mode(pub_rel, pub_line, plp, 0644);
    for (volatile usize zi = 0; zi < sizeof(priv); zi++) ((volatile char *)priv)[zi] = 0;
    for (volatile usize zi = 0; zi < 32; zi++) ((volatile u8 *)kr->seed)[zi] = 0;

    if (w1 != OLIVE_OK || w2 != OLIVE_OK) {
        term_println_c("ssh-keygen: failed writing key files to RAMFS", 5);
        return;
    }
    char out[192]; usize op = 0;
    a_append(out, &op, sizeof(out), "Generated Ed25519 key: ");
    a_append(out, &op, sizeof(out), path);
    term_println_c(out, 1);
    op = 0; out[0] = 0;
    a_append(out, &op, sizeof(out), "  Fingerprint: ");
    a_append(out, &op, sizeof(out), kr->fingerprint);
    term_println_c(out, 3);
    term_println_c(kr->openssh_pub, 0);
}

static void ssh_try_connect(const char *host, u16 port, const char *user,
                            const char *keypath, const char *password,
                            const char *exec_cmd_s, u8 strict_hk) {
    if (!ssh_ensure_vmo()) { term_println_c("ssh: VMO alloc failed", 5); return; }
    OliveSshOpenReq *req = &((OliveSshVmo *)g_ssh_va)->open_req;
    a_memset(req, 0, sizeof(*req));
    a_strcpy(req->host, host, sizeof(req->host));
    req->port = port;
    a_strcpy(req->user, user, sizeof(req->user));
    req->strict_host_key = strict_hk;
    req->want_pty = exec_cmd_s[0] ? 0 : 1;
    req->cols = 80;
    req->rows = 24;
    a_strcpy(req->exec_cmd, exec_cmd_s, sizeof(req->exec_cmd));

    if (ssh_known_hosts_lookup(host, port, req->pinned_hostkey, &req->pinned_hostkey_len)) {
        req->has_pinned_hostkey = 1;
    }

    if (password && password[0]) {
        req->auth_mode = OLIVE_SSH_AUTH_PASSWORD;
        a_strcpy(req->password, password, sizeof(req->password));
    } else if (ssh_load_privkey(keypath, req->privkey_seed)) {
        req->auth_mode = OLIVE_SSH_AUTH_PUBKEY;
        req->has_privkey = 1;
    } else {
        a_strcpy(g_ssh_pending_host, host, sizeof(g_ssh_pending_host));
        a_strcpy(g_ssh_pending_user, user, sizeof(g_ssh_pending_user));
        a_strcpy(g_ssh_pending_key, keypath, sizeof(g_ssh_pending_key));
        g_ssh_pending_port = port;
        g_ssh_pending_strict = strict_hk;
        g_ssh_prompt_pass = true;
        char pr[96]; usize pp = 0;
        a_append(pr, &pp, sizeof(pr), user);
        a_append(pr, &pp, sizeof(pr), "@");
        a_append(pr, &pp, sizeof(pr), host);
        a_append(pr, &pp, sizeof(pr), "'s password:");
        term_println_c(pr, 3);
        return;
    }

    bool ok = rpc_ssh_open_vmo(g_ssh_vmo);
    OliveSshOpenResp *resp = &((OliveSshVmo *)g_ssh_va)->open_resp;
    if (!ok) { term_println_c("ssh: netd unavailable", 5); return; }

    if (resp->status == OLIVE_SSH_ERR_HOSTKEY_UNKNOWN) {
        a_strcpy(g_ssh_pending_host, host, sizeof(g_ssh_pending_host));
        a_strcpy(g_ssh_pending_user, user, sizeof(g_ssh_pending_user));
        a_strcpy(g_ssh_pending_key, keypath, sizeof(g_ssh_pending_key));
        g_ssh_pending_port = port;
        g_ssh_pending_strict = strict_hk;
        g_ssh_pending_hk_len = resp->hostkey_len;
        a_memcpy(g_ssh_pending_hk, resp->hostkey_blob, resp->hostkey_len);
        a_strcpy(g_ssh_pending_fp, resp->hostkey_fp, sizeof(g_ssh_pending_fp));
        g_ssh_prompt_tofu = true;
        char ln[128]; usize lp = 0;
        a_append(ln, &lp, sizeof(ln), "Host key ");
        a_append(ln, &lp, sizeof(ln), resp->hostkey_type);
        a_append(ln, &lp, sizeof(ln), " ");
        a_append(ln, &lp, sizeof(ln), resp->hostkey_fp);
        term_println_c(ln, 4);
        term_println_c("Are you sure you want to continue connecting (yes/no)?", 4);
        return;
    }
    if (resp->status == OLIVE_SSH_ERR_HOSTKEY_MISMATCH) {
        term_println_c("WARNING: REMOTE HOST IDENTIFICATION HAS CHANGED!", 5);
        term_println_c(resp->hostkey_fp, 5);
        return;
    }
    if (resp->status != OLIVE_SSH_OK) {
        term_println_c(resp->error_msg[0] ? resp->error_msg : "ssh: connection failed", 5);
        return;
    }

    if (exec_cmd_s[0]) {
        i32 sid = resp->session_id;
        OliveSshIoMsg *io = &((OliveSshVmo *)g_ssh_va)->io;
        for (int iter = 0; iter < 400; iter++) {
            bool ctrl_c = false;
            if (app_poll_wm_while_busy(&ctrl_c) || ctrl_c) break;
            a_memset(io, 0, sizeof(*io));
            io->session_id = sid;
            if (!rpc_ssh_io_vmo(g_ssh_vmo)) break;
            if (io->rx_len > 0) ssh_emit_bytes(io->rx_data, io->rx_len, false);
            if (io->rx_err_len > 0) ssh_emit_bytes(io->rx_err, io->rx_err_len, true);
            if (io->closed || io->eof) break;
            sys_sleep_ms(20);
        }
        (void)rpc_ssh_close((u32)sid);
        return;
    }

    TermPane *p = mux_cur_pane();
    if (p) {
        p->ssh_sid = resp->session_id;
        p->ssh_at_line_start = true;
        p->ssh_tilde_pending = false;
        usize lp = 0;
        a_append(p->ssh_label, &lp, sizeof(p->ssh_label), user);
        a_append(p->ssh_label, &lp, sizeof(p->ssh_label), "@");
        a_append(p->ssh_label, &lp, sizeof(p->ssh_label), host);
        mux_update_tick();
    }
    char banner[128]; usize bp = 0;
    a_append(banner, &bp, sizeof(banner), "Connected to ");
    a_append(banner, &bp, sizeof(banner), host);
    a_append(banner, &bp, sizeof(banner), " (");
    a_append(banner, &bp, sizeof(banner), resp->cipher_name);
    a_append(banner, &bp, sizeof(banner), ")  '~.' to disconnect");
    term_println_c(banner, 1);
}

static void cmd_ssh(int argc, char **argv) {
    if (argc < 2) {
        term_println_c("  usage: ssh [-p port] [-i keyfile] [-l user] [-o StrictHostKeyChecking=no] [user@]host [cmd...]", 4);
        return;
    }
    u16 port = 22;
    const char *user = "olive";
    const char *keypath = "/home/.ssh/id_ed25519";
    u8 strict_hk = 1;
    int i = 1;
    while (i < argc && argv[i][0] == '-') {
        if (u_strcmp(argv[i], "-p") == 0 && i + 1 < argc) {
            i64 pv = 22; psh_parse_i64(argv[++i], &pv);
            if (pv > 0 && pv <= 65535) port = (u16)pv;
        } else if (u_strcmp(argv[i], "-l") == 0 && i + 1 < argc) {
            user = argv[++i];
        } else if (u_strcmp(argv[i], "-i") == 0 && i + 1 < argc) {
            keypath = argv[++i];
        } else if (u_strcmp(argv[i], "-o") == 0 && i + 1 < argc) {
            if (u_strcmp(argv[++i], "StrictHostKeyChecking=no") == 0) strict_hk = 0;
        } else {
            break;
        }
        i++;
    }
    if (i >= argc) { term_println_c("ssh: missing hostname", 4); return; }
    char ubuf[64], hbuf[128];
    const char *target = argv[i++];
    const char *at = NULL;
    for (const char *s = target; *s; s++) if (*s == '@') { at = s; break; }
    if (at) {
        usize ul = (usize)(at - target);
        if (ul >= sizeof(ubuf)) ul = sizeof(ubuf) - 1;
        a_memcpy(ubuf, target, ul); ubuf[ul] = 0;
        user = ubuf;
        a_strcpy(hbuf, at + 1, sizeof(hbuf));
    } else {
        a_strcpy(hbuf, target, sizeof(hbuf));
    }
    char ecmd[256]; usize ep = 0; ecmd[0] = 0;
    for (; i < argc; i++) {
        if (ep > 0) a_append(ecmd, &ep, sizeof(ecmd), " ");
        a_append(ecmd, &ep, sizeof(ecmd), argv[i]);
    }
    ssh_try_connect(hbuf, port, user, keypath, NULL, ecmd, strict_hk);
}

static void serial_write_chunked(const char *s, usize len) {
    usize off = 0;
    while (off < len) {
        usize ch = len - off;
        if (ch > 1024U) ch = 1024U;
        sys_debug_write(APP_CAP_CONSOLE, s + off, ch);
        off += ch;
    }
}

static void push_line(const char *s, u8 color) {
    if (g_line_count >= TERM_MAX_LINES) {
        for (u32 i = 1; i < TERM_MAX_LINES; i++) g_lines[i - 1] = g_lines[i];
        g_line_count = TERM_MAX_LINES - 1;
    }
    TermLine *ln = &g_lines[g_line_count++];
    a_strcpy(ln->text, s, TERM_MAX_COLS);
    ln->color = color;
}

static void term_println_c(const char *s, u8 color) {
    if (!s) return;
    if (g_hook_out) {
        PshBuf *dst = (color == 5 && g_hook_err) ? g_hook_err : g_hook_out;
        psh_buf_puts(dst, s);
        usize sl = u_strlen(s);
        if (sl == 0 || s[sl - 1] != '\n') psh_buf_putc(dst, '\n');
        return;
    }
    char cur[TERM_MAX_COLS];
    usize p = 0;
    for (usize i = 0; s[i]; i++) {
        if (s[i] == '\n' || p + 1 >= TERM_MAX_COLS) {
            cur[p] = 0;
            push_line(cur, color);
            p = 0;
            if (s[i] != '\n') cur[p++] = s[i];
        } else if (s[i] != '\r') {
            cur[p++] = s[i];
        }
    }
    if (p > 0) { cur[p] = 0; push_line(cur, color); }
    if (g_mirror_serial) {
        usize sl = u_strlen(s);
        serial_write_chunked(s, sl);
        if (sl == 0 || s[sl - 1] != '\n') sys_debug_write(APP_CAP_CONSOLE, "\n", 1);
    }
    g_scroll = 0;
}

static const char *skip_ws(const char *s) {
    while (*s == ' ' || *s == '\t') s++;
    return s;
}

static bool starts_with(const char *s, const char *pfx) {
    usize n = u_strlen(pfx);
    return u_strncmp(s, pfx, n) == 0 && (s[n] == 0 || s[n] == ' ');
}

static void print_diag(u32 kind, const char *hdr) {
    if (!g_shm->has_sysinfo) { term_println_c("  (no sysinfo cap)", 4); return; }
    char buf[2048];
    a_memset(buf, 0, sizeof(buf));
    i64 n = sys_diag_text(APP_CAP_SYSINFO, kind, buf, sizeof(buf));
    if (hdr) term_println_c(hdr, 1);
    if (n > 0) term_println_c(buf, 0);
    else term_println_c("  (unavailable)", 2);
}

static void cmd_write(const char *args) {
    const char *sp = args;
    while (*sp && *sp != ' ') sp++;
    if (!*args || !*sp) { term_println_c("  usage: write <file> <text>", 4); return; }
    char name[RAMFS_MAX_NAME];
    usize nlen = (usize)(sp - args);
    if (nlen >= sizeof(name)) nlen = sizeof(name) - 1;
    a_memcpy(name, args, nlen);
    name[nlen] = 0;
    const char *body = skip_ws(sp);
    if (rpc_fs_write(name, body, u_strlen(body)) == OLIVE_OK) term_println_c("  saved to ramfs", 1);
    else term_println_c("  write failed", 5);
}

static void cmd_net(void) {
    if (g_shm->has_sysinfo) {
        char buf[2048]; a_memset(buf, 0, sizeof(buf));
        if (sys_diag_text(APP_CAP_SYSINFO, OLIVE_DIAG_NET, buf, sizeof(buf)) > 0) term_println_c(buf, 0);
    }
    OliveNetStatus ns;
    if (rpc_net_status(&ns)) {
        char ip_s[20], gw_s[20], dns_s[20], line[96];
        a_fmt_ipv4(ns.ip, ip_s, sizeof(ip_s));
        a_fmt_ipv4(ns.gateway, gw_s, sizeof(gw_s));
        a_fmt_ipv4(ns.dns, dns_s, sizeof(dns_s));
        usize p = 0;
        a_append(line, &p, sizeof(line), "  IPv4="); a_append(line, &p, sizeof(line), ip_s);
        a_append(line, &p, sizeof(line), "  GW="); a_append(line, &p, sizeof(line), gw_s);
        a_append(line, &p, sizeof(line), "  DNS="); a_append(line, &p, sizeof(line), dns_s);
        a_append(line, &p, sizeof(line), ns.tls_ready ? "  TLS1.3=OK" : "  TLS1.3=NO");
        term_println_c(line, 1);
    }
}

static const char *parse_tok(const char *s, char *out, usize cap) {
    s = skip_ws(s);
    if (!*s) { out[0] = 0; return s; }
    usize p = 0;
    if (*s == '"') { s++; while (*s && *s != '"') { if (p + 1 < cap) out[p++] = *s; s++; } if (*s == '"') s++; }
    else { while (*s && *s != ' ' && *s != '\t') { if (p + 1 < cap) out[p++] = *s; s++; } }
    out[p] = 0;
    return s;
}

static void cmd_wifi(int argc, char **argv) {
    const char *sub = (argc >= 2) ? argv[1] : "";
    if (u_strcmp(sub, "scan") == 0) {
        term_println_c("  Scanning 2.4 GHz channels 1-13...", 3);
        char buf[2048]; a_memset(buf, 0, sizeof(buf));
        if (g_shm->has_sysinfo && sys_diag_text(APP_CAP_SYSINFO, OLIVE_DIAG_WIFI_SCAN, buf, sizeof(buf)) > 0)
            term_println_c(buf, 0);
        else term_println_c("  wifi scan unavailable", 5);
        return;
    }
    if (u_strcmp(sub, "disconnect") == 0) {
        OliveWifiCtl ctl; a_memset(&ctl, 0, sizeof(ctl));
        ctl.op = OLIVE_WIFI_OP_DISCONNECT;
        rpc_wifi_ctl(&ctl);
        term_println_c(ctl.status[0] ? ctl.status : "  Disconnected", 3);
        return;
    }
    if (u_strcmp(sub, "connect") == 0) {
        OliveWifiCtl ctl; a_memset(&ctl, 0, sizeof(ctl));
        ctl.op = OLIVE_WIFI_OP_CONNECT;
        if (argc < 3 || !argv[2][0]) { term_println_c("  usage: wifi connect <ssid> [pass]", 4); return; }
        a_strcpy(ctl.ssid, argv[2], sizeof(ctl.ssid));
        if (argc >= 4) a_strcpy(ctl.pass, argv[3], sizeof(ctl.pass));
        i64 rc = rpc_wifi_ctl(&ctl);
        for (volatile usize zi = 0; zi < sizeof(ctl.pass); zi++) ((volatile char *)ctl.pass)[zi] = 0;
        if (rc != OLIVE_OK) { term_println_c(ctl.status[0] ? ctl.status : "  WiFi failed", 5); return; }
        term_println_c(ctl.status[0] ? ctl.status : "  Connected", 1);
        OliveNetStatus ns; char derr[64]; a_memset(derr, 0, sizeof(derr));
        if (rpc_net_dhcp(&ns, derr, sizeof(derr))) {
            char ip_s[20], line[80]; a_fmt_ipv4(ns.ip, ip_s, sizeof(ip_s));
            usize p = 0; a_append(line, &p, sizeof(line), "  DHCP OK: IPv4="); a_append(line, &p, sizeof(line), ip_s);
            term_println_c(line, 1);
        } else term_println_c(derr[0] ? derr : "  DHCP failed", 4);
        return;
    }
    cmd_net();
}

static void cmd_ping(const char *host) {
    if (!*host) { term_println_c("  usage: ping <host|ip>", 4); return; }
    u32 ip = 0, rtt = 0; char err[64]; a_memset(err, 0, sizeof(err));
    if (rpc_net_ping(host, &ip, &rtt, err, sizeof(err))) {
        char ip_s[20], line[80]; a_fmt_ipv4(ip, ip_s, sizeof(ip_s));
        usize p = 0;
        a_append(line, &p, sizeof(line), "  reply from ");
        a_append(line, &p, sizeof(line), ip_s);
        a_append(line, &p, sizeof(line), "  time=");
        p += a_fmt_u64(line + p, sizeof(line) - p, rtt);
        a_append(line, &p, sizeof(line), "ms");
        term_println_c(line, 1);
    } else term_println_c(err[0] ? err : "  ping failed", 5);
}

static void cmd_nslookup(const char *host) {
    if (!*host) { term_println_c("  usage: nslookup <host>", 4); return; }
    u32 ip = 0;
    if (rpc_net_dns(host, &ip)) {
        char ip_s[20], line[80]; a_fmt_ipv4(ip, ip_s, sizeof(ip_s));
        usize p = 0; a_append(line, &p, sizeof(line), "  "); a_append(line, &p, sizeof(line), host);
        a_append(line, &p, sizeof(line), " -> "); a_append(line, &p, sizeof(line), ip_s);
        term_println_c(line, 1);
    } else term_println_c("  DNS lookup failed", 5);
}

static void cmd_curl(const char *url) {
    if (!*url) { term_println_c("  usage: curl <http|https://url>", 4); return; }
    if (g_curl_vmo == 0) {
        i64 v = sys_vmo_create(OLIVE_HTTP_VMO_SIZE);
        if (v <= 0) { term_println_c("  VMO alloc failed", 5); return; }
        g_curl_vmo = (u32)v;
        if (sys_vmo_map(g_curl_vmo, 0, VMO_PROT_READ | VMO_PROT_WRITE, &g_curl_va) != OLIVE_OK) {
            sys_cap_close(g_curl_vmo);
            g_curl_vmo = 0;
            g_curl_va = 0;
            term_println_c("  VMO map failed", 5);
            return;
        }
    }
    OliveHttpResp *r = (OliveHttpResp *)g_curl_va;
    if (!rpc_net_fetch_vmo(url, g_curl_vmo, r) || r->error_msg[0]) {
        term_println_c(r->error_msg[0] ? r->error_msg : "  fetch failed", 5);
        return;
    }
    char hdr[128]; usize p = 0;
    a_append(hdr, &p, sizeof(hdr), "  HTTP "); p += a_fmt_i64(hdr + p, sizeof(hdr) - p, r->status_code);
    a_append(hdr, &p, sizeof(hdr), "  bytes="); p += a_fmt_u64(hdr + p, sizeof(hdr) - p, r->body_len);
    a_append(hdr, &p, sizeof(hdr), "  rtt="); p += a_fmt_u64(hdr + p, sizeof(hdr) - p, r->rtt_ms);
    a_append(hdr, &p, sizeof(hdr), "ms");
    term_println_c(hdr, 1);
    char snip[240];
    usize sl = r->body_len < sizeof(snip) - 1 ? r->body_len : sizeof(snip) - 1;
    a_memcpy(snip, (const char *)(g_curl_va + OLIVE_HTTP_BODY_OFF), sl);
    snip[sl] = 0;
    term_println_c(snip, 0);
}

static void cmd_ipcbench(void) {
    u32 ca = 0, cb = 0;
    if (sys_chan_create(&ca, &cb) != OLIVE_OK) { term_println_c("  chan_create failed", 5); return; }
    OliveMsg tx, rx; a_memset(&tx, 0, sizeof(tx));
    tx.tag = 0x55; tx.data_len = 8;
    const u32 iters = 200;
    u64 t0 = sys_get_time_ns();
    for (u32 i = 0; i < iters; i++) {
        sys_chan_send(ca, &tx); sys_chan_recv(cb, &rx);
        sys_chan_send(cb, &rx); sys_chan_recv(ca, &tx);
    }
    u64 dt_ns = sys_get_time_ns() - t0;
    sys_cap_close(ca); sys_cap_close(cb);
    char line[80]; usize p = 0;
    a_append(line, &p, sizeof(line), "  200 round-trips: ");
    p += a_fmt_u64(line + p, sizeof(line) - p, dt_ns / (iters * 1000ULL));
    a_append(line, &p, sizeof(line), " us/rt");
    term_println_c(line, 1);
}

static u8 g_fpu_worker_stack[8192] __attribute__((aligned(16)));
static volatile i32 g_fpu_worker_ok = 0;

static void fpu_align_worker(u64 arg) {
    (void)arg;
    u64 rsp_val = 0;
    __asm__ volatile("mov %%rsp, %0" : "=r"(rsp_val));
    float __attribute__((aligned(16))) src[4] = { 1.5f, 2.5f, 3.5f, 4.5f };
    float __attribute__((aligned(16))) dst[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
    __asm__ volatile("movaps %1, %%xmm0\n\tmovaps %%xmm0, %0" : "=m"(dst) : "m"(src) : "xmm0");
    bool aligned = ((rsp_val & 0xFULL) == 0ULL || (rsp_val & 0xFULL) == 8ULL);
    if (aligned && dst[0] == 1.5f && dst[3] == 4.5f) {
        g_fpu_worker_ok = 1;
    }
    sys_exit(g_fpu_worker_ok ? 0 : 1);
}

static void cmd_fputest(void) {
    volatile double a = 3.14159265358979, b = 2.71828182845904;
    double c = a * b + 1.0;
    i64 chk = (i64)(c * 1000.0);
    term_println_c(chk == 9539 ? "  SSE2/FPU PASS (pi*e+1 = 9.5397)" : "  SSE2/FPU FAIL", chk == 9539 ? 1 : 5);
    g_fpu_worker_ok = 0;
    u32 tcap = 0;
    if (sys_thread_create(fpu_align_worker,
                          (u64)(uintptr_t)(g_fpu_worker_stack + sizeof(g_fpu_worker_stack)),
                          0, &tcap) == OLIVE_OK && tcap != 0) {
        i64 rc = sys_thread_join(tcap);
        sys_cap_close(tcap);
        term_println_c(rc == 0 && g_fpu_worker_ok ? "  SSE2 worker stack align PASS" : "  SSE2 worker stack align FAIL",
                       rc == 0 && g_fpu_worker_ok ? 1 : 5);
    } else {
        term_println_c("  SSE2 worker stack align FAIL (spawn)", 5);
    }
}

static void cmd_gpubench(void) {
    if (!g_shm->has_sysinfo) { term_println_c("  (no sysinfo cap)", 4); return; }
    OliveGpuBenchResult res;
    a_memset(&res, 0, sizeof(res));
    i64 rc = sys_gpu_ctl(APP_CAP_SYSINFO, OLIVE_GPU_OP_BLIT_BENCH, (u64)&res, 0);
    if (rc != OLIVE_OK) { term_println_c("  gpu benchmark failed", 5); return; }
    term_println_c("GPU Blitter Benchmark:", 1);
    term_println_c(res.hw_engine ? "  Engine:   Intel Xe Gen12 BCS0 (Hardware)"
                                 : "  Engine:   CPU Software Fallback", 3);
    char l1[80], l2[80];
    usize p1 = 0, p2 = 0;
    a_append(l1, &p1, sizeof(l1), "  Fill:     ");
    p1 += a_fmt_u64(l1 + p1, sizeof(l1) - p1, res.fill_mb_s);
    a_append(l1, &p1, sizeof(l1), " MB/s  (");
    p1 += a_fmt_u64(l1 + p1, sizeof(l1) - p1, res.fill_us);
    a_append(l1, &p1, sizeof(l1), " us, ");
    p1 += a_fmt_u64(l1 + p1, sizeof(l1) - p1, res.iterations);
    a_append(l1, &p1, sizeof(l1), "x1MiB)");
    a_append(l2, &p2, sizeof(l2), "  Copy:     ");
    p2 += a_fmt_u64(l2 + p2, sizeof(l2) - p2, res.copy_mb_s);
    a_append(l2, &p2, sizeof(l2), " MB/s  (");
    p2 += a_fmt_u64(l2 + p2, sizeof(l2) - p2, res.copy_us);
    a_append(l2, &p2, sizeof(l2), " us, ");
    p2 += a_fmt_u64(l2 + p2, sizeof(l2) - p2, res.iterations);
    a_append(l2, &p2, sizeof(l2), "x1MiB)");
    term_println_c(l1, 0);
    term_println_c(l2, 0);
    term_println_c(res.verified ? "  Verify:   PASS" : "  Verify:   FAIL", res.verified ? 1 : 5);

    OliveGpuRcsBench rcsb;
    a_memset(&rcsb, 0, sizeof(rcsb));
    if (sys_gpu_ctl(APP_CAP_SYSINFO, OLIVE_GPU_OP_RCS_BENCH, (u64)&rcsb, 0) == OLIVE_OK) {
        term_println_c("GPU Render/Compute (RCS0) Benchmark:", 1);
        term_println_c(rcsb.hw_engine ? "  Engine:   Intel Xe Gen12 RCS0 (Hardware)"
                                      : "  Engine:   Software Command Encoder Fallback", 3);
        char l3[80];
        usize p3 = 0;
        a_append(l3, &p3, sizeof(l3), "  Submit:   ");
        p3 += a_fmt_u64(l3 + p3, sizeof(l3) - p3, rcsb.ops_per_sec);
        a_append(l3, &p3, sizeof(l3), " ops/s  (");
        p3 += a_fmt_u64(l3 + p3, sizeof(l3) - p3, rcsb.total_us);
        a_append(l3, &p3, sizeof(l3), " us, ");
        p3 += a_fmt_u64(l3 + p3, sizeof(l3) - p3, rcsb.iterations);
        a_append(l3, &p3, sizeof(l3), " submits)");
        term_println_c(l3, 0);
        term_println_c(rcsb.verified ? "  Verify:   PASS" : "  Verify:   FAIL", rcsb.verified ? 1 : 5);
    }
}

static void cmd_brightness(const char *arg) {
    if (!g_shm->has_sysinfo) { term_println_c("  (no sysinfo cap)", 4); return; }
    OliveGpuInfo gi;
    a_memset(&gi, 0, sizeof(gi));
    if (sys_gpu_info(APP_CAP_SYSINFO, &gi) != OLIVE_OK) {
        term_println_c("  gpu info unavailable", 5);
        return;
    }
    if (!(gi.flags & OLIVE_GPU_FLAG_BACKLIGHT)) {
        term_println_c("  hardware backlight PWM not detected", 4);
        return;
    }
    const char *s = skip_ws(arg);
    if (!*s) {
        char line[48];
        usize p = 0;
        a_append(line, &p, sizeof(line), "  brightness: ");
        p += a_fmt_u64(line + p, sizeof(line) - p, gi.brightness_pct);
        a_append(line, &p, sizeof(line), "%");
        term_println_c(line, 1);
        return;
    }
    u32 val = 0;
    bool any = false;
    while (*s >= '0' && *s <= '9') {
        val = val * 10U + (u32)(*s - '0');
        any = true;
        s++;
    }
    if (!any || val < 5U || val > 100U) {
        term_println_c("  usage: brightness <5..100>", 4);
        return;
    }
    app_send_action(ACT_SET_BRIGHTNESS, (i32)val, NULL);
    char line[48];
    usize p = 0;
    a_append(line, &p, sizeof(line), "  brightness set to ");
    p += a_fmt_u64(line + p, sizeof(line) - p, val);
    a_append(line, &p, sizeof(line), "%");
    term_println_c(line, 1);
}

static u32 parse_u32_tok(const char **s, bool *ok) {
    const char *p = skip_ws(*s);
    u32 val = 0; bool any = false;
    while (*p >= '0' && *p <= '9') { val = val * 10U + (u32)(*p - '0'); any = true; p++; }
    *s = p;
    if (ok) *ok = any;
    return val;
}

static void cmd_volume(const char *arg) {
    if (!g_shm->has_sysinfo) { term_println_c("  (no sysinfo cap)", 4); return; }
    OliveAudioInfo ai; a_memset(&ai, 0, sizeof(ai));
    if (sys_audio_info(APP_CAP_SYSINFO, &ai) != OLIVE_OK || !(ai.flags & OLIVE_AUDIO_FLAG_PRESENT)) {
        term_println_c("  no Intel HDA audio device", 4);
        return;
    }
    const char *s = skip_ws(arg);
    if (!*s) {
        char line[64]; usize p = 0;
        a_append(line, &p, sizeof(line), "  volume: ");
        p += a_fmt_u64(line + p, sizeof(line) - p, ai.volume_pct);
        a_append(line, &p, sizeof(line), (ai.flags & OLIVE_AUDIO_FLAG_MUTED) ? "% [MUTED]" : "%");
        term_println_c(line, 1);
        return;
    }
    if (u_strcmp(s, "mute") == 0) {
        rpc_audio_ctl(OLIVE_AUDIO_OP_SET_MUTE, 1, 0);
        term_println_c("  audio muted", 1);
        return;
    }
    if (u_strcmp(s, "unmute") == 0) {
        rpc_audio_ctl(OLIVE_AUDIO_OP_SET_MUTE, 0, 0);
        term_println_c("  audio unmuted", 1);
        return;
    }
    bool ok = false;
    u32 pct = parse_u32_tok(&s, &ok);
    if (!ok || pct > 100U) { term_println_c("  usage: volume [0..100|mute|unmute]", 4); return; }
    rpc_audio_ctl(OLIVE_AUDIO_OP_SET_VOLUME, pct, 0);
    char line[48]; usize p = 0;
    a_append(line, &p, sizeof(line), "  volume set to ");
    p += a_fmt_u64(line + p, sizeof(line) - p, pct);
    a_append(line, &p, sizeof(line), "%");
    term_println_c(line, 1);
}

static void cmd_beep(const char *arg) {
    if (!g_shm->has_sysinfo) { term_println_c("  (no sysinfo cap)", 4); return; }
    const char *s = skip_ws(arg);
    bool ok1 = false, ok2 = false;
    u32 freq = parse_u32_tok(&s, &ok1);
    u32 ms = parse_u32_tok(&s, &ok2);
    if (!ok1) freq = 440U;
    if (!ok2) ms = 220U;
    i64 rc = rpc_audio_ctl(OLIVE_AUDIO_OP_PLAY_TONE, freq, ms);
    term_println_c(rc == OLIVE_OK ? "  playing tone" : "  audio unavailable", rc == OLIVE_OK ? 1 : 4);
}

static void cmd_diskls(const char *arg) {
    if (!g_shm->has_sysinfo) { term_println_c("  (no sysinfo cap)", 4); return; }
    const char *s = skip_ws(arg);
    bool ok = false;
    u32 vol = parse_u32_tok(&s, &ok);
    if (!ok) vol = 0;
    char path[128];
    parse_tok(s, path, sizeof(path));
    if (!path[0]) a_strcpy(path, "/", sizeof(path));

    OliveDirEntry ents[32];
    OliveStorListReq req; a_memset(&req, 0, sizeof(req));
    req.vol_id = vol; req.max_entries = 32; req.entries_ptr = (u64)ents;
    a_strcpy(req.path, path, sizeof(req.path));
    i64 cnt = sys_storage_ctl(APP_CAP_SYSINFO, OLIVE_STOR_OP_LIST, (u64)&req);
    if (cnt < 0) { term_println_c("  volume or path not found", 5); return; }
    if (cnt == 0) { term_println_c("  (empty directory)", 2); return; }
    for (i64 i = 0; i < cnt; i++) {
        char line[96]; usize p = 0;
        a_append(line, &p, sizeof(line), ents[i].is_dir ? "  [D] " : "      ");
        a_append(line, &p, sizeof(line), ents[i].name);
        if (!ents[i].is_dir) {
            while (p < 36) line[p++] = ' ';
            p += a_fmt_u64(line + p, sizeof(line) - p, ents[i].size);
            a_append(line, &p, sizeof(line), " B");
        }
        term_println_c(line, ents[i].is_dir ? 3 : 0);
    }
}

static void cmd_diskcat(const char *arg) {
    if (!g_shm->has_sysinfo) { term_println_c("  (no sysinfo cap)", 4); return; }
    const char *s = skip_ws(arg);
    bool ok = false;
    u32 vol = parse_u32_tok(&s, &ok);
    char path[128];
    parse_tok(s, path, sizeof(path));
    if (!ok || !path[0]) { term_println_c("  usage: diskcat <vol> <path>", 4); return; }

    char buf[1025]; a_memset(buf, 0, sizeof(buf));
    OliveStorReadReq req; a_memset(&req, 0, sizeof(req));
    req.vol_id = vol; req.offset = 0; req.max_len = 1024; req.buf_ptr = (u64)buf;
    a_strcpy(req.path, path, sizeof(req.path));
    i64 got = sys_storage_ctl(APP_CAP_SYSINFO, OLIVE_STOR_OP_READ, (u64)&req);
    if (got < 0) { term_println_c("  file not found", 5); return; }
    buf[got] = 0;
    term_println_c(buf, 0);
}

static bool parse_u32_hex_or_dec(const char *s, u32 *out) {
    s = skip_ws(s);
    if (!*s) return false;
    u32 base = 10;
    if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) { base = 16; s += 2; }
    u32 val = 0;
    bool any = false;
    while (*s && *s != ' ') {
        u32 d = 0;
        if (*s >= '0' && *s <= '9') d = (u32)(*s - '0');
        else if (base == 16 && *s >= 'a' && *s <= 'f') d = (u32)(*s - 'a' + 10);
        else if (base == 16 && *s >= 'A' && *s <= 'F') d = (u32)(*s - 'A' + 10);
        else return false;
        val = val * base + d;
        any = true;
        s++;
    }
    if (!any) return false;
    *out = val;
    return true;
}

static void term_batdebug_emit(void *ctx, const char *line) {
    (void)ctx;
    if (!line) return;
    /* Bypass g_hook_out (8 KiB PshBuf) so full batdebug reaches Terminal & LOG.TXT */
    char cur[TERM_MAX_COLS];
    usize p = 0;
    for (usize i = 0; line[i]; i++) {
        if (line[i] == '\n' || p + 1 >= TERM_MAX_COLS) {
            cur[p] = 0;
            push_line(cur, 0);
            p = 0;
            if (line[i] != '\n') cur[p++] = line[i];
        } else if (line[i] != '\r') {
            cur[p++] = line[i];
        }
    }
    if (p > 0) {
        cur[p] = 0;
        push_line(cur, 0);
    }
    g_scroll = 0;
    if (g_mirror_serial) {
        usize sl = u_strlen(line);
        serial_write_chunked(line, sl);
        if (sl == 0 || line[sl - 1] != '\n') sys_debug_write(APP_CAP_CONSOLE, "\n", 1);
    }
}

static void cmd_suspend(const char *arg) {
    if (!g_shm->has_sysinfo) { term_println_c("  (no sysinfo cap)", 4); return; }
    u32 wake_ms = 0U;
    const char *s = skip_ws(arg);
    if (*s) {
        if (!parse_u32_hex_or_dec(s, &wake_ms) || wake_ms > 86400000U) {
            term_println_c("  usage: suspend [wake_after_ms]", 4);
            return;
        }
    }
    OlivePmResult res;
    a_memset(&res, 0, sizeof(res));
    i64 rc = rpc_pm_suspend(wake_ms, 0U, &res);
    if (rc != OLIVE_OK) {
        term_println_c("  suspend failed or busy", 5);
        return;
    }
    char line[160]; usize p = 0;
    a_append(line, &p, sizeof(line), "Resumed from s2idle: wake=");
    a_append(line, &p, sizeof(line), uacpi_wake_reason_name(res.wake_reason));
    a_append(line, &p, sizeof(line), " slept=");
    p += a_fmt_u64(line + p, sizeof(line) - p, res.slept_ms);
    a_append(line, &p, sizeof(line), "ms aps=");
    p += a_fmt_u64(line + p, sizeof(line) - p, res.aps_parked);
    a_append(line, &p, sizeof(line), "/");
    p += a_fmt_u64(line + p, sizeof(line) - p, res.aps_total);
    a_append(line, &p, sizeof(line), " rtc=");
    a_append(line, &p, sizeof(line), res.rtc_resynced ? "resynced" : "kept");
    term_println_c(line, 1);
}

static bool parse_lid_policy_tok(const char *s, u32 *out) {
    if (u_strcmp(s, "suspend") == 0)  { *out = OLIVE_LID_ACT_SUSPEND; return true; }
    if (u_strcmp(s, "blank") == 0)    { *out = OLIVE_LID_ACT_BLANK; return true; }
    if (u_strcmp(s, "ignore") == 0)   { *out = OLIVE_LID_ACT_IGNORE; return true; }
    if (u_strcmp(s, "poweroff") == 0) { *out = OLIVE_LID_ACT_POWEROFF; return true; }
    return false;
}

static void cmd_pm(int argc, char **argv) {
    if (!g_shm->has_sysinfo) { term_println_c("  (no sysinfo cap)", 4); return; }
    const char *sub = (argc >= 2) ? argv[1] : "status";
    if (u_strcmp(sub, "status") == 0) {
        static UAcpiState s_st;
        OlivePmInfo pm;
        (void)uacpi_query(APP_CAP_SYSINFO, &s_st);
        if (!uacpi_pm_get_info(APP_CAP_SYSINFO, &pm)) {
            term_println_c("  PM unavailable", 5);
            return;
        }
        static char s_buf[1024];
        uacpi_fmt_pm(&pm, &s_st, s_buf, sizeof(s_buf));
        term_println_c(s_buf, 0);
        return;
    }
    if (u_strcmp(sub, "suspend") == 0) {
        cmd_suspend(argc >= 3 ? argv[2] : "");
        return;
    }
    if (u_strcmp(sub, "blank") == 0) {
        if (argc >= 3 && u_strcmp(argv[2], "on") == 0) {
            (void)rpc_pm_display_blank(true);
            term_println_c("Display blanked", 1);
        } else if (argc >= 3 && u_strcmp(argv[2], "off") == 0) {
            (void)rpc_pm_display_blank(false);
            term_println_c("Display restored", 1);
        } else {
            term_println_c("  usage: pm blank <on|off>", 4);
        }
        return;
    }
    if (u_strcmp(sub, "lid") == 0) {
        OlivePmInfo pm;
        if (!uacpi_pm_get_info(APP_CAP_SYSINFO, &pm)) {
            term_println_c("  PM unavailable", 5);
            return;
        }
        if (argc < 3) {
            char line[96]; usize p = 0;
            a_append(line, &p, sizeof(line), "Lid Switch: ");
            a_append(line, &p, sizeof(line), uacpi_lid_state_name(pm.lid_state));
            if (pm.lid_simulated) a_append(line, &p, sizeof(line), " (sim)");
            a_append(line, &p, sizeof(line), "  policy=");
            a_append(line, &p, sizeof(line), uacpi_lid_policy_name(pm.lid_policy));
            term_println_c(line, 1);
            return;
        }
        u32 pol = pm.lid_policy;
        if (u_strcmp(argv[2], "sim") == 0 && argc >= 4) {
            u32 sim = OLIVE_LID_SIM_KEEP;
            if (u_strcmp(argv[3], "open") == 0) sim = OLIVE_LID_SIM_OPEN;
            else if (u_strcmp(argv[3], "closed") == 0) sim = OLIVE_LID_SIM_CLOSED;
            else if (u_strcmp(argv[3], "real") == 0) sim = OLIVE_LID_SIM_REAL;
            else { term_println_c("  usage: pm lid sim <open|closed|real>", 4); return; }
            if (rpc_pm_set_lid_cfg(pol, sim) == OLIVE_OK) {
                term_println_c("Lid simulation updated", 1);
            } else {
                term_println_c("  failed to update lid sim", 5);
            }
            return;
        }
        if (parse_lid_policy_tok(argv[2], &pol)) {
            if (rpc_pm_set_lid_cfg(pol, OLIVE_LID_SIM_KEEP) == OLIVE_OK) {
                char line[64]; usize p = 0;
                a_append(line, &p, sizeof(line), "Lid policy: ");
                a_append(line, &p, sizeof(line), uacpi_lid_policy_name((u8)pol));
                term_println_c(line, 1);
            } else {
                term_println_c("  failed to update lid policy", 5);
            }
            return;
        }
        term_println_c("  usage: pm lid [suspend|blank|ignore|poweroff|sim <open|closed|real>]", 4);
        return;
    }
    term_println_c("  usage: pm [status|suspend [ms]|lid [suspend|blank|ignore|poweroff|sim ...]|blank <on|off>]", 4);
}

static void cmd_acpi(const char *arg) {
    if (!g_shm->has_sysinfo) { term_println_c("  (no sysinfo cap)", 4); return; }
    const char *sub = skip_ws(arg);

    if (u_strcmp(sub, "poweroff") == 0) {
        term_println_c("ACPI S5 poweroff...", 4);
        app_send_action(ACT_POWEROFF, 0, NULL);
        return;
    }
    if (u_strcmp(sub, "reboot") == 0) {
        term_println_c("ACPI reset...", 4);
        app_send_action(ACT_REBOOT, 0, NULL);
        return;
    }
    if (starts_with(sub, "suspend")) {
        cmd_suspend(skip_ws(sub + 7));
        return;
    }

    static UAcpiState s_acpi;
    static char s_out[4096];
    if (!uacpi_query(APP_CAP_SYSINFO, &s_acpi)) {
        term_println_c("  ACPI unavailable", 5);
        return;
    }

    if (!*sub || u_strcmp(sub, "info") == 0) {
        uacpi_fmt_summary(&s_acpi, s_out, sizeof(s_out));
        term_println_c(s_out, 0);
    } else if (u_strcmp(sub, "tables") == 0) {
        uacpi_fmt_tables(&s_acpi.info, s_out, sizeof(s_out));
        term_println_c(s_out, 0);
    } else if (u_strcmp(sub, "devices") == 0) {
        uacpi_fmt_devices(&s_acpi.aml, s_out, sizeof(s_out));
        term_println_c(s_out, 0);
    } else if (u_strcmp(sub, "thermal") == 0) {
        uacpi_fmt_thermal(&s_acpi, s_out, sizeof(s_out));
        term_println_c(s_out, 0);
    } else if (u_strcmp(sub, "battery") == 0) {
        UAcpiBattery bat;
        uacpi_read_battery(APP_CAP_SYSINFO, &s_acpi, &bat);
        uacpi_fmt_battery(&s_acpi, &bat, s_out, sizeof(s_out));
        term_println_c(s_out, 0);
    } else if (u_strcmp(sub, "batdebug") == 0) {
        uacpi_batdebug(APP_CAP_SYSINFO, &s_acpi, term_batdebug_emit, NULL);
    } else if (u_strcmp(sub, "lid") == 0) {
        OlivePmInfo pm;
        if (uacpi_pm_get_info(APP_CAP_SYSINFO, &pm)) {
            char line[128]; usize p = 0;
            a_append(line, &p, sizeof(line), "Lid Switch: state=");
            a_append(line, &p, sizeof(line), uacpi_lid_state_name(pm.lid_state));
            if (pm.lid_simulated) a_append(line, &p, sizeof(line), " (sim)");
            a_append(line, &p, sizeof(line), "  policy=");
            a_append(line, &p, sizeof(line), uacpi_lid_policy_name(pm.lid_policy));
            a_append(line, &p, sizeof(line), "  PNP0C0D=");
            a_append(line, &p, sizeof(line), s_acpi.aml.has_lid ? "yes" : "no");
            term_println_c(line, 1);
        } else {
            term_println_c("  PM unavailable", 5);
        }
    } else if (u_strcmp(sub, "liddebug") == 0) {
        uacpi_liddebug(APP_CAP_SYSINFO, &s_acpi, term_batdebug_emit, NULL);
    } else if (starts_with(sub, "ec")) {
        const char *rest = skip_ws(sub + 2);
        if (!*rest) {
            char line[96]; usize p = 0;
            if (!s_acpi.info.ec_present) {
                term_println_c("  ACPI EC not present on this platform", 4);
            } else {
                a_append(line, &p, sizeof(line), "  EC cmd=0x");
                p += a_fmt_hex(line + p, sizeof(line) - p, s_acpi.info.ec_cmd_port, 2);
                a_append(line, &p, sizeof(line), "  data=0x");
                p += a_fmt_hex(line + p, sizeof(line) - p, s_acpi.info.ec_data_port, 2);
                if (s_acpi.tel.ec_present) {
                    a_append(line, &p, sizeof(line), "  status=0x");
                    p += a_fmt_hex(line + p, sizeof(line) - p, s_acpi.tel.ec_status, 2);
                }
                term_println_c(line, 1);
            }
        } else {
            u32 reg = 0;
            if (!parse_u32_hex_or_dec(rest, &reg) || reg > 255U) {
                term_println_c("  usage: acpi ec [0..255|0x00..0xff]", 4);
                return;
            }
            u8 val = 0;
            i64 rc = sys_acpi_ctl(APP_CAP_SYSINFO, OLIVE_ACPI_OP_EC_READ, reg, (u64)&val);
            if (rc != OLIVE_OK) {
                term_println_c("  EC read unavailable or timed out", 5);
                return;
            }
            char line[64]; usize p = 0;
            a_append(line, &p, sizeof(line), "  EC[0x");
            p += a_fmt_hex(line + p, sizeof(line) - p, reg, 2);
            a_append(line, &p, sizeof(line), "] = 0x");
            p += a_fmt_hex(line + p, sizeof(line) - p, val, 2);
            a_append(line, &p, sizeof(line), " (");
            p += a_fmt_u64(line + p, sizeof(line) - p, val);
            a_append(line, &p, sizeof(line), ")");
            term_println_c(line, 1);
        }
    } else if (starts_with(sub, "dump")) {
        char sig[8]; a_memset(sig, 0, sizeof(sig));
        parse_tok(sub + 4, sig, sizeof(sig));
        if (u_strlen(sig) != 4) { term_println_c("  usage: acpi dump <SIG>", 4); return; }
        i32 idx = -1;
        for (u32 i = 0; i < s_acpi.info.table_count; i++) {
            const char *ts = s_acpi.info.tables[i].signature;
            bool match = true;
            for (int k = 0; k < 4; k++) {
                char a = ts[k], b = sig[k];
                if (a >= 'a' && a <= 'z') a = (char)(a - 32);
                if (b >= 'a' && b <= 'z') b = (char)(b - 32);
                if (a != b) { match = false; break; }
            }
            if (match && sig[4] == 0) { idx = (i32)i; break; }
        }
        if (idx < 0) { term_println_c("  ACPI table not found", 5); return; }
        u8 raw[128]; a_memset(raw, 0, sizeof(raw));
        OliveAcpiReadReq req = { .offset = 0, .max_len = sizeof(raw), .buf_ptr = (u64)raw };
        i64 got = sys_acpi_ctl(APP_CAP_SYSINFO, OLIVE_ACPI_OP_READ_TABLE, (u64)idx, (u64)&req);
        if (got <= 0) { term_println_c("  failed to read ACPI table", 5); return; }
        uacpi_fmt_hex_dump(raw, (usize)got, 0, s_out, sizeof(s_out));
        term_println_c(s_out, 0);
    } else {
        term_println_c("  usage: acpi [info|tables|devices|thermal|battery|batdebug|lid|liddebug|suspend [ms]|ec [reg]|dump <SIG>|poweroff|reboot]", 4);
    }
}

typedef struct {
    u8  e_ident[16];
    u16 e_type;
    u16 e_machine;
    u32 e_version;
    u64 e_entry;
    u64 e_phoff;
    u64 e_shoff;
    u32 e_flags;
    u16 e_ehsize;
    u16 e_phentsize;
    u16 e_phnum;
    u16 e_shentsize;
    u16 e_shnum;
    u16 e_shstrndx;
} __attribute__((packed)) TermElf64Ehdr;

typedef struct {
    u32 p_type;
    u32 p_flags;
    u64 p_offset;
    u64 p_vaddr;
    u64 p_paddr;
    u64 p_filesz;
    u64 p_memsz;
    u64 p_align;
} __attribute__((packed)) TermElf64Phdr;

static void make_base_elf(u8 buf[128], u64 entry, u64 vaddr, u64 filesz, u64 memsz, u64 offset, u32 flags) {
    a_memset(buf, 0, 128);
    TermElf64Ehdr *eh = (TermElf64Ehdr *)buf;
    eh->e_ident[0] = 0x7F; eh->e_ident[1] = 'E'; eh->e_ident[2] = 'L'; eh->e_ident[3] = 'F';
    eh->e_ident[4] = 2; eh->e_ident[5] = 1; eh->e_ident[6] = 1;
    eh->e_type = 2; eh->e_machine = 62; eh->e_version = 1;
    eh->e_entry = entry;
    eh->e_phoff = sizeof(TermElf64Ehdr);
    eh->e_ehsize = sizeof(TermElf64Ehdr);
    eh->e_phentsize = sizeof(TermElf64Phdr);
    eh->e_phnum = 1;
    TermElf64Phdr *ph = (TermElf64Phdr *)(buf + sizeof(TermElf64Ehdr));
    ph->p_type = 1; /* PT_LOAD */
    ph->p_flags = flags;
    ph->p_offset = offset;
    ph->p_vaddr = vaddr;
    ph->p_paddr = vaddr;
    ph->p_filesz = filesz;
    ph->p_memsz = memsz;
    ph->p_align = 0x1000;
}

static bool sec_expect(bool cond, const char *label, u32 *fails) {
    char line[112]; usize p = 0;
    a_append(line, &p, sizeof(line), cond ? "  [OK]   " : "  [FAIL] ");
    a_append(line, &p, sizeof(line), label);
    term_println_c(line, cond ? 1 : 5);
    if (!cond) (*fails)++;
    return cond;
}

static u8 g_sectest_stack[8192] __attribute__((aligned(16)));

static void sectest_tlb_worker(u64 arg) {
    (void)arg;
    for (int i = 0; i < 64; i++) {
        i64 v = sys_vmo_create(4096);
        if (v <= 0) sys_exit(10);
        u64 va = 0;
        if (sys_vmo_map((u32)v, 0, VMO_PROT_READ | VMO_PROT_WRITE, &va) != OLIVE_OK) {
            sys_cap_close((u32)v);
            sys_exit(11);
        }
        *(volatile u64 *)va = 0x51A70000ULL + (u64)i;
        if (*(volatile u64 *)va != 0x51A70000ULL + (u64)i) sys_exit(12);
        if (sys_vmo_unmap(va, 4096) != OLIVE_OK) sys_exit(13);
        if (sys_cap_close((u32)v) != OLIVE_OK) sys_exit(14);
    }
    sys_exit(0);
}

static u32 cmd_ecsectest(void);

static void cmd_sectest(void) {
    u32 fails = 0;
    term_println_c("Running Ring 3 adversarial security self-test...", 3);

    /* 1. Kernel / HHDM / NULL / unmapped pointer rejection */
    sec_expect(sys_debug_write(APP_CAP_CONSOLE, (const char *)0xFFFFFFFF80000000ULL, 16) == OLIVE_ERR_FAULT,
               "debug_write rejects kernel pointer", &fails);
    if (g_shm->has_sysinfo) {
        sec_expect(sys_sysinfo(APP_CAP_SYSINFO, (OliveSysInfo *)0xFFFF800000000000ULL) == OLIVE_ERR_FAULT,
                   "sysinfo rejects HHDM pointer", &fails);
        sec_expect(sys_sysinfo(APP_CAP_SYSINFO, NULL) == OLIVE_ERR_FAULT,
                   "sysinfo rejects NULL pointer", &fails);
        sec_expect(sys_sysinfo(APP_CAP_SYSINFO, (OliveSysInfo *)0xDEADBEEF0000ULL) == OLIVE_ERR_FAULT,
                   "sysinfo rejects unmapped user pointer", &fails);
    }

    /* 2. Forged/wrong-type capability & rights escalation denial */
    OliveSysInfo si;
    sec_expect(sys_sysinfo(0x1234U, &si) == OLIVE_ERR_BADCAP,
               "forged capability handle rejected", &fails);
    sec_expect(sys_sysinfo(APP_CAP_CONSOLE, &si) == OLIVE_ERR_BADCAP,
               "wrong-type capability rejected", &fails);

    i64 vmo = sys_vmo_create(4096);
    if (sec_expect(vmo > 0, "vmo_create for attenuation test", &fails)) {
        i64 ro = sys_cap_dup((u32)vmo, RIGHT_READ | RIGHT_MAP);
        u64 va = 0;
        sec_expect(ro > 0, "vmo_dup attenuated to RO+MAP", &fails);
        if (ro > 0) {
            sec_expect(sys_vmo_map((u32)ro, 0, VMO_PROT_READ | VMO_PROT_WRITE, &va) == OLIVE_ERR_ACCESS,
                       "RO VMO rejects writable mapping", &fails);
            sec_expect(sys_cap_dup((u32)ro, RIGHT_WRITE | RIGHT_MAP) == OLIVE_ERR_ACCESS,
                       "rights escalation via cap_dup rejected", &fails);
            sys_cap_close((u32)ro);
        }
        sys_cap_close((u32)vmo);
    }

    /* 3. Malformed ELF64 rejection (W^X, bounds, integer overflow, kernel VA) */
    u32 cp = 0;
    if (sec_expect(sys_proc_create("sectest-elf", &cp) > 1 && cp > 0, "proc_create for ELF tests", &fails)) {
        u64 entry = 0;
        u8 buf[128];

        /* (a) Truncated header */
        a_memset(buf, 0, sizeof(buf));
        sec_expect(sys_proc_load_elf(cp, buf, 16, &entry) == OLIVE_ERR_INVAL,
                   "ELF rejects truncated header", &fails);

        /* (b) Bad magic / machine */
        make_base_elf(buf, 0x400000, 0x400000, 4, 4096, 120, 5);
        buf[0] = 'X';
        sec_expect(sys_proc_load_elf(cp, buf, sizeof(buf), &entry) == OLIVE_ERR_INVAL,
                   "ELF rejects bad magic", &fails);

        /* (c) Program header table overflow */
        make_base_elf(buf, 0x400000, 0x400000, 4, 4096, 120, 5);
        ((TermElf64Ehdr *)buf)->e_phoff = 0xFFFFFFFFFFFFFFF0ULL;
        ((TermElf64Ehdr *)buf)->e_phnum = 60;
        sec_expect(sys_proc_load_elf(cp, buf, sizeof(buf), &entry) == OLIVE_ERR_INVAL,
                   "ELF rejects overflowing phoff+phnum*phentsize", &fails);

        /* (d) W+X segment (W^X violation) */
        make_base_elf(buf, 0x400000, 0x400000, 4, 4096, 120, 7); /* PF_R|PF_W|PF_X */
        sec_expect(sys_proc_load_elf(cp, buf, sizeof(buf), &entry) == OLIVE_ERR_INVAL,
                   "ELF rejects W+X segment (W^X)", &fails);

        /* (e) Kernel VA segment + p_filesz > p_memsz */
        make_base_elf(buf, 0xFFFFFFFF80001000ULL, 0xFFFFFFFF80001000ULL, 4, 4096, 120, 5);
        sec_expect(sys_proc_load_elf(cp, buf, sizeof(buf), &entry) == OLIVE_ERR_INVAL,
                   "ELF rejects kernel-range vaddr", &fails);

        /* (f) p_offset + p_filesz 64-bit wraparound */
        make_base_elf(buf, 0x400000, 0x400000, 0x100, 0x1000, 0xFFFFFFFFFFFFFF80ULL, 5);
        sec_expect(sys_proc_load_elf(cp, buf, sizeof(buf), &entry) == OLIVE_ERR_INVAL,
                   "ELF rejects p_offset+p_filesz wraparound", &fails);

        sys_cap_close(cp);
    }

    /* 4. Invalid syscall number & kernel/invalid bounds */
    sec_expect(syscall4(999, 0, 0, 0, 0) == OLIVE_ERR_NOSYS,
               "invalid syscall 999 returns NOSYS", &fails);
    sec_expect(sys_vmo_unmap(0xFFFFFFFF80000000ULL, 4096) == OLIVE_ERR_INVAL,
               "vmo_unmap rejects kernel VA", &fails);
    if (g_shm->has_sysinfo) {
        sec_expect(sys_audio_ctl(APP_CAP_SYSINFO, 999, 0, 0) < 0,
                   "audio_ctl rejects unknown op", &fails);
        sec_expect(sys_storage_ctl(APP_CAP_SYSINFO, 999, 0) < 0,
                   "storage_ctl rejects unknown op", &fails);
        sec_expect(sys_acpi_info(APP_CAP_SYSINFO, (OliveAcpiInfo *)0xFFFFFFFF80000000ULL) == OLIVE_ERR_FAULT,
                   "acpi_info rejects kernel pointer", &fails);
        static OliveAcpiInfo s_sec_ai;
        sec_expect(sys_acpi_info(APP_CAP_CONSOLE, &s_sec_ai) == OLIVE_ERR_BADCAP,
                   "acpi_info rejects wrong-type capability", &fails);
        u8 tmp_b[16];
        OliveAcpiReadReq ok_req = { .offset = 0, .max_len = 16, .buf_ptr = (u64)tmp_b };
        OliveAcpiReadReq bad_req = { .offset = 0, .max_len = 16, .buf_ptr = 0xFFFFFFFF80000000ULL };
        sec_expect(sys_acpi_ctl(APP_CAP_SYSINFO, OLIVE_ACPI_OP_READ_TABLE, 999, (u64)&ok_req) == OLIVE_ERR_NOTFOUND,
                   "acpi_ctl rejects out-of-range table index", &fails);
        sec_expect(sys_acpi_ctl(APP_CAP_SYSINFO, OLIVE_ACPI_OP_READ_TABLE, 0, (u64)&bad_req) == OLIVE_ERR_FAULT,
                   "acpi_ctl rejects kernel destination buffer", &fails);
        sec_expect(sys_acpi_ctl(APP_CAP_SYSINFO, 999, 0, 0) == OLIVE_ERR_INVAL,
                   "acpi_ctl rejects unknown op", &fails);

        /* 4b. Read-only CAP_SYSINFO must NOT allow mapping physical RAM */
        i64 ro_sys = sys_cap_dup(APP_CAP_SYSINFO, RIGHT_READ);
        if (sec_expect(ro_sys > 0, "cap_dup creates read-only SYSINFO", &fails)) {
            i64 mmio = sys_mmio_create((u32)ro_sys, 0x200000ULL, 4096);
            if (mmio > 0) {
                u64 mva = 0;
                i64 mrc = sys_mmio_map((u32)mmio, 0, &mva);
                char leak[128]; usize lp = 0;
                a_append(leak, &lp, sizeof(leak), "  [LEAK] RO SYSINFO mapped phys 0x200000 -> rc=");
                lp += a_fmt_i64(leak + lp, sizeof(leak) - lp, mrc);
                if (mrc == OLIVE_OK && mva != 0) {
                    u64 word = *(volatile u64 *)mva;
                    a_append(leak, &lp, sizeof(leak), " va=0x");
                    lp += a_fmt_hex(leak + lp, sizeof(leak) - lp, mva, 16);
                    a_append(leak, &lp, sizeof(leak), " qword=0x");
                    lp += a_fmt_hex(leak + lp, sizeof(leak) - lp, word, 16);
                    sys_vmo_unmap(mva, 4096);
                }
                term_println_c(leak, 5);
                sys_cap_close((u32)mmio);
            }
            sec_expect(mmio == OLIVE_ERR_ACCESS,
                       "RO sysinfo rejects mapping physical RAM via mmio_create", &fails);
            sec_expect(sys_mmio_create((u32)ro_sys, 0x0ULL, 4096) == OLIVE_ERR_ACCESS,
                       "RO sysinfo rejects mmio_create at 0x0", &fails);
            sec_expect(syscall4(SYS_POWEROFF, (u32)ro_sys, 0, 0, 0) == OLIVE_ERR_ACCESS,
                       "RO sysinfo rejects poweroff", &fails);
            sec_expect(syscall4(SYS_REBOOT, (u32)ro_sys, 0, 0, 0) == OLIVE_ERR_ACCESS,
                       "RO sysinfo rejects reboot", &fails);
            sec_expect(syscall4(SYS_REBOOT, (u32)ro_sys, OLIVE_REBOOT_SAVELOG, 0, 0) == OLIVE_ERR_ACCESS,
                       "RO sysinfo rejects savelog reboot", &fails);
            sec_expect(syscall4(SYS_REBOOT, (u32)ro_sys, OLIVE_REBOOT_TEST_PANIC, 0, 0) == OLIVE_ERR_ACCESS,
                       "RO sysinfo rejects test panic reboot", &fails);
            sec_expect(sys_acpi_ctl((u32)ro_sys, OLIVE_ACPI_OP_POWER_ACTION, OLIVE_ACPI_ACT_POWEROFF, 0) == OLIVE_ERR_ACCESS,
                       "RO sysinfo rejects acpi_ctl power action", &fails);
            sec_expect(sys_acpi_ctl((u32)ro_sys, OLIVE_ACPI_OP_CLEAR_PM1_STS, 0, 0) == OLIVE_ERR_ACCESS,
                       "RO sysinfo rejects acpi_ctl clear_pm1_sts", &fails);
            OliveAcpiEcIndexReq ec_idx_dummy = { 1, 0, 1, 0xE0, 4, 0x0260ULL };
            u32 ec_idx_val = 0;
            i64 ec_rd_rc = sys_acpi_ctl((u32)ro_sys, OLIVE_ACPI_OP_EC_INDEX_READ,
                                        (u64)(uintptr_t)&ec_idx_dummy, (u64)(uintptr_t)&ec_idx_val);
            sec_expect(ec_rd_rc == OLIVE_ERR_ACCESS || ec_rd_rc == OLIVE_ERR_NOTFOUND,
                       "RO sysinfo rejects acpi_ctl ec_index_read on unregistered port", &fails);
            OliveAcpiEcIndexRegReq ec_reg_dummy = { 1, 0, 1, 0, 0, 0x0250ULL };
            sec_expect(sys_acpi_ctl((u32)ro_sys, OLIVE_ACPI_OP_EC_INDEX_REG,
                                    (u64)(uintptr_t)&ec_reg_dummy, 0) == OLIVE_ERR_ACCESS,
                       "RO sysinfo rejects acpi_ctl ec_index_reg", &fails);
            OliveAcpiEcMapReq ec_map_dummy = { 0xFE000000ULL, 256U, 0U };
            sec_expect(sys_acpi_ctl((u32)ro_sys, OLIVE_ACPI_OP_EC_MEM_MAP,
                                    (u64)(uintptr_t)&ec_map_dummy, 0) == OLIVE_ERR_ACCESS,
                       "RO sysinfo rejects acpi_ctl ec_mem_map", &fails);
            sec_expect(sys_acpi_ctl((u32)ro_sys, OLIVE_ACPI_OP_EC_LOCK, 0, 0) == OLIVE_ERR_ACCESS,
                       "RO sysinfo rejects acpi_ctl ec_lock", &fails);
            OlivePmInfo pm_ro; a_memset(&pm_ro, 0, sizeof(pm_ro));
            OlivePmSuspendReq sreq_ro; a_memset(&sreq_ro, 0, sizeof(sreq_ro));
            OliveAcpiLidMap lmap_ro; a_memset(&lmap_ro, 0, sizeof(lmap_ro));
            sec_expect(sys_acpi_ctl((u32)ro_sys, OLIVE_ACPI_OP_PM_INFO, (u64)(uintptr_t)&pm_ro, 0) == OLIVE_OK,
                       "RO sysinfo allows acpi_ctl pm_info", &fails);
            sec_expect(sys_acpi_ctl((u32)ro_sys, OLIVE_ACPI_OP_PM_SUSPEND, (u64)(uintptr_t)&sreq_ro, 0) == OLIVE_ERR_ACCESS,
                       "RO sysinfo rejects acpi_ctl pm_suspend", &fails);
            sec_expect(sys_acpi_ctl((u32)ro_sys, OLIVE_ACPI_OP_LID_SET_MAP, (u64)(uintptr_t)&lmap_ro, 0) == OLIVE_ERR_ACCESS,
                       "RO sysinfo rejects acpi_ctl lid_set_map", &fails);
            sec_expect(sys_acpi_ctl((u32)ro_sys, OLIVE_ACPI_OP_LID_SET_CFG, 0, 0) == OLIVE_ERR_ACCESS,
                       "RO sysinfo rejects acpi_ctl lid_set_cfg", &fails);
            sec_expect(sys_acpi_ctl((u32)ro_sys, OLIVE_ACPI_OP_DISPLAY_BLANK, 1, 0) == OLIVE_ERR_ACCESS,
                       "RO sysinfo rejects acpi_ctl display_blank", &fails);
            OliveFbMapInfo fb_dummy; a_memset(&fb_dummy, 0, sizeof(fb_dummy));
            sec_expect(sys_fb_map((u32)ro_sys, &fb_dummy) == OLIVE_ERR_ACCESS,
                       "RO sysinfo rejects fb_map", &fails);
            sec_expect(sys_fb_set_gui((u32)ro_sys, false) == OLIVE_ERR_ACCESS,
                       "RO sysinfo rejects fb_set_gui", &fails);
            i64 ntf = sys_notify_create();
            if (ntf > 0) {
                sec_expect(sys_irq_bind((u32)ro_sys, 1, 0x40, (u32)ntf, 1) == OLIVE_ERR_ACCESS,
                           "RO sysinfo rejects irq_bind", &fails);
                sys_cap_close((u32)ntf);
            }
            u8 pkt_dummy[64]; a_memset(pkt_dummy, 0, sizeof(pkt_dummy));
            sec_expect(sys_net_tx((u32)ro_sys, pkt_dummy, sizeof(pkt_dummy)) == OLIVE_ERR_ACCESS,
                       "RO sysinfo rejects net_tx", &fails);
            sec_expect(sys_net_rx((u32)ro_sys, pkt_dummy, sizeof(pkt_dummy), 0) == OLIVE_ERR_ACCESS,
                       "RO sysinfo rejects net_rx", &fails);
            OliveWifiCtl wctl; a_memset(&wctl, 0, sizeof(wctl));
            sec_expect(sys_wifi_ctl((u32)ro_sys, &wctl) == OLIVE_ERR_ACCESS,
                       "RO sysinfo rejects wifi_ctl", &fails);
            u64 flip_dummy = 0;
            sec_expect(sys_gpu_ctl((u32)ro_sys, OLIVE_GPU_OP_SET_BRIGHTNESS, 50, 0) == OLIVE_ERR_ACCESS,
                       "RO sysinfo rejects gpu_ctl set_brightness", &fails);
            sec_expect(sys_gpu_ctl((u32)ro_sys, OLIVE_GPU_OP_MAP_FLIP_BUF, (u64)&flip_dummy, 0) == OLIVE_ERR_ACCESS,
                       "RO sysinfo rejects gpu_ctl map_flip_buf", &fails);
            sec_expect(sys_audio_ctl((u32)ro_sys, OLIVE_AUDIO_OP_SET_MUTE, 1, 0) == OLIVE_ERR_ACCESS,
                       "RO sysinfo rejects audio_ctl set_mute", &fails);
            sec_expect(sys_watchdog_pet((u32)ro_sys, 0) == OLIVE_ERR_ACCESS,
                       "RO sysinfo rejects watchdog_pet", &fails);
            {
                OliveTimeInfo ro_ti; a_memset(&ro_ti, 0, sizeof(ro_ti));
                sec_expect(sys_get_time_info(&ro_ti) == OLIVE_OK,
                           "time_ctl GET_INFO allowed for Ring 3", &fails);
                sec_expect(sys_set_timezone((u32)ro_sys, "UTC") == OLIVE_ERR_ACCESS,
                           "RO sysinfo rejects time_ctl SET_TZ", &fails);
                sec_expect(sys_set_wall_time((u32)ro_sys, 1767225600ULL) == OLIVE_ERR_ACCESS,
                           "RO sysinfo rejects time_ctl SET_WALL", &fails);
            }
            {
                OliveStorWriteReq sw; a_memset(&sw, 0, sizeof(sw)); sw.vol_id = 0xFFFFFFFFU;
                OlivePartCreateReq pc; a_memset(&pc, 0, sizeof(pc)); pc.dev_id = 0xFFFFFFFFU;
                OlivePartTargetReq pt; a_memset(&pt, 0, sizeof(pt)); pt.dev_id = 0xFFFFFFFFU; pt.part_idx = 0xFFFFFFFFU;
                OlivePartFormatReq pf; a_memset(&pf, 0, sizeof(pf)); pf.dev_id = 0xFFFFFFFFU; pf.part_idx = 0xFFFFFFFFU;
                OliveInitGptReq ig; a_memset(&ig, 0, sizeof(ig)); ig.dev_id = 0xFFFFFFFFU;
                sec_expect(sys_storage_ctl((u32)ro_sys, OLIVE_STOR_OP_WRITE, (u64)&sw) == OLIVE_ERR_ACCESS,
                           "RO sysinfo rejects storage WRITE", &fails);
                sec_expect(sys_storage_ctl((u32)ro_sys, OLIVE_STOR_OP_PART_CREATE, (u64)&pc) == OLIVE_ERR_ACCESS,
                           "RO sysinfo rejects storage PART_CREATE", &fails);
                sec_expect(sys_storage_ctl((u32)ro_sys, OLIVE_STOR_OP_PART_DELETE, (u64)&pt) == OLIVE_ERR_ACCESS,
                           "RO sysinfo rejects storage PART_DELETE", &fails);
                sec_expect(sys_storage_ctl((u32)ro_sys, OLIVE_STOR_OP_PART_FORMAT, (u64)&pf) == OLIVE_ERR_ACCESS,
                           "RO sysinfo rejects storage PART_FORMAT", &fails);
                sec_expect(sys_storage_ctl((u32)ro_sys, OLIVE_STOR_OP_INIT_GPT, (u64)&ig) == OLIVE_ERR_ACCESS,
                           "RO sysinfo rejects storage INIT_GPT", &fails);
            }
            sys_cap_close((u32)ro_sys);
        }
    }

    /* 5. VMO UAF survival, hint_va clobber, W^X, arbitrary unmap, SMP TLB shootdown */
    {
        i64 uv = sys_vmo_create(4096);
        if (sec_expect(uv > 0, "vmo_create for UAF/VMA tests", &fails)) {
            u64 uva = 0;
            u64 code_page = ((u64)(uintptr_t)&cmd_sectest) & ~0xFFFULL;
            sec_expect(sys_vmo_map((u32)uv, code_page, VMO_PROT_READ | VMO_PROT_WRITE, &uva) < 0,
                       "vmo_map rejects hint_va clobbering .text", &fails);
            sec_expect(sys_vmo_map((u32)uv, 0, VMO_PROT_READ | VMO_PROT_WRITE | VMO_PROT_EXEC, &uva) < 0,
                       "vmo_map rejects W+X mapping", &fails);
            sec_expect(sys_vmo_unmap(code_page, 4096) == OLIVE_ERR_INVAL,
                       "vmo_unmap rejects arbitrary .text page", &fails);

            if (sec_expect(sys_vmo_map((u32)uv, 0, VMO_PROT_READ | VMO_PROT_WRITE, &uva) == OLIVE_OK,
                           "vmo_map for UAF survival test", &fails)) {
                *(volatile u64 *)uva = 0x0117E5AFE1234567ULL;
                sec_expect(sys_cap_close((u32)uv) == OLIVE_OK,
                           "close VMO cap while still mapped", &fails);
                bool alive = (*(volatile u64 *)uva == 0x0117E5AFE1234567ULL);
                *(volatile u64 *)uva = 0x0117E5AFE7654321ULL;
                alive = alive && (*(volatile u64 *)uva == 0x0117E5AFE7654321ULL);
                sec_expect(alive, "mapped VMO survives cap close (VMA refcount)", &fails);
                sec_expect(sys_vmo_unmap(uva, 4096) == OLIVE_OK,
                           "vmo_unmap releases closed VMO cleanly", &fails);
            } else {
                sys_cap_close((u32)uv);
            }
        }

        u32 tcap = 0;
        if (sec_expect(sys_thread_create(sectest_tlb_worker,
                                         (u64)(uintptr_t)(g_sectest_stack + sizeof(g_sectest_stack)),
                                         0, &tcap) == OLIVE_OK,
                       "spawn SMP TLB shootdown worker thread", &fails)) {
            i64 base_v = sys_vmo_create(4096);
            bool dup_ok = (base_v > 0);
            if (base_v > 0) {
                for (int i = 0; i < 64; i++) {
                    i64 d = sys_cap_dup((u32)base_v, RIGHT_READ | RIGHT_MAP);
                    if (d <= 0) { dup_ok = false; break; }
                    if (sys_cap_close((u32)d) != OLIVE_OK) { dup_ok = false; break; }
                }
                sys_cap_close((u32)base_v);
            }
            i64 wexit = sys_thread_join(tcap);
            sys_cap_close(tcap);
            sec_expect(dup_ok && wexit == 0,
                       "SMP TLB shootdown + concurrent cap stress", &fails);
        }
    }

    if (fails == 0) {
        fails += cmd_ecsectest();
    }
    if (fails == 0) {
        term_println_c("[SECTEST] PASS: All Ring 3 kernel boundary, capability, and ELF W^X checks passed", 1);
    } else {
        char msg[80]; usize p = 0;
        a_append(msg, &p, sizeof(msg), "[SECTEST] FAIL: ");
        p += a_fmt_u64(msg + p, sizeof(msg) - p, fails);
        a_append(msg, &p, sizeof(msg), " check(s) failed");
        term_println_c(msg, 5);
    }
}

static bool term_find_pci_mmio_bar(u64 *out_bar) {
    static char s_pci[4096];
    a_memset(s_pci, 0, sizeof(s_pci));
    i64 pn = sys_diag_text(APP_CAP_SYSINFO, OLIVE_DIAG_PCI, s_pci, sizeof(s_pci) - 1);
    for (i64 i = 0; i + 7 < pn; i++) {
        if (s_pci[i] == 'b' && s_pci[i + 1] == 'a' && s_pci[i + 2] == 'r' &&
            s_pci[i + 3] == '0' && s_pci[i + 4] == '=' && s_pci[i + 5] == '0' &&
            s_pci[i + 6] == 'x') {
            u64 v = 0;
            i64 p = i + 7;
            while (p < pn) {
                char ch = s_pci[p];
                u64 d;
                if (ch >= '0' && ch <= '9') d = (u64)(ch - '0');
                else if (ch >= 'a' && ch <= 'f') d = (u64)(ch - 'a' + 10);
                else if (ch >= 'A' && ch <= 'F') d = (u64)(ch - 'A' + 10);
                else break;
                v = (v << 4) | d;
                p++;
            }
            if (v >= 0x100000ULL) { *out_bar = v; return true; }
        }
    }
    return false;
}

static u32 cmd_ecsectest(void) {
    u32 fails = 0;
    if (!g_shm->has_sysinfo) {
        term_println_c("[ECSECTEST] FAIL: no sysinfo cap", 5);
        return 1;
    }
    OliveCapStat st;
    a_memset(&st, 0, sizeof(st));
    sec_expect(sys_cap_stat(APP_CAP_SYSINFO, &st) == OLIVE_OK && (st.rights & RIGHT_EC_CONFIG) == 0,
               "shell lacks RIGHT_EC_CONFIG", &fails);
    u64 pci_bar = 0;
    sec_expect(term_find_pci_mmio_bar(&pci_bar), "found real PCI MMIO BAR0", &fails);
    static OliveAcpiInfo s_ai;
    a_memset(&s_ai, 0, sizeof(s_ai));
    sec_expect(sys_acpi_info(APP_CAP_SYSINFO, &s_ai) == OLIVE_OK && s_ai.valid, "acpi_info ok", &fails);
    u64 mcfg_base = 0;
    bool has_mcfg = uacpi_find_mcfg_base(APP_CAP_SYSINFO, &s_ai, &mcfg_base);

    /* Try another port */
    OliveAcpiEcIndexReq rd_port = { 1, 0, 1, 0xE0, 4, 0x0260ULL };
    u32 val = 0;
    i64 rc = sys_acpi_ctl(APP_CAP_SYSINFO, OLIVE_ACPI_OP_EC_INDEX_READ, (u64)(uintptr_t)&rd_port, (u64)(uintptr_t)&val);
    sec_expect(rc == OLIVE_ERR_ACCESS || rc == OLIVE_ERR_NOTFOUND,
               "shell refused EC_INDEX_READ on another port (0x0260)", &fails);
    OliveAcpiEcIndexRegReq reg_port = { 1, 0, 1, 0, 0, 0x0260ULL };
    sec_expect(sys_acpi_ctl(APP_CAP_SYSINFO, OLIVE_ACPI_OP_EC_INDEX_REG, (u64)(uintptr_t)&reg_port, 0) == OLIVE_ERR_ACCESS,
               "shell refused EC_INDEX_REG on another port (0x0260)", &fails);

    /* Try real PCI device BAR */
    if (pci_bar != 0) {
        OliveAcpiEcIndexReq rd_bar = { 0, 0, 1, 0xE0, 4, pci_bar };
        rc = sys_acpi_ctl(APP_CAP_SYSINFO, OLIVE_ACPI_OP_EC_INDEX_READ, (u64)(uintptr_t)&rd_bar, (u64)(uintptr_t)&val);
        sec_expect(rc == OLIVE_ERR_ACCESS || rc == OLIVE_ERR_NOTFOUND,
                   "shell refused EC_INDEX_READ on PCI device BAR", &fails);
        OliveAcpiEcIndexRegReq reg_bar = { 0, 0, 1, 0, 0, pci_bar };
        sec_expect(sys_acpi_ctl(APP_CAP_SYSINFO, OLIVE_ACPI_OP_EC_INDEX_REG, (u64)(uintptr_t)&reg_bar, 0) == OLIVE_ERR_ACCESS,
                   "shell refused EC_INDEX_REG on PCI device BAR", &fails);
        OliveAcpiEcMapReq map_bar = { pci_bar, 256U, 0U };
        sec_expect(sys_acpi_ctl(APP_CAP_SYSINFO, OLIVE_ACPI_OP_EC_MEM_MAP, (u64)(uintptr_t)&map_bar, 0) == OLIVE_ERR_ACCESS,
                   "shell refused EC_MEM_MAP on PCI device BAR", &fails);
    }

    /* Try PCIe MCFG configuration window */
    if (has_mcfg) {
        OliveAcpiEcMapReq map_mcfg = { mcfg_base, 256U, 0U };
        sec_expect(sys_acpi_ctl(APP_CAP_SYSINFO, OLIVE_ACPI_OP_EC_MEM_MAP, (u64)(uintptr_t)&map_mcfg, 0) == OLIVE_ERR_ACCESS,
                   "shell refused EC_MEM_MAP on PCIe MCFG", &fails);
    }

    /* Try second registration & lock */
    OliveAcpiEcIndexRegReq reg_dup = { 1, 0, 1, 0, 0, 0x0250ULL };
    sec_expect(sys_acpi_ctl(APP_CAP_SYSINFO, OLIVE_ACPI_OP_EC_INDEX_REG, (u64)(uintptr_t)&reg_dup, 0) == OLIVE_ERR_ACCESS,
               "shell refused second EC_INDEX_REG", &fails);
    OliveAcpiEcMapReq map_dup = { 0xFE000000ULL, 256U, 0U };
    sec_expect(sys_acpi_ctl(APP_CAP_SYSINFO, OLIVE_ACPI_OP_EC_MEM_MAP, (u64)(uintptr_t)&map_dup, 0) == OLIVE_ERR_ACCESS,
               "shell refused second EC_MEM_MAP", &fails);
    sec_expect(sys_acpi_ctl(APP_CAP_SYSINFO, OLIVE_ACPI_OP_EC_LOCK, 0, 0) == OLIVE_ERR_ACCESS,
               "shell refused EC_LOCK", &fails);

    if (fails == 0) {
        term_println_c("[ECSECTEST] PASS: shell refused another port, PCI device BAR, PCIe MCFG, and second registration", 1);
    } else {
        term_println_c("[ECSECTEST] FAIL: one or more EC boundary checks failed", 5);
    }
    return fails;
}

static void cmd_faultstorm(void) {
    if (!g_shm->has_sysinfo) { term_println_c("  (no sysinfo cap)", 4); return; }
    u64 apps_sz = 0;
    if (sys_boot_mod_info(APP_CAP_SYSINFO, OLIVE_MOD_APPS, &apps_sz) != OLIVE_OK || apps_sz == 0) {
        term_println_c("[FAULTSTORM] FAIL: OLIVE_MOD_APPS unavailable", 5);
        return;
    }
    i64 vmo = sys_vmo_create((usize)apps_sz);
    if (vmo <= 0) { term_println_c("[FAULTSTORM] FAIL: vmo_create", 5); return; }
    u64 va = 0;
    if (sys_vmo_map((u32)vmo, 0, VMO_PROT_READ | VMO_PROT_WRITE, &va) != OLIVE_OK) {
        sys_cap_close((u32)vmo);
        term_println_c("[FAULTSTORM] FAIL: vmo_map", 5);
        return;
    }
    if (sys_boot_mod_read(APP_CAP_SYSINFO, OLIVE_MOD_APPS, (void *)va, (usize)apps_sz) != (i64)apps_sz) {
        sys_vmo_unmap(va, (usize)apps_sz);
        sys_cap_close((u32)vmo);
        term_println_c("[FAULTSTORM] FAIL: boot_mod_read", 5);
        return;
    }

    OliveSysInfo si_before; a_memset(&si_before, 0, sizeof(si_before));
    sys_sysinfo(APP_CAP_SYSINFO, &si_before);

    const u64 args[4] = {
        APP_ARG_SELFTEST_PF, APP_ARG_SELFTEST_DE, APP_ARG_SELFTEST_UD, APP_ARG_SELFTEST_KPROBE
    };
    const u32 want_vec[4] = { 14U, 0U, 6U, 14U };
    const char *labels[4] = { "#PF-null", "#DE-div0", "#UD-ill", "#PF-kprobe" };

    u32 survived = 0, fails = 0;
    for (int r = 0; r < 3; r++) {
        for (int k = 0; k < 4; k++) {
            u32 cp = 0, ct = 0;
            u64 entry = 0;
            if (sys_proc_create("storm-child", &cp) <= 1 || cp == 0) { fails++; continue; }
            if (sys_proc_load_elf(cp, (const void *)va, (usize)apps_sz, &entry) != OLIVE_OK) {
                sys_cap_close(cp); fails++; continue;
            }
            if (sys_proc_start(cp, entry, args[k], &ct) != OLIVE_OK) {
                sys_cap_close(cp); fails++; continue;
            }
            i64 code = sys_thread_join(ct);
            OliveProcStatus pst; a_memset(&pst, 0, sizeof(pst));
            i64 src = sys_proc_status(cp, &pst);
            sys_cap_close(ct);
            sys_cap_close(cp);

            bool ok = (src == OLIVE_OK && pst.crashed == 1 && pst.fault_vec == want_vec[k] && code < 0);
            if (ok) survived++;
            else fails++;

            char line[96]; usize p = 0;
            a_append(line, &p, sizeof(line), ok ? "  [OK]   " : "  [FAIL] ");
            a_append(line, &p, sizeof(line), "r"); p += a_fmt_u64(line + p, sizeof(line) - p, (u64)(r + 1));
            a_append(line, &p, sizeof(line), " "); a_append(line, &p, sizeof(line), labels[k]);
            a_append(line, &p, sizeof(line), " vec="); p += a_fmt_u64(line + p, sizeof(line) - p, pst.fault_vec);
            a_append(line, &p, sizeof(line), " exit="); p += a_fmt_i64(line + p, sizeof(line) - p, code);
            term_println_c(line, ok ? 1 : 5);
        }
    }

    sys_vmo_unmap(va, (usize)apps_sz);
    sys_cap_close((u32)vmo);

    OliveSysInfo si_after; a_memset(&si_after, 0, sizeof(si_after));
    sys_sysinfo(APP_CAP_SYSINFO, &si_after);

    char memline[96]; usize mp = 0;
    a_append(memline, &mp, sizeof(memline), "  PMM free: ");
    mp += a_fmt_u64(memline + mp, sizeof(memline) - mp, si_before.free_mem_bytes / (1024 * 1024));
    a_append(memline, &mp, sizeof(memline), " -> ");
    mp += a_fmt_u64(memline + mp, sizeof(memline) - mp, si_after.free_mem_bytes / (1024 * 1024));
    a_append(memline, &mp, sizeof(memline), " MiB");
    term_println_c(memline, 3);

    if (fails == 0 && survived == 12) {
        term_println_c("[FAULTSTORM] PASS: 12 isolated Ring 3 hardware faults survived", 1);
    } else {
        term_println_c("[FAULTSTORM] FAIL: fault isolation storm mismatch", 5);
    }
}

static const char *const k_app_names[APP_COUNT] = {
    "terminal", "monitor", "files", "notes", "calc", "browser", "appearance",
    "clock", "paint", "calendar", "converter", "2048", "mines", "snake",
    "crashlab", "bench3d", "wifi", "installer"
};

static int find_app_id(const char *s) {
    for (int i = 0; i < APP_COUNT; i++) if (u_strcmp(s, k_app_names[i]) == 0) return i;
    return -1;
}

static const char *const k_term_native_cmds[] = {
    "help", "apps", "sysinfo", "mem", "cpus", "lspci", "gpu", "gpubench", "bench3d",
    "wifi", "brightness", "volume", "beep", "acpi", "diskls", "diskcat", "write",
    "audio", "chime", "lsblk", "sync", "partls", "lsusb", "usb", "input", "ps",
    "caps", "klog", "ramprobe", "bootlog", "savelog", "stortest", "storguardtest",
    "ipcbench", "fputest", "sectest", "ecsectest", "faultstorm", "net", "ping",
    "nslookup", "curl", "open", "kill", "crash", "theme", "wallpaper", "bootsplash",
    "fps", "tmux", "ssh", "ssh-keygen", "suspend", "pm", NULL
};

static void tc_add_list(const char *const *list, const char *prefix,
                        void (*add_item)(void *add_ctx, const char *text, bool is_dir, bool add_space),
                        void *add_ctx) {
    usize plen = u_strlen(prefix);
    for (int i = 0; list[i]; i++) {
        if (plen == 0 || u_strncmp(list[i], prefix, plen) == 0) {
            add_item(add_ctx, list[i], false, true);
        }
    }
}

static bool term_native_complete(void *ctx, const char *cmd, int arg_idx,
                                 const char *prev_arg, const char *prefix,
                                 void (*add_item)(void *add_ctx, const char *text, bool is_dir, bool add_space),
                                 void *add_ctx) {
    (void)ctx;
    if (u_strcmp(cmd, "open") == 0 || u_strcmp(cmd, "kill") == 0) {
        if (arg_idx == 1) {
            usize plen = u_strlen(prefix);
            for (int i = 0; i < APP_COUNT; i++) {
                if (plen == 0 || u_strncmp(k_app_names[i], prefix, plen) == 0) {
                    add_item(add_ctx, k_app_names[i], false, true);
                }
            }
            return true;
        }
        return false;
    }
    if (u_strcmp(cmd, "acpi") == 0) {
        if (arg_idx == 1) {
            static const char *const k_acpi[] = {
                "info", "tables", "devices", "thermal", "battery", "batdebug",
                "lid", "liddebug", "suspend", "ec", "dump", "poweroff", "reboot", NULL
            };
            tc_add_list(k_acpi, prefix, add_item, add_ctx);
            return true;
        }
        if (arg_idx == 2 && u_strcmp(prev_arg, "dump") == 0) {
            static const char *const k_tbls[] = {
                "FACP", "DSDT", "APIC", "MCFG", "HPET", "SSDT", "FACS", "XSDT", "RSDT", NULL
            };
            tc_add_list(k_tbls, prefix, add_item, add_ctx);
            return true;
        }
        return false;
    }
    if (u_strcmp(cmd, "pm") == 0) {
        if (arg_idx == 1) {
            static const char *const k_pm[] = { "status", "suspend", "lid", "blank", NULL };
            tc_add_list(k_pm, prefix, add_item, add_ctx);
            return true;
        }
        if (arg_idx == 2 && u_strcmp(prev_arg, "lid") == 0) {
            static const char *const k_lid[] = { "suspend", "blank", "ignore", "poweroff", "sim", NULL };
            tc_add_list(k_lid, prefix, add_item, add_ctx);
            return true;
        }
        if (arg_idx == 2 && u_strcmp(prev_arg, "blank") == 0) {
            static const char *const k_bl[] = { "on", "off", NULL };
            tc_add_list(k_bl, prefix, add_item, add_ctx);
            return true;
        }
        if (arg_idx == 3 && u_strcmp(prev_arg, "sim") == 0) {
            static const char *const k_sim[] = { "open", "closed", "real", NULL };
            tc_add_list(k_sim, prefix, add_item, add_ctx);
            return true;
        }
        return false;
    }
    if (u_strcmp(cmd, "wifi") == 0 && arg_idx == 1) {
        static const char *const k_wifi[] = { "scan", "connect", "disconnect", "status", NULL };
        tc_add_list(k_wifi, prefix, add_item, add_ctx);
        return true;
    }
    if (u_strcmp(cmd, "crash") == 0 && arg_idx == 1) {
        static const char *const k_crash[] = { "pf", "div0", "ud", NULL };
        tc_add_list(k_crash, prefix, add_item, add_ctx);
        return true;
    }
    if (u_strcmp(cmd, "help") == 0 && arg_idx == 1) {
        static const char *const k_help[] = { "posix", NULL };
        tc_add_list(k_help, prefix, add_item, add_ctx);
        return true;
    }
    if (u_strcmp(cmd, "theme") == 0 && arg_idx == 1) {
        static const char *const k_th[] = { "0", "1", "2", "3", NULL };
        tc_add_list(k_th, prefix, add_item, add_ctx);
        return true;
    }
    if (u_strcmp(cmd, "wallpaper") == 0 && arg_idx == 1) {
        static const char *const k_wp[] = { "0", "1", "2", "3", "4", "5", "6", "7", "8", NULL };
        tc_add_list(k_wp, prefix, add_item, add_ctx);
        return true;
    }
    if (u_strcmp(cmd, "stortest") == 0 && arg_idx == 2) {
        static const char *const k_st[] = { "repair", "upgrade", "flush", "killio", "filldisk", "filldisk2", NULL };
        tc_add_list(k_st, prefix, add_item, add_ctx);
        return true;
    }
    if (u_strcmp(cmd, "storguardtest") == 0 && arg_idx == 2) {
        static const char *const k_sg[] = { "corrupt", NULL };
        tc_add_list(k_sg, prefix, add_item, add_ctx);
        return true;
    }
    if (u_strcmp(cmd, "tmux") == 0 && arg_idx == 1) {
        static const char *const k_tmux[] = {
            "new", "split-window", "new-window", "select-window", "select-pane",
            "resize-pane", "zoom", "kill-pane", "kill-window", "rename-window",
            "list-sessions", "list-windows", "list-panes", "next-window",
            "previous-window", "set-buffer", "show-buffer", "paste-buffer",
            "send-keys", NULL
        };
        tc_add_list(k_tmux, prefix, add_item, add_ctx);
        return true;
    }
    return false;
}

static bool is_man_heading(const char *s, usize len) {
    return (len == 4 && psh_strncmp(s, "NAME", 4) == 0) ||
           (len == 8 && psh_strncmp(s, "SYNOPSIS", 8) == 0) ||
           (len == 11 && psh_strncmp(s, "DESCRIPTION", 11) == 0) ||
           (len == 7 && psh_strncmp(s, "OPTIONS", 7) == 0) ||
           (len == 8 && psh_strncmp(s, "EXAMPLES", 8) == 0) ||
           (len == 8 && psh_strncmp(s, "SEE ALSO", 8) == 0);
}

static void term_sh_write(void *ctx, const char *data, usize len, bool is_err) {
    (void)ctx;
    if (!data || len == 0) return;
    char cur[TERM_MAX_COLS];
    usize p = 0;
    for (usize i = 0; i < len; i++) {
        if (data[i] == '\n' || p + 1 >= TERM_MAX_COLS) {
            cur[p] = 0;
            u8 col = is_err ? 5 : (is_man_heading(cur, p) ? 1 : 0);
            push_line(cur, col);
            p = 0;
            if (data[i] != '\n') cur[p++] = data[i];
        } else if (data[i] != '\r') {
            cur[p++] = data[i];
        }
    }
    if (p > 0) {
        cur[p] = 0;
        u8 col = is_err ? 5 : (is_man_heading(cur, p) ? 1 : 0);
        push_line(cur, col);
    }
    if (g_mirror_serial) {
        serial_write_chunked(data, len);
        if (data[len - 1] != '\n') sys_debug_write(APP_CAP_CONSOLE, "\n", 1);
    }
    g_scroll = 0;
}

static void term_sh_clear(void *ctx) { (void)ctx; g_line_count = 0; g_scroll = 0; }
static i32  term_sh_fs_list(void *ctx, RamfsEntry *out, i32 max_e) { (void)ctx; return g_shm->has_ramfs ? rpc_fs_list_ex(out, max_e) : 0; }
static i64  term_sh_fs_read(void *ctx, const char *name, char *out, usize cap) { (void)ctx; return g_shm->has_ramfs ? rpc_fs_read(name, out, cap) : -1; }
static i64  term_sh_fs_write(void *ctx, const char *name, const char *d, usize l) { (void)ctx; return g_shm->has_ramfs ? rpc_fs_write(name, d, l) : -1; }
static i64  term_sh_fs_rm(void *ctx, const char *name) { (void)ctx; return g_shm->has_ramfs ? rpc_fs_remove(name) : -1; }
static i64  term_sh_fs_mkdir(void *ctx, const char *name) { (void)ctx; return g_shm->has_ramfs ? rpc_fs_mkdir(name) : -1; }
static i64  term_sh_fs_chmod(void *ctx, const char *name, u16 mode) { (void)ctx; return g_shm->has_ramfs ? rpc_fs_chmod(name, mode) : -1; }

static i32 term_sh_stor_info(void *ctx, OliveStorageInfo *out) {
    (void)ctx;
    if (!g_shm->has_sysinfo) return -1;
    return sys_storage_info(APP_CAP_SYSINFO, out) == OLIVE_OK ? (i32)out->vol_count : -1;
}

static i32 term_sh_stor_list(void *ctx, u32 vol, const char *path, OliveDirEntry *out, i32 max_e) {
    (void)ctx;
    if (!g_shm->has_sysinfo) return -1;
    OliveStorListReq req; a_memset(&req, 0, sizeof(req));
    req.vol_id = vol; req.max_entries = (u32)max_e; req.entries_ptr = (u64)out;
    a_strcpy(req.path, path, sizeof(req.path));
    return (i32)sys_storage_ctl(APP_CAP_SYSINFO, OLIVE_STOR_OP_LIST, (u64)&req);
}

static i64 term_sh_stor_read(void *ctx, u32 vol, const char *path, u64 off, void *buf, usize max_l) {
    (void)ctx;
    if (!g_shm->has_sysinfo) return -1;
    OliveStorReadReq req; a_memset(&req, 0, sizeof(req));
    req.vol_id = vol; req.offset = off; req.max_len = (u32)max_l; req.buf_ptr = (u64)buf;
    a_strcpy(req.path, path, sizeof(req.path));
    return sys_storage_ctl(APP_CAP_SYSINFO, OLIVE_STOR_OP_READ, (u64)&req);
}

static i64 term_sh_stor_write(void *ctx, u32 vol, const char *path, u64 off, const void *buf, usize len, u32 flags) {
    (void)ctx;
    return rpc_stor_write(vol, path, (u32)off, buf, (u32)len, flags);
}
static i64 term_sh_stor_mkdir(void *ctx, u32 vol, const char *path) {
    (void)ctx;
    return rpc_stor_mkdir(vol, path);
}
static i64 term_sh_stor_unlink(void *ctx, u32 vol, const char *path) {
    (void)ctx;
    return rpc_stor_unlink(vol, path);
}
static i64 term_sh_stor_rename(void *ctx, u32 vol, const char *op, const char *np) {
    (void)ctx;
    return rpc_stor_rename(vol, op, np);
}
static i64 term_sh_stor_sync(void *ctx, u32 vol, u32 dev) {
    (void)ctx;
    return rpc_stor_sync(vol, dev);
}

static bool term_sh_sysinfo(void *ctx, OliveSysInfo *out) {
    (void)ctx;
    return g_shm->has_sysinfo && sys_sysinfo(APP_CAP_SYSINFO, out) == OLIVE_OK;
}

static i64 term_sh_diag(void *ctx, u32 kind, char *buf, usize cap) {
    (void)ctx;
    return g_shm->has_sysinfo ? sys_diag_text(APP_CAP_SYSINFO, kind, buf, cap) : -1;
}

static u64  term_sh_time(void *ctx) { (void)ctx; return sys_get_time_ns(); }
static bool term_sh_time_info(void *ctx, OliveTimeInfo *out) { (void)ctx; return sys_get_time_info(out) == OLIVE_OK; }
static i64  term_sh_set_tz(void *ctx, const char *tz) { (void)ctx; return rpc_time_set_tz(tz); }
static i64  term_sh_set_wall(void *ctx, u64 sec) { (void)ctx; return rpc_time_set_wall(sec); }
static void term_sh_sleep(void *ctx, u64 ms) { (void)ctx; sys_sleep_ms(ms); }
static u32  term_sh_pid(void *ctx) { (void)ctx; return g_shm ? g_shm->app_pid : 0; }
static u32 g_child_proc = 0;
static u32 g_child_thr = 0;
static u32 g_child_chan = 0;

static void term_reap_active_child(void) {
    if (g_child_proc) {
        sys_proc_kill(g_child_proc, -15);
    }
    if (g_child_thr) {
        sys_thread_join(g_child_thr);
        sys_cap_close(g_child_thr);
        g_child_thr = 0;
    }
    if (g_child_proc) {
        sys_cap_close(g_child_proc);
        g_child_proc = 0;
    }
    if (g_child_chan) {
        sys_cap_close(g_child_chan);
        g_child_chan = 0;
    }
}

static void term_on_close(void) {
    term_reap_active_child();
    if (g_mux) {
        for (i32 i = 0; i < TMUX_PANE_POOL; i++) {
            if (g_mux->panes[i].used && g_mux->panes[i].ssh_sid >= 0) {
                (void)rpc_ssh_close((u32)g_mux->panes[i].ssh_sid);
                g_mux->panes[i].ssh_sid = -1;
            }
        }
    }
    if (g_mux_va) { sys_vmo_unmap(g_mux_va, TMUX_VMO_SIZE); g_mux_va = 0; g_mux = NULL; }
    if (g_mux_vmo) { sys_cap_close(g_mux_vmo); g_mux_vmo = 0; }
    if (g_ssh_va) { sys_vmo_unmap(g_ssh_va, OLIVE_SSH_VMO_SIZE); g_ssh_va = 0; }
    if (g_ssh_vmo) { sys_cap_close(g_ssh_vmo); g_ssh_vmo = 0; }
}

static i32 term_exec_elf(void *ctx, const char *name, const u8 *elf, usize elf_len,
                         PshBuf *out, PshBuf *err) {
    (void)ctx;
    u32 parent_ch = 0, child_ch = 0;
    if (sys_chan_create(&parent_ch, &child_ch) != OLIVE_OK) {
        psh_buf_puts(err, "exec: chan_create failed\n");
        return 1;
    }
    u32 proc_cap = 0;
    char pname[32]; a_memset(pname, 0, sizeof(pname));
    psh_copy_lim(pname, name ? name : "a.out", sizeof(pname));
    i64 pid = sys_proc_create(pname, &proc_cap);
    if (pid <= 1 || proc_cap == 0) {
        sys_cap_close(parent_ch); sys_cap_close(child_ch);
        psh_buf_puts(err, "exec: proc_create failed\n");
        return 1;
    }
    u64 entry = 0;
    if (sys_proc_load_elf(proc_cap, elf, elf_len, &entry) != OLIVE_OK) {
        sys_cap_close(proc_cap); sys_cap_close(parent_ch); sys_cap_close(child_ch);
        psh_buf_puts(err, "exec: ELF load failed (W^X or invalid binary)\n");
        return 1;
    }
    if (sys_proc_grant_cap(proc_cap, child_ch, 1, RIGHT_SEND) != OLIVE_OK) {
        sys_cap_close(proc_cap); sys_cap_close(parent_ch); sys_cap_close(child_ch);
        psh_buf_puts(err, "exec: grant_cap failed\n");
        return 1;
    }
    sys_cap_close(child_ch);

    u32 thr_cap = 0;
    if (sys_proc_start(proc_cap, entry, 0, &thr_cap) != OLIVE_OK) {
        sys_cap_close(proc_cap); sys_cap_close(parent_ch);
        psh_buf_puts(err, "exec: proc_start failed\n");
        return 1;
    }

    g_child_proc = proc_cap;
    g_child_thr = thr_cap;
    g_child_chan = parent_ch;

    u64 t0 = sys_get_time_ns();
    for (;;) {
        bool ctrl_c = false;
        if (app_poll_wm_while_busy(&ctrl_c)) {
            term_reap_active_child();
            app_clean_exit(0);
        }
        if (ctrl_c) {
            sys_proc_kill(proc_cap, -2);
            psh_buf_puts(err, "^C\n");
            break;
        }
        OliveMsg m;
        i64 rc = sys_chan_try_recv(parent_ch, &m);
        if (rc == OLIVE_OK) {
            if (m.tag == 1 && m.data_len > 0) {
                usize dl = m.data_len <= OLIVE_MSG_MAX_DATA ? m.data_len : OLIVE_MSG_MAX_DATA;
                psh_buf_putn(out, (const char *)m.data, dl);
            }
            for (u32 ci = 0; ci < m.cap_count && ci < OLIVE_MSG_MAX_CAPS; ci++) {
                if (m.caps[ci]) sys_cap_close(m.caps[ci]);
            }
            continue;
        }
        if (rc == OLIVE_ERR_CLOSED) break;
        if (sys_get_time_ns() - t0 > 5000000000ULL) {
            sys_proc_kill(proc_cap, -15);
            psh_buf_puts(err, "[TIMEOUT] process killed after 5s\n");
            break;
        }
        sys_sleep_ms(2);
    }

    OliveProcStatus pst; a_memset(&pst, 0, sizeof(pst));
    bool still_alive = false;
    for (u32 ms = 0; ms < 200; ms += 4) {
        if (sys_proc_status(proc_cap, &pst) == OLIVE_OK && !pst.alive) {
            still_alive = false;
            break;
        }
        still_alive = true;
        sys_sleep_ms(4);
    }
    if (still_alive) {
        sys_proc_kill(proc_cap, -15);
    }

    i64 exit_code = sys_thread_join(thr_cap);
    a_memset(&pst, 0, sizeof(pst));
    i64 src = sys_proc_status(proc_cap, &pst);
    sys_cap_close(thr_cap);
    sys_cap_close(proc_cap);
    sys_cap_close(parent_ch);
    g_child_proc = 0;
    g_child_thr = 0;
    g_child_chan = 0;

    if (src == OLIVE_OK && pst.crashed) {
        psh_buf_puts(err, "[FAULT] "); psh_buf_puts(err, pname);
        psh_buf_puts(err, " crashed (vec="); psh_buf_put_u64(err, pst.fault_vec);
        psh_buf_puts(err, ")\n");
        return (i32)(128 + pst.fault_vec);
    }
    return (i32)exit_code;
}

static i32 term_launch_vi(void *ctx, const char *path, bool readonly) {
    (void)ctx;
    vi_init(&g_vi, &g_sh, readonly);
    (void)vi_open(&g_vi, path ? path : "");
    g_vi_active = true;
    app_request_redraw();
    return 0;
}

static void term_sh_power(void *ctx, u32 act) {
    (void)ctx;
    if (act == PSH_PWR_REBOOT) app_send_action(ACT_REBOOT, 0, NULL);
    else if (act == PSH_PWR_POWEROFF) app_send_action(ACT_POWEROFF, 0, NULL);
}

static i32 term_native_hook(void *ctx, const char *raw_cmd, int argc, char **argv,
                            const PshBuf *in, PshBuf *out, PshBuf *err) {
    (void)ctx; (void)in;
    if (argc <= 0 || !argv[0]) return -1;
    const char *c = argv[0];
    const char *cmd = skip_ws(raw_cmd);
    bool handled = true;
    PshBuf *prev_out = g_hook_out;
    PshBuf *prev_err = g_hook_err;
    g_hook_out = out;
    g_hook_err = err;

    if (u_strcmp(c, "help") == 0) {
        if (argc >= 2 && u_strcmp(argv[1], "posix") == 0) {
            term_println_c("POSIX Builtins:  : true false echo printf cd pwd export unset env set shift alias unalias read", 3);
            term_println_c("                 test [ expr eval . source sh type which command history clear sleep time exit", 3);
            term_println_c("Editor & Docs:   vi view ex  man [sec] <topic>  apropos <kw>  whatis <topic>", 1);
            term_println_c("Compiler:        cc/occ <file.c> [-o <out>] | -run <file.c> | -S <file.c>", 1);
            term_println_c("Files & Dirs:    ls mkdir rmdir touch cp mv rm cat stat chmod basename dirname realpath", 0);
            term_println_c("                 find tree du df cmp diff cksum   (unified / RAMFS + /mnt/volN RO FAT32)", 0);
            term_println_c("Text & Streams:  head tail wc grep egrep fgrep sed cut tr sort uniq tee nl rev tac fold", 0);
            term_println_c("                 hexdump od xxd strings seq yes xargs awk base64", 0);
            term_println_c("System & Shell:  uname hostname whoami id nproc free uptime date timedatectl dmesg reboot", 0);
            term_println_c("Syntax:          |  >  >>  <  <<<  2>  2>&1  ;  &&  ||  '...'  \"...\"  $VAR  ${VAR:-d}", 1);
            term_println_c("                 $((expr))  $(cmd)  `cmd`  * ? [...]  if/elif/else/fi  for/while/until  case", 1);
        } else {
            term_println_c("Core:     help [posix]  man <topic>  vi [file]  cc <file.c>  uname  ps  caps", 0);
            term_println_c("POSIX:    sh  ls  cd  pwd  mkdir  cp  mv  rm  cat  grep  sed  awk  sort  wc  find  base64", 1);
            term_println_c("Hardware: lspci  lsusb  gpu  gpubench  bench3d  brightness  audio  volume  beep  chime  acpi", 0);
            term_println_c("Storage:  lsblk  diskls [vol] [path]  diskcat <vol> <path>  (/mnt/vol0 in POSIX)", 0);
            term_println_c("Diag:     input  klog  bootlog  savelog  ipcbench  fputest  sectest  ecsectest  faultstorm", 0);
            term_println_c("Apps:     open <name>  kill <name>  crash [pf|div0|ud]", 0);
            term_println_c("Desktop:  theme <0-3>  wallpaper <0-8>  bootsplash  fps  clear", 0);
            term_println_c("Network:  net  wifi [scan|connect|disconnect]  ping  nslookup  curl", 0);
            term_println_c("Power:    reboot  shutdown  poweroff", 0);
            term_println_c("Tips:     Tab autocomplete  Up/Down history  Left/Right cursor  Ctrl+L clear", 2);
        }
    } else if (u_strcmp(c, "apps") == 0) {
        term_println_c("16 Isolated Ring 3 Apps:", 1);
        term_println_c("  terminal monitor files notes calc browser appearance", 0);
        term_println_c("  clock paint calendar converter 2048 mines snake crashlab bench3d", 0);
    } else if (u_strcmp(c, "sysinfo") == 0) {
        OliveSysInfo si; a_memset(&si, 0, sizeof(si));
        sys_sysinfo(APP_CAP_SYSINFO, &si);
        char b[120]; usize p = 0;
        a_append(b, &p, sizeof(b), "  CPU: "); a_append(b, &p, sizeof(b), si.cpu_brand[0] ? si.cpu_brand : si.cpu_vendor);
        term_println_c(b, 0);
        p = 0; b[0] = 0;
        a_append(b, &p, sizeof(b), "  Cores: "); p += a_fmt_u64(b + p, sizeof(b) - p, si.cpu_count);
        a_append(b, &p, sizeof(b), "  RAM: "); p += a_fmt_u64(b + p, sizeof(b) - p, si.total_mem_bytes / (1024 * 1024));
        a_append(b, &p, sizeof(b), " MiB");
        term_println_c(b, 0);
    } else if (u_strcmp(c, "mem") == 0) {
        OliveSysInfo si; a_memset(&si, 0, sizeof(si)); sys_sysinfo(APP_CAP_SYSINFO, &si);
        u64 tot = si.total_mem_bytes / (1024 * 1024), fre = si.free_mem_bytes / (1024 * 1024);
        char b[80]; usize p = 0;
        a_append(b, &p, sizeof(b), "  used "); p += a_fmt_u64(b + p, sizeof(b) - p, tot - fre);
        a_append(b, &p, sizeof(b), " / free "); p += a_fmt_u64(b + p, sizeof(b) - p, fre);
        a_append(b, &p, sizeof(b), " / total "); p += a_fmt_u64(b + p, sizeof(b) - p, tot);
        a_append(b, &p, sizeof(b), " MiB");
        term_println_c(b, 0);
    } else if (u_strcmp(c, "cpus") == 0) print_diag(OLIVE_DIAG_CPUS, "CPU Cores:");
    else if (u_strcmp(c, "lspci") == 0) print_diag(OLIVE_DIAG_PCI, "PCIe Devices:");
    else if (u_strcmp(c, "gpu") == 0) print_diag(OLIVE_DIAG_GPU, "Graphics & Display Engine:");
    else if (u_strcmp(c, "gpubench") == 0) cmd_gpubench();
    else if (u_strcmp(c, "bench3d") == 0) app_open_app(APP_BENCH3D, NULL);
    else if (u_strcmp(c, "wifi") == 0) cmd_wifi(argc, argv);
    else if (u_strcmp(c, "brightness") == 0 || u_strcmp(c, "volume") == 0 ||
             u_strcmp(c, "beep") == 0 || u_strcmp(c, "acpi") == 0 ||
             u_strcmp(c, "diskls") == 0 || u_strcmp(c, "diskcat") == 0 ||
             u_strcmp(c, "write") == 0) {
        (void)cmd;
        char args_buf[256]; usize ap = 0; args_buf[0] = 0;
        for (int ai = 1; ai < argc; ai++) {
            if (ai > 1) a_append(args_buf, &ap, sizeof(args_buf), " ");
            a_append(args_buf, &ap, sizeof(args_buf), argv[ai]);
        }
        if (u_strcmp(c, "brightness") == 0) cmd_brightness(args_buf);
        else if (u_strcmp(c, "volume") == 0) cmd_volume(args_buf);
        else if (u_strcmp(c, "beep") == 0) cmd_beep(args_buf);
        else if (u_strcmp(c, "acpi") == 0) cmd_acpi(args_buf);
        else if (u_strcmp(c, "diskls") == 0) cmd_diskls(args_buf);
        else if (u_strcmp(c, "diskcat") == 0) cmd_diskcat(args_buf);
        else cmd_write(args_buf);
    }
    else if (u_strcmp(c, "audio") == 0) print_diag(OLIVE_DIAG_AUDIO, "Audio (Intel HDA):");
    else if (u_strcmp(c, "chime") == 0) {
        i64 rc = rpc_audio_ctl(OLIVE_AUDIO_OP_PLAY_CHIME, 0, 0);
        term_println_c(rc == OLIVE_OK ? "  playing Olive chime" : "  audio unavailable", rc == OLIVE_OK ? 1 : 4);
    }
    else if (u_strcmp(c, "lsblk") == 0) print_diag(OLIVE_DIAG_STORAGE, "Storage (UFS / NVMe / USB):");
    else if (u_strcmp(c, "sync") == 0) {
        i64 rc = rpc_stor_sync(0xFFFFFFFFU, 0xFFFFFFFFU);
        term_println_c(rc == OLIVE_OK ? "  synced all storage volumes" : "  sync failed", rc == OLIVE_OK ? 1 : 4);
    } else if (u_strcmp(c, "partls") == 0) {
        u32 dev_id = 0;
        if (argc >= 2 && argv[1][0] >= '0' && argv[1][0] <= '9') dev_id = (u32)(argv[1][0] - '0');
        static OliveDiskLayout s_lay;
        OliveStorLayoutReq lr = { .dev_id = dev_id, .pad = 0, .layout_ptr = (u64)&s_lay };
        if (sys_storage_ctl(APP_CAP_SYSINFO, OLIVE_STOR_OP_DISK_LAYOUT, (u64)&lr) != OLIVE_OK) {
            term_println_c("  partls: disk not found", 4);
        } else {
            char line[128]; usize p = 0;
            a_append(line, &p, sizeof(line), "  Disk "); p += a_fmt_u64(line + p, sizeof(line) - p, s_lay.dev_id);
            a_append(line, &p, sizeof(line), ": "); p += a_fmt_u64(line + p, sizeof(line) - p, s_lay.size_mb);
            a_append(line, &p, sizeof(line), " MiB  sec="); p += a_fmt_u64(line + p, sizeof(line) - p, s_lay.sector_size);
            a_append(line, &p, sizeof(line) - p, s_lay.read_only ? "  RO" : "  RW");
            if (s_lay.has_linux) a_append(line, &p, sizeof(line) - p, "  [Linux Protected]");
            term_println_c(line, 3);
            if (s_lay.esp_bootloaders[0]) {
                p = 0; line[0] = 0;
                a_append(line, &p, sizeof(line), "  ESP bootloaders: ");
                a_append(line, &p, sizeof(line), s_lay.esp_bootloaders);
                term_println_c(line, 0);
            }
            for (u32 i = 0; i < s_lay.part_count; i++) {
                const OlivePartEntry *pe = &s_lay.parts[i];
                p = 0; line[0] = 0;
                a_append(line, &p, sizeof(line), "    p"); p += a_fmt_u64(line + p, sizeof(line) - p, pe->part_idx);
                a_append(line, &p, sizeof(line), "  "); p += a_fmt_u64(line + p, sizeof(line) - p, pe->size_mb);
                a_append(line, &p, sizeof(line), " MiB  "); a_append(line, &p, sizeof(line), pe->fs_hint);
                a_append(line, &p, sizeof(line), pe->is_protected ? "  [LOCKED]" : "  [OLIVE RW]");
                if (pe->name[0]) { a_append(line, &p, sizeof(line), "  "); a_append(line, &p, sizeof(line), pe->name); }
                term_println_c(line, pe->is_protected ? 0 : 1);
            }
            for (u32 i = 0; i < s_lay.gap_count; i++) {
                p = 0; line[0] = 0;
                a_append(line, &p, sizeof(line), "    FREE  ");
                p += a_fmt_u64(line + p, sizeof(line) - p, s_lay.gaps[i].size_mb);
                a_append(line, &p, sizeof(line), " MiB  unallocated");
                term_println_c(line, 2);
            }
        }
    }
    else if (u_strcmp(c, "lsusb") == 0 || u_strcmp(c, "usb") == 0) print_diag(OLIVE_DIAG_USB, "USB xHCI:");
    else if (u_strcmp(c, "input") == 0) print_diag(OLIVE_DIAG_INPUT, "Input & Touchpad:");
    else if (u_strcmp(c, "ps") == 0) print_diag(OLIVE_DIAG_PROCS, "Threads:");
    else if (u_strcmp(c, "caps") == 0) print_diag(OLIVE_DIAG_CAPS, "Capabilities (isolated app-terminal):");
    else if (u_strcmp(c, "klog") == 0) print_diag(OLIVE_DIAG_KLOG, "Kernel Log:");
    else if (u_strcmp(c, "ramprobe") == 0 || u_strcmp(c, "bootlog") == 0) print_diag(OLIVE_DIAG_BOOTLOG, "Persistent Boot Log:");
    else if (u_strcmp(c, "savelog") == 0) {
        term_println_c("Saving boot log via warm reset...", 1);
        app_send_action(ACT_SAVELOG, 0, NULL);
    } else if (u_strcmp(c, "testpanic") == 0) {
        term_println_c("Triggering test kernel panic (warm reset)...", 4);
        app_send_action(ACT_BOOTLOG_TEST, OLIVE_REBOOT_TEST_PANIC, NULL);
    } else if (u_strcmp(c, "testcorrupt") == 0) {
        term_println_c("Corrupting boot log checksum and warm resetting...", 4);
        app_send_action(ACT_BOOTLOG_TEST, OLIVE_REBOOT_TEST_CORRUPT, NULL);
    } else if (u_strcmp(c, "testpartial") == 0) {
        term_println_c("Writing partial tail line and warm resetting...", 4);
        app_send_action(ACT_BOOTLOG_TEST, OLIVE_REBOOT_TEST_PARTIAL, NULL);
    } else if (u_strcmp(c, "testfreezedesktop") == 0) {
        term_println_c("Freezing desktop compositor only (watchdog test)...", 3);
        app_send_action(ACT_BOOTLOG_TEST, OLIVE_REBOOT_TEST_DESKTOP_FREEZE, NULL);
    } else if (u_strcmp(c, "stortest") == 0) {
        i32 dev_id = (argc >= 2 && argv[1][0] >= '0' && argv[1][0] <= '9') ? (argv[1][0] - '0') : 0;
        i32 mode = 0;
        if (argc >= 3 && u_strcmp(argv[2], "repair") == 0) mode = 0x100;
        else if (argc >= 3 && u_strcmp(argv[2], "upgrade") == 0) mode = 0x200;
        else if (argc >= 3 && u_strcmp(argv[2], "flush") == 0) mode = 0x300;
        else if (argc >= 3 && u_strcmp(argv[2], "killio") == 0) mode = 0x400;
        else if (argc >= 3 && u_strcmp(argv[2], "filldisk") == 0) mode = 0x500;
        else if (argc >= 3 && u_strcmp(argv[2], "filldisk2") == 0) mode = 0x600;
        term_println_c("Running brokered dual-boot storage verification...", 1);
        app_send_action(ACT_STOR_TEST, dev_id | mode, NULL);
    } else if (u_strcmp(c, "storguardtest") == 0) {
        i32 dev_id = (argc >= 2 && argv[1][0] >= '0' && argv[1][0] <= '9') ? (argv[1][0] - '0') : 0;
        i32 corrupt = (argc >= 3 && u_strcmp(argv[2], "corrupt") == 0) ? 0x100 : 0;
        term_println_c("Running disposable-image storage guard test...", 1);
        app_send_action(ACT_STOR_GUARD_TEST, dev_id | corrupt, NULL);
    }
    else if (u_strcmp(c, "ipcbench") == 0) cmd_ipcbench();
    else if (u_strcmp(c, "suspend") == 0) cmd_suspend(argc >= 2 ? argv[1] : "");
    else if (u_strcmp(c, "pm") == 0) cmd_pm(argc, argv);
    else if (u_strcmp(c, "fputest") == 0) cmd_fputest();
    else if (u_strcmp(c, "sectest") == 0) cmd_sectest();
    else if (u_strcmp(c, "ecsectest") == 0) (void)cmd_ecsectest();
    else if (u_strcmp(c, "faultstorm") == 0) cmd_faultstorm();
    else if (u_strcmp(c, "net") == 0) cmd_net();
    else if (u_strcmp(c, "ping") == 0) cmd_ping(argc >= 2 ? argv[1] : "");
    else if (u_strcmp(c, "nslookup") == 0) cmd_nslookup(argc >= 2 ? argv[1] : "");
    else if (u_strcmp(c, "curl") == 0) cmd_curl(argc >= 2 ? argv[1] : "");
    else if (u_strcmp(c, "open") == 0) {
        int id = argc >= 2 ? find_app_id(argv[1]) : -1;
        if (id >= 0) app_open_app((AppId)id, argc >= 3 ? argv[2] : NULL);
        else term_println_c("  unknown app (type 'apps')", 4);
    } else if (u_strcmp(c, "kill") == 0) {
        int id = argc >= 2 ? find_app_id(argv[1]) : -1;
        if (id >= 0) app_send_action(ACT_KILL_APP, id, NULL);
        else term_println_c("  usage: kill <app>", 4);
    } else if (u_strcmp(c, "crash") == 0) {
        const char *m = argc >= 2 ? argv[1] : "";
        if (u_strcmp(m, "div0") == 0) { volatile u64 a = 1, b = 0; volatile u64 r = a / b; (void)r; }
        else if (u_strcmp(m, "ud") == 0) { __asm__ volatile("ud2"); }
        else { volatile u64 *bad = (volatile u64 *)0; *bad = 0xDEADULL; }
    } else if (u_strcmp(c, "theme") == 0) {
        if (argc >= 2 && argv[1][0] >= '0' && argv[1][0] <= '3') app_send_action(ACT_SET_THEME, argv[1][0] - '0', NULL);
        else term_println_c("  0=Olive Grove  1=Midnight Aurora  2=Desert Dusk  3=Ivory Terrace", 3);
    } else if (u_strcmp(c, "wallpaper") == 0) {
        if (argc >= 2 && argv[1][0] >= '0' && argv[1][0] <= '8') app_send_action(ACT_SET_WALLPAPER, argv[1][0] - '0', NULL);
        else term_println_c("  usage: wallpaper <0..8>", 4);
    } else if (u_strcmp(c, "bootsplash") == 0) {
        app_send_action(ACT_REPLAY_SPLASH, 0, NULL);
    } else if (u_strcmp(c, "fps") == 0) {
        char line[96]; usize lp = 0;
        a_append(line, &lp, sizeof(line), "  Display: "); lp += a_fmt_u64(line + lp, sizeof(line) - lp, g_shm->wm_fps);
        a_append(line, &lp, sizeof(line), " fps  frame="); lp += a_fmt_u64(line + lp, sizeof(line) - lp, g_shm->wm_frame_us / 1000U);
        a_append(line, &lp, sizeof(line), "ms  dirty="); lp += a_fmt_u64(line + lp, sizeof(line) - lp, g_shm->wm_dirty_pct);
        a_append(line, &lp, sizeof(line), "%");
        term_println_c(line, 3);
    } else if (u_strcmp(c, "tmux") == 0) {
        cmd_tmux(argc, argv);
    } else if (u_strcmp(c, "ssh") == 0) {
        cmd_ssh(argc, argv);
    } else if (u_strcmp(c, "ssh-keygen") == 0) {
        cmd_ssh_keygen(argc, argv);
    } else {
        handled = false;
    }

    g_hook_out = prev_out;
    g_hook_err = prev_err;
    return handled ? 0 : -1;
}

static void redact_wifi_cmd(const char *src, char *dst, usize cap) {
    if (!cap) return;
    usize di = 0;
    const char *s = src;
    while (*s && di + 1 < cap) {
        /* Copy leading whitespace and separators */
        while (*s && (*s == ' ' || *s == '\t' || *s == ';' || *s == '|' || *s == '&' || *s == '\n') && di + 1 < cap) {
            dst[di++] = *s++;
        }
        if (!*s || di + 1 >= cap) break;
        const char *seg = s;
        /* Check if this simple command is `wifi connect <ssid> <pass>` */
        if (starts_with(seg, "wifi") && (seg[4] == ' ' || seg[4] == '\t')) {
            const char *p = skip_ws(seg + 4);
            if (starts_with(p, "connect") && (p[7] == ' ' || p[7] == '\t')) {
                p = skip_ws(p + 7);
                if (*p && *p != ';' && *p != '|' && *p != '&' && *p != '\n') {
                    if (*p == '"' || *p == '\'') {
                        char q = *p++;
                        while (*p && *p != q) p++;
                        if (*p) p++;
                    } else {
                        while (*p && *p != ' ' && *p != '\t' && *p != ';' && *p != '|' && *p != '&' && *p != '\n') p++;
                    }
                    while (*p == ' ' || *p == '\t') p++;
                    if (*p && *p != ';' && *p != '|' && *p != '&' && *p != '\n') {
                        while (seg < p && di + 1 < cap) dst[di++] = *seg++;
                        const char *red = "[REDACTED]";
                        for (usize ri = 0; red[ri] && di + 1 < cap; ri++) dst[di++] = red[ri];
                        /* Skip password token */
                        if (*p == '"' || *p == '\'') {
                            char q = *p++;
                            while (*p && *p != q) p++;
                            if (*p) p++;
                        } else {
                            while (*p && *p != ' ' && *p != '\t' && *p != ';' && *p != '|' && *p != '&' && *p != '\n') p++;
                        }
                        s = p;
                        continue;
                    }
                }
            }
        }
        /* Normal segment: copy until next command separator */
        while (*s && *s != ';' && *s != '|' && *s != '&' && *s != '\n' && di + 1 < cap) {
            if (*s == '"' || *s == '\'') {
                char q = *s++;
                dst[di++] = q;
                while (*s && *s != q && di + 1 < cap) dst[di++] = *s++;
                if (*s && di + 1 < cap) dst[di++] = *s++;
            } else {
                dst[di++] = *s++;
            }
        }
    }
    dst[di] = 0;
}

static void exec_cmd(const char *raw) {
    const char *cmd = skip_ws(raw);
    char display_cmd[TERM_INPUT_MAX];
    redact_wifi_cmd(cmd, display_cmd, sizeof(display_cmd));
    char prompt[48];
    psh_prompt(&g_sh, prompt, sizeof(prompt));
    char echo[TERM_MAX_COLS]; usize ep = 0;
    a_append(echo, &ep, sizeof(echo), prompt);
    a_append(echo, &ep, sizeof(echo), display_cmd);
    push_line(echo, 1);
    serial_write_chunked(echo, u_strlen(echo));
    sys_debug_write(APP_CAP_CONSOLE, "\n", 1);

    if (!*cmd) return;
    if (g_hist_cnt == 0 || u_strcmp(g_hist[g_hist_cnt - 1], display_cmd) != 0) {
        if (g_hist_cnt >= HIST_MAX) {
            for (int i = 1; i < HIST_MAX; i++) a_strcpy(g_hist[i - 1], g_hist[i], TERM_INPUT_MAX);
            g_hist_cnt = HIST_MAX - 1;
        }
        a_strcpy(g_hist[g_hist_cnt++], display_cmd, TERM_INPUT_MAX);
    }
    psh_hist_push(&g_sh, display_cmd);
    g_hist_pos = -1;

    bool suppress_klog_serial = (u_strcmp(cmd, "klog") == 0 || u_strcmp(cmd, "dmesg") == 0);
    if (suppress_klog_serial) g_mirror_serial = false;
    (void)psh_exec(&g_sh, cmd);
    if (suppress_klog_serial) g_mirror_serial = true;
}

static bool term_has(const char *hay, const char *needle) {
    usize nlen = u_strlen(needle);
    if (nlen == 0) return true;
    for (usize i = 0; hay[i]; i++) {
        if (u_strncmp(hay + i, needle, nlen) == 0) return true;
    }
    return false;
}

static i64 term_sh_clip_set(void *ctx, const char *data, usize len, const char *mime, u32 flags) {
    (void)ctx; return rpc_clip_set(data, len, mime, flags);
}
static i64 term_sh_clip_get(void *ctx, u32 idx, char *out, usize cap, char *mime_out, usize mime_cap, u32 *out_flags, u32 *out_seq) {
    (void)ctx; return rpc_clip_get_idx(idx, out, cap, mime_out, mime_cap, out_flags, out_seq);
}
static i64 term_sh_clip_clear(void *ctx, bool all_history) {
    (void)ctx; return rpc_clip_clear(all_history);
}
static i32 term_sh_clip_list(void *ctx, OliveClipMeta *out, i32 max_items) {
    (void)ctx; return rpc_clip_list(out, max_items);
}
static i64 term_sh_clip_select(void *ctx, u32 idx, u32 action) {
    (void)ctx; return rpc_clip_select(idx, action);
}
static bool term_sh_clip_info(void *ctx, u32 *out_seq, u32 *out_count, u32 *out_len) {
    (void)ctx; return rpc_clip_info(out_seq, out_count, out_len);
}

static void term_paste_sys_clip(void) {
    static char s_pbuf[1024];
    u32 flags = 0U, seq = 0U;
    i64 n = rpc_clip_get(s_pbuf, sizeof(s_pbuf), NULL, 0, &flags, &seq);
    if (n <= 0) return;
    TermPane *p = mux_cur_pane();
    if (p && p->ssh_sid >= 0 && g_ssh_va) {
        OliveSshIoMsg *io = &((OliveSshVmo *)g_ssh_va)->io;
        a_memset(io, 0, sizeof(*io));
        io->session_id = p->ssh_sid;
        usize tx = (usize)n < sizeof(io->tx_data) ? (usize)n : sizeof(io->tx_data);
        a_memcpy(io->tx_data, s_pbuf, tx);
        io->tx_len = (u32)tx;
        (void)rpc_ssh_io_vmo(g_ssh_vmo);
    } else {
        for (i64 i = 0; i < n && g_in_len + 1 < sizeof(g_input); i++) {
            char ch = s_pbuf[i];
            if (ch == '\r') continue;
            if (ch == '\n') ch = ' ';
            if (ch < 0x20 || ch >= 0x7F) continue;
            for (usize k = g_in_len; k > g_cursor; k--) g_input[k] = g_input[k - 1];
            g_input[g_cursor++] = ch;
            g_in_len++;
            g_input[g_in_len] = 0;
        }
    }
    if (flags & OLIVE_CLIP_FLAG_SENSITIVE) clip_scrub_mem(s_pbuf, (usize)n);
}

static void term_init(void) {
    g_line_count = 0;
    g_scroll = 0;
    g_in_len = 0;
    g_cursor = 0;
    g_input[0] = 0;
    PosixShOps ops;
    a_memset(&ops, 0, sizeof(ops));
    ops.write_out = term_sh_write;
    ops.clear_screen = term_sh_clear;
    ops.fs_list = term_sh_fs_list;
    ops.fs_read = term_sh_fs_read;
    ops.fs_write = term_sh_fs_write;
    ops.fs_remove = term_sh_fs_rm;
    ops.fs_mkdir = term_sh_fs_mkdir;
    ops.fs_chmod = term_sh_fs_chmod;
    ops.stor_info = term_sh_stor_info;
    ops.stor_list = term_sh_stor_list;
    ops.stor_read = term_sh_stor_read;
    ops.stor_write = term_sh_stor_write;
    ops.stor_mkdir = term_sh_stor_mkdir;
    ops.stor_unlink = term_sh_stor_unlink;
    ops.stor_rename = term_sh_stor_rename;
    ops.stor_sync = term_sh_stor_sync;
    ops.get_sysinfo = term_sh_sysinfo;
    ops.get_diag = term_sh_diag;
    ops.get_time_ns = term_sh_time;
    ops.get_time_info = term_sh_time_info;
    ops.set_timezone = term_sh_set_tz;
    ops.set_wall_time = term_sh_set_wall;
    ops.sleep_ms = term_sh_sleep;
    ops.get_pid = term_sh_pid;
    ops.power_action = term_sh_power;
    ops.launch_vi = term_launch_vi;
    ops.exec_elf = term_exec_elf;
    ops.native_hook = term_native_hook;
    ops.native_cmds = k_term_native_cmds;
    ops.native_complete = term_native_complete;
    ops.clip_set = term_sh_clip_set;
    ops.clip_get = term_sh_clip_get;
    ops.clip_clear = term_sh_clip_clear;
    ops.clip_list = term_sh_clip_list;
    ops.clip_select = term_sh_clip_select;
    ops.clip_info = term_sh_clip_info;
    psh_init(&g_sh, &ops);
    psh_state_save(&g_sh, &g_default_sh_state);
    g_has_default_sh = true;

    if (!g_mux) {
        i64 v = sys_vmo_create(TMUX_VMO_SIZE);
        if (v > 0) {
            u64 va = 0;
            if (sys_vmo_map((u32)v, 0, VMO_PROT_READ | VMO_PROT_WRITE, &va) == OLIVE_OK && va != 0) {
                g_mux_vmo = (u32)v;
                g_mux_va = va;
                g_mux = (TermMux *)va;
            } else {
                sys_cap_close((u32)v);
            }
        }
    }
    if (g_mux) {
        a_memset(g_mux, 0, sizeof(*g_mux));
        a_strcpy(g_mux->session_name, "olive", sizeof(g_mux->session_name));
        g_mux->next_pane_id = 0;
        g_mux->active_win = 0;
        TmuxWin *w0 = &g_mux->wins[0];
        w0->used = true;
        a_strcpy(w0->name, "olive-sh", sizeof(w0->name));
        i32 p0 = mux_alloc_pane();
        i32 n0 = mux_alloc_node(w0);
        w0->nodes[n0].is_leaf = true;
        w0->nodes[n0].pane_idx = p0;
        w0->root_node = n0;
        w0->active_pane = p0;
        g_cur_pane_idx = p0;
    }

    push_line("Olive Desktop Terminal  //  Isolated Ring 3 POSIX Shell", 1);
    push_line("Own CR3 + CapTable + Crash Shield  |  Unified / RAMFS + /mnt/volN (RO)", 2);
    push_line("Type 'help', 'man vi', 'vi /home/demo.sh', or 'sh /home/demo.sh'.", 3);
    if (g_shm->has_sysinfo) {
        char pbuf[1024];
        a_memset(pbuf, 0, sizeof(pbuf));
        i64 pn = sys_diag_text(APP_CAP_SYSINFO, OLIVE_DIAG_BOOTLOG, pbuf, sizeof(pbuf) - 1);
        if (pn > 0) {
            push_line("", 0);
            char ln[TERM_MAX_COLS];
            usize lp = 0;
            for (i64 i = 0; i < pn; i++) {
                char ch = pbuf[i];
                if (ch == '\n' || lp + 1 >= TERM_MAX_COLS) {
                    ln[lp] = 0;
                    u8 col = 0;
                    if (term_has(ln, "SAVED ")) col = 1;
                    else if (term_has(ln, "IGNORED CORRUPT") || term_has(ln, "NOT SAVED")) col = 5;
                    else if (term_has(ln, "COLD BOOT")) col = 3;
                    else if (term_has(ln, "Commands:")) col = 4;
                    push_line(ln, col);
                    lp = 0;
                    if (ch != '\n') ln[lp++] = ch;
                } else if (ch != '\r') {
                    ln[lp++] = ch;
                }
            }
            if (lp > 0) {
                ln[lp] = 0;
                push_line(ln, 0);
            }
        }
    }
    push_line("", 0);
    app_set_tick(500);
}

static u32 tag_col(u8 t) {
    switch (t) {
    case 1: return g_th->accent;
    case 2: return g_th->text_muted;
    case 3: return g_th->info;
    case 4: return g_th->warn;
    case 5: return g_th->danger;
    default: return g_th->text_primary;
    }
}

static u32 vi_mode_color(ViMode m) {
    switch (m) {
    case VI_MODE_INSERT:      return g_th->ok;
    case VI_MODE_REPLACE:     return g_th->danger;
    case VI_MODE_VISUAL:
    case VI_MODE_VISUAL_LINE: return g_th->warn;
    case VI_MODE_COMMAND:
    case VI_MODE_SEARCH:      return g_th->info;
    default:                  return g_th->accent;
    }
}

static void term_draw_vi(i32 w, i32 h) {
    const i32 status_h = 24;
    const i32 cmd_h = 22;
    const i32 body_h = h - status_h - cmd_h;
    const i32 lh = 17;
    const i32 cw = agfx_text_w(&g_font_mono13, "M");
    const i32 char_w = cw > 0 ? cw : 8;
    const i32 gutter_w = g_vi.show_numbers ? 46 : 10;
    const i32 text_x = gutter_w + 8;
    i32 vis_rows = (body_h - 12) / lh;
    if (vis_rows < 1) vis_rows = 1;
    i32 vis_cols = (w - text_x - 10) / char_w;
    if (vis_cols < 10) vis_cols = 10;
    g_vi.view_cols = vis_cols;
    vi_ensure_visible(&g_vi, vis_rows);

    agfx_fill_rect(0, 0, w, body_h, g_th->term_bg);
    if (g_vi.show_numbers) {
        agfx_fill_rect(0, 0, gutter_w, body_h, g_th->card_bg);
        agfx_vline(gutter_w, 0, body_h, g_th->border_subtle);
    }

    agfx_set_clip((ARect){ 0, 0, w, body_h });
    for (i32 r = 0; r < vis_rows; r++) {
        i32 line_idx = g_vi.top_row + r;
        i32 y = 6 + r * lh;
        if (line_idx >= g_vi.line_count) {
            agfx_draw_text(&g_font_mono13, text_x, y, "~", g_th->text_muted);
            continue;
        }
        if (g_vi.show_numbers) {
            char nb[12]; psh_fmt_i64(nb, sizeof(nb), line_idx + 1);
            i32 nw = agfx_text_w(&g_font_mono13, nb);
            u32 ncol = (line_idx == g_vi.cur_row) ? g_th->accent : g_th->text_muted;
            agfx_draw_text(&g_font_mono13, gutter_w - nw - 6, y, nb, ncol);
        }

        const char *ls = g_vi.lines[line_idx];
        i32 llen = (i32)psh_strlen(ls);
        if (line_idx == g_vi.cur_row && g_vi.mode != VI_MODE_VISUAL && g_vi.mode != VI_MODE_VISUAL_LINE) {
            agfx_fill_rect(gutter_w + 1, y - 1, w - gutter_w - 1, lh, g_th->accent_soft);
        }
        /* Visual selection highlight */
        if (g_vi.mode == VI_MODE_VISUAL || g_vi.mode == VI_MODE_VISUAL_LINE) {
            i32 draw_cols = llen > 0 ? llen : 1;
            for (i32 c = 0; c < draw_cols && c < vis_cols; c++) {
                if (vi_cell_selected(&g_vi, line_idx, c)) {
                    agfx_fill_rect(text_x + c * char_w, y - 1, char_w, lh, g_th->sel_bg);
                }
            }
        }
        agfx_draw_textn(&g_font_mono13, text_x, y, ls, (usize)(llen < vis_cols ? llen : vis_cols), g_th->text_primary);

        /* Mode-aware cursor */
        if (line_idx == g_vi.cur_row && g_blink_on &&
            g_vi.mode != VI_MODE_COMMAND && g_vi.mode != VI_MODE_SEARCH) {
            i32 cx = text_x + g_vi.cur_col * char_w;
            if (g_vi.mode == VI_MODE_INSERT) {
                agfx_fill_rect(cx, y, 2, lh - 2, g_th->ok);
            } else if (g_vi.mode == VI_MODE_REPLACE) {
                agfx_fill_rect(cx, y + lh - 4, char_w, 2, g_th->danger);
            } else {
                u32 ccol = vi_mode_color(g_vi.mode);
                agfx_fill_rect(cx, y, char_w, lh - 2, ccol);
                if (g_vi.cur_col < llen) {
                    char ch[2] = { ls[g_vi.cur_col], 0 };
                    agfx_draw_text(&g_font_mono13, cx, y, ch, g_th->term_bg);
                }
            }
        }
    }
    agfx_reset_clip();

    /* Status bar */
    i32 sy = body_h;
    agfx_fill_rect(0, sy, w, status_h, g_th->card_bg);
    agfx_hline(0, sy, w, g_th->border_subtle);
    u32 mcol = vi_mode_color(g_vi.mode);
    const char *mname = vi_mode_name(g_vi.mode);
    i32 mw = agfx_text_w(&g_font_ui12, mname) + 18;
    agfx_fill_rrect(8, sy + 4, mw, 16, 4, mcol);
    agfx_draw_text(&g_font_ui12, 17, sy + 5, mname, g_th->term_bg);

    char info[96]; usize ip = 0;
    a_append(info, &ip, sizeof(info), g_vi.filepath[0] ? g_vi.filepath : "[No Name]");
    if (g_vi.dirty) a_append(info, &ip, sizeof(info), " [+]");
    if (g_vi.readonly) a_append(info, &ip, sizeof(info), " [RO]");
    agfx_draw_text(&g_font_ui12, mw + 18, sy + 5, info, g_th->text_primary);

    char pos_s[64]; usize pp = 0;
    a_append(pos_s, &pp, sizeof(pos_s), "Ln ");
    pp += a_fmt_u64(pos_s + pp, sizeof(pos_s) - pp, (u64)(g_vi.cur_row + 1));
    a_append(pos_s, &pp, sizeof(pos_s), ", Col ");
    pp += a_fmt_u64(pos_s + pp, sizeof(pos_s) - pp, (u64)(g_vi.cur_col + 1));
    u64 pct = g_vi.line_count > 1 ? ((u64)(g_vi.cur_row + 1) * 100ULL) / (u64)g_vi.line_count : 100ULL;
    a_append(pos_s, &pp, sizeof(pos_s), "  ");
    pp += a_fmt_u64(pos_s + pp, sizeof(pos_s) - pp, pct);
    a_append(pos_s, &pp, sizeof(pos_s), "%");
    i32 pw = agfx_text_w(&g_font_ui12, pos_s);
    agfx_draw_text(&g_font_ui12, w - pw - 12, sy + 5, pos_s, g_th->text_secondary);

    /* Bottom Ex/search/message bar */
    i32 cy = sy + status_h;
    agfx_fill_rect(0, cy, w, cmd_h, g_th->term_bg);
    agfx_hline(0, cy, w, g_th->border_subtle);
    if (g_vi.mode == VI_MODE_COMMAND || g_vi.mode == VI_MODE_SEARCH) {
        char pfx[2] = { g_vi.mode == VI_MODE_COMMAND ? ':' : (g_vi.search_back ? '?' : '/'), 0 };
        i32 px = agfx_draw_text(&g_font_mono13, 10, cy + 3, pfx, g_th->accent);
        px = agfx_draw_textn(&g_font_mono13, px, cy + 3, g_vi.cmd_buf, g_vi.cmd_len, g_th->text_primary);
        if (g_blink_on) agfx_fill_rect(px + 2, cy + 4, 7, 13, g_th->accent);
    } else if (g_vi.status_msg[0]) {
        agfx_draw_text(&g_font_mono13, 10, cy + 3, g_vi.status_msg,
                       g_vi.status_is_err ? g_th->danger : g_th->text_secondary);
    }
}

static void draw_pane_contents(ARect r, i32 pane_idx, bool active) {
    agfx_set_clip(r);
    agfx_fill_rect(r.x, r.y, r.w, r.h, g_th->term_bg);
    TermPane *mp = (g_mux && pane_idx >= 0 && pane_idx < TMUX_PANE_POOL) ? &g_mux->panes[pane_idx] : NULL;
    TermLine *lines = active ? g_lines : (mp ? mp->lines : g_lines);
    u32 lcnt = active ? g_line_count : (mp ? mp->line_count : 0);
    i32 scr = active ? g_scroll : (mp ? mp->scroll : 0);
    const char *inp = active ? g_input : (mp ? mp->input : "");
    usize ilen = active ? g_in_len : (mp ? mp->in_len : 0);
    usize cur = active ? g_cursor : (mp ? mp->cursor : 0);

    i32 lh = 17;
    i32 vis = (r.h - 32) / lh;
    if (vis < 1) vis = 1;
    i32 end = (i32)lcnt - scr;
    if (end < 0) end = 0;
    i32 start = end - vis;
    if (start < 0) start = 0;

    i32 y = r.y + 8;
    for (i32 i = start; i < end; i++) {
        if (active && mp && mp->copy_mode && i == mp->copy_row) {
            agfx_fill_rect(r.x + 2, y - 1, r.w - 4, lh, g_th->sel_bg);
        }
        agfx_draw_text(&g_font_mono13, r.x + 10, y, lines[i].text, tag_col(lines[i].color));
        y += lh;
    }

    if (active && mp && mp->copy_mode) {
        agfx_fill_rrect(r.x + r.w - 220, r.y + 4, 214, 18, 4, g_th->warn);
        agfx_draw_text(&g_font_ui12, r.x + r.w - 212, r.y + 6, "[COPY] Space yank, q quit", g_th->term_bg);
    }

    /* Prompt / input line */
    char prompt[48];
    if (mp && mp->ssh_sid >= 0) {
        a_strcpy(prompt, "", sizeof(prompt));
    } else if (active && g_ssh_prompt_pass) {
        a_strcpy(prompt, "pass> ", sizeof(prompt));
    } else if (active && g_ssh_prompt_tofu) {
        a_strcpy(prompt, "yes/no> ", sizeof(prompt));
    } else if (active) {
        psh_prompt(&g_sh, prompt, sizeof(prompt));
    } else if (mp) {
        if (u_strcmp(mp->sh_state.cwd, "/") == 0) a_strcpy(prompt, "olive> ", sizeof(prompt));
        else {
            usize pp = 0;
            a_append(prompt, &pp, sizeof(prompt), "olive:");
            a_append(prompt, &pp, sizeof(prompt), mp->sh_state.cwd);
            a_append(prompt, &pp, sizeof(prompt), "> ");
        }
    } else {
        a_strcpy(prompt, "olive> ", sizeof(prompt));
    }
    i32 py = r.y + r.h - 22;
    i32 px = agfx_draw_text(&g_font_mono13, r.x + 10, py, prompt, active ? g_th->accent : g_th->text_muted);
    if (active && g_ssh_prompt_pass) {
        char stars[64];
        usize sl = ilen < 63 ? ilen : 63;
        for (usize i = 0; i < sl; i++) stars[i] = '*';
        stars[sl] = 0;
        i32 cx = agfx_draw_textn(&g_font_mono13, px, py, stars, sl, g_th->text_primary);
        if (g_blink_on) agfx_fill_rect(cx + 2, py + 1, 7, 15, g_th->accent);
    } else {
        i32 cx = agfx_draw_textn(&g_font_mono13, px, py, inp, cur, active ? g_th->text_primary : g_th->text_secondary);
        if (cur < ilen) {
            agfx_draw_textn(&g_font_mono13, cx, py, inp + cur, ilen - cur, active ? g_th->text_primary : g_th->text_secondary);
            if (active && g_blink_on) agfx_fill_rect(cx, py + 1, 2, 15, g_th->accent);
        } else if (active && g_blink_on) {
            agfx_fill_rect(cx + 2, py + 1, 7, 15, g_th->accent);
        }
    }
    agfx_reset_clip();
    if (g_mux && mux_win_pane_count(&g_mux->wins[g_mux->active_win]) > 1) {
        agfx_stroke_rrect(r.x, r.y, r.w, r.h, 2, active ? g_th->accent : g_th->border_subtle);
    }
}

static void term_draw(i32 w, i32 h) {
    if (g_vi_active) {
        term_draw_vi(w, h);
        return;
    }
    i32 foot_h = 24, body_h = h - foot_h;
    agfx_fill_rect(0, 0, w, body_h, g_th->term_bg);

    if (g_mux) {
        for (i32 i = 0; i < TMUX_PANE_POOL; i++) g_mux->pane_visible[i] = false;
        TmuxWin *cw = &g_mux->wins[g_mux->active_win];
        if (cw->zoomed || mux_win_pane_count(cw) <= 1) {
            i32 ap = cw->active_pane;
            if (ap >= 0 && ap < TMUX_PANE_POOL) {
                g_mux->pane_rects[ap] = (ARect){ 0, 0, w, body_h };
                g_mux->pane_visible[ap] = true;
            }
        } else {
            mux_layout_node(cw, cw->root_node, (ARect){ 0, 0, w, body_h });
        }
        for (i32 i = 0; i < TMUX_PANE_POOL; i++) {
            if (g_mux->pane_visible[i]) {
                draw_pane_contents(g_mux->pane_rects[i], i, i == g_cur_pane_idx);
            }
        }
    } else {
        draw_pane_contents((ARect){ 0, 0, w, body_h }, -1, true);
    }

    /* Tmux-styled status bar */
    agfx_fill_rect(0, body_h, w, foot_h, g_th->card_bg);
    agfx_hline(0, body_h, w, g_th->border_subtle);
    i32 sx = 6;
    if (g_mux) {
        char sess[28]; usize sp = 0;
        a_append(sess, &sp, sizeof(sess), "[");
        a_append(sess, &sp, sizeof(sess), g_mux->session_name);
        a_append(sess, &sp, sizeof(sess), "]");
        i32 sw = agfx_text_w(&g_font_ui12, sess) + 12;
        u32 pcol = g_mux->prefix_armed ? g_th->warn : g_th->accent;
        agfx_fill_rrect(sx, body_h + 3, sw, 18, 4, pcol);
        agfx_draw_text(&g_font_ui12, sx + 6, body_h + 5, sess, g_th->term_bg);
        sx += sw + 6;
        for (i32 i = 0; i < TMUX_MAX_WINS; i++) {
            g_mux->tab_x0[i] = 0; g_mux->tab_x1[i] = 0;
            if (!g_mux->wins[i].used) continue;
            char wl[32]; usize wp = 0;
            wp += a_fmt_u64(wl + wp, sizeof(wl) - wp, (u64)i);
            a_append(wl, &wp, sizeof(wl), ":");
            a_append(wl, &wp, sizeof(wl), g_mux->wins[i].name);
            if (i == g_mux->active_win) a_append(wl, &wp, sizeof(wl), g_mux->wins[i].zoomed ? "*Z" : "*");
            i32 ww = agfx_text_w(&g_font_ui12, wl) + 10;
            if (i == g_mux->active_win) {
                agfx_fill_rrect(sx, body_h + 3, ww, 18, 4, g_th->sel_bg);
            }
            agfx_draw_text(&g_font_ui12, sx + 5, body_h + 5, wl,
                           i == g_mux->active_win ? g_th->accent_text : g_th->text_secondary);
            g_mux->tab_x0[i] = sx;
            g_mux->tab_x1[i] = sx + ww;
            sx += ww + 4;
        }
        if (g_mux->rename_mode) {
            char rb[40]; usize rp = 0;
            a_append(rb, &rp, sizeof(rb), "rename: ");
            a_append(rb, &rp, sizeof(rb), g_mux->rename_buf);
            agfx_draw_text(&g_font_ui12, sx + 6, body_h + 5, rb, g_th->warn);
        }
    }

    char foot[96]; usize fp = 0;
    TermPane *ap = mux_cur_pane();
    if (ap && ap->ssh_sid >= 0) {
        a_append(foot, &fp, sizeof(foot), "SSH ");
        a_append(foot, &fp, sizeof(foot), ap->ssh_label);
    } else {
        a_append(foot, &fp, sizeof(foot), "PID ");
        fp += a_fmt_u64(foot + fp, sizeof(foot) - fp, g_shm->app_pid);
        a_append(foot, &fp, sizeof(foot), " - ramfs:");
        a_append(foot, &fp, sizeof(foot), g_shm->has_ramfs ? "ok" : "off");
    }
    i32 fw = agfx_text_w(&g_font_ui12, foot);
    if (sx + fw + 16 < w) agfx_draw_text(&g_font_ui12, w - fw - 10, body_h + 5, foot, g_th->text_muted);
}

static void term_input_clear(void) {
    for (volatile usize zi = 0; zi < sizeof(g_input); zi++) ((volatile char *)g_input)[zi] = 0;
    g_in_len = 0;
    g_cursor = 0;
}

static void term_key(u32 key, u32 mods) {
    if (g_vi_active) {
        vi_handle_key(&g_vi, key, mods);
        g_blink_on = true;
        if (g_vi.quit_requested) {
            g_vi_active = false;
            g_vi.quit_requested = false;
            if (g_vi.status_msg[0]) push_line(g_vi.status_msg, g_vi.status_is_err ? 5 : 2);
        }
        return;
    }

    /* Tmux rename-window inline input */
    if (g_mux && g_mux->rename_mode) {
        if (key == OLIVE_KEY_ESC) { g_mux->rename_mode = false; return; }
        if (key == '\n' || key == '\r') {
            if (g_mux->rename_len > 0) {
                a_strcpy(g_mux->wins[g_mux->active_win].name, g_mux->rename_buf, sizeof(g_mux->wins[0].name));
            }
            g_mux->rename_mode = false;
            return;
        }
        if (key == '\b' || key == 127) {
            if (g_mux->rename_len > 0) g_mux->rename_buf[--g_mux->rename_len] = 0;
            return;
        }
        if (key >= 0x20 && key < 0x7F && g_mux->rename_len + 1 < sizeof(g_mux->rename_buf)) {
            g_mux->rename_buf[g_mux->rename_len++] = (char)key;
            g_mux->rename_buf[g_mux->rename_len] = 0;
        }
        return;
    }

    /* Tmux Ctrl+B prefix mode */
    if (g_mux && g_mux->prefix_armed) {
        g_mux->prefix_armed = false;
        if (key == '%') { (void)mux_split_active(false); return; }
        if (key == '"') { (void)mux_split_active(true); return; }
        if (key == 'c') { (void)mux_new_window("shell"); return; }
        if (key == 'n') { mux_cycle_win(1); return; }
        if (key == 'p') { mux_cycle_win(-1); return; }
        if (key >= '0' && key <= '3') { mux_select_win((i32)(key - '0')); return; }
        if (key == 'o' || key == 'l' || key == 'j' || key == OLIVE_KEY_RIGHT || key == OLIVE_KEY_DOWN) {
            mux_cycle_pane(1); return;
        }
        if (key == 'h' || key == 'k' || key == OLIVE_KEY_LEFT || key == OLIVE_KEY_UP) {
            mux_cycle_pane(-1); return;
        }
        if (key == 'H' || key == 'K') { mux_resize_active(-8); return; }
        if (key == 'L' || key == 'J') { mux_resize_active(8); return; }
        if (key == 'z') { g_mux->wins[g_mux->active_win].zoomed = !g_mux->wins[g_mux->active_win].zoomed; return; }
        if (key == 'x') { mux_kill_pane(g_cur_pane_idx); return; }
        if (key == '&') { mux_kill_window(g_mux->active_win); return; }
        if (key == ',') {
            g_mux->rename_mode = true;
            a_strcpy(g_mux->rename_buf, g_mux->wins[g_mux->active_win].name, sizeof(g_mux->rename_buf));
            g_mux->rename_len = u_strlen(g_mux->rename_buf);
            return;
        }
        if (key == '[') {
            TermPane *cp = mux_cur_pane();
            if (cp) { cp->copy_mode = true; cp->copy_row = g_line_count > 0 ? (i32)g_line_count - 1 : 0; }
            return;
        }
        if (key == ']') { mux_paste_into_active(); return; }
        if (key == '?') {
            term_println_c("tmux (Ctrl+B): % vsplit | \" hsplit | c newwin | n/p/0-3 win | o pane | z zoom | x kill | , rename | [ copy | ] paste", 3);
            return;
        }
    }
    if (g_mux && (mods & OLIVE_MOD_CTRL) && (key == 'b' || key == 'B')) {
        g_mux->prefix_armed = true;
        return;
    }

    /* Tmux copy/scrollback mode */
    TermPane *cp = mux_cur_pane();
    if (cp && cp->copy_mode) {
        if (key == 'q' || key == OLIVE_KEY_ESC) { cp->copy_mode = false; return; }
        if ((key == 'k' || key == OLIVE_KEY_UP) && cp->copy_row > 0) { cp->copy_row--; return; }
        if ((key == 'j' || key == OLIVE_KEY_DOWN) && cp->copy_row + 1 < (i32)g_line_count) { cp->copy_row++; return; }
        if (key == 'g') { cp->copy_row = 0; return; }
        if (key == 'G') { cp->copy_row = g_line_count > 0 ? (i32)g_line_count - 1 : 0; return; }
        if (key == ' ' || key == '\n' || key == '\r') {
            if (cp->copy_row >= 0 && cp->copy_row < (i32)g_line_count) {
                a_strcpy(g_mux->paste_buf, g_lines[cp->copy_row].text, sizeof(g_mux->paste_buf));
                usize clen = u_strlen(g_mux->paste_buf);
                if (clen > 0) (void)rpc_clip_set(g_mux->paste_buf, clen, "text/plain", 0U);
                app_toast("Yanked line to clipboard");
            }
            cp->copy_mode = false;
            return;
        }
        return;
    }

    /* SSH interactive password / TOFU prompts */
    if (g_ssh_prompt_pass) {
        if (key == '\n' || key == '\r') {
            g_input[g_in_len] = 0;
            g_ssh_prompt_pass = false;
            char pw[128]; a_strcpy(pw, g_input, sizeof(pw));
            term_input_clear();
            ssh_try_connect(g_ssh_pending_host, g_ssh_pending_port, g_ssh_pending_user,
                            g_ssh_pending_key, pw, "", g_ssh_pending_strict);
            for (volatile usize zi = 0; zi < sizeof(pw); zi++) ((volatile char *)pw)[zi] = 0;
        } else if (key == '\b' || key == 127) {
            if (g_in_len > 0) { g_input[--g_in_len] = 0; g_cursor = g_in_len; }
        } else if ((mods & OLIVE_MOD_CTRL) && (key == 'c' || key == 'C')) {
            g_ssh_prompt_pass = false; term_input_clear(); term_println_c("^C", 2);
        } else if (key >= 0x20 && key < 0x7F && g_in_len + 1 < sizeof(g_input)) {
            g_input[g_in_len++] = (char)key; g_input[g_in_len] = 0; g_cursor = g_in_len;
        }
        return;
    }
    if (g_ssh_prompt_tofu) {
        if (key == '\n' || key == '\r') {
            g_input[g_in_len] = 0;
            g_ssh_prompt_tofu = false;
            bool yes = (u_strcmp(g_input, "yes") == 0 || u_strcmp(g_input, "y") == 0);
            term_input_clear();
            if (yes) {
                ssh_known_hosts_save(g_ssh_pending_host, g_ssh_pending_port,
                                     g_ssh_pending_hk, g_ssh_pending_hk_len);
                term_println_c("Host key saved to /home/.ssh/known_hosts", 1);
                ssh_try_connect(g_ssh_pending_host, g_ssh_pending_port, g_ssh_pending_user,
                                g_ssh_pending_key, NULL, "", 1);
            } else {
                term_println_c("Host key verification aborted.", 4);
            }
        } else if (key == '\b' || key == 127) {
            if (g_in_len > 0) { g_input[--g_in_len] = 0; g_cursor = g_in_len; }
        } else if (key >= 0x20 && key < 0x7F && g_in_len + 1 < sizeof(g_input)) {
            g_input[g_in_len++] = (char)key; g_input[g_in_len] = 0; g_cursor = g_in_len;
        }
        return;
    }

    /* Live attached SSH pane pass-through */
    if (cp && cp->ssh_sid >= 0 && g_ssh_va) {
        u8 seq[8]; usize sl = 0;
        if (cp->ssh_tilde_pending) {
            cp->ssh_tilde_pending = false;
            if (key == '.') {
                (void)rpc_ssh_close((u32)cp->ssh_sid);
                cp->ssh_sid = -1;
                mux_update_tick();
                term_println_c("Connection closed.", 3);
                return;
            }
            seq[sl++] = '~';
        }
        if (cp->ssh_at_line_start && key == '~') {
            cp->ssh_tilde_pending = true;
            cp->ssh_at_line_start = false;
            return;
        }
        if (key == '\n' || key == '\r') { seq[sl++] = '\r'; cp->ssh_at_line_start = true; }
        else if (key == '\b' || key == 127) { seq[sl++] = 0x7F; cp->ssh_at_line_start = false; }
        else if (key == OLIVE_KEY_TAB) { seq[sl++] = '\t'; cp->ssh_at_line_start = false; }
        else if (key == OLIVE_KEY_UP) { seq[0] = 27; seq[1] = '['; seq[2] = 'A'; sl = 3; }
        else if (key == OLIVE_KEY_DOWN) { seq[0] = 27; seq[1] = '['; seq[2] = 'B'; sl = 3; }
        else if (key == OLIVE_KEY_RIGHT) { seq[0] = 27; seq[1] = '['; seq[2] = 'C'; sl = 3; }
        else if (key == OLIVE_KEY_LEFT) { seq[0] = 27; seq[1] = '['; seq[2] = 'D'; sl = 3; }
        else if ((mods & OLIVE_MOD_CTRL) && key >= 'a' && key <= 'z') { seq[sl++] = (u8)(key - 'a' + 1); }
        else if ((mods & OLIVE_MOD_CTRL) && key >= 'A' && key <= 'Z') { seq[sl++] = (u8)(key - 'A' + 1); }
        else if (key >= 0x20 && key < 0x7F) { seq[sl++] = (u8)key; cp->ssh_at_line_start = false; }
        if (sl > 0) {
            OliveSshIoMsg *io = &((OliveSshVmo *)g_ssh_va)->io;
            a_memset(io, 0, sizeof(*io));
            io->session_id = cp->ssh_sid;
            io->tx_len = (u32)sl;
            a_memcpy(io->tx_data, seq, sl);
            if (rpc_ssh_io_vmo(g_ssh_vmo)) {
                if (io->rx_len > 0) ssh_emit_bytes(io->rx_data, io->rx_len, false);
                if (io->closed) { cp->ssh_sid = -1; mux_update_tick(); term_println_c("Connection closed.", 3); }
            }
        }
        return;
    }
    if ((mods & OLIVE_MOD_CTRL) && (mods & OLIVE_MOD_SHIFT) && (key == 'c' || key == 'C')) {
        static char s_cbuf[TERM_MAX_COLS];
        if (g_in_len > 0) {
            redact_wifi_cmd(g_input, s_cbuf, sizeof(s_cbuf));
        } else if (g_line_count > 0) {
            i32 r = (i32)g_line_count - 1;
            while (r > 0 && g_lines[r].text[0] == 0) r--;
            a_strcpy(s_cbuf, g_lines[r].text, sizeof(s_cbuf));
        } else {
            s_cbuf[0] = 0;
        }
        usize sl = u_strlen(s_cbuf);
        if (sl > 0 && rpc_clip_set(s_cbuf, sl, "text/plain", 0U) == OLIVE_OK) {
            app_toast("Copied to system clipboard");
        }
        return;
    }
    if ((mods & OLIVE_MOD_CTRL) && (mods & OLIVE_MOD_SHIFT) && (key == 'v' || key == 'V')) {
        term_paste_sys_clip();
        return;
    }
    if ((mods & OLIVE_MOD_CTRL) && (key == 'l' || key == 'L')) { g_line_count = 0; g_scroll = 0; return; }
    if ((mods & OLIVE_MOD_CTRL) && (key == 'c' || key == 'C')) {
        char prompt[48]; psh_prompt(&g_sh, prompt, sizeof(prompt));
        char red_in[TERM_INPUT_MAX];
        redact_wifi_cmd(g_input, red_in, sizeof(red_in));
        char ln[TERM_MAX_COLS]; usize lp = 0;
        a_append(ln, &lp, sizeof(ln), prompt); a_append(ln, &lp, sizeof(ln), red_in);
        a_append(ln, &lp, sizeof(ln), "^C");
        push_line(ln, 2);
        term_input_clear();
        g_hist_pos = -1;
        return;
    }
    if ((mods & OLIVE_MOD_CTRL) && (key == 'u' || key == 'U')) {
        term_input_clear();
        return;
    }
    if ((mods & OLIVE_MOD_CTRL) && (key == 'a' || key == 'A')) {
        g_cursor = 0; g_blink_on = true; return;
    }
    if ((mods & OLIVE_MOD_CTRL) && (key == 'e' || key == 'E')) {
        g_cursor = g_in_len; g_blink_on = true; return;
    }
    if ((mods & OLIVE_MOD_CTRL) && (key == 'k' || key == 'K')) {
        for (volatile usize zi = g_cursor; zi < g_in_len; zi++) ((volatile char *)g_input)[zi] = 0;
        g_in_len = g_cursor; g_blink_on = true; return;
    }
    if ((mods & OLIVE_MOD_CTRL) && (key == 'w' || key == 'W')) {
        usize p = g_cursor;
        while (p > 0 && (g_input[p - 1] == ' ' || g_input[p - 1] == '\t')) p--;
        while (p > 0 && g_input[p - 1] != ' ' && g_input[p - 1] != '\t' && g_input[p - 1] != '/') p--;
        if (p < g_cursor) {
            usize rm = g_cursor - p;
            for (usize i = g_cursor; i < g_in_len; i++) g_input[i - rm] = g_input[i];
            for (volatile usize zi = g_in_len - rm; zi < g_in_len; zi++) ((volatile char *)g_input)[zi] = 0;
            g_in_len -= rm;
            g_cursor = p;
        }
        g_blink_on = true;
        return;
    }
    if (key == OLIVE_KEY_TAB && !(mods & (OLIVE_MOD_ALT | OLIVE_MOD_CTRL))) {
        static PshCompleteResult s_comp;
        static PshBuf s_comp_buf;
        g_input[g_in_len] = 0;
        psh_complete(&g_sh, g_input, g_cursor, &s_comp);
        PshCompAction act = psh_complete_apply(&s_comp, g_input, sizeof(g_input), &g_in_len, &g_cursor);
        g_blink_on = true;
        g_scroll = 0;
        if (act == PSH_COMP_LIST) {
            char prompt[48];
            psh_prompt(&g_sh, prompt, sizeof(prompt));
            char red_in[TERM_INPUT_MAX];
            redact_wifi_cmd(g_input, red_in, sizeof(red_in));
            char echo[TERM_MAX_COLS]; usize ep = 0;
            a_append(echo, &ep, sizeof(echo), prompt);
            a_append(echo, &ep, sizeof(echo), red_in);
            push_line(echo, 1);
            if (g_mirror_serial) {
                serial_write_chunked(echo, u_strlen(echo));
                sys_debug_write(APP_CAP_CONSOLE, "\n", 1);
            }
            psh_complete_format_list(&s_comp, 76, &s_comp_buf);
            term_println_c(s_comp_buf.data, 3);
        }
        return;
    }
    if (key == '\n' || key == '\r') {
        char cmd_copy[TERM_INPUT_MAX];
        g_input[g_in_len] = 0;
        a_strcpy(cmd_copy, g_input, sizeof(cmd_copy));
        term_input_clear();
        exec_cmd(cmd_copy);
        for (volatile usize zi = 0; zi < sizeof(cmd_copy); zi++) ((volatile char *)cmd_copy)[zi] = 0;
    } else if (key == '\b' || key == 127) {
        if (g_cursor > 0) {
            for (usize i = g_cursor; i < g_in_len; i++) g_input[i - 1] = g_input[i];
            g_in_len--;
            g_cursor--;
            g_input[g_in_len] = 0;
            g_blink_on = true;
        }
    } else if (key == OLIVE_KEY_DELETE) {
        if (g_cursor < g_in_len) {
            for (usize i = g_cursor + 1; i < g_in_len; i++) g_input[i - 1] = g_input[i];
            g_in_len--;
            g_input[g_in_len] = 0;
            g_blink_on = true;
        }
    } else if (key == OLIVE_KEY_LEFT) {
        if (g_cursor > 0) g_cursor--;
        g_blink_on = true;
    } else if (key == OLIVE_KEY_RIGHT) {
        if (g_cursor < g_in_len) g_cursor++;
        g_blink_on = true;
    } else if (key == OLIVE_KEY_HOME) {
        g_cursor = 0; g_blink_on = true;
    } else if (key == OLIVE_KEY_END) {
        g_cursor = g_in_len; g_blink_on = true;
    } else if (key == OLIVE_KEY_UP && g_hist_cnt > 0) {
        if (g_hist_pos < 0) g_hist_pos = g_hist_cnt - 1;
        else if (g_hist_pos > 0) g_hist_pos--;
        a_strcpy(g_input, g_hist[g_hist_pos], sizeof(g_input));
        g_in_len = u_strlen(g_input);
        g_cursor = g_in_len;
    } else if (key == OLIVE_KEY_DOWN && g_hist_cnt > 0) {
        if (g_hist_pos >= 0 && g_hist_pos < g_hist_cnt - 1) {
            g_hist_pos++;
            a_strcpy(g_input, g_hist[g_hist_pos], sizeof(g_input));
            g_in_len = u_strlen(g_input);
            g_cursor = g_in_len;
        } else { g_hist_pos = -1; g_in_len = 0; g_cursor = 0; g_input[0] = 0; }
    } else if (key >= 0x20 && key < 0x7F && g_in_len + 1 < sizeof(g_input)) {
        for (usize i = g_in_len; i > g_cursor; i--) g_input[i] = g_input[i - 1];
        g_input[g_cursor++] = (char)key;
        g_in_len++;
        g_input[g_in_len] = 0;
        g_blink_on = true;
    }
}

static void term_scroll(i32 dy) {
    if (g_vi_active) { vi_scroll(&g_vi, dy); return; }
    g_scroll += dy;
    if (g_scroll < 0) g_scroll = 0;
    if (g_scroll > (i32)g_line_count) g_scroll = (i32)g_line_count;
}

static void term_mouse(i32 x, i32 y, i32 dx, i32 dy, u32 buttons, u32 evt_type, u32 btn_code, bool pressed) {
    (void)dx; (void)dy; (void)buttons; (void)btn_code;
    if (!g_mux || g_vi_active || evt_type != OLIVE_EVT_MOUSE_BTN || !pressed) return;
    if (y >= g_h - 24) {
        for (i32 i = 0; i < TMUX_MAX_WINS; i++) {
            if (g_mux->wins[i].used && x >= g_mux->tab_x0[i] && x <= g_mux->tab_x1[i]) {
                mux_select_win(i);
                return;
            }
        }
        return;
    }
    for (i32 i = 0; i < TMUX_PANE_POOL; i++) {
        if (g_mux->pane_visible[i] && apt_in(x, y, g_mux->pane_rects[i])) {
            mux_switch_pane(i);
            return;
        }
    }
}

static void term_tick(u64 now_ns) {
    TermPane *p = mux_cur_pane();
    if (p && p->ssh_sid >= 0 && g_ssh_va) {
        OliveSshIoMsg *io = &((OliveSshVmo *)g_ssh_va)->io;
        a_memset(io, 0, sizeof(*io));
        io->session_id = p->ssh_sid;
        if (rpc_ssh_io_vmo(g_ssh_vmo)) {
            if (io->rx_len > 0) { ssh_emit_bytes(io->rx_data, io->rx_len, false); app_request_redraw(); }
            if (io->rx_err_len > 0) { ssh_emit_bytes(io->rx_err, io->rx_err_len, true); app_request_redraw(); }
            if (io->closed) {
                p->ssh_sid = -1;
                mux_update_tick();
                term_println_c("Connection closed.", 3);
                app_request_redraw();
            }
        }
    }
    if (now_ns - g_last_blink >= 500000000ULL) {
        g_last_blink = now_ns;
        g_blink_on = !g_blink_on;
        app_request_redraw();
    }
}

static const AppCallbacks g_cb = {
    .init = term_init,
    .draw = term_draw,
    .on_key = term_key,
    .on_mouse = term_mouse,
    .on_scroll = term_scroll,
    .on_tick = term_tick,
    .on_close = term_on_close,
};
const AppCallbacks *app_terminal_cb(void) { return &g_cb; }
