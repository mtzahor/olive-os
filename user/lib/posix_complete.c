#include "posix_sh.h"
#include "man_pages.h"

/* Freestanding, allocation-free, context-aware Tab autocomplete engine
 * shared by the GUI Terminal and the serial POSIX shell. */

#define COMP_LINE_MAX 512U

typedef struct {
    PshCompleteResult *res;
    char common_name[PSH_COMP_NAME_MAX];
    bool has_common;
    bool brace_var;
} CompBuilder;

static void comp_add(CompBuilder *b, const char *text, bool is_dir, bool add_space) {
    if (!b || !b->res || !text || !text[0]) return;
    PshCompleteResult *r = b->res;

    char item[PSH_COMP_NAME_MAX];
    psh_copy_lim(item, text, sizeof(item));
    if (!item[0]) return;

    /* Deduplicate against currently stored items */
    for (u32 i = 0; i < r->count; i++) {
        if (psh_strcmp(r->items[i].text, item) == 0) {
            if (is_dir) {
                r->items[i].is_dir = true;
                r->items[i].add_space = false;
            }
            return;
        }
    }

    /* Update exact longest common prefix across all candidates */
    if (!b->has_common) {
        psh_copy_lim(b->common_name, item, sizeof(b->common_name));
        b->has_common = true;
    } else {
        usize k = 0;
        while (k < PSH_COMP_NAME_MAX - 1 &&
               b->common_name[k] && item[k] &&
               b->common_name[k] == item[k]) {
            k++;
        }
        b->common_name[k] = 0;
    }

    r->total++;

    /* Maintain sorted ASCII lexicographical order */
    u32 idx = 0;
    while (idx < r->count && psh_strcmp(item, r->items[idx].text) > 0) {
        idx++;
    }
    if (r->count < PSH_COMP_MAX) {
        for (u32 j = r->count; j > idx; j--) {
            psh_memcpy(&r->items[j], &r->items[j - 1], sizeof(r->items[j]));
        }
        psh_copy_lim(r->items[idx].text, item, sizeof(r->items[idx].text));
        r->items[idx].is_dir = is_dir;
        r->items[idx].add_space = is_dir ? false : add_space;
        r->count++;
    } else if (idx < PSH_COMP_MAX) {
        for (u32 j = PSH_COMP_MAX - 1; j > idx; j--) {
            psh_memcpy(&r->items[j], &r->items[j - 1], sizeof(r->items[j]));
        }
        psh_copy_lim(r->items[idx].text, item, sizeof(r->items[idx].text));
        r->items[idx].is_dir = is_dir;
        r->items[idx].add_space = is_dir ? false : add_space;
    }
}

static void comp_add_cb(void *ctx, const char *text, bool is_dir, bool add_space) {
    comp_add((CompBuilder *)ctx, text, is_dir, add_space);
}

static void comp_add_if_prefix(CompBuilder *b, const char *cand, const char *prefix,
                               bool icase, bool is_dir, bool add_space) {
    if (!cand || !cand[0] || !prefix) return;
    usize plen = psh_strlen(prefix);
    bool match = (plen == 0) || (icase ? (psh_strncasecmp(cand, prefix, plen) == 0)
                                       : (psh_strncmp(cand, prefix, plen) == 0));
    if (match) {
        comp_add(b, cand, is_dir, add_space);
    }
}

static void comp_finalize(CompBuilder *b, char active_quote) {
    PshCompleteResult *r = b->res;
    r->common[0] = 0;
    r->suffix_char = 0;
    if (r->count == 0) return;

    psh_copy_lim(r->common, r->prefix_dir, sizeof(r->common));
    psh_cat_lim(r->common, b->common_name, sizeof(r->common));

    if (r->total == 1 && r->count == 1) {
        if (r->items[0].is_dir) {
            r->suffix_char = '/';
        } else if (r->is_var && b->brace_var) {
            r->suffix_char = '}';
        } else if (r->items[0].add_space && active_quote == 0) {
            r->suffix_char = ' ';
        }
    }
}

/* ==================== Helpers ==================== */

static bool is_redir_op(const char *tok) {
    return psh_strcmp(tok, "<") == 0 ||
           psh_strcmp(tok, ">") == 0 ||
           psh_strcmp(tok, ">>") == 0 ||
           psh_strcmp(tok, "2>") == 0 ||
           psh_strcmp(tok, "2>>") == 0 ||
           psh_strcmp(tok, "&>") == 0 ||
           psh_strcmp(tok, "1>") == 0 ||
           psh_strcmp(tok, "1>>") == 0;
}

static usize redir_prefix_len(const char *s) {
    if (!s || !s[0]) return 0;
    if ((s[0] == '2' || s[0] == '1') && s[1] == '>') {
        return (s[2] == '>') ? 3U : 2U;
    }
    if (s[0] == '&' && s[1] == '>') return 2U;
    if (s[0] == '>' && s[1] == '>') return 2U;
    if (s[0] == '>' || s[0] == '<') return 1U;
    return 0;
}

static bool is_cmd_intro_keyword(const char *tok) {
    return psh_strcmp(tok, "then") == 0 ||
           psh_strcmp(tok, "do") == 0 ||
           psh_strcmp(tok, "else") == 0 ||
           psh_strcmp(tok, "elif") == 0 ||
           psh_strcmp(tok, "!") == 0;
}

static bool is_var_assignment_prefix(const char *tok, usize *eq_off) {
    if (!tok || !psh_is_name_start(tok[0])) return false;
    usize i = 1;
    while (tok[i] && psh_is_name_char(tok[i])) i++;
    if (tok[i] == '=') {
        if (eq_off) *eq_off = i;
        return true;
    }
    return false;
}

static bool is_cmd_prefix_builtin(const char *cmd) {
    return psh_strcmp(cmd, "which") == 0 ||
           psh_strcmp(cmd, "type") == 0 ||
           psh_strcmp(cmd, "command") == 0 ||
           psh_strcmp(cmd, "time") == 0;
}

/* ==================== Domain Completers ==================== */

static void complete_vars(CompBuilder *b, const PosixShell *sh, const char *prefix, bool add_space) {
    comp_add_if_prefix(b, "PWD", prefix, false, false, add_space);
    comp_add_if_prefix(b, "OLDPWD", prefix, false, false, add_space);
    for (u32 i = 0; i < PSH_MAX_VARS; i++) {
        if (sh->vars[i].used) {
            comp_add_if_prefix(b, sh->vars[i].name, prefix, false, false, add_space);
        }
    }
}

static void complete_aliases(CompBuilder *b, const PosixShell *sh, const char *prefix, bool add_space) {
    for (u32 i = 0; i < PSH_MAX_ALIASES; i++) {
        if (sh->aliases[i].used) {
            comp_add_if_prefix(b, sh->aliases[i].name, prefix, false, false, add_space);
        }
    }
}

static void complete_timezones(CompBuilder *b, const char *prefix) {
    const OliveTzEntry *tbl = olive_tz_table();
    usize cnt = olive_tz_count();
    for (usize i = 0; i < cnt; i++) {
        if (!prefix[0] || olive_tz_starts_ci(tbl[i].name, prefix)) {
            comp_add(b, tbl[i].name, false, true);
        }
    }
}

static void complete_commands(CompBuilder *b, const PosixShell *sh, const char *prefix) {
    static const char *const k_keywords[] = {
        "if", "then", "elif", "else", "fi",
        "for", "in", "do", "done",
        "while", "until", "case", "esac",
        NULL
    };
    const char *const *builtins = psh_builtin_list();
    if (builtins) {
        for (int i = 0; builtins[i]; i++) {
            const char *bn = builtins[i];
            if (!prefix[0] &&
                (psh_strcmp(bn, ":") == 0 || psh_strcmp(bn, "[") == 0 || psh_strcmp(bn, ".") == 0)) {
                continue;
            }
            comp_add_if_prefix(b, bn, prefix, false, false, true);
        }
    }
    for (int i = 0; k_keywords[i]; i++) {
        comp_add_if_prefix(b, k_keywords[i], prefix, false, false, true);
    }
    complete_aliases(b, sh, prefix, true);
    for (u32 i = 0; i < PSH_MAX_FUNCS; i++) {
        if (sh->funcs[i].used) {
            comp_add_if_prefix(b, sh->funcs[i].name, prefix, false, false, true);
        }
    }
    if (sh->ops.native_cmds) {
        for (int i = 0; sh->ops.native_cmds[i]; i++) {
            comp_add_if_prefix(b, sh->ops.native_cmds[i], prefix, false, false, true);
        }
    }
}

static void complete_man_topics(CompBuilder *b, PosixShell *sh, const char *prefix, u8 section) {
    usize cnt = man_page_count();
    for (usize i = 0; i < cnt; i++) {
        const ManPage *pg = man_page_at(i);
        if (!pg) continue;
        if (section != 0 && pg->section != section) continue;
        comp_add_if_prefix(b, pg->name, prefix, true, false, true);
        if (pg->aliases && pg->aliases[0]) {
            const char *p = pg->aliases;
            while (*p) {
                while (*p == ' ') p++;
                if (!*p) break;
                char al[PSH_COMP_NAME_MAX];
                usize ai = 0;
                while (*p && *p != ' ' && ai + 1 < sizeof(al)) al[ai++] = *p++;
                while (*p && *p != ' ') p++;
                al[ai] = 0;
                comp_add_if_prefix(b, al, prefix, true, false, true);
            }
        }
    }

    /* Include custom RAMFS man pages in /etc/man if present */
    i32 n = psh_vfs_list_dir(sh, "/etc/man", sh->vfs_list_cache, PSH_MAX_STOR_ENTS);
    for (i32 i = 0; i < n; i++) {
        if (sh->vfs_list_cache[i].is_dir) continue;
        comp_add_if_prefix(b, sh->vfs_list_cache[i].name, prefix, true, false, true);
    }
}

static void complete_path(CompBuilder *b, PosixShell *sh, const char *tok, bool dirs_only) {
    PshCompleteResult *r = b->res;
    r->is_path = true;
    r->prefix_dir[0] = 0;

    if (psh_strcmp(tok, "~") == 0 || psh_strcmp(tok, "..") == 0) {
        comp_add(b, tok, true, false);
        return;
    }

    /* Split at the last '/' into directory prefix and basename prefix */
    usize len = psh_strlen(tok);
    i32 last_slash = -1;
    for (usize i = 0; i < len; i++) {
        if (tok[i] == '/') last_slash = (i32)i;
    }

    char dir_part[PSH_MAX_PATH];
    const char *base_part = tok;
    if (last_slash >= 0) {
        usize dlen = (usize)last_slash + 1;
        if (dlen >= sizeof(dir_part)) dlen = sizeof(dir_part) - 1;
        psh_memcpy(dir_part, tok, dlen);
        dir_part[dlen] = 0;
        psh_copy_lim(r->prefix_dir, dir_part, sizeof(r->prefix_dir));
        base_part = tok + last_slash + 1;
    } else {
        dir_part[0] = 0;
    }

    char abs_dir[PSH_MAX_PATH];
    if (dir_part[0] == 0) {
        psh_copy_lim(abs_dir, sh->cwd, sizeof(abs_dir));
    } else {
        psh_resolve_path(sh, dir_part, abs_dir, sizeof(abs_dir));
    }

    bool mnt_icase = psh_is_mnt_path(abs_dir, NULL, NULL);
    i32 n = psh_vfs_list_dir(sh, abs_dir, sh->vfs_list_cache, PSH_MAX_STOR_ENTS);
    if (n <= 0) return;

    bool show_dot = (base_part[0] == '.');
    for (i32 i = 0; i < n; i++) {
        const PshVfsEntry *e = &sh->vfs_list_cache[i];
        if (e->name[0] == '.' && !show_dot) continue;
        if (dirs_only && !e->is_dir) continue;
        comp_add_if_prefix(b, e->name, base_part, mnt_icase, e->is_dir, !e->is_dir);
    }
}

/* ==================== Context Tokenizer & Main Entry ==================== */

typedef struct {
    char  cmd[PSH_MAX_PATH];
    char  tok1[PSH_MAX_PATH];
    char  prev[PSH_MAX_PATH];
    char  active[PSH_MAX_PATH];
    usize active_start;
    usize active_inner_start;
    char  active_quote;
    bool  active_open;
    bool  prev_was_redir;
    int   arg_idx; /* index of the token currently being completed (0 = command) */
} CompContext;

static void comp_ctx_reset_seg(CompContext *ctx) {
    ctx->cmd[0] = 0;
    ctx->tok1[0] = 0;
    ctx->prev[0] = 0;
    ctx->active[0] = 0;
    ctx->active_start = 0;
    ctx->active_inner_start = 0;
    ctx->active_quote = 0;
    ctx->active_open = false;
    ctx->prev_was_redir = false;
    ctx->arg_idx = 0;
}

static void comp_ctx_commit_tok(CompContext *ctx, const char *tok) {
    if (!tok[0]) return;

    if (is_redir_op(tok)) {
        ctx->prev_was_redir = true;
        psh_copy_lim(ctx->prev, tok, sizeof(ctx->prev));
        return;
    }

    if (ctx->prev_was_redir) {
        ctx->prev_was_redir = false;
        psh_copy_lim(ctx->prev, tok, sizeof(ctx->prev));
        return;
    }

    if (ctx->arg_idx == 0) {
        if (is_cmd_intro_keyword(tok)) {
            comp_ctx_reset_seg(ctx);
            return;
        }
        usize eq_off = 0;
        if (is_var_assignment_prefix(tok, &eq_off)) {
            /* Leading NAME=VAL assignment does not advance command position */
            return;
        }
        psh_copy_lim(ctx->cmd, tok, sizeof(ctx->cmd));
    } else if (ctx->arg_idx == 1) {
        psh_copy_lim(ctx->tok1, tok, sizeof(ctx->tok1));
    }

    psh_copy_lim(ctx->prev, tok, sizeof(ctx->prev));
    ctx->arg_idx++;
}

static void comp_parse_context(const char *line, usize cursor, CompContext *ctx) {
    psh_memset(ctx, 0, sizeof(*ctx));
    char cur_tok[PSH_MAX_PATH];
    usize cur_len = 0;
    usize cur_start = 0;
    usize cur_inner = 0;
    char quote = 0;
    bool in_tok = false;
    bool pending_redir_word = false;

    for (usize i = 0; i < cursor; i++) {
        char ch = line[i];

        if (ch == '\\' && quote != '\'') {
            if (!in_tok) {
                in_tok = true;
                cur_start = i;
                cur_inner = i;
                cur_len = 0;
            }
            if (i + 1 < cursor) {
                i++;
                if (cur_len + 1 < sizeof(cur_tok)) cur_tok[cur_len++] = line[i];
            }
            continue;
        }

        if (quote != 0) {
            if (ch == '$' && quote == '"' && i + 1 < cursor && line[i + 1] == '(') {
                /* Enter command substitution sub-segment */
                comp_ctx_reset_seg(ctx);
                in_tok = false;
                cur_len = 0;
                pending_redir_word = false;
                quote = 0;
                i++;
                continue;
            }
            if (ch == quote) {
                quote = 0;
                continue;
            }
            if (cur_len + 1 < sizeof(cur_tok)) cur_tok[cur_len++] = ch;
            continue;
        }

        /* Unquoted command separators start a fresh command segment */
        if (ch == ';' || ch == '|' || ch == '(' || ch == '`' || ch == '\n') {
            if (in_tok) {
                cur_tok[cur_len] = 0;
                comp_ctx_commit_tok(ctx, cur_tok);
                in_tok = false;
                cur_len = 0;
            }
            comp_ctx_reset_seg(ctx);
            pending_redir_word = false;
            continue;
        }

        if (ch == '&') {
            if (i + 1 < cursor && line[i + 1] == '&') {
                if (in_tok) {
                    cur_tok[cur_len] = 0;
                    comp_ctx_commit_tok(ctx, cur_tok);
                    in_tok = false;
                    cur_len = 0;
                }
                comp_ctx_reset_seg(ctx);
                pending_redir_word = false;
                i++;
                continue;
            }
            if (i + 1 < cursor && line[i + 1] == '>') {
                if (in_tok) {
                    cur_tok[cur_len] = 0;
                    comp_ctx_commit_tok(ctx, cur_tok);
                    in_tok = false;
                    cur_len = 0;
                }
                comp_ctx_commit_tok(ctx, "&>");
                pending_redir_word = true;
                i++;
                continue;
            }
            if (in_tok) {
                cur_tok[cur_len] = 0;
                comp_ctx_commit_tok(ctx, cur_tok);
                in_tok = false;
                cur_len = 0;
            }
            comp_ctx_reset_seg(ctx);
            pending_redir_word = false;
            continue;
        }

        if (ch == '$' && i + 1 < cursor && line[i + 1] == '(') {
            if (in_tok) {
                cur_tok[cur_len] = 0;
                comp_ctx_commit_tok(ctx, cur_tok);
                in_tok = false;
                cur_len = 0;
            }
            comp_ctx_reset_seg(ctx);
            pending_redir_word = false;
            i++;
            continue;
        }

        if (ch == ' ' || ch == '\t') {
            if (in_tok) {
                cur_tok[cur_len] = 0;
                comp_ctx_commit_tok(ctx, cur_tok);
                pending_redir_word = ctx->prev_was_redir;
                in_tok = false;
                cur_len = 0;
            }
            continue;
        }

        if (ch == '\'' || ch == '"') {
            if (!in_tok) {
                in_tok = true;
                cur_start = i;
                cur_inner = i + 1;
                cur_len = 0;
            }
            quote = ch;
            continue;
        }

        if (!in_tok) {
            in_tok = true;
            cur_start = i;
            cur_inner = i;
            cur_len = 0;
        }
        if (cur_len + 1 < sizeof(cur_tok)) cur_tok[cur_len++] = ch;
    }

    if (in_tok) {
        cur_tok[cur_len] = 0;
        psh_copy_lim(ctx->active, cur_tok, sizeof(ctx->active));
        ctx->active_start = cur_start;
        ctx->active_inner_start = cur_inner;
        ctx->active_quote = quote;
        ctx->active_open = true;
    } else {
        ctx->active[0] = 0;
        ctx->active_start = cursor;
        ctx->active_inner_start = cursor;
        ctx->active_quote = 0;
        ctx->active_open = false;
        ctx->prev_was_redir = pending_redir_word;
    }
}

void psh_complete(PosixShell *sh, const char *line, usize cursor, PshCompleteResult *out) {
    if (!out) return;
    psh_memset(out, 0, sizeof(*out));
    if (!sh || !line) return;

    usize slen = psh_strlen(line);
    if (slen > COMP_LINE_MAX) slen = COMP_LINE_MAX;
    if (cursor > slen) cursor = slen;

    CompContext ctx;
    comp_parse_context(line, cursor, &ctx);

    /* Never autocomplete anything in the `wifi connect <ssid> <password>` slot */
    if (psh_strcmp(ctx.cmd, "wifi") == 0 &&
        psh_strcmp(ctx.tok1, "connect") == 0 &&
        ctx.arg_idx >= 3) {
        out->replace_start = cursor;
        out->replace_end = cursor;
        return;
    }

    CompBuilder b;
    psh_memset(&b, 0, sizeof(b));
    b.res = out;

    const char *tok = ctx.active;
    out->replace_start = ctx.active_inner_start;
    out->replace_end = cursor;

    /* 1. Variable completion ($VAR / ${VAR) outside single quotes */
    if (ctx.active_quote != '\'' && ctx.active_open) {
        i32 last_dollar = -1;
        for (usize i = 0; i < cursor - ctx.active_start; i++) {
            usize li = ctx.active_start + i;
            if (line[li] == '$' && (li == 0 || line[li - 1] != '\\')) {
                last_dollar = (i32)li;
            }
        }
        if (last_dollar >= 0) {
            usize vs = (usize)last_dollar + 1;
            bool brace = false;
            if (vs < cursor && line[vs] == '{') {
                brace = true;
                vs++;
            }
            bool valid_var_tail = true;
            for (usize p = vs; p < cursor; p++) {
                if (p == vs) {
                    if (!psh_is_name_start(line[p])) { valid_var_tail = false; break; }
                } else {
                    if (!psh_is_name_char(line[p])) { valid_var_tail = false; break; }
                }
            }
            if (valid_var_tail) {
                char vpfx[PSH_VAR_NAME_MAX];
                usize vlen = cursor - vs;
                if (vlen >= sizeof(vpfx)) vlen = sizeof(vpfx) - 1;
                if (vlen > 0) psh_memcpy(vpfx, line + vs, vlen);
                vpfx[vlen] = 0;
                out->replace_start = vs;
                out->replace_end = cursor;
                out->is_var = true;
                b.brace_var = brace;
                complete_vars(&b, sh, vpfx, !brace);
                comp_finalize(&b, ctx.active_quote);
                return;
            }
        }
    }

    /* 2. Attached or preceding redirection target */
    bool is_redir = ctx.prev_was_redir;
    if (ctx.active_open && !is_redir) {
        usize rlen = redir_prefix_len(tok);
        if (rlen > 0 && ctx.active_quote == 0) {
            is_redir = true;
            tok += rlen;
            out->replace_start = ctx.active_start + rlen;
        }
    }
    if (is_redir) {
        complete_path(&b, sh, tok, false);
        comp_finalize(&b, ctx.active_quote);
        return;
    }

    /* 3. Leading NAME=VALUE assignment in command position */
    if (ctx.arg_idx == 0 && ctx.active_open) {
        usize eq_off = 0;
        if (is_var_assignment_prefix(tok, &eq_off)) {
            const char *val = tok + eq_off + 1;
            if (eq_off == 2 && tok[0] == 'T' && tok[1] == 'Z') {
                out->replace_start = ctx.active_inner_start + eq_off + 1;
                complete_timezones(&b, val);
                comp_finalize(&b, ctx.active_quote);
                return;
            }
            if (val[0] == '/' || val[0] == '~' ||
                (val[0] == '.' && (val[1] == '/' || (val[1] == '.' && val[2] == '/')))) {
                out->replace_start = ctx.active_inner_start + eq_off + 1;
                complete_path(&b, sh, val, false);
                comp_finalize(&b, ctx.active_quote);
                return;
            }
        }
    }

    /* 4. Command position (or command-wrapper argument) */
    bool in_cmd_pos = (ctx.arg_idx == 0) ||
                      (ctx.arg_idx == 1 && is_cmd_prefix_builtin(ctx.cmd)) ||
                      (ctx.arg_idx == 2 && psh_strcmp(ctx.cmd, "command") == 0 && psh_strcmp(ctx.prev, "-v") == 0);
    if (in_cmd_pos) {
        bool has_slash = false;
        for (usize i = 0; tok[i]; i++) {
            if (tok[i] == '/' || (i == 0 && tok[i] == '~')) { has_slash = true; break; }
        }
        if (has_slash) {
            complete_path(&b, sh, tok, false);
        } else {
            complete_commands(&b, sh, tok);
        }
        comp_finalize(&b, ctx.active_quote);
        return;
    }

    /* 5. Built-in argument specializations */
    if ((psh_strcmp(ctx.cmd, "cd") == 0 || psh_strcmp(ctx.cmd, "rmdir") == 0) && tok[0] != '-') {
        complete_path(&b, sh, tok, true);
        comp_finalize(&b, ctx.active_quote);
        return;
    }

    if (psh_strcmp(ctx.cmd, "clip") == 0 && ctx.arg_idx == 1) {
        static const char *const k_clip_subs[] = {
            "get", "set", "list", "select", "pin", "delete", "clear", "info", NULL
        };
        for (int i = 0; k_clip_subs[i]; i++) {
            comp_add_if_prefix(&b, k_clip_subs[i], tok, false, false, true);
        }
        comp_finalize(&b, ctx.active_quote);
        return;
    }

    if (psh_strcmp(ctx.cmd, "timedatectl") == 0 || psh_strcmp(ctx.cmd, "tz") == 0) {
        if (ctx.arg_idx == 1) {
            static const char *const k_td_subs[] = {
                "status", "list-timezones", "set-timezone", "set-time", NULL
            };
            for (int i = 0; k_td_subs[i]; i++) {
                comp_add_if_prefix(&b, k_td_subs[i], tok, false, false, true);
            }
            comp_finalize(&b, ctx.active_quote);
            return;
        }
        if (ctx.arg_idx == 2 &&
            (psh_strcmp(ctx.prev, "set-timezone") == 0 || psh_strcmp(ctx.prev, "set") == 0)) {
            complete_timezones(&b, tok);
            comp_finalize(&b, ctx.active_quote);
            return;
        }
    }

    if (psh_strcmp(ctx.cmd, "man") == 0 || psh_strcmp(ctx.cmd, "whatis") == 0) {
        if (ctx.arg_idx == 1) {
            complete_man_topics(&b, sh, tok, 0);
            comp_finalize(&b, ctx.active_quote);
            return;
        }
        if (ctx.arg_idx == 2) {
            u8 sec = 0;
            bool want_man = false;
            if (ctx.prev[0] >= '1' && ctx.prev[0] <= '9' && ctx.prev[1] == 0) {
                sec = (u8)(ctx.prev[0] - '0');
                want_man = true;
            } else if (psh_strcmp(ctx.prev, "-f") == 0 || psh_strcmp(ctx.prev, "-w") == 0) {
                want_man = true;
            }
            if (want_man) {
                complete_man_topics(&b, sh, tok, sec);
                comp_finalize(&b, ctx.active_quote);
                return;
            }
        }
    }

    if (psh_strcmp(ctx.cmd, "unalias") == 0 && tok[0] != '-') {
        complete_aliases(&b, sh, tok, true);
        comp_finalize(&b, ctx.active_quote);
        return;
    }

    if ((psh_strcmp(ctx.cmd, "unset") == 0 || psh_strcmp(ctx.cmd, "export") == 0) && tok[0] != '-') {
        complete_vars(&b, sh, tok, true);
        comp_finalize(&b, ctx.active_quote);
        return;
    }

    /* 6. Host-specific native argument completion */
    if (sh->ops.native_complete) {
        bool owned = sh->ops.native_complete(sh->ops.ctx, ctx.cmd, ctx.arg_idx,
                                             ctx.prev, tok, comp_add_cb, &b);
        if (owned || out->count > 0) {
            comp_finalize(&b, ctx.active_quote);
            return;
        }
    }

    /* 7. Default fallback: unified VFS file/directory path completion */
    complete_path(&b, sh, tok, false);
    comp_finalize(&b, ctx.active_quote);
}

PshCompAction psh_complete_apply(const PshCompleteResult *res, char *buf, usize cap,
                                 usize *len, usize *cursor) {
    if (!res || !buf || !len || !cursor || cap == 0) return PSH_COMP_NONE;
    if (res->count == 0) return PSH_COMP_NONE;
    if (*len >= cap || res->replace_start > res->replace_end || res->replace_end > *len) {
        return PSH_COMP_NONE;
    }

    char rep[PSH_MAX_PATH + 2];
    psh_copy_lim(rep, res->common, PSH_MAX_PATH);
    usize rep_len = psh_strlen(rep);

    bool unique = (res->count == 1 && res->total == 1);
    if (unique && res->suffix_char != 0) {
        if (buf[res->replace_end] != res->suffix_char && rep_len + 1 < sizeof(rep)) {
            rep[rep_len++] = res->suffix_char;
            rep[rep_len] = 0;
        }
    }

    usize old_span = res->replace_end - res->replace_start;
    if (!unique) {
        bool same = (rep_len == old_span) &&
                    (old_span == 0 || psh_strncmp(buf + res->replace_start, rep, old_span) == 0);
        if (same) return PSH_COMP_LIST;
    }

    usize tail_len = *len - res->replace_end;
    usize max_rep = (cap - 1 > res->replace_start + tail_len)
                        ? (cap - 1 - res->replace_start - tail_len)
                        : 0;
    if (rep_len > max_rep) rep_len = max_rep;

    usize new_len = res->replace_start + rep_len + tail_len;
    if (new_len >= cap) return PSH_COMP_NONE;

    usize dst_tail = res->replace_start + rep_len;
    if (dst_tail > res->replace_end) {
        for (usize i = tail_len; i > 0; i--) {
            buf[dst_tail + i - 1] = buf[res->replace_end + i - 1];
        }
    } else if (dst_tail < res->replace_end) {
        for (usize i = 0; i < tail_len; i++) {
            buf[dst_tail + i] = buf[res->replace_end + i];
        }
    }
    if (rep_len > 0) {
        psh_memcpy(buf + res->replace_start, rep, rep_len);
    }
    buf[new_len] = 0;
    *len = new_len;
    *cursor = res->replace_start + rep_len;

    return unique ? PSH_COMP_UNIQUE : PSH_COMP_EXTENDED;
}

void psh_complete_format_list(const PshCompleteResult *res, usize cols, PshBuf *out) {
    if (!out) return;
    psh_buf_reset(out);
    if (!res || res->count == 0) return;

    usize max_w = 0;
    for (u32 i = 0; i < res->count; i++) {
        usize w = psh_strlen(res->items[i].text) + (res->items[i].is_dir ? 1U : 0U);
        if (w > max_w) max_w = w;
    }
    usize col_w = max_w + 2U;
    usize num_cols = (cols > 2U && col_w > 0U) ? ((cols - 2U) / col_w) : 1U;
    if (num_cols == 0U) num_cols = 1U;

    for (u32 i = 0; i < res->count; i++) {
        u32 col = i % (u32)num_cols;
        if (col == 0) psh_buf_puts(out, "  ");
        psh_buf_puts(out, res->items[i].text);
        if (res->items[i].is_dir) psh_buf_putc(out, '/');
        bool last_in_row = (col + 1 == (u32)num_cols) || (i + 1 == res->count);
        if (last_in_row) {
            psh_buf_putc(out, '\n');
        } else {
            usize w = psh_strlen(res->items[i].text) + (res->items[i].is_dir ? 1U : 0U);
            for (usize p = w; p < col_w; p++) psh_buf_putc(out, ' ');
        }
    }

    if (res->total > res->count) {
        psh_buf_puts(out, "  ... (+");
        psh_buf_put_u64(out, (u64)(res->total - res->count));
        psh_buf_puts(out, " more)\n");
    }
}
