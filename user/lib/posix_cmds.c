#include "posix_sh.h"
#include "man_pages.h"
#include "vi_editor.h"
#include "occ.h"

/* Freestanding pure-integer POSIX builtins & core utilities.
 * Zero libc, zero malloc, zero float/SSE, zero unsafe C APIs. */

/* ==================== Local Shared Helpers ==================== */

static bool read_file_or_stdin(PosixShell *sh, const char *arg,
                               const PshBuf *in, PshBuf *dst, PshBuf *err, const char *cmd) {
    if (!arg || psh_strcmp(arg, "-") == 0) {
        if (in) psh_buf_copy(dst, in);
        else psh_buf_reset(dst);
        return true;
    }
    char abs_p[PSH_MAX_PATH];
    psh_resolve_path(sh, arg, abs_p, sizeof(abs_p));
    psh_buf_reset(dst);
    i64 got = psh_vfs_read(sh, abs_p, dst->data, PSH_IO_CAP);
    if (got < 0) {
        psh_buf_puts(err, cmd); psh_buf_puts(err, ": ");
        psh_buf_puts(err, arg);
        psh_buf_puts(err, got == OLIVE_ERR_ACCESS ? ": Permission denied\n" : ": No such file or directory\n");
        return false;
    }
    dst->len = (usize)got;
    return true;
}

static bool split_line_at(const char *s, usize len, usize *pos,
                          const char **ls, usize *ll, bool *had_nl) {
    if (*pos >= len) return false;
    usize start = *pos;
    usize p = start;
    while (p < len && s[p] != '\n') p++;
    *ls = s + start;
    *ll = p - start;
    if (p < len && s[p] == '\n') { *had_nl = true; *pos = p + 1; }
    else { *had_nl = false; *pos = p; }
    return true;
}

static void put_pad_u64(PshBuf *out, u64 v, int width, bool right) {
    char tmp[24];
    usize n = psh_fmt_u64(tmp, sizeof(tmp), v);
    if (right) {
        for (int i = (int)n; i < width; i++) psh_buf_putc(out, ' ');
    }
    psh_buf_putn(out, tmp, n);
    if (!right) {
        for (int i = (int)n; i < width; i++) psh_buf_putc(out, ' ');
    }
}

static void put_pad_str(PshBuf *out, const char *s, int width, bool right) {
    usize n = psh_strlen(s);
    if (right) {
        for (int i = (int)n; i < width; i++) psh_buf_putc(out, ' ');
    }
    psh_buf_putn(out, s, n);
    if (!right) {
        for (int i = (int)n; i < width; i++) psh_buf_putc(out, ' ');
    }
}

/* ==================== Builtins ==================== */

static i32 cmd_echo(int argc, char **argv, PshBuf *out) {
    bool no_nl = false, esc = false;
    int i = 1;
    while (i < argc && argv[i][0] == '-' && argv[i][1] != 0) {
        bool valid = true;
        bool t_n = no_nl, t_e = esc;
        for (int j = 1; argv[i][j]; j++) {
            char c = argv[i][j];
            if (c == 'n') t_n = true;
            else if (c == 'e') t_e = true;
            else if (c == 'E') t_e = false;
            else { valid = false; break; }
        }
        if (!valid) break;
        no_nl = t_n; esc = t_e; i++;
    }
    for (; i < argc; i++) {
        const char *s = argv[i];
        while (*s) {
            if (esc && *s == '\\' && s[1]) {
                s++;
                if (*s == 'n') psh_buf_putc(out, '\n');
                else if (*s == 'r') psh_buf_putc(out, '\r');
                else if (*s == 't') psh_buf_putc(out, '\t');
                else if (*s == 'a') psh_buf_putc(out, '\a');
                else if (*s == 'b') psh_buf_putc(out, '\b');
                else if (*s == 'f') psh_buf_putc(out, '\f');
                else if (*s == 'v') psh_buf_putc(out, '\v');
                else if (*s == '\\') psh_buf_putc(out, '\\');
                else if (*s == 'c') return 0;
                else if (*s == 'e') psh_buf_putc(out, 0x1B);
                else if (*s == 'x' && psh_isxdigit(s[1])) {
                    u64 v = 0; s++;
                    for (int k = 0; k < 2 && psh_isxdigit(*s); k++, s++) {
                        u32 d = psh_isdigit(*s) ? (u32)(*s - '0') : (u32)(psh_tolower(*s) - 'a' + 10);
                        v = (v << 4) | d;
                    }
                    psh_buf_putc(out, (char)v);
                    continue;
                } else if (*s == '0') {
                    u64 v = 0; s++;
                    for (int k = 0; k < 3 && *s >= '0' && *s <= '7'; k++, s++) {
                        v = (v << 3) | (u64)(*s - '0');
                    }
                    psh_buf_putc(out, (char)v);
                    continue;
                } else {
                    psh_buf_putc(out, '\\');
                    psh_buf_putc(out, *s);
                }
                s++;
            } else {
                psh_buf_putc(out, *s++);
            }
        }
        if (i + 1 < argc) psh_buf_putc(out, ' ');
    }
    if (!no_nl) psh_buf_putc(out, '\n');
    return 0;
}

static i32 cmd_printf(int argc, char **argv, PshBuf *out, PshBuf *err) {
    if (argc < 2) { psh_buf_puts(err, "usage: printf <format> [args...]\n"); return 2; }
    const char *fmt = argv[1];
    int ai = 2;
    for (int pass = 0; pass < 64; pass++) {
        int start_ai = ai;
        const char *p = fmt;
        while (*p) {
            if (*p == '\\' && p[1]) {
                p++;
                if (*p == 'n') psh_buf_putc(out, '\n');
                else if (*p == 'r') psh_buf_putc(out, '\r');
                else if (*p == 't') psh_buf_putc(out, '\t');
                else if (*p == '\\') psh_buf_putc(out, '\\');
                else if (*p == '"') psh_buf_putc(out, '"');
                else if (*p == '\'') psh_buf_putc(out, '\'');
                else if (*p == 'e') psh_buf_putc(out, 0x1B);
                else if (*p == 'b') psh_buf_putc(out, '\b');
                else if (*p == '0') {
                    u64 v = 0; p++;
                    for (int k = 0; k < 3 && *p >= '0' && *p <= '7'; k++, p++) v = (v << 3) | (u64)(*p - '0');
                    psh_buf_putc(out, (char)v);
                    continue;
                } else if (*p == 'x' && psh_isxdigit(p[1])) {
                    u64 v = 0; p++;
                    for (int k = 0; k < 2 && psh_isxdigit(*p); k++, p++) {
                        u32 d = psh_isdigit(*p) ? (u32)(*p - '0') : (u32)(psh_tolower(*p) - 'a' + 10);
                        v = (v << 4) | d;
                    }
                    psh_buf_putc(out, (char)v);
                    continue;
                } else psh_buf_putc(out, *p);
                p++;
                continue;
            }
            if (*p == '%' && p[1]) {
                p++;
                if (*p == '%') { psh_buf_putc(out, '%'); p++; continue; }
                bool left = false, zpad = false;
                while (*p == '-' || *p == '0' || *p == '+' || *p == ' ') {
                    if (*p == '-') left = true;
                    if (*p == '0') zpad = true;
                    p++;
                }
                int width = 0;
                while (psh_isdigit(*p)) { if (width < 128) width = width * 10 + (*p - '0'); p++; }
                if (width > 128) width = 128;
                int prec = -1;
                if (*p == '.') {
                    p++; prec = 0;
                    while (psh_isdigit(*p)) { if (prec < 128) prec = prec * 10 + (*p - '0'); p++; }
                    if (prec > 128) prec = 128;
                }
                if (*p == 'l' || *p == 'z' || *p == 'h') p++;
                char sp = *p ? *p++ : 0;
                const char *arg = (ai < argc) ? argv[ai++] : "";
                char tmp[128]; tmp[0] = 0;
                if (sp == 's') {
                    usize n = psh_strlen(arg);
                    if (prec >= 0 && (usize)prec < n) n = (usize)prec;
                    if (n >= sizeof(tmp)) n = sizeof(tmp) - 1;
                    psh_memcpy(tmp, arg, n); tmp[n] = 0;
                } else if (sp == 'c') {
                    tmp[0] = arg[0] ? arg[0] : ' '; tmp[1] = 0;
                } else if (sp == 'd' || sp == 'i') {
                    i64 v = 0; psh_parse_i64(arg, &v);
                    psh_fmt_i64(tmp, sizeof(tmp), v);
                } else if (sp == 'u') {
                    u64 v = 0; psh_parse_u64_base(arg, 10, &v);
                    psh_fmt_u64(tmp, sizeof(tmp), v);
                } else if (sp == 'x' || sp == 'X') {
                    u64 v = 0; psh_parse_u64_base(arg, 0, &v);
                    psh_fmt_hex(tmp, sizeof(tmp), v, 0, sp == 'X');
                } else if (sp == 'o') {
                    u64 v = 0; psh_parse_u64_base(arg, 0, &v);
                    psh_fmt_oct(tmp, sizeof(tmp), v, 0);
                } else {
                    tmp[0] = '%'; tmp[1] = sp; tmp[2] = 0;
                }
                int tl = (int)psh_strlen(tmp);
                bool neg_zpad = (!left && zpad && (sp == 'd' || sp == 'i') && tmp[0] == '-' && width > tl);
                if (neg_zpad) {
                    psh_buf_putc(out, '-');
                    for (int k = tl; k < width; k++) psh_buf_putc(out, '0');
                    psh_buf_puts(out, tmp + 1);
                } else {
                    if (!left && width > tl) {
                        char pad = (zpad && sp != 's' && sp != 'c') ? '0' : ' ';
                        for (int k = tl; k < width; k++) psh_buf_putc(out, pad);
                    }
                    psh_buf_puts(out, tmp);
                }
                if (left && width > tl) {
                    for (int k = tl; k < width; k++) psh_buf_putc(out, ' ');
                }
                continue;
            }
            psh_buf_putc(out, *p++);
        }
        if (ai >= argc || ai == start_ai) break;
    }
    return 0;
}

static i32 cmd_cd(PosixShell *sh, int argc, char **argv, PshBuf *out, PshBuf *err) {
    const char *target = (argc < 2 || !argv[1][0]) ? psh_var_get(sh, "HOME") : argv[1];
    bool print_dir = false;
    if (psh_strcmp(target, "-") == 0) {
        target = sh->oldpwd[0] ? sh->oldpwd : "/";
        print_dir = true;
    }
    if (!target[0]) target = "/";
    char abs_p[PSH_MAX_PATH];
    psh_resolve_path(sh, target, abs_p, sizeof(abs_p));
    PshVfsEntry st;
    if (!psh_vfs_stat(sh, abs_p, &st)) {
        psh_buf_puts(err, "cd: "); psh_buf_puts(err, target); psh_buf_puts(err, ": No such file or directory\n");
        return 1;
    }
    if (!st.is_dir) {
        psh_buf_puts(err, "cd: "); psh_buf_puts(err, target); psh_buf_puts(err, ": Not a directory\n");
        return 1;
    }
    psh_copy_lim(sh->oldpwd, sh->cwd, sizeof(sh->oldpwd));
    psh_copy_lim(sh->cwd, abs_p, sizeof(sh->cwd));
    if (print_dir) { psh_buf_puts(out, sh->cwd); psh_buf_putc(out, '\n'); }
    return 0;
}

static i32 cmd_export(PosixShell *sh, int argc, char **argv, PshBuf *out) {
    if (argc == 1 || (argc == 2 && psh_strcmp(argv[1], "-p") == 0)) {
        for (u32 i = 0; i < PSH_MAX_VARS; i++) {
            if (sh->vars[i].used && (sh->vars[i].flags & PSH_VAR_EXPORT)) {
                psh_buf_puts(out, "export ");
                psh_buf_puts(out, sh->vars[i].name);
                psh_buf_puts(out, "=\"");
                psh_buf_puts(out, sh->vars[i].val);
                psh_buf_puts(out, "\"\n");
            }
        }
        return 0;
    }
    for (int i = 1; i < argc; i++) {
        if (psh_strcmp(argv[i], "-p") == 0) continue;
        const char *eq = argv[i];
        while (*eq && *eq != '=') eq++;
        if (*eq == '=') {
            char name[PSH_VAR_NAME_MAX];
            usize n = (usize)(eq - argv[i]);
            if (n >= sizeof(name)) n = sizeof(name) - 1;
            psh_memcpy(name, argv[i], n); name[n] = 0;
            psh_var_set(sh, name, eq + 1, PSH_VAR_EXPORT);
        } else {
            psh_var_set(sh, argv[i], psh_var_is_set(sh, argv[i]) ? psh_var_get(sh, argv[i]) : "", PSH_VAR_EXPORT);
        }
    }
    return 0;
}

static i32 cmd_unset(PosixShell *sh, int argc, char **argv) {
    bool is_fn = false;
    for (int i = 1; i < argc; i++) {
        if (psh_strcmp(argv[i], "-f") == 0) { is_fn = true; continue; }
        if (psh_strcmp(argv[i], "-v") == 0) { is_fn = false; continue; }
        if (is_fn) psh_func_unset(sh, argv[i]);
        else psh_var_unset(sh, argv[i]);
    }
    return 0;
}

static i32 cmd_env(PosixShell *sh, int argc, char **argv, const PshBuf *in, PshBuf *out, PshBuf *err) {
    bool ignore_env = false;
    int i = 1;
    while (i < argc && psh_strcmp(argv[i], "-i") == 0) { ignore_env = true; i++; }
    int start_cmd = i;
    char names[8][PSH_VAR_NAME_MAX];
    char vals[8][PSH_VAR_VAL_MAX];
    char old_vals[8][PSH_VAR_VAL_MAX];
    bool had_old[8];
    int nkv = 0;
    while (start_cmd < argc) {
        const char *eq = argv[start_cmd];
        while (*eq && *eq != '=') eq++;
        if (*eq != '=') break;
        if (nkv < 8) {
            usize nl = (usize)(eq - argv[start_cmd]);
            if (nl >= PSH_VAR_NAME_MAX) nl = PSH_VAR_NAME_MAX - 1;
            psh_memcpy(names[nkv], argv[start_cmd], nl);
            names[nkv][nl] = 0;
            psh_copy_lim(vals[nkv], eq + 1, PSH_VAR_VAL_MAX);
            had_old[nkv] = psh_var_is_set(sh, names[nkv]);
            psh_copy_lim(old_vals[nkv], psh_var_get(sh, names[nkv]), PSH_VAR_VAL_MAX);
            nkv++;
        }
        start_cmd++;
    }
    if (start_cmd >= argc) {
        if (!ignore_env) {
            psh_buf_puts(out, "PWD="); psh_buf_puts(out, sh->cwd); psh_buf_putc(out, '\n');
            for (u32 k = 0; k < PSH_MAX_VARS; k++) {
                if (sh->vars[k].used && (sh->vars[k].flags & PSH_VAR_EXPORT)) {
                    bool overridden = false;
                    for (int j = 0; j < nkv; j++) if (psh_strcmp(sh->vars[k].name, names[j]) == 0) { overridden = true; break; }
                    if (!overridden) {
                        psh_buf_puts(out, sh->vars[k].name);
                        psh_buf_putc(out, '=');
                        psh_buf_puts(out, sh->vars[k].val);
                        psh_buf_putc(out, '\n');
                    }
                }
            }
        }
        for (int j = 0; j < nkv; j++) {
            psh_buf_puts(out, names[j]);
            psh_buf_putc(out, '=');
            psh_buf_puts(out, vals[j]);
            psh_buf_putc(out, '\n');
        }
        return 0;
    }
    for (int j = 0; j < nkv; j++) psh_var_set(sh, names[j], vals[j], PSH_VAR_EXPORT);
    i32 rc = psh_exec_simple_argv(sh, argc - start_cmd, argv + start_cmd, in, out, err);
    for (int j = 0; j < nkv; j++) {
        if (had_old[j]) psh_var_set(sh, names[j], old_vals[j], PSH_VAR_EXPORT);
        else psh_var_unset(sh, names[j]);
    }
    return rc;
}

static i32 cmd_set(PosixShell *sh, int argc, char **argv, PshBuf *out) {
    if (argc == 1) {
        for (u32 i = 0; i < PSH_MAX_VARS; i++) {
            if (sh->vars[i].used) {
                psh_buf_puts(out, sh->vars[i].name);
                psh_buf_putc(out, '=');
                psh_buf_puts(out, sh->vars[i].val);
                psh_buf_putc(out, '\n');
            }
        }
        return 0;
    }
    for (int i = 1; i < argc; i++) {
        if (psh_strcmp(argv[i], "--") == 0) {
            sh->pos.count = 0;
            for (int j = i + 1; j < argc && sh->pos.count < PSH_MAX_POS_ARGS; j++) {
                psh_copy_lim(sh->pos.args[sh->pos.count++], argv[j], PSH_POS_ARG_MAX);
            }
            break;
        }
        if (argv[i][0] == '-' || argv[i][0] == '+') {
            bool on = (argv[i][0] == '-');
            for (int j = 1; argv[i][j]; j++) {
                u32 bit = 0;
                if (argv[i][j] == 'e') bit = PSH_OPT_ERREXIT;
                else if (argv[i][j] == 'x') bit = PSH_OPT_XTRACE;
                else if (argv[i][j] == 'u') bit = PSH_OPT_NOUNSET;
                if (bit) {
                    if (on) sh->opts |= bit;
                    else sh->opts &= ~bit;
                }
            }
        }
    }
    return 0;
}

static i32 cmd_alias(PosixShell *sh, int argc, char **argv, PshBuf *out) {
    if (argc == 1) {
        for (u32 i = 0; i < PSH_MAX_ALIASES; i++) {
            if (sh->aliases[i].used) {
                psh_buf_puts(out, "alias ");
                psh_buf_puts(out, sh->aliases[i].name);
                psh_buf_puts(out, "='");
                psh_buf_puts(out, sh->aliases[i].val);
                psh_buf_puts(out, "'\n");
            }
        }
        return 0;
    }
    for (int i = 1; i < argc; i++) {
        const char *eq = argv[i];
        while (*eq && *eq != '=') eq++;
        if (*eq == '=') {
            char name[PSH_ALIAS_NAME_MAX];
            usize n = (usize)(eq - argv[i]);
            if (n >= sizeof(name)) n = sizeof(name) - 1;
            psh_memcpy(name, argv[i], n); name[n] = 0;
            psh_alias_set(sh, name, eq + 1);
        } else {
            const char *v = psh_alias_get(sh, argv[i]);
            if (!v) return 1;
            psh_buf_puts(out, "alias "); psh_buf_puts(out, argv[i]);
            psh_buf_puts(out, "='"); psh_buf_puts(out, v); psh_buf_puts(out, "'\n");
        }
    }
    return 0;
}

static i32 cmd_unalias(PosixShell *sh, int argc, char **argv) {
    for (int i = 1; i < argc; i++) {
        if (psh_strcmp(argv[i], "-a") == 0) {
            psh_memset(sh->aliases, 0, sizeof(sh->aliases));
            return 0;
        }
        psh_alias_unset(sh, argv[i]);
    }
    return 0;
}

/* ==================== test / [ Evaluator ==================== */

typedef struct {
    PosixShell *sh;
    int argc;
    char **argv;
    int idx;
    bool err;
} TestCtx;

static bool test_or(TestCtx *c);

static bool test_primary(TestCtx *c) {
    if (c->idx >= c->argc) return false;
    const char *a = c->argv[c->idx];
    if (psh_strcmp(a, "(") == 0) {
        c->idx++;
        bool v = test_or(c);
        if (c->idx < c->argc && psh_strcmp(c->argv[c->idx], ")") == 0) c->idx++;
        else c->err = true;
        return v;
    }
    if (psh_strcmp(a, "!") == 0) {
        c->idx++;
        return !test_primary(c);
    }
    /* Unary operators */
    if (c->idx + 1 < c->argc && a[0] == '-' && a[2] == 0) {
        char op = a[1];
        const char *arg = c->argv[c->idx + 1];
        if (op == 'z') { c->idx += 2; return arg[0] == 0; }
        if (op == 'n') { c->idx += 2; return arg[0] != 0; }
        if (op == 'e' || op == 'f' || op == 'd' || op == 's' || op == 'r' || op == 'w' || op == 'x') {
            c->idx += 2;
            char abs_p[PSH_MAX_PATH];
            psh_resolve_path(c->sh, arg, abs_p, sizeof(abs_p));
            PshVfsEntry st;
            if (!psh_vfs_stat(c->sh, abs_p, &st)) return false;
            if (op == 'e') return true;
            if (op == 'f') return !st.is_dir;
            if (op == 'd') return st.is_dir;
            if (op == 's') return st.size > 0;
            if (op == 'r') return (st.mode & 0444U) != 0;
            if (op == 'w') return !st.readonly && (st.mode & 0222U) != 0;
            if (op == 'x') return (st.mode & 0111U) != 0;
        }
    }
    /* Binary operators */
    if (c->idx + 2 < c->argc) {
        const char *op = c->argv[c->idx + 1];
        const char *b = c->argv[c->idx + 2];
        if (psh_strcmp(op, "=") == 0 || psh_strcmp(op, "==") == 0) { c->idx += 3; return psh_strcmp(a, b) == 0; }
        if (psh_strcmp(op, "!=") == 0) { c->idx += 3; return psh_strcmp(a, b) != 0; }
        if (psh_strcmp(op, "<") == 0)  { c->idx += 3; return psh_strcmp(a, b) < 0; }
        if (psh_strcmp(op, ">") == 0)  { c->idx += 3; return psh_strcmp(a, b) > 0; }
        if (op[0] == '-' && (psh_strcmp(op, "-eq") == 0 || psh_strcmp(op, "-ne") == 0 ||
                             psh_strcmp(op, "-lt") == 0 || psh_strcmp(op, "-le") == 0 ||
                             psh_strcmp(op, "-gt") == 0 || psh_strcmp(op, "-ge") == 0)) {
            i64 va = 0, vb = 0;
            if (!psh_parse_i64(a, &va) || !psh_parse_i64(b, &vb)) { c->err = true; c->idx += 3; return false; }
            c->idx += 3;
            if (psh_strcmp(op, "-eq") == 0) return va == vb;
            if (psh_strcmp(op, "-ne") == 0) return va != vb;
            if (psh_strcmp(op, "-lt") == 0) return va < vb;
            if (psh_strcmp(op, "-le") == 0) return va <= vb;
            if (psh_strcmp(op, "-gt") == 0) return va > vb;
            if (psh_strcmp(op, "-ge") == 0) return va >= vb;
        }
    }
    c->idx++;
    return a[0] != 0;
}

static bool test_and(TestCtx *c) {
    bool v = test_primary(c);
    while (c->idx < c->argc && psh_strcmp(c->argv[c->idx], "-a") == 0) {
        c->idx++;
        bool r = test_primary(c);
        v = v && r;
    }
    return v;
}

static bool test_or(TestCtx *c) {
    bool v = test_and(c);
    while (c->idx < c->argc && psh_strcmp(c->argv[c->idx], "-o") == 0) {
        c->idx++;
        bool r = test_and(c);
        v = v || r;
    }
    return v;
}

static i32 cmd_test(PosixShell *sh, int argc, char **argv, PshBuf *err) {
    int end = argc;
    if (psh_strcmp(argv[0], "[") == 0) {
        if (argc < 2 || psh_strcmp(argv[argc - 1], "]") != 0) {
            psh_buf_puts(err, "[: missing ]\n");
            return 2;
        }
        end = argc - 1;
    }
    if (end <= 1) return 1;
    TestCtx c = { .sh = sh, .argc = end, .argv = argv, .idx = 1, .err = false };
    bool res = test_or(&c);
    if (c.err) return 2;
    return res ? 0 : 1;
}

static i32 cmd_expr(PosixShell *sh, int argc, char **argv, PshBuf *out, PshBuf *err) {
    if (argc < 2) { psh_buf_puts(err, "usage: expr <expression>\n"); return 2; }
    char expr[256]; expr[0] = 0;
    for (int i = 1; i < argc; i++) {
        if (i > 1) psh_cat_lim(expr, " ", sizeof(expr));
        psh_cat_lim(expr, argv[i], sizeof(expr));
    }
    bool ok = false;
    i64 v = psh_eval_arith(sh, expr, &ok);
    if (!ok) { psh_buf_puts(err, "expr: syntax error\n"); return 2; }
    psh_buf_put_i64(out, v);
    psh_buf_putc(out, '\n');
    return v == 0 ? 1 : 0;
}

static i32 cmd_source_or_sh(PosixShell *sh, int argc, char **argv, const PshBuf *in, PshBuf *out, PshBuf *err) {
    bool is_sh = (psh_strcmp(argv[0], "sh") == 0);
    if (is_sh && argc >= 3 && psh_strcmp(argv[1], "-c") == 0) {
        return psh_exec_script(sh, argv[2], in, out, err);
    }
    if (argc < 2) return 0;
    char abs_p[PSH_MAX_PATH];
    psh_resolve_path(sh, argv[1], abs_p, sizeof(abs_p));
    PshBuf *sb = &sh->cmd_tmp_c;
    psh_buf_reset(sb);
    i64 got = psh_vfs_read(sh, abs_p, sb->data, PSH_IO_CAP);
    if (got < 0) {
        psh_buf_puts(err, argv[0]); psh_buf_puts(err, ": ");
        psh_buf_puts(err, argv[1]);
        psh_buf_puts(err, got == OLIVE_ERR_ACCESS ? ": Permission denied\n" : ": No such file\n");
        return 1;
    }
    sb->len = (usize)got;
    /* Copy script into local bounded buffer so cmd_tmp_c is free inside script */
    char script[2048];
    usize sn = sb->len < sizeof(script) - 1 ? sb->len : sizeof(script) - 1;
    psh_memcpy(script, sb->data, sn); script[sn] = 0;
    char saved_arg0[PSH_VAR_NAME_MAX];
    psh_copy_lim(saved_arg0, sh->arg0, sizeof(saved_arg0));
    psh_copy_lim(sh->arg0, argv[1], sizeof(sh->arg0));
    static PshPosParams s_saved_pos[8];
    static u32 s_saved_pos_depth = 0;
    bool restore_pos = false;
    u32 saved_slot = 0;
    if (is_sh && argc >= 2) {
        if (s_saved_pos_depth >= 8U) {
            psh_buf_puts(err, argv[0]);
            psh_buf_puts(err, ": maximum script nesting depth exceeded\n");
            psh_copy_lim(sh->arg0, saved_arg0, sizeof(sh->arg0));
            return 1;
        }
        saved_slot = s_saved_pos_depth++;
        psh_memcpy(&s_saved_pos[saved_slot], &sh->pos, sizeof(sh->pos));
        psh_memset(&sh->pos, 0, sizeof(sh->pos));
        u32 max_pos = (u32)(sizeof(sh->pos.args) / sizeof(sh->pos.args[0]));
        for (int pi = 2; pi < argc && sh->pos.count < max_pos; pi++) {
            psh_copy_lim(sh->pos.args[sh->pos.count++], argv[pi], sizeof(sh->pos.args[0]));
        }
        restore_pos = true;
    }
    i32 rc = psh_exec_script(sh, script, in, out, err);
    if (sh->flow == PSH_FLOW_RETURN || (is_sh && sh->flow == PSH_FLOW_EXIT)) sh->flow = PSH_FLOW_NONE;
    if (restore_pos) {
        psh_memcpy(&sh->pos, &s_saved_pos[saved_slot], sizeof(sh->pos));
        s_saved_pos_depth = saved_slot;
    }
    psh_copy_lim(sh->arg0, saved_arg0, sizeof(sh->arg0));
    return rc;
}

/* ==================== File & Directory Utilities ==================== */

static void ls_sort_entries(PshVfsEntry *ents, int cnt, bool by_size, bool rev) {
    for (int i = 0; i < cnt; i++) {
        for (int j = i + 1; j < cnt; j++) {
            i32 cmp = by_size ? ((i32)(ents[j].size > ents[i].size) - (i32)(ents[j].size < ents[i].size))
                              : psh_strcmp(ents[i].name, ents[j].name);
            if (rev) cmp = -cmp;
            if (cmp > 0) {
                PshVfsEntry tmp;
                psh_memcpy(&tmp, &ents[i], sizeof(tmp));
                psh_memcpy(&ents[i], &ents[j], sizeof(tmp));
                psh_memcpy(&ents[j], &tmp, sizeof(tmp));
            }
        }
    }
}

static void ls_dir_impl(PosixShell *sh, const char *abs_dir, bool opt_l, bool opt_a,
                        bool opt_h, bool opt_R, bool opt_r, bool opt_S, bool opt_F,
                        bool show_hdr, PshBuf *out, PshBuf *err, int depth) {
    if (depth > 4) return;
    PshVfsEntry ents[PSH_MAX_STOR_ENTS];
    i32 cnt = psh_vfs_list_dir(sh, abs_dir, ents, PSH_MAX_STOR_ENTS);
    if (cnt < 0) {
        psh_buf_puts(err, "ls: "); psh_buf_puts(err, abs_dir); psh_buf_puts(err, ": No such file or directory\n");
        return;
    }
    ls_sort_entries(ents, cnt, opt_S, opt_r);
    if (show_hdr) {
        psh_buf_puts(out, abs_dir); psh_buf_puts(out, ":\n");
    }
    for (i32 i = 0; i < cnt; i++) {
        if (!opt_a && ents[i].name[0] == '.') continue;
        if (opt_l) {
            char mode_s[11];
            psh_fmt_mode(ents[i].mode, ents[i].is_dir, mode_s);
            psh_buf_puts(out, mode_s);
            psh_buf_puts(out, " 1 olive olive ");
            if (opt_h) {
                char hs[16]; psh_fmt_human(ents[i].size, hs, sizeof(hs));
                put_pad_str(out, hs, 6, true);
            } else {
                put_pad_u64(out, ents[i].size, 6, true);
            }
            psh_buf_putc(out, ' ');
        }
        psh_buf_puts(out, ents[i].name);
        if (opt_F) {
            if (ents[i].is_dir) psh_buf_putc(out, '/');
            else if (ents[i].mode & 0111U) psh_buf_putc(out, '*');
        }
        psh_buf_putc(out, '\n');
    }
    if (opt_R) {
        for (i32 i = 0; i < cnt; i++) {
            if (!ents[i].is_dir || ents[i].name[0] == '.') continue;
            if (psh_strcmp(abs_dir, "/") == 0 && psh_strcmp(ents[i].name, "mnt") == 0) continue;
            char sub[PSH_MAX_PATH];
            psh_copy_lim(sub, abs_dir, sizeof(sub));
            if (psh_strlen(sub) > 1) psh_cat_lim(sub, "/", sizeof(sub));
            psh_cat_lim(sub, ents[i].name, sizeof(sub));
            psh_buf_putc(out, '\n');
            ls_dir_impl(sh, sub, opt_l, opt_a, opt_h, true, opt_r, opt_S, opt_F, true, out, err, depth + 1);
        }
    }
}

static i32 cmd_ls(PosixShell *sh, int argc, char **argv, PshBuf *out, PshBuf *err) {
    bool opt_l = false, opt_a = false, opt_h = false, opt_R = false;
    bool opt_d = false, opt_r = false, opt_S = false, opt_F = false;
    int first_path = 1;
    while (first_path < argc && argv[first_path][0] == '-' && argv[first_path][1] != 0) {
        if (psh_strcmp(argv[first_path], "--") == 0) { first_path++; break; }
        for (int j = 1; argv[first_path][j]; j++) {
            char c = argv[first_path][j];
            if (c == 'l') opt_l = true;
            else if (c == 'a' || c == 'A') opt_a = true;
            else if (c == 'h') opt_h = true;
            else if (c == 'R') opt_R = true;
            else if (c == 'd') opt_d = true;
            else if (c == 'r') opt_r = true;
            else if (c == 'S') opt_S = true;
            else if (c == 'F') opt_F = true;
            else if (c == '1') { /* default one-per-line */ }
        }
        first_path++;
    }
    if (first_path >= argc) {
        ls_dir_impl(sh, sh->cwd, opt_l, opt_a, opt_h, opt_R, opt_r, opt_S, opt_F, opt_R, out, err, 0);
        return 0;
    }
    i32 rc = 0;
    int npaths = argc - first_path;
    for (int i = first_path; i < argc; i++) {
        char abs_p[PSH_MAX_PATH];
        psh_resolve_path(sh, argv[i], abs_p, sizeof(abs_p));
        PshVfsEntry st;
        if (!psh_vfs_stat(sh, abs_p, &st)) {
            psh_buf_puts(err, "ls: "); psh_buf_puts(err, argv[i]); psh_buf_puts(err, ": No such file or directory\n");
            rc = 1; continue;
        }
        if (st.is_dir && !opt_d) {
            ls_dir_impl(sh, abs_p, opt_l, opt_a, opt_h, opt_R, opt_r, opt_S, opt_F, npaths > 1 || opt_R, out, err, 0);
        } else {
            if (opt_l) {
                char mode_s[11]; psh_fmt_mode(st.mode, st.is_dir, mode_s);
                psh_buf_puts(out, mode_s); psh_buf_puts(out, " 1 olive olive ");
                put_pad_u64(out, st.size, 6, true); psh_buf_putc(out, ' ');
            }
            psh_buf_puts(out, argv[i]);
            if (opt_F && st.is_dir) psh_buf_putc(out, '/');
            psh_buf_putc(out, '\n');
        }
    }
    return rc;
}

static i32 cmd_cat(PosixShell *sh, int argc, char **argv, const PshBuf *in, PshBuf *out, PshBuf *err) {
    bool opt_n = false, opt_b = false, opt_E = false, opt_s = false;
    int i = 1;
    while (i < argc && argv[i][0] == '-' && argv[i][1] != 0) {
        if (psh_strcmp(argv[i], "--") == 0) { i++; break; }
        for (int j = 1; argv[i][j]; j++) {
            char c = argv[i][j];
            if (c == 'n') opt_n = true;
            else if (c == 'b') { opt_b = true; opt_n = false; }
            else if (c == 'E') opt_E = true;
            else if (c == 's') opt_s = true;
        }
        i++;
    }
    u64 lnum = 1;
    bool prev_blank = false;
    i32 rc = 0;
    int count = (i >= argc) ? 1 : (argc - i);
    for (int k = 0; k < count; k++) {
        const char *arg = (i >= argc) ? "-" : argv[i + k];
        if (!read_file_or_stdin(sh, arg, in, &sh->cmd_tmp_c, err, "cat")) { rc = 1; continue; }
        if (!opt_n && !opt_b && !opt_E && !opt_s) {
            psh_buf_putn(out, sh->cmd_tmp_c.data, sh->cmd_tmp_c.len);
            continue;
        }
        usize pos = 0; const char *ls = NULL; usize ll = 0; bool nl = false;
        while (split_line_at(sh->cmd_tmp_c.data, sh->cmd_tmp_c.len, &pos, &ls, &ll, &nl)) {
            bool blank = (ll == 0);
            if (opt_s && blank && prev_blank) continue;
            prev_blank = blank;
            if (opt_n || (opt_b && !blank)) {
                put_pad_u64(out, lnum++, 6, true);
                psh_buf_putc(out, '\t');
            }
            psh_buf_putn(out, ls, ll);
            if (opt_E && nl) psh_buf_putc(out, '$');
            if (nl) psh_buf_putc(out, '\n');
        }
    }
    return rc;
}

static i32 cmd_mkdir(PosixShell *sh, int argc, char **argv, PshBuf *err) {
    bool parents = false;
    int i = 1;
    while (i < argc && argv[i][0] == '-' && argv[i][1] != 0) {
        if (psh_strcmp(argv[i], "-p") == 0) parents = true;
        i++;
    }
    if (i >= argc) { psh_buf_puts(err, "usage: mkdir [-p] <dir...>\n"); return 1; }
    i32 rc = 0;
    for (; i < argc; i++) {
        char abs_p[PSH_MAX_PATH];
        psh_resolve_path(sh, argv[i], abs_p, sizeof(abs_p));
        if (psh_vfs_mkdir(sh, abs_p, parents, err) < 0) rc = 1;
    }
    return rc;
}

static i32 cmd_rm(PosixShell *sh, int argc, char **argv, PshBuf *err) {
    bool rec = false, force = false;
    int i = 1;
    while (i < argc && argv[i][0] == '-' && argv[i][1] != 0) {
        if (psh_strcmp(argv[i], "--") == 0) { i++; break; }
        for (int j = 1; argv[i][j]; j++) {
            if (argv[i][j] == 'r' || argv[i][j] == 'R') rec = true;
            else if (argv[i][j] == 'f') force = true;
        }
        i++;
    }
    if (i >= argc) {
        if (force) return 0;
        psh_buf_puts(err, "usage: rm [-rf] <path...>\n");
        return 1;
    }
    i32 rc = 0;
    for (; i < argc; i++) {
        char abs_p[PSH_MAX_PATH];
        psh_resolve_path(sh, argv[i], abs_p, sizeof(abs_p));
        if (psh_vfs_remove(sh, abs_p, rec, force, err) < 0) rc = 1;
    }
    return rc;
}

static i32 cmd_rmdir(PosixShell *sh, int argc, char **argv, PshBuf *err) {
    if (argc < 2) { psh_buf_puts(err, "usage: rmdir <dir...>\n"); return 1; }
    i32 rc = 0;
    for (int i = 1; i < argc; i++) {
        if (psh_strcmp(argv[i], "-p") == 0) continue;
        char abs_p[PSH_MAX_PATH];
        psh_resolve_path(sh, argv[i], abs_p, sizeof(abs_p));
        PshVfsEntry st;
        if (!psh_vfs_stat(sh, abs_p, &st) || !st.is_dir) {
            psh_buf_puts(err, "rmdir: "); psh_buf_puts(err, argv[i]); psh_buf_puts(err, ": Not a directory\n");
            rc = 1; continue;
        }
        PshVfsEntry children[4];
        if (psh_vfs_list_dir(sh, abs_p, children, 4) > 0) {
            psh_buf_puts(err, "rmdir: "); psh_buf_puts(err, argv[i]); psh_buf_puts(err, ": Directory not empty\n");
            rc = 1; continue;
        }
        if (psh_vfs_remove(sh, abs_p, true, false, err) < 0) rc = 1;
    }
    return rc;
}

static i32 cmd_touch(PosixShell *sh, int argc, char **argv, PshBuf *err) {
    if (argc < 2) { psh_buf_puts(err, "usage: touch <file...>\n"); return 1; }
    i32 rc = 0;
    for (int i = 1; i < argc; i++) {
        char abs_p[PSH_MAX_PATH];
        psh_resolve_path(sh, argv[i], abs_p, sizeof(abs_p));
        PshVfsEntry st;
        if (psh_vfs_stat(sh, abs_p, &st)) continue;
        if (psh_vfs_write(sh, abs_p, "", 0, false, err) < 0) rc = 1;
    }
    return rc;
}

static i32 cmd_cp(PosixShell *sh, int argc, char **argv, PshBuf *err) {
    int i = 1;
    while (i < argc && argv[i][0] == '-' && argv[i][1] != 0) i++;
    if (i + 1 >= argc) { psh_buf_puts(err, "usage: cp [-r] <src> <dst>\n"); return 1; }
    char src[PSH_MAX_PATH], dst[PSH_MAX_PATH];
    psh_resolve_path(sh, argv[i], src, sizeof(src));
    psh_resolve_path(sh, argv[i + 1], dst, sizeof(dst));
    PshVfsEntry dst_st;
    if (psh_vfs_stat(sh, dst, &dst_st) && dst_st.is_dir) {
        char base[RAMFS_MAX_NAME]; psh_basename(src, base, sizeof(base));
        if (psh_strlen(dst) > 1) psh_cat_lim(dst, "/", sizeof(dst));
        psh_cat_lim(dst, base, sizeof(dst));
    }
    i64 got = psh_vfs_read(sh, src, sh->cmd_tmp_c.data, PSH_IO_CAP);
    if (got < 0) {
        psh_buf_puts(err, "cp: "); psh_buf_puts(err, argv[i]);
        psh_buf_puts(err, got == OLIVE_ERR_ACCESS ? ": Permission denied\n" : ": No such file\n");
        return 1;
    }
    if (psh_vfs_write(sh, dst, sh->cmd_tmp_c.data, (usize)got, false, err) < 0) return 1;
    return 0;
}

static i32 cmd_mv(PosixShell *sh, int argc, char **argv, PshBuf *err) {
    int i = 1;
    while (i < argc && argv[i][0] == '-' && argv[i][1] != 0) i++;
    if (i + 1 >= argc) { psh_buf_puts(err, "usage: mv <src> <dst>\n"); return 1; }
    char src[PSH_MAX_PATH], dst[PSH_MAX_PATH];
    psh_resolve_path(sh, argv[i], src, sizeof(src));
    psh_resolve_path(sh, argv[i + 1], dst, sizeof(dst));
    PshVfsEntry dst_st;
    if (psh_vfs_stat(sh, dst, &dst_st) && dst_st.is_dir) {
        char base[RAMFS_MAX_NAME]; psh_basename(src, base, sizeof(base));
        if (psh_strlen(dst) > 1) psh_cat_lim(dst, "/", sizeof(dst));
        psh_cat_lim(dst, base, sizeof(dst));
    }
    if (psh_strcmp(src, dst) == 0) return 0;
    if (cmd_cp(sh, argc, argv, err) != 0) return 1;
    return psh_vfs_remove(sh, src, false, false, err) == 0 ? 0 : 1;
}

static i32 cmd_chmod(PosixShell *sh, int argc, char **argv, PshBuf *err) {
    if (argc < 3) { psh_buf_puts(err, "usage: chmod <mode> <file...>\n"); return 1; }
    const char *ms = argv[1];
    u64 oct = 0;
    bool is_oct = psh_isdigit(ms[0]) && psh_parse_u64_base(ms, 8, &oct);
    i32 rc = 0;
    for (int i = 2; i < argc; i++) {
        char abs_p[PSH_MAX_PATH];
        psh_resolve_path(sh, argv[i], abs_p, sizeof(abs_p));
        PshVfsEntry st;
        if (!psh_vfs_stat(sh, abs_p, &st)) {
            psh_buf_puts(err, "chmod: "); psh_buf_puts(err, argv[i]); psh_buf_puts(err, ": No such file\n");
            rc = 1; continue;
        }
        u16 mode = st.mode;
        if (is_oct) {
            mode = (u16)(oct & 07777U);
        } else {
            bool add = true;
            u16 bits = 0;
            for (const char *p = ms; *p; p++) {
                if (*p == '+') add = true;
                else if (*p == '-') add = false;
                else if (*p == 'r') bits |= 0444U;
                else if (*p == 'w') bits |= 0222U;
                else if (*p == 'x') bits |= 0111U;
            }
            if (add) mode |= bits;
            else mode &= (u16)(~bits);
        }
        if (psh_vfs_chmod(sh, abs_p, mode, err) < 0) rc = 1;
    }
    return rc;
}

static i32 cmd_stat(PosixShell *sh, int argc, char **argv, PshBuf *out, PshBuf *err) {
    if (argc < 2) { psh_buf_puts(err, "usage: stat <path...>\n"); return 1; }
    i32 rc = 0;
    for (int i = 1; i < argc; i++) {
        char abs_p[PSH_MAX_PATH];
        psh_resolve_path(sh, argv[i], abs_p, sizeof(abs_p));
        PshVfsEntry st;
        if (!psh_vfs_stat(sh, abs_p, &st)) {
            psh_buf_puts(err, "stat: "); psh_buf_puts(err, argv[i]); psh_buf_puts(err, ": No such file or directory\n");
            rc = 1; continue;
        }
        char mode_s[11]; psh_fmt_mode(st.mode, st.is_dir, mode_s);
        psh_buf_puts(out, "  File: "); psh_buf_puts(out, abs_p); psh_buf_putc(out, '\n');
        psh_buf_puts(out, "  Size: "); psh_buf_put_u64(out, st.size);
        psh_buf_puts(out, st.is_dir ? "  Type: directory\n" : "  Type: regular file\n");
        psh_buf_puts(out, "Access: (0"); psh_buf_put_oct(out, st.mode, 3);
        psh_buf_putc(out, '/'); psh_buf_puts(out, mode_s);
        psh_buf_puts(out, st.readonly ? ")  RO\n" : ")  RW\n");
    }
    return rc;
}

static void find_walk(PosixShell *sh, const char *abs_dir, const char *name_pat,
                      bool icase, char type_f, int max_d, int depth, PshBuf *out) {
    if (depth > max_d || depth > 5) return;
    PshVfsEntry ents[PSH_MAX_STOR_ENTS];
    i32 cnt = psh_vfs_list_dir(sh, abs_dir, ents, PSH_MAX_STOR_ENTS);
    for (i32 i = 0; i < cnt; i++) {
        char child[PSH_MAX_PATH];
        psh_copy_lim(child, abs_dir, sizeof(child));
        if (psh_strlen(child) > 1) psh_cat_lim(child, "/", sizeof(child));
        psh_cat_lim(child, ents[i].name, sizeof(child));

        bool ok = true;
        if (type_f == 'f' && ents[i].is_dir) ok = false;
        if (type_f == 'd' && !ents[i].is_dir) ok = false;
        if (ok && name_pat && name_pat[0]) {
            if (icase) {
                char lp[64], ln[64];
                usize k = 0; for (; name_pat[k] && k < 63; k++) lp[k] = psh_tolower(name_pat[k]); lp[k] = 0;
                k = 0; for (; ents[i].name[k] && k < 63; k++) ln[k] = psh_tolower(ents[i].name[k]); ln[k] = 0;
                ok = psh_glob_match(lp, ln);
            } else ok = psh_glob_match(name_pat, ents[i].name);
        }
        if (ok) { psh_buf_puts(out, child); psh_buf_putc(out, '\n'); }
        if (ents[i].is_dir && !(psh_strcmp(abs_dir, "/") == 0 && psh_strcmp(ents[i].name, "mnt") == 0)) {
            find_walk(sh, child, name_pat, icase, type_f, max_d, depth + 1, out);
        }
    }
}

static i32 cmd_find(PosixShell *sh, int argc, char **argv, PshBuf *out) {
    const char *root = (argc >= 2 && argv[1][0] != '-') ? argv[1] : ".";
    const char *pat = NULL;
    bool icase = false;
    char type_f = 0;
    int max_d = 4;
    for (int i = (root == argv[1] ? 2 : 1); i < argc; i++) {
        if ((psh_strcmp(argv[i], "-name") == 0 || psh_strcmp(argv[i], "-iname") == 0) && i + 1 < argc) {
            icase = (argv[i][1] == 'i');
            pat = argv[++i];
        } else if (psh_strcmp(argv[i], "-type") == 0 && i + 1 < argc) {
            type_f = argv[++i][0];
        } else if (psh_strcmp(argv[i], "-maxdepth") == 0 && i + 1 < argc) {
            i64 v = 4; psh_parse_i64(argv[++i], &v); max_d = (int)(v < 0 ? 0 : (v > 6 ? 6 : v));
        }
    }
    char abs_p[PSH_MAX_PATH];
    psh_resolve_path(sh, root, abs_p, sizeof(abs_p));
    if (!pat && type_f != 'f') { psh_buf_puts(out, abs_p); psh_buf_putc(out, '\n'); }
    find_walk(sh, abs_p, pat, icase, type_f, max_d, 1, out);
    return 0;
}

static void tree_walk(PosixShell *sh, const char *abs_dir, int depth, int max_d, PshBuf *out) {
    if (depth > max_d || depth > 4) return;
    PshVfsEntry ents[PSH_MAX_STOR_ENTS];
    i32 cnt = psh_vfs_list_dir(sh, abs_dir, ents, PSH_MAX_STOR_ENTS);
    ls_sort_entries(ents, cnt, false, false);
    for (i32 i = 0; i < cnt; i++) {
        for (int k = 0; k < depth; k++) psh_buf_puts(out, "  ");
        psh_buf_puts(out, (i == cnt - 1) ? "`-- " : "|-- ");
        psh_buf_puts(out, ents[i].name);
        if (ents[i].is_dir) psh_buf_putc(out, '/');
        psh_buf_putc(out, '\n');
        if (ents[i].is_dir && !(psh_strcmp(abs_dir, "/") == 0 && psh_strcmp(ents[i].name, "mnt") == 0)) {
            char sub[PSH_MAX_PATH]; psh_copy_lim(sub, abs_dir, sizeof(sub));
            if (psh_strlen(sub) > 1) psh_cat_lim(sub, "/", sizeof(sub));
            psh_cat_lim(sub, ents[i].name, sizeof(sub));
            tree_walk(sh, sub, depth + 1, max_d, out);
        }
    }
}

static i32 cmd_tree(PosixShell *sh, int argc, char **argv, PshBuf *out) {
    int max_d = 3;
    const char *root = ".";
    for (int i = 1; i < argc; i++) {
        if (psh_strcmp(argv[i], "-L") == 0 && i + 1 < argc) { i64 v = 3; psh_parse_i64(argv[++i], &v); max_d = (int)v; }
        else if (argv[i][0] != '-') root = argv[i];
    }
    char abs_p[PSH_MAX_PATH]; psh_resolve_path(sh, root, abs_p, sizeof(abs_p));
    psh_buf_puts(out, abs_p); psh_buf_putc(out, '\n');
    tree_walk(sh, abs_p, 0, max_d, out);
    return 0;
}

static i32 cmd_df(PosixShell *sh, PshBuf *out) {
    u64 used = 0;
    if (sh->ops.fs_list) {
        i32 n = sh->ops.fs_list(sh->ops.ctx, sh->fs_cache, RAMFS_MAX_FILES);
        for (i32 i = 0; i < n; i++) used += sh->fs_cache[i].size;
    }
    u64 tot = (u64)RAMFS_MAX_FILES * (u64)RAMFS_MAX_FILE_SZ;
    psh_buf_puts(out, "Filesystem      Size   Used  Avail Use% Mounted on\n");
    psh_buf_puts(out, "ramfs           ");
    char b1[16], b2[16], b3[16];
    psh_fmt_human(tot, b1, sizeof(b1));
    psh_fmt_human(used, b2, sizeof(b2));
    psh_fmt_human(tot > used ? tot - used : 0, b3, sizeof(b3));
    put_pad_str(out, b1, 5, true); psh_buf_puts(out, "  ");
    put_pad_str(out, b2, 5, true); psh_buf_puts(out, "  ");
    put_pad_str(out, b3, 5, true); psh_buf_puts(out, "  ");
    put_pad_u64(out, (used * 100ULL) / tot, 2, true);
    psh_buf_puts(out, "% /\n");
    if (sh->ops.stor_info) {
        psh_memset(&sh->stor_info_cache, 0, sizeof(sh->stor_info_cache));
        if (sh->ops.stor_info(sh->ops.ctx, &sh->stor_info_cache) >= 0) {
            for (u32 v = 0; v < sh->stor_info_cache.vol_count; v++) {
                const OliveVolInfo *vi = &sh->stor_info_cache.vols[v];
                psh_buf_puts(out, vi->dev_name);
                psh_buf_puts(out, vi->read_only ? " (fat32 ro)  " : (vi->is_esp ? " (esp guard) " : " (fat32 rw)  "));
                psh_buf_put_u64(out, vi->size_mb);
                psh_buf_puts(out, "M/");
                psh_buf_put_u64(out, vi->free_mb);
                psh_buf_puts(out, "Mfree  /mnt/vol");
                psh_buf_put_u64(out, v);
                if (vi->is_olive_data) psh_buf_puts(out, " (/mnt/olive)");
                psh_buf_putc(out, '\n');
            }
        }
    }
    return 0;
}

static i32 cmd_du(PosixShell *sh, int argc, char **argv, PshBuf *out) {
    bool opt_h = false;
    const char *root = sh->cwd;
    for (int i = 1; i < argc; i++) {
        if (psh_strcmp(argv[i], "-h") == 0) opt_h = true;
        else if (argv[i][0] == '-') continue;
        else root = argv[i];
    }
    char abs_p[PSH_MAX_PATH]; psh_resolve_path(sh, root, abs_p, sizeof(abs_p));
    u64 total = 0;
    if (sh->ops.fs_list) {
        i32 n = sh->ops.fs_list(sh->ops.ctx, sh->fs_cache, RAMFS_MAX_FILES);
        const char *key = (psh_strcmp(abs_p, "/") == 0) ? "" : abs_p + 1;
        usize kl = psh_strlen(key);
        for (i32 i = 0; i < n; i++) {
            if (kl == 0 || psh_strcmp(sh->fs_cache[i].name, key) == 0 ||
                (psh_strncmp(sh->fs_cache[i].name, key, kl) == 0 && sh->fs_cache[i].name[kl] == '/')) {
                total += sh->fs_cache[i].size;
            }
        }
    }
    if (opt_h) { char hb[16]; psh_fmt_human(total, hb, sizeof(hb)); psh_buf_puts(out, hb); }
    else psh_buf_put_u64(out, total);
    psh_buf_putc(out, '\t'); psh_buf_puts(out, abs_p); psh_buf_putc(out, '\n');
    return 0;
}

/* ==================== Text & Stream Utilities ==================== */

static i32 cmd_head_tail(PosixShell *sh, int argc, char **argv, const PshBuf *in, PshBuf *out, PshBuf *err, bool is_tail) {
    i64 nlines = 10, nbytes = -1;
    int i = 1;
    while (i < argc && argv[i][0] == '-' && argv[i][1] != 0) {
        if (psh_strcmp(argv[i], "-n") == 0 && i + 1 < argc) { psh_parse_i64(argv[++i], &nlines); }
        else if (psh_strcmp(argv[i], "-c") == 0 && i + 1 < argc) { psh_parse_i64(argv[++i], &nbytes); }
        else if (psh_isdigit(argv[i][1])) { psh_parse_i64(argv[i] + 1, &nlines); }
        else break;
        i++;
    }
    if (nlines < 0) nlines = 0;
    const char *file = (i < argc) ? argv[i] : "-";
    if (!read_file_or_stdin(sh, file, in, &sh->cmd_tmp_c, err, is_tail ? "tail" : "head")) return 1;
    const char *d = sh->cmd_tmp_c.data;
    usize len = sh->cmd_tmp_c.len;
    if (nbytes >= 0) {
        usize nb = (usize)nbytes;
        if (!is_tail) psh_buf_putn(out, d, nb < len ? nb : len);
        else psh_buf_putn(out, nb < len ? d + (len - nb) : d, nb < len ? nb : len);
        return 0;
    }
    if (!is_tail) {
        i64 cnt = 0; usize p = 0;
        while (p < len && cnt < nlines) { if (d[p] == '\n') cnt++; p++; }
        psh_buf_putn(out, d, p);
    } else {
        i64 total = 0;
        for (usize p = 0; p < len; p++) if (d[p] == '\n') total++;
        if (len > 0 && d[len - 1] != '\n') total++;
        i64 skip = total > nlines ? total - nlines : 0;
        usize p = 0;
        while (p < len && skip > 0) { if (d[p] == '\n') skip--; p++; }
        psh_buf_putn(out, d + p, len - p);
    }
    return 0;
}

static i32 cmd_wc(PosixShell *sh, int argc, char **argv, const PshBuf *in, PshBuf *out, PshBuf *err) {
    bool fl = false, fw = false, fc = false, fL = false;
    int i = 1;
    while (i < argc && argv[i][0] == '-' && argv[i][1] != 0) {
        for (int j = 1; argv[i][j]; j++) {
            char c = argv[i][j];
            if (c == 'l') fl = true;
            else if (c == 'w') fw = true;
            else if (c == 'c' || c == 'm') fc = true;
            else if (c == 'L') fL = true;
        }
        i++;
    }
    if (!fl && !fw && !fc && !fL) { fl = fw = fc = true; }
    bool any_arg = (i < argc);
    int nfiles = any_arg ? (argc - i) : 1;
    u64 tl = 0, tw = 0, tc = 0, tL = 0;
    i32 rc = 0;
    for (int k = 0; k < nfiles; k++) {
        const char *arg = any_arg ? argv[i + k] : "-";
        if (!read_file_or_stdin(sh, arg, in, &sh->cmd_tmp_c, err, "wc")) { rc = 1; continue; }
        u64 lines = 0, words = 0, chars = sh->cmd_tmp_c.len, maxl = 0, curl = 0;
        bool in_w = false;
        for (usize p = 0; p < sh->cmd_tmp_c.len; p++) {
            char c = sh->cmd_tmp_c.data[p];
            if (c == '\n') { lines++; if (curl > maxl) maxl = curl; curl = 0; }
            else curl++;
            if (psh_isspace(c)) in_w = false;
            else if (!in_w) { in_w = true; words++; }
        }
        if (curl > maxl) maxl = curl;
        tl += lines; tw += words; tc += chars; if (maxl > tL) tL = maxl;
        bool first = true;
        if (fl) { if (!first) psh_buf_putc(out, ' '); psh_buf_put_u64(out, lines); first = false; }
        if (fw) { if (!first) psh_buf_putc(out, ' '); psh_buf_put_u64(out, words); first = false; }
        if (fc) { if (!first) psh_buf_putc(out, ' '); psh_buf_put_u64(out, chars); first = false; }
        if (fL) { if (!first) psh_buf_putc(out, ' '); psh_buf_put_u64(out, maxl); }
        if (any_arg) { psh_buf_putc(out, ' '); psh_buf_puts(out, arg); }
        psh_buf_putc(out, '\n');
    }
    if (nfiles > 1) {
        if (fl) { psh_buf_put_u64(out, tl); psh_buf_putc(out, ' '); }
        if (fw) { psh_buf_put_u64(out, tw); psh_buf_putc(out, ' '); }
        if (fc) { psh_buf_put_u64(out, tc); psh_buf_putc(out, ' '); }
        psh_buf_puts(out, "total\n");
    }
    return rc;
}

static i32 cmd_grep(PosixShell *sh, int argc, char **argv, const PshBuf *in, PshBuf *out, PshBuf *err) {
    bool icase = false, invert = false, lnum = false, count_only = false;
    bool list_only = false, quiet = false, fixed = (psh_strcmp(argv[0], "fgrep") == 0), word = false;
    bool whole_line = false, only_match = false;
    const char *pat = NULL;
    int i = 1;
    while (i < argc && argv[i][0] == '-' && argv[i][1] != 0) {
        if (psh_strcmp(argv[i], "--") == 0) { i++; break; }
        if (psh_strcmp(argv[i], "-e") == 0 && i + 1 < argc) { pat = argv[++i]; i++; continue; }
        for (int j = 1; argv[i][j]; j++) {
            char c = argv[i][j];
            if (c == 'i') icase = true;
            else if (c == 'v') invert = true;
            else if (c == 'n') lnum = true;
            else if (c == 'c') count_only = true;
            else if (c == 'l') list_only = true;
            else if (c == 'q') quiet = true;
            else if (c == 'F') fixed = true;
            else if (c == 'w') word = true;
            else if (c == 'x') whole_line = true;
            else if (c == 'o') only_match = true;
            else if (c == 'E' || c == 'G') { /* regex default */ }
        }
        i++;
    }
    if (!pat) {
        if (i >= argc) { psh_buf_puts(err, "usage: grep [opts] <pattern> [file...]\n"); return 2; }
        pat = argv[i++];
    }
    bool any_arg = (i < argc);
    int nfiles = any_arg ? (argc - i) : 1;
    u64 total_hits = 0;

    for (int k = 0; k < nfiles; k++) {
        const char *arg = any_arg ? argv[i + k] : "-";
        if (!read_file_or_stdin(sh, arg, in, &sh->cmd_tmp_c, err, "grep")) continue;
        usize pos = 0, ll = 0; const char *ls = NULL; bool nl = false;
        u64 ln = 0, hits = 0;
        while (split_line_at(sh->cmd_tmp_c.data, sh->cmd_tmp_c.len, &pos, &ls, &ll, &nl)) {
            ln++;
            usize ms = 0, ml = 0;
            bool m = psh_regex_search(pat, ls, ll, icase, fixed, word, whole_line, &ms, &ml);
            if (invert) m = !m;
            if (!m) continue;
            hits++; total_hits++;
            if (quiet) return 0;
            if (list_only) { psh_buf_puts(out, arg); psh_buf_putc(out, '\n'); break; }
            if (count_only) continue;
            if (nfiles > 1) { psh_buf_puts(out, arg); psh_buf_putc(out, ':'); }
            if (lnum) { psh_buf_put_u64(out, ln); psh_buf_putc(out, ':'); }
            if (only_match && !invert) { psh_buf_putn(out, ls + ms, ml); psh_buf_putc(out, '\n'); }
            else { psh_buf_putn(out, ls, ll); psh_buf_putc(out, '\n'); }
        }
        if (count_only) {
            if (nfiles > 1) { psh_buf_puts(out, arg); psh_buf_putc(out, ':'); }
            psh_buf_put_u64(out, hits); psh_buf_putc(out, '\n');
        }
    }
    return total_hits > 0 ? 0 : 1;
}

static i32 cmd_sed(PosixShell *sh, int argc, char **argv, const PshBuf *in, PshBuf *out, PshBuf *err) {
    bool suppress = false;
    const char *script = NULL;
    int i = 1;
    while (i < argc && argv[i][0] == '-' && argv[i][1] != 0) {
        if (psh_strcmp(argv[i], "-n") == 0) suppress = true;
        else if (psh_strcmp(argv[i], "-e") == 0 && i + 1 < argc) script = argv[++i];
        i++;
    }
    if (!script) {
        if (i >= argc) { psh_buf_puts(err, "usage: sed [-n] <script> [file]\n"); return 1; }
        script = argv[i++];
    }
    const char *file = (i < argc) ? argv[i] : "-";
    if (!read_file_or_stdin(sh, file, in, &sh->cmd_tmp_c, err, "sed")) return 1;

    /* Parse optional numeric address + command: s/pat/rep/[gi], d, p */
    i64 addr = -1;
    const char *sp = script;
    if (psh_isdigit(*sp)) {
        addr = 0;
        while (psh_isdigit(*sp)) { if (addr < 1000000000LL) addr = addr * 10 + (*sp - '0'); sp++; }
    }
    char cmd = *sp ? *sp++ : 0;
    char pat[128], rep[128]; pat[0] = 0; rep[0] = 0;
    bool global = false, icase = false, print_sub = false;
    if (cmd == 's' && *sp) {
        char delim = *sp++;
        usize pp = 0;
        while (*sp && *sp != delim && pp + 1 < sizeof(pat)) {
            if (*sp == '\\' && sp[1] == delim) sp++;
            pat[pp++] = *sp++;
        }
        pat[pp] = 0;
        if (*sp == delim) sp++;
        usize rp = 0;
        while (*sp && *sp != delim && rp + 1 < sizeof(rep)) {
            if (*sp == '\\' && sp[1] == delim) sp++;
            rep[rp++] = *sp++;
        }
        rep[rp] = 0;
        if (*sp == delim) sp++;
        while (*sp) {
            if (*sp == 'g') global = true;
            else if (*sp == 'i') icase = true;
            else if (*sp == 'p') print_sub = true;
            sp++;
        }
    }

    usize pos = 0, ll = 0; const char *ls = NULL; bool nl = false;
    i64 ln = 0;
    while (split_line_at(sh->cmd_tmp_c.data, sh->cmd_tmp_c.len, &pos, &ls, &ll, &nl)) {
        ln++;
        bool in_addr = (addr < 0 || ln == addr);
        if (cmd == 'd' && in_addr) continue;
        if (cmd == 'p' && in_addr) { psh_buf_putn(out, ls, ll); if (nl) psh_buf_putc(out, '\n'); }
        if (cmd == 's' && in_addr) {
            char sline[1024]; usize slp = 0;
            usize cur = 0; bool any = false;
            bool anchored_start = (pat[0] == '^');
            while (cur <= ll) {
                usize ms = 0, ml = 0;
                if ((anchored_start && cur > 0) ||
                    !psh_regex_search(pat, ls + cur, ll - cur, icase, false, false, false, &ms, &ml)) {
                    for (usize k = cur; k < ll && slp + 1 < sizeof(sline); k++) sline[slp++] = ls[k];
                    break;
                }
                any = true;
                for (usize k = 0; k < ms && slp + 1 < sizeof(sline); k++) sline[slp++] = ls[cur + k];
                for (const char *r = rep; *r; r++) {
                    if (*r == '&') {
                        for (usize k = 0; k < ml && slp + 1 < sizeof(sline); k++) sline[slp++] = ls[cur + ms + k];
                    } else if (slp + 1 < sizeof(sline)) {
                        sline[slp++] = *r;
                    }
                }
                cur += ms + ml;
                if (ml == 0) {
                    if (cur < ll) { if (slp + 1 < sizeof(sline)) sline[slp++] = ls[cur]; cur++; }
                    else break;
                }
                if (!global) {
                    for (usize k = cur; k < ll && slp + 1 < sizeof(sline); k++) sline[slp++] = ls[k];
                    break;
                }
            }
            if (!suppress || (print_sub && any)) {
                psh_buf_putn(out, sline, slp);
                if (nl) psh_buf_putc(out, '\n');
            }
            if (!suppress && print_sub && any) {
                psh_buf_putn(out, sline, slp);
                if (nl) psh_buf_putc(out, '\n');
            }
            continue;
        }
        if (!suppress) { psh_buf_putn(out, ls, ll); if (nl) psh_buf_putc(out, '\n'); }
    }
    return 0;
}

static i32 cmd_cut(PosixShell *sh, int argc, char **argv, const PshBuf *in, PshBuf *out, PshBuf *err) {
    char delim = '\t';
    int field = -1, cstart = -1, cend = -1;
    int i = 1;
    while (i < argc && argv[i][0] == '-' && argv[i][1] != 0) {
        if (argv[i][1] == 'd') {
            const char *ds = argv[i][2] ? argv[i] + 2 : (i + 1 < argc ? argv[++i] : "\t");
            delim = ds[0] ? ds[0] : '\t';
        } else if (argv[i][1] == 'f') {
            const char *fs = argv[i][2] ? argv[i] + 2 : (i + 1 < argc ? argv[++i] : "1");
            i64 v = 1; psh_parse_i64(fs, &v); field = (int)v;
        } else if (argv[i][1] == 'c' || argv[i][1] == 'b') {
            const char *cs = argv[i][2] ? argv[i] + 2 : (i + 1 < argc ? argv[++i] : "1");
            cstart = 0;
            while (psh_isdigit(*cs)) { if (cstart < 100000) cstart = cstart * 10 + (*cs - '0'); cs++; }
            if (*cs == '-') {
                if (cstart == 0) cstart = 1;
                cs++;
                cend = 0;
                while (psh_isdigit(*cs)) { if (cend < 100000) cend = cend * 10 + (*cs - '0'); cs++; }
                if (cend == 0) cend = 99999;
            } else cend = cstart;
        }
        i++;
    }
    const char *file = (i < argc) ? argv[i] : "-";
    if (!read_file_or_stdin(sh, file, in, &sh->cmd_tmp_c, err, "cut")) return 1;
    usize pos = 0, ll = 0; const char *ls = NULL; bool nl = false;
    while (split_line_at(sh->cmd_tmp_c.data, sh->cmd_tmp_c.len, &pos, &ls, &ll, &nl)) {
        if (field > 0) {
            int cur_f = 1; usize s = 0;
            for (usize p = 0; p <= ll; p++) {
                if (p == ll || ls[p] == delim) {
                    if (cur_f == field) { psh_buf_putn(out, ls + s, p - s); break; }
                    cur_f++; s = p + 1;
                }
            }
        } else if (cstart > 0) {
            for (usize p = 0; p < ll; p++) {
                int idx = (int)p + 1;
                if (idx >= cstart && idx <= cend) psh_buf_putc(out, ls[p]);
            }
        }
        if (nl) psh_buf_putc(out, '\n');
    }
    return 0;
}

static usize expand_tr_set(const char *s, char *out, usize cap) {
    usize p = 0;
    while (*s && p + 1 < cap) {
        if (psh_strncmp(s, "[:lower:]", 9) == 0) {
            for (char c = 'a'; c <= 'z' && p + 1 < cap; c++) out[p++] = c;
            s += 9; continue;
        }
        if (psh_strncmp(s, "[:upper:]", 9) == 0) {
            for (char c = 'A'; c <= 'Z' && p + 1 < cap; c++) out[p++] = c;
            s += 9; continue;
        }
        if (psh_strncmp(s, "[:digit:]", 9) == 0) {
            for (char c = '0'; c <= '9' && p + 1 < cap; c++) out[p++] = c;
            s += 9; continue;
        }
        if (psh_strncmp(s, "[:space:]", 9) == 0) {
            const char *sp = " \t\n\r\v\f";
            while (*sp && p + 1 < cap) out[p++] = *sp++;
            s += 9; continue;
        }
        char lo = *s++;
        if (lo == '\\' && *s) {
            if (*s == 'n') lo = '\n'; else if (*s == 't') lo = '\t';
            else if (*s == 'r') lo = '\r'; else lo = *s;
            s++;
        }
        if (*s == '-' && s[1]) {
            s++;
            char hi = *s++;
            for (int c = (u8)lo; c <= (u8)hi && p + 1 < cap; c++) out[p++] = (char)c;
        } else {
            out[p++] = lo;
        }
    }
    out[p] = 0;
    return p;
}

static i32 cmd_tr(int argc, char **argv, const PshBuf *in, PshBuf *out, PshBuf *err) {
    bool del = false, sq = false;
    int i = 1;
    while (i < argc && argv[i][0] == '-' && argv[i][1] != 0) {
        for (int j = 1; argv[i][j]; j++) {
            if (argv[i][j] == 'd') del = true;
            else if (argv[i][j] == 's') sq = true;
        }
        i++;
    }
    if (i >= argc || !in) { psh_buf_puts(err, "usage: tr [-ds] <set1> [set2]\n"); return 1; }
    char s1[128], s2[128];
    usize n1 = expand_tr_set(argv[i], s1, sizeof(s1));
    usize n2 = (i + 1 < argc) ? expand_tr_set(argv[i + 1], s2, sizeof(s2)) : 0;
    char prev = 0; bool have_prev = false;
    for (usize p = 0; p < in->len; p++) {
        char c = in->data[p];
        i32 idx = -1;
        for (usize k = 0; k < n1; k++) if (s1[k] == c) { idx = (i32)k; break; }
        if (del && idx >= 0) continue;
        if (!del && idx >= 0 && n2 > 0) {
            c = s2[(usize)idx < n2 ? (usize)idx : n2 - 1];
        }
        bool should_sq = false;
        if (sq && have_prev && c == prev) {
            if (n2 > 0) {
                for (usize k = 0; k < n2; k++) if (s2[k] == c) { should_sq = true; break; }
            } else {
                should_sq = (idx >= 0);
            }
        }
        if (should_sq) continue;
        psh_buf_putc(out, c);
        prev = c; have_prev = true;
    }
    return 0;
}

static i32 cmd_sort(PosixShell *sh, int argc, char **argv, const PshBuf *in, PshBuf *out, PshBuf *err) {
    bool rev = false, num = false, uniq = false, icase = false;
    int i = 1;
    while (i < argc && argv[i][0] == '-' && argv[i][1] != 0) {
        for (int j = 1; argv[i][j]; j++) {
            if (argv[i][j] == 'r') rev = true;
            else if (argv[i][j] == 'n') num = true;
            else if (argv[i][j] == 'u') uniq = true;
            else if (argv[i][j] == 'f') icase = true;
        }
        i++;
    }
    const char *file = (i < argc) ? argv[i] : "-";
    if (!read_file_or_stdin(sh, file, in, &sh->sort_arena, err, "sort")) return 1;
    usize offs[256], lens[256];
    int nlines = 0;
    usize pos = 0, ll = 0; const char *ls = NULL; bool nl = false;
    while (nlines < 256 && split_line_at(sh->sort_arena.data, sh->sort_arena.len, &pos, &ls, &ll, &nl)) {
        offs[nlines] = (usize)(ls - sh->sort_arena.data);
        lens[nlines] = ll;
        nlines++;
    }
    for (int a = 0; a < nlines; a++) {
        for (int b = a + 1; b < nlines; b++) {
            const char *sa = sh->sort_arena.data + offs[a];
            const char *sb = sh->sort_arena.data + offs[b];
            i32 c = 0;
            if (num) {
                i64 va = 0, vb = 0;
                {
                    usize k = 0; bool neg = false;
                    while (k < lens[a] && psh_isspace(sa[k])) k++;
                    if (k < lens[a] && (sa[k] == '-' || sa[k] == '+')) { neg = (sa[k] == '-'); k++; }
                    u64 mag = 0;
                    while (k < lens[a] && psh_isdigit(sa[k])) {
                        u64 d = (u64)(sa[k] - '0');
                        if (mag > (0x7FFFFFFFFFFFFFFFULL - d) / 10ULL) mag = 0x7FFFFFFFFFFFFFFFULL;
                        else mag = mag * 10ULL + d;
                        k++;
                    }
                    va = neg ? -(i64)mag : (i64)mag;
                }
                {
                    usize k = 0; bool neg = false;
                    while (k < lens[b] && psh_isspace(sb[k])) k++;
                    if (k < lens[b] && (sb[k] == '-' || sb[k] == '+')) { neg = (sb[k] == '-'); k++; }
                    u64 mag = 0;
                    while (k < lens[b] && psh_isdigit(sb[k])) {
                        u64 d = (u64)(sb[k] - '0');
                        if (mag > (0x7FFFFFFFFFFFFFFFULL - d) / 10ULL) mag = 0x7FFFFFFFFFFFFFFFULL;
                        else mag = mag * 10ULL + d;
                        k++;
                    }
                    vb = neg ? -(i64)mag : (i64)mag;
                }
                c = (va > vb) ? 1 : (va < vb ? -1 : 0);
                if (c == 0) {
                    usize ml = lens[a] < lens[b] ? lens[a] : lens[b];
                    c = icase ? psh_strncasecmp(sa, sb, ml) : psh_strncmp(sa, sb, ml);
                    if (c == 0) c = (lens[a] > lens[b]) ? 1 : (lens[a] < lens[b] ? -1 : 0);
                }
            } else {
                usize ml = lens[a] < lens[b] ? lens[a] : lens[b];
                c = icase ? psh_strncasecmp(sa, sb, ml) : psh_strncmp(sa, sb, ml);
                if (c == 0) c = (lens[a] > lens[b]) ? 1 : (lens[a] < lens[b] ? -1 : 0);
            }
            if (rev) c = -c;
            if (c > 0) {
                usize to = offs[a]; offs[a] = offs[b]; offs[b] = to;
                usize tl = lens[a]; lens[a] = lens[b]; lens[b] = tl;
            }
        }
    }
    for (int a = 0; a < nlines; a++) {
        if (uniq && a > 0 && lens[a] == lens[a - 1]) {
            const char *sa = sh->sort_arena.data + offs[a];
            const char *sp = sh->sort_arena.data + offs[a - 1];
            i32 c = icase ? psh_strncasecmp(sa, sp, lens[a]) : psh_strncmp(sa, sp, lens[a]);
            if (c == 0) continue;
        }
        psh_buf_putn(out, sh->sort_arena.data + offs[a], lens[a]);
        psh_buf_putc(out, '\n');
    }
    return 0;
}

static i32 cmd_uniq(PosixShell *sh, int argc, char **argv, const PshBuf *in, PshBuf *out, PshBuf *err) {
    bool opt_c = false, opt_d = false, opt_u = false, opt_i = false;
    int i = 1;
    while (i < argc && argv[i][0] == '-' && argv[i][1] != 0) {
        for (int j = 1; argv[i][j]; j++) {
            if (argv[i][j] == 'c') opt_c = true;
            else if (argv[i][j] == 'd') opt_d = true;
            else if (argv[i][j] == 'u') opt_u = true;
            else if (argv[i][j] == 'i') opt_i = true;
        }
        i++;
    }
    const char *file = (i < argc) ? argv[i] : "-";
    if (!read_file_or_stdin(sh, file, in, &sh->cmd_tmp_c, err, "uniq")) return 1;
    usize pos = 0, ll = 0; const char *ls = NULL; bool nl = false;
    const char *prev = NULL; usize plen = 0; u64 cnt = 0;
    for (;;) {
        bool have = split_line_at(sh->cmd_tmp_c.data, sh->cmd_tmp_c.len, &pos, &ls, &ll, &nl);
        bool same = have && prev && ll == plen &&
                    (opt_i ? psh_strncasecmp(prev, ls, ll) == 0 : psh_strncmp(prev, ls, ll) == 0);
        if (same) { cnt++; continue; }
        if (prev) {
            bool emit = (!opt_d && !opt_u) || (opt_d && cnt > 1) || (opt_u && cnt == 1);
            if (emit) {
                if (opt_c) { put_pad_u64(out, cnt, 4, true); psh_buf_putc(out, ' '); }
                psh_buf_putn(out, prev, plen); psh_buf_putc(out, '\n');
            }
        }
        if (!have) break;
        prev = ls; plen = ll; cnt = 1;
    }
    return 0;
}

static i32 cmd_tee(PosixShell *sh, int argc, char **argv, const PshBuf *in, PshBuf *out, PshBuf *err) {
    bool append = false;
    int i = 1;
    while (i < argc && psh_strcmp(argv[i], "-a") == 0) { append = true; i++; }
    const char *src_d = in ? in->data : "";
    usize src_l = in ? in->len : 0;
    if (in) psh_buf_putn(out, src_d, src_l);
    for (; i < argc; i++) {
        char abs_p[PSH_MAX_PATH]; psh_resolve_path(sh, argv[i], abs_p, sizeof(abs_p));
        (void)psh_vfs_write(sh, abs_p, src_d, src_l, append, err);
    }
    return 0;
}

static i32 cmd_rev(PosixShell *sh, int argc, char **argv, const PshBuf *in, PshBuf *out, PshBuf *err) {
    const char *file = (argc >= 2) ? argv[1] : "-";
    if (!read_file_or_stdin(sh, file, in, &sh->cmd_tmp_c, err, "rev")) return 1;
    usize pos = 0, ll = 0; const char *ls = NULL; bool nl = false;
    while (split_line_at(sh->cmd_tmp_c.data, sh->cmd_tmp_c.len, &pos, &ls, &ll, &nl)) {
        for (usize k = ll; k > 0; k--) psh_buf_putc(out, ls[k - 1]);
        if (nl) psh_buf_putc(out, '\n');
    }
    return 0;
}

static i32 cmd_seq(int argc, char **argv, PshBuf *out) {
    i64 first = 1, step = 1, last = 1;
    const char *sep = "\n";
    int i = 1;
    while (i < argc && psh_strcmp(argv[i], "-s") == 0 && i + 1 < argc) { sep = argv[++i]; i++; }
    int rem = argc - i;
    if (rem == 1) { psh_parse_i64(argv[i], &last); }
    else if (rem == 2) { psh_parse_i64(argv[i], &first); psh_parse_i64(argv[i + 1], &last); }
    else if (rem >= 3) { psh_parse_i64(argv[i], &first); psh_parse_i64(argv[i + 1], &step); psh_parse_i64(argv[i + 2], &last); }
    else return 1;
    if (step == 0) return 1;
    u32 emitted = 0;
    for (i64 v = first; emitted < 512U; v = (i64)((u64)v + (u64)step)) {
        if ((step > 0 && v > last) || (step < 0 && v < last)) break;
        if (emitted > 0) psh_buf_puts(out, sep);
        psh_buf_put_i64(out, v);
        emitted++;
    }
    if (emitted > 0) psh_buf_putc(out, '\n');
    return 0;
}

static i32 cmd_base64(PosixShell *sh, int argc, char **argv, const PshBuf *in, PshBuf *out, PshBuf *err) {
    static const char b64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    bool decode = false;
    int i = 1;
    while (i < argc && argv[i][0] == '-' && argv[i][1] != 0) {
        if (psh_strcmp(argv[i], "-d") == 0 || psh_strcmp(argv[i], "--decode") == 0) decode = true;
        i++;
    }
    const char *file = (i < argc) ? argv[i] : "-";
    if (!read_file_or_stdin(sh, file, in, &sh->cmd_tmp_c, err, "base64")) return 1;
    const u8 *d = (const u8 *)sh->cmd_tmp_c.data;
    usize len = sh->cmd_tmp_c.len;
    if (!decode) {
        for (usize p = 0; p < len; p += 3) {
            u32 n = ((u32)d[p]) << 16;
            if (p + 1 < len) n |= ((u32)d[p + 1]) << 8;
            if (p + 2 < len) n |= (u32)d[p + 2];
            psh_buf_putc(out, b64[(n >> 18) & 63]);
            psh_buf_putc(out, b64[(n >> 12) & 63]);
            psh_buf_putc(out, (p + 1 < len) ? b64[(n >> 6) & 63] : '=');
            psh_buf_putc(out, (p + 2 < len) ? b64[n & 63] : '=');
        }
        psh_buf_putc(out, '\n');
    } else {
        u32 val = 0; int bits = -8;
        for (usize p = 0; p < len; p++) {
            char c = (char)d[p];
            if (c == '=') break;
            if (psh_isspace(c)) continue;
            i32 v = -1;
            if (c >= 'A' && c <= 'Z') v = c - 'A';
            else if (c >= 'a' && c <= 'z') v = c - 'a' + 26;
            else if (c >= '0' && c <= '9') v = c - '0' + 52;
            else if (c == '+') v = 62;
            else if (c == '/') v = 63;
            if (v < 0) continue;
            val = (val << 6) | (u32)v;
            bits += 6;
            if (bits >= 0) {
                psh_buf_putc(out, (char)((val >> bits) & 0xFFU));
                bits -= 8;
            }
        }
    }
    return 0;
}

static i32 cmd_hexdump(PosixShell *sh, int argc, char **argv, const PshBuf *in, PshBuf *out, PshBuf *err) {
    int i = 1;
    while (i < argc && argv[i][0] == '-' && argv[i][1] != 0) i++;
    const char *file = (i < argc) ? argv[i] : "-";
    if (!read_file_or_stdin(sh, file, in, &sh->cmd_tmp_c, err, argv[0])) return 1;
    const u8 *d = (const u8 *)sh->cmd_tmp_c.data;
    usize len = sh->cmd_tmp_c.len;
    if (len > 512) len = 512;
    for (usize off = 0; off < len; off += 16) {
        psh_buf_put_hex(out, off, 8, false);
        psh_buf_puts(out, "  ");
        for (usize c = 0; c < 16; c++) {
            if (off + c < len) { psh_buf_put_hex(out, d[off + c], 2, false); psh_buf_putc(out, ' '); }
            else psh_buf_puts(out, "   ");
            if (c == 7) psh_buf_putc(out, ' ');
        }
        psh_buf_puts(out, " |");
        for (usize c = 0; c < 16 && off + c < len; c++) {
            u8 b = d[off + c];
            psh_buf_putc(out, (b >= 0x20 && b < 0x7F) ? (char)b : '.');
        }
        psh_buf_puts(out, "|\n");
    }
    return 0;
}

static i32 cmd_cmp(PosixShell *sh, int argc, char **argv, PshBuf *out, PshBuf *err) {
    bool silent = false;
    int i = 1;
    while (i < argc && psh_strcmp(argv[i], "-s") == 0) { silent = true; i++; }
    if (i + 1 >= argc) { psh_buf_puts(err, "usage: cmp [-s] <f1> <f2>\n"); return 2; }
    char a[PSH_MAX_PATH], b[PSH_MAX_PATH];
    psh_resolve_path(sh, argv[i], a, sizeof(a));
    psh_resolve_path(sh, argv[i + 1], b, sizeof(b));
    i64 na = psh_vfs_read(sh, a, sh->sort_arena.data, PSH_IO_CAP);
    i64 nb = psh_vfs_read(sh, b, sh->cmd_tmp_c.data, PSH_IO_CAP);
    if (na < 0 || nb < 0) return 2;
    usize minl = (usize)(na < nb ? na : nb);
    u64 line = 1;
    for (usize p = 0; p < minl; p++) {
        if (sh->sort_arena.data[p] != sh->cmd_tmp_c.data[p]) {
            if (!silent) {
                psh_buf_puts(out, argv[i]); psh_buf_putc(out, ' '); psh_buf_puts(out, argv[i + 1]);
                psh_buf_puts(out, " differ: char "); psh_buf_put_u64(out, p + 1);
                psh_buf_puts(out, ", line "); psh_buf_put_u64(out, line); psh_buf_putc(out, '\n');
            }
            return 1;
        }
        if (sh->sort_arena.data[p] == '\n') line++;
    }
    if (na != nb) return 1;
    return 0;
}

static i32 cmd_diff(PosixShell *sh, int argc, char **argv, PshBuf *out, PshBuf *err) {
    bool brief = false;
    int i = 1;
    while (i < argc && argv[i][0] == '-' && argv[i][1] != 0) {
        if (psh_strcmp(argv[i], "-q") == 0) brief = true;
        i++;
    }
    if (i + 1 >= argc) { psh_buf_puts(err, "usage: diff [-uq] <f1> <f2>\n"); return 2; }
    char a[PSH_MAX_PATH], b[PSH_MAX_PATH];
    psh_resolve_path(sh, argv[i], a, sizeof(a));
    psh_resolve_path(sh, argv[i + 1], b, sizeof(b));
    i64 na = psh_vfs_read(sh, a, sh->sort_arena.data, PSH_IO_CAP);
    i64 nb = psh_vfs_read(sh, b, sh->cmd_tmp_c.data, PSH_IO_CAP);
    if (na < 0 || nb < 0) return 2;
    if (na == nb && psh_strncmp(sh->sort_arena.data, sh->cmd_tmp_c.data, (usize)na) == 0) return 0;
    if (brief) {
        psh_buf_puts(out, "Files "); psh_buf_puts(out, argv[i]);
        psh_buf_puts(out, " and "); psh_buf_puts(out, argv[i + 1]); psh_buf_puts(out, " differ\n");
        return 1;
    }
    psh_buf_puts(out, "--- "); psh_buf_puts(out, argv[i]); psh_buf_putc(out, '\n');
    psh_buf_puts(out, "+++ "); psh_buf_puts(out, argv[i + 1]); psh_buf_putc(out, '\n');
    usize pa = 0, pb = 0, la = 0, lb = 0; const char *sa = NULL, *sb = NULL; bool nla = false, nlb = false;
    for (;;) {
        bool ha = split_line_at(sh->sort_arena.data, (usize)na, &pa, &sa, &la, &nla);
        bool hb = split_line_at(sh->cmd_tmp_c.data, (usize)nb, &pb, &sb, &lb, &nlb);
        if (!ha && !hb) break;
        if (ha && hb && la == lb && psh_strncmp(sa, sb, la) == 0) {
            psh_buf_putc(out, ' '); psh_buf_putn(out, sa, la); psh_buf_putc(out, '\n');
        } else {
            if (ha) { psh_buf_putc(out, '-'); psh_buf_putn(out, sa, la); psh_buf_putc(out, '\n'); }
            if (hb) { psh_buf_putc(out, '+'); psh_buf_putn(out, sb, lb); psh_buf_putc(out, '\n'); }
        }
    }
    return 1;
}

static u32 crc32_calc(const u8 *d, usize n) {
    u32 crc = 0xFFFFFFFFU;
    for (usize i = 0; i < n; i++) {
        crc ^= d[i];
        for (int b = 0; b < 8; b++) crc = (crc & 1U) ? ((crc >> 1) ^ 0xEDB88320U) : (crc >> 1);
    }
    return ~crc;
}

static i32 cmd_cksum(PosixShell *sh, int argc, char **argv, const PshBuf *in, PshBuf *out, PshBuf *err) {
    const char *file = (argc >= 2) ? argv[1] : "-";
    if (!read_file_or_stdin(sh, file, in, &sh->cmd_tmp_c, err, "cksum")) return 1;
    u32 crc = crc32_calc((const u8 *)sh->cmd_tmp_c.data, sh->cmd_tmp_c.len);
    psh_buf_put_u64(out, crc); psh_buf_putc(out, ' ');
    psh_buf_put_u64(out, sh->cmd_tmp_c.len);
    if (argc >= 2) { psh_buf_putc(out, ' '); psh_buf_puts(out, argv[1]); }
    psh_buf_putc(out, '\n');
    return 0;
}

static i32 cmd_awk(PosixShell *sh, int argc, char **argv, const PshBuf *in, PshBuf *out, PshBuf *err) {
    char fs = 0; /* 0 = whitespace */
    int i = 1;
    while (i < argc && argv[i][0] == '-' && argv[i][1] == 'F') {
        const char *fv = argv[i][2] ? argv[i] + 2 : (i + 1 < argc ? argv[++i] : " ");
        fs = fv[0]; i++;
    }
    if (i >= argc) { psh_buf_puts(err, "usage: awk [-F sep] '<prog>' [file]\n"); return 1; }
    const char *prog = argv[i++];
    const char *file = (i < argc) ? argv[i] : "-";
    if (!read_file_or_stdin(sh, file, in, &sh->cmd_tmp_c, err, "awk")) return 1;

    /* Compact POSIX awk subset: supports {print $N}, {s+=$N} END {print s}, /pat/ {print} */
    char pat[64]; pat[0] = 0;
    const char *p = prog;
    while (psh_isspace(*p)) p++;
    if (*p == '/') {
        p++; usize pp = 0;
        while (*p && *p != '/' && pp + 1 < sizeof(pat)) pat[pp++] = *p++;
        pat[pp] = 0;
        if (*p == '/') p++;
    }
    while (psh_isspace(*p)) p++;
    bool do_sum = false;
    int sum_col = 1, print_col = 0;
    bool has_end_print = false;
    if (psh_strncmp(p, "{s+=$", 5) == 0 || psh_strncmp(p, "{sum+=$", 7) == 0) {
        do_sum = true;
        const char *d = p;
        while (*d && *d != '$') d++;
        if (*d == '$') {
            d++; sum_col = 0;
            while (psh_isdigit(*d)) { if (sum_col < 1000) sum_col = sum_col * 10 + (*d - '0'); d++; }
            if (sum_col == 0) sum_col = 1;
        }
        has_end_print = true;
    } else if (psh_strncmp(p, "{print $", 8) == 0 || psh_strncmp(p, "{ print $", 9) == 0) {
        const char *d = p; while (*d && *d != '$') d++;
        if (*d == '$') {
            d++; print_col = 0;
            while (psh_isdigit(*d)) { if (print_col < 1000) print_col = print_col * 10 + (*d - '0'); d++; }
        }
    } else if (psh_strncmp(p, "{print NR", 9) == 0) {
        print_col = -2;
    } else if (psh_strncmp(p, "{print NF", 9) == 0) {
        print_col = -3;
    }

    i64 sum = 0;
    u64 nr = 0;
    usize pos = 0, ll = 0; const char *ls = NULL; bool nl = false;
    while (split_line_at(sh->cmd_tmp_c.data, sh->cmd_tmp_c.len, &pos, &ls, &ll, &nl)) {
        nr++;
        if (pat[0] && !psh_regex_search(pat, ls, ll, false, false, false, false, NULL, NULL)) continue;
        /* Split fields */
        const char *fp[16]; usize fl[16]; int nf = 0;
        usize k = 0;
        if (fs == 0) {
            while (k < ll && nf < 16) {
                while (k < ll && psh_isspace(ls[k])) k++;
                if (k >= ll) break;
                fp[nf] = ls + k;
                while (k < ll && !psh_isspace(ls[k])) k++;
                fl[nf] = (usize)((ls + k) - fp[nf]);
                nf++;
            }
        } else if (ll > 0) {
            for (;;) {
                if (nf >= 16) break;
                fp[nf] = ls + k;
                while (k < ll && ls[k] != fs) k++;
                fl[nf] = (usize)((ls + k) - fp[nf]);
                nf++;
                if (k < ll && ls[k] == fs) k++;
                else break;
            }
        }
        if (do_sum) {
            if (sum_col >= 1 && sum_col <= nf) {
                char nb[32]; usize nl2 = fl[sum_col - 1] < 31 ? fl[sum_col - 1] : 31;
                psh_memcpy(nb, fp[sum_col - 1], nl2); nb[nl2] = 0;
                i64 v = 0; psh_parse_i64(nb, &v);
                sum = (i64)((u64)sum + (u64)v);
            }
        } else if (print_col == 0) {
            psh_buf_putn(out, ls, ll); psh_buf_putc(out, '\n');
        } else if (print_col == -2) {
            psh_buf_put_u64(out, nr); psh_buf_putc(out, '\n');
        } else if (print_col == -3) {
            psh_buf_put_u64(out, (u64)nf); psh_buf_putc(out, '\n');
        } else if (print_col >= 1) {
            if (print_col <= nf) psh_buf_putn(out, fp[print_col - 1], fl[print_col - 1]);
            psh_buf_putc(out, '\n');
        }
    }
    if (has_end_print) {
        psh_buf_put_i64(out, sum);
        psh_buf_putc(out, '\n');
    }
    return 0;
}

static i32 cmd_xargs(PosixShell *sh, int argc, char **argv, const PshBuf *in, PshBuf *out, PshBuf *err) {
    if (!in || in->len == 0) return 0;
    const char *base = (argc >= 2) ? argv[1] : "echo";
    char *nargv[PSH_MAX_ARGS];
    char pool[1024];
    usize pp = 0;
    int nargc = 0;
    nargv[nargc++] = (char *)base;
    for (int i = 2; i < argc && nargc < (int)PSH_MAX_ARGS; i++) nargv[nargc++] = argv[i];
    usize p = 0;
    while (p < in->len && nargc < (int)PSH_MAX_ARGS) {
        while (p < in->len && psh_isspace(in->data[p])) p++;
        if (p >= in->len) break;
        usize s = p;
        while (p < in->len && !psh_isspace(in->data[p])) p++;
        usize l = p - s;
        if (pp + l + 1 >= sizeof(pool)) break;
        nargv[nargc] = pool + pp;
        psh_memcpy(pool + pp, in->data + s, l);
        pool[pp + l] = 0;
        pp += l + 1;
        nargc++;
    }
    return psh_exec_simple_argv(sh, nargc, nargv, NULL, out, err);
}

static i32 cmd_strings(PosixShell *sh, int argc, char **argv, const PshBuf *in, PshBuf *out, PshBuf *err) {
    usize min_n = 4;
    int i = 1;
    if (i + 1 < argc && psh_strcmp(argv[i], "-n") == 0) {
        i64 v = 4; psh_parse_i64(argv[i + 1], &v);
        if (v >= 1 && v <= 64) min_n = (usize)v;
        i += 2;
    }
    const char *file = (i < argc) ? argv[i] : "-";
    if (!read_file_or_stdin(sh, file, in, &sh->cmd_tmp_c, err, "strings")) return 1;
    usize run = 0, start = 0;
    for (usize p = 0; p <= sh->cmd_tmp_c.len; p++) {
        u8 c = (p < sh->cmd_tmp_c.len) ? (u8)sh->cmd_tmp_c.data[p] : 0;
        if (c >= 0x20 && c < 0x7F) {
            if (run == 0) start = p;
            run++;
        } else {
            if (run >= min_n) { psh_buf_putn(out, sh->cmd_tmp_c.data + start, run); psh_buf_putc(out, '\n'); }
            run = 0;
        }
    }
    return 0;
}

/* ==================== System Utilities ==================== */

static i32 cmd_uname(PosixShell *sh, int argc, char **argv, PshBuf *out) {
    bool all = false, s = false, n = false, r = false, m = false, o = false;
    if (argc == 1) s = true;
    for (int i = 1; i < argc; i++) {
        for (int j = 1; argv[i][0] == '-' && argv[i][j]; j++) {
            char c = argv[i][j];
            if (c == 'a') all = true;
            else if (c == 's') s = true;
            else if (c == 'n') n = true;
            else if (c == 'r' || c == 'v') r = true;
            else if (c == 'm' || c == 'p') m = true;
            else if (c == 'o') o = true;
        }
    }
    if (all) s = n = r = m = o = true;
    bool first = true;
    if (s) { psh_buf_puts(out, "Olive"); first = false; }
    if (n) { if (!first) psh_buf_putc(out, ' '); psh_buf_puts(out, psh_var_get(sh, "HOSTNAME")); first = false; }
    if (r) { if (!first) psh_buf_putc(out, ' '); psh_buf_puts(out, "rolling"); first = false; }
    if (m) { if (!first) psh_buf_putc(out, ' '); psh_buf_puts(out, "x86_64"); first = false; }
    if (o) { if (!first) psh_buf_putc(out, ' '); psh_buf_puts(out, "Olive OS"); }
    psh_buf_putc(out, '\n');
    return 0;
}

static i32 cmd_id(PosixShell *sh, int argc, char **argv, PshBuf *out) {
    const char *u = psh_var_get(sh, "USER");
    if (!u[0]) u = "olive";
    if (argc >= 2 && psh_strcmp(argv[1], "-u") == 0) { psh_buf_puts(out, "0\n"); return 0; }
    if (argc >= 2 && psh_strcmp(argv[1], "-g") == 0) { psh_buf_puts(out, "0\n"); return 0; }
    if (argc >= 2 && (psh_strcmp(argv[1], "-un") == 0 || psh_strcmp(argv[1], "-gn") == 0)) {
        psh_buf_puts(out, u); psh_buf_putc(out, '\n'); return 0;
    }
    psh_buf_puts(out, "uid=0("); psh_buf_puts(out, u);
    psh_buf_puts(out, ") gid=0("); psh_buf_puts(out, u);
    psh_buf_puts(out, ") groups=0("); psh_buf_puts(out, u); psh_buf_puts(out, ")\n");
    return 0;
}

static i32 cmd_free(PosixShell *sh, int argc, char **argv, PshBuf *out) {
    bool human = (argc >= 2 && psh_strcmp(argv[1], "-h") == 0);
    OliveSysInfo si; psh_memset(&si, 0, sizeof(si));
    if (!sh->ops.get_sysinfo || !sh->ops.get_sysinfo(sh->ops.ctx, &si)) {
        psh_buf_puts(out, "free: sysinfo unavailable\n"); return 1;
    }
    u64 tot = si.total_mem_bytes, fre = si.free_mem_bytes, used = tot > fre ? tot - fre : 0;
    psh_buf_puts(out, "              total        used        free\nMem:       ");
    if (human) {
        char a[16], b[16], c[16];
        psh_fmt_human(tot, a, sizeof(a)); psh_fmt_human(used, b, sizeof(b)); psh_fmt_human(fre, c, sizeof(c));
        put_pad_str(out, a, 8, true); psh_buf_puts(out, "    ");
        put_pad_str(out, b, 8, true); psh_buf_puts(out, "    ");
        put_pad_str(out, c, 8, true); psh_buf_putc(out, '\n');
    } else {
        put_pad_u64(out, tot / 1024ULL, 8, true); psh_buf_puts(out, "    ");
        put_pad_u64(out, used / 1024ULL, 8, true); psh_buf_puts(out, "    ");
        put_pad_u64(out, fre / 1024ULL, 8, true); psh_buf_putc(out, '\n');
    }
    return 0;
}

/* ==================== Builtin Table & Dispatcher ==================== */

static const char *const k_psh_builtins[] = {
    ":", "true", "false", "echo", "printf", "cd", "pwd", "export", "unset",
    "env", "set", "shift", "alias", "unalias", "read", "test", "[", "expr",
    "eval", ".", "source", "sh", "type", "which", "command", "history",
    "clear", "sleep", "time", "exit", "return", "break", "continue",
    "ls", "mkdir", "rmdir", "touch", "cp", "mv", "rm", "cat", "stat", "chmod",
    "basename", "dirname", "realpath", "readlink", "find", "tree", "du", "df",
    "cmp", "diff", "cksum",
    "head", "tail", "wc", "grep", "egrep", "fgrep", "sed", "cut", "tr",
    "sort", "uniq", "tee", "nl", "rev", "tac", "fold", "hexdump", "od", "xxd",
    "strings", "seq", "yes", "xargs", "awk", "base64",
    "uname", "hostname", "whoami", "id", "nproc", "free", "uptime", "date", "timedatectl", "tz",
    "dmesg", "reboot", "poweroff", "shutdown",
    "clip", "pbcopy", "pbpaste",
    "man", "apropos", "whatis", "vi", "view", "ex", "cc", "occ",
    NULL
};

const char *const *psh_builtin_list(void) {
    return k_psh_builtins;
}

bool psh_is_builtin_or_util(const char *name) {
    if (!name || !name[0]) return false;
    for (int i = 0; k_psh_builtins[i]; i++) {
        if (psh_strcmp(name, k_psh_builtins[i]) == 0) return true;
    }
    return false;
}

i32 psh_dispatch_cmd(PosixShell *sh, const char *raw_cmd, int argc, char **argv,
                     const PshBuf *in, PshBuf *out, PshBuf *err) {
    (void)raw_cmd;
    if (argc <= 0 || !argv[0]) return 0;
    const char *c = argv[0];

    if (psh_strcmp(c, ":") == 0 || psh_strcmp(c, "true") == 0) return 0;
    if (psh_strcmp(c, "false") == 0) return 1;
    if (psh_strcmp(c, "echo") == 0) return cmd_echo(argc, argv, out);
    if (psh_strcmp(c, "printf") == 0) return cmd_printf(argc, argv, out, err);
    if (psh_strcmp(c, "cd") == 0) return cmd_cd(sh, argc, argv, out, err);
    if (psh_strcmp(c, "pwd") == 0) { psh_buf_puts(out, sh->cwd); psh_buf_putc(out, '\n'); return 0; }
    if (psh_strcmp(c, "export") == 0) return cmd_export(sh, argc, argv, out);
    if (psh_strcmp(c, "unset") == 0) return cmd_unset(sh, argc, argv);
    if (psh_strcmp(c, "env") == 0) return cmd_env(sh, argc, argv, in, out, err);
    if (psh_strcmp(c, "set") == 0) return cmd_set(sh, argc, argv, out);
    if (psh_strcmp(c, "shift") == 0) {
        u32 n = 1;
        if (argc >= 2) { i64 v = 1; psh_parse_i64(argv[1], &v); if (v >= 0) n = (u32)v; }
        if (n >= sh->pos.count) sh->pos.count = 0;
        else {
            for (u32 i = n; i < sh->pos.count; i++) psh_copy_lim(sh->pos.args[i - n], sh->pos.args[i], PSH_POS_ARG_MAX);
            sh->pos.count -= n;
        }
        return 0;
    }
    if (psh_strcmp(c, "alias") == 0) return cmd_alias(sh, argc, argv, out);
    if (psh_strcmp(c, "unalias") == 0) return cmd_unalias(sh, argc, argv);
    if (psh_strcmp(c, "read") == 0) {
        const char *vn = "REPLY";
        for (int i = 1; i < argc; i++) if (argv[i][0] != '-') { vn = argv[i]; break; }
        char line[PSH_VAR_VAL_MAX]; usize lp = 0;
        if (in) {
            while (lp < in->len && lp + 1 < sizeof(line) && in->data[lp] != '\n') { line[lp] = in->data[lp]; lp++; }
        }
        line[lp] = 0;
        psh_var_set(sh, vn, line, 0);
        return (in && in->len > 0) ? 0 : 1;
    }
    if (psh_strcmp(c, "test") == 0 || psh_strcmp(c, "[") == 0) return cmd_test(sh, argc, argv, err);
    if (psh_strcmp(c, "expr") == 0) return cmd_expr(sh, argc, argv, out, err);
    if (psh_strcmp(c, "eval") == 0) {
        char buf[512]; buf[0] = 0;
        for (int i = 1; i < argc; i++) {
            if (i > 1) psh_cat_lim(buf, " ", sizeof(buf));
            psh_cat_lim(buf, argv[i], sizeof(buf));
        }
        return psh_exec_script(sh, buf, in, out, err);
    }
    if (psh_strcmp(c, ".") == 0 || psh_strcmp(c, "source") == 0 || psh_strcmp(c, "sh") == 0) {
        return cmd_source_or_sh(sh, argc, argv, in, out, err);
    }
    if (psh_strcmp(c, "type") == 0 || psh_strcmp(c, "which") == 0 || psh_strcmp(c, "command") == 0) {
        int i = 1;
        if (psh_strcmp(c, "command") == 0 && i < argc && psh_strcmp(argv[i], "-v") == 0) i++;
        else if (psh_strcmp(c, "command") == 0 && i < argc) {
            return psh_exec_simple_argv(sh, argc - i, argv + i, in, out, err);
        }
        i32 rc = 0;
        for (; i < argc; i++) {
            if (psh_alias_get(sh, argv[i])) {
                psh_buf_puts(out, argv[i]); psh_buf_puts(out, " is an alias\n");
            } else if (psh_func_get(sh, argv[i])) {
                psh_buf_puts(out, argv[i]); psh_buf_puts(out, " is a shell function\n");
            } else if (psh_is_builtin_or_util(argv[i])) {
                psh_buf_puts(out, argv[i]);
                psh_buf_puts(out, psh_strcmp(c, "which") == 0 ? " (builtin)\n" : " is a shell builtin\n");
            } else {
                psh_buf_puts(err, argv[i]); psh_buf_puts(err, ": not found\n");
                rc = 1;
            }
        }
        return rc;
    }
    if (psh_strcmp(c, "history") == 0) {
        u32 n = psh_hist_count(sh);
        for (u32 i = 0; i < n; i++) {
            put_pad_u64(out, i + 1, 4, true);
            psh_buf_puts(out, "  ");
            psh_buf_puts(out, psh_hist_get(sh, i));
            psh_buf_putc(out, '\n');
        }
        return 0;
    }
    if (psh_strcmp(c, "clear") == 0) {
        if (sh->ops.clear_screen) sh->ops.clear_screen(sh->ops.ctx);
        return 0;
    }
    if (psh_strcmp(c, "sleep") == 0) {
        if (argc < 2) return 1;
        i64 s = 0; psh_parse_i64(argv[1], &s);
        if (s > 0 && s <= 60 && sh->ops.sleep_ms) sh->ops.sleep_ms(sh->ops.ctx, (u64)s * 1000ULL);
        return 0;
    }
    if (psh_strcmp(c, "time") == 0) {
        u64 t0 = sh->ops.get_time_ns ? sh->ops.get_time_ns(sh->ops.ctx) : 0;
        i32 rc = (argc >= 2) ? psh_exec_simple_argv(sh, argc - 1, argv + 1, in, out, err) : 0;
        u64 t1 = sh->ops.get_time_ns ? sh->ops.get_time_ns(sh->ops.ctx) : 0;
        psh_buf_puts(err, "real "); psh_buf_put_u64(err, (t1 - t0) / 1000000ULL); psh_buf_puts(err, "ms\n");
        return rc;
    }
    if (psh_strcmp(c, "break") == 0) {
        i64 n = 1; if (argc >= 2) psh_parse_i64(argv[1], &n);
        sh->flow = PSH_FLOW_BREAK; sh->flow_count = (u32)(n > 0 ? n : 1); return 0;
    }
    if (psh_strcmp(c, "continue") == 0) {
        i64 n = 1; if (argc >= 2) psh_parse_i64(argv[1], &n);
        sh->flow = PSH_FLOW_CONTINUE; sh->flow_count = (u32)(n > 0 ? n : 1); return 0;
    }
    if (psh_strcmp(c, "return") == 0) {
        i64 n = sh->last_status; if (argc >= 2) psh_parse_i64(argv[1], &n);
        sh->flow = PSH_FLOW_RETURN; return (i32)n;
    }
    if (psh_strcmp(c, "exit") == 0) {
        i64 n = sh->last_status; if (argc >= 2) psh_parse_i64(argv[1], &n);
        sh->flow = PSH_FLOW_EXIT; return (i32)n;
    }

    if (psh_strcmp(c, "ls") == 0) return cmd_ls(sh, argc, argv, out, err);
    if (psh_strcmp(c, "cat") == 0) return cmd_cat(sh, argc, argv, in, out, err);
    if (psh_strcmp(c, "mkdir") == 0) return cmd_mkdir(sh, argc, argv, err);
    if (psh_strcmp(c, "rm") == 0) return cmd_rm(sh, argc, argv, err);
    if (psh_strcmp(c, "rmdir") == 0) return cmd_rmdir(sh, argc, argv, err);
    if (psh_strcmp(c, "touch") == 0) return cmd_touch(sh, argc, argv, err);
    if (psh_strcmp(c, "cp") == 0) return cmd_cp(sh, argc, argv, err);
    if (psh_strcmp(c, "mv") == 0) return cmd_mv(sh, argc, argv, err);
    if (psh_strcmp(c, "chmod") == 0) return cmd_chmod(sh, argc, argv, err);
    if (psh_strcmp(c, "stat") == 0) return cmd_stat(sh, argc, argv, out, err);
    if (psh_strcmp(c, "basename") == 0) {
        if (argc < 2) return 1;
        char b[PSH_MAX_PATH]; psh_basename(argv[1], b, sizeof(b));
        if (argc >= 3) {
            usize bl = psh_strlen(b), sl = psh_strlen(argv[2]);
            if (sl > 0 && bl > sl && psh_strcmp(b + bl - sl, argv[2]) == 0) b[bl - sl] = 0;
        }
        psh_buf_puts(out, b); psh_buf_putc(out, '\n'); return 0;
    }
    if (psh_strcmp(c, "dirname") == 0) {
        if (argc < 2) return 1;
        char b[PSH_MAX_PATH]; psh_dirname(argv[1], b, sizeof(b));
        psh_buf_puts(out, b); psh_buf_putc(out, '\n'); return 0;
    }
    if (psh_strcmp(c, "realpath") == 0 || psh_strcmp(c, "readlink") == 0) {
        const char *t = (argc >= 2 && psh_strcmp(argv[1], "-f") == 0 && argc >= 3) ? argv[2] : (argc >= 2 ? argv[1] : ".");
        char b[PSH_MAX_PATH]; psh_resolve_path(sh, t, b, sizeof(b));
        psh_buf_puts(out, b); psh_buf_putc(out, '\n'); return 0;
    }
    if (psh_strcmp(c, "find") == 0) return cmd_find(sh, argc, argv, out);
    if (psh_strcmp(c, "tree") == 0) return cmd_tree(sh, argc, argv, out);
    if (psh_strcmp(c, "df") == 0) return cmd_df(sh, out);
    if (psh_strcmp(c, "du") == 0) return cmd_du(sh, argc, argv, out);
    if (psh_strcmp(c, "cmp") == 0) return cmd_cmp(sh, argc, argv, out, err);
    if (psh_strcmp(c, "diff") == 0) return cmd_diff(sh, argc, argv, out, err);
    if (psh_strcmp(c, "cksum") == 0) return cmd_cksum(sh, argc, argv, in, out, err);

    if (psh_strcmp(c, "head") == 0) return cmd_head_tail(sh, argc, argv, in, out, err, false);
    if (psh_strcmp(c, "tail") == 0) return cmd_head_tail(sh, argc, argv, in, out, err, true);
    if (psh_strcmp(c, "wc") == 0) return cmd_wc(sh, argc, argv, in, out, err);
    if (psh_strcmp(c, "grep") == 0 || psh_strcmp(c, "egrep") == 0 || psh_strcmp(c, "fgrep") == 0) {
        return cmd_grep(sh, argc, argv, in, out, err);
    }
    if (psh_strcmp(c, "sed") == 0) return cmd_sed(sh, argc, argv, in, out, err);
    if (psh_strcmp(c, "cut") == 0) return cmd_cut(sh, argc, argv, in, out, err);
    if (psh_strcmp(c, "tr") == 0) return cmd_tr(argc, argv, in, out, err);
    if (psh_strcmp(c, "sort") == 0) return cmd_sort(sh, argc, argv, in, out, err);
    if (psh_strcmp(c, "uniq") == 0) return cmd_uniq(sh, argc, argv, in, out, err);
    if (psh_strcmp(c, "tee") == 0) return cmd_tee(sh, argc, argv, in, out, err);
    if (psh_strcmp(c, "nl") == 0) {
        const char *file = (argc >= 2) ? argv[1] : "-";
        if (!read_file_or_stdin(sh, file, in, &sh->cmd_tmp_c, err, "nl")) return 1;
        usize pos = 0, ll = 0; const char *ls = NULL; bool nl = false; u64 ln = 1;
        while (split_line_at(sh->cmd_tmp_c.data, sh->cmd_tmp_c.len, &pos, &ls, &ll, &nl)) {
            if (ll > 0) { put_pad_u64(out, ln++, 6, true); psh_buf_putc(out, '\t'); }
            else psh_buf_puts(out, "       ");
            psh_buf_putn(out, ls, ll); if (nl) psh_buf_putc(out, '\n');
        }
        return 0;
    }
    if (psh_strcmp(c, "rev") == 0) return cmd_rev(sh, argc, argv, in, out, err);
    if (psh_strcmp(c, "tac") == 0) {
        const char *file = (argc >= 2) ? argv[1] : "-";
        if (!read_file_or_stdin(sh, file, in, &sh->sort_arena, err, "tac")) return 1;
        usize offs[256], lens[256]; int nl_cnt = 0;
        usize pos = 0, ll = 0; const char *ls = NULL; bool nl = false;
        while (nl_cnt < 256 && split_line_at(sh->sort_arena.data, sh->sort_arena.len, &pos, &ls, &ll, &nl)) {
            offs[nl_cnt] = (usize)(ls - sh->sort_arena.data); lens[nl_cnt] = ll; nl_cnt++;
        }
        for (int k = nl_cnt - 1; k >= 0; k--) {
            psh_buf_putn(out, sh->sort_arena.data + offs[k], lens[k]);
            psh_buf_putc(out, '\n');
        }
        return 0;
    }
    if (psh_strcmp(c, "fold") == 0) {
        usize w = 80; int i = 1;
        if (i + 1 < argc && psh_strcmp(argv[i], "-w") == 0) { i64 v = 80; psh_parse_i64(argv[i + 1], &v); if (v > 0) w = (usize)v; i += 2; }
        const char *file = (i < argc) ? argv[i] : "-";
        if (!read_file_or_stdin(sh, file, in, &sh->cmd_tmp_c, err, "fold")) return 1;
        usize col = 0;
        for (usize p = 0; p < sh->cmd_tmp_c.len; p++) {
            char ch = sh->cmd_tmp_c.data[p];
            if (ch == '\n') { psh_buf_putc(out, '\n'); col = 0; continue; }
            if (col >= w) { psh_buf_putc(out, '\n'); col = 0; }
            psh_buf_putc(out, ch); col++;
        }
        return 0;
    }
    if (psh_strcmp(c, "hexdump") == 0 || psh_strcmp(c, "od") == 0 || psh_strcmp(c, "xxd") == 0) {
        return cmd_hexdump(sh, argc, argv, in, out, err);
    }
    if (psh_strcmp(c, "strings") == 0) return cmd_strings(sh, argc, argv, in, out, err);
    if (psh_strcmp(c, "seq") == 0) return cmd_seq(argc, argv, out);
    if (psh_strcmp(c, "yes") == 0) {
        const char *msg = (argc >= 2) ? argv[1] : "y";
        for (int k = 0; k < 256; k++) { psh_buf_puts(out, msg); psh_buf_putc(out, '\n'); }
        return 0;
    }
    if (psh_strcmp(c, "xargs") == 0) return cmd_xargs(sh, argc, argv, in, out, err);
    if (psh_strcmp(c, "awk") == 0) return cmd_awk(sh, argc, argv, in, out, err);
    if (psh_strcmp(c, "base64") == 0) return cmd_base64(sh, argc, argv, in, out, err);

    if (psh_strcmp(c, "uname") == 0) return cmd_uname(sh, argc, argv, out);
    if (psh_strcmp(c, "hostname") == 0) { psh_buf_puts(out, psh_var_get(sh, "HOSTNAME")); psh_buf_putc(out, '\n'); return 0; }
    if (psh_strcmp(c, "whoami") == 0) { psh_buf_puts(out, psh_var_get(sh, "USER")); psh_buf_putc(out, '\n'); return 0; }
    if (psh_strcmp(c, "id") == 0) return cmd_id(sh, argc, argv, out);
    if (psh_strcmp(c, "nproc") == 0) {
        OliveSysInfo si; psh_memset(&si, 0, sizeof(si));
        u64 nc = (sh->ops.get_sysinfo && sh->ops.get_sysinfo(sh->ops.ctx, &si)) ? si.cpu_count : 1;
        psh_buf_put_u64(out, nc); psh_buf_putc(out, '\n'); return 0;
    }
    if (psh_strcmp(c, "free") == 0) return cmd_free(sh, argc, argv, out);
    if (psh_strcmp(c, "uptime") == 0) {
        u64 now = sh->ops.get_time_ns ? sh->ops.get_time_ns(sh->ops.ctx) : 0;
        u64 s = now >= sh->boot_ns ? (now - sh->boot_ns) / 1000000000ULL : 0;
        psh_buf_puts(out, "up "); psh_buf_put_u64(out, s); psh_buf_puts(out, " s\n"); return 0;
    }
    if (psh_strcmp(c, "date") == 0) {
        bool use_utc = false;
        const char *fmt = NULL;
        const char *parse_spec = NULL;
        const char *set_spec = NULL;
        for (int i = 1; i < argc; i++) {
            const char *a = argv[i];
            if (psh_strcmp(a, "-u") == 0 || psh_strcmp(a, "--utc") == 0 || psh_strcmp(a, "--universal") == 0) {
                use_utc = true;
            } else if (psh_strcmp(a, "-I") == 0 || psh_strcmp(a, "--iso-8601") == 0) {
                fmt = "%F";
            } else if (psh_strcmp(a, "-R") == 0 || psh_strcmp(a, "--rfc-2822") == 0) {
                fmt = "%a, %d %b %Y %H:%M:%S %z";
            } else if ((psh_strcmp(a, "-d") == 0 || psh_strcmp(a, "--date") == 0) && i + 1 < argc) {
                parse_spec = argv[++i];
            } else if ((psh_strcmp(a, "-s") == 0 || psh_strcmp(a, "--set") == 0) && i + 1 < argc) {
                set_spec = argv[++i];
            } else if (a[0] == '+') {
                fmt = a + 1;
            } else {
                psh_buf_puts(err, "date: unsupported option: ");
                psh_buf_puts(err, a);
                psh_buf_putc(err, '\n');
                return 1;
            }
        }

        OliveTimeInfo ti;
        olive_tz_zero(&ti, sizeof(ti));
        bool have_ti = (sh->ops.get_time_info && sh->ops.get_time_info(sh->ops.ctx, &ti));
        if (!have_ti) {
            olive_tz_resolve("UTC", &ti);
            ti.unix_sec = sh->ops.get_time_ns ? (sh->ops.get_time_ns(sh->ops.ctx) / 1000000000ULL) : 0ULL;
            ti.wall_valid = 0U;
        }
        if (use_utc) {
            olive_tz_resolve("UTC", &ti);
        } else {
            const char *tz_env = psh_var_get(sh, "TZ");
            if (tz_env && tz_env[0]) {
                OliveTimeInfo env_ti;
                olive_tz_zero(&env_ti, sizeof(env_ti));
                if (olive_tz_resolve(tz_env, &env_ti)) {
                    env_ti.unix_sec = ti.unix_sec;
                    env_ti.wall_valid = ti.wall_valid;
                    ti = env_ti;
                }
            }
        }

        if (set_spec) {
            u64 target_u = 0;
            if (!olive_parse_datetime_str(set_spec, &ti, &target_u)) {
                psh_buf_puts(err, "date: invalid date: ");
                psh_buf_puts(err, set_spec);
                psh_buf_putc(err, '\n');
                return 1;
            }
            if (!sh->ops.set_wall_time) {
                psh_buf_puts(err, "date: cannot set clock in this context\n");
                return 1;
            }
            i64 rc = sh->ops.set_wall_time(sh->ops.ctx, target_u);
            if (rc != OLIVE_OK) {
                psh_buf_puts(err, "date: permission denied or out of range\n");
                return 1;
            }
            ti.unix_sec = target_u;
            ti.wall_valid = 1U;
        }

        u64 ep = ti.unix_sec;
        if (parse_spec) {
            if (!olive_parse_datetime_str(parse_spec, &ti, &ep)) {
                psh_buf_puts(err, "date: invalid date: ");
                psh_buf_puts(err, parse_spec);
                psh_buf_putc(err, '\n');
                return 1;
            }
        }
        OliveDateTime dt;
        olive_unix_to_datetime(ep, &ti, &dt);
        char dbuf[160];
        olive_format_datetime(&dt, ep, fmt ? fmt : "%a %b %e %H:%M:%S %Z %Y", dbuf, sizeof(dbuf));
        psh_buf_puts(out, dbuf);
        psh_buf_putc(out, '\n');
        return 0;
    }
    if (psh_strcmp(c, "timedatectl") == 0 || psh_strcmp(c, "tz") == 0) {
        const char *sub = (argc >= 2) ? argv[1] : "status";
        if (psh_strcmp(sub, "list-timezones") == 0 || psh_strcmp(sub, "list") == 0) {
            const char *flt = (argc >= 3) ? argv[2] : "";
            const OliveTzEntry *tbl = olive_tz_table();
            usize cnt = olive_tz_count();
            for (usize i = 0; i < cnt; i++) {
                if (!flt[0] || olive_tz_contains_ci(tbl[i].name, flt) ||
                    olive_tz_contains_ci(tbl[i].std_abbr, flt) ||
                    olive_tz_contains_ci(tbl[i].region, flt)) {
                    psh_buf_puts(out, tbl[i].name);
                    psh_buf_putc(out, '\n');
                }
            }
            return 0;
        }
        if (psh_strcmp(sub, "set-timezone") == 0 || psh_strcmp(sub, "set") == 0) {
            if (argc < 3) {
                psh_buf_puts(err, "usage: timedatectl set-timezone <Zone>\n");
                return 1;
            }
            OliveTimeInfo chk;
            olive_tz_zero(&chk, sizeof(chk));
            if (!olive_tz_resolve(argv[2], &chk)) {
                psh_buf_puts(err, "timedatectl: unknown time zone: ");
                psh_buf_puts(err, argv[2]);
                psh_buf_putc(err, '\n');
                return 1;
            }
            if (!sh->ops.set_timezone) {
                psh_buf_puts(err, "timedatectl: cannot change timezone in this context\n");
                return 1;
            }
            i64 rc = sh->ops.set_timezone(sh->ops.ctx, argv[2]);
            if (rc != OLIVE_OK) {
                psh_buf_puts(err, "timedatectl: failed to set time zone\n");
                return 1;
            }
            psh_buf_puts(out, "Time zone set to ");
            psh_buf_puts(out, chk.tz_name);
            psh_buf_putc(out, '\n');
            return 0;
        }
        if (psh_strcmp(sub, "set-time") == 0) {
            if (argc < 3) {
                psh_buf_puts(err, "usage: timedatectl set-time \"YYYY-MM-DD HH:MM:SS\"\n");
                return 1;
            }
            char spec[64];
            spec[0] = 0;
            for (int i = 2; i < argc; i++) {
                if (i > 2) psh_cat_lim(spec, " ", sizeof(spec));
                psh_cat_lim(spec, argv[i], sizeof(spec));
            }
            OliveTimeInfo ti;
            olive_tz_zero(&ti, sizeof(ti));
            if (!sh->ops.get_time_info || !sh->ops.get_time_info(sh->ops.ctx, &ti)) {
                olive_tz_resolve("UTC", &ti);
            }
            u64 target_u = 0;
            if (!olive_parse_datetime_str(spec, &ti, &target_u)) {
                psh_buf_puts(err, "timedatectl: invalid time: ");
                psh_buf_puts(err, spec);
                psh_buf_putc(err, '\n');
                return 1;
            }
            if (!sh->ops.set_wall_time || sh->ops.set_wall_time(sh->ops.ctx, target_u) != OLIVE_OK) {
                psh_buf_puts(err, "timedatectl: failed to set system time\n");
                return 1;
            }
            psh_buf_puts(out, "System time updated (epoch ");
            psh_buf_put_u64(out, target_u);
            psh_buf_puts(out, " UTC)\n");
            return 0;
        }
        /* status */
        OliveTimeInfo ti;
        olive_tz_zero(&ti, sizeof(ti));
        if (!sh->ops.get_time_info || !sh->ops.get_time_info(sh->ops.ctx, &ti)) {
            olive_tz_resolve("UTC", &ti);
            ti.wall_valid = 0U;
        }
        OliveTimeInfo utc_ti;
        olive_tz_zero(&utc_ti, sizeof(utc_ti));
        olive_tz_resolve("UTC", &utc_ti);
        OliveDateTime ldt, udt;
        olive_unix_to_datetime(ti.unix_sec, &ti, &ldt);
        olive_unix_to_datetime(ti.unix_sec, &utc_ti, &udt);
        char lbuf[64], ubuf[64], obuf[8];
        olive_format_datetime(&ldt, ti.unix_sec, "%a %Y-%m-%d %H:%M:%S %Z", lbuf, sizeof(lbuf));
        olive_format_datetime(&udt, ti.unix_sec, "%a %Y-%m-%d %H:%M:%S UTC", ubuf, sizeof(ubuf));
        olive_format_offset(ldt.tz_offset_min, false, obuf, sizeof(obuf));
        psh_buf_puts(out, "      Local time: "); psh_buf_puts(out, lbuf); psh_buf_putc(out, '\n');
        psh_buf_puts(out, "  Universal time: "); psh_buf_puts(out, ubuf); psh_buf_putc(out, '\n');
        psh_buf_puts(out, "       Time zone: "); psh_buf_puts(out, ti.tz_name);
        psh_buf_puts(out, " ("); psh_buf_puts(out, ldt.tz_abbr); psh_buf_puts(out, ", ");
        psh_buf_puts(out, obuf); psh_buf_puts(out, ")\n");
        psh_buf_puts(out, "      DST active: "); psh_buf_puts(out, ldt.is_dst ? "yes\n" : "no\n");
        psh_buf_puts(out, "      Wall clock: "); psh_buf_puts(out, ti.wall_valid ? "synchronized" : "unavailable");
        if (ti.wall_valid) {
            psh_buf_puts(out, " (epoch "); psh_buf_put_u64(out, ti.unix_sec); psh_buf_putc(out, ')');
        }
        psh_buf_putc(out, '\n');
        return 0;
    }
    if (psh_strcmp(c, "dmesg") == 0) {
        if (sh->ops.get_diag) {
            i64 n = sh->ops.get_diag(sh->ops.ctx, OLIVE_DIAG_KLOG, sh->diag_buf, sizeof(sh->diag_buf) - 1);
            if (n > 0) { sh->diag_buf[n] = 0; psh_buf_putn(out, sh->diag_buf, (usize)n); return 0; }
        }
        psh_buf_puts(err, "dmesg: unavailable\n"); return 1;
    }
    if (psh_strcmp(c, "reboot") == 0) {
        psh_buf_puts(out, "Rebooting...\n");
        if (sh->ops.power_action) sh->ops.power_action(sh->ops.ctx, PSH_PWR_REBOOT);
        return 0;
    }
    if (psh_strcmp(c, "poweroff") == 0 || psh_strcmp(c, "shutdown") == 0) {
        psh_buf_puts(out, "Shutting down...\n");
        if (sh->ops.power_action) sh->ops.power_action(sh->ops.ctx, PSH_PWR_POWEROFF);
        return 0;
    }

    if (psh_strcmp(c, "pbcopy") == 0) {
        if (!sh->ops.clip_set) { psh_buf_puts(err, "pbcopy: clipboard unavailable\n"); return 1; }
        u32 flags = 0U;
        const char *mime = "text/plain";
        bool do_clear = false;
        int ai = 1;
        while (ai < argc && argv[ai][0] == '-') {
            if (psh_strcmp(argv[ai], "-s") == 0) { flags |= OLIVE_CLIP_FLAG_SENSITIVE; ai++; }
            else if (psh_strcmp(argv[ai], "-c") == 0) { do_clear = true; ai++; }
            else if (psh_strcmp(argv[ai], "-m") == 0 && ai + 1 < argc) { mime = argv[++ai]; ai++; }
            else if (psh_strcmp(argv[ai], "--") == 0) { ai++; break; }
            else break;
        }
        if (do_clear) {
            i64 crc = sh->ops.clip_clear ? sh->ops.clip_clear(sh->ops.ctx, true) : OLIVE_ERR_INVAL;
            if (crc == OLIVE_ERR_ACCESS) { psh_buf_puts(err, "pbcopy: permission denied (window not focused)\n"); return 1; }
            return crc == OLIVE_OK ? 0 : 1;
        }
        PshBuf *src = &sh->cmd_tmp_a;
        src->len = 0; src->trunc = false; src->data[0] = 0;
        if (ai < argc) {
            for (int i = ai; i < argc; i++) {
                if (i > ai) psh_buf_putc(src, ' ');
                psh_buf_puts(src, argv[i]);
            }
        } else if (in && in->len > 0) {
            psh_buf_putn(src, in->data, in->len);
        }
        if (src->len == 0) {
            psh_buf_puts(err, "pbcopy: empty input\n");
            return 1;
        }
        i64 rc = sh->ops.clip_set(sh->ops.ctx, src->data, src->len, mime, flags);
        if (flags & OLIVE_CLIP_FLAG_SENSITIVE) clip_scrub_mem(src->data, src->len);
        if (rc == OLIVE_ERR_ACCESS) {
            psh_buf_puts(err, "pbcopy: permission denied (window not focused)\n");
            return 1;
        }
        if (rc != OLIVE_OK) { psh_buf_puts(err, "pbcopy: failed\n"); return 1; }
        return 0;
    }
    if (psh_strcmp(c, "pbpaste") == 0) {
        if (!sh->ops.clip_get) { psh_buf_puts(err, "pbpaste: clipboard unavailable\n"); return 1; }
        u32 idx = 0U;
        if (argc > 1) {
            i64 parsed = 0;
            if (!psh_parse_i64(argv[1], &parsed) || parsed < 0) {
                psh_buf_puts(err, "pbpaste: invalid index\n");
                return 1;
            }
            idx = (u32)parsed;
        }
        u32 flags = 0U, seq = 0U;
        char mime[OLIVE_CLIP_MIME_MAX];
        i64 n = sh->ops.clip_get(sh->ops.ctx, idx, sh->cmd_tmp_a.data, sizeof(sh->cmd_tmp_a.data),
                                 mime, sizeof(mime), &flags, &seq);
        if (n == OLIVE_ERR_ACCESS) {
            psh_buf_puts(err, "pbpaste: permission denied (window not focused)\n");
            return 1;
        }
        if (n < 0) {
            psh_buf_puts(err, "pbpaste: clipboard empty\n");
            return 1;
        }
        psh_buf_putn(out, sh->cmd_tmp_a.data, (usize)n);
        if (flags & OLIVE_CLIP_FLAG_SENSITIVE) clip_scrub_mem(sh->cmd_tmp_a.data, (usize)n);
        return 0;
    }
    if (psh_strcmp(c, "clip") == 0) {
        const char *sub = (argc > 1) ? argv[1] : "list";
        if (psh_strcmp(sub, "info") == 0) {
            if (!sh->ops.clip_info) { psh_buf_puts(err, "clip: unavailable\n"); return 1; }
            u32 seq = 0U, cnt = 0U, alen = 0U;
            if (!sh->ops.clip_info(sh->ops.ctx, &seq, &cnt, &alen)) {
                psh_buf_puts(err, "clip: info failed\n"); return 1;
            }
            psh_buf_puts(out, "seq="); psh_buf_put_u64(out, seq);
            psh_buf_puts(out, " entries="); psh_buf_put_u64(out, cnt);
            psh_buf_puts(out, " active_bytes="); psh_buf_put_u64(out, alen);
            psh_buf_putc(out, '\n');
            return 0;
        }
        if (psh_strcmp(sub, "list") == 0) {
            if (!sh->ops.clip_list) { psh_buf_puts(err, "clip: unavailable\n"); return 1; }
            OliveClipMeta items[OLIVE_CLIP_HIST_MAX];
            i32 cnt = sh->ops.clip_list(sh->ops.ctx, items, (i32)OLIVE_CLIP_HIST_MAX);
            if (cnt == OLIVE_ERR_ACCESS) {
                psh_buf_puts(err, "clip: permission denied (window not focused)\n");
                return 1;
            }
            if (cnt < 0) { psh_buf_puts(err, "clip: list failed\n"); return 1; }
            if (cnt == 0) { psh_buf_puts(out, "(clipboard empty)\n"); return 0; }
            for (i32 i = 0; i < cnt; i++) {
                const OliveClipMeta *m = &items[i];
                psh_buf_put_u64(out, (u64)i);
                psh_buf_puts(out, (m->flags & OLIVE_CLIP_FLAG_PINNED) ? "* " : "  ");
                psh_buf_puts(out, m->mime);
                psh_buf_putc(out, ' ');
                psh_buf_put_u64(out, m->len);
                psh_buf_puts(out, "B ");
                if (m->flags & OLIVE_CLIP_FLAG_SENSITIVE) {
                    psh_buf_puts(out, "[ttl ");
                    psh_buf_put_u64(out, m->ttl_left_sec);
                    psh_buf_puts(out, "s] ");
                }
                psh_buf_puts(out, m->preview);
                psh_buf_putc(out, '\n');
            }
            return 0;
        }
        if (psh_strcmp(sub, "get") == 0) {
            if (!sh->ops.clip_get) { psh_buf_puts(err, "clip: unavailable\n"); return 1; }
            u32 idx = 0U;
            if (argc > 2) {
                i64 parsed = 0;
                if (!psh_parse_i64(argv[2], &parsed) || parsed < 0) { psh_buf_puts(err, "clip: invalid index\n"); return 1; }
                idx = (u32)parsed;
            }
            u32 flags = 0U, seq = 0U;
            char mime[OLIVE_CLIP_MIME_MAX];
            i64 n = sh->ops.clip_get(sh->ops.ctx, idx, sh->cmd_tmp_a.data, sizeof(sh->cmd_tmp_a.data),
                                     mime, sizeof(mime), &flags, &seq);
            if (n == OLIVE_ERR_ACCESS) { psh_buf_puts(err, "clip: permission denied (window not focused)\n"); return 1; }
            if (n < 0) { psh_buf_puts(err, "clip: empty\n"); return 1; }
            psh_buf_putn(out, sh->cmd_tmp_a.data, (usize)n);
            if (flags & OLIVE_CLIP_FLAG_SENSITIVE) clip_scrub_mem(sh->cmd_tmp_a.data, (usize)n);
            return 0;
        }
        if (psh_strcmp(sub, "set") == 0) {
            if (!sh->ops.clip_set) { psh_buf_puts(err, "clip: unavailable\n"); return 1; }
            u32 flags = 0U;
            const char *mime = "text/plain";
            int ai = 2;
            while (ai < argc && argv[ai][0] == '-') {
                if (psh_strcmp(argv[ai], "-s") == 0) { flags |= OLIVE_CLIP_FLAG_SENSITIVE; ai++; }
                else if (psh_strcmp(argv[ai], "-m") == 0 && ai + 1 < argc) { mime = argv[++ai]; ai++; }
                else if (psh_strcmp(argv[ai], "--") == 0) { ai++; break; }
                else break;
            }
            PshBuf *src = &sh->cmd_tmp_a;
            src->len = 0; src->trunc = false; src->data[0] = 0;
            if (ai < argc) {
                for (int i = ai; i < argc; i++) {
                    if (i > ai) psh_buf_putc(src, ' ');
                    psh_buf_puts(src, argv[i]);
                }
            } else if (in && in->len > 0) {
                psh_buf_putn(src, in->data, in->len);
            }
            if (src->len == 0) { psh_buf_puts(err, "clip set: empty input\n"); return 1; }
            i64 rc = sh->ops.clip_set(sh->ops.ctx, src->data, src->len, mime, flags);
            if (flags & OLIVE_CLIP_FLAG_SENSITIVE) clip_scrub_mem(src->data, src->len);
            if (rc == OLIVE_ERR_ACCESS) { psh_buf_puts(err, "clip: permission denied (window not focused)\n"); return 1; }
            return rc == OLIVE_OK ? 0 : 1;
        }
        if (psh_strcmp(sub, "select") == 0 || psh_strcmp(sub, "pin") == 0 || psh_strcmp(sub, "delete") == 0) {
            if (!sh->ops.clip_select) { psh_buf_puts(err, "clip: unavailable\n"); return 1; }
            i64 idx = 0;
            if (argc < 3 || !psh_parse_i64(argv[2], &idx) || idx < 0) {
                psh_buf_puts(err, "clip: usage: clip "); psh_buf_puts(err, sub); psh_buf_puts(err, " <idx>\n");
                return 1;
            }
            u32 act = psh_strcmp(sub, "pin") == 0 ? OLIVE_CLIP_SEL_PIN
                    : (psh_strcmp(sub, "delete") == 0 ? OLIVE_CLIP_SEL_DELETE : OLIVE_CLIP_SEL_PROMOTE);
            i64 rc = sh->ops.clip_select(sh->ops.ctx, (u32)idx, act);
            if (rc == OLIVE_ERR_ACCESS) { psh_buf_puts(err, "clip: permission denied (window not focused)\n"); return 1; }
            if (rc != OLIVE_OK) { psh_buf_puts(err, "clip: operation failed\n"); return 1; }
            return 0;
        }
        if (psh_strcmp(sub, "clear") == 0) {
            if (!sh->ops.clip_clear) { psh_buf_puts(err, "clip: unavailable\n"); return 1; }
            bool all = (argc > 2 && (psh_strcmp(argv[2], "-a") == 0 || psh_strcmp(argv[2], "--all") == 0));
            i64 rc = sh->ops.clip_clear(sh->ops.ctx, all);
            if (rc == OLIVE_ERR_ACCESS) { psh_buf_puts(err, "clip: permission denied (window not focused)\n"); return 1; }
            return rc == OLIVE_OK ? 0 : 1;
        }
        psh_buf_puts(err, "usage: clip [list|info|get [idx]|set [-s] [-m mime] [text...]|select <idx>|pin <idx>|delete <idx>|clear [-a]]\n");
        return 1;
    }

    if (psh_strcmp(c, "man") == 0) return man_cmd_man(sh, argc, argv, out, err);
    if (psh_strcmp(c, "apropos") == 0) return man_cmd_apropos(sh, argc, argv, out, err);
    if (psh_strcmp(c, "whatis") == 0) return man_cmd_whatis(sh, argc, argv, out, err);
    if (psh_strcmp(c, "vi") == 0 || psh_strcmp(c, "view") == 0 || psh_strcmp(c, "ex") == 0) {
        bool has_c = false;
        bool ro = (psh_strcmp(c, "view") == 0);
        const char *file = NULL;
        for (int i = 1; i < argc; i++) {
            if (psh_strcmp(argv[i], "-c") == 0) { has_c = true; if (i + 1 < argc) i++; }
            else if (psh_strcmp(argv[i], "-R") == 0) { ro = true; }
            else if (argv[i][0] != '-') { file = argv[i]; }
        }
        if (has_c || sh->in_pipeline || psh_strcmp(c, "ex") == 0 || !sh->ops.launch_vi) {
            return vi_cmd_batch(sh, argc, argv, out, err);
        }
        return sh->ops.launch_vi(sh->ops.ctx, file, ro);
    }

    if (psh_strcmp(c, "cc") == 0 || psh_strcmp(c, "occ") == 0) {
        return occ_cmd_cc(sh, argc, argv, out, err);
    }

    /* Direct execution of compiled ELF64 binaries stored in VFS (e.g. /tmp/hello or /mnt/volN/app.elf) */
    if (sh->ops.exec_elf) {
        char abs_p[PSH_MAX_PATH];
        psh_resolve_path(sh, c, abs_p, sizeof(abs_p));
        PshVfsEntry st;
        if (psh_vfs_stat(sh, abs_p, &st) && !st.is_dir && st.size >= 64) {
            i32 mvol = -1;
            const char *msub = "/";
            if (psh_is_mnt_path(abs_p, &mvol, &msub) && sh->ops.stor_read && mvol >= 0 &&
                st.size <= OCC_MAX_ELF) {
                usize ecap = 0;
                u8 *ebuf = occ_shared_elf_buf(&ecap);
                if (ebuf && st.size <= ecap) {
                    u32 off = 0;
                    bool ok = true;
                    while (off < st.size) {
                        u32 chunk = st.size - off;
                        if (chunk > 8192U) chunk = 8192U;
                        i64 rg = sh->ops.stor_read(sh->ops.ctx, (u32)mvol, msub, off, ebuf + off, chunk);
                        if (rg != (i64)chunk) { ok = false; break; }
                        off += chunk;
                    }
                    if (ok &&
                        ebuf[0] == 0x7F && ebuf[1] == 'E' && ebuf[2] == 'L' && ebuf[3] == 'F') {
                        return sh->ops.exec_elf(sh->ops.ctx, c, ebuf, (usize)st.size, out, err);
                    }
                }
            }
            if (st.size < PSH_IO_CAP) {
                i64 got = psh_vfs_read(sh, abs_p, sh->cmd_tmp_c.data, PSH_IO_CAP);
                if (got >= 64 &&
                    (u8)sh->cmd_tmp_c.data[0] == 0x7F &&
                    sh->cmd_tmp_c.data[1] == 'E' &&
                    sh->cmd_tmp_c.data[2] == 'L' &&
                    sh->cmd_tmp_c.data[3] == 'F') {
                    return sh->ops.exec_elf(sh->ops.ctx, c, (const u8 *)sh->cmd_tmp_c.data, (usize)got, out, err);
                }
            }
        }
    }

    psh_buf_puts(err, c);
    psh_buf_puts(err, ": command not found (try 'help')\n");
    return 127;
}
