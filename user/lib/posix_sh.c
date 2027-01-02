#include "posix_sh.h"

/* Freestanding pure-integer POSIX shell engine.
 * Zero libc, zero malloc, zero float/SSE, bounded stack & recursion depth. */

/* ==================== Memory & String Helpers ==================== */

void psh_memset(void *dst, int v, usize n) {
    u8 *p = (u8 *)dst;
    u8 b = (u8)v;
    while (n--) *p++ = b;
}

void psh_memcpy(void *dst, const void *src, usize n) {
    u8 *d = (u8 *)dst;
    const u8 *s = (const u8 *)src;
    if (d == s || n == 0) return;
    if (d < s) {
        while (n--) *d++ = *s++;
    } else {
        d += n;
        s += n;
        while (n--) *--d = *--s;
    }
}

usize psh_strlen(const char *s) {
    usize n = 0;
    if (!s) return 0;
    while (s[n]) n++;
    return n;
}

char psh_tolower(char c) {
    return (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c;
}

char psh_toupper(char c) {
    return (c >= 'a' && c <= 'z') ? (char)(c - 32) : c;
}

bool psh_isdigit(char c)  { return c >= '0' && c <= '9'; }
bool psh_isalpha(char c)  { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }
bool psh_isalnum(char c)  { return psh_isalpha(c) || psh_isdigit(c); }
bool psh_isxdigit(char c) { return psh_isdigit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'); }
bool psh_isspace(char c)  { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\v' || c == '\f'; }
bool psh_is_name_start(char c) { return psh_isalpha(c) || c == '_'; }
bool psh_is_name_char(char c)  { return psh_isalnum(c) || c == '_'; }

i32 psh_strcmp(const char *a, const char *b) {
    while (*a && *a == *b) { a++; b++; }
    return (i32)(u8)*a - (i32)(u8)*b;
}

i32 psh_strncmp(const char *a, const char *b, usize n) {
    for (usize i = 0; i < n; i++) {
        if (a[i] != b[i] || a[i] == 0) return (i32)(u8)a[i] - (i32)(u8)b[i];
    }
    return 0;
}

i32 psh_strcasecmp(const char *a, const char *b) {
    while (*a && psh_tolower(*a) == psh_tolower(*b)) { a++; b++; }
    return (i32)(u8)psh_tolower(*a) - (i32)(u8)psh_tolower(*b);
}

i32 psh_strncasecmp(const char *a, const char *b, usize n) {
    for (usize i = 0; i < n; i++) {
        char ca = psh_tolower(a[i]);
        char cb = psh_tolower(b[i]);
        if (ca != cb || ca == 0) return (i32)(u8)ca - (i32)(u8)cb;
    }
    return 0;
}

void psh_copy_lim(char *dst, const char *src, usize cap) {
    if (!dst || cap == 0) return;
    usize i = 0;
    if (src) {
        while (src[i] && i + 1 < cap) { dst[i] = src[i]; i++; }
    }
    dst[i] = 0;
}

void psh_cat_lim(char *dst, const char *src, usize cap) {
    if (!dst || !src || cap == 0) return;
    usize p = psh_strlen(dst);
    usize i = 0;
    while (src[i] && p + 1 < cap) dst[p++] = src[i++];
    dst[p] = 0;
}

bool psh_parse_u64_base(const char *s, u32 base, u64 *out) {
    if (!s || !out) return false;
    while (psh_isspace(*s)) s++;
    if (!*s) return false;
    if (base == 0) {
        if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) { base = 16; s += 2; }
        else if (s[0] == '0' && psh_isdigit(s[1])) { base = 8; s++; }
        else base = 10;
    } else if (base == 16 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
        s += 2;
    }
    u64 v = 0;
    bool any = false;
    while (*s) {
        u32 d = 99;
        if (*s >= '0' && *s <= '9') d = (u32)(*s - '0');
        else if (*s >= 'a' && *s <= 'f') d = (u32)(*s - 'a' + 10);
        else if (*s >= 'A' && *s <= 'F') d = (u32)(*s - 'A' + 10);
        if (d >= base) break;
        if (v > ((~0ULL) - d) / base) v = ~0ULL;
        else v = v * base + d;
        any = true;
        s++;
    }
    if (!any) return false;
    *out = v;
    return true;
}

bool psh_parse_i64(const char *s, i64 *out) {
    if (!s || !out) return false;
    while (psh_isspace(*s)) s++;
    bool neg = false;
    if (*s == '-') { neg = true; s++; }
    else if (*s == '+') { s++; }
    if (!psh_isdigit(*s)) return false;
    u64 mag = 0;
    while (psh_isdigit(*s)) {
        u64 d = (u64)(*s - '0');
        if (mag > (0x7FFFFFFFFFFFFFFFULL - d) / 10ULL) mag = 0x7FFFFFFFFFFFFFFFULL;
        else mag = mag * 10ULL + d;
        s++;
    }
    while (psh_isspace(*s)) s++;
    if (*s != 0) return false;
    if (neg) *out = -(i64)mag;
    else *out = (i64)mag;
    return true;
}

usize psh_fmt_u64(char *buf, usize cap, u64 v) {
    if (!buf || cap == 0) return 0;
    char tmp[24];
    int t = 0;
    if (v == 0) tmp[t++] = '0';
    else while (v > 0) { tmp[t++] = (char)('0' + (v % 10ULL)); v /= 10ULL; }
    usize p = 0;
    while (t > 0 && p + 1 < cap) buf[p++] = tmp[--t];
    buf[p] = 0;
    return p;
}

usize psh_fmt_i64(char *buf, usize cap, i64 v) {
    if (!buf || cap == 0) return 0;
    usize p = 0;
    u64 mag;
    if (v < 0) {
        if (p + 1 < cap) buf[p++] = '-';
        mag = (u64)(-(v + 1)) + 1ULL;
    } else {
        mag = (u64)v;
    }
    p += psh_fmt_u64(buf + p, cap - p, mag);
    return p;
}

usize psh_fmt_hex(char *buf, usize cap, u64 v, int width, bool upper) {
    if (!buf || cap == 0) return 0;
    const char *digs = upper ? "0123456789ABCDEF" : "0123456789abcdef";
    char tmp[20];
    int t = 0;
    if (v == 0) tmp[t++] = '0';
    else while (v > 0 && t < 16) { tmp[t++] = digs[v & 0xFULL]; v >>= 4; }
    while (t < width && t < 16) tmp[t++] = '0';
    usize p = 0;
    while (t > 0 && p + 1 < cap) buf[p++] = tmp[--t];
    buf[p] = 0;
    return p;
}

usize psh_fmt_oct(char *buf, usize cap, u64 v, int width) {
    if (!buf || cap == 0) return 0;
    char tmp[24];
    int t = 0;
    if (v == 0) tmp[t++] = '0';
    else while (v > 0 && t < 22) { tmp[t++] = (char)('0' + (v & 7ULL)); v >>= 3; }
    while (t < width && t < 22) tmp[t++] = '0';
    usize p = 0;
    while (t > 0 && p + 1 < cap) buf[p++] = tmp[--t];
    buf[p] = 0;
    return p;
}

void psh_fmt_mode(u16 mode, bool is_dir, char out[11]) {
    out[0] = is_dir ? 'd' : '-';
    out[1] = (mode & 0400U) ? 'r' : '-';
    out[2] = (mode & 0200U) ? 'w' : '-';
    out[3] = (mode & 0100U) ? 'x' : '-';
    out[4] = (mode & 0040U) ? 'r' : '-';
    out[5] = (mode & 0020U) ? 'w' : '-';
    out[6] = (mode & 0010U) ? 'x' : '-';
    out[7] = (mode & 0004U) ? 'r' : '-';
    out[8] = (mode & 0002U) ? 'w' : '-';
    out[9] = (mode & 0001U) ? 'x' : '-';
    out[10] = 0;
}

void psh_fmt_human(u64 bytes, char *out, usize cap) {
    if (!out || cap == 0) return;
    static const char *units[] = { "B", "K", "M", "G", "T" };
    u32 u = 0;
    u64 val = bytes;
    u64 rem = 0;
    while (val >= 1024ULL && u < 4) {
        rem = val % 1024ULL;
        val /= 1024ULL;
        u++;
    }
    usize p = psh_fmt_u64(out, cap, val);
    if (u > 0 && val < 10 && p + 2 < cap) {
        u64 frac = (rem * 10ULL) / 1024ULL;
        out[p++] = '.';
        out[p++] = (char)('0' + frac);
        out[p] = 0;
    }
    psh_cat_lim(out, units[u], cap);
}

/* ==================== Output Buffer Helpers ==================== */

void psh_buf_reset(PshBuf *b) {
    if (!b) return;
    b->len = 0;
    b->trunc = false;
    b->data[0] = 0;
}

void psh_buf_putc(PshBuf *b, char c) {
    if (!b) return;
    if (b->len + 1 < PSH_IO_CAP) {
        b->data[b->len++] = c;
        b->data[b->len] = 0;
    } else {
        b->trunc = true;
    }
}

void psh_buf_putn(PshBuf *b, const char *s, usize n) {
    if (!b || !s || n == 0) return;
    usize avail = (PSH_IO_CAP - 1 > b->len) ? (PSH_IO_CAP - 1 - b->len) : 0;
    if (n > avail) { n = avail; b->trunc = true; }
    if (n > 0) {
        psh_memcpy(b->data + b->len, s, n);
        b->len += n;
        b->data[b->len] = 0;
    }
}

void psh_buf_puts(PshBuf *b, const char *s) {
    if (!b || !s) return;
    psh_buf_putn(b, s, psh_strlen(s));
}

void psh_buf_put_u64(PshBuf *b, u64 v) {
    char tmp[24];
    psh_fmt_u64(tmp, sizeof(tmp), v);
    psh_buf_puts(b, tmp);
}

void psh_buf_put_i64(PshBuf *b, i64 v) {
    char tmp[24];
    psh_fmt_i64(tmp, sizeof(tmp), v);
    psh_buf_puts(b, tmp);
}

void psh_buf_put_hex(PshBuf *b, u64 v, int width, bool upper) {
    char tmp[20];
    psh_fmt_hex(tmp, sizeof(tmp), v, width, upper);
    psh_buf_puts(b, tmp);
}

void psh_buf_put_oct(PshBuf *b, u64 v, int width) {
    char tmp[24];
    psh_fmt_oct(tmp, sizeof(tmp), v, width);
    psh_buf_puts(b, tmp);
}

void psh_buf_copy(PshBuf *dst, const PshBuf *src) {
    if (!dst || !src || dst == src) return;
    usize n = src->len < PSH_IO_CAP - 1 ? src->len : PSH_IO_CAP - 1;
    if (n > 0) psh_memcpy(dst->data, src->data, n);
    dst->len = n;
    dst->data[n] = 0;
    dst->trunc = src->trunc;
}

/* ==================== Variables, Aliases, Functions ==================== */

const char *psh_var_get(const PosixShell *sh, const char *name) {
    if (!sh || !name) return "";
    if (psh_strcmp(name, "PWD") == 0) return sh->cwd;
    if (psh_strcmp(name, "OLDPWD") == 0) return sh->oldpwd;
    for (u32 i = 0; i < PSH_MAX_VARS; i++) {
        if (sh->vars[i].used && psh_strcmp(sh->vars[i].name, name) == 0) {
            return sh->vars[i].val;
        }
    }
    return "";
}

bool psh_var_is_set(const PosixShell *sh, const char *name) {
    if (!sh || !name) return false;
    if (psh_strcmp(name, "PWD") == 0 || psh_strcmp(name, "OLDPWD") == 0) return true;
    for (u32 i = 0; i < PSH_MAX_VARS; i++) {
        if (sh->vars[i].used && psh_strcmp(sh->vars[i].name, name) == 0) return true;
    }
    return false;
}

bool psh_var_set(PosixShell *sh, const char *name, const char *val, u8 add_flags) {
    if (!sh || !name || !name[0]) return false;
    if (psh_strcmp(name, "PWD") == 0) {
        if (val) psh_copy_lim(sh->cwd, val, sizeof(sh->cwd));
        return true;
    }
    if (psh_strcmp(name, "OLDPWD") == 0) {
        if (val) psh_copy_lim(sh->oldpwd, val, sizeof(sh->oldpwd));
        return true;
    }
    for (u32 i = 0; i < PSH_MAX_VARS; i++) {
        if (sh->vars[i].used && psh_strcmp(sh->vars[i].name, name) == 0) {
            if (val) psh_copy_lim(sh->vars[i].val, val, sizeof(sh->vars[i].val));
            sh->vars[i].flags |= add_flags;
            return true;
        }
    }
    for (u32 i = 0; i < PSH_MAX_VARS; i++) {
        if (!sh->vars[i].used) {
            sh->vars[i].used = true;
            psh_copy_lim(sh->vars[i].name, name, sizeof(sh->vars[i].name));
            psh_copy_lim(sh->vars[i].val, val ? val : "", sizeof(sh->vars[i].val));
            sh->vars[i].flags = add_flags;
            return true;
        }
    }
    return false;
}

bool psh_var_unset(PosixShell *sh, const char *name) {
    if (!sh || !name) return false;
    for (u32 i = 0; i < PSH_MAX_VARS; i++) {
        if (sh->vars[i].used && psh_strcmp(sh->vars[i].name, name) == 0) {
            sh->vars[i].used = false;
            sh->vars[i].name[0] = 0;
            sh->vars[i].val[0] = 0;
            sh->vars[i].flags = 0;
            return true;
        }
    }
    return false;
}

const char *psh_alias_get(const PosixShell *sh, const char *name) {
    for (u32 i = 0; i < PSH_MAX_ALIASES; i++) {
        if (sh->aliases[i].used && psh_strcmp(sh->aliases[i].name, name) == 0) {
            return sh->aliases[i].val;
        }
    }
    return NULL;
}

bool psh_alias_set(PosixShell *sh, const char *name, const char *val) {
    if (!name || !name[0]) return false;
    for (u32 i = 0; i < PSH_MAX_ALIASES; i++) {
        if (sh->aliases[i].used && psh_strcmp(sh->aliases[i].name, name) == 0) {
            psh_copy_lim(sh->aliases[i].val, val ? val : "", sizeof(sh->aliases[i].val));
            return true;
        }
    }
    for (u32 i = 0; i < PSH_MAX_ALIASES; i++) {
        if (!sh->aliases[i].used) {
            sh->aliases[i].used = true;
            psh_copy_lim(sh->aliases[i].name, name, sizeof(sh->aliases[i].name));
            psh_copy_lim(sh->aliases[i].val, val ? val : "", sizeof(sh->aliases[i].val));
            return true;
        }
    }
    return false;
}

bool psh_alias_unset(PosixShell *sh, const char *name) {
    for (u32 i = 0; i < PSH_MAX_ALIASES; i++) {
        if (sh->aliases[i].used && psh_strcmp(sh->aliases[i].name, name) == 0) {
            sh->aliases[i].used = false;
            sh->aliases[i].name[0] = 0;
            sh->aliases[i].val[0] = 0;
            return true;
        }
    }
    return false;
}

const char *psh_func_get(const PosixShell *sh, const char *name) {
    for (u32 i = 0; i < PSH_MAX_FUNCS; i++) {
        if (sh->funcs[i].used && psh_strcmp(sh->funcs[i].name, name) == 0) {
            return sh->funcs[i].body;
        }
    }
    return NULL;
}

bool psh_func_set(PosixShell *sh, const char *name, const char *body) {
    if (!name || !name[0] || !body) return false;
    for (u32 i = 0; i < PSH_MAX_FUNCS; i++) {
        if (sh->funcs[i].used && psh_strcmp(sh->funcs[i].name, name) == 0) {
            psh_copy_lim(sh->funcs[i].body, body, sizeof(sh->funcs[i].body));
            return true;
        }
    }
    for (u32 i = 0; i < PSH_MAX_FUNCS; i++) {
        if (!sh->funcs[i].used) {
            sh->funcs[i].used = true;
            psh_copy_lim(sh->funcs[i].name, name, sizeof(sh->funcs[i].name));
            psh_copy_lim(sh->funcs[i].body, body, sizeof(sh->funcs[i].body));
            return true;
        }
    }
    return false;
}

bool psh_func_unset(PosixShell *sh, const char *name) {
    for (u32 i = 0; i < PSH_MAX_FUNCS; i++) {
        if (sh->funcs[i].used && psh_strcmp(sh->funcs[i].name, name) == 0) {
            sh->funcs[i].used = false;
            sh->funcs[i].name[0] = 0;
            sh->funcs[i].body[0] = 0;
            return true;
        }
    }
    return false;
}

/* ==================== History & Prompt ==================== */

void psh_hist_push(PosixShell *sh, const char *line) {
    if (!sh || !line) return;
    while (psh_isspace(*line)) line++;
    if (!*line) return;
    if (sh->hist_cnt > 0 && psh_strcmp(sh->hist[(sh->hist_cnt - 1) % PSH_MAX_HIST], line) == 0) {
        return;
    }
    psh_copy_lim(sh->hist[sh->hist_cnt % PSH_MAX_HIST], line, PSH_HIST_LEN);
    sh->hist_cnt++;
}

u32 psh_hist_count(const PosixShell *sh) {
    if (!sh) return 0;
    return sh->hist_cnt < PSH_MAX_HIST ? sh->hist_cnt : PSH_MAX_HIST;
}

const char *psh_hist_get(const PosixShell *sh, u32 idx) {
    u32 n = psh_hist_count(sh);
    if (idx >= n) return "";
    u32 start = sh->hist_cnt > PSH_MAX_HIST ? sh->hist_cnt - PSH_MAX_HIST : 0;
    return sh->hist[(start + idx) % PSH_MAX_HIST];
}

void psh_prompt(const PosixShell *sh, char *out, usize cap) {
    if (!out || cap == 0) return;
    if (!sh || psh_strcmp(sh->cwd, "/") == 0) {
        psh_copy_lim(out, "olive> ", cap);
    } else {
        psh_copy_lim(out, "olive:", cap);
        psh_cat_lim(out, sh->cwd, cap);
        psh_cat_lim(out, "> ", cap);
    }
}

void psh_init(PosixShell *sh, const PosixShOps *ops) {
    psh_memset(sh->vars, 0, sizeof(sh->vars));
    psh_memset(sh->aliases, 0, sizeof(sh->aliases));
    psh_memset(sh->funcs, 0, sizeof(sh->funcs));
    psh_memset(&sh->pos, 0, sizeof(sh->pos));
    psh_memset(sh->hist, 0, sizeof(sh->hist));
    sh->hist_cnt = 0;
    if (ops) psh_memcpy(&sh->ops, ops, sizeof(sh->ops));
    else psh_memset(&sh->ops, 0, sizeof(sh->ops));

    psh_copy_lim(sh->cwd, "/", sizeof(sh->cwd));
    psh_copy_lim(sh->oldpwd, "/", sizeof(sh->oldpwd));
    psh_copy_lim(sh->arg0, "olive-sh", sizeof(sh->arg0));
    sh->last_status = 0;
    sh->opts = 0;
    sh->flow = PSH_FLOW_NONE;
    sh->flow_count = 0;
    sh->steps = 0;
    sh->depth = 0;
    sh->alias_depth = 0;
    sh->compound_depth = 0;
    sh->expand_depth = 0;
    sh->in_pipeline = false;
    sh->suppress_out_emit = false;
    sh->boot_ns = sh->ops.get_time_ns ? sh->ops.get_time_ns(sh->ops.ctx) : 0;

    psh_buf_reset(&sh->top_in);
    psh_buf_reset(&sh->top_out);
    psh_buf_reset(&sh->top_err);

    psh_var_set(sh, "HOME", "/home", PSH_VAR_EXPORT);
    psh_var_set(sh, "PATH", "/bin:/usr/bin", PSH_VAR_EXPORT);
    psh_var_set(sh, "USER", "olive", PSH_VAR_EXPORT);
    psh_var_set(sh, "LOGNAME", "olive", PSH_VAR_EXPORT);
    psh_var_set(sh, "HOSTNAME", "olive", PSH_VAR_EXPORT);
    psh_var_set(sh, "SHELL", "/bin/sh", PSH_VAR_EXPORT);
    psh_var_set(sh, "TERM", "olive-256color", PSH_VAR_EXPORT);
    psh_var_set(sh, "IFS", " \t\n", 0);

    psh_alias_set(sh, "ll", "ls -la");
    psh_alias_set(sh, "la", "ls -a");
    psh_alias_set(sh, "l", "ls -1");
}

void psh_state_save(const PosixShell *sh, PshSessionState *dst) {
    if (!sh || !dst) return;
    psh_memcpy(dst->vars, sh->vars, sizeof(dst->vars));
    psh_memcpy(dst->aliases, sh->aliases, sizeof(dst->aliases));
    psh_memcpy(dst->funcs, sh->funcs, sizeof(dst->funcs));
    psh_copy_lim(dst->cwd, sh->cwd, sizeof(dst->cwd));
    psh_copy_lim(dst->oldpwd, sh->oldpwd, sizeof(dst->oldpwd));
    dst->last_status = sh->last_status;
    dst->opts = sh->opts;
}

void psh_state_load(PosixShell *sh, const PshSessionState *src) {
    if (!sh || !src) return;
    psh_memcpy(sh->vars, src->vars, sizeof(sh->vars));
    psh_memcpy(sh->aliases, src->aliases, sizeof(sh->aliases));
    psh_memcpy(sh->funcs, src->funcs, sizeof(sh->funcs));
    psh_copy_lim(sh->cwd, src->cwd, sizeof(sh->cwd));
    psh_copy_lim(sh->oldpwd, src->oldpwd, sizeof(sh->oldpwd));
    sh->last_status = src->last_status;
    sh->opts = src->opts;
}

/* ==================== Path & Unified VFS ==================== */

void psh_resolve_path(const PosixShell *sh, const char *in, char *out, usize cap) {
    if (!out || cap < 2) return;
    char raw[PSH_MAX_PATH];
    raw[0] = 0;
    if (!in || !in[0]) {
        psh_copy_lim(raw, sh ? sh->cwd : "/", sizeof(raw));
    } else if (in[0] == '~' && (in[1] == 0 || in[1] == '/')) {
        psh_copy_lim(raw, psh_var_get(sh, "HOME"), sizeof(raw));
        if (!raw[0]) psh_copy_lim(raw, "/home", sizeof(raw));
        psh_cat_lim(raw, in + 1, sizeof(raw));
    } else if (in[0] == '/') {
        psh_copy_lim(raw, in, sizeof(raw));
    } else {
        psh_copy_lim(raw, sh ? sh->cwd : "/", sizeof(raw));
        usize rl = psh_strlen(raw);
        if (rl > 0 && raw[rl - 1] != '/') psh_cat_lim(raw, "/", sizeof(raw));
        psh_cat_lim(raw, in, sizeof(raw));
    }

    /* Split & normalize '.' and '..' components */
    usize seg_pos[32];
    usize seg_len[32];
    int nseg = 0;
    const char *p = raw;
    while (*p) {
        while (*p == '/') p++;
        if (!*p) break;
        const char *s = p;
        while (*p && *p != '/') p++;
        usize sl = (usize)(p - s);
        if (sl == 1 && s[0] == '.') continue;
        if (sl == 2 && s[0] == '.' && s[1] == '.') {
            if (nseg > 0) nseg--;
            continue;
        }
        if (nseg < 32) {
            seg_pos[nseg] = (usize)(s - raw);
            seg_len[nseg] = sl;
            nseg++;
        }
    }

    if (nseg == 0) {
        out[0] = '/';
        out[1] = 0;
        return;
    }
    usize op = 0;
    for (int i = 0; i < nseg; i++) {
        if (op + 1 < cap) out[op++] = '/';
        for (usize j = 0; j < seg_len[i] && op + 1 < cap; j++) {
            out[op++] = raw[seg_pos[i] + j];
        }
    }
    out[op] = 0;
}

void psh_dirname(const char *path, char *out, usize cap) {
    if (!out || cap < 2) return;
    if (!path || !path[0]) { out[0] = '.'; out[1] = 0; return; }
    usize len = psh_strlen(path);
    while (len > 1 && path[len - 1] == '/') len--;
    usize slash = len;
    while (slash > 0 && path[slash - 1] != '/') slash--;
    if (slash == 0) { out[0] = '.'; out[1] = 0; return; }
    if (slash == 1) { out[0] = '/'; out[1] = 0; return; }
    usize n = slash - 1;
    if (n >= cap) n = cap - 1;
    psh_memcpy(out, path, n);
    out[n] = 0;
}

void psh_basename(const char *path, char *out, usize cap) {
    if (!out || cap < 2) return;
    if (!path || !path[0]) { out[0] = '.'; out[1] = 0; return; }
    usize len = psh_strlen(path);
    while (len > 1 && path[len - 1] == '/') len--;
    if (len == 1 && path[0] == '/') { out[0] = '/'; out[1] = 0; return; }
    usize start = len;
    while (start > 0 && path[start - 1] != '/') start--;
    usize n = len - start;
    if (n >= cap) n = cap - 1;
    psh_memcpy(out, path + start, n);
    out[n] = 0;
}

/* Returns true if abs_path is /mnt (out_vol=-1, out_sub="/"),
 * /mnt/olive[/sub] (out_vol=-2, out_sub="/sub" or "/"),
 * or /mnt/volN[/sub] (out_vol=N, out_sub="/sub" or "/"). */
bool psh_is_mnt_path(const char *abs_path, i32 *out_vol, const char **out_sub) {
    if (!abs_path) return false;
    if (psh_strcmp(abs_path, "/mnt") == 0) {
        if (out_vol) *out_vol = -1;
        if (out_sub) *out_sub = "/";
        return true;
    }
    if (psh_strncmp(abs_path, "/mnt/olive", 10) == 0) {
        const char *p = abs_path + 10;
        if (*p == 0 || *p == '/') {
            if (out_vol) *out_vol = -2;
            if (out_sub) *out_sub = (*p == '/') ? p : "/";
            return true;
        }
    }
    if (psh_strncmp(abs_path, "/mnt/vol", 8) == 0) {
        const char *p = abs_path + 8;
        if (!psh_isdigit(*p)) return false;
        i32 vol = 0;
        while (psh_isdigit(*p) && vol < 100) { vol = vol * 10 + (*p - '0'); p++; }
        if (*p == 0 || *p == '/') {
            if (out_vol) *out_vol = vol;
            if (out_sub) *out_sub = (*p == '/') ? p : "/";
            return true;
        }
    }
    return false;
}

static i32 stor_refresh_info(PosixShell *sh) {
    if (!sh->ops.stor_info) return 0;
    psh_memset(&sh->stor_info_cache, 0, sizeof(sh->stor_info_cache));
    if (sh->ops.stor_info(sh->ops.ctx, &sh->stor_info_cache) < 0) return 0;
    return (i32)sh->stor_info_cache.vol_count;
}

static i32 stor_resolve_vol_id(PosixShell *sh, i32 vol) {
    if (vol >= 0) {
        i32 vc = stor_refresh_info(sh);
        return (vol < vc) ? vol : -1;
    }
    if (vol == -2) {
        i32 vc = stor_refresh_info(sh);
        for (i32 i = 0; i < vc; i++) {
            if (sh->stor_info_cache.vols[i].is_olive_data) return i;
        }
    }
    return -1;
}

static bool is_ramfs_virtual_dir(const char *abs_path) {
    return psh_strcmp(abs_path, "/") == 0 ||
           psh_strcmp(abs_path, "/mnt") == 0 ||
           psh_strcmp(abs_path, "/dev") == 0;
}

static const char *ramfs_key(const char *abs_path) {
    if (!abs_path || abs_path[0] == 0) return "";
    return abs_path[0] == '/' ? abs_path + 1 : abs_path;
}

static i32 ramfs_refresh(PosixShell *sh) {
    if (!sh->ops.fs_list) return 0;
    i32 n = sh->ops.fs_list(sh->ops.ctx, sh->fs_cache, RAMFS_MAX_FILES);
    return n > 0 ? n : 0;
}

bool psh_vfs_stat(PosixShell *sh, const char *abs_path, PshVfsEntry *out) {
    if (!sh || !abs_path || !out) return false;
    psh_memset(out, 0, sizeof(*out));
    if (psh_strcmp(abs_path, "/") == 0) {
        psh_copy_lim(out->name, "/", sizeof(out->name));
        out->mode = 0755; out->is_dir = true; return true;
    }
    if (psh_strcmp(abs_path, "/dev") == 0) {
        psh_copy_lim(out->name, "dev", sizeof(out->name));
        out->mode = 0755; out->is_dir = true; out->readonly = true; return true;
    }
    if (psh_strcmp(abs_path, "/dev/null") == 0 || psh_strcmp(abs_path, "/dev/zero") == 0) {
        psh_basename(abs_path, out->name, sizeof(out->name));
        out->mode = 0666; out->is_dir = false; return true;
    }
    i32 vol = -1;
    const char *sub = "/";
    if (psh_is_mnt_path(abs_path, &vol, &sub)) {
        if (vol == -1) {
            psh_copy_lim(out->name, "mnt", sizeof(out->name));
            out->mode = 0555; out->is_dir = true; out->readonly = true; return true;
        }
        vol = stor_resolve_vol_id(sh, vol);
        if (vol < 0) return false;
        bool vro = (sh->stor_info_cache.vols[vol].read_only != 0);
        if (psh_strcmp(sub, "/") == 0) {
            psh_basename(abs_path, out->name, sizeof(out->name));
            out->mode = vro ? 0555 : 0755; out->is_dir = true; out->readonly = vro; return true;
        }
        if (!sh->ops.stor_list) return false;
        char parent[PSH_MAX_PATH], base[RAMFS_MAX_NAME];
        psh_dirname(sub, parent, sizeof(parent));
        psh_basename(sub, base, sizeof(base));
        i32 cnt = sh->ops.stor_list(sh->ops.ctx, (u32)vol, parent, sh->stor_cache, PSH_MAX_STOR_ENTS);
        for (i32 i = 0; i < cnt; i++) {
            if (psh_strcasecmp(sh->stor_cache[i].name, base) == 0) {
                psh_copy_lim(out->name, sh->stor_cache[i].name, sizeof(out->name));
                out->size = sh->stor_cache[i].size;
                out->is_dir = sh->stor_cache[i].is_dir != 0;
                out->mode = out->is_dir ? (vro ? 0555 : 0755) : (vro ? 0444 : 0644);
                out->readonly = vro;
                return true;
            }
        }
        return false;
    }

    const char *key = ramfs_key(abs_path);
    i32 n = ramfs_refresh(sh);
    for (i32 i = 0; i < n; i++) {
        if (psh_strcmp(sh->fs_cache[i].name, key) == 0) {
            psh_basename(abs_path, out->name, sizeof(out->name));
            out->size = sh->fs_cache[i].size;
            out->mode = sh->fs_cache[i].mode ? sh->fs_cache[i].mode : ((sh->fs_cache[i].flags & RAMFS_FLAG_DIR) ? 0755 : 0644);
            out->flags = sh->fs_cache[i].flags;
            out->mtime_s = sh->fs_cache[i].mtime_s;
            out->is_dir = (sh->fs_cache[i].flags & RAMFS_FLAG_DIR) != 0;
            out->readonly = false;
            return true;
        }
    }
    return false;
}

static bool entry_already_added(const PshVfsEntry *arr, i32 cnt, const char *name) {
    for (i32 i = 0; i < cnt; i++) {
        if (psh_strcmp(arr[i].name, name) == 0) return true;
    }
    return false;
}

i32 psh_vfs_list_dir(PosixShell *sh, const char *abs_dir, PshVfsEntry *out, i32 max_entries) {
    if (!sh || !abs_dir || !out || max_entries <= 0) return -1;
    i32 cnt = 0;

    if (psh_strcmp(abs_dir, "/dev") == 0) {
        if (cnt < max_entries) {
            psh_memset(&out[cnt], 0, sizeof(out[cnt]));
            psh_copy_lim(out[cnt].name, "null", sizeof(out[cnt].name));
            out[cnt].mode = 0666; cnt++;
        }
        if (cnt < max_entries) {
            psh_memset(&out[cnt], 0, sizeof(out[cnt]));
            psh_copy_lim(out[cnt].name, "zero", sizeof(out[cnt].name));
            out[cnt].mode = 0666; cnt++;
        }
        return cnt;
    }

    i32 vol = -1;
    const char *sub = "/";
    if (psh_is_mnt_path(abs_dir, &vol, &sub)) {
        if (vol == -1) {
            i32 vc = stor_refresh_info(sh);
            bool has_olive = false;
            for (i32 v = 0; v < vc && cnt < max_entries; v++) {
                bool vro = (sh->stor_info_cache.vols[v].read_only != 0);
                if (sh->stor_info_cache.vols[v].is_olive_data) has_olive = true;
                psh_memset(&out[cnt], 0, sizeof(out[cnt]));
                psh_copy_lim(out[cnt].name, "vol", sizeof(out[cnt].name));
                char num[12]; psh_fmt_u64(num, sizeof(num), (u64)v);
                psh_cat_lim(out[cnt].name, num, sizeof(out[cnt].name));
                out[cnt].is_dir = true;
                out[cnt].mode = vro ? 0555 : 0755;
                out[cnt].readonly = vro;
                cnt++;
            }
            if (has_olive && cnt < max_entries) {
                psh_memset(&out[cnt], 0, sizeof(out[cnt]));
                psh_copy_lim(out[cnt].name, "olive", sizeof(out[cnt].name));
                out[cnt].is_dir = true;
                out[cnt].mode = 0755;
                out[cnt].readonly = false;
                cnt++;
            }
            return cnt;
        }
        vol = stor_resolve_vol_id(sh, vol);
        if (vol < 0 || !sh->ops.stor_list) return -1;
        bool vro = (sh->stor_info_cache.vols[vol].read_only != 0);
        i32 sc = sh->ops.stor_list(sh->ops.ctx, (u32)vol, sub, sh->stor_cache, PSH_MAX_STOR_ENTS);
        if (sc < 0) return -1;
        for (i32 i = 0; i < sc && cnt < max_entries; i++) {
            if (psh_strcmp(sh->stor_cache[i].name, ".") == 0 ||
                psh_strcmp(sh->stor_cache[i].name, "..") == 0) continue;
            psh_memset(&out[cnt], 0, sizeof(out[cnt]));
            psh_copy_lim(out[cnt].name, sh->stor_cache[i].name, sizeof(out[cnt].name));
            out[cnt].size = sh->stor_cache[i].size;
            out[cnt].is_dir = sh->stor_cache[i].is_dir != 0;
            out[cnt].mode = out[cnt].is_dir ? (vro ? 0555 : 0755) : (vro ? 0444 : 0644);
            out[cnt].readonly = vro;
            cnt++;
        }
        return cnt;
    }

    const char *dir_key = ramfs_key(abs_dir);
    usize dk_len = psh_strlen(dir_key);
    if (dk_len > 0) {
        PshVfsEntry st;
        if (!psh_vfs_stat(sh, abs_dir, &st) || !st.is_dir) return -1;
    }

    i32 n = ramfs_refresh(sh);
    for (i32 i = 0; i < n && cnt < max_entries; i++) {
        const char *en = sh->fs_cache[i].name;
        const char *child = NULL;
        if (dk_len == 0) {
            child = en;
        } else if (psh_strncmp(en, dir_key, dk_len) == 0 && en[dk_len] == '/') {
            child = en + dk_len + 1;
        } else {
            continue;
        }
        if (!child || !child[0]) continue;
        /* Extract direct child segment */
        char seg[RAMFS_MAX_NAME];
        usize sp = 0;
        bool has_slash = false;
        while (child[sp] && sp + 1 < sizeof(seg)) {
            if (child[sp] == '/') { has_slash = true; break; }
            seg[sp] = child[sp];
            sp++;
        }
        seg[sp] = 0;
        if (!seg[0] || entry_already_added(out, cnt, seg)) continue;
        psh_memset(&out[cnt], 0, sizeof(out[cnt]));
        psh_copy_lim(out[cnt].name, seg, sizeof(out[cnt].name));
        if (has_slash) {
            out[cnt].is_dir = true;
            out[cnt].mode = 0755;
        } else {
            out[cnt].size = sh->fs_cache[i].size;
            out[cnt].is_dir = (sh->fs_cache[i].flags & RAMFS_FLAG_DIR) != 0;
            out[cnt].mode = sh->fs_cache[i].mode ? sh->fs_cache[i].mode : (out[cnt].is_dir ? 0755 : 0644);
            out[cnt].flags = sh->fs_cache[i].flags;
            out[cnt].mtime_s = sh->fs_cache[i].mtime_s;
        }
        cnt++;
    }

    /* Virtual top-level mount points */
    if (dk_len == 0) {
        if (cnt < max_entries && !entry_already_added(out, cnt, "dev")) {
            psh_memset(&out[cnt], 0, sizeof(out[cnt]));
            psh_copy_lim(out[cnt].name, "dev", sizeof(out[cnt].name));
            out[cnt].is_dir = true; out[cnt].mode = 0755; out[cnt].readonly = true; cnt++;
        }
        if (cnt < max_entries && !entry_already_added(out, cnt, "mnt")) {
            psh_memset(&out[cnt], 0, sizeof(out[cnt]));
            psh_copy_lim(out[cnt].name, "mnt", sizeof(out[cnt].name));
            out[cnt].is_dir = true; out[cnt].mode = 0555; out[cnt].readonly = true; cnt++;
        }
    }
    return cnt;
}

i64 psh_vfs_read(PosixShell *sh, const char *abs_path, char *out, usize cap) {
    if (!sh || !abs_path || !out || cap == 0) return -1;
    if (psh_strcmp(abs_path, "/dev/null") == 0) { out[0] = 0; return 0; }
    if (psh_strcmp(abs_path, "/dev/zero") == 0) {
        usize z = cap > 65 ? 64 : (cap - 1);
        psh_memset(out, 0, z + 1);
        return (i64)z;
    }
    i32 vol = -1;
    const char *sub = "/";
    if (psh_is_mnt_path(abs_path, &vol, &sub)) {
        vol = stor_resolve_vol_id(sh, vol);
        if (vol < 0 || !sh->ops.stor_read) return -1;
        i64 got = sh->ops.stor_read(sh->ops.ctx, (u32)vol, sub, 0, out, cap - 1);
        if (got < 0) return -1;
        out[got] = 0;
        return got;
    }
    if (!sh->ops.fs_read) return -1;
    i64 got = sh->ops.fs_read(sh->ops.ctx, ramfs_key(abs_path), out, cap);
    if (got >= 0 && (usize)got < cap) out[got] = 0;
    return got;
}

i64 psh_vfs_write(PosixShell *sh, const char *abs_path, const char *data, usize len, bool append, PshBuf *err) {
    if (!sh || !abs_path) return -1;
    if (psh_strcmp(abs_path, "/dev/null") == 0) return (i64)len;
    i32 vol = -1;
    const char *sub = "/";
    if (psh_is_mnt_path(abs_path, &vol, &sub)) {
        vol = stor_resolve_vol_id(sh, vol);
        if (vol < 0 || psh_strcmp(sub, "/") == 0 || !sh->ops.stor_write ||
            sh->stor_info_cache.vols[vol].read_only) {
            if (err) { psh_buf_puts(err, abs_path); psh_buf_puts(err, ": Read-only file system\n"); }
            return -1;
        }
        u64 off = 0;
        u32 flags = OLIVE_WRITE_CREATE | (append ? 0U : OLIVE_WRITE_TRUNC);
        if (append) {
            PshVfsEntry st;
            if (psh_vfs_stat(sh, abs_path, &st) && !st.is_dir) off = st.size;
        }
        i64 wrc = sh->ops.stor_write(sh->ops.ctx, (u32)vol, sub, off, data ? data : "", len, flags);
        if (wrc < 0) {
            if (err) { psh_buf_puts(err, abs_path); psh_buf_puts(err, wrc == OLIVE_ERR_ACCESS ? ": Protected ESP path\n" : ": write failed\n"); }
            return -1;
        }
        if (sh->ops.stor_sync) (void)sh->ops.stor_sync(sh->ops.ctx, (u32)vol, 0);
        return (i64)len;
    }
    if (is_ramfs_virtual_dir(abs_path)) {
        if (err) { psh_buf_puts(err, abs_path); psh_buf_puts(err, ": Read-only file system\n"); }
        return -1;
    }
    const char *key = ramfs_key(abs_path);
    if (!key[0] || psh_strlen(key) >= RAMFS_MAX_NAME) {
        if (err) { psh_buf_puts(err, abs_path); psh_buf_puts(err, ": Name too long\n"); }
        return -1;
    }
    if (!sh->ops.fs_write) {
        if (err) psh_buf_puts(err, "ramfs unavailable\n");
        return -1;
    }
    if (!append) {
        i64 rc = sh->ops.fs_write(sh->ops.ctx, key, data ? data : "", len);
        if (rc != OLIVE_OK && err) {
            psh_buf_puts(err, abs_path);
            psh_buf_puts(err, rc == OLIVE_ERR_ACCESS ? ": Permission denied\n" : ": write failed\n");
        }
        return rc == OLIVE_OK ? (i64)len : -1;
    }
    /* Append via read + concat + write into cmd_tmp_c (bounded to RAMFS_MAX_FILE_SZ) */
    i64 cur = sh->ops.fs_read ? sh->ops.fs_read(sh->ops.ctx, key, sh->cmd_tmp_c.data, PSH_IO_CAP) : -1;
    if (cur == OLIVE_ERR_ACCESS) {
        if (err) { psh_buf_puts(err, abs_path); psh_buf_puts(err, ": Permission denied\n"); }
        return -1;
    }
    usize base = cur > 0 ? (usize)cur : 0;
    if (base > PSH_IO_CAP - 1) base = PSH_IO_CAP - 1;
    usize copy = len;
    if (base + copy > PSH_IO_CAP - 1) copy = PSH_IO_CAP - 1 - base;
    if (copy > 0 && data) psh_memcpy(sh->cmd_tmp_c.data + base, data, copy);
    usize total = base + copy;
    if (total > RAMFS_MAX_FILE_SZ) total = RAMFS_MAX_FILE_SZ;
    i64 rc = sh->ops.fs_write(sh->ops.ctx, key, sh->cmd_tmp_c.data, total);
    if (rc != OLIVE_OK && err) {
        psh_buf_puts(err, abs_path);
        psh_buf_puts(err, rc == OLIVE_ERR_ACCESS ? ": Permission denied\n" : ": write failed\n");
    }
    return rc == OLIVE_OK ? (i64)len : -1;
}

i64 psh_vfs_mkdir(PosixShell *sh, const char *abs_path, bool parents, PshBuf *err) {
    if (!sh || !abs_path) return -1;
    i32 vol = -1;
    const char *sub = "/";
    if (psh_is_mnt_path(abs_path, &vol, &sub)) {
        vol = stor_resolve_vol_id(sh, vol);
        if (vol < 0 || !sh->ops.stor_mkdir || sh->stor_info_cache.vols[vol].read_only) {
            if (err) { psh_buf_puts(err, "mkdir: "); psh_buf_puts(err, abs_path); psh_buf_puts(err, ": Read-only file system\n"); }
            return -1;
        }
        i64 rc = sh->ops.stor_mkdir(sh->ops.ctx, (u32)vol, sub);
        if (rc != OLIVE_OK) {
            if (err) { psh_buf_puts(err, "mkdir: "); psh_buf_puts(err, abs_path); psh_buf_puts(err, rc == OLIVE_ERR_ACCESS ? ": Protected ESP path\n" : ": failed\n"); }
            return -1;
        }
        if (sh->ops.stor_sync) (void)sh->ops.stor_sync(sh->ops.ctx, (u32)vol, 0);
        return 0;
    }
    if (psh_strncmp(abs_path, "/dev", 4) == 0) {
        if (err) { psh_buf_puts(err, "mkdir: "); psh_buf_puts(err, abs_path); psh_buf_puts(err, ": Read-only file system\n"); }
        return -1;
    }
    if (psh_strcmp(abs_path, "/") == 0) return 0;
    if (!sh->ops.fs_mkdir) {
        if (err) psh_buf_puts(err, "mkdir: ramfs unavailable\n");
        return -1;
    }
    const char *key = ramfs_key(abs_path);
    if (parents) {
        char cur[RAMFS_MAX_NAME];
        usize len = psh_strlen(key);
        if (len >= sizeof(cur)) {
            if (err) { psh_buf_puts(err, "mkdir: path too long\n"); }
            return -1;
        }
        for (usize i = 0; i <= len; i++) {
            if (key[i] == '/' || key[i] == 0) {
                if (i == 0) continue;
                cur[i] = 0;
                PshVfsEntry st;
                char full[PSH_MAX_PATH];
                full[0] = '/'; psh_copy_lim(full + 1, cur, sizeof(full) - 1);
                if (psh_vfs_stat(sh, full, &st)) {
                    if (!st.is_dir) {
                        if (err) { psh_buf_puts(err, "mkdir: "); psh_buf_puts(err, full); psh_buf_puts(err, ": Not a directory\n"); }
                        return -1;
                    }
                } else {
                    if (sh->ops.fs_mkdir(sh->ops.ctx, cur) != OLIVE_OK) {
                        if (err) { psh_buf_puts(err, "mkdir: failed to create "); psh_buf_puts(err, full); psh_buf_putc(err, '\n'); }
                        return -1;
                    }
                }
            }
            if (i < len) cur[i] = key[i];
        }
        return 0;
    }

    PshVfsEntry st;
    if (psh_vfs_stat(sh, abs_path, &st)) {
        if (err) { psh_buf_puts(err, "mkdir: "); psh_buf_puts(err, abs_path); psh_buf_puts(err, ": File exists\n"); }
        return -1;
    }
    if (sh->ops.fs_mkdir(sh->ops.ctx, key) != OLIVE_OK) {
        if (err) { psh_buf_puts(err, "mkdir: cannot create "); psh_buf_puts(err, abs_path); psh_buf_putc(err, '\n'); }
        return -1;
    }
    return 0;
}

i64 psh_vfs_remove(PosixShell *sh, const char *abs_path, bool recursive, bool force, PshBuf *err) {
    if (!sh || !abs_path) return -1;
    i32 vol = -1;
    const char *sub = "/";
    if (psh_is_mnt_path(abs_path, &vol, &sub)) {
        vol = stor_resolve_vol_id(sh, vol);
        if (vol < 0 || psh_strcmp(sub, "/") == 0 || !sh->ops.stor_unlink || sh->stor_info_cache.vols[vol].read_only) {
            if (err) { psh_buf_puts(err, "rm: "); psh_buf_puts(err, abs_path); psh_buf_puts(err, ": Read-only or protected path\n"); }
            return -1;
        }
        i64 rc = sh->ops.stor_unlink(sh->ops.ctx, (u32)vol, sub);
        if (rc != OLIVE_OK) {
            if (force && rc == OLIVE_ERR_NOTFOUND) return 0;
            if (err) { psh_buf_puts(err, "rm: "); psh_buf_puts(err, abs_path); psh_buf_puts(err, rc == OLIVE_ERR_ACCESS ? ": Protected ESP path\n" : ": failed\n"); }
            return -1;
        }
        if (sh->ops.stor_sync) (void)sh->ops.stor_sync(sh->ops.ctx, (u32)vol, 0);
        return 0;
    }
    if (psh_strncmp(abs_path, "/dev", 4) == 0 || psh_strcmp(abs_path, "/") == 0) {
        if (err) { psh_buf_puts(err, "rm: "); psh_buf_puts(err, abs_path); psh_buf_puts(err, ": Read-only or protected path\n"); }
        return -1;
    }
    if (!sh->ops.fs_remove) return -1;
    PshVfsEntry st;
    if (!psh_vfs_stat(sh, abs_path, &st)) {
        if (force) return 0;
        if (err) { psh_buf_puts(err, "rm: "); psh_buf_puts(err, abs_path); psh_buf_puts(err, ": No such file or directory\n"); }
        return -1;
    }
    const char *key = ramfs_key(abs_path);
    if (st.is_dir) {
        if (!recursive) {
            if (err) { psh_buf_puts(err, "rm: "); psh_buf_puts(err, abs_path); psh_buf_puts(err, ": Is a directory\n"); }
            return -1;
        }
        usize klen = psh_strlen(key);
        i32 n = ramfs_refresh(sh);
        /* Remove descendants first so ramfs rejects non-empty dir removal safely */
        for (i32 i = 0; i < n; i++) {
            const char *en = sh->fs_cache[i].name;
            if (psh_strncmp(en, key, klen) == 0 && en[klen] == '/' &&
                !(sh->fs_cache[i].flags & RAMFS_FLAG_DIR)) {
                sh->ops.fs_remove(sh->ops.ctx, en);
            }
        }
        /* Remove subdirectories deepest-first by name length */
        for (i32 pass = 0; pass < n; pass++) {
            i32 best = -1;
            usize best_len = 0;
            for (i32 i = 0; i < n; i++) {
                const char *en = sh->fs_cache[i].name;
                if (!(sh->fs_cache[i].flags & RAMFS_FLAG_DIR)) continue;
                if (psh_strncmp(en, key, klen) == 0 && en[klen] == '/') {
                    usize el = psh_strlen(en);
                    if (el > best_len) { best_len = el; best = i; }
                }
            }
            if (best < 0) break;
            sh->ops.fs_remove(sh->ops.ctx, sh->fs_cache[best].name);
            sh->fs_cache[best].flags = 0;
        }
        return sh->ops.fs_remove(sh->ops.ctx, key) == OLIVE_OK ? 0 : -1;
    }
    i64 rc = sh->ops.fs_remove(sh->ops.ctx, key);
    if (rc != OLIVE_OK) {
        if (err && rc == OLIVE_ERR_ACCESS) {
            psh_buf_puts(err, "rm: "); psh_buf_puts(err, abs_path); psh_buf_puts(err, ": Permission denied\n");
        }
        return -1;
    }
    return 0;
}

i64 psh_vfs_chmod(PosixShell *sh, const char *abs_path, u16 mode, PshBuf *err) {
    if (!sh || !abs_path) return -1;
    if (psh_is_mnt_path(abs_path, NULL, NULL) || psh_strncmp(abs_path, "/dev", 4) == 0) {
        if (err) { psh_buf_puts(err, "chmod: Read-only file system\n"); }
        return -1;
    }
    if (!sh->ops.fs_chmod) return -1;
    i64 rc = sh->ops.fs_chmod(sh->ops.ctx, ramfs_key(abs_path), (u16)(mode & 07777U));
    if (rc != OLIVE_OK) {
        if (err && rc == OLIVE_ERR_ACCESS) {
            psh_buf_puts(err, "chmod: "); psh_buf_puts(err, abs_path); psh_buf_puts(err, ": Permission denied\n");
        }
        return -1;
    }
    return 0;
}

/* ==================== Glob Matcher ==================== */

static bool glob_match_lim(const char *pat, const char *str, u32 budget) {
    if (budget == 0) return false;
    while (*pat) {
        if (*pat == '*') {
            while (*pat == '*') pat++;
            if (!*pat) return true;
            for (const char *s = str; ; s++) {
                if (glob_match_lim(pat, s, budget - 1)) return true;
                if (!*s || budget <= 1) return false;
                budget--;
            }
        }
        if (*pat == '?') {
            if (!*str) return false;
            pat++; str++;
            continue;
        }
        if (*pat == '[') {
            if (!*str) return false;
            pat++;
            bool neg = false;
            if (*pat == '!' || *pat == '^') { neg = true; pat++; }
            bool matched = false;
            bool first = true;
            while (*pat && (*pat != ']' || first)) {
                first = false;
                char lo = *pat++;
                if (*pat == '-' && pat[1] && pat[1] != ']') {
                    pat++;
                    char hi = *pat++;
                    if (*str >= lo && *str <= hi) matched = true;
                } else {
                    if (*str == lo) matched = true;
                }
            }
            if (*pat == ']') pat++;
            if (matched == neg) return false;
            str++;
            continue;
        }
        if (*pat == '\\' && pat[1]) pat++;
        if (*pat != *str) return false;
        pat++; str++;
    }
    return *str == 0;
}

bool psh_glob_match(const char *pat, const char *str) {
    if (!pat || !str) return false;
    return glob_match_lim(pat, str, 256U);
}

/* ==================== Bounded POSIX Regex Engine ==================== */

static bool rx_char_eq(char a, char b, bool icase) {
    if (icase) return psh_tolower(a) == psh_tolower(b);
    return a == b;
}

static bool rx_is_word(char c) {
    return psh_isalnum(c) || c == '_';
}

/* Match single atom at pat, returning pointer after atom in *next_pat */
static bool rx_match_class(const char *pat, char ch, bool icase, const char **next_pat) {
    const char *p = pat + 1;
    bool neg = false;
    if (*p == '^') { neg = true; p++; }
    bool hit = false;
    bool first = true;
    char c_cmp = icase ? psh_tolower(ch) : ch;
    while (*p && (*p != ']' || first)) {
        first = false;
        if (*p == '\\' && p[1]) {
            p++;
            char esc = *p++;
            if (esc == 'd' && psh_isdigit(ch)) hit = true;
            else if (esc == 'w' && rx_is_word(ch)) hit = true;
            else if (esc == 's' && psh_isspace(ch)) hit = true;
            else if (rx_char_eq(esc, ch, icase)) hit = true;
            continue;
        }
        char lo = icase ? psh_tolower(*p) : *p;
        p++;
        if (*p == '-' && p[1] && p[1] != ']') {
            p++;
            char hi = icase ? psh_tolower(*p) : *p;
            p++;
            if (c_cmp >= lo && c_cmp <= hi) hit = true;
        } else {
            if (c_cmp == lo) hit = true;
        }
    }
    if (*p == ']') p++;
    *next_pat = p;
    return neg ? !hit : hit;
}

static bool rx_match_atom(const char *pat, char ch, bool icase, const char **next_pat) {
    if (*pat == '.') {
        *next_pat = pat + 1;
        return ch != '\n';
    }
    if (*pat == '[') {
        return rx_match_class(pat, ch, icase, next_pat);
    }
    if (*pat == '\\' && pat[1]) {
        char esc = pat[1];
        *next_pat = pat + 2;
        if (esc == 'd') return psh_isdigit(ch);
        if (esc == 'w') return rx_is_word(ch);
        if (esc == 's') return psh_isspace(ch);
        if (esc == 't') return ch == '\t';
        if (esc == 'n') return ch == '\n';
        return rx_char_eq(esc, ch, icase);
    }
    *next_pat = pat + 1;
    return rx_char_eq(*pat, ch, icase);
}

static bool rx_match_seq(const char *pat, const char *pat_end,
                         const char *text, usize text_len, usize pos,
                         bool icase, bool whole_line, bool word,
                         usize *end_pos, u32 *budget) {
    if (*budget == 0) return false;
    (*budget)--;
    while (pat < pat_end) {
        if (*pat == '$') {
            pat++;
            if (pos != text_len) return false;
            continue;
        }
        if (*pat == '^') {
            pat++;
            if (pos != 0) return false;
            continue;
        }
        const char *next = pat;
        /* Advance next past atom without matching */
        if (*pat == '[') {
            next = pat + 1;
            if (next < pat_end && *next == '^') next++;
            bool first = true;
            while (next < pat_end && (*next != ']' || first)) {
                first = false;
                if (*next == '\\' && next + 1 < pat_end) next++;
                next++;
            }
            if (next < pat_end && *next == ']') next++;
        } else if (*pat == '\\' && pat + 1 < pat_end) {
            next = pat + 2;
        } else {
            next = pat + 1;
        }

        char quant = (next < pat_end && (*next == '*' || *next == '+' || *next == '?')) ? *next : 0;
        const char *after_quant = quant ? next + 1 : next;
        if (quant == '*') {
            usize max_p = pos;
            while (max_p < text_len) {
                const char *dummy = pat;
                if (!rx_match_atom(pat, text[max_p], icase, &dummy)) break;
                max_p++;
            }
            for (usize cur = max_p; ; cur--) {
                if (rx_match_seq(after_quant, pat_end, text, text_len, cur, icase, whole_line, word, end_pos, budget)) {
                    return true;
                }
                if (cur == pos || *budget == 0) break;
            }
            return false;
        }
        if (quant == '+') {
            usize max_p = pos;
            while (max_p < text_len) {
                const char *dummy = pat;
                if (!rx_match_atom(pat, text[max_p], icase, &dummy)) break;
                max_p++;
            }
            if (max_p == pos) return false;
            for (usize cur = max_p; cur > pos; cur--) {
                if (rx_match_seq(after_quant, pat_end, text, text_len, cur, icase, whole_line, word, end_pos, budget)) {
                    return true;
                }
                if (*budget == 0) break;
            }
            return false;
        }
        if (quant == '?') {
            if (pos < text_len) {
                const char *dummy = pat;
                if (rx_match_atom(pat, text[pos], icase, &dummy)) {
                    if (rx_match_seq(after_quant, pat_end, text, text_len, pos + 1, icase, whole_line, word, end_pos, budget)) {
                        return true;
                    }
                }
            }
            return rx_match_seq(after_quant, pat_end, text, text_len, pos, icase, whole_line, word, end_pos, budget);
        }
        if (pos >= text_len) return false;
        const char *dummy = pat;
        if (!rx_match_atom(pat, text[pos], icase, &dummy)) return false;
        pos++;
        pat = next;
    }
    if (whole_line && pos != text_len) return false;
    if (word && pos < text_len && rx_is_word(text[pos])) return false;
    *end_pos = pos;
    return true;
}

static bool rx_match_alt(const char *pat, const char *text, usize text_len,
                         usize pos, bool icase, bool whole_line, bool word,
                         usize *end_pos) {
    usize plen = psh_strlen(pat);
    usize start = 0;
    u32 budget = 1024U;
    for (usize i = 0; i <= plen; i++) {
        bool in_class = false;
        if (i < plen && pat[i] == '\\' && i + 1 < plen) { i++; continue; }
        if (i < plen && pat[i] == '[') {
            in_class = true;
            i++;
            if (i < plen && pat[i] == '^') i++;
            if (i < plen && pat[i] == ']') i++;
            while (i < plen && pat[i] != ']') {
                if (pat[i] == '\\' && i + 1 < plen) i++;
                i++;
            }
            if (i >= plen) i = plen;
            (void)in_class;
            continue;
        }
        if (i == plen || pat[i] == '|') {
            usize ep = pos;
            if (rx_match_seq(pat + start, pat + i, text, text_len, pos, icase, whole_line, word, &ep, &budget)) {
                *end_pos = ep;
                return true;
            }
            start = i + 1;
        }
    }
    return false;
}

bool psh_regex_search(const char *pat, const char *text, usize text_len,
                      bool icase, bool fixed, bool word, bool whole_line,
                      usize *match_start, usize *match_len) {
    if (!pat || !text) return false;
    if (fixed) {
        usize plen = psh_strlen(pat);
        if (plen == 0) {
            if (match_start) *match_start = 0;
            if (match_len) *match_len = 0;
            return true;
        }
        if (whole_line) {
            if (plen != text_len) return false;
            bool ok = icase ? (psh_strncasecmp(text, pat, plen) == 0)
                            : (psh_strncmp(text, pat, plen) == 0);
            if (ok) {
                if (match_start) *match_start = 0;
                if (match_len) *match_len = plen;
            }
            return ok;
        }
        for (usize i = 0; i + plen <= text_len; i++) {
            bool ok = icase ? (psh_strncasecmp(text + i, pat, plen) == 0)
                            : (psh_strncmp(text + i, pat, plen) == 0);
            if (!ok) continue;
            if (word) {
                if (i > 0 && rx_is_word(text[i - 1])) continue;
                if (i + plen < text_len && rx_is_word(text[i + plen])) continue;
            }
            if (match_start) *match_start = i;
            if (match_len) *match_len = plen;
            return true;
        }
        return false;
    }

    usize max_start = whole_line ? 0 : text_len;
    for (usize i = 0; i <= max_start; i++) {
        if (word && i > 0 && rx_is_word(text[i - 1])) continue;
        usize ep = i;
        if (rx_match_alt(pat, text, text_len, i, icase, whole_line, word, &ep)) {
            if (match_start) *match_start = i;
            if (match_len) *match_len = ep - i;
            return true;
        }
    }
    return false;
}

/* ==================== Arithmetic Evaluator ($((...))) ==================== */

typedef struct {
    PosixShell *sh;
    const char *p;
    bool ok;
    bool eval;
    u32  depth;
} ArithCtx;

static void ar_ws(ArithCtx *c) { while (psh_isspace(*c->p)) c->p++; }
static i64 ar_assign(ArithCtx *c);

static i64 ar_primary(ArithCtx *c) {
    ar_ws(c);
    if (!c->ok || c->depth > 24) { c->ok = false; return 0; }
    if (*c->p == '(') {
        c->p++;
        c->depth++;
        i64 v = ar_assign(c);
        c->depth--;
        ar_ws(c);
        if (*c->p == ')') c->p++;
        else c->ok = false;
        return v;
    }
    if (*c->p == '$') c->p++;
    if (psh_isdigit(*c->p)) {
        u64 uv = 0;
        u32 base = 10;
        if (c->p[0] == '0' && (c->p[1] == 'x' || c->p[1] == 'X')) { base = 16; c->p += 2; }
        else if (c->p[0] == '0' && psh_isdigit(c->p[1])) { base = 8; c->p++; }
        while (*c->p) {
            u32 d = 99;
            if (*c->p >= '0' && *c->p <= '9') d = (u32)(*c->p - '0');
            else if (*c->p >= 'a' && *c->p <= 'f') d = (u32)(*c->p - 'a' + 10);
            else if (*c->p >= 'A' && *c->p <= 'F') d = (u32)(*c->p - 'A' + 10);
            if (d >= base) break;
            uv = uv * base + d;
            c->p++;
        }
        return (i64)uv;
    }
    if (psh_is_name_start(*c->p)) {
        char name[PSH_VAR_NAME_MAX];
        usize np = 0;
        while (psh_is_name_char(*c->p) && np + 1 < sizeof(name)) name[np++] = *c->p++;
        while (psh_is_name_char(*c->p)) c->p++;
        name[np] = 0;
        const char *vs = psh_var_get(c->sh, name);
        i64 v = 0;
        if (vs && vs[0]) {
            if (!psh_parse_i64(vs, &v)) v = 0;
        }
        if (c->p[0] == '+' && c->p[1] == '+') {
            c->p += 2;
            if (c->eval) {
                i64 nv = (i64)((u64)v + 1ULL);
                char vb[24]; psh_fmt_i64(vb, sizeof(vb), nv);
                psh_var_set(c->sh, name, vb, 0);
            }
            return v;
        }
        if (c->p[0] == '-' && c->p[1] == '-') {
            c->p += 2;
            if (c->eval) {
                i64 nv = (i64)((u64)v - 1ULL);
                char vb[24]; psh_fmt_i64(vb, sizeof(vb), nv);
                psh_var_set(c->sh, name, vb, 0);
            }
            return v;
        }
        return v;
    }
    c->ok = false;
    return 0;
}

static i64 ar_unary(ArithCtx *c) {
    ar_ws(c);
    if (!c->ok || c->depth > 24) { c->ok = false; return 0; }
    i64 res = 0;
    c->depth++;
    if (*c->p == '+') { c->p++; res = ar_unary(c); }
    else if (*c->p == '-') { c->p++; res = (i64)(0ULL - (u64)ar_unary(c)); }
    else if (*c->p == '~') { c->p++; res = (i64)(~(u64)ar_unary(c)); }
    else if (*c->p == '!') { c->p++; res = ar_unary(c) == 0 ? 1 : 0; }
    else res = ar_primary(c);
    c->depth--;
    return res;
}

static i64 ar_mul(ArithCtx *c) {
    i64 l = ar_unary(c);
    for (;;) {
        ar_ws(c);
        char op = *c->p;
        if (op != '*' && op != '/' && op != '%') break;
        if (c->p[1] == '=') break;
        c->p++;
        i64 r = ar_unary(c);
        if (!c->eval) continue;
        if (op == '*') l = (i64)((u64)l * (u64)r);
        else if (r == 0) { c->ok = false; return 0; }
        else if (l == (-0x7FFFFFFFFFFFFFFFLL - 1LL) && r == -1) l = (op == '/') ? l : 0;
        else l = (op == '/') ? (l / r) : (l % r);
    }
    return l;
}

static i64 ar_add(ArithCtx *c) {
    i64 l = ar_mul(c);
    for (;;) {
        ar_ws(c);
        char op = *c->p;
        if ((op != '+' && op != '-') || c->p[1] == '=' || c->p[1] == op) break;
        c->p++;
        i64 r = ar_mul(c);
        l = (op == '+') ? (i64)((u64)l + (u64)r) : (i64)((u64)l - (u64)r);
    }
    return l;
}

static i64 ar_shift(ArithCtx *c) {
    i64 l = ar_add(c);
    for (;;) {
        ar_ws(c);
        if (c->p[0] == '<' && c->p[1] == '<' && c->p[2] != '=') {
            c->p += 2;
            i64 r = ar_add(c);
            l = (r < 0 || r >= 64) ? 0 : (i64)((u64)l << (u64)r);
        } else if (c->p[0] == '>' && c->p[1] == '>' && c->p[2] != '=') {
            c->p += 2;
            i64 r = ar_add(c);
            if (r < 0 || r >= 64) l = (l < 0 ? -1 : 0);
            else if (l < 0) l = (i64)(~((u64)(~l) >> (u64)r));
            else l = (i64)((u64)l >> (u64)r);
        } else break;
    }
    return l;
}

static i64 ar_rel(ArithCtx *c) {
    i64 l = ar_shift(c);
    for (;;) {
        ar_ws(c);
        if (c->p[0] == '<' && c->p[1] == '=') { c->p += 2; l = l <= ar_shift(c); }
        else if (c->p[0] == '>' && c->p[1] == '=') { c->p += 2; l = l >= ar_shift(c); }
        else if (c->p[0] == '<' && c->p[1] != '<') { c->p++; l = l < ar_shift(c); }
        else if (c->p[0] == '>' && c->p[1] != '>') { c->p++; l = l > ar_shift(c); }
        else break;
    }
    return l;
}

static i64 ar_eq(ArithCtx *c) {
    i64 l = ar_rel(c);
    for (;;) {
        ar_ws(c);
        if (c->p[0] == '=' && c->p[1] == '=') { c->p += 2; l = l == ar_rel(c); }
        else if (c->p[0] == '!' && c->p[1] == '=') { c->p += 2; l = l != ar_rel(c); }
        else break;
    }
    return l;
}

static i64 ar_band(ArithCtx *c) {
    i64 l = ar_eq(c);
    for (;;) {
        ar_ws(c);
        if (c->p[0] == '&' && c->p[1] != '&' && c->p[1] != '=') { c->p++; l = (i64)((u64)l & (u64)ar_eq(c)); }
        else break;
    }
    return l;
}

static i64 ar_bxor(ArithCtx *c) {
    i64 l = ar_band(c);
    for (;;) {
        ar_ws(c);
        if (c->p[0] == '^' && c->p[1] != '=') { c->p++; l = (i64)((u64)l ^ (u64)ar_band(c)); }
        else break;
    }
    return l;
}

static i64 ar_bor(ArithCtx *c) {
    i64 l = ar_bxor(c);
    for (;;) {
        ar_ws(c);
        if (c->p[0] == '|' && c->p[1] != '|' && c->p[1] != '=') { c->p++; l = (i64)((u64)l | (u64)ar_bxor(c)); }
        else break;
    }
    return l;
}

static i64 ar_land(ArithCtx *c) {
    i64 l = ar_bor(c);
    for (;;) {
        ar_ws(c);
        if (c->p[0] == '&' && c->p[1] == '&') {
            c->p += 2;
            bool pe = c->eval;
            c->eval = pe && (l != 0);
            i64 r = ar_bor(c);
            c->eval = pe;
            l = (l != 0 && r != 0) ? 1 : 0;
        } else break;
    }
    return l;
}

static i64 ar_lor(ArithCtx *c) {
    i64 l = ar_land(c);
    for (;;) {
        ar_ws(c);
        if (c->p[0] == '|' && c->p[1] == '|') {
            c->p += 2;
            bool pe = c->eval;
            c->eval = pe && (l == 0);
            i64 r = ar_land(c);
            c->eval = pe;
            l = (l != 0 || r != 0) ? 1 : 0;
        } else break;
    }
    return l;
}

static i64 ar_tern(ArithCtx *c) {
    if (!c->ok || c->depth > 24) { c->ok = false; return 0; }
    i64 cond = ar_lor(c);
    ar_ws(c);
    if (*c->p == '?') {
        c->p++;
        bool pe = c->eval;
        c->depth++;
        c->eval = pe && (cond != 0);
        i64 t = ar_assign(c);
        ar_ws(c);
        if (*c->p == ':') c->p++;
        else { c->eval = pe; c->depth--; c->ok = false; return 0; }
        c->eval = pe && (cond == 0);
        i64 f = ar_tern(c);
        c->eval = pe;
        c->depth--;
        return cond ? t : f;
    }
    return cond;
}

static i64 ar_assign(ArithCtx *c) {
    ar_ws(c);
    if (!c->ok || c->depth > 24) { c->ok = false; return 0; }
    const char *save = c->p;
    if (psh_is_name_start(*c->p)) {
        char name[PSH_VAR_NAME_MAX];
        usize np = 0;
        while (psh_is_name_char(*c->p) && np + 1 < sizeof(name)) name[np++] = *c->p++;
        while (psh_is_name_char(*c->p)) c->p++;
        name[np] = 0;
        ar_ws(c);
        char op = 0;
        if (c->p[0] == '=' && c->p[1] != '=') { op = '='; c->p++; }
        else if (c->p[0] == '+' && c->p[1] == '=') { op = '+'; c->p += 2; }
        else if (c->p[0] == '-' && c->p[1] == '=') { op = '-'; c->p += 2; }
        else if (c->p[0] == '*' && c->p[1] == '=') { op = '*'; c->p += 2; }
        else if (c->p[0] == '/' && c->p[1] == '=') { op = '/'; c->p += 2; }
        if (op) {
            c->depth++;
            i64 rhs = ar_assign(c);
            c->depth--;
            if (!c->eval) return rhs;
            i64 cur = 0; psh_parse_i64(psh_var_get(c->sh, name), &cur);
            i64 nv = rhs;
            if (op == '+') nv = (i64)((u64)cur + (u64)rhs);
            else if (op == '-') nv = (i64)((u64)cur - (u64)rhs);
            else if (op == '*') nv = (i64)((u64)cur * (u64)rhs);
            else if (op == '/') { if (rhs == 0) { c->ok = false; return 0; } nv = (cur == (-0x7FFFFFFFFFFFFFFFLL - 1LL) && rhs == -1) ? cur : cur / rhs; }
            char vb[24]; psh_fmt_i64(vb, sizeof(vb), nv);
            psh_var_set(c->sh, name, vb, 0);
            return nv;
        }
        c->p = save;
    }
    return ar_tern(c);
}

i64 psh_eval_arith(PosixShell *sh, const char *expr, bool *ok) {
    ArithCtx c = { .sh = sh, .p = expr ? expr : "", .ok = true, .eval = true, .depth = 0 };
    ar_ws(&c);
    if (!*c.p) { if (ok) *ok = true; return 0; }
    i64 v = ar_assign(&c);
    while (c.ok && *c.p == ',') {
        c.p++;
        v = ar_assign(&c);
    }
    ar_ws(&c);
    if (*c.p != 0) c.ok = false;
    if (ok) *ok = c.ok;
    return v;
}

/* ==================== Expansion Engine ==================== */

static void expand_put(char *out, usize *op, usize cap, const char *s) {
    if (!s) return;
    while (*s && *op + 1 < cap) out[(*op)++] = *s++;
    out[*op] = 0;
}

static void expand_word_into(PosixShell *sh, const char *src, usize slen,
                             char *out, usize cap, bool *had_unquoted_glob) {
    usize i = 0, op = 0;
    bool in_sq = false, in_dq = false;
    if (had_unquoted_glob) *had_unquoted_glob = false;
    if (!out || cap == 0) return;
    out[0] = 0;
    if (sh->expand_depth >= PSH_MAX_EXPAND_DEPTH) return;

    /* Leading tilde expansion */
    if (slen > 0 && src[0] == '~' && (slen == 1 || src[1] == '/')) {
        const char *home = psh_var_get(sh, "HOME");
        expand_put(out, &op, cap, home[0] ? home : "/home");
        i = 1;
    }

    while (i < slen && op + 1 < cap) {
        char c = src[i];
        if (!in_dq && c == '\'') {
            in_sq = !in_sq;
            i++;
            continue;
        }
        if (!in_sq && c == '"') {
            in_dq = !in_dq;
            i++;
            continue;
        }
        if (!in_sq && c == '\\' && i + 1 < slen) {
            char nxt = src[i + 1];
            if (in_dq && nxt != '$' && nxt != '`' && nxt != '"' && nxt != '\\' && nxt != '\n') {
                out[op++] = '\\';
                if (op + 1 < cap) out[op++] = nxt;
            } else if (nxt != '\n') {
                out[op++] = nxt;
            }
            i += 2;
            continue;
        }
        if (!in_sq && !in_dq && (c == '*' || c == '?' || c == '[')) {
            if (had_unquoted_glob) *had_unquoted_glob = true;
            out[op++] = c;
            i++;
            continue;
        }
        if (!in_sq && c == '`') {
            i++;
            usize start = i;
            while (i < slen && src[i] != '`') {
                if (src[i] == '\\' && i + 1 < slen) i++;
                i++;
            }
            usize clen = i - start;
            if (i < slen && src[i] == '`') i++;
            if (sh->depth + 1 < PSH_MAX_DEPTH) {
                PshFrame *cf = &sh->frames[sh->depth];
                char sub[512];
                usize sn = clen < sizeof(sub) - 1 ? clen : sizeof(sub) - 1;
                psh_memcpy(sub, src + start, sn);
                sub[sn] = 0;
                psh_buf_reset(&cf->subst_out);
                psh_buf_reset(&cf->stage_err);
                (void)psh_exec_script(sh, sub, NULL, &cf->subst_out, &cf->stage_err);
                usize ol = cf->subst_out.len;
                while (ol > 0 && cf->subst_out.data[ol - 1] == '\n') ol--;
                for (usize k = 0; k < ol && op + 1 < cap; k++) out[op++] = cf->subst_out.data[k];
            }
            continue;
        }
        if (!in_sq && c == '$' && i + 1 < slen) {
            char nxt = src[i + 1];
            /* Arithmetic expansion $(( ... )) */
            if (nxt == '(' && i + 2 < slen && src[i + 2] == '(') {
                i += 3;
                int pdepth = 1;
                usize start = i;
                while (i < slen && pdepth > 0) {
                    if (src[i] == '(') pdepth++;
                    else if (src[i] == ')') {
                        if (pdepth == 1 && i + 1 < slen && src[i + 1] == ')') break;
                        pdepth--;
                    }
                    i++;
                }
                usize elen = i - start;
                if (i + 1 < slen && src[i] == ')' && src[i + 1] == ')') i += 2;
                char raw_expr[256], exp_expr[256];
                usize en = elen < sizeof(raw_expr) - 1 ? elen : sizeof(raw_expr) - 1;
                psh_memcpy(raw_expr, src + start, en);
                raw_expr[en] = 0;
                sh->expand_depth++;
                expand_word_into(sh, raw_expr, en, exp_expr, sizeof(exp_expr), NULL);
                sh->expand_depth--;
                bool ok = false;
                i64 val = psh_eval_arith(sh, exp_expr, &ok);
                if (ok) {
                    char vb[24]; psh_fmt_i64(vb, sizeof(vb), val);
                    expand_put(out, &op, cap, vb);
                } else {
                    expand_put(out, &op, cap, "0");
                }
                continue;
            }
            /* Command substitution $( ... ) */
            if (nxt == '(') {
                i += 2;
                int pdepth = 1;
                usize start = i;
                while (i < slen && pdepth > 0) {
                    if (src[i] == '(') pdepth++;
                    else if (src[i] == ')') pdepth--;
                    if (pdepth == 0) break;
                    i++;
                }
                usize clen = i - start;
                if (i < slen && src[i] == ')') i++;
                if (sh->depth + 1 < PSH_MAX_DEPTH) {
                    PshFrame *cf = &sh->frames[sh->depth];
                    char sub[512];
                    usize sn = clen < sizeof(sub) - 1 ? clen : sizeof(sub) - 1;
                    psh_memcpy(sub, src + start, sn);
                    sub[sn] = 0;
                    psh_buf_reset(&cf->subst_out);
                    psh_buf_reset(&cf->stage_err);
                    (void)psh_exec_script(sh, sub, NULL, &cf->subst_out, &cf->stage_err);
                    usize ol = cf->subst_out.len;
                    while (ol > 0 && cf->subst_out.data[ol - 1] == '\n') ol--;
                    for (usize k = 0; k < ol && op + 1 < cap; k++) out[op++] = cf->subst_out.data[k];
                }
                continue;
            }
            /* Braced parameter expansion ${ ... } */
            if (nxt == '{') {
                i += 2;
                usize start = i;
                int bdepth = 1;
                while (i < slen && bdepth > 0) {
                    if (src[i] == '{') bdepth++;
                    else if (src[i] == '}') { bdepth--; if (bdepth == 0) break; }
                    i++;
                }
                usize blen = i - start;
                if (i < slen && src[i] == '}') i++;
                char inner[256];
                usize bn = blen < sizeof(inner) - 1 ? blen : sizeof(inner) - 1;
                psh_memcpy(inner, src + start, bn);
                inner[bn] = 0;

                if (inner[0] == '#') {
                    const char *val = psh_var_get(sh, inner + 1);
                    char lb[24]; psh_fmt_u64(lb, sizeof(lb), psh_strlen(val));
                    expand_put(out, &op, cap, lb);
                    continue;
                }
                char vname[PSH_VAR_NAME_MAX];
                usize vp = 0;
                const char *q = inner;
                while (psh_is_name_char(*q) && vp + 1 < sizeof(vname)) vname[vp++] = *q++;
                if (vp == 0 && (*q == '?' || *q == '$' || *q == '#' || psh_isdigit(*q))) {
                    vname[vp++] = *q++;
                }
                vname[vp] = 0;
                const char *val = "";
                bool is_set = false;
                char spec_buf[32]; spec_buf[0] = 0;
                if (psh_strcmp(vname, "?") == 0) { psh_fmt_i64(spec_buf, sizeof(spec_buf), sh->last_status); val = spec_buf; is_set = true; }
                else if (psh_strcmp(vname, "$") == 0) { psh_fmt_u64(spec_buf, sizeof(spec_buf), sh->ops.get_pid ? sh->ops.get_pid(sh->ops.ctx) : 1); val = spec_buf; is_set = true; }
                else if (psh_strcmp(vname, "#") == 0) { psh_fmt_u64(spec_buf, sizeof(spec_buf), sh->pos.count); val = spec_buf; is_set = true; }
                else if (vp == 1 && psh_isdigit(vname[0])) {
                    u32 idx = (u32)(vname[0] - '0');
                    if (idx == 0) { val = sh->arg0; is_set = true; }
                    else if (idx - 1 < sh->pos.count) { val = sh->pos.args[idx - 1]; is_set = true; }
                } else {
                    is_set = psh_var_is_set(sh, vname);
                    val = psh_var_get(sh, vname);
                }

                if (*q == 0) {
                    expand_put(out, &op, cap, val);
                } else if (q[0] == ':' && q[1] == '-') {
                    expand_put(out, &op, cap, (is_set && val[0]) ? val : (q + 2));
                } else if (q[0] == '-') {
                    expand_put(out, &op, cap, is_set ? val : (q + 1));
                } else if (q[0] == ':' && q[1] == '=') {
                    if (!is_set || !val[0]) { psh_var_set(sh, vname, q + 2, 0); val = q + 2; }
                    expand_put(out, &op, cap, val);
                } else if (q[0] == ':' && q[1] == '+') {
                    if (is_set && val[0]) expand_put(out, &op, cap, q + 2);
                } else if (q[0] == '%') {
                    const char *pat = q + (q[1] == '%' ? 2 : 1);
                    usize vlen = psh_strlen(val);
                    usize cut = vlen;
                    for (usize k = vlen; ; k--) {
                        if (psh_glob_match(pat, val + k)) { cut = k; if (q[1] != '%') break; }
                        if (k == 0) break;
                    }
                    for (usize k = 0; k < cut && op + 1 < cap; k++) out[op++] = val[k];
                    out[op] = 0;
                } else if (q[0] == '#') {
                    const char *pat = q + (q[1] == '#' ? 2 : 1);
                    usize vlen = psh_strlen(val);
                    usize skip = 0;
                    for (usize k = 0; k <= vlen; k++) {
                        char tmp[PSH_VAR_VAL_MAX];
                        usize tn = k < sizeof(tmp) - 1 ? k : sizeof(tmp) - 1;
                        psh_memcpy(tmp, val, tn); tmp[tn] = 0;
                        if (psh_glob_match(pat, tmp)) { skip = k; if (q[1] != '#') break; }
                    }
                    expand_put(out, &op, cap, val + skip);
                } else {
                    expand_put(out, &op, cap, val);
                }
                continue;
            }
            /* Special single-char parameters */
            if (nxt == '?') { char vb[16]; psh_fmt_i64(vb, sizeof(vb), sh->last_status); expand_put(out, &op, cap, vb); i += 2; continue; }
            if (nxt == '$') { char vb[16]; psh_fmt_u64(vb, sizeof(vb), sh->ops.get_pid ? sh->ops.get_pid(sh->ops.ctx) : 1); expand_put(out, &op, cap, vb); i += 2; continue; }
            if (nxt == '#') { char vb[16]; psh_fmt_u64(vb, sizeof(vb), sh->pos.count); expand_put(out, &op, cap, vb); i += 2; continue; }
            if (nxt == '0') { expand_put(out, &op, cap, sh->arg0); i += 2; continue; }
            if (nxt >= '1' && nxt <= '9') {
                u32 idx = (u32)(nxt - '1');
                if (idx < sh->pos.count) expand_put(out, &op, cap, sh->pos.args[idx]);
                i += 2;
                continue;
            }
            if (nxt == '*' || nxt == '@') {
                for (u32 k = 0; k < sh->pos.count; k++) {
                    if (k > 0 && op + 1 < cap) out[op++] = ' ';
                    expand_put(out, &op, cap, sh->pos.args[k]);
                }
                i += 2;
                continue;
            }
            if (psh_is_name_start(nxt)) {
                i++;
                char vname[PSH_VAR_NAME_MAX];
                usize vp = 0;
                while (i < slen && psh_is_name_char(src[i])) {
                    if (vp + 1 < sizeof(vname)) vname[vp++] = src[i];
                    i++;
                }
                vname[vp] = 0;
                expand_put(out, &op, cap, psh_var_get(sh, vname));
                continue;
            }
        }
        out[op++] = c;
        i++;
    }
    out[op] = 0;
}

/* ==================== Lexer Helpers ==================== */

static const char *skip_hws(const char *p) {
    while (*p == ' ' || *p == '\t') p++;
    return p;
}

static const char *skip_ws_cmt(const char *p) {
    for (;;) {
        while (psh_isspace(*p)) p++;
        if (*p == '#') {
            while (*p && *p != '\n') p++;
            continue;
        }
        break;
    }
    return p;
}

/* Scan a single shell word respecting quotes, escapes, $(...), $((...)), `...` */
static const char *scan_word(const char *p, const char **out_start, usize *out_len) {
    while (*p == ' ' || *p == '\t') p++;
    *out_start = p;
    bool in_sq = false, in_dq = false;
    while (*p) {
        char c = *p;
        if (!in_sq && c == '\\' && p[1]) { p += 2; continue; }
        if (!in_dq && c == '\'') { in_sq = !in_sq; p++; continue; }
        if (!in_sq && c == '"') { in_dq = !in_dq; p++; continue; }
        if (!in_sq && c == '$' && p[1] == '(') {
            int pd = 0;
            p++;
            while (*p) {
                if (*p == '(') pd++;
                else if (*p == ')') { pd--; if (pd == 0) { p++; break; } }
                p++;
            }
            continue;
        }
        if (!in_sq && c == '`') {
            p++;
            while (*p && *p != '`') { if (*p == '\\' && p[1]) p++; p++; }
            if (*p == '`') p++;
            continue;
        }
        if (!in_sq && !in_dq) {
            if (c == ' ' || c == '\t' || c == '\n' || c == '\r' ||
                c == ';' || c == '|' || c == '&' || c == '<' || c == '>' ||
                c == '(' || c == ')') break;
        }
        p++;
    }
    *out_len = (usize)(p - *out_start);
    return p;
}

static bool kw_at(const char *p, const char *kw) {
    usize n = psh_strlen(kw);
    if (psh_strncmp(p, kw, n) != 0) return false;
    char nxt = p[n];
    return nxt == 0 || psh_isspace(nxt) || nxt == ';' || nxt == '|' || nxt == '&' || nxt == ')' || nxt == '{';
}

/* Read until matching keyword pair (e.g. if/fi, do/done, case/esac, {/}) */
static const char *find_matching_kw(const char *p, const char *open1, const char *open2,
                                    const char *open3, const char *close_kw,
                                    const char *stop_alt1, const char *stop_alt2,
                                    const char **out_hit) {
    int depth = 0;
    bool in_sq = false, in_dq = false, at_cmd = true;
    while (*p) {
        if (!in_sq && !in_dq && *p == '#' && at_cmd) {
            while (*p && *p != '\n') p++;
            continue;
        }
        if (!in_sq && *p == '\\' && p[1]) { p += 2; at_cmd = false; continue; }
        if (!in_dq && *p == '\'') { in_sq = !in_sq; p++; at_cmd = false; continue; }
        if (!in_sq && *p == '"') { in_dq = !in_dq; p++; at_cmd = false; continue; }
        if (!in_sq && !in_dq) {
            if (*p == '\n' || *p == ';' || *p == '&' || *p == '|') {
                at_cmd = true; p++; continue;
            }
            if (psh_isspace(*p)) { p++; continue; }
            if (at_cmd) {
                if (depth == 0) {
                    if (stop_alt1 && kw_at(p, stop_alt1)) { if (out_hit) *out_hit = stop_alt1; return p; }
                    if (stop_alt2 && kw_at(p, stop_alt2)) { if (out_hit) *out_hit = stop_alt2; return p; }
                    if (close_kw && kw_at(p, close_kw)) { if (out_hit) *out_hit = close_kw; return p; }
                }
                if (open1 && kw_at(p, open1)) { depth++; p += psh_strlen(open1); continue; }
                if (open2 && kw_at(p, open2)) { depth++; p += psh_strlen(open2); continue; }
                if (open3 && kw_at(p, open3)) { depth++; p += psh_strlen(open3); continue; }
                if (close_kw && kw_at(p, close_kw) && depth > 0) {
                    depth--; p += psh_strlen(close_kw); continue;
                }
            }
            at_cmd = false;
        }
        p++;
    }
    if (out_hit) *out_hit = NULL;
    return p;
}

static bool is_valid_assign(const char *raw, usize raw_len, char *name_out, usize name_cap, const char **val_out, usize *val_len) {
    usize eq = 0;
    while (eq < raw_len && raw[eq] != '=') eq++;
    if (eq == 0 || eq >= raw_len) return false;
    if (!psh_is_name_start(raw[0])) return false;
    for (usize i = 1; i < eq; i++) {
        if (!psh_is_name_char(raw[i])) return false;
    }
    usize n = eq < name_cap - 1 ? eq : name_cap - 1;
    psh_memcpy(name_out, raw, n);
    name_out[n] = 0;
    *val_out = raw + eq + 1;
    *val_len = raw_len - eq - 1;
    return true;
}

/* Expand unquoted glob against unified VFS */
static void push_arg_pool(char *pool, usize *pp, usize pool_cap,
                          char **argv, int *argc, int argv_cap, const char *s) {
    if (!pool || !pp || !argv || !argc || !s) return;
    if (*argc < 0 || *argc >= argv_cap) return;
    usize n = psh_strlen(s);
    if (n >= pool_cap || *pp >= pool_cap - n) return;
    argv[*argc] = pool + *pp;
    psh_memcpy(pool + *pp, s, n);
    pool[*pp + n] = 0;
    *pp += n + 1;
    (*argc)++;
}

static void expand_glob_push(PosixShell *sh, const char *pat,
                             char *pool, usize *pp, usize pool_cap,
                             char **argv, int *argc, int argv_cap) {
    /* Split into directory and basename pattern */
    const char *last_slash = NULL;
    for (const char *p = pat; *p; p++) if (*p == '/') last_slash = p;
    char dir_raw[PSH_MAX_PATH];
    const char *bpat = pat;
    bool had_dir = false;
    if (last_slash) {
        had_dir = true;
        usize dl = (usize)(last_slash - pat);
        if (dl == 0) { dir_raw[0] = '/'; dir_raw[1] = 0; }
        else {
            if (dl >= sizeof(dir_raw)) dl = sizeof(dir_raw) - 1;
            psh_memcpy(dir_raw, pat, dl);
            dir_raw[dl] = 0;
        }
        bpat = last_slash + 1;
    } else {
        psh_copy_lim(dir_raw, sh->cwd, sizeof(dir_raw));
    }
    char abs_dir[PSH_MAX_PATH];
    psh_resolve_path(sh, dir_raw, abs_dir, sizeof(abs_dir));
    i32 cnt = psh_vfs_list_dir(sh, abs_dir, sh->vfs_list_cache, PSH_MAX_STOR_ENTS);
    int matched = 0;
    for (i32 i = 0; i < cnt; i++) {
        if (*argc >= argv_cap) break;
        const char *name = sh->vfs_list_cache[i].name;
        if (name[0] == '.' && bpat[0] != '.') continue;
        if (psh_glob_match(bpat, name)) {
            char full[PSH_MAX_PATH];
            if (had_dir) {
                psh_copy_lim(full, dir_raw, sizeof(full));
                usize fl = psh_strlen(full);
                if (fl > 0 && full[fl - 1] != '/') psh_cat_lim(full, "/", sizeof(full));
                psh_cat_lim(full, name, sizeof(full));
            } else {
                psh_copy_lim(full, name, sizeof(full));
            }
            push_arg_pool(pool, pp, pool_cap, argv, argc, argv_cap, full);
            matched++;
        }
    }
    if (matched == 0) push_arg_pool(pool, pp, pool_cap, argv, argc, argv_cap, pat);
}

/* ==================== Compound Command Executor ==================== */

static i32 exec_list(PosixShell *sh, const char *p, const PshBuf *in, PshBuf *out, PshBuf *err);

static i32 exec_compound_list(PosixShell *sh, const char *body,
                              const PshBuf *in, PshBuf *out, PshBuf *err) {
    if (sh->compound_depth >= PSH_MAX_COMPOUND_DEPTH || sh->depth + 1U >= PSH_MAX_DEPTH) return 1;
    sh->compound_depth++;
    sh->depth++;
    i32 rc = exec_list(sh, body, in, out, err);
    sh->depth--;
    sh->compound_depth--;
    return rc;
}

static void copy_slice(char *dst, usize cap, const char *s, const char *e) {
    usize n = (e > s) ? (usize)(e - s) : 0;
    if (n >= cap) n = cap - 1;
    if (n > 0) psh_memcpy(dst, s, n);
    dst[n] = 0;
}

static bool exec_compound(PosixShell *sh, const char *src, const PshBuf *in, PshBuf *out, PshBuf *err, i32 *out_rc) {
    const char *p = skip_ws_cmt(src);
    if (!*p) return false;

    /* ( subshell ) */
    if (*p == '(') {
        int pd = 1;
        const char *start = p + 1;
        p++;
        bool sq = false, dq = false;
        while (*p && pd > 0) {
            if (!sq && *p == '\\' && p[1]) { p += 2; continue; }
            if (!dq && *p == '\'') { sq = !sq; p++; continue; }
            if (!sq && *p == '"') { dq = !dq; p++; continue; }
            if (!sq && !dq) {
                if (*p == '(') pd++;
                else if (*p == ')') { pd--; if (pd == 0) break; }
            }
            p++;
        }
        char body[768];
        copy_slice(body, sizeof(body), start, p);
        /* Run in isolated depth frame with saved CWD */
        char saved_cwd[PSH_MAX_PATH];
        psh_copy_lim(saved_cwd, sh->cwd, sizeof(saved_cwd));
        i32 saved_status = sh->last_status;
        i32 rc = psh_exec_script(sh, body, in, out, err);
        psh_copy_lim(sh->cwd, saved_cwd, sizeof(sh->cwd));
        if (sh->flow == PSH_FLOW_EXIT) sh->flow = PSH_FLOW_NONE;
        sh->last_status = saved_status;
        *out_rc = rc;
        return true;
    }

    /* { group; } */
    if (kw_at(p, "{")) {
        const char *start = p + 1;
        int bd = 1;
        p++;
        bool sq = false, dq = false;
        while (*p && bd > 0) {
            if (!sq && *p == '\\' && p[1]) { p += 2; continue; }
            if (!dq && *p == '\'') { sq = !sq; p++; continue; }
            if (!sq && *p == '"') { dq = !dq; p++; continue; }
            if (!sq && !dq) {
                if (*p == '{') bd++;
                else if (*p == '}') { bd--; if (bd == 0) break; }
            }
            p++;
        }
        char body[768];
        copy_slice(body, sizeof(body), start, p);
        *out_rc = exec_compound_list(sh, body, in, out, err);
        return true;
    }

    /* if COND; then BODY [elif COND; then BODY]* [else BODY] fi */
    if (kw_at(p, "if")) {
        p += 2;
        bool done_branch = false;
        i32 rc = 0;
        for (;;) {
            const char *hit = NULL;
            const char *then_pos = find_matching_kw(p, "if", NULL, NULL, "fi", "then", NULL, &hit);
            if (!hit || psh_strcmp(hit, "then") != 0) break;
            char cond_s[384];
            copy_slice(cond_s, sizeof(cond_s), p, then_pos);
            p = then_pos + 4;
            const char *bhit = NULL;
            const char *bend = find_matching_kw(p, "if", NULL, NULL, "fi", "elif", "else", &bhit);
            if (!done_branch) {
                PshBuf *silent = NULL; (void)silent;
                i32 crc = exec_compound_list(sh, cond_s, in, out, err);
                if (crc == 0) {
                    char body[512];
                    copy_slice(body, sizeof(body), p, bend);
                    rc = exec_compound_list(sh, body, in, out, err);
                    done_branch = true;
                }
            }
            if (!bhit || psh_strcmp(bhit, "fi") == 0) break;
            if (psh_strcmp(bhit, "elif") == 0) { p = bend + 4; continue; }
            if (psh_strcmp(bhit, "else") == 0) {
                p = bend + 4;
                const char *fpos = find_matching_kw(p, "if", NULL, NULL, "fi", NULL, NULL, &bhit);
                if (!done_branch) {
                    char body[512];
                    copy_slice(body, sizeof(body), p, fpos);
                    rc = exec_compound_list(sh, body, in, out, err);
                }
                break;
            }
        }
        *out_rc = rc;
        return true;
    }

    /* for VAR [in WORDS...]; do BODY; done */
    if (kw_at(p, "for")) {
        p = skip_ws_cmt(p + 3);
        char vname[PSH_VAR_NAME_MAX];
        usize vp = 0;
        while (psh_is_name_char(*p) && vp + 1 < sizeof(vname)) vname[vp++] = *p++;
        while (psh_is_name_char(*p)) p++;
        vname[vp] = 0;
        p = skip_ws_cmt(p);

        char items_raw[512];
        items_raw[0] = 0;
        const char *do_pos = NULL;
        bool has_in = false;
        if (kw_at(p, "in")) {
            has_in = true;
            p += 2;
            const char *istart = p;
            const char *hit = NULL;
            do_pos = find_matching_kw(p, "for", "while", "until", "done", "do", NULL, &hit);
            if (!hit || psh_strcmp(hit, "do") != 0) { *out_rc = 2; return true; }
            copy_slice(items_raw, sizeof(items_raw), istart, do_pos);
            /* Trim trailing ; / whitespace */
            usize il = psh_strlen(items_raw);
            while (il > 0 && (psh_isspace(items_raw[il - 1]) || items_raw[il - 1] == ';')) items_raw[--il] = 0;
        } else {
            const char *hit = NULL;
            do_pos = find_matching_kw(p, "for", "while", "until", "done", "do", NULL, &hit);
            if (!hit || psh_strcmp(hit, "do") != 0) { *out_rc = 2; return true; }
        }
        p = do_pos + 2;
        const char *hit = NULL;
        const char *done_pos = find_matching_kw(p, "for", "while", "until", "done", NULL, NULL, &hit);
        char body[512];
        copy_slice(body, sizeof(body), p, done_pos);

        /* Expand list items (or iterate $@ when `in` is omitted) */
        char item_pool[512];
        char *items[32];
        int items_cap = (int)(sizeof(items) / sizeof(items[0]));
        int nitems = 0;
        usize pp = 0;
        if (!has_in) {
            for (u32 pi = 0; pi < sh->pos.count && nitems < items_cap; pi++) {
                push_arg_pool(item_pool, &pp, sizeof(item_pool), items, &nitems, items_cap, sh->pos.args[pi]);
            }
        } else {
            const char *ip = items_raw;
            while (*ip && nitems < items_cap) {
                const char *ws = NULL; usize wl = 0;
                ip = scan_word(ip, &ws, &wl);
                if (wl == 0) { ip = skip_hws(ip); if (*ip == ';') { ip++; continue; } break; }
                char exp[PSH_VAR_VAL_MAX];
                bool had_glob = false;
                expand_word_into(sh, ws, wl, exp, sizeof(exp), &had_glob);
                if (had_glob) expand_glob_push(sh, exp, item_pool, &pp, sizeof(item_pool), items, &nitems, items_cap);
                else push_arg_pool(item_pool, &pp, sizeof(item_pool), items, &nitems, items_cap, exp);
            }
        }

        i32 rc = 0;
        for (int i = 0; i < nitems && i < (int)PSH_MAX_LOOP_ITERS; i++) {
            if (vname[0]) psh_var_set(sh, vname, items[i], 0);
            rc = exec_compound_list(sh, body, in, out, err);
            if (sh->flow == PSH_FLOW_BREAK) {
                if (sh->flow_count <= 1) sh->flow = PSH_FLOW_NONE;
                else sh->flow_count--;
                break;
            }
            if (sh->flow == PSH_FLOW_CONTINUE) {
                if (sh->flow_count <= 1) { sh->flow = PSH_FLOW_NONE; continue; }
                sh->flow_count--;
                break;
            }
            if (sh->flow != PSH_FLOW_NONE) break;
        }
        *out_rc = rc;
        return true;
    }

    /* while / until COND; do BODY; done */
    if (kw_at(p, "while") || kw_at(p, "until")) {
        bool is_until = (p[0] == 'u');
        p += 5;
        const char *hit = NULL;
        const char *do_pos = find_matching_kw(p, "for", "while", "until", "done", "do", NULL, &hit);
        if (!hit || psh_strcmp(hit, "do") != 0) { *out_rc = 2; return true; }
        char cond_s[384], body[512];
        copy_slice(cond_s, sizeof(cond_s), p, do_pos);
        p = do_pos + 2;
        const char *done_pos = find_matching_kw(p, "for", "while", "until", "done", NULL, NULL, &hit);
        copy_slice(body, sizeof(body), p, done_pos);

        i32 rc = 0;
        for (u32 it = 0; it < PSH_MAX_LOOP_ITERS; it++) {
            if (++sh->steps > PSH_MAX_STEPS) break;
            i32 crc = exec_compound_list(sh, cond_s, in, out, err);
            bool run = is_until ? (crc != 0) : (crc == 0);
            if (!run || sh->flow != PSH_FLOW_NONE) break;
            rc = exec_compound_list(sh, body, in, out, err);
            if (sh->flow == PSH_FLOW_BREAK) {
                if (sh->flow_count <= 1) sh->flow = PSH_FLOW_NONE;
                else sh->flow_count--;
                break;
            }
            if (sh->flow == PSH_FLOW_CONTINUE) {
                if (sh->flow_count <= 1) { sh->flow = PSH_FLOW_NONE; continue; }
                sh->flow_count--;
                break;
            }
            if (sh->flow != PSH_FLOW_NONE) break;
        }
        *out_rc = rc;
        return true;
    }

    /* case WORD in pat1|pat2) BODY ;; ... esac */
    if (kw_at(p, "case")) {
        p = skip_ws_cmt(p + 4);
        const char *ws = NULL; usize wl = 0;
        p = scan_word(p, &ws, &wl);
        char word[PSH_VAR_VAL_MAX];
        expand_word_into(sh, ws, wl, word, sizeof(word), NULL);
        p = skip_ws_cmt(p);
        if (!kw_at(p, "in")) { *out_rc = 2; return true; }
        p = skip_ws_cmt(p + 2);
        const char *hit = NULL;
        const char *esac_pos = find_matching_kw(p, "case", NULL, NULL, "esac", NULL, NULL, &hit);
        i32 rc = 0;
        while (p < esac_pos) {
            p = skip_ws_cmt(p);
            if (p >= esac_pos) break;
            if (*p == '(') p++;
            const char *rp = p;
            while (rp < esac_pos && *rp != ')') rp++;
            if (rp >= esac_pos) break;
            char pats[256];
            copy_slice(pats, sizeof(pats), p, rp);
            p = rp + 1;
            /* Find ';;' or esac */
            const char *bstart = p;
            bool sq = false, dq = false;
            while (p < esac_pos) {
                if (!sq && *p == '\\' && p + 1 < esac_pos) { p += 2; continue; }
                if (!dq && *p == '\'') { sq = !sq; p++; continue; }
                if (!sq && *p == '"') { dq = !dq; p++; continue; }
                if (!sq && !dq && p[0] == ';' && p + 1 < esac_pos && p[1] == ';') break;
                p++;
            }
            const char *bend = p;
            if (p + 1 < esac_pos && p[0] == ';' && p[1] == ';') p += 2;

            bool matched = false;
            char *q = pats;
            while (*q) {
                while (psh_isspace(*q)) q++;
                char *pe = q;
                while (*pe && *pe != '|') pe++;
                char saved = *pe; *pe = 0;
                char pexp[128];
                expand_word_into(sh, q, psh_strlen(q), pexp, sizeof(pexp), NULL);
                if (psh_glob_match(pexp, word)) matched = true;
                *pe = saved;
                if (matched) break;
                q = saved == '|' ? pe + 1 : pe;
            }
            if (matched) {
                char body[512];
                copy_slice(body, sizeof(body), bstart, bend);
                rc = exec_compound_list(sh, body, in, out, err);
                break;
            }
        }
        *out_rc = rc;
        return true;
    }

    return false;
}

/* ==================== Simple Command + Redirections ==================== */

static bool apply_redirs_out(PosixShell *sh, const PshRedir *redirs, int nredir,
                             PshBuf *cmd_out, PshBuf *cmd_err, PshBuf *parent_out, PshBuf *parent_err) {
    bool redir_out = false, redir_err = false, ok = true;
    bool merge_err_to_out = false, merge_out_to_err = false;
    char abs_p[PSH_MAX_PATH];

    for (int i = 0; i < nredir; i++) {
        if (redirs[i].type == 6) merge_err_to_out = true;
        else if (redirs[i].type == 7) merge_out_to_err = true;
    }

    if (merge_err_to_out) {
        psh_buf_putn(cmd_out, cmd_err->data, cmd_err->len);
        psh_buf_reset(cmd_err);
    }
    if (merge_out_to_err) {
        psh_buf_putn(cmd_err, cmd_out->data, cmd_out->len);
        psh_buf_reset(cmd_out);
    }

    for (int i = 0; i < nredir; i++) {
        i32 t = redirs[i].type;
        if (t == 1 || t == 2 || t == 8) {
            psh_resolve_path(sh, redirs[i].target, abs_p, sizeof(abs_p));
            if (t == 8) {
                psh_buf_putn(cmd_out, cmd_err->data, cmd_err->len);
                psh_buf_reset(cmd_err);
                redir_err = true;
            }
            if (psh_vfs_write(sh, abs_p, cmd_out->data, cmd_out->len, (t == 2), parent_err) < 0) ok = false;
            redir_out = true;
        } else if (t == 4 || t == 5) {
            psh_resolve_path(sh, redirs[i].target, abs_p, sizeof(abs_p));
            if (psh_vfs_write(sh, abs_p, cmd_err->data, cmd_err->len, (t == 5), parent_err) < 0) ok = false;
            redir_err = true;
        }
    }

    if (!redir_out && parent_out) psh_buf_putn(parent_out, cmd_out->data, cmd_out->len);
    if (!redir_err && parent_err) psh_buf_putn(parent_err, cmd_err->data, cmd_err->len);
    return ok;
}

i32 psh_exec_simple_argv(PosixShell *sh, int argc, char **argv,
                         const PshBuf *in, PshBuf *out, PshBuf *err) {
    if (argc <= 0 || !argv || !argv[0] || !argv[0][0]) return 0;

    /* Check shell function */
    const char *fbody = psh_func_get(sh, argv[0]);
    if (fbody && sh->depth + 1 < PSH_MAX_DEPTH) {
        PshPosParams saved_pos;
        psh_memcpy(&saved_pos, &sh->pos, sizeof(saved_pos));
        sh->pos.count = 0;
        for (int i = 1; i < argc && sh->pos.count < PSH_MAX_POS_ARGS; i++) {
            psh_copy_lim(sh->pos.args[sh->pos.count++], argv[i], PSH_POS_ARG_MAX);
        }
        char body_copy[PSH_FUNC_BODY_MAX];
        psh_copy_lim(body_copy, fbody, sizeof(body_copy));
        i32 rc = psh_exec_script(sh, body_copy, in, out, err);
        if (sh->flow == PSH_FLOW_RETURN) sh->flow = PSH_FLOW_NONE;
        psh_memcpy(&sh->pos, &saved_pos, sizeof(saved_pos));
        return rc;
    }

    /* Check POSIX builtins & core utilities */
    return psh_dispatch_cmd(sh, NULL, argc, argv, in, out, err);
}

static i32 exec_simple_str(PosixShell *sh, const char *raw_seg,
                           const PshBuf *in, PshBuf *out, PshBuf *err, bool in_pipe) {
    if (sh->depth >= PSH_MAX_DEPTH) return 1;
    if (++sh->steps > PSH_MAX_STEPS) return 126;

    const char *p = skip_ws_cmt(raw_seg);
    if (!*p) return 0;

    /* Check function definition: name() { body } */
    if (psh_is_name_start(*p)) {
        const char *q = p;
        while (psh_is_name_char(*q)) q++;
        const char *fn_end = q;
        q = skip_hws(q);
        if (q[0] == '(' && q[1] == ')') {
            q = skip_ws_cmt(q + 2);
            if (*q == '{') {
                char fn_name[PSH_FUNC_NAME_MAX];
                copy_slice(fn_name, sizeof(fn_name), p, fn_end);
                const char *bstart = q + 1;
                q++;
                int bd = 1;
                bool fsq = false, fdq = false;
                while (*q && bd > 0) {
                    if (!fsq && *q == '\\' && q[1]) { q += 2; continue; }
                    if (!fdq && *q == '\'') { fsq = !fsq; q++; continue; }
                    if (!fsq && *q == '"') { fdq = !fdq; q++; continue; }
                    if (!fsq && !fdq) {
                        if (*q == '{') bd++;
                        else if (*q == '}') { bd--; if (bd == 0) break; }
                    }
                    q++;
                }
                char fbody[PSH_FUNC_BODY_MAX];
                copy_slice(fbody, sizeof(fbody), bstart, q);
                psh_func_set(sh, fn_name, fbody);
                return 0;
            }
        }
    }

    /* Check compound commands */
    i32 crc = 0;
    if (exec_compound(sh, p, in, out, err, &crc)) return crc;

    /* Parse leading VAR=VAL, words, and redirections into depth frame */
    PshFrame *fr = &sh->frames[sh->depth];
    char *argv[PSH_MAX_ARGS];
    int argc = 0;
    usize pp = 0;
    int nredir = 0;
    char assign_names[4][PSH_VAR_NAME_MAX];
    char assign_vals[4][PSH_VAR_VAL_MAX];
    int nassign = 0;
    bool alias_checked = false;

    const char *cur = p;
    while (*cur) {
        cur = skip_hws(cur);
        if (!*cur || *cur == '#' || *cur == '\n') break;

        /* Redirections */
        i32 rtype = -1;
        if (psh_strncmp(cur, "2>&1", 4) == 0) { rtype = 6; cur += 4; }
        else if (psh_strncmp(cur, "1>&2", 4) == 0) { rtype = 7; cur += 4; }
        else if (psh_strncmp(cur, "2>>", 3) == 0) { rtype = 5; cur += 3; }
        else if (psh_strncmp(cur, "2>", 2) == 0) { rtype = 4; cur += 2; }
        else if (psh_strncmp(cur, "&>", 2) == 0) { rtype = 8; cur += 2; }
        else if (psh_strncmp(cur, "<<<", 3) == 0) { rtype = 3; cur += 3; }
        else if (psh_strncmp(cur, ">>", 2) == 0) { rtype = 2; cur += 2; }
        else if (*cur == '>') { rtype = 1; cur++; }
        else if (*cur == '<') { rtype = 0; cur++; }

        if (rtype >= 0) {
            char target[PSH_MAX_PATH];
            target[0] = 0;
            if (rtype != 6 && rtype != 7) {
                const char *ts = NULL; usize tl = 0;
                cur = scan_word(cur, &ts, &tl);
                expand_word_into(sh, ts, tl, target, sizeof(target), NULL);
            }
            if (nredir < (int)PSH_MAX_REDIR) {
                fr->redirs[nredir].type = rtype;
                psh_copy_lim(fr->redirs[nredir].target, target, PSH_MAX_PATH);
                nredir++;
            }
            continue;
        }

        const char *ws = NULL; usize wl = 0;
        cur = scan_word(cur, &ws, &wl);
        if (wl == 0) break;

        if (argc == 0 && nassign < 4) {
            const char *vs = NULL; usize vl = 0;
            if (is_valid_assign(ws, wl, assign_names[nassign], PSH_VAR_NAME_MAX, &vs, &vl)) {
                expand_word_into(sh, vs, vl, assign_vals[nassign], PSH_VAR_VAL_MAX, NULL);
                nassign++;
                continue;
            }
        }

        char exp[PSH_VAR_VAL_MAX];
        bool had_glob = false;
        expand_word_into(sh, ws, wl, exp, sizeof(exp), &had_glob);

        /* Alias expansion on first command word */
        if (argc == 0 && !alias_checked && sh->alias_depth < 4) {
            alias_checked = true;
            const char *al = psh_alias_get(sh, exp);
            if (al) {
                char expanded_cmd[512];
                psh_copy_lim(expanded_cmd, al, sizeof(expanded_cmd));
                if (*cur) { psh_cat_lim(expanded_cmd, " ", sizeof(expanded_cmd)); psh_cat_lim(expanded_cmd, cur, sizeof(expanded_cmd)); }
                sh->alias_depth++;
                i32 arc = exec_simple_str(sh, expanded_cmd, in, out, err, in_pipe);
                sh->alias_depth--;
                return arc;
            }
        }

        int argv_cap = (int)(sizeof(argv) / sizeof(argv[0]));
        if (had_glob) expand_glob_push(sh, exp, fr->arg_pool, &pp, PSH_ARG_BUF_MAX, argv, &argc, argv_cap);
        else push_arg_pool(fr->arg_pool, &pp, PSH_ARG_BUF_MAX, argv, &argc, argv_cap, exp);
    }

    /* Assignment-only statement */
    if (argc == 0) {
        for (int i = 0; i < nassign; i++) {
            psh_var_set(sh, assign_names[i], assign_vals[i], 0);
        }
        return sh->last_status;
    }

    /* Temporary scoped assignments for single command */
    char old_vals[4][PSH_VAR_VAL_MAX];
    bool had_old[4];
    for (int i = 0; i < nassign; i++) {
        had_old[i] = psh_var_is_set(sh, assign_names[i]);
        psh_copy_lim(old_vals[i], psh_var_get(sh, assign_names[i]), PSH_VAR_VAL_MAX);
        psh_var_set(sh, assign_names[i], assign_vals[i], 0);
    }

    /* Input redirections */
    const PshBuf *eff_in = in;
    for (int i = 0; i < nredir; i++) {
        if (fr->redirs[i].type == 0) {
            char abs_p[PSH_MAX_PATH];
            psh_resolve_path(sh, fr->redirs[i].target, abs_p, sizeof(abs_p));
            psh_buf_reset(&fr->file_tmp);
            i64 got = psh_vfs_read(sh, abs_p, fr->file_tmp.data, PSH_IO_CAP);
            if (got < 0) {
                psh_buf_puts(err, fr->redirs[i].target);
                psh_buf_puts(err, ": No such file or directory\n");
                for (int j = 0; j < nassign; j++) {
                    if (had_old[j]) psh_var_set(sh, assign_names[j], old_vals[j], 0);
                    else psh_var_unset(sh, assign_names[j]);
                }
                return 1;
            }
            fr->file_tmp.len = (usize)got;
            eff_in = &fr->file_tmp;
        } else if (fr->redirs[i].type == 3) {
            psh_buf_reset(&fr->file_tmp);
            psh_buf_puts(&fr->file_tmp, fr->redirs[i].target);
            psh_buf_putc(&fr->file_tmp, '\n');
            eff_in = &fr->file_tmp;
        }
    }

    if (sh->opts & PSH_OPT_XTRACE) {
        psh_buf_puts(err, "+ ");
        for (int i = 0; i < argc; i++) {
            if (i > 0) psh_buf_putc(err, ' ');
            psh_buf_puts(err, argv[i]);
        }
        psh_buf_putc(err, '\n');
    }

    bool has_out_redir = false;
    for (int i = 0; i < nredir; i++) {
        if (fr->redirs[i].type != 0 && fr->redirs[i].type != 3) has_out_redir = true;
    }

    i32 rc = 0;
    sh->in_pipeline = in_pipe;
    if (!has_out_redir) {
        if (sh->ops.native_hook && !psh_is_builtin_or_util(argv[0]) && !psh_func_get(sh, argv[0])) {
            rc = sh->ops.native_hook(sh->ops.ctx, p, argc, argv, eff_in, out, err);
            if (rc < 0) rc = psh_exec_simple_argv(sh, argc, argv, eff_in, out, err);
        } else {
            rc = psh_exec_simple_argv(sh, argc, argv, eff_in, out, err);
        }
    } else {
        PshBuf *co = &sh->cmd_tmp_a;
        PshBuf *ce = &sh->cmd_tmp_b;
        /* Use frame buffer if nested */
        if (sh->depth > 0) {
            co = &fr->subst_out;
            ce = &fr->stage_err;
        }
        psh_buf_reset(co);
        psh_buf_reset(ce);
        if (sh->ops.native_hook && !psh_is_builtin_or_util(argv[0]) && !psh_func_get(sh, argv[0])) {
            rc = sh->ops.native_hook(sh->ops.ctx, p, argc, argv, eff_in, co, ce);
            if (rc < 0) rc = psh_exec_simple_argv(sh, argc, argv, eff_in, co, ce);
        } else {
            rc = psh_exec_simple_argv(sh, argc, argv, eff_in, co, ce);
        }
        if (!apply_redirs_out(sh, fr->redirs, nredir, co, ce, out, err) && rc == 0) rc = 1;
    }

    for (int i = 0; i < nassign; i++) {
        if (had_old[i]) psh_var_set(sh, assign_names[i], old_vals[i], 0);
        else psh_var_unset(sh, assign_names[i]);
    }
    return rc;
}

/* ==================== Pipeline & List Splitter ==================== */

static i32 exec_pipeline(PosixShell *sh, const char *seg, const PshBuf *in, PshBuf *out, PshBuf *err) {
    const char *p = skip_ws_cmt(seg);
    bool negate = false;
    if (p[0] == '!' && (p[1] == ' ' || p[1] == '\t')) { negate = true; p = skip_hws(p + 1); }

    const char *stages[PSH_MAX_PIPE];
    usize stage_len[PSH_MAX_PIPE];
    int nstage = 0;

    bool sq = false, dq = false, at_cmd = true;
    int pd = 0, bd = 0, kwd = 0;
    const char *sstart = p;
    for (const char *c = p; ; c++) {
        if (*c == 0) {
            if (nstage < (int)PSH_MAX_PIPE) {
                stages[nstage] = sstart;
                stage_len[nstage] = (usize)(c - sstart);
                nstage++;
            }
            break;
        }
        if (!sq && *c == '\\' && c[1]) { c++; at_cmd = false; continue; }
        if (!dq && *c == '\'') { sq = !sq; at_cmd = false; continue; }
        if (!sq && *c == '"') { dq = !dq; at_cmd = false; continue; }
        if (!sq && !dq) {
            if (*c == '(') { pd++; at_cmd = false; }
            else if (*c == ')' && pd > 0) { pd--; at_cmd = false; }
            else if (*c == '{') { bd++; at_cmd = true; }
            else if (*c == '}' && bd > 0) { bd--; at_cmd = true; }
            else if (*c == ';' || *c == '\n') { at_cmd = true; }
            else if (*c == '|' && c[1] != '|' && (c == p || c[-1] != '>') && pd == 0 && bd == 0 && kwd == 0) {
                if (nstage < (int)PSH_MAX_PIPE) {
                    stages[nstage] = sstart;
                    stage_len[nstage] = (usize)(c - sstart);
                    nstage++;
                }
                sstart = c + 1;
                at_cmd = true;
            } else if (at_cmd && !psh_isspace(*c)) {
                if (kw_at(c, "if") || kw_at(c, "for") || kw_at(c, "while") ||
                    kw_at(c, "until") || kw_at(c, "case")) {
                    kwd++;
                } else if ((kw_at(c, "fi") || kw_at(c, "done") || kw_at(c, "esac")) && kwd > 0) {
                    kwd--;
                }
                at_cmd = false;
            }
        }
    }

    if (nstage == 1) {
        PshFrame *fr = &sh->frames[sh->depth];
        usize l = stage_len[0] < sizeof(fr->cmd_buf) - 1 ? stage_len[0] : sizeof(fr->cmd_buf) - 1;
        psh_memcpy(fr->cmd_buf, stages[0], l);
        fr->cmd_buf[l] = 0;
        i32 rc = exec_simple_str(sh, fr->cmd_buf, in, out, err, false);
        return negate ? (rc == 0 ? 1 : 0) : rc;
    }

    PshFrame *fr = &sh->frames[sh->depth];
    if (in) psh_buf_copy(&fr->pipe_in, in);
    else psh_buf_reset(&fr->pipe_in);

    i32 rc = 0;
    for (int i = 0; i < nstage; i++) {
        usize l = stage_len[i] < sizeof(fr->cmd_buf) - 1 ? stage_len[i] : sizeof(fr->cmd_buf) - 1;
        psh_memcpy(fr->cmd_buf, stages[i], l);
        fr->cmd_buf[l] = 0;

        bool last = (i == nstage - 1);
        psh_buf_reset(&fr->pipe_out);
        const PshBuf *sin = (i == 0 && !in) ? NULL : &fr->pipe_in;
        PshBuf *sout = last ? out : &fr->pipe_out;
        rc = exec_simple_str(sh, fr->cmd_buf, sin, sout, err, !last);
        if (!last) {
            psh_buf_copy(&fr->pipe_in, &fr->pipe_out);
        }
        if (sh->flow != PSH_FLOW_NONE) break;
    }
    return negate ? (rc == 0 ? 1 : 0) : rc;
}

static i32 exec_list(PosixShell *sh, const char *script, const PshBuf *in, PshBuf *out, PshBuf *err) {
    const char *p = script;
    i32 last_rc = sh->last_status;
    int pending_op = 0; /* 0=always, 1=&&, 2=|| */

    while (*p) {
        if (++sh->steps > PSH_MAX_STEPS) return 126;
        p = skip_ws_cmt(p);
        if (!*p) break;

        /* Find end of next pipeline/compound segment respecting quotes, parens, braces, keywords */
        const char *start = p;
        bool sq = false, dq = false;
        int pd = 0, bd = 0, kwd = 0;
        bool at_kw = true;
        int next_op = 0;
        const char *end = p;

        while (*end) {
            char c = *end;
            if (!sq && c == '\\' && end[1]) { end += 2; at_kw = false; continue; }
            if (!dq && c == '\'') { sq = !sq; end++; at_kw = false; continue; }
            if (!sq && c == '"') { dq = !dq; end++; at_kw = false; continue; }
            if (!sq && !dq) {
                if (c == '#' && at_kw) {
                    while (*end && *end != '\n') end++;
                    continue;
                }
                if (c == '(') { pd++; end++; at_kw = true; continue; }
                if (c == ')' && pd > 0) { pd--; end++; at_kw = false; continue; }
                if (c == '{') { bd++; end++; at_kw = true; continue; }
                if (c == '}' && bd > 0) { bd--; end++; at_kw = false; continue; }
                if (at_kw && pd == 0 && bd == 0) {
                    if (kw_at(end, "if")) { kwd++; end += 2; at_kw = true; continue; }
                    if (kw_at(end, "for")) { kwd++; end += 3; at_kw = true; continue; }
                    if (kw_at(end, "while")) { kwd++; end += 5; at_kw = true; continue; }
                    if (kw_at(end, "until")) { kwd++; end += 5; at_kw = true; continue; }
                    if (kw_at(end, "case")) { kwd++; end += 4; at_kw = true; continue; }
                    if (kwd > 0 && kw_at(end, "fi")) { kwd--; end += 2; at_kw = false; continue; }
                    if (kwd > 0 && kw_at(end, "done")) { kwd--; end += 4; at_kw = false; continue; }
                    if (kwd > 0 && kw_at(end, "esac")) { kwd--; end += 4; at_kw = false; continue; }
                }
                if (pd == 0 && bd == 0 && kwd == 0) {
                    if (end[0] == '&' && end[1] == '&') { next_op = 1; break; }
                    if (end[0] == '|' && end[1] == '|') { next_op = 2; break; }
                    if (c == ';' || c == '\n') { next_op = 0; break; }
                }
                if (c == ';' || c == '\n' || c == '|' || c == '&' || psh_isspace(c)) {
                    at_kw = true;
                } else {
                    at_kw = false;
                }
            }
            end++;
        }

        const char *resume = end;
        if (next_op == 1 || next_op == 2) resume = end + 2;
        else if (*end == ';' || *end == '\n') resume = end + 1;

        bool should_run = (pending_op == 0) ||
                          (pending_op == 1 && last_rc == 0) ||
                          (pending_op == 2 && last_rc != 0);

        if (should_run && end > start) {
            PshFrame *fr = &sh->frames[sh->depth];
            char seg[1024];
            copy_slice(seg, sizeof(seg), start, end);
            (void)fr;
            last_rc = exec_pipeline(sh, seg, in, out, err);
            sh->last_status = last_rc;
            if (sh->flow != PSH_FLOW_NONE) break;
            if ((sh->opts & PSH_OPT_ERREXIT) && last_rc != 0 && next_op == 0) break;
        }
        pending_op = next_op;
        p = resume;
    }
    return last_rc;
}

i32 psh_exec_script(PosixShell *sh, const char *script,
                    const PshBuf *in, PshBuf *out, PshBuf *err) {
    if (!sh || !script) return 0;
    if (sh->depth + 1 >= PSH_MAX_DEPTH) return 1;
    sh->depth++;
    i32 rc = exec_list(sh, script, in, out, err);
    sh->depth--;
    return rc;
}

i32 psh_exec(PosixShell *sh, const char *line) {
    if (!sh || !line) return 0;
    sh->steps = 0;
    sh->depth = 0;
    sh->alias_depth = 0;
    sh->compound_depth = 0;
    sh->expand_depth = 0;
    sh->flow = PSH_FLOW_NONE;
    sh->flow_count = 0;
    sh->suppress_out_emit = false;
    psh_buf_reset(&sh->top_in);
    psh_buf_reset(&sh->top_out);
    psh_buf_reset(&sh->top_err);

    i32 rc = exec_list(sh, line, NULL, &sh->top_out, &sh->top_err);
    sh->last_status = rc;

    if (sh->ops.write_out) {
        if (!sh->suppress_out_emit && sh->top_out.len > 0) {
            sh->ops.write_out(sh->ops.ctx, sh->top_out.data, sh->top_out.len, false);
        }
        if (sh->top_err.len > 0) {
            sh->ops.write_out(sh->ops.ctx, sh->top_err.data, sh->top_err.len, true);
        }
    }
    return rc;
}
