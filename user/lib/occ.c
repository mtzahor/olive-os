#include "occ.h"

/* Olive C Compiler (occ): freestanding minimalist native x86_64 ELF64 C compiler.
 * Emits strictly W^X-compliant ELF64 executables with zero libc dependencies.
 * Pure integer C11, zero malloc, zero float/SSE, all large state in BSS. */

#define OCC_MAX_TOKENS    2048U
#define OCC_MAX_STR_POOL  8192U
#define OCC_MAX_MACROS    48U
#define OCC_MAX_TYPEDEFS  24U
#define OCC_MAX_FUNCS     48U
#define OCC_MAX_GLOBALS   48U
#define OCC_MAX_LOCALS    48U
#define OCC_MAX_PATCHES   256U
#define OCC_MAX_LOOP_JMP  32U
#define OCC_MAX_LOOPS     12U
#define OCC_MAX_DEPTH     32U
#define OCC_NAME_MAX      32U

/* Token kinds */
typedef enum {
    TK_EOF = 0,
    TK_INT,
    TK_STR,
    TK_IDENT,
    /* Keywords */
    TK_VOID, TK_CHAR, TK_SHORT, TK_INT_KW, TK_LONG, TK_UNSIGNED, TK_BOOL,
    TK_SIGNED, TK_CONST, TK_STATIC, TK_EXTERN, TK_STRUCT, TK_TYPEDEF, TK_ENUM,
    TK_IF, TK_ELSE, TK_WHILE, TK_DO, TK_FOR, TK_RETURN, TK_BREAK, TK_CONTINUE,
    TK_SIZEOF, TK_TRUE, TK_FALSE, TK_NULL,
    /* Punctuation & operators */
    TK_LPAREN, TK_RPAREN, TK_LBRACE, TK_RBRACE, TK_LBRACK, TK_RBRACK,
    TK_SEMI, TK_COMMA, TK_COLON, TK_QMARK, TK_TILDE, TK_BANG,
    TK_PLUS, TK_MINUS, TK_STAR, TK_SLASH, TK_PERCENT,
    TK_AMP, TK_PIPE, TK_CARET, TK_LT, TK_GT, TK_EQ,
    TK_PLUSPLUS, TK_MINUSMINUS, TK_ARROW, TK_DOT,
    TK_EQEQ, TK_NEQ, TK_LE, TK_GE, TK_SHL, TK_SHR, TK_ANDAND, TK_OROR,
    TK_PLUSEQ, TK_MINUSEQ, TK_STAREQ, TK_SLASHEQ, TK_MODEQ,
    TK_ANDEQ, TK_OREQ, TK_XOREQ, TK_SHLEQ, TK_SHREQ,
    TK_ELLIPSIS,
} OccTokKind;

typedef struct {
    u8  kind;
    i64 ival;
    u32 str_off;
    u32 str_len;
    u32 line;
} OccTok;

/* Compact type representation */
typedef enum {
    TY_VOID  = 0,
    TY_CHAR  = 1,
    TY_SHORT = 2,
    TY_INT   = 3,
    TY_LONG  = 4,
    TY_BOOL  = 5,
} OccBaseTy;

typedef struct {
    u8   base;
    u8   ptr;
    bool is_unsigned;
    bool is_array;
    i32  arr_len;
} OccType;

typedef struct {
    char name[OCC_NAME_MAX];
    char val[64];
} OccMacro;

typedef struct {
    char    name[OCC_NAME_MAX];
    OccType ty;
} OccTypedef;

typedef struct {
    char name[OCC_NAME_MAX];
    OccType ret_ty;
    u32  text_off;
    bool defined;
    bool is_variadic;
    u8   nparams;
} OccFunc;

typedef struct {
    char    name[OCC_NAME_MAX];
    OccType ty;
    u64     va;
    bool    is_bss;
} OccGlobal;

typedef struct {
    char    name[OCC_NAME_MAX];
    OccType ty;
    i32     rbp_off; /* negative offset from rbp */
    i32     scope;
} OccLocal;

typedef struct {
    u32 at_off;      /* offset of 4-byte rel32 in text */
    u32 target_func; /* index in funcs[] */
} OccCallPatch;

typedef struct {
    u32 break_offs[OCC_MAX_LOOP_JMP];
    u32 break_cnt;
    u32 cont_offs[OCC_MAX_LOOP_JMP];
    u32 cont_cnt;
} OccLoop;

typedef struct {
    PosixShell *sh;
    bool failed;
    char err[128];
    u32  depth;

    /* Source & preprocessor buffer */
    char pp_buf[PSH_IO_CAP];
    usize pp_len;
    char inc_buf[4][PSH_IO_CAP];

    OccMacro   macros[OCC_MAX_MACROS];
    u32        macro_cnt;
    OccTypedef typedefs[OCC_MAX_TYPEDEFS];
    u32        typedef_cnt;

    /* Token stream */
    OccTok toks[OCC_MAX_TOKENS];
    u32    tok_cnt;
    u32    tok_pos;
    char   str_pool[OCC_MAX_STR_POOL];
    u32    str_pos;

    /* Symbols */
    OccFunc   funcs[OCC_MAX_FUNCS];
    u32       func_cnt;
    OccGlobal globals[OCC_MAX_GLOBALS];
    u32       global_cnt;
    OccLocal  locals[OCC_MAX_LOCALS];
    u32       local_cnt;
    i32       cur_scope;
    i32       stack_bytes;
    i32       max_stack_bytes;
    u32       cur_func_idx;
    u32       ret_patches[OCC_MAX_LOOP_JMP];
    u32       ret_patch_cnt;
    OccLoop   loops[OCC_MAX_LOOPS];
    u32       loop_depth;

    /* Machine code & data */
    u8           text[OCC_MAX_TEXT];
    u32          text_len;
    u8           data[OCC_MAX_DATA];
    u32          data_len;
    u32          bss_len;
    OccCallPatch patches[OCC_MAX_PATCHES];
    u32          patch_cnt;

    /* Tracked runtime offsets */
    u32 off_start;
    u32 off_write_stdout;
    u32 off_syscall3;
    u32 off_exit;
    u32 off_time_ns;
    u32 off_sleep_ms;
    u32 off_printf;
    u32 off_vprintf;
    bool has_main;
    bool need_prelude;
} OccState;

static OccState g_occ;

/* ==================== Diagnostics ==================== */

static void occ_fail(const char *msg, u32 line) {
    if (g_occ.failed) return;
    g_occ.failed = true;
    g_occ.err[0] = 0;
    if (line > 0) {
        psh_cat_lim(g_occ.err, "line ", sizeof(g_occ.err));
        char nb[16]; psh_fmt_u64(nb, sizeof(nb), line);
        psh_cat_lim(g_occ.err, nb, sizeof(g_occ.err));
        psh_cat_lim(g_occ.err, ": ", sizeof(g_occ.err));
    }
    psh_cat_lim(g_occ.err, msg ? msg : "compile error", sizeof(g_occ.err));
}

static OccTok *tok_cur(void) {
    if (g_occ.tok_pos < g_occ.tok_cnt) return &g_occ.toks[g_occ.tok_pos];
    return &g_occ.toks[g_occ.tok_cnt > 0 ? g_occ.tok_cnt - 1 : 0];
}

static OccTok *tok_peek(u32 ahead) {
    u32 idx = g_occ.tok_pos + ahead;
    if (idx < g_occ.tok_cnt) return &g_occ.toks[idx];
    return &g_occ.toks[g_occ.tok_cnt > 0 ? g_occ.tok_cnt - 1 : 0];
}

static const char *tok_str(const OccTok *t) {
    if (!t || t->str_off >= OCC_MAX_STR_POOL) return "";
    return g_occ.str_pool + t->str_off;
}

static bool tok_match(u8 kind) {
    if (tok_cur()->kind == kind) { g_occ.tok_pos++; return true; }
    return false;
}

static bool tok_expect(u8 kind, const char *msg) {
    if (tok_cur()->kind == kind) { g_occ.tok_pos++; return true; }
    occ_fail(msg, tok_cur()->line);
    return false;
}

static u32 str_intern(const char *s, usize len) {
    if (g_occ.str_pos + len + 1 >= OCC_MAX_STR_POOL) {
        occ_fail("string pool overflow", 0);
        return 0;
    }
    u32 off = g_occ.str_pos;
    if (len > 0) psh_memcpy(g_occ.str_pool + off, s, len);
    g_occ.str_pool[off + len] = 0;
    g_occ.str_pos += (u32)(len + 1);
    return off;
}

/* ==================== Type Helpers ==================== */

static i32 ty_elem_size(OccType t) {
    if (t.ptr > 0) return 8;
    switch (t.base) {
    case TY_CHAR:  return 1;
    case TY_BOOL:  return 1;
    case TY_SHORT: return 2;
    case TY_INT:   return 4;
    case TY_LONG:  return 8;
    default:       return 0;
    }
}

static i32 ty_size(OccType t) {
    i32 es = ty_elem_size(t);
    if (t.is_array && t.arr_len > 0) {
        u64 prod = (u64)(es > 0 ? es : 1) * (u64)t.arr_len;
        if (prod > 4096ULL) prod = 4096ULL;
        return (i32)prod;
    }
    return es;
}

static OccType ty_decay(OccType t) {
    if (t.is_array) { t.is_array = false; t.arr_len = 0; t.ptr++; }
    return t;
}

static OccType ty_deref(OccType t) {
    if (t.is_array) { t.is_array = false; t.arr_len = 0; return t; }
    if (t.ptr > 0) t.ptr--;
    return t;
}

static OccType ty_long(void) {
    OccType t; psh_memset(&t, 0, sizeof(t)); t.base = TY_LONG; return t;
}

static OccType ty_int(void) {
    OccType t; psh_memset(&t, 0, sizeof(t)); t.base = TY_INT; return t;
}

static OccType ty_char_ptr(void) {
    OccType t; psh_memset(&t, 0, sizeof(t)); t.base = TY_CHAR; t.ptr = 1; return t;
}

/* ==================== x86_64 Code & Data Emission ==================== */

static void emit_u8(u8 b) {
    if (g_occ.text_len >= OCC_MAX_TEXT) { occ_fail(".text overflow", 0); return; }
    g_occ.text[g_occ.text_len++] = b;
}

static void emit_u32(u32 v) {
    emit_u8((u8)(v & 0xFFU));
    emit_u8((u8)((v >> 8) & 0xFFU));
    emit_u8((u8)((v >> 16) & 0xFFU));
    emit_u8((u8)((v >> 24) & 0xFFU));
}

static void emit_i32(i32 v) { emit_u32((u32)v); }

static void emit_u64(u64 v) {
    emit_u32((u32)(v & 0xFFFFFFFFULL));
    emit_u32((u32)(v >> 32));
}

static void patch_rel32(u32 patch_off, u32 target_off) {
    if (patch_off + 4 > g_occ.text_len) return;
    i32 rel = (i32)((i64)target_off - (i64)(patch_off + 4));
    u32 u = (u32)rel;
    g_occ.text[patch_off + 0] = (u8)(u & 0xFFU);
    g_occ.text[patch_off + 1] = (u8)((u >> 8) & 0xFFU);
    g_occ.text[patch_off + 2] = (u8)((u >> 16) & 0xFFU);
    g_occ.text[patch_off + 3] = (u8)((u >> 24) & 0xFFU);
}

static void patch_imm32(u32 patch_off, u32 val) {
    if (patch_off + 4 > g_occ.text_len) return;
    g_occ.text[patch_off + 0] = (u8)(val & 0xFFU);
    g_occ.text[patch_off + 1] = (u8)((val >> 8) & 0xFFU);
    g_occ.text[patch_off + 2] = (u8)((val >> 16) & 0xFFU);
    g_occ.text[patch_off + 3] = (u8)((val >> 24) & 0xFFU);
}

static u32 emit_jmp(void) { emit_u8(0xE9); u32 o = g_occ.text_len; emit_u32(0); return o; }
static u32 emit_je(void)  { emit_u8(0x0F); emit_u8(0x84); u32 o = g_occ.text_len; emit_u32(0); return o; }
static u32 emit_jne(void) { emit_u8(0x0F); emit_u8(0x85); u32 o = g_occ.text_len; emit_u32(0); return o; }

static void emit_mov_rax_imm(u64 v) { emit_u8(0x48); emit_u8(0xB8); emit_u64(v); }
static void emit_lea_rbp(i32 disp)  { emit_u8(0x48); emit_u8(0x8D); emit_u8(0x85); emit_i32(disp); }
static void emit_push_rax(void)     { emit_u8(0x50); }
static void emit_pop_rax(void)      { emit_u8(0x58); }
static void emit_pop_rcx(void)      { emit_u8(0x59); }

static void emit_load(OccType t) {
    if (t.is_array) return; /* address already in rax */
    if (t.ptr > 0 || t.base == TY_LONG) {
        emit_u8(0x48); emit_u8(0x8B); emit_u8(0x00); /* mov rax, [rax] */
    } else if (t.base == TY_INT) {
        if (t.is_unsigned) { emit_u8(0x8B); emit_u8(0x00); }
        else { emit_u8(0x48); emit_u8(0x63); emit_u8(0x00); } /* movsxd rax, [rax] */
    } else if (t.base == TY_SHORT) {
        emit_u8(0x48); emit_u8(0x0F); emit_u8(t.is_unsigned ? 0xB7 : 0xBF); emit_u8(0x00);
    } else {
        emit_u8(0x48); emit_u8(0x0F); emit_u8(t.is_unsigned ? 0xB6 : 0xBE); emit_u8(0x00);
    }
}

/* Store rcx into [rax] */
static void emit_store(OccType t) {
    if (t.ptr > 0 || t.base == TY_LONG) {
        emit_u8(0x48); emit_u8(0x89); emit_u8(0x08);
    } else if (t.base == TY_INT) {
        emit_u8(0x89); emit_u8(0x08);
    } else if (t.base == TY_SHORT) {
        emit_u8(0x66); emit_u8(0x89); emit_u8(0x08);
    } else {
        emit_u8(0x88); emit_u8(0x08);
    }
}

static u64 data_add_bytes(const void *bytes, usize len, u32 align) {
    while (align > 1 && (g_occ.data_len % align) != 0) {
        if (g_occ.data_len >= OCC_MAX_DATA) { occ_fail(".data overflow", 0); return OCC_DATA_VA; }
        g_occ.data[g_occ.data_len++] = 0;
    }
    if (g_occ.data_len + len > OCC_MAX_DATA) { occ_fail(".data overflow", 0); return OCC_DATA_VA; }
    u64 va = OCC_DATA_VA + g_occ.data_len;
    if (len > 0 && bytes) psh_memcpy(g_occ.data + g_occ.data_len, bytes, len);
    g_occ.data_len += (u32)len;
    return va;
}

static u64 data_add_str(const char *s, usize len) {
    u64 va = data_add_bytes(s, len, 1);
    u8 z = 0;
    (void)data_add_bytes(&z, 1, 1);
    return va;
}

/* ==================== Symbol Lookup ==================== */

static i32 find_func(const char *name) {
    for (u32 i = 0; i < g_occ.func_cnt; i++) {
        if (psh_strcmp(g_occ.funcs[i].name, name) == 0) return (i32)i;
    }
    return -1;
}

static u32 add_or_get_func(const char *name) {
    i32 idx = find_func(name);
    if (idx >= 0) return (u32)idx;
    if (g_occ.func_cnt >= OCC_MAX_FUNCS) { occ_fail("too many functions", 0); return 0; }
    u32 id = g_occ.func_cnt++;
    psh_memset(&g_occ.funcs[id], 0, sizeof(OccFunc));
    psh_copy_lim(g_occ.funcs[id].name, name, OCC_NAME_MAX);
    g_occ.funcs[id].ret_ty = ty_long();
    return id;
}

static i32 find_local(const char *name) {
    for (i32 i = (i32)g_occ.local_cnt - 1; i >= 0; i--) {
        if (psh_strcmp(g_occ.locals[i].name, name) == 0) return i;
    }
    return -1;
}

static i32 find_global(const char *name) {
    for (u32 i = 0; i < g_occ.global_cnt; i++) {
        if (psh_strcmp(g_occ.globals[i].name, name) == 0) return (i32)i;
    }
    return -1;
}

static i32 find_macro(const char *name) {
    for (u32 i = 0; i < g_occ.macro_cnt; i++) {
        if (psh_strcmp(g_occ.macros[i].name, name) == 0) return (i32)i;
    }
    return -1;
}

static i32 find_typedef(const char *name) {
    for (u32 i = 0; i < g_occ.typedef_cnt; i++) {
        if (psh_strcmp(g_occ.typedefs[i].name, name) == 0) return (i32)i;
    }
    return -1;
}

static void emit_call_func(const char *name) {
    u32 id = add_or_get_func(name);
    emit_u8(0xE8);
    if (g_occ.patch_cnt < OCC_MAX_PATCHES) {
        g_occ.patches[g_occ.patch_cnt].at_off = g_occ.text_len;
        g_occ.patches[g_occ.patch_cnt].target_func = id;
        g_occ.patch_cnt++;
    } else {
        occ_fail("call patch overflow", 0);
    }
    emit_u32(0);
}

/* ==================== Preprocessor & Lexer ==================== */

static void pp_put(char c) {
    if (g_occ.pp_len + 1 < PSH_IO_CAP) {
        g_occ.pp_buf[g_occ.pp_len++] = c;
        g_occ.pp_buf[g_occ.pp_len] = 0;
    }
}

static void preprocess_src(const char *src, usize len, u32 inc_depth) {
    if (inc_depth > 3) { occ_fail("#include nesting too deep", 0); return; }
    usize i = 0;
    bool bol = true;
    while (i < len && !g_occ.failed) {
        /* Strip comments */
        if (src[i] == '/' && i + 1 < len && src[i + 1] == '/') {
            while (i < len && src[i] != '\n') i++;
            continue;
        }
        if (src[i] == '/' && i + 1 < len && src[i + 1] == '*') {
            i += 2;
            while (i + 1 < len && !(src[i] == '*' && src[i + 1] == '/')) {
                if (src[i] == '\n') pp_put('\n');
                i++;
            }
            if (i + 1 < len) i += 2;
            continue;
        }
        if (bol && (src[i] == ' ' || src[i] == '\t')) { pp_put(src[i++]); continue; }
        if (bol && src[i] == '#') {
            i++;
            while (i < len && (src[i] == ' ' || src[i] == '\t')) i++;
            char dir[24]; usize dp = 0;
            while (i < len && psh_isalpha(src[i]) && dp + 1 < sizeof(dir)) dir[dp++] = src[i++];
            dir[dp] = 0;
            while (i < len && (src[i] == ' ' || src[i] == '\t')) i++;
            if (psh_strcmp(dir, "define") == 0) {
                char mn[OCC_NAME_MAX]; usize mp = 0;
                while (i < len && psh_is_name_char(src[i]) && mp + 1 < sizeof(mn)) mn[mp++] = src[i++];
                mn[mp] = 0;
                while (i < len && (src[i] == ' ' || src[i] == '\t')) i++;
                char mv[64]; usize vp = 0;
                while (i < len && src[i] != '\n' && src[i] != '\r') {
                    if (src[i] == '/' && i + 1 < len && src[i + 1] == '/') break;
                    if (vp + 1 < sizeof(mv)) mv[vp++] = src[i];
                    i++;
                }
                while (vp > 0 && psh_isspace(mv[vp - 1])) vp--;
                mv[vp] = 0;
                if (mn[0]) {
                    i32 mi = find_macro(mn);
                    if (mi >= 0) {
                        psh_copy_lim(g_occ.macros[mi].val, mv, 64);
                    } else if (g_occ.macro_cnt < OCC_MAX_MACROS) {
                        psh_copy_lim(g_occ.macros[g_occ.macro_cnt].name, mn, OCC_NAME_MAX);
                        psh_copy_lim(g_occ.macros[g_occ.macro_cnt].val, mv, 64);
                        g_occ.macro_cnt++;
                    }
                }
            } else if (psh_strcmp(dir, "include") == 0) {
                if (i < len && src[i] == '"' && inc_depth < 3) {
                    i++;
                    char fn[PSH_MAX_PATH]; usize fp = 0;
                    while (i < len && src[i] != '"' && src[i] != '\n' && fp + 1 < sizeof(fn)) fn[fp++] = src[i++];
                    fn[fp] = 0;
                    if (g_occ.sh && fn[0]) {
                        char abs_p[PSH_MAX_PATH];
                        psh_resolve_path(g_occ.sh, fn, abs_p, sizeof(abs_p));
                        i64 got = psh_vfs_read(g_occ.sh, abs_p, g_occ.inc_buf[inc_depth], sizeof(g_occ.inc_buf[0]));
                        if (got > 0) preprocess_src(g_occ.inc_buf[inc_depth], (usize)got, inc_depth + 1);
                    }
                }
                /* System headers <stdio.h>, <stdlib.h>, etc. are built into prelude */
            }
            while (i < len && src[i] != '\n') i++;
            continue;
        }
        /* Preserve strings & char literals verbatim */
        if (src[i] == '"' || src[i] == '\'') {
            char q = src[i];
            pp_put(src[i++]);
            while (i < len && src[i] != q) {
                if (src[i] == '\\' && i + 1 < len) { pp_put(src[i++]); }
                if (i < len) pp_put(src[i++]);
            }
            if (i < len) pp_put(src[i++]);
            bol = false;
            continue;
        }
        /* Object-like macro expansion */
        if (psh_is_name_start(src[i])) {
            usize s = i;
            while (i < len && psh_is_name_char(src[i])) i++;
            char id[OCC_NAME_MAX];
            usize l = i - s;
            if (l < sizeof(id)) {
                psh_memcpy(id, src + s, l); id[l] = 0;
                i32 mi = find_macro(id);
                if (mi >= 0) {
                    const char *v = g_occ.macros[mi].val;
                    while (*v) pp_put(*v++);
                    bol = false;
                    continue;
                }
            }
            for (usize k = s; k < i; k++) pp_put(src[k]);
            bol = false;
            continue;
        }
        char c = src[i++];
        pp_put(c);
        bol = (c == '\n');
    }
}

static u8 kw_kind(const char *s) {
    if (psh_strcmp(s, "void") == 0)     return TK_VOID;
    if (psh_strcmp(s, "char") == 0)     return TK_CHAR;
    if (psh_strcmp(s, "short") == 0)    return TK_SHORT;
    if (psh_strcmp(s, "int") == 0)      return TK_INT_KW;
    if (psh_strcmp(s, "long") == 0)     return TK_LONG;
    if (psh_strcmp(s, "unsigned") == 0) return TK_UNSIGNED;
    if (psh_strcmp(s, "signed") == 0)   return TK_SIGNED;
    if (psh_strcmp(s, "bool") == 0 || psh_strcmp(s, "_Bool") == 0) return TK_BOOL;
    if (psh_strcmp(s, "const") == 0)    return TK_CONST;
    if (psh_strcmp(s, "static") == 0)   return TK_STATIC;
    if (psh_strcmp(s, "extern") == 0)   return TK_EXTERN;
    if (psh_strcmp(s, "typedef") == 0)  return TK_TYPEDEF;
    if (psh_strcmp(s, "enum") == 0)     return TK_ENUM;
    if (psh_strcmp(s, "if") == 0)       return TK_IF;
    if (psh_strcmp(s, "else") == 0)     return TK_ELSE;
    if (psh_strcmp(s, "while") == 0)    return TK_WHILE;
    if (psh_strcmp(s, "do") == 0)       return TK_DO;
    if (psh_strcmp(s, "for") == 0)      return TK_FOR;
    if (psh_strcmp(s, "return") == 0)   return TK_RETURN;
    if (psh_strcmp(s, "break") == 0)    return TK_BREAK;
    if (psh_strcmp(s, "continue") == 0) return TK_CONTINUE;
    if (psh_strcmp(s, "sizeof") == 0)   return TK_SIZEOF;
    if (psh_strcmp(s, "true") == 0)     return TK_TRUE;
    if (psh_strcmp(s, "false") == 0)    return TK_FALSE;
    if (psh_strcmp(s, "NULL") == 0)     return TK_NULL;
    if (psh_strcmp(s, "int64_t") == 0)  return TK_LONG;
    if (psh_strcmp(s, "int32_t") == 0)  return TK_INT_KW;
    if (psh_strcmp(s, "int16_t") == 0)  return TK_SHORT;
    if (psh_strcmp(s, "int8_t") == 0)   return TK_CHAR;
    return TK_IDENT;
}

static void add_tok(u8 kind, i64 ival, u32 off, u32 len, u32 line) {
    if (g_occ.tok_cnt >= OCC_MAX_TOKENS) { occ_fail("token limit exceeded", line); return; }
    OccTok *t = &g_occ.toks[g_occ.tok_cnt++];
    t->kind = kind;
    t->ival = ival;
    t->str_off = off;
    t->str_len = len;
    t->line = line;
}

static char read_esc(const char *s, usize len, usize *pi) {
    if (*pi >= len) return 0;
    char c = s[(*pi)++];
    if (c == 'n') return '\n';
    if (c == 'r') return '\r';
    if (c == 't') return '\t';
    if (c == '0') return 0;
    if (c == '\\') return '\\';
    if (c == '\'') return '\'';
    if (c == '"') return '"';
    if (c == 'x' && *pi < len && psh_isxdigit(s[*pi])) {
        u32 v = 0;
        for (int k = 0; k < 2 && *pi < len && psh_isxdigit(s[*pi]); k++) {
            char h = s[(*pi)++];
            u32 d = psh_isdigit(h) ? (u32)(h - '0') : (u32)(psh_tolower(h) - 'a' + 10);
            v = (v << 4) | d;
        }
        return (char)v;
    }
    return c;
}

static void tokenize(const char *s, usize len) {
    usize i = 0;
    u32 line = 1;
    while (i < len && !g_occ.failed) {
        char c = s[i];
        if (c == '\n') { line++; i++; continue; }
        if (psh_isspace(c)) { i++; continue; }

        if (psh_isdigit(c)) {
            u64 v = 0;
            u32 base = 10;
            if (c == '0' && i + 1 < len && (s[i + 1] == 'x' || s[i + 1] == 'X')) { base = 16; i += 2; }
            else if (c == '0' && i + 1 < len && psh_isdigit(s[i + 1])) { base = 8; i++; }
            while (i < len) {
                u32 d = 99;
                if (s[i] >= '0' && s[i] <= '9') d = (u32)(s[i] - '0');
                else if (s[i] >= 'a' && s[i] <= 'f') d = (u32)(s[i] - 'a' + 10);
                else if (s[i] >= 'A' && s[i] <= 'F') d = (u32)(s[i] - 'A' + 10);
                if (d >= base) break;
                v = v * base + d;
                i++;
            }
            while (i < len && (s[i] == 'u' || s[i] == 'U' || s[i] == 'l' || s[i] == 'L')) i++;
            add_tok(TK_INT, (i64)v, 0, 0, line);
            continue;
        }
        if (c == '\'') {
            i++;
            char ch = 0;
            if (i < len) {
                if (s[i] == '\\') { i++; ch = read_esc(s, len, &i); }
                else ch = s[i++];
            }
            if (i < len && s[i] == '\'') i++;
            add_tok(TK_INT, (i64)(u8)ch, 0, 0, line);
            continue;
        }
        if (c == '"') {
            i++;
            char tmp[256]; usize tp = 0;
            while (i < len && s[i] != '"') {
                char ch;
                if (s[i] == '\\') { i++; ch = read_esc(s, len, &i); }
                else { if (s[i] == '\n') line++; ch = s[i++]; }
                if (tp + 1 < sizeof(tmp)) tmp[tp++] = ch;
            }
            if (i < len && s[i] == '"') i++;
            u32 off = str_intern(tmp, tp);
            add_tok(TK_STR, 0, off, (u32)tp, line);
            continue;
        }
        if (psh_is_name_start(c)) {
            usize st = i;
            while (i < len && psh_is_name_char(s[i])) i++;
            char id[OCC_NAME_MAX];
            usize l = i - st;
            if (l >= sizeof(id)) l = sizeof(id) - 1;
            psh_memcpy(id, s + st, l); id[l] = 0;
            u8 k = kw_kind(id);
            if (k == TK_IDENT) {
                u32 off = str_intern(id, l);
                add_tok(TK_IDENT, 0, off, (u32)l, line);
            } else {
                add_tok(k, 0, 0, 0, line);
            }
            continue;
        }

        /* 3-char operators */
        if (i + 2 < len) {
            if (s[i] == '<' && s[i + 1] == '<' && s[i + 2] == '=') { add_tok(TK_SHLEQ, 0, 0, 0, line); i += 3; continue; }
            if (s[i] == '>' && s[i + 1] == '>' && s[i + 2] == '=') { add_tok(TK_SHREQ, 0, 0, 0, line); i += 3; continue; }
            if (s[i] == '.' && s[i + 1] == '.' && s[i + 2] == '.') { add_tok(TK_ELLIPSIS, 0, 0, 0, line); i += 3; continue; }
        }
        /* 2-char operators */
        if (i + 1 < len) {
            char d = s[i + 1];
            u8 k = 0;
            if (c == '=' && d == '=') k = TK_EQEQ;
            else if (c == '!' && d == '=') k = TK_NEQ;
            else if (c == '<' && d == '=') k = TK_LE;
            else if (c == '>' && d == '=') k = TK_GE;
            else if (c == '<' && d == '<') k = TK_SHL;
            else if (c == '>' && d == '>') k = TK_SHR;
            else if (c == '&' && d == '&') k = TK_ANDAND;
            else if (c == '|' && d == '|') k = TK_OROR;
            else if (c == '+' && d == '+') k = TK_PLUSPLUS;
            else if (c == '-' && d == '-') k = TK_MINUSMINUS;
            else if (c == '+' && d == '=') k = TK_PLUSEQ;
            else if (c == '-' && d == '=') k = TK_MINUSEQ;
            else if (c == '*' && d == '=') k = TK_STAREQ;
            else if (c == '/' && d == '=') k = TK_SLASHEQ;
            else if (c == '%' && d == '=') k = TK_MODEQ;
            else if (c == '&' && d == '=') k = TK_ANDEQ;
            else if (c == '|' && d == '=') k = TK_OREQ;
            else if (c == '^' && d == '=') k = TK_XOREQ;
            else if (c == '-' && d == '>') k = TK_ARROW;
            if (k) { add_tok(k, 0, 0, 0, line); i += 2; continue; }
        }
        i++;
        switch (c) {
        case '(': add_tok(TK_LPAREN, 0, 0, 0, line); break;
        case ')': add_tok(TK_RPAREN, 0, 0, 0, line); break;
        case '{': add_tok(TK_LBRACE, 0, 0, 0, line); break;
        case '}': add_tok(TK_RBRACE, 0, 0, 0, line); break;
        case '[': add_tok(TK_LBRACK, 0, 0, 0, line); break;
        case ']': add_tok(TK_RBRACK, 0, 0, 0, line); break;
        case ';': add_tok(TK_SEMI, 0, 0, 0, line); break;
        case ',': add_tok(TK_COMMA, 0, 0, 0, line); break;
        case ':': add_tok(TK_COLON, 0, 0, 0, line); break;
        case '?': add_tok(TK_QMARK, 0, 0, 0, line); break;
        case '~': add_tok(TK_TILDE, 0, 0, 0, line); break;
        case '!': add_tok(TK_BANG, 0, 0, 0, line); break;
        case '+': add_tok(TK_PLUS, 0, 0, 0, line); break;
        case '-': add_tok(TK_MINUS, 0, 0, 0, line); break;
        case '*': add_tok(TK_STAR, 0, 0, 0, line); break;
        case '/': add_tok(TK_SLASH, 0, 0, 0, line); break;
        case '%': add_tok(TK_PERCENT, 0, 0, 0, line); break;
        case '&': add_tok(TK_AMP, 0, 0, 0, line); break;
        case '|': add_tok(TK_PIPE, 0, 0, 0, line); break;
        case '^': add_tok(TK_CARET, 0, 0, 0, line); break;
        case '<': add_tok(TK_LT, 0, 0, 0, line); break;
        case '>': add_tok(TK_GT, 0, 0, 0, line); break;
        case '=': add_tok(TK_EQ, 0, 0, 0, line); break;
        case '.': add_tok(TK_DOT, 0, 0, 0, line); break;
        default: occ_fail("unexpected character", line); return;
        }
    }
    add_tok(TK_EOF, 0, 0, 0, line);
}

/* ==================== Type Parsing ==================== */

static bool is_type_start(u8 k) {
    if (k == TK_VOID || k == TK_CHAR || k == TK_SHORT || k == TK_INT_KW ||
        k == TK_LONG || k == TK_UNSIGNED || k == TK_SIGNED || k == TK_BOOL ||
        k == TK_CONST || k == TK_STATIC || k == TK_EXTERN) return true;
    if (k == TK_IDENT && find_typedef(tok_str(tok_cur())) >= 0) return true;
    return false;
}

static OccType parse_base_type(void) {
    OccType t; psh_memset(&t, 0, sizeof(t));
    t.base = TY_INT;
    bool got_base = false;
    for (;;) {
        u8 k = tok_cur()->kind;
        if (k == TK_CONST || k == TK_STATIC || k == TK_EXTERN || k == TK_SIGNED) { g_occ.tok_pos++; continue; }
        if (k == TK_UNSIGNED) { t.is_unsigned = true; g_occ.tok_pos++; continue; }
        if (k == TK_VOID)   { t.base = TY_VOID; got_base = true; g_occ.tok_pos++; continue; }
        if (k == TK_CHAR)   { t.base = TY_CHAR; got_base = true; g_occ.tok_pos++; continue; }
        if (k == TK_SHORT)  { t.base = TY_SHORT; got_base = true; g_occ.tok_pos++; continue; }
        if (k == TK_INT_KW) { if (!got_base) t.base = TY_INT; got_base = true; g_occ.tok_pos++; continue; }
        if (k == TK_LONG)   { t.base = TY_LONG; got_base = true; g_occ.tok_pos++; continue; }
        if (k == TK_BOOL)   { t.base = TY_BOOL; got_base = true; g_occ.tok_pos++; continue; }
        if (!got_base && k == TK_IDENT) {
            i32 td = find_typedef(tok_str(tok_cur()));
            if (td >= 0) {
                t = g_occ.typedefs[td].ty;
                got_base = true;
                g_occ.tok_pos++;
                continue;
            }
        }
        break;
    }
    return t;
}

static OccType parse_type(void) {
    OccType t = parse_base_type();
    while (tok_match(TK_STAR)) t.ptr++;
    return t;
}

/* ==================== Expression Parser & Codegen ==================== */

static OccType parse_expr(void);
static OccType parse_assign(void);
static OccType parse_unary(void);
static void parse_stmt(void);

static bool parse_lvalue(OccType *out_ty) {
    if (g_occ.depth > OCC_MAX_DEPTH) { occ_fail("nesting too deep", tok_cur()->line); return false; }
    if (tok_cur()->kind == TK_IDENT) {
        const char *name = tok_str(tok_cur());
        i32 li = find_local(name);
        if (li >= 0) {
            g_occ.tok_pos++;
            OccLocal *lv = &g_occ.locals[li];
            emit_lea_rbp(lv->rbp_off);
            if (tok_match(TK_LBRACK)) {
                OccType elem = ty_deref(lv->ty);
                if (!lv->ty.is_array) emit_load(lv->ty);
                emit_push_rax();
                (void)parse_expr();
                tok_expect(TK_RBRACK, "expected ']'");
                i32 es = ty_elem_size(elem);
                if (es > 1) { emit_u8(0x48); emit_u8(0x69); emit_u8(0xC0); emit_i32(es); }
                emit_pop_rcx();
                emit_u8(0x48); emit_u8(0x01); emit_u8(0xC8);
                *out_ty = elem;
                return !elem.is_array;
            }
            *out_ty = lv->ty;
            return !lv->ty.is_array;
        }
        i32 gi = find_global(name);
        if (gi >= 0) {
            g_occ.tok_pos++;
            OccGlobal *gv = &g_occ.globals[gi];
            emit_mov_rax_imm(gv->va);
            if (tok_match(TK_LBRACK)) {
                OccType elem = ty_deref(gv->ty);
                if (!gv->ty.is_array) emit_load(gv->ty);
                emit_push_rax();
                (void)parse_expr();
                tok_expect(TK_RBRACK, "expected ']'");
                i32 es = ty_elem_size(elem);
                if (es > 1) { emit_u8(0x48); emit_u8(0x69); emit_u8(0xC0); emit_i32(es); }
                emit_pop_rcx();
                emit_u8(0x48); emit_u8(0x01); emit_u8(0xC8);
                *out_ty = elem;
                return !elem.is_array;
            }
            *out_ty = gv->ty;
            return !gv->ty.is_array;
        }
    }
    if (tok_match(TK_STAR)) {
        OccType pt = parse_unary();
        *out_ty = ty_deref(pt);
        return true;
    }
    if (tok_match(TK_LPAREN)) {
        bool ok = parse_lvalue(out_ty);
        tok_expect(TK_RPAREN, "expected ')'");
        return ok;
    }
    return false;
}

static OccType parse_primary(void) {
    OccTok *t = tok_cur();
    if (t->kind == TK_INT) {
        g_occ.tok_pos++;
        emit_mov_rax_imm((u64)t->ival);
        return ty_long();
    }
    if (t->kind == TK_TRUE)  { g_occ.tok_pos++; emit_mov_rax_imm(1); return ty_int(); }
    if (t->kind == TK_FALSE || t->kind == TK_NULL) { g_occ.tok_pos++; emit_mov_rax_imm(0); return ty_long(); }
    if (t->kind == TK_STR) {
        g_occ.tok_pos++;
        u64 va = data_add_str(tok_str(t), t->str_len);
        emit_mov_rax_imm(va);
        return ty_char_ptr();
    }
    if (t->kind == TK_LPAREN) {
        g_occ.tok_pos++;
        OccType rt = parse_expr();
        tok_expect(TK_RPAREN, "expected ')'");
        return rt;
    }
    if (t->kind == TK_IDENT) {
        const char *name = tok_str(t);
        /* Function call */
        if (tok_peek(1)->kind == TK_LPAREN) {
            char fname[OCC_NAME_MAX];
            psh_copy_lim(fname, name, sizeof(fname));
            g_occ.tok_pos += 2;
            u32 nargs = 0;
            if (tok_cur()->kind != TK_RPAREN) {
                for (;;) {
                    (void)parse_assign();
                    emit_push_rax();
                    nargs++;
                    if (!tok_match(TK_COMMA)) break;
                    if (nargs >= 6) { occ_fail("too many call args (max 6)", tok_cur()->line); break; }
                }
            }
            tok_expect(TK_RPAREN, "expected ')' after args");
            /* Pop args in reverse order into System V AMD64 registers */
            for (i32 i = (i32)nargs - 1; i >= 0; i--) {
                switch (i) {
                case 0: emit_u8(0x5F); break;                 /* pop rdi */
                case 1: emit_u8(0x5E); break;                 /* pop rsi */
                case 2: emit_u8(0x5A); break;                 /* pop rdx */
                case 3: emit_u8(0x59); break;                 /* pop rcx */
                case 4: emit_u8(0x41); emit_u8(0x58); break;  /* pop r8 */
                case 5: emit_u8(0x41); emit_u8(0x59); break;  /* pop r9 */
                }
            }
            emit_call_func(fname);
            i32 fid = find_func(fname);
            return (fid >= 0) ? g_occ.funcs[fid].ret_ty : ty_long();
        }
        /* Local / global variable */
        i32 li = find_local(name);
        if (li >= 0) {
            g_occ.tok_pos++;
            OccLocal *lv = &g_occ.locals[li];
            emit_lea_rbp(lv->rbp_off);
            if (!lv->ty.is_array) emit_load(lv->ty);
            return ty_decay(lv->ty);
        }
        i32 gi = find_global(name);
        if (gi >= 0) {
            g_occ.tok_pos++;
            OccGlobal *gv = &g_occ.globals[gi];
            emit_mov_rax_imm(gv->va);
            if (!gv->ty.is_array) emit_load(gv->ty);
            return ty_decay(gv->ty);
        }
        occ_fail("undefined identifier", t->line);
        g_occ.tok_pos++;
        return ty_long();
    }
    occ_fail("expected expression", t->line);
    g_occ.tok_pos++;
    return ty_long();
}

static OccType parse_postfix(void) {
    u32 save = g_occ.tok_pos;
    if (tok_cur()->kind == TK_IDENT &&
        (tok_peek(1)->kind == TK_PLUSPLUS || tok_peek(1)->kind == TK_MINUSMINUS)) {
        OccType lt;
        if (parse_lvalue(&lt)) {
            bool inc = tok_match(TK_PLUSPLUS);
            if (!inc) tok_match(TK_MINUSMINUS);
            i32 step = lt.ptr > 0 ? ty_elem_size(ty_deref(lt)) : 1;
            if (step < 1) step = 1;
            emit_push_rax(); /* addr */
            emit_load(lt);   /* old val in rax */
            emit_push_rax(); /* save old */
            if (inc) { emit_u8(0x48); emit_u8(0x05); emit_i32(step); }
            else     { emit_u8(0x48); emit_u8(0x2D); emit_i32(step); }
            emit_u8(0x48); emit_u8(0x89); emit_u8(0xC1); /* mov rcx, rax (new) */
            emit_pop_rax();  /* old val */
            emit_u8(0x5A);   /* pop rdx (addr) */
            emit_push_rax(); /* save old */
            emit_u8(0x48); emit_u8(0x89); emit_u8(0xD0); /* mov rax, rdx */
            emit_store(lt);
            emit_pop_rax();  /* return old */
            return lt;
        }
        g_occ.tok_pos = save;
    }

    OccType t = parse_primary();
    while (tok_match(TK_LBRACK)) {
        OccType elem = ty_deref(t);
        emit_push_rax();
        (void)parse_expr();
        tok_expect(TK_RBRACK, "expected ']'");
        i32 es = ty_elem_size(elem);
        if (es > 1) { emit_u8(0x48); emit_u8(0x69); emit_u8(0xC0); emit_i32(es); }
        emit_pop_rcx();
        emit_u8(0x48); emit_u8(0x01); emit_u8(0xC8);
        if (!elem.is_array) emit_load(elem);
        t = ty_decay(elem);
    }
    return t;
}

static OccType parse_unary(void) {
    if (g_occ.depth > OCC_MAX_DEPTH) { occ_fail("expression too deep", tok_cur()->line); return ty_long(); }
    g_occ.depth++;
    OccType r = ty_long();
    if (tok_match(TK_PLUS)) {
        r = parse_unary();
    } else if (tok_match(TK_MINUS)) {
        r = parse_unary();
        emit_u8(0x48); emit_u8(0xF7); emit_u8(0xD8); /* neg rax */
    } else if (tok_match(TK_TILDE)) {
        r = parse_unary();
        emit_u8(0x48); emit_u8(0xF7); emit_u8(0xD0); /* not rax */
    } else if (tok_match(TK_BANG)) {
        (void)parse_unary();
        emit_u8(0x48); emit_u8(0x85); emit_u8(0xC0); /* test rax, rax */
        emit_u8(0x0F); emit_u8(0x94); emit_u8(0xC0); /* sete al */
        emit_u8(0x48); emit_u8(0x0F); emit_u8(0xB6); emit_u8(0xC0);
        r = ty_int();
    } else if (tok_match(TK_AMP)) {
        OccType lt = ty_int();
        if (!parse_lvalue(&lt)) {
            if (!g_occ.failed) occ_fail("cannot take address of rvalue", tok_cur()->line);
        }
        lt.ptr++;
        lt.is_array = false;
        r = lt;
    } else if (tok_match(TK_STAR)) {
        OccType pt = parse_unary();
        OccType dt = ty_deref(pt);
        if (!dt.is_array) emit_load(dt);
        r = dt;
    } else if (tok_match(TK_SIZEOF)) {
        i32 sz = 8;
        bool parens = tok_match(TK_LPAREN);
        if (parens && is_type_start(tok_cur()->kind)) {
            OccType st = parse_type();
            sz = ty_size(st);
        } else if (tok_cur()->kind == TK_IDENT &&
                   ((parens && tok_peek(1)->kind == TK_RPAREN) || (!parens))) {
            const char *sname = tok_str(tok_cur());
            i32 li = find_local(sname);
            i32 gi = (li < 0) ? find_global(sname) : -1;
            if (li >= 0) { sz = ty_size(g_occ.locals[li].ty); g_occ.tok_pos++; }
            else if (gi >= 0) { sz = ty_size(g_occ.globals[gi].ty); g_occ.tok_pos++; }
            else {
                u32 sp_text = g_occ.text_len, sp_pat = g_occ.patch_cnt, sp_dat = g_occ.data_len;
                OccType et = parens ? parse_expr() : parse_unary();
                g_occ.text_len = sp_text; g_occ.patch_cnt = sp_pat; g_occ.data_len = sp_dat;
                sz = ty_size(et);
            }
        } else {
            u32 sp_text = g_occ.text_len, sp_pat = g_occ.patch_cnt, sp_dat = g_occ.data_len;
            OccType et = parens ? parse_expr() : parse_unary();
            g_occ.text_len = sp_text; g_occ.patch_cnt = sp_pat; g_occ.data_len = sp_dat;
            sz = ty_size(et);
        }
        if (parens) tok_expect(TK_RPAREN, "expected ')' after sizeof");
        emit_mov_rax_imm((u64)(sz > 0 ? sz : 1));
        r = ty_long();
    } else if (tok_cur()->kind == TK_PLUSPLUS || tok_cur()->kind == TK_MINUSMINUS) {
        bool inc = tok_match(TK_PLUSPLUS);
        if (!inc) tok_match(TK_MINUSMINUS);
        OccType lt;
        if (!parse_lvalue(&lt)) { occ_fail("expected lvalue", tok_cur()->line); }
        else {
            i32 step = lt.ptr > 0 ? ty_elem_size(ty_deref(lt)) : 1;
            if (step < 1) step = 1;
            emit_push_rax();
            emit_load(lt);
            if (inc) { emit_u8(0x48); emit_u8(0x05); emit_i32(step); }
            else     { emit_u8(0x48); emit_u8(0x2D); emit_i32(step); }
            emit_u8(0x48); emit_u8(0x89); emit_u8(0xC1); /* rcx = new */
            emit_pop_rax();  /* addr */
            emit_store(lt);
            emit_u8(0x48); emit_u8(0x89); emit_u8(0xC8); /* rax = new */
            r = lt;
        }
    } else if (tok_cur()->kind == TK_LPAREN && is_type_start(tok_peek(1)->kind)) {
        g_occ.tok_pos++;
        OccType ct = parse_type();
        tok_expect(TK_RPAREN, "expected ')' in cast");
        (void)parse_unary();
        if (ct.ptr == 0) {
            if (ct.base == TY_BOOL) {
                emit_u8(0x48); emit_u8(0x85); emit_u8(0xC0); /* test rax, rax */
                emit_u8(0x0F); emit_u8(0x95); emit_u8(0xC0); /* setne al */
                emit_u8(0x48); emit_u8(0x0F); emit_u8(0xB6); emit_u8(0xC0); /* movzx rax, al */
            } else if (ct.base == TY_CHAR) {
                emit_u8(0x48); emit_u8(0x0F); emit_u8(ct.is_unsigned ? 0xB6 : 0xBE); emit_u8(0xC0);
            } else if (ct.base == TY_SHORT) {
                emit_u8(0x48); emit_u8(0x0F); emit_u8(ct.is_unsigned ? 0xB7 : 0xBF); emit_u8(0xC0);
            } else if (ct.base == TY_INT) {
                if (ct.is_unsigned) { emit_u8(0x89); emit_u8(0xC0); } /* mov eax, eax */
                else { emit_u8(0x48); emit_u8(0x63); emit_u8(0xC0); } /* movsxd rax, eax */
            }
        }
        r = ct;
    } else {
        r = parse_postfix();
    }
    g_occ.depth--;
    return r;
}

static OccType parse_mul(void) {
    OccType l = parse_unary();
    for (;;) {
        u8 k = tok_cur()->kind;
        if (k != TK_STAR && k != TK_SLASH && k != TK_PERCENT) break;
        g_occ.tok_pos++;
        emit_push_rax();
        OccType r = parse_unary();
        emit_u8(0x48); emit_u8(0x89); emit_u8(0xC1); /* mov rcx, rax (rhs) */
        emit_pop_rax(); /* lhs */
        bool uns = l.is_unsigned || r.is_unsigned || l.ptr > 0 || r.ptr > 0;
        if (k == TK_STAR) { emit_u8(0x48); emit_u8(0x0F); emit_u8(0xAF); emit_u8(0xC1); }
        else {
            if (uns) {
                emit_u8(0x48); emit_u8(0x31); emit_u8(0xD2); /* xor rdx, rdx */
                emit_u8(0x48); emit_u8(0xF7); emit_u8(0xF1); /* div rcx */
            } else {
                emit_u8(0x48); emit_u8(0x99); /* cqo */
                emit_u8(0x48); emit_u8(0xF7); emit_u8(0xF9); /* idiv rcx */
            }
            if (k == TK_PERCENT) { emit_u8(0x48); emit_u8(0x89); emit_u8(0xD0); } /* mov rax, rdx */
        }
        if (uns) l.is_unsigned = true;
    }
    return l;
}

static OccType parse_add(void) {
    OccType l = parse_mul();
    for (;;) {
        u8 k = tok_cur()->kind;
        if (k != TK_PLUS && k != TK_MINUS) break;
        g_occ.tok_pos++;
        emit_push_rax();
        OccType r = parse_mul();
        emit_u8(0x48); emit_u8(0x89); emit_u8(0xC1); /* rcx = rhs */
        emit_pop_rax(); /* rax = lhs */
        if (l.ptr > 0 && r.ptr == 0) {
            i32 es = ty_elem_size(ty_deref(l));
            if (es > 1) { emit_u8(0x48); emit_u8(0x69); emit_u8(0xC9); emit_i32(es); }
            if (k == TK_PLUS) { emit_u8(0x48); emit_u8(0x01); emit_u8(0xC8); }
            else { emit_u8(0x48); emit_u8(0x29); emit_u8(0xC8); }
        } else if (k == TK_PLUS && l.ptr == 0 && r.ptr > 0) {
            i32 es = ty_elem_size(ty_deref(r));
            if (es > 1) { emit_u8(0x48); emit_u8(0x69); emit_u8(0xC0); emit_i32(es); }
            emit_u8(0x48); emit_u8(0x01); emit_u8(0xC8);
            l = r;
        } else if (k == TK_MINUS && l.ptr > 0 && r.ptr > 0) {
            emit_u8(0x48); emit_u8(0x29); emit_u8(0xC8); /* sub rax, rcx */
            i32 es = ty_elem_size(ty_deref(l));
            if (es > 1) {
                emit_u8(0x48); emit_u8(0x99); /* cqo */
                emit_u8(0x48); emit_u8(0xC7); emit_u8(0xC1); emit_i32(es); /* mov rcx, es */
                emit_u8(0x48); emit_u8(0xF7); emit_u8(0xF9); /* idiv rcx */
            }
            l = ty_long();
        } else {
            if (k == TK_PLUS) { emit_u8(0x48); emit_u8(0x01); emit_u8(0xC8); }
            else { emit_u8(0x48); emit_u8(0x29); emit_u8(0xC8); }
        }
    }
    return l;
}

static OccType parse_shift(void) {
    OccType l = parse_add();
    for (;;) {
        u8 k = tok_cur()->kind;
        if (k != TK_SHL && k != TK_SHR) break;
        g_occ.tok_pos++;
        emit_push_rax();
        (void)parse_add();
        emit_u8(0x48); emit_u8(0x89); emit_u8(0xC1);
        emit_pop_rax();
        emit_u8(0x48); emit_u8(0xD3); emit_u8(k == TK_SHL ? 0xE0 : (l.is_unsigned ? 0xE8 : 0xF8));
    }
    return l;
}

static OccType parse_rel(void) {
    OccType l = parse_shift();
    for (;;) {
        u8 k = tok_cur()->kind;
        if (k != TK_LT && k != TK_LE && k != TK_GT && k != TK_GE) break;
        g_occ.tok_pos++;
        emit_push_rax();
        OccType r = parse_shift();
        emit_u8(0x48); emit_u8(0x89); emit_u8(0xC1);
        emit_pop_rax();
        emit_u8(0x48); emit_u8(0x39); emit_u8(0xC8);
        bool uns = l.is_unsigned || r.is_unsigned || l.ptr > 0 || r.ptr > 0;
        u8 cc = uns ? ((k == TK_LT) ? 0x92 : (k == TK_LE ? 0x96 : (k == TK_GT ? 0x97 : 0x93)))
                    : ((k == TK_LT) ? 0x9C : (k == TK_LE ? 0x9E : (k == TK_GT ? 0x9F : 0x9D)));
        emit_u8(0x0F); emit_u8(cc); emit_u8(0xC0);
        emit_u8(0x48); emit_u8(0x0F); emit_u8(0xB6); emit_u8(0xC0);
        l = ty_int();
    }
    return l;
}

static OccType parse_eq(void) {
    OccType l = parse_rel();
    for (;;) {
        u8 k = tok_cur()->kind;
        if (k != TK_EQEQ && k != TK_NEQ) break;
        g_occ.tok_pos++;
        emit_push_rax();
        (void)parse_rel();
        emit_u8(0x48); emit_u8(0x89); emit_u8(0xC1);
        emit_pop_rax();
        emit_u8(0x48); emit_u8(0x39); emit_u8(0xC8);
        emit_u8(0x0F); emit_u8(k == TK_EQEQ ? 0x94 : 0x95); emit_u8(0xC0);
        emit_u8(0x48); emit_u8(0x0F); emit_u8(0xB6); emit_u8(0xC0);
        l = ty_int();
    }
    return l;
}

static OccType parse_bit(u8 op, OccType (*sub)(void), u8 x86_op) {
    OccType l = sub();
    while (tok_match(op)) {
        emit_push_rax();
        (void)sub();
        emit_u8(0x48); emit_u8(0x89); emit_u8(0xC1);
        emit_pop_rax();
        emit_u8(0x48); emit_u8(x86_op); emit_u8(0xC8);
    }
    return l;
}

static OccType parse_band(void) { return parse_bit(TK_AMP, parse_eq, 0x21); }
static OccType parse_bxor(void) { return parse_bit(TK_CARET, parse_band, 0x31); }
static OccType parse_bor(void)  { return parse_bit(TK_PIPE, parse_bxor, 0x09); }

static OccType parse_land(void) {
    OccType l = parse_bor();
    while (tok_match(TK_ANDAND)) {
        emit_u8(0x48); emit_u8(0x85); emit_u8(0xC0);
        u32 jfalse = emit_je();
        (void)parse_bor();
        emit_u8(0x48); emit_u8(0x85); emit_u8(0xC0);
        emit_u8(0x0F); emit_u8(0x95); emit_u8(0xC0);
        emit_u8(0x48); emit_u8(0x0F); emit_u8(0xB6); emit_u8(0xC0);
        u32 jend = emit_jmp();
        patch_rel32(jfalse, g_occ.text_len);
        emit_mov_rax_imm(0);
        patch_rel32(jend, g_occ.text_len);
        l = ty_int();
    }
    return l;
}

static OccType parse_lor(void) {
    OccType l = parse_land();
    while (tok_match(TK_OROR)) {
        emit_u8(0x48); emit_u8(0x85); emit_u8(0xC0);
        u32 jtrue = emit_jne();
        (void)parse_land();
        emit_u8(0x48); emit_u8(0x85); emit_u8(0xC0);
        emit_u8(0x0F); emit_u8(0x95); emit_u8(0xC0);
        emit_u8(0x48); emit_u8(0x0F); emit_u8(0xB6); emit_u8(0xC0);
        u32 jend = emit_jmp();
        patch_rel32(jtrue, g_occ.text_len);
        emit_mov_rax_imm(1);
        patch_rel32(jend, g_occ.text_len);
        l = ty_int();
    }
    return l;
}

static OccType parse_tern(void) {
    OccType l = parse_lor();
    if (tok_match(TK_QMARK)) {
        emit_u8(0x48); emit_u8(0x85); emit_u8(0xC0);
        u32 jelse = emit_je();
        l = parse_expr();
        tok_expect(TK_COLON, "expected ':' in ternary");
        u32 jend = emit_jmp();
        patch_rel32(jelse, g_occ.text_len);
        (void)parse_tern();
        patch_rel32(jend, g_occ.text_len);
    }
    return l;
}

static bool is_assign_op(u8 k) {
    return k == TK_EQ || (k >= TK_PLUSEQ && k <= TK_SHREQ);
}

static OccType parse_assign(void) {
    u32 save_pos = g_occ.tok_pos;
    u32 save_txt = g_occ.text_len;
    u32 save_pat = g_occ.patch_cnt;
    u32 save_dat = g_occ.data_len;
    bool save_fail = g_occ.failed;
    OccType lt;
    if ((tok_cur()->kind == TK_IDENT || tok_cur()->kind == TK_STAR || tok_cur()->kind == TK_LPAREN) && parse_lvalue(&lt)) {
        u8 op = tok_cur()->kind;
        if (is_assign_op(op)) {
            g_occ.tok_pos++;
            emit_push_rax(); /* addr */
            if (op == TK_EQ) {
                (void)parse_assign();
            } else {
                emit_load(lt);
                emit_push_rax(); /* lhs val */
                OccType rt = parse_assign();
                emit_u8(0x48); emit_u8(0x89); emit_u8(0xC1); /* rcx = rhs */
                emit_pop_rax(); /* lhs */
                bool uns = lt.is_unsigned || rt.is_unsigned || lt.ptr > 0 || rt.ptr > 0;
                if ((op == TK_PLUSEQ || op == TK_MINUSEQ) && lt.ptr > 0 && rt.ptr == 0) {
                    i32 es = ty_elem_size(ty_deref(lt));
                    if (es > 1) { emit_u8(0x48); emit_u8(0x69); emit_u8(0xC9); emit_i32(es); }
                }
                if (op == TK_PLUSEQ)  { emit_u8(0x48); emit_u8(0x01); emit_u8(0xC8); }
                else if (op == TK_MINUSEQ) { emit_u8(0x48); emit_u8(0x29); emit_u8(0xC8); }
                else if (op == TK_STAREQ)  { emit_u8(0x48); emit_u8(0x0F); emit_u8(0xAF); emit_u8(0xC1); }
                else if (op == TK_SLASHEQ) {
                    if (uns) { emit_u8(0x48); emit_u8(0x31); emit_u8(0xD2); emit_u8(0x48); emit_u8(0xF7); emit_u8(0xF1); }
                    else     { emit_u8(0x48); emit_u8(0x99); emit_u8(0x48); emit_u8(0xF7); emit_u8(0xF9); }
                }
                else if (op == TK_MODEQ) {
                    if (uns) { emit_u8(0x48); emit_u8(0x31); emit_u8(0xD2); emit_u8(0x48); emit_u8(0xF7); emit_u8(0xF1); }
                    else     { emit_u8(0x48); emit_u8(0x99); emit_u8(0x48); emit_u8(0xF7); emit_u8(0xF9); }
                    emit_u8(0x48); emit_u8(0x89); emit_u8(0xD0);
                }
                else if (op == TK_ANDEQ)   { emit_u8(0x48); emit_u8(0x21); emit_u8(0xC8); }
                else if (op == TK_OREQ)    { emit_u8(0x48); emit_u8(0x09); emit_u8(0xC8); }
                else if (op == TK_XOREQ)   { emit_u8(0x48); emit_u8(0x31); emit_u8(0xC8); }
                else if (op == TK_SHLEQ)   { emit_u8(0x48); emit_u8(0xD3); emit_u8(0xE0); }
                else if (op == TK_SHREQ)   { emit_u8(0x48); emit_u8(0xD3); emit_u8(lt.is_unsigned ? 0xE8 : 0xF8); }
            }
            emit_u8(0x48); emit_u8(0x89); emit_u8(0xC1); /* rcx = new val */
            emit_pop_rax(); /* addr */
            emit_store(lt);
            emit_u8(0x48); emit_u8(0x89); emit_u8(0xC8); /* return new val */
            return lt;
        }
    }
    g_occ.tok_pos = save_pos;
    g_occ.text_len = save_txt;
    g_occ.patch_cnt = save_pat;
    g_occ.data_len = save_dat;
    g_occ.failed = save_fail;
    return parse_tern();
}

static OccType parse_expr(void) {
    OccType t = parse_assign();
    while (tok_match(TK_COMMA)) t = parse_assign();
    return t;
}

/* ==================== Statements & Declarations ==================== */

static void alloc_local(const char *name, OccType ty) {
    if (g_occ.local_cnt >= OCC_MAX_LOCALS) { occ_fail("too many locals", tok_cur()->line); return; }
    i32 sz = ty_size(ty);
    if (sz < 8) sz = 8;
    sz = (sz + 7) & ~7;
    g_occ.stack_bytes += sz;
    if (g_occ.stack_bytes > g_occ.max_stack_bytes) g_occ.max_stack_bytes = g_occ.stack_bytes;
    OccLocal *lv = &g_occ.locals[g_occ.local_cnt++];
    psh_copy_lim(lv->name, name, OCC_NAME_MAX);
    lv->ty = ty;
    lv->rbp_off = -g_occ.stack_bytes;
    lv->scope = g_occ.cur_scope;
}

static void parse_local_decl(void) {
    OccType base = parse_base_type();
    do {
        OccType ty = base;
        while (tok_match(TK_STAR)) ty.ptr++;
        if (tok_cur()->kind != TK_IDENT) { occ_fail("expected variable name", tok_cur()->line); return; }
        char name[OCC_NAME_MAX];
        psh_copy_lim(name, tok_str(tok_cur()), sizeof(name));
        g_occ.tok_pos++;
        if (tok_match(TK_LBRACK)) {
            ty.is_array = true;
            ty.arr_len = (i32)(tok_cur()->ival > 0 ? tok_cur()->ival : 1);
            tok_expect(TK_INT, "expected array length");
            tok_expect(TK_RBRACK, "expected ']'");
        }
        alloc_local(name, ty);
        if (tok_match(TK_EQ)) {
            OccLocal *lv = &g_occ.locals[g_occ.local_cnt - 1];
            (void)parse_assign();
            emit_u8(0x48); emit_u8(0x89); emit_u8(0xC1);
            emit_lea_rbp(lv->rbp_off);
            emit_store(lv->ty);
        }
    } while (tok_match(TK_COMMA));
    tok_expect(TK_SEMI, "expected ';'");
}

static void parse_block(void) {
    tok_expect(TK_LBRACE, "expected '{'");
    g_occ.cur_scope++;
    u32 save_locals = g_occ.local_cnt;
    i32 save_stack = g_occ.stack_bytes;
    while (!g_occ.failed && tok_cur()->kind != TK_RBRACE && tok_cur()->kind != TK_EOF) {
        if (is_type_start(tok_cur()->kind)) parse_local_decl();
        else parse_stmt();
    }
    tok_expect(TK_RBRACE, "expected '}'");
    g_occ.local_cnt = save_locals;
    g_occ.stack_bytes = save_stack;
    g_occ.cur_scope--;
}

static void parse_stmt(void) {
    if (g_occ.failed) return;
    if (g_occ.depth > OCC_MAX_DEPTH) { occ_fail("statement nesting too deep", tok_cur()->line); return; }
    g_occ.depth++;
    u8 k = tok_cur()->kind;
    if (k == TK_LBRACE) {
        parse_block();
    } else if (tok_match(TK_SEMI)) {
        /* empty */
    } else if (tok_match(TK_RETURN)) {
        if (tok_cur()->kind != TK_SEMI) (void)parse_expr();
        tok_expect(TK_SEMI, "expected ';' after return");
        if (g_occ.ret_patch_cnt < OCC_MAX_LOOP_JMP) {
            g_occ.ret_patches[g_occ.ret_patch_cnt++] = emit_jmp();
        } else {
            occ_fail("too many return statements in function", tok_cur()->line);
        }
    } else if (tok_match(TK_BREAK)) {
        tok_expect(TK_SEMI, "expected ';' after break");
        if (g_occ.loop_depth == 0) occ_fail("break outside loop", tok_cur()->line);
        else {
            OccLoop *lp = &g_occ.loops[g_occ.loop_depth - 1];
            if (lp->break_cnt < OCC_MAX_LOOP_JMP) lp->break_offs[lp->break_cnt++] = emit_jmp();
            else occ_fail("too many break statements in loop", tok_cur()->line);
        }
    } else if (tok_match(TK_CONTINUE)) {
        tok_expect(TK_SEMI, "expected ';' after continue");
        if (g_occ.loop_depth == 0) occ_fail("continue outside loop", tok_cur()->line);
        else {
            OccLoop *lp = &g_occ.loops[g_occ.loop_depth - 1];
            if (lp->cont_cnt < OCC_MAX_LOOP_JMP) lp->cont_offs[lp->cont_cnt++] = emit_jmp();
            else occ_fail("too many continue statements in loop", tok_cur()->line);
        }
    } else if (tok_match(TK_IF)) {
        tok_expect(TK_LPAREN, "expected '(' after if");
        (void)parse_expr();
        tok_expect(TK_RPAREN, "expected ')' after if condition");
        emit_u8(0x48); emit_u8(0x85); emit_u8(0xC0);
        u32 jelse = emit_je();
        parse_stmt();
        if (tok_match(TK_ELSE)) {
            u32 jend = emit_jmp();
            patch_rel32(jelse, g_occ.text_len);
            parse_stmt();
            patch_rel32(jend, g_occ.text_len);
        } else {
            patch_rel32(jelse, g_occ.text_len);
        }
    } else if (tok_match(TK_WHILE)) {
        if (g_occ.loop_depth >= OCC_MAX_LOOPS) { occ_fail("loops too deep", tok_cur()->line); g_occ.depth--; return; }
        OccLoop *lp = &g_occ.loops[g_occ.loop_depth++];
        lp->break_cnt = 0; lp->cont_cnt = 0;
        u32 top = g_occ.text_len;
        tok_expect(TK_LPAREN, "expected '(' after while");
        (void)parse_expr();
        tok_expect(TK_RPAREN, "expected ')'");
        emit_u8(0x48); emit_u8(0x85); emit_u8(0xC0);
        u32 jexit = emit_je();
        parse_stmt();
        u32 jback = emit_jmp();
        patch_rel32(jback, top);
        patch_rel32(jexit, g_occ.text_len);
        for (u32 i = 0; i < lp->break_cnt; i++) patch_rel32(lp->break_offs[i], g_occ.text_len);
        for (u32 i = 0; i < lp->cont_cnt; i++) patch_rel32(lp->cont_offs[i], top);
        g_occ.loop_depth--;
    } else if (tok_match(TK_DO)) {
        if (g_occ.loop_depth >= OCC_MAX_LOOPS) { occ_fail("loops too deep", tok_cur()->line); g_occ.depth--; return; }
        OccLoop *lp = &g_occ.loops[g_occ.loop_depth++];
        lp->break_cnt = 0; lp->cont_cnt = 0;
        u32 top = g_occ.text_len;
        parse_stmt();
        u32 cond_pos = g_occ.text_len;
        tok_expect(TK_WHILE, "expected while after do");
        tok_expect(TK_LPAREN, "expected '('");
        (void)parse_expr();
        tok_expect(TK_RPAREN, "expected ')'");
        tok_expect(TK_SEMI, "expected ';'");
        emit_u8(0x48); emit_u8(0x85); emit_u8(0xC0);
        u32 jback = emit_jne();
        patch_rel32(jback, top);
        for (u32 i = 0; i < lp->break_cnt; i++) patch_rel32(lp->break_offs[i], g_occ.text_len);
        for (u32 i = 0; i < lp->cont_cnt; i++) patch_rel32(lp->cont_offs[i], cond_pos);
        g_occ.loop_depth--;
    } else if (tok_match(TK_FOR)) {
        if (g_occ.loop_depth >= OCC_MAX_LOOPS) { occ_fail("loops too deep", tok_cur()->line); g_occ.depth--; return; }
        u32 save_locals = g_occ.local_cnt;
        i32 save_stack = g_occ.stack_bytes;
        tok_expect(TK_LPAREN, "expected '(' after for");
        if (is_type_start(tok_cur()->kind)) parse_local_decl();
        else if (!tok_match(TK_SEMI)) { (void)parse_expr(); tok_expect(TK_SEMI, "expected ';'"); }
        u32 cond_top = g_occ.text_len;
        u32 jexit = 0;
        bool has_cond = (tok_cur()->kind != TK_SEMI);
        if (has_cond) {
            (void)parse_expr();
            emit_u8(0x48); emit_u8(0x85); emit_u8(0xC0);
            jexit = emit_je();
        }
        tok_expect(TK_SEMI, "expected ';'");
        u32 jbody = emit_jmp();
        u32 inc_top = g_occ.text_len;
        if (tok_cur()->kind != TK_RPAREN) (void)parse_expr();
        u32 jcond = emit_jmp();
        patch_rel32(jcond, cond_top);
        tok_expect(TK_RPAREN, "expected ')'");
        patch_rel32(jbody, g_occ.text_len);

        OccLoop *lp = &g_occ.loops[g_occ.loop_depth++];
        lp->break_cnt = 0; lp->cont_cnt = 0;
        parse_stmt();
        u32 jinc = emit_jmp();
        patch_rel32(jinc, inc_top);
        if (has_cond) patch_rel32(jexit, g_occ.text_len);
        for (u32 i = 0; i < lp->break_cnt; i++) patch_rel32(lp->break_offs[i], g_occ.text_len);
        for (u32 i = 0; i < lp->cont_cnt; i++) patch_rel32(lp->cont_offs[i], inc_top);
        g_occ.loop_depth--;
        g_occ.local_cnt = save_locals;
        g_occ.stack_bytes = save_stack;
    } else {
        (void)parse_expr();
        tok_expect(TK_SEMI, "expected ';'");
    }
    g_occ.depth--;
}

/* ==================== Top-Level Parsing ==================== */

static void parse_top(void) {
    if (tok_match(TK_TYPEDEF)) {
        OccType bt = parse_type();
        if (tok_cur()->kind == TK_IDENT && g_occ.typedef_cnt < OCC_MAX_TYPEDEFS) {
            OccTypedef *td = &g_occ.typedefs[g_occ.typedef_cnt++];
            psh_copy_lim(td->name, tok_str(tok_cur()), OCC_NAME_MAX);
            td->ty = bt;
            g_occ.tok_pos++;
        }
        tok_expect(TK_SEMI, "expected ';'");
        return;
    }
    if (tok_match(TK_ENUM)) {
        if (tok_cur()->kind == TK_IDENT) g_occ.tok_pos++;
        tok_expect(TK_LBRACE, "expected '{'");
        i64 val = 0;
        while (tok_cur()->kind == TK_IDENT && !g_occ.failed) {
            char en[OCC_NAME_MAX]; psh_copy_lim(en, tok_str(tok_cur()), sizeof(en));
            g_occ.tok_pos++;
            if (tok_match(TK_EQ)) {
                bool neg = tok_match(TK_MINUS);
                val = neg ? -tok_cur()->ival : tok_cur()->ival;
                tok_expect(TK_INT, "expected int");
            }
            if (g_occ.global_cnt < OCC_MAX_GLOBALS) {
                OccGlobal *gv = &g_occ.globals[g_occ.global_cnt++];
                psh_copy_lim(gv->name, en, OCC_NAME_MAX);
                gv->ty = ty_long();
                gv->va = data_add_bytes(&val, 8, 8);
                gv->is_bss = false;
            }
            val++;
            if (!tok_match(TK_COMMA)) break;
        }
        tok_expect(TK_RBRACE, "expected '}'");
        tok_expect(TK_SEMI, "expected ';'");
        return;
    }

    OccType ret_ty = parse_type();
    if (tok_cur()->kind != TK_IDENT) { occ_fail("expected declaration name", tok_cur()->line); return; }
    char name[OCC_NAME_MAX];
    psh_copy_lim(name, tok_str(tok_cur()), sizeof(name));
    g_occ.tok_pos++;

    /* Function declaration / definition */
    if (tok_match(TK_LPAREN)) {
        u32 fid = add_or_get_func(name);
        OccFunc *fn = &g_occ.funcs[fid];
        fn->ret_ty = ret_ty;
        char pnames[6][OCC_NAME_MAX];
        OccType ptys[6];
        u32 nparams = 0;
        if (tok_cur()->kind != TK_RPAREN) {
            if (tok_cur()->kind == TK_VOID && tok_peek(1)->kind == TK_RPAREN) {
                g_occ.tok_pos++;
            } else {
                for (;;) {
                    if (tok_match(TK_ELLIPSIS)) { fn->is_variadic = true; break; }
                    OccType pt = parse_type();
                    if (tok_cur()->kind == TK_IDENT && nparams < 6) {
                        ptys[nparams] = pt;
                        psh_copy_lim(pnames[nparams], tok_str(tok_cur()), OCC_NAME_MAX);
                        nparams++;
                        g_occ.tok_pos++;
                    }
                    if (!tok_match(TK_COMMA)) break;
                }
            }
        }
        tok_expect(TK_RPAREN, "expected ')'");
        fn->nparams = (u8)nparams;
        if (tok_match(TK_SEMI)) return; /* forward declaration */

        fn->defined = true;
        fn->text_off = g_occ.text_len;
        if (psh_strcmp(name, "main") == 0) g_occ.has_main = true;

        g_occ.cur_func_idx = fid;
        g_occ.local_cnt = 0;
        g_occ.stack_bytes = 0;
        g_occ.max_stack_bytes = 0;
        g_occ.ret_patch_cnt = 0;
        g_occ.loop_depth = 0;
        g_occ.cur_scope = 0;

        /* Prologue */
        emit_u8(0x55);                         /* push rbp */
        emit_u8(0x48); emit_u8(0x89); emit_u8(0xE5); /* mov rbp, rsp */
        emit_u8(0x48); emit_u8(0x81); emit_u8(0xEC); /* sub rsp, imm32 */
        u32 frame_patch = g_occ.text_len;
        emit_u32(0);

        /* Spill params into local stack slots */
        for (u32 i = 0; i < nparams; i++) {
            alloc_local(pnames[i], ptys[i]);
            i32 disp = g_occ.locals[g_occ.local_cnt - 1].rbp_off;
            switch (i) {
            case 0: emit_u8(0x48); emit_u8(0x89); emit_u8(0xBD); emit_i32(disp); break;
            case 1: emit_u8(0x48); emit_u8(0x89); emit_u8(0xB5); emit_i32(disp); break;
            case 2: emit_u8(0x48); emit_u8(0x89); emit_u8(0x95); emit_i32(disp); break;
            case 3: emit_u8(0x48); emit_u8(0x89); emit_u8(0x8D); emit_i32(disp); break;
            case 4: emit_u8(0x4C); emit_u8(0x89); emit_u8(0x85); emit_i32(disp); break;
            case 5: emit_u8(0x4C); emit_u8(0x89); emit_u8(0x8D); emit_i32(disp); break;
            }
        }

        parse_block();

        /* Default return 0 */
        if (psh_strcmp(name, "main") == 0) emit_mov_rax_imm(0);
        for (u32 i = 0; i < g_occ.ret_patch_cnt; i++) patch_rel32(g_occ.ret_patches[i], g_occ.text_len);

        /* Align frame to 16 bytes for clean System V AMD64 ABI */
        i32 fsz = (g_occ.max_stack_bytes + 15) & ~15;
        if (fsz < 16) fsz = 16;
        patch_imm32(frame_patch, (u32)fsz);

        /* Epilogue */
        emit_u8(0x48); emit_u8(0x89); emit_u8(0xEC); /* mov rsp, rbp */
        emit_u8(0x5D);                               /* pop rbp */
        emit_u8(0xC3);                               /* ret */
        return;
    }

    /* Global variable declaration */
    if (g_occ.global_cnt >= OCC_MAX_GLOBALS) { occ_fail("too many globals", tok_cur()->line); return; }
    OccType gt = ret_ty;
    if (tok_match(TK_LBRACK)) {
        gt.is_array = true;
        gt.arr_len = (i32)(tok_cur()->ival > 0 ? tok_cur()->ival : 1);
        tok_expect(TK_INT, "expected array length");
        tok_expect(TK_RBRACK, "expected ']'");
    }
    OccGlobal *gv = &g_occ.globals[g_occ.global_cnt++];
    psh_copy_lim(gv->name, name, OCC_NAME_MAX);
    gv->ty = gt;
    if (tok_match(TK_EQ)) {
        i64 v = 0;
        if (tok_match(TK_MINUS)) { v = -tok_cur()->ival; tok_expect(TK_INT, "expected int"); }
        else if (tok_cur()->kind == TK_INT) { v = tok_cur()->ival; g_occ.tok_pos++; }
        gv->va = data_add_bytes(&v, 8, 8);
        gv->is_bss = false;
    } else {
        i32 sz = ty_size(gt);
        if (sz < 8) sz = 8;
        while ((g_occ.bss_len % 8) != 0) g_occ.bss_len++;
        gv->va = OCC_DATA_VA + OCC_MAX_DATA + g_occ.bss_len;
        gv->is_bss = true;
        g_occ.bss_len += (u32)sz;
    }
    tok_expect(TK_SEMI, "expected ';'");
}

/* ==================== Built-in Native x86_64 Runtime Prelude ==================== */

static void emit_runtime_syscalls(void) {
    /* _start at OCC_TEXT_VA (offset 0) */
    g_occ.off_start = g_occ.text_len;
    emit_u8(0x48); emit_u8(0x31); emit_u8(0xED); /* xor rbp, rbp */
    emit_call_func("main");
    emit_u8(0x48); emit_u8(0x89); emit_u8(0xC7); /* mov rdi, rax */
    emit_u8(0xB8); emit_u32(SYS_EXIT);           /* mov eax, SYS_EXIT */
    emit_u8(0x0F); emit_u8(0x05);                /* syscall */
    emit_u8(0xEB); emit_u8(0xFE);                /* jmp $ */

    /* syscall3(num=rdi, a0=rsi, a1=rdx, a2=rcx) */
    {
        u32 id = add_or_get_func("syscall3");
        g_occ.funcs[id].defined = true;
        g_occ.funcs[id].text_off = g_occ.text_len;
        emit_u8(0x48); emit_u8(0x89); emit_u8(0xF8); /* mov rax, rdi */
        emit_u8(0x48); emit_u8(0x89); emit_u8(0xF7); /* mov rdi, rsi */
        emit_u8(0x48); emit_u8(0x89); emit_u8(0xD6); /* mov rsi, rdx */
        emit_u8(0x48); emit_u8(0x89); emit_u8(0xCA); /* mov rdx, rcx */
        emit_u8(0x0F); emit_u8(0x05);                /* syscall */
        emit_u8(0xC3);                               /* ret */
    }

    /* exit(code=rdi) */
    {
        u32 id = add_or_get_func("exit");
        g_occ.funcs[id].defined = true;
        g_occ.funcs[id].text_off = g_occ.text_len;
        emit_u8(0xB8); emit_u32(SYS_EXIT);
        emit_u8(0x0F); emit_u8(0x05);
        emit_u8(0xEB); emit_u8(0xFE);
    }

    /* time_ns() */
    {
        u32 id = add_or_get_func("time_ns");
        g_occ.funcs[id].defined = true;
        g_occ.funcs[id].text_off = g_occ.text_len;
        emit_u8(0xB8); emit_u32(SYS_GET_TIME_NS);
        emit_u8(0x0F); emit_u8(0x05);
        emit_u8(0xC3);
    }

    /* sleep_ms(ms=rdi) */
    {
        u32 id = add_or_get_func("sleep_ms");
        g_occ.funcs[id].defined = true;
        g_occ.funcs[id].text_off = g_occ.text_len;
        emit_u8(0xB8); emit_u32(SYS_SLEEP_MS);
        emit_u8(0x0F); emit_u8(0x05);
        emit_u8(0xC3);
    }

    /* write_stdout(buf=rdi, len=rsi) -> sends OliveMsg chunks on CAP 1 via SYS_CHAN_SEND (21) */
    {
        u32 id = add_or_get_func("write_stdout");
        g_occ.funcs[id].defined = true;
        g_occ.funcs[id].text_off = g_occ.text_len;
        emit_u8(0x55);                               /* push rbp */
        emit_u8(0x48); emit_u8(0x89); emit_u8(0xE5); /* mov rbp, rsp */
        emit_u8(0x41); emit_u8(0x54);                /* push r12 */
        emit_u8(0x41); emit_u8(0x55);                /* push r13 */
        emit_u8(0x48); emit_u8(0x81); emit_u8(0xEC); emit_u32(112); /* sub rsp, 112 (OliveMsg=104) */
        emit_u8(0x49); emit_u8(0x89); emit_u8(0xFC); /* mov r12, rdi (buf) */
        emit_u8(0x49); emit_u8(0x89); emit_u8(0xF5); /* mov r13, rsi (rem) */
        /* loop: */
        u32 loop_top = g_occ.text_len;
        emit_u8(0x4D); emit_u8(0x85); emit_u8(0xED); /* test r13, r13 */
        u32 jdone = emit_je();
        emit_u8(0x4C); emit_u8(0x89); emit_u8(0xE9); /* mov rcx, r13 */
        emit_u8(0x48); emit_u8(0x83); emit_u8(0xF9); emit_u8(64); /* cmp rcx, 64 */
        emit_u8(0x76); emit_u8(0x05);                /* jbe +5 */
        emit_u8(0xB9); emit_u32(64);                 /* mov ecx, 64 */
        /* Fill OliveMsg header: tag=1, data_len=ecx, cap_count=0, sender_pid/_reserved=0 */
        emit_u8(0x48); emit_u8(0xC7); emit_u8(0x04); emit_u8(0x24); emit_u32(1); /* [rsp]=1 */
        emit_u8(0x89); emit_u8(0x4C); emit_u8(0x24); emit_u8(0x08);             /* [rsp+8]=ecx */
        emit_u8(0xC7); emit_u8(0x44); emit_u8(0x24); emit_u8(0x0C); emit_u32(0); /* [rsp+12]=0 */
        emit_u8(0x48); emit_u8(0xC7); emit_u8(0x44); emit_u8(0x24); emit_u8(96); emit_u32(0); /* [rsp+96]=0 */
        /* Copy rcx bytes from r12 to rsp+16 */
        emit_u8(0x48); emit_u8(0x8D); emit_u8(0x7C); emit_u8(0x24); emit_u8(0x10); /* lea rdi, [rsp+16] */
        emit_u8(0x4C); emit_u8(0x89); emit_u8(0xE6); /* mov rsi, r12 */
        emit_u8(0x49); emit_u8(0x01); emit_u8(0xCC); /* add r12, rcx */
        emit_u8(0x49); emit_u8(0x29); emit_u8(0xCD); /* sub r13, rcx */
        emit_u8(0xF3); emit_u8(0xA4);                /* rep movsb */
        /* send_retry: */
        u32 send_retry = g_occ.text_len;
        emit_u8(0xBF); emit_u32(1);                  /* mov edi, 1 (CAP_STDOUT) */
        emit_u8(0x48); emit_u8(0x89); emit_u8(0xE6); /* mov rsi, rsp */
        emit_u8(0xB8); emit_u32(SYS_CHAN_SEND);      /* mov eax, 21 */
        emit_u8(0x0F); emit_u8(0x05);                /* syscall */
        emit_u8(0x48); emit_u8(0x83); emit_u8(0xF8); emit_u8(0xFA); /* cmp rax, -6 (FULL) */
        u32 jnext = emit_jne();
        emit_u8(0xB8); emit_u32(SYS_YIELD);          /* yield */
        emit_u8(0x0F); emit_u8(0x05);
        u32 jretry = emit_jmp();
        patch_rel32(jretry, send_retry);
        patch_rel32(jnext, g_occ.text_len);
        u32 jback = emit_jmp();
        patch_rel32(jback, loop_top);
        patch_rel32(jdone, g_occ.text_len);
        emit_u8(0x48); emit_u8(0x81); emit_u8(0xC4); emit_u32(112);
        emit_u8(0x41); emit_u8(0x5D); /* pop r13 */
        emit_u8(0x41); emit_u8(0x5C); /* pop r12 */
        emit_u8(0x5D);                /* pop rbp */
        emit_u8(0xC3);                /* ret */
    }

    /* Variadic shim: printf(fmt=rdi, rsi, rdx, rcx, r8, r9) -> spills 5 args onto stack, calls __occ_vprintf(rdi, rsp) */
    {
        u32 id = add_or_get_func("printf");
        g_occ.funcs[id].defined = true;
        g_occ.funcs[id].is_variadic = true;
        g_occ.funcs[id].text_off = g_occ.text_len;
        emit_u8(0x55);                               /* push rbp */
        emit_u8(0x48); emit_u8(0x89); emit_u8(0xE5); /* mov rbp, rsp */
        emit_u8(0x48); emit_u8(0x83); emit_u8(0xEC); emit_u8(48); /* sub rsp, 48 */
        emit_u8(0x48); emit_u8(0x89); emit_u8(0x34); emit_u8(0x24);             /* [rsp+0]=rsi */
        emit_u8(0x48); emit_u8(0x89); emit_u8(0x54); emit_u8(0x24); emit_u8(8); /* [rsp+8]=rdx */
        emit_u8(0x48); emit_u8(0x89); emit_u8(0x4C); emit_u8(0x24); emit_u8(16);/* [rsp+16]=rcx */
        emit_u8(0x4C); emit_u8(0x89); emit_u8(0x44); emit_u8(0x24); emit_u8(24);/* [rsp+24]=r8 */
        emit_u8(0x4C); emit_u8(0x89); emit_u8(0x4C); emit_u8(0x24); emit_u8(32);/* [rsp+32]=r9 */
        emit_u8(0x48); emit_u8(0x89); emit_u8(0xE6); /* mov rsi, rsp */
        emit_call_func("__occ_vprintf");
        emit_u8(0x48); emit_u8(0x89); emit_u8(0xEC); /* mov rsp, rbp */
        emit_u8(0x5D);
        emit_u8(0xC3);
    }
}

/* Built-in C runtime compiled by occ itself — guarantees 100% ABI consistency! */
static const char g_occ_rt_c[] =
"int strlen(char *s){int n=0;while(s[n])n++;return n;}\n"
"int strcmp(char *a,char *b){int i=0;while(a[i]&&a[i]==b[i])i++;return a[i]-b[i];}\n"
"void putchar(int c){char b[2];b[0]=c;write_stdout(b,1);}\n"
"void puts(char *s){write_stdout(s,strlen(s));putchar(10);}\n"
"void print_int(long n){char b[24];int i=0;unsigned long u=n;if(n<0){putchar(45);u=(unsigned long)(-(n+1))+1;}if(u==0){putchar(48);return;}while(u>0){b[i++]=48+(u%10);u/=10;}while(i>0)putchar(b[--i]);}\n"
"void print_uint(unsigned long u){char b[24];int i=0;if(u==0){putchar(48);return;}while(u>0){b[i++]=48+(u%10);u/=10;}while(i>0)putchar(b[--i]);}\n"
"void print_hex(unsigned long n){char b[20];char *d=\"0123456789abcdef\";int i=0;if(n==0){putchar(48);return;}while(n>0){b[i++]=d[n&15];n=n>>4;}while(i>0)putchar(b[--i]);}\n"
"void __occ_vprintf(char *f,long *a){int i=0;int ai=0;while(f[i]){if(f[i]==37&&f[i+1]){i++;if(f[i]==108)i++;if(!f[i])break;if(f[i]==100||f[i]==105)print_int(a[ai++]);else if(f[i]==117)print_uint(a[ai++]);else if(f[i]==120||f[i]==88)print_hex(a[ai++]);else if(f[i]==115){char *s=a[ai++];write_stdout(s,strlen(s));}else if(f[i]==99)putchar(a[ai++]);else putchar(f[i]);i++;}else putchar(f[i++]);}}\n";

/* ==================== ELF64 Emitter & Validator ==================== */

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
} __attribute__((packed)) OccElf64Ehdr;

typedef struct {
    u32 p_type;
    u32 p_flags;
    u64 p_offset;
    u64 p_vaddr;
    u64 p_paddr;
    u64 p_filesz;
    u64 p_memsz;
    u64 p_align;
} __attribute__((packed)) OccElf64Phdr;

bool occ_validate_elf(const u8 *elf, usize len) {
    if (!elf || len < sizeof(OccElf64Ehdr)) return false;
    const OccElf64Ehdr *eh = (const OccElf64Ehdr *)elf;
    if (eh->e_ident[0] != 0x7F || eh->e_ident[1] != 'E' ||
        eh->e_ident[2] != 'L' || eh->e_ident[3] != 'F' ||
        eh->e_ident[4] != 2 || eh->e_ident[5] != 1 || eh->e_machine != 62) {
        return false;
    }
    if (eh->e_phentsize < sizeof(OccElf64Phdr) || eh->e_phnum == 0 || eh->e_phnum > 16) return false;
    u64 pht_bytes = (u64)eh->e_phnum * (u64)eh->e_phentsize;
    if (eh->e_phoff > (u64)len || pht_bytes > (u64)len - eh->e_phoff) return false;
    bool entry_ok = false;
    for (u16 i = 0; i < eh->e_phnum; i++) {
        const OccElf64Phdr *ph = (const OccElf64Phdr *)(elf + eh->e_phoff + (u64)i * eh->e_phentsize);
        if (ph->p_type != 1 || ph->p_memsz == 0) continue;
        if (ph->p_filesz > ph->p_memsz) return false;
        if (ph->p_offset > (u64)len || ph->p_filesz > (u64)len - ph->p_offset) return false;
        if ((ph->p_flags & 3U) == 3U) return false; /* W^X */
        if (ph->p_vaddr < 0x1000ULL || ph->p_vaddr >= 0x00007FFF00000000ULL) return false;
        if ((ph->p_flags & 1U) && eh->e_entry >= ph->p_vaddr && eh->e_entry < ph->p_vaddr + ph->p_memsz) {
            entry_ok = true;
        }
    }
    return entry_ok;
}

static bool emit_elf64(u8 *out, usize cap, usize *out_len) {
    bool has_rw = (g_occ.data_len + g_occ.bss_len) > 0;
    u16 phnum = has_rw ? 2 : 1;
    usize total = OCC_HDR_SIZE + g_occ.text_len + g_occ.data_len;
    if (total > cap) { occ_fail("ELF output exceeds buffer", 0); return false; }

    psh_memset(out, 0, OCC_HDR_SIZE);
    OccElf64Ehdr eh; psh_memset(&eh, 0, sizeof(eh));
    eh.e_ident[0] = 0x7F; eh.e_ident[1] = 'E'; eh.e_ident[2] = 'L'; eh.e_ident[3] = 'F';
    eh.e_ident[4] = 2; eh.e_ident[5] = 1; eh.e_ident[6] = 1;
    eh.e_type = 2; eh.e_machine = 62; eh.e_version = 1;
    eh.e_entry = OCC_TEXT_VA + g_occ.off_start;
    eh.e_phoff = sizeof(OccElf64Ehdr);
    eh.e_ehsize = sizeof(OccElf64Ehdr);
    eh.e_phentsize = sizeof(OccElf64Phdr);
    eh.e_phnum = phnum;
    psh_memcpy(out, &eh, sizeof(eh));

    OccElf64Phdr ph_text; psh_memset(&ph_text, 0, sizeof(ph_text));
    ph_text.p_type = 1;
    ph_text.p_flags = 5; /* PF_R | PF_X */
    ph_text.p_offset = OCC_HDR_SIZE;
    ph_text.p_vaddr = OCC_TEXT_VA;
    ph_text.p_paddr = OCC_TEXT_VA;
    ph_text.p_filesz = g_occ.text_len;
    ph_text.p_memsz = g_occ.text_len;
    ph_text.p_align = 0x1000;
    psh_memcpy(out + sizeof(OccElf64Ehdr), &ph_text, sizeof(ph_text));

    if (has_rw) {
        OccElf64Phdr ph_data; psh_memset(&ph_data, 0, sizeof(ph_data));
        ph_data.p_type = 1;
        ph_data.p_flags = 6; /* PF_R | PF_W */
        ph_data.p_offset = OCC_HDR_SIZE + g_occ.text_len;
        ph_data.p_vaddr = OCC_DATA_VA;
        ph_data.p_paddr = OCC_DATA_VA;
        ph_data.p_filesz = g_occ.data_len;
        ph_data.p_memsz = OCC_MAX_DATA + g_occ.bss_len;
        ph_data.p_align = 0x1000;
        psh_memcpy(out + sizeof(OccElf64Ehdr) + sizeof(OccElf64Phdr), &ph_data, sizeof(ph_data));
    }

    if (g_occ.text_len > 0) psh_memcpy(out + OCC_HDR_SIZE, g_occ.text, g_occ.text_len);
    if (g_occ.data_len > 0) psh_memcpy(out + OCC_HDR_SIZE + g_occ.text_len, g_occ.data, g_occ.data_len);
    *out_len = total;
    return occ_validate_elf(out, total);
}

bool occ_compile(PosixShell *sh, const char *src, usize src_len,
                 u8 *elf_out, usize elf_cap, OccResult *res) {
    if (res) psh_memset(res, 0, sizeof(*res));
    psh_memset(&g_occ, 0, sizeof(g_occ));
    g_occ.sh = sh;

    if (!src || src_len == 0 || !elf_out) {
        if (res) psh_copy_lim(res->err, "empty input", sizeof(res->err));
        return false;
    }

    emit_runtime_syscalls();

    /* Register standard unsigned integer typedefs */
    {
        static const struct { const char *name; u8 base; } std_ut[] = {
            { "uint8_t", TY_CHAR }, { "uint16_t", TY_SHORT },
            { "uint32_t", TY_INT }, { "uint64_t", TY_LONG },
            { "size_t", TY_LONG },
        };
        for (u32 ti = 0; ti < 5 && g_occ.typedef_cnt < OCC_MAX_TYPEDEFS; ti++) {
            OccTypedef *td = &g_occ.typedefs[g_occ.typedef_cnt++];
            psh_copy_lim(td->name, std_ut[ti].name, OCC_NAME_MAX);
            td->ty.base = std_ut[ti].base;
            td->ty.is_unsigned = true;
            td->ty.ptr = 0;
            td->ty.is_array = false;
            td->ty.arr_len = 0;
        }
    }

    /* Compile built-in C runtime prelude first */
    g_occ.pp_len = 0; g_occ.pp_buf[0] = 0;
    g_occ.tok_cnt = 0; g_occ.tok_pos = 0; g_occ.str_pos = 0;
    preprocess_src(g_occ_rt_c, psh_strlen(g_occ_rt_c), 0);
    tokenize(g_occ.pp_buf, g_occ.pp_len);
    while (!g_occ.failed && tok_cur()->kind != TK_EOF) parse_top();

    /* Reset user macro/token stream and compile user source */
    g_occ.pp_len = 0; g_occ.pp_buf[0] = 0;
    g_occ.tok_cnt = 0; g_occ.tok_pos = 0; g_occ.str_pos = 0;
    g_occ.has_main = false;
    preprocess_src(src, src_len, 0);
    if (!g_occ.failed) tokenize(g_occ.pp_buf, g_occ.pp_len);
    while (!g_occ.failed && tok_cur()->kind != TK_EOF) parse_top();

    if (!g_occ.failed && !g_occ.has_main) occ_fail("missing main() function", 0);

    /* Resolve all call rel32 patches */
    if (!g_occ.failed) {
        for (u32 i = 0; i < g_occ.patch_cnt; i++) {
            OccFunc *fn = &g_occ.funcs[g_occ.patches[i].target_func];
            if (!fn->defined) {
                char msg[96]; msg[0] = 0;
                psh_cat_lim(msg, "undefined reference to '", sizeof(msg));
                psh_cat_lim(msg, fn->name, sizeof(msg));
                psh_cat_lim(msg, "'", sizeof(msg));
                occ_fail(msg, 0);
                break;
            }
            patch_rel32(g_occ.patches[i].at_off, fn->text_off);
        }
    }

    usize elf_len = 0;
    if (!g_occ.failed && !emit_elf64(elf_out, elf_cap, &elf_len)) {
        if (!g_occ.failed) occ_fail("ELF validation failed", 0);
    }

    if (res) {
        res->ok = !g_occ.failed;
        res->elf_len = elf_len;
        res->text_len = g_occ.text_len;
        res->data_len = g_occ.data_len;
        res->bss_len = g_occ.bss_len;
        res->func_count = g_occ.func_cnt;
        if (g_occ.failed) psh_copy_lim(res->err, g_occ.err, sizeof(res->err));
    }
    return !g_occ.failed;
}

static u8 g_cc_elf_buf[OCC_MAX_ELF];

i32 occ_cmd_cc(PosixShell *sh, int argc, char **argv, PshBuf *out, PshBuf *err) {
    const char *src_path = NULL;
    const char *out_path = "a.out";
    bool do_run = false;
    bool show_stats = false;

    for (int i = 1; i < argc; i++) {
        if (psh_strcmp(argv[i], "-o") == 0 && i + 1 < argc) { out_path = argv[++i]; }
        else if (psh_strcmp(argv[i], "-run") == 0) { do_run = true; }
        else if (psh_strcmp(argv[i], "-S") == 0) { show_stats = true; }
        else if (argv[i][0] != '-') { src_path = argv[i]; }
    }
    if (!src_path) {
        psh_buf_puts(err, "usage: cc <file.c> [-o <out>] | cc -run <file.c> | cc -S <file.c>\n");
        return 2;
    }

    char abs_src[PSH_MAX_PATH];
    psh_resolve_path(sh, src_path, abs_src, sizeof(abs_src));
    i64 src_len = psh_vfs_read(sh, abs_src, sh->cmd_tmp_c.data, PSH_IO_CAP);
    if (src_len < 0) {
        psh_buf_puts(err, "cc: "); psh_buf_puts(err, src_path); psh_buf_puts(err, ": No such file\n");
        return 1;
    }

    OccResult res;
    if (!occ_compile(sh, sh->cmd_tmp_c.data, (usize)src_len, g_cc_elf_buf, sizeof(g_cc_elf_buf), &res)) {
        psh_buf_puts(err, "cc: error: ");
        psh_buf_puts(err, res.err);
        psh_buf_putc(err, '\n');
        return 1;
    }

    if (show_stats) {
        psh_buf_puts(out, "ELF64 x86_64 (W^X): "); psh_buf_put_u64(out, res.elf_len);
        psh_buf_puts(out, " B  (.text="); psh_buf_put_u64(out, res.text_len);
        psh_buf_puts(out, " .data="); psh_buf_put_u64(out, res.data_len);
        psh_buf_puts(out, " .bss="); psh_buf_put_u64(out, res.bss_len);
        psh_buf_puts(out, " funcs="); psh_buf_put_u64(out, res.func_count);
        psh_buf_puts(out, ")\n");
        return 0;
    }

    if (do_run) {
        if (!sh->ops.exec_elf) {
            psh_buf_puts(err, "cc: execution unavailable in this environment\n");
            return 1;
        }
        return sh->ops.exec_elf(sh->ops.ctx, src_path, g_cc_elf_buf, res.elf_len, out, err);
    }

    char abs_out[PSH_MAX_PATH];
    psh_resolve_path(sh, out_path, abs_out, sizeof(abs_out));
    if (psh_vfs_write(sh, abs_out, (const char *)g_cc_elf_buf, res.elf_len, false, err) < 0) {
        return 1;
    }
    (void)psh_vfs_chmod(sh, abs_out, 0755, NULL);
    psh_buf_puts(out, "cc: built "); psh_buf_puts(out, abs_out);
    psh_buf_puts(out, " ("); psh_buf_put_u64(out, res.elf_len);
    psh_buf_puts(out, " B ELF64 W^X)\n");
    return 0;
}
