#include "occ_internal.h"

/* Olive C Compiler (occ): C11 / C23 / C2y Parser, Constant Evaluator, & CLI.
 * Zero libc, zero malloc, zero float/double types inside compiler code! */

OccState g_occ;

/* ==================== Helpers & Attributes ==================== */

static bool is_stmt_mode_tok(u8 k) {
    return k == TK_STATIC || k == TK_EXTERN || k == TK_INLINE ||
           k == TK_NORETURN || k == TK_THREAD_LOCAL || k == TK_REGISTER ||
           k == TK_AUTO || k == TK_CONSTEXPR;
}

static void skip_balanced_parens(void) {
    if (!occ_tok_match(TK_LPAREN)) return;
    i32 d = 1;
    while (d > 0 && occ_tok_cur()->kind != TK_EOF) {
        u8 k = occ_tok_cur()->kind;
        g_occ.tok_pos++;
        if (k == TK_LPAREN) d++;
        else if (k == TK_RPAREN) d--;
    }
}

static void skip_attributes(void) {
    for (;;) {
        if (occ_tok_cur()->kind == TK_LBRACK && occ_tok_peek(1)->kind == TK_LBRACK) {
            /* C23 [[ ... ]] attribute specifier sequence */
            g_occ.tok_pos += 2;
            i32 d = 1;
            while (d > 0 && occ_tok_cur()->kind != TK_EOF) {
                if (occ_tok_cur()->kind == TK_LBRACK && occ_tok_peek(1)->kind == TK_LBRACK) {
                    d++; g_occ.tok_pos += 2;
                } else if (occ_tok_cur()->kind == TK_RBRACK && occ_tok_peek(1)->kind == TK_RBRACK) {
                    d--; g_occ.tok_pos += 2;
                } else {
                    g_occ.tok_pos++;
                }
            }
            continue;
        }
        if (occ_tok_match(TK_ATTRIBUTE)) {
            skip_balanced_parens();
            continue;
        }
        if (occ_tok_match(TK_PRAGMA_PACK)) {
            i64 pv = (i64)g_occ.toks[g_occ.tok_pos - 1].val;
            if (pv == -1) {
                if (g_occ.pack_sp < OCC_MAX_PACK_STACK) g_occ.pack_stack[g_occ.pack_sp++] = g_occ.cur_pack;
            } else if (pv == -2) {
                if (g_occ.pack_sp > 0) g_occ.cur_pack = g_occ.pack_stack[--g_occ.pack_sp];
                else g_occ.cur_pack = 0;
            } else if (pv == 0) {
                g_occ.cur_pack = 0;
            } else if (pv > 0 && pv <= 16) {
                g_occ.cur_pack = (u16)pv;
            }
            continue;
        }
        break;
    }
}

static bool is_type_start_tok(const OccTok *t) {
    u8 k = t->kind;
    if (k == TK_VOID || k == TK_CHAR || k == TK_SHORT || k == TK_INT_KW ||
        k == TK_LONG || k == TK_UNSIGNED || k == TK_SIGNED || k == TK_BOOL ||
        k == TK_FLOAT_KW || k == TK_DOUBLE || k == TK_CONST || k == TK_VOLATILE ||
        k == TK_RESTRICT || k == TK_STATIC || k == TK_EXTERN || k == TK_INLINE ||
        k == TK_NORETURN || k == TK_REGISTER || k == TK_THREAD_LOCAL ||
        k == TK_AUTO || k == TK_CONSTEXPR || k == TK_STRUCT || k == TK_UNION ||
        k == TK_ENUM || k == TK_ATOMIC || k == TK_BITINT || k == TK_ALIGNAS ||
        k == TK_TYPEOF || k == TK_TYPEOF_UNQUAL) {
        return true;
    }
    if (k == TK_IDENT && occ_find_typedef(occ_tok_str(t)) >= 0) return true;
    if (k == TK_LBRACK && t == occ_tok_cur() && occ_tok_peek(1)->kind == TK_LBRACK) return true;
    if (k == TK_ATTRIBUTE) return true;
    return false;
}

static bool is_type_start(u8 k) {
    if (k == occ_tok_cur()->kind) return is_type_start_tok(occ_tok_cur());
    if (k == occ_tok_peek(1)->kind) return is_type_start_tok(occ_tok_peek(1));
    return false;
}

/* Forward declarations */
static OccTypeId parse_expr(void);
static OccTypeId parse_assign(void);
static OccTypeId parse_tern(void);
static OccTypeId parse_unary(void);
static OccTypeId parse_specifiers(u8 *out_storage, u16 *out_align);
static OccTypeId parse_declarator(OccTypeId base, char *out_name, OccTypeId *out_var_ty);
static OccTypeId parse_type_name(void);
static i64       eval_const_expr(OccTypeId *out_ty);
static void      parse_stmt(void);
static void      parse_block(bool is_func_body);
static void      parse_local_decl(void);
static void      parse_top(void);
static void      emit_defers_down_to(i32 target_scope);

/* ==================== Compile-Time Constant Expression Evaluator ==================== */

static i64 ce_tern(OccTypeId *ot);

static i64 ce_primary(OccTypeId *ot) {
    OccTok *t = occ_tok_cur();
    if (t->kind == TK_INT) {
        g_occ.tok_pos++;
        if (ot) *ot = (t->flags & TKF_UNSIGNED) ? TYID_ULONG : TYID_LONG;
        return (i64)t->val;
    }
    if (t->kind == TK_TRUE)    { g_occ.tok_pos++; if (ot) *ot = TYID_BOOL; return 1; }
    if (t->kind == TK_FALSE)   { g_occ.tok_pos++; if (ot) *ot = TYID_BOOL; return 0; }
    if (t->kind == TK_NULLPTR) { g_occ.tok_pos++; if (ot) *ot = TYID_NULLPTR; return 0; }
    if (t->kind == TK_LPAREN) {
        g_occ.tok_pos++;
        i64 v = ce_tern(ot);
        occ_tok_expect(TK_RPAREN, "expected ')' in constant expression");
        return v;
    }
    if (t->kind == TK_SIZEOF) {
        g_occ.tok_pos++;
        bool par = occ_tok_match(TK_LPAREN);
        u32 sz = 8;
        if (par && is_type_start(occ_tok_cur()->kind)) {
            OccTypeId st = parse_type_name();
            sz = occ_ty_size(st);
        } else if (occ_tok_cur()->kind == TK_IDENT) {
            const char *nm = occ_tok_str(occ_tok_cur());
            i32 li = occ_find_local(nm);
            i32 gi = (li < 0) ? occ_find_global(nm) : -1;
            if (li >= 0) { sz = occ_ty_size(g_occ.locals[li].ty); g_occ.tok_pos++; }
            else if (gi >= 0) { sz = occ_ty_size(g_occ.globals[gi].ty); g_occ.tok_pos++; }
            else {
                OccTypeId et = TYID_LONG;
                (void)(par ? ce_tern(&et) : ce_primary(&et));
                sz = occ_ty_size(et);
            }
        } else {
            OccTypeId et = TYID_LONG;
            (void)(par ? ce_tern(&et) : ce_primary(&et));
            sz = occ_ty_size(et);
        }
        if (par) occ_tok_expect(TK_RPAREN, "expected ')' after sizeof");
        if (ot) *ot = TYID_ULONG;
        return (i64)sz;
    }
    if (t->kind == TK_ALIGNOF) {
        g_occ.tok_pos++;
        bool par = occ_tok_match(TK_LPAREN);
        OccTypeId st = parse_type_name();
        if (par) occ_tok_expect(TK_RPAREN, "expected ')' after alignof");
        if (ot) *ot = TYID_ULONG;
        return (i64)occ_ty_align(st);
    }
    if (t->kind == TK_COUNTOF) {
        g_occ.tok_pos++;
        bool par = occ_tok_match(TK_LPAREN);
        OccTypeId at = TYID_VOID;
        if (par && is_type_start(occ_tok_cur()->kind)) {
            at = parse_type_name();
        } else if (occ_tok_cur()->kind == TK_IDENT) {
            const char *nm = occ_tok_str(occ_tok_cur());
            i32 li = occ_find_local(nm);
            i32 gi = (li < 0) ? occ_find_global(nm) : -1;
            if (li >= 0) { at = g_occ.locals[li].ty; g_occ.tok_pos++; }
            else if (gi >= 0) { at = g_occ.globals[gi].ty; g_occ.tok_pos++; }
            while (occ_tok_match(TK_LBRACK)) {
                (void)eval_const_expr(NULL);
                occ_tok_expect(TK_RBRACK, "expected ']'");
                at = occ_ty_deref(at);
            }
        }
        if (par) occ_tok_expect(TK_RPAREN, "expected ')' after _Countof");
        if (at >= g_occ.type_cnt || g_occ.types[at].kind != TYK_ARRAY) {
            occ_fail("_Countof operand must be an array", t->line);
            return 0;
        }
        if (ot) *ot = TYID_ULONG;
        return (i64)g_occ.types[at].arr_len;
    }
    if (t->kind == TK_OFFSETOF) {
        g_occ.tok_pos++;
        occ_tok_expect(TK_LPAREN, "expected '(' after offsetof");
        OccTypeId st = parse_type_name();
        occ_tok_expect(TK_COMMA, "expected ',' in offsetof");
        u32 total_off = 0;
        if (!occ_ty_is_agg(st)) {
            occ_fail("offsetof requires struct/union type", t->line);
        } else {
            OccTypeId cur_ty = st;
            for (;;) {
                if (occ_tok_cur()->kind != TK_IDENT) { occ_fail("expected field name in offsetof", occ_tok_cur()->line); break; }
                u32 foff = 0; OccField fld;
                if (!occ_find_field(g_occ.types[cur_ty].tag_idx, occ_tok_str(occ_tok_cur()), &foff, &fld)) {
                    occ_fail("unknown field in offsetof", occ_tok_cur()->line);
                    break;
                }
                total_off += foff;
                cur_ty = fld.ty;
                g_occ.tok_pos++;
                if (!occ_tok_match(TK_DOT)) break;
            }
        }
        occ_tok_expect(TK_RPAREN, "expected ')' after offsetof");
        if (ot) *ot = TYID_ULONG;
        return (i64)total_off;
    }
    if (t->kind == TK_IDENT) {
        const char *nm = occ_tok_str(t);
        i32 li = occ_find_local(nm);
        if (li >= 0 && g_occ.locals[li].is_const_val) {
            g_occ.tok_pos++;
            if (ot) *ot = g_occ.locals[li].ty;
            return g_occ.locals[li].const_ival;
        }
        i32 gi = occ_find_global(nm);
        if (gi >= 0 && g_occ.globals[gi].is_const_val) {
            g_occ.tok_pos++;
            if (ot) *ot = g_occ.globals[gi].ty;
            return g_occ.globals[gi].const_ival;
        }
    }
    occ_fail("expected constant expression", t->line);
    g_occ.tok_pos++;
    return 0;
}

static i64 ce_unary(OccTypeId *ot) {
    if (g_occ.depth > OCC_MAX_DEPTH) { occ_fail("constant expression too deep", occ_tok_cur()->line); return 0; }
    g_occ.depth++;
    i64 v = 0;
    if (occ_tok_match(TK_PLUS))       v = ce_unary(ot);
    else if (occ_tok_match(TK_MINUS)) v = (i64)(0ULL - (u64)ce_unary(ot));
    else if (occ_tok_match(TK_TILDE)) v = ~ce_unary(ot);
    else if (occ_tok_match(TK_BANG))  { v = !ce_unary(ot); if (ot) *ot = TYID_INT; }
    else if (occ_tok_cur()->kind == TK_LPAREN && is_type_start(occ_tok_peek(1)->kind)) {
        g_occ.tok_pos++;
        OccTypeId ct = parse_type_name();
        occ_tok_expect(TK_RPAREN, "expected ')' in constant cast");
        v = ce_unary(NULL);
        if (ot) *ot = ct;
        u32 sz = occ_ty_size(ct);
        bool uns = occ_ty_is_unsigned(ct);
        if (sz == 1) v = uns ? (i64)(u8)v : (i64)(i8)v;
        else if (sz == 2) v = uns ? (i64)(u16)v : (i64)(i16)v;
        else if (sz == 4) v = uns ? (i64)(u32)v : (i64)(i32)v;
    } else {
        v = ce_primary(ot);
    }
    g_occ.depth--;
    return v;
}

static i64 ce_mul(OccTypeId *ot) {
    i64 l = ce_unary(ot);
    for (;;) {
        u8 k = occ_tok_cur()->kind;
        if (k != TK_STAR && k != TK_SLASH && k != TK_PERCENT) break;
        u32 ln = occ_tok_cur()->line;
        g_occ.tok_pos++;
        i64 r = ce_unary(NULL);
        if (k == TK_STAR) l = (i64)((u64)l * (u64)r);
        else if (r == 0) { occ_fail("division by zero in constant expression", ln); return 0; }
        else if (k == TK_SLASH) l = (l == (-9223372036854775807LL - 1LL) && r == -1) ? l : (l / r);
        else l = (l == (-9223372036854775807LL - 1LL) && r == -1) ? 0 : (l % r);
    }
    return l;
}

static i64 ce_add(OccTypeId *ot) {
    i64 l = ce_mul(ot);
    for (;;) {
        u8 k = occ_tok_cur()->kind;
        if (k != TK_PLUS && k != TK_MINUS) break;
        g_occ.tok_pos++;
        i64 r = ce_mul(NULL);
        l = (k == TK_PLUS) ? (i64)((u64)l + (u64)r) : (i64)((u64)l - (u64)r);
    }
    return l;
}

static i64 ce_shift(OccTypeId *ot) {
    i64 l = ce_add(ot);
    for (;;) {
        u8 k = occ_tok_cur()->kind;
        if (k != TK_SHL && k != TK_SHR) break;
        g_occ.tok_pos++;
        i64 r = ce_add(NULL);
        u32 sh = (u32)(r & 63);
        l = (k == TK_SHL) ? (i64)((u64)l << sh) : (i64)((u64)l >> sh);
    }
    return l;
}

static i64 ce_rel(OccTypeId *ot) {
    i64 l = ce_shift(ot);
    for (;;) {
        u8 k = occ_tok_cur()->kind;
        if (k != TK_LT && k != TK_LE && k != TK_GT && k != TK_GE) break;
        g_occ.tok_pos++;
        i64 r = ce_shift(NULL);
        l = (k == TK_LT) ? (l < r) : (k == TK_LE ? (l <= r) : (k == TK_GT ? (l > r) : (l >= r)));
        if (ot) *ot = TYID_INT;
    }
    return l;
}

static i64 ce_eq(OccTypeId *ot) {
    i64 l = ce_rel(ot);
    for (;;) {
        u8 k = occ_tok_cur()->kind;
        if (k != TK_EQEQ && k != TK_NEQ) break;
        g_occ.tok_pos++;
        i64 r = ce_rel(NULL);
        l = (k == TK_EQEQ) ? (l == r) : (l != r);
        if (ot) *ot = TYID_INT;
    }
    return l;
}

static i64 ce_band(OccTypeId *ot) {
    i64 l = ce_eq(ot);
    while (occ_tok_match(TK_AMP)) l &= ce_eq(NULL);
    return l;
}
static i64 ce_bxor(OccTypeId *ot) {
    i64 l = ce_band(ot);
    while (occ_tok_match(TK_CARET)) l ^= ce_band(NULL);
    return l;
}
static i64 ce_bor(OccTypeId *ot) {
    i64 l = ce_bxor(ot);
    while (occ_tok_match(TK_PIPE)) l |= ce_bxor(NULL);
    return l;
}
static i64 ce_land(OccTypeId *ot) {
    i64 l = ce_bor(ot);
    while (occ_tok_match(TK_ANDAND)) { i64 r = ce_bor(NULL); l = (l != 0 && r != 0); if (ot) *ot = TYID_INT; }
    return l;
}
static i64 ce_lor(OccTypeId *ot) {
    i64 l = ce_land(ot);
    while (occ_tok_match(TK_OROR)) { i64 r = ce_land(NULL); l = (l != 0 || r != 0); if (ot) *ot = TYID_INT; }
    return l;
}
static i64 ce_tern(OccTypeId *ot) {
    i64 c = ce_lor(ot);
    if (occ_tok_match(TK_QMARK)) {
        i64 a = ce_tern(ot);
        occ_tok_expect(TK_COLON, "expected ':' in ternary");
        i64 b = ce_tern(NULL);
        return c ? a : b;
    }
    return c;
}
static i64 eval_const_expr(OccTypeId *out_ty) {
    return ce_tern(out_ty);
}

/* ==================== Static Assert ==================== */

static void parse_static_assert(void) {
    u32 ln = occ_tok_cur()->line;
    occ_tok_expect(TK_LPAREN, "expected '(' after static_assert");
    i64 v = eval_const_expr(NULL);
    char msg[96]; msg[0] = 0;
    if (occ_tok_match(TK_COMMA)) {
        if (occ_tok_cur()->kind == TK_STR) {
            psh_copy_lim(msg, occ_tok_str(occ_tok_cur()), sizeof(msg));
            g_occ.tok_pos++;
        }
    }
    occ_tok_expect(TK_RPAREN, "expected ')' after static_assert");
    occ_tok_match(TK_SEMI);
    if (!v && !g_occ.failed) {
        occ_fail(msg[0] ? msg : "static_assert failed", ln);
    }
}

/* ==================== Struct / Union / Enum / Type Parsing ==================== */

static OccTypeId parse_struct_or_union(bool is_union) {
    skip_attributes();
    char tname[OCC_NAME_MAX]; tname[0] = 0;
    if (occ_tok_cur()->kind == TK_IDENT) {
        psh_copy_lim(tname, occ_tok_str(occ_tok_cur()), sizeof(tname));
        g_occ.tok_pos++;
    }
    if (!occ_tok_match(TK_LBRACE)) {
        u16 ti = occ_add_or_get_tag(tname, is_union ? 1 : 0, 0);
        OccTypeId id = occ_ty_new(is_union ? TYK_UNION : TYK_STRUCT, 0);
        g_occ.types[id].tag_idx = ti;
        return id;
    }

    u16 ti = tname[0] ? occ_add_or_get_tag(tname, is_union ? 1 : 0, 0)
                      : occ_add_or_get_tag("", is_union ? 1 : 0, 0);
    OccTag *tg = &g_occ.tags[ti];
    tg->is_union = is_union ? 1 : 0;
    /* Buffer this tag's fields locally so nested struct/union definitions
     * never interleave with our contiguous [field_start, field_start+field_cnt) slice. */
    OccField local_f[32];
    u16 local_cnt = 0;

    while (!g_occ.failed && occ_tok_cur()->kind != TK_RBRACE && occ_tok_cur()->kind != TK_EOF) {
        u32 before = g_occ.tok_pos;
        skip_attributes();
        if (occ_tok_match(TK_STATIC_ASSERT)) { parse_static_assert(); continue; }
        u8 st = 0; u16 fal = 0;
        OccTypeId base = parse_specifiers(&st, &fal);
        if (occ_tok_match(TK_SEMI)) {
            /* Anonymous struct/union member */
            if (occ_ty_is_agg(base) && local_cnt < 32) {
                OccField *f = &local_f[local_cnt++];
                psh_memset(f, 0, sizeof(*f));
                f->ty = base;
                f->is_anon = 1;
            }
            continue;
        }
        do {
            char fname[OCC_NAME_MAX]; fname[0] = 0;
            OccTypeId fty = parse_declarator(base, fname, NULL);
            u8 bw = 0;
            if (occ_tok_match(TK_COLON)) {
                i64 wv = eval_const_expr(NULL);
                if (wv > 0 && wv <= 64) bw = (u8)wv;
            }
            skip_attributes();
            if (local_cnt < 32) {
                OccField *f = &local_f[local_cnt++];
                psh_memset(f, 0, sizeof(*f));
                psh_copy_lim(f->name, fname, OCC_NAME_MAX);
                f->ty = fty;
                f->bit_width = bw;
                if (!fname[0] && bw == 0 && occ_ty_is_agg(fty)) f->is_anon = 1;
            } else {
                occ_fail("too many struct/union fields", occ_tok_cur()->line);
                break;
            }
        } while (occ_tok_match(TK_COMMA));
        occ_tok_expect(TK_SEMI, "expected ';' after struct field");
        if (g_occ.tok_pos == before && !g_occ.failed) { occ_fail("unexpected token", occ_tok_cur()->line); break; }
    }
    occ_tok_expect(TK_RBRACE, "expected '}' after struct/union body");
    tg = &g_occ.tags[ti];
    if (g_occ.field_cnt + local_cnt > OCC_MAX_FIELDS) {
        occ_fail("field pool overflow", occ_tok_cur()->line);
        return TYID_INT;
    }
    tg->field_start = (u16)g_occ.field_cnt;
    tg->field_cnt = local_cnt;
    for (u16 i = 0; i < local_cnt; i++) {
        psh_memcpy(&g_occ.fields[g_occ.field_cnt++], &local_f[i], sizeof(OccField));
    }
    occ_layout_tag(ti);
    OccTypeId id = occ_ty_new(is_union ? TYK_UNION : TYK_STRUCT, 0);
    g_occ.types[id].tag_idx = ti;
    g_occ.types[id].size = tg->size;
    g_occ.types[id].align = tg->align;
    return id;
}

static OccTypeId parse_enum(void) {
    char tname[OCC_NAME_MAX]; tname[0] = 0;
    if (occ_tok_cur()->kind == TK_IDENT) {
        psh_copy_lim(tname, occ_tok_str(occ_tok_cur()), sizeof(tname));
        g_occ.tok_pos++;
    }
    OccTypeId base = TYID_INT;
    bool has_base = false;
    if (occ_tok_match(TK_COLON)) {
        /* C23 fixed underlying enum type: enum E : uint8_t { ... } */
        u8 st = 0; u16 al = 0;
        base = parse_specifiers(&st, &al);
        has_base = true;
    }
    u16 ti = occ_add_or_get_tag(tname, 0, 1);
    if (has_base) g_occ.tags[ti].enum_base = base;
    else base = g_occ.tags[ti].enum_base;

    if (occ_tok_match(TK_LBRACE)) {
        i64 val = 0;
        while (!g_occ.failed && occ_tok_cur()->kind == TK_IDENT) {
            char en[OCC_NAME_MAX];
            psh_copy_lim(en, occ_tok_str(occ_tok_cur()), sizeof(en));
            g_occ.tok_pos++;
            skip_attributes();
            if (occ_tok_match(TK_EQ)) val = eval_const_expr(NULL);
            i32 gid = occ_add_global(en, base);
            if (gid >= 0) {
                g_occ.globals[gid].is_const_val = 1;
                g_occ.globals[gid].const_ival = val;
            }
            val++;
            if (!occ_tok_match(TK_COMMA)) break;
        }
        occ_tok_expect(TK_RBRACE, "expected '}' after enum");
        g_occ.tags[ti].complete = 1;
    }
    OccTypeId id = occ_ty_new(TYK_ENUM, occ_ty_is_unsigned(base) ? TYF_UNSIGNED : 0);
    g_occ.types[id].tag_idx = ti;
    g_occ.types[id].size = occ_ty_size(base);
    g_occ.types[id].align = occ_ty_align(base);
    return id;
}

static OccTypeId parse_specifiers(u8 *out_storage, u16 *out_align) {
    if (out_storage) *out_storage = 0;
    if (out_align) *out_align = 0;
    bool got_base = false, is_uns = false, is_sgn = false;
    bool is_const = false, is_vol = false, is_rest = false, is_atom = false, is_ce = false;
    u8 base_k = TYK_INT;
    OccTypeId custom_ty = TYID_INT;

    for (;;) {
        skip_attributes();
        u8 k = occ_tok_cur()->kind;
        if (k == TK_STATIC)       { if (out_storage) *out_storage |= 1; g_occ.tok_pos++; continue; }
        if (k == TK_EXTERN)       { if (out_storage) *out_storage |= 2; g_occ.tok_pos++; continue; }
        if (k == TK_TYPEDEF)      { if (out_storage) *out_storage |= 4; g_occ.tok_pos++; continue; }
        if (k == TK_INLINE)       { if (out_storage) *out_storage |= 8; g_occ.tok_pos++; continue; }
        if (k == TK_NORETURN)     { if (out_storage) *out_storage |= 16; g_occ.tok_pos++; continue; }
        if (k == TK_THREAD_LOCAL) { if (out_storage) *out_storage |= 32; g_occ.tok_pos++; continue; }
        if (k == TK_REGISTER)     { g_occ.tok_pos++; continue; }
        if (k == TK_AUTO)         { if (out_storage) *out_storage |= 64; g_occ.tok_pos++; continue; }
        if (k == TK_CONSTEXPR)    { is_ce = true; is_const = true; if (out_storage) *out_storage |= 128; g_occ.tok_pos++; continue; }
        if (k == TK_CONST)        { is_const = true; g_occ.tok_pos++; continue; }
        if (k == TK_VOLATILE)     { is_vol = true; g_occ.tok_pos++; continue; }
        if (k == TK_RESTRICT)     { is_rest = true; g_occ.tok_pos++; continue; }
        if (k == TK_ALIGNAS) {
            g_occ.tok_pos++;
            occ_tok_expect(TK_LPAREN, "expected '(' after alignas");
            u16 al = is_type_start(occ_tok_cur()->kind) ? occ_ty_align(parse_type_name()) : (u16)eval_const_expr(NULL);
            occ_tok_expect(TK_RPAREN, "expected ')' after alignas");
            if (out_align && al > *out_align) *out_align = al;
            continue;
        }
        if (k == TK_ATOMIC) {
            g_occ.tok_pos++;
            is_atom = true;
            if (occ_tok_match(TK_LPAREN)) {
                custom_ty = parse_type_name();
                occ_tok_expect(TK_RPAREN, "expected ')' after _Atomic");
                got_base = true;
                base_k = 255;
            }
            continue;
        }
        if (k == TK_BITINT) {
            g_occ.tok_pos++;
            occ_tok_expect(TK_LPAREN, "expected '(' after _BitInt");
            i64 bits = eval_const_expr(NULL);
            occ_tok_expect(TK_RPAREN, "expected ')' after _BitInt width");
            custom_ty = occ_ty_bitint((u16)(bits > 0 && bits <= 64 ? bits : 32), is_uns);
            got_base = true; base_k = 255;
            continue;
        }
        if (k == TK_TYPEOF || k == TK_TYPEOF_UNQUAL) {
            bool unq = (k == TK_TYPEOF_UNQUAL);
            g_occ.tok_pos++;
            occ_tok_expect(TK_LPAREN, "expected '(' after typeof");
            if (is_type_start(occ_tok_cur()->kind)) {
                custom_ty = parse_type_name();
            } else {
                u32 st = g_occ.text_len, sp = g_occ.patch_cnt, sd = g_occ.data_len, ss = g_occ.peep_saved;
                bool sf = g_occ.failed;
                g_occ.in_sizeof_eval = true;
                custom_ty = parse_expr();
                g_occ.in_sizeof_eval = false;
                g_occ.text_len = st; g_occ.patch_cnt = sp; g_occ.data_len = sd; g_occ.peep_saved = ss; g_occ.failed = sf;
                occ_peep_barrier();
            }
            occ_tok_expect(TK_RPAREN, "expected ')' after typeof");
            if (unq) custom_ty = occ_ty_unqual(custom_ty);
            got_base = true; base_k = 255;
            continue;
        }
        if (k == TK_STRUCT)   { g_occ.tok_pos++; custom_ty = parse_struct_or_union(false); got_base = true; base_k = 255; continue; }
        if (k == TK_UNION)    { g_occ.tok_pos++; custom_ty = parse_struct_or_union(true);  got_base = true; base_k = 255; continue; }
        if (k == TK_ENUM)     { g_occ.tok_pos++; custom_ty = parse_enum(); got_base = true; base_k = 255; continue; }
        if (k == TK_UNSIGNED) { is_uns = true; g_occ.tok_pos++; continue; }
        if (k == TK_SIGNED)   { is_sgn = true; g_occ.tok_pos++; continue; }
        if (k == TK_VOID)     { base_k = TYK_VOID; got_base = true; g_occ.tok_pos++; continue; }
        if (k == TK_BOOL)     { base_k = TYK_BOOL; got_base = true; g_occ.tok_pos++; continue; }
        if (k == TK_CHAR)     { base_k = TYK_CHAR; got_base = true; g_occ.tok_pos++; continue; }
        if (k == TK_SHORT)    { base_k = TYK_SHORT; got_base = true; g_occ.tok_pos++; continue; }
        if (k == TK_INT_KW)   { if (!got_base) base_k = TYK_INT; got_base = true; g_occ.tok_pos++; continue; }
        if (k == TK_LONG)     { if (base_k != TYK_DOUBLE) base_k = TYK_LONG; got_base = true; g_occ.tok_pos++; continue; }
        if (k == TK_FLOAT_KW) { if (!g_occ.in_runtime_compile) g_occ.uses_fp = true; base_k = TYK_FLOAT; got_base = true; g_occ.tok_pos++; continue; }
        if (k == TK_DOUBLE)   { if (!g_occ.in_runtime_compile) g_occ.uses_fp = true; base_k = TYK_DOUBLE; got_base = true; g_occ.tok_pos++; continue; }
        if (!got_base && k == TK_IDENT) {
            i32 td = occ_find_typedef(occ_tok_str(occ_tok_cur()));
            if (td >= 0) {
                custom_ty = g_occ.typedefs[td].ty;
                got_base = true; base_k = 255;
                g_occ.tok_pos++;
                continue;
            }
        }
        break;
    }

    OccTypeId ty;
    if (base_k == 255) {
        ty = custom_ty;
        if (is_uns && g_occ.types[ty].kind == TYK_BITINT) {
            ty = occ_ty_with_flags(ty, TYF_UNSIGNED);
        }
    } else if (base_k == TYK_VOID)   ty = TYID_VOID;
    else if (base_k == TYK_BOOL)     ty = TYID_BOOL;
    else if (base_k == TYK_CHAR)     ty = is_uns ? TYID_UCHAR : TYID_SCHAR;
    else if (base_k == TYK_SHORT)    ty = is_uns ? TYID_USHORT : TYID_SHORT;
    else if (base_k == TYK_INT)      ty = is_uns ? TYID_UINT : TYID_INT;
    else if (base_k == TYK_LONG)     ty = is_uns ? TYID_ULONG : TYID_LONG;
    else if (base_k == TYK_FLOAT)    ty = TYID_FLOAT;
    else if (base_k == TYK_DOUBLE)   ty = TYID_DOUBLE;
    else ty = TYID_INT;

    (void)is_sgn;
    u8 fl = 0;
    if (is_const) fl |= TYF_CONST;
    if (is_vol)   fl |= TYF_VOLATILE;
    if (is_rest)  fl |= TYF_RESTRICT;
    if (is_atom)  fl |= TYF_ATOMIC;
    if (is_ce)    fl |= TYF_CONSTEXPR;
    if (fl) ty = occ_ty_with_flags(ty, fl);
    return ty;
}

/* Parse pointer stars + qualifiers */
static OccTypeId parse_ptrs(OccTypeId base) {
    while (occ_tok_match(TK_STAR)) {
        u8 fl = 0;
        for (;;) {
            skip_attributes();
            u8 k = occ_tok_cur()->kind;
            if (k == TK_CONST)         { fl |= TYF_CONST; g_occ.tok_pos++; }
            else if (k == TK_VOLATILE) { fl |= TYF_VOLATILE; g_occ.tok_pos++; }
            else if (k == TK_RESTRICT) { fl |= TYF_RESTRICT; g_occ.tok_pos++; }
            else if (k == TK_ATOMIC)   { fl |= TYF_ATOMIC; g_occ.tok_pos++; }
            else break;
        }
        base = occ_ty_ptr(base);
        if (fl) base = occ_ty_with_flags(base, fl);
    }
    return base;
}

/* Recursive-descent C declarator suffix parser (handles arrays, multi-dim, fn params) */
static OccTypeId parse_declarator_suffix(OccTypeId base, bool is_local_vla_ok, bool allow_fn_suffix) {
    if (g_occ.depth > OCC_MAX_DEPTH) {
        occ_fail("declaration nesting too deep", occ_tok_cur()->line);
        return base;
    }
    g_occ.depth++;
    OccTypeId res = base;
    if (occ_tok_match(TK_LBRACK)) {
        /* C99/C11 array qualifiers [static const N] */
        while (occ_tok_cur()->kind == TK_STATIC || occ_tok_cur()->kind == TK_CONST ||
               occ_tok_cur()->kind == TK_RESTRICT || occ_tok_cur()->kind == TK_VOLATILE) {
            g_occ.tok_pos++;
        }
        if (occ_tok_match(TK_RBRACK)) {
            OccTypeId inner = parse_declarator_suffix(base, is_local_vla_ok, allow_fn_suffix);
            res = occ_ty_array(inner, 0);
            g_occ.depth--;
            return res;
        }
        if (occ_tok_match(TK_STAR) && occ_tok_match(TK_RBRACK)) {
            OccTypeId inner = parse_declarator_suffix(base, is_local_vla_ok, allow_fn_suffix);
            res = occ_ty_ptr(inner);
            g_occ.depth--;
            return res;
        }
        /* Try constant expression first; if it fails inside local scope, treat as VLA */
        u32 sp = g_occ.tok_pos;
        bool sf = g_occ.failed;
        char serr[160]; psh_copy_lim(serr, g_occ.err, sizeof(serr));
        i64 alen = eval_const_expr(NULL);
        if (!g_occ.failed && occ_tok_match(TK_RBRACK)) {
            OccTypeId inner = parse_declarator_suffix(base, is_local_vla_ok, allow_fn_suffix);
            res = occ_ty_array(inner, alen > 0 ? (i32)alen : 1);
            g_occ.depth--;
            return res;
        }
        if (is_local_vla_ok) {
            g_occ.tok_pos = sp;
            g_occ.failed = sf;
            psh_copy_lim(g_occ.err, serr, sizeof(g_occ.err));
            /* Skip VLA expression tokens for type-only pass; caller records start pos */
            i32 bd = 1;
            while (bd > 0 && occ_tok_cur()->kind != TK_EOF) {
                u8 k = occ_tok_cur()->kind;
                g_occ.tok_pos++;
                if (k == TK_LBRACK) bd++;
                else if (k == TK_RBRACK) bd--;
            }
            OccTypeId inner = parse_declarator_suffix(base, is_local_vla_ok, allow_fn_suffix);
            res = occ_ty_vla(inner);
            g_occ.depth--;
            return res;
        }
        occ_tok_expect(TK_RBRACK, "expected ']'");
        res = occ_ty_array(base, 1);
        g_occ.depth--;
        return res;
    }
    if (allow_fn_suffix && occ_tok_match(TK_LPAREN)) {
        OccTypeId ptys[OCC_MAX_FSIG_PARAMS];
        u8 np = 0;
        bool is_var = false;
        if (occ_tok_cur()->kind != TK_RPAREN) {
            if (occ_tok_cur()->kind == TK_VOID && occ_tok_peek(1)->kind == TK_RPAREN) {
                g_occ.tok_pos++;
            } else {
                for (;;) {
                    if (occ_tok_match(TK_ELLIPSIS)) { is_var = true; break; }
                    u8 st = 0; u16 al = 0;
                    OccTypeId pb = parse_specifiers(&st, &al);
                    char pn[OCC_NAME_MAX]; pn[0] = 0;
                    OccTypeId pt = parse_declarator(pb, pn, NULL);
                    pt = occ_ty_decay(pt);
                    if (np < OCC_MAX_FSIG_PARAMS) ptys[np++] = pt;
                    if (!occ_tok_match(TK_COMMA)) break;
                }
            }
        }
        occ_tok_expect(TK_RPAREN, "expected ')' in function declarator");
        res = occ_ty_func(base, ptys, np, is_var);
        g_occ.depth--;
        return res;
    }
    g_occ.depth--;
    return res;
}

static OccTypeId parse_declarator(OccTypeId base, char *out_name, OccTypeId *out_var_ty) {
    (void)out_var_ty;
    if (g_occ.depth > OCC_MAX_DEPTH) {
        occ_fail("declaration nesting too deep", occ_tok_cur()->line);
        return base;
    }
    g_occ.depth++;
    base = parse_ptrs(base);
    if (occ_tok_cur()->kind == TK_LPAREN &&
        (occ_tok_peek(1)->kind == TK_STAR || occ_tok_peek(1)->kind == TK_LPAREN ||
         (occ_tok_peek(1)->kind == TK_IDENT && occ_tok_peek(2)->kind == TK_RPAREN))) {
        /* Grouped declarator like int (*fp)(int, int) or int (*p)[4] */
        occ_tok_match(TK_LPAREN);
        OccTypeId stub = TYID_VOID;
        u32 inner_pos = g_occ.tok_pos;
        /* Skip to matching ')' to parse outer suffix first */
        i32 d = 1;
        while (d > 0 && occ_tok_cur()->kind != TK_EOF) {
            u8 k = occ_tok_cur()->kind;
            g_occ.tok_pos++;
            if (k == TK_LPAREN) d++;
            else if (k == TK_RPAREN) d--;
        }
        OccTypeId outer = parse_declarator_suffix(base, false, true);
        u32 after_pos = g_occ.tok_pos;
        g_occ.tok_pos = inner_pos;
        OccTypeId res = parse_declarator(outer, out_name, NULL);
        occ_tok_match(TK_RPAREN);
        g_occ.tok_pos = after_pos;
        (void)stub;
        g_occ.depth--;
        return res;
    }
    if (occ_tok_cur()->kind == TK_IDENT) {
        if (out_name) psh_copy_lim(out_name, occ_tok_str(occ_tok_cur()), OCC_NAME_MAX);
        g_occ.tok_pos++;
    }
    skip_attributes();
    OccTypeId res = parse_declarator_suffix(base, g_occ.cur_scope > 0, true);
    g_occ.depth--;
    return res;
}

static OccTypeId parse_type_name(void) {
    u8 st = 0; u16 al = 0;
    OccTypeId b = parse_specifiers(&st, &al);
    b = parse_ptrs(b);
    if (occ_tok_cur()->kind == TK_LPAREN &&
        (occ_tok_peek(1)->kind == TK_STAR || occ_tok_peek(1)->kind == TK_LPAREN)) {
        return parse_declarator(b, NULL, NULL);
    }
    return parse_declarator_suffix(b, false, false);
}

/* ==================== Expression Parser & Codegen ==================== */

static void emit_addr_local(i32 disp) { occ_emit_lea_rbp(disp); }

static void emit_value_as_rax(OccTypeId ty) {
    if (g_occ.last_in_xmm) {
        occ_emit_convert(ty, TYID_LONG);
        g_occ.last_in_xmm = false;
    }
}

static bool parse_lvalue(OccTypeId *out_ty) {
    g_occ.last_bf_width = 0;
    g_occ.last_is_func = false;
    g_occ.last_in_xmm = false;
    if (g_occ.depth > OCC_MAX_DEPTH) { occ_fail("nesting too deep", occ_tok_cur()->line); return false; }

    OccTypeId ty = TYID_LONG;
    bool got = false;
    if (occ_tok_cur()->kind == TK_IDENT) {
        const char *nm = occ_tok_str(occ_tok_cur());
        i32 li = occ_find_local(nm);
        if (li >= 0) {
            g_occ.tok_pos++;
            OccLocal *lv = &g_occ.locals[li];
            if (lv->is_static) occ_emit_mov_rax_imm(lv->static_va);
            else if (lv->is_vla) {
                emit_addr_local(lv->rbp_off);
                occ_emit_load(TYID_VOID_PTR);
            } else {
                emit_addr_local(lv->rbp_off);
            }
            ty = lv->ty;
            got = true;
        } else {
            i32 gi = occ_find_global(nm);
            if (gi >= 0 && !g_occ.globals[gi].is_const_val) {
                g_occ.tok_pos++;
                occ_emit_mov_rax_imm(g_occ.globals[gi].va);
                ty = g_occ.globals[gi].ty;
                got = true;
            }
        }
    } else if (occ_tok_match(TK_STAR)) {
        ty = parse_unary();
        emit_value_as_rax(ty);
        ty = occ_ty_deref(ty);
        got = true;
    } else if (occ_tok_match(TK_LPAREN)) {
        got = parse_lvalue(&ty);
        if (!got || !occ_tok_match(TK_RPAREN)) return false;
    }
    if (!got) return false;

    /* Chained postfix lvalue navigation: [idx], .field, ->field */
    for (;;) {
        if (occ_tok_match(TK_LBRACK)) {
            if (!occ_ty_is_array(ty)) occ_emit_load(ty);
            OccTypeId elem = occ_ty_deref(ty);
            occ_emit_push_rax();
            OccTypeId it = parse_expr();
            emit_value_as_rax(it);
            occ_tok_expect(TK_RBRACK, "expected ']'");
            u32 es = occ_ty_elem_size(elem);
            if (es > 1) {
                occ_emit_u8(0x48); occ_emit_u8(0x69); occ_emit_u8(0xC0); occ_emit_i32((i32)es);
            }
            occ_emit_pop_rcx();
            occ_emit_u8(0x48); occ_emit_u8(0x01); occ_emit_u8(0xC8);
            ty = elem;
            g_occ.last_bf_width = 0;
        } else if (occ_tok_match(TK_DOT)) {
            if (!occ_ty_is_agg(ty)) { occ_fail("member access on non-struct/union", occ_tok_cur()->line); return false; }
            u32 foff = 0; OccField fld;
            if (occ_tok_cur()->kind != TK_IDENT ||
                !occ_find_field(g_occ.types[ty].tag_idx, occ_tok_str(occ_tok_cur()), &foff, &fld)) {
                occ_fail("unknown struct/union member", occ_tok_cur()->line);
                return false;
            }
            g_occ.tok_pos++;
            if (foff > 0) {
                occ_emit_u8(0x48); occ_emit_u8(0x05); occ_emit_i32((i32)foff); /* add rax, foff */
            }
            ty = fld.ty;
            g_occ.last_bf_off = fld.bit_off;
            g_occ.last_bf_width = fld.bit_width;
        } else if (occ_tok_match(TK_ARROW)) {
            if (!occ_ty_is_array(ty)) occ_emit_load(ty);
            OccTypeId st = occ_ty_deref(ty);
            if (!occ_ty_is_agg(st)) { occ_fail("arrow on non-struct pointer", occ_tok_cur()->line); return false; }
            u32 foff = 0; OccField fld;
            if (occ_tok_cur()->kind != TK_IDENT ||
                !occ_find_field(g_occ.types[st].tag_idx, occ_tok_str(occ_tok_cur()), &foff, &fld)) {
                occ_fail("unknown struct/union member", occ_tok_cur()->line);
                return false;
            }
            g_occ.tok_pos++;
            if (foff > 0) {
                occ_emit_u8(0x48); occ_emit_u8(0x05); occ_emit_i32((i32)foff);
            }
            ty = fld.ty;
            g_occ.last_bf_off = fld.bit_off;
            g_occ.last_bf_width = fld.bit_width;
        } else break;
    }

    *out_ty = ty;
    return true;
}

static void emit_init_obj(OccTypeId ty, i32 base_rbp, u64 static_va, bool is_static);

static OccTypeId parse_generic(void) {
    occ_tok_expect(TK_LPAREN, "expected '(' after _Generic");
    /* Determine controlling expression type without emitting code */
    u32 st = g_occ.text_len, sp = g_occ.patch_cnt, sd = g_occ.data_len, ss = g_occ.peep_saved;
    bool sf = g_occ.failed;
    g_occ.in_sizeof_eval = true;
    OccTypeId ctrl = parse_assign();
    g_occ.in_sizeof_eval = false;
    g_occ.text_len = st; g_occ.patch_cnt = sp; g_occ.data_len = sd; g_occ.peep_saved = ss; g_occ.failed = sf;
    occ_peep_barrier();
    ctrl = occ_ty_decay(occ_ty_unqual(ctrl));

    u32 match_pos = 0, default_pos = 0;
    while (occ_tok_match(TK_COMMA) && !g_occ.failed) {
        if (occ_tok_match(TK_DEFAULT)) {
            occ_tok_expect(TK_COLON, "expected ':' after default");
            default_pos = g_occ.tok_pos;
        } else {
            OccTypeId cand = occ_ty_unqual(parse_type_name());
            occ_tok_expect(TK_COLON, "expected ':' in _Generic association");
            if (match_pos == 0 && occ_ty_compatible(ctrl, cand)) match_pos = g_occ.tok_pos;
        }
        /* Skip branch expression tokens respecting balanced parens */
        i32 d = 0;
        while (occ_tok_cur()->kind != TK_EOF) {
            u8 k = occ_tok_cur()->kind;
            if (d == 0 && (k == TK_COMMA || k == TK_RPAREN)) break;
            if (k == TK_LPAREN || k == TK_LBRACK || k == TK_LBRACE) d++;
            else if (k == TK_RPAREN || k == TK_RBRACK || k == TK_RBRACE) d--;
            g_occ.tok_pos++;
        }
    }
    u32 end_pos = g_occ.tok_pos;
    occ_tok_expect(TK_RPAREN, "expected ')' after _Generic");
    end_pos = g_occ.tok_pos;

    u32 chosen = match_pos ? match_pos : default_pos;
    if (!chosen) {
        occ_fail("_Generic controlling expression has no matching association", occ_tok_cur()->line);
        return TYID_INT;
    }
    g_occ.tok_pos = chosen;
    OccTypeId rt = parse_assign();
    g_occ.tok_pos = end_pos;
    return rt;
}

static OccTypeId parse_call_args(bool is_indirect, const char *fname, OccTypeId fn_sig_ty) {
    /* For indirect call, callee address is already on stack */
    u32 gp_args = 0, fp_args = 0;
    u8 is_fp_arg[14];
    OccTypeId arg_tys[14];
    u32 nargs = 0;
    bool is_var = false;
    OccTypeId ret_ty = TYID_INT;
    const OccFuncSig *fsig = NULL;

    if (fn_sig_ty < g_occ.type_cnt && g_occ.types[fn_sig_ty].kind == TYK_PTR) {
        fn_sig_ty = g_occ.types[fn_sig_ty].elem_ty;
    }
    if (fn_sig_ty < g_occ.type_cnt && g_occ.types[fn_sig_ty].kind == TYK_FUNC &&
        g_occ.types[fn_sig_ty].tag_idx < g_occ.fsig_cnt) {
        fsig = &g_occ.fsigs[g_occ.types[fn_sig_ty].tag_idx];
        ret_ty = fsig->ret_ty;
        is_var = fsig->is_variadic != 0;
    } else if (!is_indirect && fname) {
        i32 fid = occ_find_func(fname);
        if (fid >= 0) {
            ret_ty = g_occ.funcs[fid].ret_ty;
            is_var = g_occ.funcs[fid].is_variadic != 0;
            u16 si = g_occ.funcs[fid].sig_idx;
            if (si > 0 && si <= g_occ.fsig_cnt) fsig = &g_occ.fsigs[si - 1];
        }
    }

    bool has_sret = occ_ty_is_agg(ret_ty);
    if (has_sret) {
        u32 ssz = occ_ty_size(ret_ty);
        u16 sal = occ_ty_align(ret_ty);
        if (ssz < 8) ssz = 8;
        if (sal < 8) sal = 8;
        while (((u32)g_occ.stack_bytes % sal) != 0) g_occ.stack_bytes++;
        g_occ.stack_bytes += (i32)ssz;
        if (!g_occ.in_sizeof_eval && g_occ.stack_bytes > g_occ.max_stack_bytes) {
            g_occ.max_stack_bytes = g_occ.stack_bytes;
        }
        i32 sret_disp = -g_occ.stack_bytes;
        occ_emit_lea_rbp(sret_disp);
        occ_emit_push_rax();
        is_fp_arg[0] = 0;
        arg_tys[0] = TYID_VOID_PTR;
        gp_args = 1;
        nargs = 1;
    }

    if (occ_tok_cur()->kind != TK_RPAREN) {
        for (;;) {
            if (nargs >= (has_sret ? 13U : 12U)) { occ_fail("too many call args (max 12)", occ_tok_cur()->line); break; }
            u32 user_idx = nargs - (has_sret ? 1U : 0U);
            OccTypeId at = parse_assign();
            if (fsig && user_idx < fsig->nparams) {
                OccTypeId pt = fsig->param_tys[user_idx];
                if (!occ_ty_is_agg(pt)) {
                    occ_emit_convert(at, pt);
                    at = pt;
                    g_occ.last_in_xmm = occ_ty_is_fp(pt);
                }
            } else if (is_var && occ_ty_is_fp(at) && g_occ.types[at].kind == TYK_FLOAT) {
                occ_emit_convert(at, TYID_DOUBLE);
                at = TYID_DOUBLE;
                g_occ.last_in_xmm = true;
            }
            if (occ_ty_is_fp(at)) {
                is_fp_arg[nargs] = 1;
                fp_args++;
                occ_emit_push_xmm0();
            } else {
                is_fp_arg[nargs] = 0;
                gp_args++;
                occ_emit_push_rax();
            }
            arg_tys[nargs++] = at;
            if (!occ_tok_match(TK_COMMA)) break;
        }
    }
    occ_tok_expect(TK_RPAREN, "expected ')' after arguments");

    /* Pop into SysV registers in reverse order (or spill overflow args to stack) */
    u32 ovf_gp = gp_args > 6 ? gp_args - 6 : 0;
    u32 ovf_fp = fp_args > 8 ? fp_args - 8 : 0;
    u32 ovf_cnt = ovf_gp + ovf_fp;

    if (ovf_cnt == 0) {
        i32 gp_i = (i32)gp_args - 1;
        i32 fp_i = (i32)fp_args - 1;
        for (i32 i = (i32)nargs - 1; i >= 0; i--) {
            if (is_fp_arg[i]) {
                occ_emit_pop_rax(); /* pop into rax, move to xmm{fp_i} */
                if (fp_i >= 0 && fp_i < 8) {
                    bool f32 = (g_occ.types[arg_tys[i]].kind == TYK_FLOAT);
                    if (f32) {
                        occ_emit_u8(0x66); occ_emit_u8(0x0F); occ_emit_u8(0x6E);
                        occ_emit_u8((u8)(0xC0 | (fp_i << 3))); /* movd xmmN, eax */
                    } else {
                        occ_emit_u8(0x66); occ_emit_u8(0x48); occ_emit_u8(0x0F); occ_emit_u8(0x6E);
                        occ_emit_u8((u8)(0xC0 | (fp_i << 3))); /* movq xmmN, rax */
                    }
                }
                fp_i--;
            } else {
                switch (gp_i) {
                case 0: occ_emit_u8(0x5F); break;
                case 1: occ_emit_u8(0x5E); break;
                case 2: occ_emit_u8(0x5A); break;
                case 3: occ_emit_u8(0x59); break;
                case 4: occ_emit_u8(0x41); occ_emit_u8(0x58); break;
                case 5: occ_emit_u8(0x41); occ_emit_u8(0x59); break;
                default: occ_emit_u8(0x58); break;
                }
                g_occ.eval_sp_delta -= 8;
                gp_i--;
            }
        }
        if (is_indirect) {
            occ_emit_u8(0x41); occ_emit_u8(0x5B); /* pop r11 (callee addr) */
            g_occ.eval_sp_delta -= 8;
        }
        if (is_var || fp_args > 0) {
            occ_emit_u8(0xB0); occ_emit_u8((u8)(fp_args > 8 ? 8 : fp_args));
        }
        i32 pad = 0;
        occ_emit_align_call(&pad);
        if (is_indirect) {
            occ_emit_u8(0x41); occ_emit_u8(0xFF); occ_emit_u8(0xD3); /* call r11 */
        } else {
            occ_emit_call_func(fname);
        }
        occ_emit_unalign_call(pad);
    } else {
        /* SysV stack overflow path (>6 GP or >8 FP args) */
        occ_peep_barrier();
        i32 pad_bytes = (((g_occ.eval_sp_delta + (i32)ovf_cnt * 8) & 15) != 0) ? 8 : 0;
        i32 extra = pad_bytes;
        if (pad_bytes > 0) {
            occ_emit_u8(0x48); occ_emit_u8(0x83); occ_emit_u8(0xEC); occ_emit_u8((u8)pad_bytes);
        }
        /* Push overflow args right-to-left so arg[first_ovf] ends up at [rsp+0] */
        i32 gp_i = (i32)gp_args - 1;
        i32 fp_i = (i32)fp_args - 1;
        for (i32 i = (i32)nargs - 1; i >= 0; i--) {
            bool is_ovf = is_fp_arg[i] ? (fp_i >= 8) : (gp_i >= 6);
            if (is_ovf) {
                i32 src_off = (i32)(nargs - 1U - (u32)i) * 8 + extra;
                occ_emit_u8(0x48); occ_emit_u8(0x8B); occ_emit_u8(0x84); occ_emit_u8(0x24);
                occ_emit_i32(src_off); /* mov rax, [rsp + src_off] */
                occ_emit_u8(0x50);     /* push rax */
                extra += 8;
            }
            if (is_fp_arg[i]) fp_i--; else gp_i--;
        }
        if (is_indirect) {
            i32 coff = (i32)nargs * 8 + extra;
            occ_emit_u8(0x4C); occ_emit_u8(0x8B); occ_emit_u8(0x9C); occ_emit_u8(0x24);
            occ_emit_i32(coff); /* mov r11, [rsp + coff] */
        }
        /* Load register args from saved area without popping */
        gp_i = (i32)gp_args - 1;
        fp_i = (i32)fp_args - 1;
        for (i32 i = (i32)nargs - 1; i >= 0; i--) {
            i32 src_off = (i32)(nargs - 1U - (u32)i) * 8 + extra;
            if (is_fp_arg[i]) {
                if (fp_i >= 0 && fp_i < 8) {
                    occ_emit_u8(0x48); occ_emit_u8(0x8B); occ_emit_u8(0x84); occ_emit_u8(0x24);
                    occ_emit_i32(src_off);
                    bool f32 = (g_occ.types[arg_tys[i]].kind == TYK_FLOAT);
                    if (f32) {
                        occ_emit_u8(0x66); occ_emit_u8(0x0F); occ_emit_u8(0x6E);
                        occ_emit_u8((u8)(0xC0 | (fp_i << 3)));
                    } else {
                        occ_emit_u8(0x66); occ_emit_u8(0x48); occ_emit_u8(0x0F); occ_emit_u8(0x6E);
                        occ_emit_u8((u8)(0xC0 | (fp_i << 3)));
                    }
                }
                fp_i--;
            } else {
                if (gp_i >= 0 && gp_i < 6) {
                    switch (gp_i) {
                    case 0: occ_emit_u8(0x48); occ_emit_u8(0x8B); occ_emit_u8(0xBC); break; /* rdi */
                    case 1: occ_emit_u8(0x48); occ_emit_u8(0x8B); occ_emit_u8(0xB4); break; /* rsi */
                    case 2: occ_emit_u8(0x48); occ_emit_u8(0x8B); occ_emit_u8(0x94); break; /* rdx */
                    case 3: occ_emit_u8(0x48); occ_emit_u8(0x8B); occ_emit_u8(0x8C); break; /* rcx */
                    case 4: occ_emit_u8(0x4C); occ_emit_u8(0x8B); occ_emit_u8(0x84); break; /* r8  */
                    case 5: occ_emit_u8(0x4C); occ_emit_u8(0x8B); occ_emit_u8(0x8C); break; /* r9  */
                    }
                    occ_emit_u8(0x24); occ_emit_i32(src_off);
                }
                gp_i--;
            }
        }
        if (is_var || fp_args > 0) {
            occ_emit_u8(0xB0); occ_emit_u8((u8)(fp_args > 8 ? 8 : fp_args));
        }
        if (is_indirect) {
            occ_emit_u8(0x41); occ_emit_u8(0xFF); occ_emit_u8(0xD3); /* call r11 */
        } else {
            occ_emit_call_func(fname);
        }
        i32 orig_slots = (i32)(nargs + (is_indirect ? 1U : 0U)) * 8;
        occ_emit_u8(0x48); occ_emit_u8(0x81); occ_emit_u8(0xC4);
        occ_emit_i32(orig_slots + extra); /* add rsp, orig_slots + extra */
        g_occ.eval_sp_delta -= orig_slots;
    }
    g_occ.last_in_xmm = occ_ty_is_fp(ret_ty);
    return ret_ty;
}

static OccTypeId parse_atomic_or_ckd_builtin(u8 kw) {
    occ_tok_expect(TK_LPAREN, "expected '(' after builtin");
    if (kw == TK_CKD_ADD || kw == TK_CKD_SUB || kw == TK_CKD_MUL) {
        /* ckd_op(T *res, a, b) -> bool overflow */
        OccTypeId ptr_t = parse_assign();
        emit_value_as_rax(ptr_t);
        occ_emit_push_rax();
        occ_tok_expect(TK_COMMA, "expected ',' in ckd_*");
        OccTypeId at = parse_assign(); emit_value_as_rax(at); occ_emit_push_rax();
        occ_tok_expect(TK_COMMA, "expected ',' in ckd_*");
        OccTypeId bt = parse_assign(); emit_value_as_rax(bt);
        occ_emit_u8(0x48); occ_emit_u8(0x89); occ_emit_u8(0xC1); /* rcx = b */
        occ_emit_pop_rax(); /* a */
        OccTypeId res_t = occ_ty_deref(ptr_t);
        bool uns = occ_ty_is_unsigned(res_t);
        if (kw == TK_CKD_ADD) { occ_emit_u8(0x48); occ_emit_u8(0x01); occ_emit_u8(0xC8); }
        else if (kw == TK_CKD_SUB) { occ_emit_u8(0x48); occ_emit_u8(0x29); occ_emit_u8(0xC8); }
        else { occ_emit_u8(0x48); occ_emit_u8(0x0F); occ_emit_u8(0xAF); occ_emit_u8(0xC1); }
        occ_emit_u8(0x0F); occ_emit_u8(uns ? 0x92 : 0x90); occ_emit_u8(0xC2); /* setc/seto dl */
        occ_emit_u8(0x48); occ_emit_u8(0x0F); occ_emit_u8(0xB6); occ_emit_u8(0xD2); /* movzx rdx, dl */
        occ_emit_u8(0x48); occ_emit_u8(0x89); occ_emit_u8(0xC1); /* rcx = result */
        occ_emit_pop_rax(); /* addr */
        occ_emit_store(res_t);
        occ_emit_u8(0x48); occ_emit_u8(0x89); occ_emit_u8(0xD0); /* rax = overflow bool */
        occ_tok_expect(TK_RPAREN, "expected ')' after ckd_*");
        g_occ.last_in_xmm = false;
        return TYID_BOOL;
    }
    if (kw == TK_VA_START) {
        OccTypeId apt = parse_assign();
        emit_value_as_rax(apt);
        occ_peep_barrier();
        occ_emit_u8(0xC7); occ_emit_u8(0x00); occ_emit_u32(g_occ.va_init_gp_off); /* [rax+0] = gp_off */
        occ_emit_u8(0xC7); occ_emit_u8(0x40); occ_emit_u8(4); occ_emit_u32(g_occ.va_init_fp_off); /* [rax+4] = fp_off */
        occ_emit_u8(0x48); occ_emit_u8(0x8D); occ_emit_u8(0x8D); occ_emit_i32((i32)g_occ.va_init_ovf_off); /* lea rcx, [rbp+ovf] */
        occ_emit_u8(0x48); occ_emit_u8(0x89); occ_emit_u8(0x48); occ_emit_u8(8); /* [rax+8] = ovf_arg */
        occ_emit_u8(0x48); occ_emit_u8(0x8D); occ_emit_u8(0x8D); occ_emit_i32(g_occ.va_save_rbp); /* lea rcx, [rbp+va_save] */
        occ_emit_u8(0x48); occ_emit_u8(0x89); occ_emit_u8(0x48); occ_emit_u8(16); /* [rax+16] = reg_save */
        if (occ_tok_match(TK_COMMA)) (void)parse_assign();
        occ_tok_expect(TK_RPAREN, "expected ')'");
        g_occ.last_in_xmm = false;
        return TYID_VOID;
    }
    if (kw == TK_VA_END) {
        (void)parse_assign();
        occ_tok_expect(TK_RPAREN, "expected ')'");
        return TYID_VOID;
    }
    if (kw == TK_VA_COPY) {
        OccTypeId dt = parse_assign(); emit_value_as_rax(dt);
        occ_emit_push_rax();
        occ_tok_expect(TK_COMMA, "expected ','");
        OccTypeId st = parse_assign(); emit_value_as_rax(st);
        occ_emit_u8(0x48); occ_emit_u8(0x89); occ_emit_u8(0xC1); /* rcx = src */
        occ_emit_pop_rax(); /* rax = dst */
        occ_emit_memcpy_rax_from_rcx(24);
        occ_tok_expect(TK_RPAREN, "expected ')'");
        return TYID_VOID;
    }
    if (kw == TK_VA_ARG) {
        OccTypeId apt = parse_assign(); emit_value_as_rax(apt);
        occ_tok_expect(TK_COMMA, "expected ','");
        OccTypeId rt = parse_type_name();
        occ_tok_expect(TK_RPAREN, "expected ')'");
        occ_peep_barrier();
        bool is_fp = occ_ty_is_fp(rt);
        if (is_fp) {
            /* rcx = fp_off */
            occ_emit_u8(0x8B); occ_emit_u8(0x48); occ_emit_u8(4);       /* mov ecx, [rax+4] */
            occ_emit_u8(0x81); occ_emit_u8(0xF9); occ_emit_u32(176);    /* cmp ecx, 176 */
            occ_emit_u8(0x0F); occ_emit_u8(0x83);
            u32 jovf = g_occ.text_len; occ_emit_u32(0);                 /* jae ovf */
            /* reg_save path: rdx = reg_save + ecx; fp_off += 16 */
            occ_emit_u8(0x48); occ_emit_u8(0x8B); occ_emit_u8(0x50); occ_emit_u8(16); /* mov rdx, [rax+16] */
            occ_emit_u8(0x48); occ_emit_u8(0x01); occ_emit_u8(0xCA);    /* add rdx, rcx */
            occ_emit_u8(0x83); occ_emit_u8(0xC1); occ_emit_u8(16);      /* add ecx, 16 */
            occ_emit_u8(0x89); occ_emit_u8(0x48); occ_emit_u8(4);       /* mov [rax+4], ecx */
            u32 jload = occ_emit_jmp();
            occ_patch_rel32(jovf, g_occ.text_len);
            occ_peep_barrier();
            occ_emit_u8(0x48); occ_emit_u8(0x8B); occ_emit_u8(0x50); occ_emit_u8(8); /* mov rdx, [rax+8] */
            occ_emit_u8(0x48); occ_emit_u8(0x8D); occ_emit_u8(0x4A); occ_emit_u8(8); /* lea rcx, [rdx+8] */
            occ_emit_u8(0x48); occ_emit_u8(0x89); occ_emit_u8(0x48); occ_emit_u8(8); /* mov [rax+8], rcx */
            occ_patch_rel32(jload, g_occ.text_len);
            occ_peep_barrier();
            occ_emit_u8(0xF2); occ_emit_u8(0x0F); occ_emit_u8(0x10); occ_emit_u8(0x02); /* movsd xmm0, [rdx] */
            if (g_occ.types[rt].kind == TYK_FLOAT) {
                occ_emit_u8(0xF2); occ_emit_u8(0x0F); occ_emit_u8(0x5A); occ_emit_u8(0xC0); /* cvtsd2ss */
            }
            g_occ.last_in_xmm = true;
        } else {
            occ_emit_u8(0x8B); occ_emit_u8(0x08);                       /* mov ecx, [rax] */
            occ_emit_u8(0x83); occ_emit_u8(0xF9); occ_emit_u8(48);      /* cmp ecx, 48 */
            occ_emit_u8(0x0F); occ_emit_u8(0x83);
            u32 jovf = g_occ.text_len; occ_emit_u32(0);                 /* jae ovf */
            occ_emit_u8(0x48); occ_emit_u8(0x8B); occ_emit_u8(0x50); occ_emit_u8(16); /* mov rdx, [rax+16] */
            occ_emit_u8(0x48); occ_emit_u8(0x01); occ_emit_u8(0xCA);    /* add rdx, rcx */
            occ_emit_u8(0x83); occ_emit_u8(0xC1); occ_emit_u8(8);       /* add ecx, 8 */
            occ_emit_u8(0x89); occ_emit_u8(0x08);                       /* mov [rax], ecx */
            u32 jload = occ_emit_jmp();
            occ_patch_rel32(jovf, g_occ.text_len);
            occ_peep_barrier();
            occ_emit_u8(0x48); occ_emit_u8(0x8B); occ_emit_u8(0x50); occ_emit_u8(8); /* mov rdx, [rax+8] */
            occ_emit_u8(0x48); occ_emit_u8(0x8D); occ_emit_u8(0x4A); occ_emit_u8(8); /* lea rcx, [rdx+8] */
            occ_emit_u8(0x48); occ_emit_u8(0x89); occ_emit_u8(0x48); occ_emit_u8(8); /* mov [rax+8], rcx */
            occ_patch_rel32(jload, g_occ.text_len);
            occ_peep_barrier();
            occ_emit_u8(0x48); occ_emit_u8(0x89); occ_emit_u8(0xD0);    /* mov rax, rdx */
            occ_emit_load(rt);
            g_occ.last_in_xmm = false;
        }
        return rt;
    }
    occ_tok_expect(TK_RPAREN, "expected ')'");
    return TYID_VOID;
}

static bool try_atomic_intrinsic(const char *nm, OccTypeId *out_ty) {
    bool is_load = (psh_strcmp(nm, "atomic_load") == 0 || psh_strcmp(nm, "atomic_load_explicit") == 0);
    bool is_store = (psh_strcmp(nm, "atomic_store") == 0 || psh_strcmp(nm, "atomic_store_explicit") == 0);
    bool is_xchg = (psh_strcmp(nm, "atomic_exchange") == 0 || psh_strcmp(nm, "atomic_exchange_explicit") == 0);
    bool is_fadd = (psh_strcmp(nm, "atomic_fetch_add") == 0 || psh_strcmp(nm, "atomic_fetch_add_explicit") == 0);
    bool is_fsub = (psh_strcmp(nm, "atomic_fetch_sub") == 0 || psh_strcmp(nm, "atomic_fetch_sub_explicit") == 0);
    bool is_cas = (psh_strcmp(nm, "atomic_compare_exchange_strong") == 0 || psh_strcmp(nm, "atomic_compare_exchange_weak") == 0);
    bool is_fence = (psh_strcmp(nm, "atomic_thread_fence") == 0);
    if (!is_load && !is_store && !is_xchg && !is_fadd && !is_fsub && !is_cas && !is_fence) return false;

    g_occ.tok_pos += 2; /* skip name '(' */
    if (is_fence) {
        if (occ_tok_cur()->kind != TK_RPAREN) (void)parse_assign();
        occ_tok_expect(TK_RPAREN, "expected ')'");
        occ_emit_u8(0x0F); occ_emit_u8(0xAE); occ_emit_u8(0xF0); /* mfence */
        *out_ty = TYID_VOID;
        return true;
    }
    OccTypeId pt = parse_assign();
    OccTypeId et = occ_ty_unqual(occ_ty_deref(pt));
    u32 sz = occ_ty_size(et);

    if (is_load) {
        if (occ_tok_match(TK_COMMA)) (void)parse_assign();
        occ_tok_expect(TK_RPAREN, "expected ')'");
        occ_emit_load(occ_ty_with_flags(et, TYF_ATOMIC));
        *out_ty = et;
        return true;
    }
    occ_emit_push_rax(); /* save ptr */
    occ_tok_expect(TK_COMMA, "expected ','");
    if (is_store) {
        (void)parse_assign();
        occ_emit_u8(0x48); occ_emit_u8(0x89); occ_emit_u8(0xC1); /* rcx = val */
        if (occ_tok_match(TK_COMMA)) (void)parse_assign();
        occ_tok_expect(TK_RPAREN, "expected ')'");
        occ_emit_pop_rax(); /* ptr */
        occ_emit_store(occ_ty_with_flags(et, TYF_ATOMIC));
        *out_ty = TYID_VOID;
        return true;
    }
    if (is_xchg || is_fadd || is_fsub) {
        (void)parse_assign();
        if (is_fsub) { occ_emit_u8(0x48); occ_emit_u8(0xF7); occ_emit_u8(0xD8); } /* neg rax */
        occ_emit_u8(0x48); occ_emit_u8(0x89); occ_emit_u8(0xC1); /* rcx = val */
        if (occ_tok_match(TK_COMMA)) (void)parse_assign();
        occ_tok_expect(TK_RPAREN, "expected ')'");
        occ_emit_pop_rax(); /* ptr */
        if (is_xchg) {
            if (sz >= 8)      { occ_emit_u8(0x48); occ_emit_u8(0x87); occ_emit_u8(0x08); }
            else if (sz == 4) { occ_emit_u8(0x87); occ_emit_u8(0x08); }
            else              { occ_emit_u8(0x86); occ_emit_u8(0x08); }
        } else {
            occ_emit_u8(0xF0); /* lock */
            if (sz >= 8)      { occ_emit_u8(0x48); occ_emit_u8(0x0F); occ_emit_u8(0xC1); occ_emit_u8(0x08); } /* xadd [rax], rcx */
            else              { occ_emit_u8(0x0F); occ_emit_u8(0xC1); occ_emit_u8(0x08); }
        }
        occ_emit_u8(0x48); occ_emit_u8(0x89); occ_emit_u8(0xC8); /* mov rax, rcx (old val) */
        *out_ty = et;
        return true;
    }
    /* atomic_compare_exchange_strong(obj, expected_ptr, desired) */
    (void)parse_assign(); /* expected_ptr in rax */
    occ_emit_push_rax();
    occ_tok_expect(TK_COMMA, "expected ','");
    (void)parse_assign(); /* desired in rax */
    occ_emit_u8(0x48); occ_emit_u8(0x89); occ_emit_u8(0xC1); /* rcx = desired */
    occ_tok_expect(TK_RPAREN, "expected ')'");
    occ_emit_pop_rax(); /* rax = expected_ptr */
    occ_emit_u8(0x49); occ_emit_u8(0x89); occ_emit_u8(0xC0); /* r8 = expected_ptr */
    occ_emit_pop_rax(); /* rax = obj_ptr */
    occ_emit_u8(0x48); occ_emit_u8(0x89); occ_emit_u8(0xC2); /* rdx = obj_ptr */
    occ_emit_u8(0x49); occ_emit_u8(0x8B); occ_emit_u8(0x00); /* rax = *expected */
    occ_emit_u8(0xF0); /* lock */
    if (sz >= 8) { occ_emit_u8(0x48); occ_emit_u8(0x0F); occ_emit_u8(0xB1); occ_emit_u8(0x0A); } /* cmpxchg [rdx], rcx */
    else         { occ_emit_u8(0x0F); occ_emit_u8(0xB1); occ_emit_u8(0x0A); }
    occ_emit_u8(0x0F); occ_emit_u8(0x94); occ_emit_u8(0xC1); /* sete cl */
    occ_emit_u8(0x49); occ_emit_u8(0x89); occ_emit_u8(0x00); /* *expected = actual (rax) */
    occ_emit_u8(0x48); occ_emit_u8(0x0F); occ_emit_u8(0xB6); occ_emit_u8(0xC1); /* rax = bool success */
    *out_ty = TYID_BOOL;
    return true;
}

static OccTypeId parse_primary(void) {
    OccTok *t = occ_tok_cur();
    g_occ.last_in_xmm = false;
    g_occ.last_is_func = false;
    g_occ.last_is_const = false;

    if (t->kind == TK_INT) {
        g_occ.tok_pos++;
        occ_emit_mov_rax_imm(t->val);
        g_occ.last_is_const = true;
        g_occ.last_const_val = t->val;
        bool nondec = (t->flags & TKF_NONDEC) != 0;
        if (t->flags & TKF_UNSIGNED) {
            return ((t->flags & TKF_LONG) || t->val > 0xFFFFFFFFULL) ? TYID_ULONG : TYID_UINT;
        }
        if (t->flags & TKF_LONG) {
            return (nondec && t->val > 0x7FFFFFFFFFFFFFFFULL) ? TYID_ULONG : TYID_LONG;
        }
        if (t->val <= 0x7FFFFFFFULL) return TYID_INT;
        if (nondec && t->val <= 0xFFFFFFFFULL) return TYID_UINT;
        if (t->val <= 0x7FFFFFFFFFFFFFFFULL) return TYID_LONG;
        return TYID_ULONG;
    }
    if (t->kind == TK_FLOAT) {
        g_occ.tok_pos++;
        if (!g_occ.in_runtime_compile) g_occ.uses_fp = true;
        bool f32 = (t->flags & TKF_F32) != 0;
        occ_emit_mov_xmm0_bits(t->val, f32);
        g_occ.last_in_xmm = true;
        return f32 ? TYID_FLOAT : TYID_DOUBLE;
    }
    if (t->kind == TK_TRUE)    { g_occ.tok_pos++; occ_emit_mov_rax_imm(1); return TYID_BOOL; }
    if (t->kind == TK_FALSE)   { g_occ.tok_pos++; occ_emit_mov_rax_imm(0); return TYID_BOOL; }
    if (t->kind == TK_NULLPTR) { g_occ.tok_pos++; occ_emit_mov_rax_imm(0); return TYID_NULLPTR; }
    if (t->kind == TK_STR) {
        g_occ.tok_pos++;
        u64 va = occ_data_add_str(occ_tok_str(t), t->str_len);
        occ_emit_mov_rax_imm(va);
        return TYID_CHAR_PTR;
    }
    if (t->kind == TK_GENERIC) { g_occ.tok_pos++; return parse_generic(); }
    if (t->kind == TK_CKD_ADD || t->kind == TK_CKD_SUB || t->kind == TK_CKD_MUL ||
        t->kind == TK_VA_START || t->kind == TK_VA_END || t->kind == TK_VA_COPY || t->kind == TK_VA_ARG) {
        u8 kw = t->kind; g_occ.tok_pos++;
        return parse_atomic_or_ckd_builtin(kw);
    }
    if (t->kind == TK_LPAREN) {
        g_occ.tok_pos++;
        OccTypeId rt = parse_expr();
        occ_tok_expect(TK_RPAREN, "expected ')'");
        return rt;
    }
    if (t->kind == TK_IDENT) {
        const char *nm = occ_tok_str(t);
        if (occ_tok_peek(1)->kind == TK_LPAREN) {
            OccTypeId art = TYID_VOID;
            if (try_atomic_intrinsic(nm, &art)) return art;
            /* Check if identifier is a local/global function pointer variable */
            i32 li = occ_find_local(nm);
            i32 gi = (li < 0) ? occ_find_global(nm) : -1;
            if (li >= 0 && occ_ty_is_ptr(g_occ.locals[li].ty)) {
                OccTypeId fpt = g_occ.locals[li].ty;
                g_occ.tok_pos += 2;
                emit_addr_local(g_occ.locals[li].rbp_off);
                occ_emit_load(fpt);
                occ_emit_push_rax();
                return parse_call_args(true, NULL, fpt);
            }
            if (gi >= 0 && occ_ty_is_ptr(g_occ.globals[gi].ty)) {
                OccTypeId fpt = g_occ.globals[gi].ty;
                g_occ.tok_pos += 2;
                occ_emit_mov_rax_imm(g_occ.globals[gi].va);
                occ_emit_load(fpt);
                occ_emit_push_rax();
                return parse_call_args(true, NULL, fpt);
            }
            char fname[OCC_NAME_MAX];
            psh_copy_lim(fname, nm, sizeof(fname));
            g_occ.tok_pos += 2;
            return parse_call_args(false, fname, TYID_VOID);
        }
        i32 li = occ_find_local(nm);
        if (li >= 0) {
            g_occ.tok_pos++;
            OccLocal *lv = &g_occ.locals[li];
            if (lv->is_const_val) {
                occ_emit_mov_rax_imm((u64)lv->const_ival);
                return lv->ty;
            }
            if (lv->is_static) occ_emit_mov_rax_imm(lv->static_va);
            else if (lv->is_vla) { emit_addr_local(lv->rbp_off); occ_emit_load(TYID_VOID_PTR); }
            else emit_addr_local(lv->rbp_off);
            if (!occ_ty_is_array(lv->ty) && !occ_ty_is_agg(lv->ty)) {
                occ_emit_load(lv->ty);
                g_occ.last_in_xmm = occ_ty_is_fp(lv->ty);
            }
            return occ_ty_decay(lv->ty);
        }
        i32 gi = occ_find_global(nm);
        if (gi >= 0) {
            g_occ.tok_pos++;
            OccGlobal *gv = &g_occ.globals[gi];
            if (gv->is_const_val) {
                occ_emit_mov_rax_imm((u64)gv->const_ival);
                return gv->ty;
            }
            occ_emit_mov_rax_imm(gv->va);
            if (!occ_ty_is_array(gv->ty) && !occ_ty_is_agg(gv->ty)) {
                occ_emit_load(gv->ty);
                g_occ.last_in_xmm = occ_ty_is_fp(gv->ty);
            }
            return occ_ty_decay(gv->ty);
        }
        i32 fid = occ_find_func(nm);
        if (fid >= 0) {
            g_occ.tok_pos++;
            occ_emit_addr_of_func((u16)fid);
            g_occ.last_is_func = true;
            g_occ.last_func_id = (u16)fid;
            u16 si = g_occ.funcs[fid].sig_idx;
            return (si > 0 && si <= g_occ.fsig_cnt) ? occ_ty_ptr(occ_ty_func(
                g_occ.fsigs[si - 1].ret_ty, g_occ.fsigs[si - 1].param_tys,
                g_occ.fsigs[si - 1].nparams, g_occ.fsigs[si - 1].is_variadic != 0)) : TYID_VOID_PTR;
        }
        occ_fail("undefined identifier", t->line);
        g_occ.tok_pos++;
        return TYID_INT;
    }
    occ_fail("expected expression", t->line);
    g_occ.tok_pos++;
    return TYID_INT;
}

static OccTypeId parse_postfix(void) {
    /* Fast path for lvalue++ / lvalue-- */
    u32 sv_p = g_occ.tok_pos, sv_t = g_occ.text_len, sv_pt = g_occ.patch_cnt, sv_d = g_occ.data_len;
    bool sv_f = g_occ.failed;
    if (occ_tok_cur()->kind == TK_IDENT || occ_tok_cur()->kind == TK_STAR || occ_tok_cur()->kind == TK_LPAREN) {
        OccTypeId lt;
        if (parse_lvalue(&lt) && (occ_tok_cur()->kind == TK_PLUSPLUS || occ_tok_cur()->kind == TK_MINUSMINUS)) {
            bool inc = occ_tok_match(TK_PLUSPLUS);
            if (!inc) occ_tok_match(TK_MINUSMINUS);
            i32 step = occ_ty_is_ptr(lt) ? (i32)occ_ty_elem_size(occ_ty_deref(lt)) : 1;
            if (step < 1) step = 1;
            occ_emit_push_rax(); /* addr */
            if (g_occ.last_bf_width > 0) occ_emit_load_bf(lt, (u8)g_occ.last_bf_off, g_occ.last_bf_width);
            else occ_emit_load(lt);
            occ_emit_push_rax(); /* old */
            if (inc) { occ_emit_u8(0x48); occ_emit_u8(0x05); occ_emit_i32(step); }
            else     { occ_emit_u8(0x48); occ_emit_u8(0x2D); occ_emit_i32(step); }
            occ_emit_u8(0x48); occ_emit_u8(0x89); occ_emit_u8(0xC1); /* rcx = new */
            occ_emit_pop_rax(); /* old */
            occ_emit_u8(0x5A);  /* rdx = addr */
            g_occ.eval_sp_delta -= 8;
            occ_emit_push_rax(); /* keep old */
            occ_emit_u8(0x48); occ_emit_u8(0x89); occ_emit_u8(0xD0); /* rax = addr */
            if (g_occ.last_bf_width > 0) occ_emit_store_bf(lt, (u8)g_occ.last_bf_off, g_occ.last_bf_width);
            else occ_emit_store(lt);
            occ_emit_pop_rax(); /* return old */
            g_occ.last_in_xmm = false;
            return lt;
        }
        g_occ.tok_pos = sv_p; g_occ.text_len = sv_t; g_occ.patch_cnt = sv_pt; g_occ.data_len = sv_d; g_occ.failed = sv_f;
        occ_peep_barrier();
    }

    OccTypeId t = parse_primary();
    for (;;) {
        if (occ_tok_match(TK_LBRACK)) {
            OccTypeId elem = occ_ty_deref(t);
            occ_emit_push_rax();
            OccTypeId it = parse_expr();
            emit_value_as_rax(it);
            occ_tok_expect(TK_RBRACK, "expected ']'");
            u32 es = occ_ty_elem_size(elem);
            if (es > 1) { occ_emit_u8(0x48); occ_emit_u8(0x69); occ_emit_u8(0xC0); occ_emit_i32((i32)es); }
            occ_emit_pop_rcx();
            occ_emit_u8(0x48); occ_emit_u8(0x01); occ_emit_u8(0xC8);
            if (!occ_ty_is_array(elem) && !occ_ty_is_agg(elem)) {
                occ_emit_load(elem);
                g_occ.last_in_xmm = occ_ty_is_fp(elem);
            } else {
                g_occ.last_in_xmm = false;
            }
            t = occ_ty_decay(elem);
        } else if (occ_tok_match(TK_DOT) || occ_tok_match(TK_ARROW)) {
            bool is_arrow = (g_occ.toks[g_occ.tok_pos - 1].kind == TK_ARROW);
            OccTypeId st = is_arrow ? occ_ty_deref(t) : t;
            if (!occ_ty_is_agg(st)) { occ_fail("member access on non-struct/union", occ_tok_cur()->line); return TYID_INT; }
            u32 foff = 0; OccField fld;
            if (occ_tok_cur()->kind != TK_IDENT ||
                !occ_find_field(g_occ.types[st].tag_idx, occ_tok_str(occ_tok_cur()), &foff, &fld)) {
                occ_fail("unknown struct/union member", occ_tok_cur()->line);
                return TYID_INT;
            }
            g_occ.tok_pos++;
            if (foff > 0) { occ_emit_u8(0x48); occ_emit_u8(0x05); occ_emit_i32((i32)foff); }
            if (fld.bit_width > 0) {
                occ_emit_load_bf(fld.ty, fld.bit_off, fld.bit_width);
                g_occ.last_in_xmm = false;
            } else if (!occ_ty_is_array(fld.ty) && !occ_ty_is_agg(fld.ty)) {
                occ_emit_load(fld.ty);
                g_occ.last_in_xmm = occ_ty_is_fp(fld.ty);
            } else {
                g_occ.last_in_xmm = false;
            }
            t = occ_ty_decay(fld.ty);
        } else if (occ_tok_match(TK_LPAREN)) {
            occ_emit_push_rax();
            t = parse_call_args(true, NULL, t);
        } else break;
    }
    return t;
}

static OccTypeId parse_unary(void) {
    if (g_occ.depth > OCC_MAX_DEPTH) { occ_fail("expression too deep", occ_tok_cur()->line); return TYID_INT; }
    g_occ.depth++;
    OccTypeId r = TYID_INT;
    if (occ_tok_match(TK_PLUS)) {
        r = parse_unary();
        if (occ_ty_is_int(r)) r = occ_ty_promote(r);
    } else if (occ_tok_match(TK_MINUS)) {
        r = parse_unary();
        if (occ_ty_is_fp(r)) {
            occ_emit_neg_fp(r);
        } else {
            r = occ_ty_promote(r);
            if (occ_ty_size(r) == 4 && g_occ.types[r].kind != TYK_BITINT) {
                occ_emit_u8(0xF7); occ_emit_u8(0xD8); /* neg eax */
                if (!occ_ty_is_unsigned(r)) { occ_emit_u8(0x48); occ_emit_u8(0x63); occ_emit_u8(0xC0); }
            } else {
                occ_emit_u8(0x48); occ_emit_u8(0xF7); occ_emit_u8(0xD8); /* neg rax */
                if (g_occ.types[r].kind == TYK_BITINT) occ_emit_convert(TYID_LONG, r);
            }
        }
    } else if (occ_tok_match(TK_TILDE)) {
        r = parse_unary();
        emit_value_as_rax(r);
        r = occ_ty_promote(r);
        if (occ_ty_size(r) == 4 && g_occ.types[r].kind != TYK_BITINT) {
            occ_emit_u8(0xF7); occ_emit_u8(0xD0); /* not eax */
            if (!occ_ty_is_unsigned(r)) { occ_emit_u8(0x48); occ_emit_u8(0x63); occ_emit_u8(0xC0); }
        } else {
            occ_emit_u8(0x48); occ_emit_u8(0xF7); occ_emit_u8(0xD0); /* not rax */
            if (g_occ.types[r].kind == TYK_BITINT) occ_emit_convert(TYID_LONG, r);
        }
    } else if (occ_tok_match(TK_BANG)) {
        r = parse_unary();
        occ_emit_to_bool(r);
        occ_emit_u8(0x48); occ_emit_u8(0x83); occ_emit_u8(0xF0); occ_emit_u8(0x01); /* xor rax, 1 */
        g_occ.last_in_xmm = false;
        r = TYID_INT;
    } else if (occ_tok_match(TK_AMP)) {
        OccTypeId lt = TYID_INT;
        if (!parse_lvalue(&lt)) {
            if (!g_occ.failed) occ_fail("cannot take address of rvalue", occ_tok_cur()->line);
        }
        g_occ.last_in_xmm = false;
        r = occ_ty_ptr(lt);
    } else if (occ_tok_match(TK_STAR)) {
        OccTypeId pt = parse_unary();
        emit_value_as_rax(pt);
        OccTypeId dt = occ_ty_deref(pt);
        if (!occ_ty_is_array(dt) && !occ_ty_is_agg(dt)) {
            occ_emit_load(dt);
            g_occ.last_in_xmm = occ_ty_is_fp(dt);
        }
        r = dt;
    } else if (occ_tok_match(TK_SIZEOF)) {
        bool par = occ_tok_match(TK_LPAREN);
        u32 sz = 8;
        if (par && is_type_start(occ_tok_cur()->kind)) {
            sz = occ_ty_size(parse_type_name());
        } else if (occ_tok_cur()->kind == TK_IDENT &&
                   ((par && occ_tok_peek(1)->kind == TK_RPAREN) || !par)) {
            const char *sn = occ_tok_str(occ_tok_cur());
            i32 li = occ_find_local(sn);
            i32 gi = (li < 0) ? occ_find_global(sn) : -1;
            if (li >= 0 && g_occ.locals[li].is_vla) {
                g_occ.tok_pos++;
                emit_addr_local(g_occ.locals[li].vla_size_rbp);
                occ_emit_load(TYID_ULONG);
                if (par) occ_tok_expect(TK_RPAREN, "expected ')' after sizeof");
                g_occ.last_in_xmm = false;
                g_occ.depth--;
                return TYID_ULONG;
            } else if (li >= 0) { sz = occ_ty_size(g_occ.locals[li].ty); g_occ.tok_pos++; }
            else if (gi >= 0) { sz = occ_ty_size(g_occ.globals[gi].ty); g_occ.tok_pos++; }
            else {
                u32 st = g_occ.text_len, sp = g_occ.patch_cnt, sd = g_occ.data_len, ss = g_occ.peep_saved;
                bool sf = g_occ.failed;
                g_occ.in_sizeof_eval = true;
                OccTypeId et = par ? parse_expr() : parse_unary();
                g_occ.in_sizeof_eval = false;
                g_occ.text_len = st; g_occ.patch_cnt = sp; g_occ.data_len = sd; g_occ.peep_saved = ss; g_occ.failed = sf;
                occ_peep_barrier();
                sz = occ_ty_size(et);
            }
        } else {
            u32 st = g_occ.text_len, sp = g_occ.patch_cnt, sd = g_occ.data_len, ss = g_occ.peep_saved;
            bool sf = g_occ.failed;
            g_occ.in_sizeof_eval = true;
            OccTypeId et = par ? parse_expr() : parse_unary();
            g_occ.in_sizeof_eval = false;
            g_occ.text_len = st; g_occ.patch_cnt = sp; g_occ.data_len = sd; g_occ.peep_saved = ss; g_occ.failed = sf;
            occ_peep_barrier();
            sz = occ_ty_size(et);
        }
        if (par) occ_tok_expect(TK_RPAREN, "expected ')' after sizeof");
        occ_emit_mov_rax_imm((u64)sz);
        g_occ.last_in_xmm = false;
        r = TYID_ULONG;
    } else if (occ_tok_match(TK_ALIGNOF)) {
        bool par = occ_tok_match(TK_LPAREN);
        OccTypeId st = parse_type_name();
        if (par) occ_tok_expect(TK_RPAREN, "expected ')' after alignof");
        occ_emit_mov_rax_imm((u64)occ_ty_align(st));
        g_occ.last_in_xmm = false;
        r = TYID_ULONG;
    } else if (occ_tok_match(TK_COUNTOF)) {
        u32 ln = occ_tok_cur()->line;
        bool par = occ_tok_match(TK_LPAREN);
        OccTypeId at = TYID_VOID;
        if (par && is_type_start(occ_tok_cur()->kind)) {
            at = parse_type_name();
        } else if (occ_tok_cur()->kind == TK_IDENT) {
            const char *nm = occ_tok_str(occ_tok_cur());
            i32 li = occ_find_local(nm);
            i32 gi = (li < 0) ? occ_find_global(nm) : -1;
            if (li >= 0) { at = g_occ.locals[li].ty; g_occ.tok_pos++; }
            else if (gi >= 0) { at = g_occ.globals[gi].ty; g_occ.tok_pos++; }
            while (occ_tok_match(TK_LBRACK)) {
                (void)eval_const_expr(NULL);
                occ_tok_expect(TK_RBRACK, "expected ']'");
                at = occ_ty_deref(at);
            }
        }
        if (par) occ_tok_expect(TK_RPAREN, "expected ')' after _Countof");
        if (at >= g_occ.type_cnt || g_occ.types[at].kind != TYK_ARRAY) {
            occ_fail("_Countof operand must be an array", ln);
        } else {
            occ_emit_mov_rax_imm((u64)(g_occ.types[at].arr_len > 0 ? g_occ.types[at].arr_len : 0));
        }
        g_occ.last_in_xmm = false;
        r = TYID_ULONG;
    } else if (occ_tok_match(TK_OFFSETOF)) {
        u32 ln = occ_tok_cur()->line;
        occ_tok_expect(TK_LPAREN, "expected '(' after offsetof");
        OccTypeId st = parse_type_name();
        occ_tok_expect(TK_COMMA, "expected ',' in offsetof");
        u32 total_off = 0;
        if (!occ_ty_is_agg(st)) {
            occ_fail("offsetof requires struct/union type", ln);
        } else {
            OccTypeId cur_ty = st;
            for (;;) {
                if (occ_tok_cur()->kind != TK_IDENT) { occ_fail("expected field name in offsetof", occ_tok_cur()->line); break; }
                u32 foff = 0; OccField fld;
                if (!occ_find_field(g_occ.types[cur_ty].tag_idx, occ_tok_str(occ_tok_cur()), &foff, &fld)) {
                    occ_fail("unknown field in offsetof", occ_tok_cur()->line);
                    break;
                }
                total_off += foff;
                cur_ty = fld.ty;
                g_occ.tok_pos++;
                if (!occ_tok_match(TK_DOT)) break;
            }
        }
        occ_tok_expect(TK_RPAREN, "expected ')' after offsetof");
        occ_emit_mov_rax_imm((u64)total_off);
        g_occ.last_in_xmm = false;
        r = TYID_ULONG;
    } else if (occ_tok_cur()->kind == TK_PLUSPLUS || occ_tok_cur()->kind == TK_MINUSMINUS) {
        bool inc = occ_tok_match(TK_PLUSPLUS);
        if (!inc) occ_tok_match(TK_MINUSMINUS);
        OccTypeId lt;
        if (!parse_lvalue(&lt)) occ_fail("expected lvalue", occ_tok_cur()->line);
        else {
            i32 step = occ_ty_is_ptr(lt) ? (i32)occ_ty_elem_size(occ_ty_deref(lt)) : 1;
            if (step < 1) step = 1;
            occ_emit_push_rax();
            occ_emit_load(lt);
            if (inc) { occ_emit_u8(0x48); occ_emit_u8(0x05); occ_emit_i32(step); }
            else     { occ_emit_u8(0x48); occ_emit_u8(0x2D); occ_emit_i32(step); }
            occ_emit_u8(0x48); occ_emit_u8(0x89); occ_emit_u8(0xC1);
            occ_emit_pop_rax();
            occ_emit_store(lt);
            occ_emit_u8(0x48); occ_emit_u8(0x89); occ_emit_u8(0xC8);
            g_occ.last_in_xmm = false;
            r = lt;
        }
    } else if (occ_tok_cur()->kind == TK_LPAREN && is_type_start(occ_tok_peek(1)->kind)) {
        g_occ.tok_pos++;
        OccTypeId ct = parse_type_name();
        occ_tok_expect(TK_RPAREN, "expected ')' in cast");
        if (occ_tok_cur()->kind == TK_LBRACE) {
            /* C99/C11 compound literal: (T){ ... } */
            u32 sz = occ_ty_size(ct);
            if (sz < 8) sz = 8;
            sz = (sz + 7U) & ~7U;
            g_occ.stack_bytes += (i32)sz;
            if (g_occ.stack_bytes > g_occ.max_stack_bytes) g_occ.max_stack_bytes = g_occ.stack_bytes;
            i32 disp = -g_occ.stack_bytes;
            emit_init_obj(ct, disp, 0, false);
            emit_addr_local(disp);
            if (!occ_ty_is_array(ct) && !occ_ty_is_agg(ct)) {
                occ_emit_load(ct);
                g_occ.last_in_xmm = occ_ty_is_fp(ct);
            } else {
                g_occ.last_in_xmm = false;
            }
            r = occ_ty_decay(ct);
        } else {
            OccTypeId src_t = parse_unary();
            occ_emit_convert(src_t, ct);
            g_occ.last_in_xmm = occ_ty_is_fp(ct);
            r = ct;
        }
    } else {
        r = parse_postfix();
    }
    g_occ.depth--;
    return r;
}

static OccTypeId parse_mul(void) {
    OccTypeId l = parse_unary();
    for (;;) {
        u8 k = occ_tok_cur()->kind;
        if (k != TK_STAR && k != TK_SLASH && k != TK_PERCENT) break;
        g_occ.tok_pos++;
        bool l_fp = occ_ty_is_fp(l);
        u32 push_off = g_occ.text_len;
        if (l_fp) occ_emit_push_xmm0(); else occ_emit_push_rax();
        OccTypeId r = parse_unary();
        bool r_fp = occ_ty_is_fp(r);
        if (l_fp || r_fp) {
            OccTypeId c = occ_ty_usual_arith(l, r);
            if (!r_fp) occ_emit_convert(r, c);
            else if (r != c) occ_emit_convert(r, c);
            /* Move rhs to xmm1, restore lhs into xmm0 */
            occ_emit_u8(0x66); occ_emit_u8(0x0F); occ_emit_u8(0x28); occ_emit_u8(0xC8); /* movapd xmm1, xmm0 */
            occ_emit_pop_rax();
            if (l_fp) {
                occ_emit_u8(0x66); occ_emit_u8(0x48); occ_emit_u8(0x0F); occ_emit_u8(0x6E); occ_emit_u8(0xC0);
                if (l != c) occ_emit_convert(l, c);
            } else {
                occ_emit_convert(l, c);
            }
            occ_emit_binop_fp(k, c);
            g_occ.last_in_xmm = true;
            l = c;
        } else {
            OccTypeId c = occ_ty_usual_arith(l, r);
            if (!occ_try_peep_binop_imm(k, c, push_off)) {
                occ_emit_u8(0x48); occ_emit_u8(0x89); occ_emit_u8(0xC1); /* rcx = rhs */
                occ_emit_pop_rax();
                occ_emit_binop_int(k, c);
            }
            l = c;
            g_occ.last_in_xmm = false;
        }
    }
    return l;
}

static OccTypeId parse_add(void) {
    OccTypeId l = parse_mul();
    for (;;) {
        u8 k = occ_tok_cur()->kind;
        if (k != TK_PLUS && k != TK_MINUS) break;
        g_occ.tok_pos++;
        bool l_fp = occ_ty_is_fp(l);
        u32 push_off = g_occ.text_len;
        if (l_fp) occ_emit_push_xmm0(); else occ_emit_push_rax();
        OccTypeId r = parse_mul();
        bool r_fp = occ_ty_is_fp(r);
        if (l_fp || r_fp) {
            OccTypeId c = occ_ty_usual_arith(l, r);
            if (!r_fp || r != c) occ_emit_convert(r, c);
            occ_emit_u8(0x66); occ_emit_u8(0x0F); occ_emit_u8(0x28); occ_emit_u8(0xC8);
            occ_emit_pop_rax();
            if (l_fp) {
                occ_emit_u8(0x66); occ_emit_u8(0x48); occ_emit_u8(0x0F); occ_emit_u8(0x6E); occ_emit_u8(0xC0);
                if (l != c) occ_emit_convert(l, c);
            } else {
                occ_emit_convert(l, c);
            }
            occ_emit_binop_fp(k, c);
            g_occ.last_in_xmm = true;
            l = c;
        } else {
            if (!occ_ty_is_ptr(l) && !occ_ty_is_ptr(r)) {
                OccTypeId c = occ_ty_usual_arith(l, r);
                if (occ_try_peep_binop_imm(k, c, push_off)) {
                    l = c;
                    g_occ.last_in_xmm = false;
                    continue;
                }
            }
            occ_emit_u8(0x48); occ_emit_u8(0x89); occ_emit_u8(0xC1); /* rcx = rhs */
            occ_emit_pop_rax(); /* rax = lhs */
            if (occ_ty_is_ptr(l) && !occ_ty_is_ptr(r)) {
                u32 es = occ_ty_elem_size(occ_ty_deref(l));
                if (es > 1) { occ_emit_u8(0x48); occ_emit_u8(0x69); occ_emit_u8(0xC9); occ_emit_i32((i32)es); }
                occ_emit_binop_int(k, l);
            } else if (k == TK_PLUS && !occ_ty_is_ptr(l) && occ_ty_is_ptr(r)) {
                u32 es = occ_ty_elem_size(occ_ty_deref(r));
                if (es > 1) { occ_emit_u8(0x48); occ_emit_u8(0x69); occ_emit_u8(0xC0); occ_emit_i32((i32)es); }
                occ_emit_binop_int(TK_PLUS, r);
                l = r;
            } else if (k == TK_MINUS && occ_ty_is_ptr(l) && occ_ty_is_ptr(r)) {
                occ_emit_u8(0x48); occ_emit_u8(0x29); occ_emit_u8(0xC8);
                u32 es = occ_ty_elem_size(occ_ty_deref(l));
                if (es > 1) {
                    occ_emit_u8(0x48); occ_emit_u8(0x99);
                    occ_emit_u8(0x48); occ_emit_u8(0xC7); occ_emit_u8(0xC1); occ_emit_i32((i32)es);
                    occ_emit_u8(0x48); occ_emit_u8(0xF7); occ_emit_u8(0xF9);
                }
                l = TYID_LONG;
            } else {
                OccTypeId c = occ_ty_usual_arith(l, r);
                occ_emit_binop_int(k, c);
                l = c;
            }
            g_occ.last_in_xmm = false;
        }
    }
    return l;
}

static OccTypeId parse_shift(void) {
    OccTypeId l = parse_add();
    for (;;) {
        u8 k = occ_tok_cur()->kind;
        if (k != TK_SHL && k != TK_SHR) break;
        g_occ.tok_pos++;
        l = occ_ty_promote(l);
        u32 push_off = g_occ.text_len;
        occ_emit_push_rax();
        (void)parse_add();
        if (!occ_try_peep_binop_imm(k, l, push_off)) {
            occ_emit_u8(0x48); occ_emit_u8(0x89); occ_emit_u8(0xC1);
            occ_emit_pop_rax();
            occ_emit_binop_int(k, l);
        }
    }
    return l;
}

static OccTypeId parse_rel(void) {
    OccTypeId l = parse_shift();
    for (;;) {
        u8 k = occ_tok_cur()->kind;
        if (k != TK_LT && k != TK_LE && k != TK_GT && k != TK_GE) break;
        g_occ.tok_pos++;
        bool l_fp = occ_ty_is_fp(l);
        if (l_fp) occ_emit_push_xmm0(); else occ_emit_push_rax();
        OccTypeId r = parse_shift();
        bool r_fp = occ_ty_is_fp(r);
        if (l_fp || r_fp) {
            OccTypeId c = occ_ty_usual_arith(l, r);
            if (!r_fp || r != c) occ_emit_convert(r, c);
            occ_emit_u8(0x66); occ_emit_u8(0x0F); occ_emit_u8(0x28); occ_emit_u8(0xC8);
            occ_emit_pop_rax();
            if (l_fp) {
                occ_emit_u8(0x66); occ_emit_u8(0x48); occ_emit_u8(0x0F); occ_emit_u8(0x6E); occ_emit_u8(0xC0);
                if (l != c) occ_emit_convert(l, c);
            } else occ_emit_convert(l, c);
            occ_emit_cmp_fp(k, c);
        } else {
            OccTypeId c = (occ_ty_is_ptr(l) || occ_ty_is_ptr(r)) ? TYID_ULONG : occ_ty_usual_arith(l, r);
            bool cmp32 = !occ_ty_is_ptr(c) && occ_ty_size(c) == 4 && g_occ.types[c].kind != TYK_BITINT;
            occ_emit_u8(0x48); occ_emit_u8(0x89); occ_emit_u8(0xC1);
            occ_emit_pop_rax();
            if (!cmp32) occ_emit_u8(0x48);
            occ_emit_u8(0x39); occ_emit_u8(0xC8); /* cmp eax/rax, ecx/rcx */
            bool uns = occ_ty_is_unsigned(c) || occ_ty_is_ptr(c);
            u8 cc = uns ? ((k == TK_LT) ? 0x92 : (k == TK_LE ? 0x96 : (k == TK_GT ? 0x97 : 0x93)))
                        : ((k == TK_LT) ? 0x9C : (k == TK_LE ? 0x9E : (k == TK_GT ? 0x9F : 0x9D)));
            occ_emit_u8(0x0F); occ_emit_u8(cc); occ_emit_u8(0xC0);
            occ_emit_u8(0x48); occ_emit_u8(0x0F); occ_emit_u8(0xB6); occ_emit_u8(0xC0);
        }
        g_occ.last_in_xmm = false;
        l = TYID_INT;
    }
    return l;
}

static OccTypeId parse_eq(void) {
    OccTypeId l = parse_rel();
    for (;;) {
        u8 k = occ_tok_cur()->kind;
        if (k != TK_EQEQ && k != TK_NEQ) break;
        g_occ.tok_pos++;
        bool l_fp = occ_ty_is_fp(l);
        if (l_fp) occ_emit_push_xmm0(); else occ_emit_push_rax();
        OccTypeId r = parse_rel();
        bool r_fp = occ_ty_is_fp(r);
        if (l_fp || r_fp) {
            OccTypeId c = occ_ty_usual_arith(l, r);
            if (!r_fp || r != c) occ_emit_convert(r, c);
            occ_emit_u8(0x66); occ_emit_u8(0x0F); occ_emit_u8(0x28); occ_emit_u8(0xC8);
            occ_emit_pop_rax();
            if (l_fp) {
                occ_emit_u8(0x66); occ_emit_u8(0x48); occ_emit_u8(0x0F); occ_emit_u8(0x6E); occ_emit_u8(0xC0);
                if (l != c) occ_emit_convert(l, c);
            } else occ_emit_convert(l, c);
            occ_emit_cmp_fp(k, c);
        } else {
            OccTypeId c = (occ_ty_is_ptr(l) || occ_ty_is_ptr(r)) ? TYID_ULONG : occ_ty_usual_arith(l, r);
            bool cmp32 = !occ_ty_is_ptr(c) && occ_ty_size(c) == 4 && g_occ.types[c].kind != TYK_BITINT;
            occ_emit_u8(0x48); occ_emit_u8(0x89); occ_emit_u8(0xC1);
            occ_emit_pop_rax();
            if (!cmp32) occ_emit_u8(0x48);
            occ_emit_u8(0x39); occ_emit_u8(0xC8); /* cmp eax/rax, ecx/rcx */
            occ_emit_u8(0x0F); occ_emit_u8(k == TK_EQEQ ? 0x94 : 0x95); occ_emit_u8(0xC0);
            occ_emit_u8(0x48); occ_emit_u8(0x0F); occ_emit_u8(0xB6); occ_emit_u8(0xC0);
        }
        g_occ.last_in_xmm = false;
        l = TYID_INT;
    }
    return l;
}

static OccTypeId parse_bit(u8 op, OccTypeId (*sub)(void)) {
    OccTypeId l = sub();
    while (occ_tok_match(op)) {
        u32 push_off = g_occ.text_len;
        occ_emit_push_rax();
        OccTypeId r = sub();
        OccTypeId c = occ_ty_usual_arith(l, r);
        if (!occ_try_peep_binop_imm(op, c, push_off)) {
            occ_emit_u8(0x48); occ_emit_u8(0x89); occ_emit_u8(0xC1);
            occ_emit_pop_rax();
            occ_emit_binop_int(op, c);
        }
        l = c;
    }
    return l;
}

static OccTypeId parse_band(void) { return parse_bit(TK_AMP, parse_eq); }
static OccTypeId parse_bxor(void) { return parse_bit(TK_CARET, parse_band); }
static OccTypeId parse_bor(void)  { return parse_bit(TK_PIPE, parse_bxor); }

static OccTypeId parse_land(void) {
    OccTypeId l = parse_bor();
    while (occ_tok_match(TK_ANDAND)) {
        occ_emit_to_bool(l);
        occ_emit_u8(0x48); occ_emit_u8(0x85); occ_emit_u8(0xC0);
        u32 jfalse = occ_emit_je();
        OccTypeId r = parse_bor();
        occ_emit_to_bool(r);
        u32 jend = occ_emit_jmp();
        occ_patch_rel32(jfalse, g_occ.text_len);
        occ_peep_barrier();
        occ_emit_mov_rax_imm(0);
        occ_patch_rel32(jend, g_occ.text_len);
        occ_peep_barrier();
        g_occ.last_in_xmm = false;
        l = TYID_INT;
    }
    return l;
}

static OccTypeId parse_lor(void) {
    OccTypeId l = parse_land();
    while (occ_tok_match(TK_OROR)) {
        occ_emit_to_bool(l);
        occ_emit_u8(0x48); occ_emit_u8(0x85); occ_emit_u8(0xC0);
        u32 jtrue = occ_emit_jne();
        OccTypeId r = parse_land();
        occ_emit_to_bool(r);
        u32 jend = occ_emit_jmp();
        occ_patch_rel32(jtrue, g_occ.text_len);
        occ_peep_barrier();
        occ_emit_mov_rax_imm(1);
        occ_patch_rel32(jend, g_occ.text_len);
        occ_peep_barrier();
        g_occ.last_in_xmm = false;
        l = TYID_INT;
    }
    return l;
}

static OccTypeId parse_tern(void) {
    OccTypeId l = parse_lor();
    if (occ_tok_match(TK_QMARK)) {
        occ_emit_to_bool(l);
        occ_emit_u8(0x48); occ_emit_u8(0x85); occ_emit_u8(0xC0);
        u32 jelse = occ_emit_je();
        OccTypeId t1 = parse_expr();
        occ_tok_expect(TK_COLON, "expected ':' in ternary");
        /* Probe t2 type so both branches convert to the exact common C type */
        u32 sp = g_occ.tok_pos, st = g_occ.text_len, spt = g_occ.patch_cnt, sd = g_occ.data_len, ss = g_occ.peep_saved;
        bool sf = g_occ.failed;
        g_occ.in_sizeof_eval = true;
        OccTypeId t2_probe = parse_tern();
        g_occ.in_sizeof_eval = false;
        g_occ.tok_pos = sp; g_occ.text_len = st; g_occ.patch_cnt = spt; g_occ.data_len = sd; g_occ.peep_saved = ss; g_occ.failed = sf;
        occ_peep_barrier();
        OccTypeId res_t = (occ_ty_is_arith(t1) && occ_ty_is_arith(t2_probe))
                              ? occ_ty_usual_arith(t1, t2_probe)
                              : t1;
        if (occ_ty_is_arith(t1) && occ_ty_is_arith(res_t)) {
            occ_emit_convert(t1, res_t);
            g_occ.last_in_xmm = occ_ty_is_fp(res_t);
        }
        u32 jend = occ_emit_jmp();
        occ_patch_rel32(jelse, g_occ.text_len);
        occ_peep_barrier();
        OccTypeId t2 = parse_tern();
        if (occ_ty_is_arith(t2) && occ_ty_is_arith(res_t)) {
            occ_emit_convert(t2, res_t);
            g_occ.last_in_xmm = occ_ty_is_fp(res_t);
        }
        occ_patch_rel32(jend, g_occ.text_len);
        occ_peep_barrier();
        l = res_t;
    }
    return l;
}

static bool is_assign_op(u8 k) {
    return k == TK_EQ || (k >= TK_PLUSEQ && k <= TK_SHREQ);
}

static OccTypeId parse_assign(void) {
    u32 sp = g_occ.tok_pos, st = g_occ.text_len, spt = g_occ.patch_cnt, sd = g_occ.data_len, ss = g_occ.peep_saved;
    bool sf = g_occ.failed;
    OccTypeId lt;
    if ((occ_tok_cur()->kind == TK_IDENT || occ_tok_cur()->kind == TK_STAR || occ_tok_cur()->kind == TK_LPAREN) &&
        parse_lvalue(&lt) && !g_occ.failed) {
        u8 op = occ_tok_cur()->kind;
        u8 bf_off = (u8)g_occ.last_bf_off, bf_w = g_occ.last_bf_width;
        if (is_assign_op(op)) {
            g_occ.tok_pos++;
            occ_emit_push_rax(); /* addr */
            bool l_fp = occ_ty_is_fp(lt);
            if (op == TK_EQ) {
                OccTypeId rt = parse_assign();
                if (l_fp) {
                    occ_emit_convert(rt, lt);
                    g_occ.last_in_xmm = true;
                } else if (occ_ty_is_agg(lt)) {
                    occ_emit_u8(0x48); occ_emit_u8(0x89); occ_emit_u8(0xC1); /* rcx = src addr */
                    occ_emit_pop_rax(); /* dst addr */
                    occ_emit_memcpy_rax_from_rcx(occ_ty_size(lt));
                    g_occ.last_in_xmm = false;
                    return lt;
                } else {
                    occ_emit_convert(rt, lt);
                    g_occ.last_in_xmm = false;
                }
            } else {
                if (l_fp) {
                    occ_emit_load(lt);
                    occ_emit_push_xmm0();
                    OccTypeId rt = parse_assign();
                    if (!occ_ty_is_fp(rt) || rt != lt) occ_emit_convert(rt, lt);
                    occ_emit_u8(0x66); occ_emit_u8(0x0F); occ_emit_u8(0x28); occ_emit_u8(0xC8);
                    occ_emit_pop_rax();
                    occ_emit_u8(0x66); occ_emit_u8(0x48); occ_emit_u8(0x0F); occ_emit_u8(0x6E); occ_emit_u8(0xC0);
                    occ_emit_binop_fp(op, lt);
                } else {
                    if (bf_w > 0) occ_emit_load_bf(lt, bf_off, bf_w);
                    else occ_emit_load(lt);
                    occ_emit_push_rax();
                    OccTypeId rt = parse_assign();
                    emit_value_as_rax(rt);
                    occ_emit_u8(0x48); occ_emit_u8(0x89); occ_emit_u8(0xC1);
                    occ_emit_pop_rax();
                    OccTypeId cty = (op == TK_SHLEQ || op == TK_SHREQ)
                                        ? occ_ty_promote(lt)
                                        : (occ_ty_is_ptr(lt) ? lt : occ_ty_usual_arith(lt, rt));
                    if ((op == TK_PLUSEQ || op == TK_MINUSEQ) && occ_ty_is_ptr(lt) && !occ_ty_is_ptr(rt)) {
                        u32 es = occ_ty_elem_size(occ_ty_deref(lt));
                        if (es > 1) { occ_emit_u8(0x48); occ_emit_u8(0x69); occ_emit_u8(0xC9); occ_emit_i32((i32)es); }
                    }
                    occ_emit_binop_int(op, cty);
                    if (!occ_ty_is_ptr(lt)) occ_emit_convert(cty, lt);
                }
            }
            if (l_fp) {
                occ_emit_pop_rax();
                occ_emit_store(lt);
                g_occ.last_in_xmm = true;
            } else {
                occ_emit_u8(0x48); occ_emit_u8(0x89); occ_emit_u8(0xC1);
                occ_emit_pop_rax();
                if (bf_w > 0) occ_emit_store_bf(lt, bf_off, bf_w);
                else occ_emit_store(lt);
                occ_emit_u8(0x48); occ_emit_u8(0x89); occ_emit_u8(0xC8);
                g_occ.last_in_xmm = false;
            }
            return lt;
        }
    }
    g_occ.tok_pos = sp; g_occ.text_len = st; g_occ.patch_cnt = spt; g_occ.data_len = sd; g_occ.peep_saved = ss; g_occ.failed = sf;
    occ_peep_barrier();
    return parse_tern();
}

static OccTypeId parse_expr(void) {
    OccTypeId t = parse_assign();
    while (occ_tok_match(TK_COMMA)) t = parse_assign();
    return t;
}

/* ==================== Initializers (Scalar, Brace, Designated, C23 Empty {}) ==================== */

static void emit_zero_local(i32 disp, u32 bytes) {
    occ_emit_lea_rbp(disp);
    occ_emit_u8(0x57); /* push rdi */
    occ_emit_u8(0x48); occ_emit_u8(0x89); occ_emit_u8(0xC7); /* rdi = dst */
    occ_emit_u8(0x31); occ_emit_u8(0xC0);                   /* eax = 0 */
    occ_emit_u8(0xB9); occ_emit_u32(bytes);
    occ_emit_u8(0xF3); occ_emit_u8(0xAA);                   /* rep stosb */
    occ_emit_u8(0x5F); /* pop rdi */
}

static void emit_init_obj(OccTypeId ty, i32 base_rbp, u64 static_va, bool is_static) {
    u32 sz = occ_ty_size(ty);
    if (occ_tok_match(TK_LBRACE)) {
        if (!is_static && sz > 0) emit_zero_local(base_rbp, sz);
        if (occ_tok_match(TK_RBRACE)) return; /* C23 empty initializer = {} */

        if (occ_ty_is_agg(ty)) {
            u16 ti = g_occ.types[ty].tag_idx;
            const OccTag *tg = &g_occ.tags[ti];
            u16 fidx = 0;
            while (!g_occ.failed && occ_tok_cur()->kind != TK_RBRACE && occ_tok_cur()->kind != TK_EOF) {
                u32 foff = 0; OccField fld; bool got_f = false;
                if (occ_tok_match(TK_DOT)) {
                    if (occ_tok_cur()->kind == TK_IDENT && occ_find_field(ti, occ_tok_str(occ_tok_cur()), &foff, &fld)) {
                        g_occ.tok_pos++;
                        occ_tok_match(TK_EQ);
                        got_f = true;
                    } else {
                        occ_fail("unknown field in designated initializer", occ_tok_cur()->line);
                        break;
                    }
                } else if (fidx < tg->field_cnt) {
                    fld = g_occ.fields[tg->field_start + fidx++];
                    foff = fld.byte_off;
                    got_f = true;
                }
                if (!got_f) break;
                if (occ_tok_cur()->kind == TK_LBRACE) {
                    emit_init_obj(fld.ty, base_rbp + (i32)foff, static_va + foff, is_static);
                } else {
                    OccTypeId rt = parse_assign();
                    if (occ_ty_is_fp(fld.ty)) {
                        if (!occ_ty_is_fp(rt) || rt != fld.ty) occ_emit_convert(rt, fld.ty);
                        if (is_static) occ_emit_mov_rax_imm(static_va + foff);
                        else occ_emit_lea_rbp(base_rbp + (i32)foff);
                        occ_emit_store(fld.ty);
                    } else if (occ_ty_is_agg(fld.ty)) {
                        occ_emit_u8(0x48); occ_emit_u8(0x89); occ_emit_u8(0xC1);
                        if (is_static) occ_emit_mov_rax_imm(static_va + foff);
                        else occ_emit_lea_rbp(base_rbp + (i32)foff);
                        occ_emit_memcpy_rax_from_rcx(occ_ty_size(fld.ty));
                    } else {
                        emit_value_as_rax(rt);
                        occ_emit_u8(0x48); occ_emit_u8(0x89); occ_emit_u8(0xC1);
                        if (is_static) occ_emit_mov_rax_imm(static_va + foff);
                        else occ_emit_lea_rbp(base_rbp + (i32)foff);
                        if (fld.bit_width > 0) occ_emit_store_bf(fld.ty, fld.bit_off, fld.bit_width);
                        else occ_emit_store(fld.ty);
                    }
                }
                if (!occ_tok_match(TK_COMMA)) break;
            }
            occ_tok_expect(TK_RBRACE, "expected '}'");
            return;
        }
        if (occ_ty_is_array(ty)) {
            OccTypeId et = g_occ.types[ty].elem_ty;
            u32 es = occ_ty_elem_size(et);
            i32 idx = 0;
            while (!g_occ.failed && occ_tok_cur()->kind != TK_RBRACE && occ_tok_cur()->kind != TK_EOF) {
                if (occ_tok_match(TK_LBRACK)) {
                    idx = (i32)eval_const_expr(NULL);
                    occ_tok_expect(TK_RBRACK, "expected ']'");
                    occ_tok_match(TK_EQ);
                }
                i32 off = idx * (i32)es;
                if (occ_tok_cur()->kind == TK_LBRACE) {
                    emit_init_obj(et, base_rbp + off, static_va + (u64)off, is_static);
                } else {
                    OccTypeId rt = parse_assign();
                    if (occ_ty_is_fp(et)) {
                        if (!occ_ty_is_fp(rt) || rt != et) occ_emit_convert(rt, et);
                        if (is_static) occ_emit_mov_rax_imm(static_va + (u64)off);
                        else occ_emit_lea_rbp(base_rbp + off);
                        occ_emit_store(et);
                    } else {
                        emit_value_as_rax(rt);
                        occ_emit_u8(0x48); occ_emit_u8(0x89); occ_emit_u8(0xC1);
                        if (is_static) occ_emit_mov_rax_imm(static_va + (u64)off);
                        else occ_emit_lea_rbp(base_rbp + off);
                        occ_emit_store(et);
                    }
                }
                idx++;
                if (!occ_tok_match(TK_COMMA)) break;
            }
            occ_tok_expect(TK_RBRACE, "expected '}'");
            return;
        }
        /* Scalar in braces: { expr } */
        OccTypeId rt = parse_assign();
        if (occ_ty_is_fp(ty)) {
            if (!occ_ty_is_fp(rt) || rt != ty) occ_emit_convert(rt, ty);
            if (is_static) occ_emit_mov_rax_imm(static_va); else occ_emit_lea_rbp(base_rbp);
            occ_emit_store(ty);
        } else {
            emit_value_as_rax(rt);
            occ_emit_u8(0x48); occ_emit_u8(0x89); occ_emit_u8(0xC1);
            if (is_static) occ_emit_mov_rax_imm(static_va); else occ_emit_lea_rbp(base_rbp);
            occ_emit_store(ty);
        }
        occ_tok_match(TK_COMMA);
        occ_tok_expect(TK_RBRACE, "expected '}'");
        return;
    }

    /* String literal array init: char s[] = "hello"; */
    if (occ_ty_is_array(ty) && occ_tok_cur()->kind == TK_STR) {
        OccTok *st = occ_tok_cur(); g_occ.tok_pos++;
        u32 copy_n = st->str_len + 1;
        if (sz > 0 && copy_n > sz) copy_n = sz;
        u64 sva = occ_data_add_str(occ_tok_str(st), st->str_len);
        occ_emit_mov_rax_imm(sva);
        occ_emit_u8(0x48); occ_emit_u8(0x89); occ_emit_u8(0xC1);
        if (is_static) occ_emit_mov_rax_imm(static_va); else occ_emit_lea_rbp(base_rbp);
        occ_emit_memcpy_rax_from_rcx(copy_n);
        return;
    }

    OccTypeId rt = parse_assign();
    if (occ_ty_is_agg(ty)) {
        occ_emit_u8(0x48); occ_emit_u8(0x89); occ_emit_u8(0xC1);
        if (is_static) occ_emit_mov_rax_imm(static_va); else occ_emit_lea_rbp(base_rbp);
        occ_emit_memcpy_rax_from_rcx(sz);
    } else if (occ_ty_is_fp(ty)) {
        occ_emit_convert(rt, ty);
        if (is_static) occ_emit_mov_rax_imm(static_va); else occ_emit_lea_rbp(base_rbp);
        occ_emit_store(ty);
    } else {
        occ_emit_convert(rt, ty);
        occ_emit_u8(0x48); occ_emit_u8(0x89); occ_emit_u8(0xC1);
        if (is_static) occ_emit_mov_rax_imm(static_va); else occ_emit_lea_rbp(base_rbp);
        occ_emit_store(ty);
    }
}

/* ==================== Statements, Named Loops, Switch, Goto & C2y Defer ==================== */

static void alloc_local_slot(const char *name, OccTypeId ty, u16 req_align) {
    if (g_occ.local_cnt >= OCC_MAX_LOCALS) { occ_fail("too many locals", occ_tok_cur()->line); return; }
    u32 sz = occ_ty_size(ty);
    u16 al = occ_ty_align(ty);
    if (req_align > al) al = req_align;
    if (al < 8) al = 8;
    if (sz < 8) sz = 8;
    g_occ.stack_bytes += (i32)sz;
    while (((u32)g_occ.stack_bytes % al) != 0) g_occ.stack_bytes++;
    if (g_occ.stack_bytes > g_occ.max_stack_bytes) g_occ.max_stack_bytes = g_occ.stack_bytes;
    OccLocal *lv = &g_occ.locals[g_occ.local_cnt++];
    psh_memset(lv, 0, sizeof(*lv));
    psh_copy_lim(lv->name, name, OCC_NAME_MAX);
    lv->ty = ty;
    lv->rbp_off = -g_occ.stack_bytes;
    lv->scope = g_occ.cur_scope;
}

static void emit_defers_down_to(i32 target_scope) {
    if (g_occ.in_defer || g_occ.defer_cnt == 0) return;
    u32 save_pos = g_occ.tok_pos;
    bool prev_in = g_occ.in_defer;
    g_occ.in_defer = true;
    for (i32 i = (i32)g_occ.defer_cnt - 1; i >= 0; i--) {
        if (g_occ.defers[i].scope < target_scope) break;
        g_occ.tok_pos = g_occ.defers[i].tok_start;
        parse_stmt();
    }
    g_occ.in_defer = prev_in;
    g_occ.tok_pos = save_pos;
}

static void parse_local_decl(void) {
    if (occ_tok_match(TK_STATIC_ASSERT)) { parse_static_assert(); return; }
    u8 storage = 0; u16 req_align = 0;
    OccTypeId base = parse_specifiers(&storage, &req_align);
    if (occ_tok_match(TK_SEMI)) return;

    if (storage & 4) { /* local typedef */
        do {
            char nm[OCC_NAME_MAX]; nm[0] = 0;
            OccTypeId ty = parse_declarator(base, nm, NULL);
            if (nm[0]) occ_add_typedef(nm, ty);
        } while (occ_tok_match(TK_COMMA));
        occ_tok_expect(TK_SEMI, "expected ';' after typedef");
        return;
    }

    do {
        /* Handle VLA bracket expression */
        OccTypeId ty = parse_ptrs(base);
        char name[OCC_NAME_MAX]; name[0] = 0;
        u32 vla_expr_pos = 0;
        bool is_vla = false;
        if (occ_tok_cur()->kind == TK_LPAREN && occ_tok_peek(1)->kind == TK_STAR) {
            /* function pointer local */
            ty = parse_declarator(base, name, NULL);
        } else {
            if (occ_tok_cur()->kind == TK_IDENT) {
                psh_copy_lim(name, occ_tok_str(occ_tok_cur()), sizeof(name));
                g_occ.tok_pos++;
            }
            if (occ_tok_match(TK_LBRACK)) {
                if (occ_tok_match(TK_RBRACK)) {
                    /* Infer array size from initializer below */
                    ty = occ_ty_array(ty, 0);
                } else {
                    u32 sp = g_occ.tok_pos;
                    bool sf = g_occ.failed;
                    char se[160]; psh_copy_lim(se, g_occ.err, sizeof(se));
                    i64 n = eval_const_expr(NULL);
                    if (!g_occ.failed && occ_tok_match(TK_RBRACK)) {
                        OccTypeId inner = parse_declarator_suffix(ty, false, false);
                        ty = occ_ty_array(inner, n > 0 ? (i32)n : 1);
                    } else {
                        g_occ.tok_pos = sp; g_occ.failed = sf; psh_copy_lim(g_occ.err, se, sizeof(g_occ.err));
                        vla_expr_pos = sp;
                        is_vla = true;
                        i32 bd = 1;
                        while (bd > 0 && occ_tok_cur()->kind != TK_EOF) {
                            u8 k = occ_tok_cur()->kind;
                            g_occ.tok_pos++;
                            if (k == TK_LBRACK) bd++;
                            else if (k == TK_RBRACK) bd--;
                        }
                        ty = occ_ty_vla(ty);
                    }
                }
            }
        }
        skip_attributes();

        /* Infer array length for char s[] = "..." or T a[] = { e0, e1, ... } */
        if (g_occ.types[ty].kind == TYK_ARRAY && g_occ.types[ty].arr_len == 0 &&
            occ_tok_cur()->kind == TK_EQ) {
            if (occ_tok_peek(1)->kind == TK_STR) {
                OccTok *st = occ_tok_peek(1);
                ty = occ_ty_array(g_occ.types[ty].elem_ty, (i32)(st->str_len + 1));
            } else if (occ_tok_peek(1)->kind == TK_LBRACE) {
                u32 p = g_occ.tok_pos + 2;
                i32 bd = 1;
                i32 cnt = 0;
                bool saw_tok = false;
                while (bd > 0 && p < g_occ.tok_cnt) {
                    u8 tk = g_occ.toks[p++].kind;
                    if (tk == TK_LBRACE) { bd++; saw_tok = true; }
                    else if (tk == TK_RBRACE) {
                        bd--;
                        if (bd == 0) { if (saw_tok) cnt++; break; }
                    } else if (tk == TK_COMMA && bd == 1) {
                        cnt++;
                        saw_tok = false;
                    } else if (bd == 1) {
                        saw_tok = true;
                    }
                }
                if (cnt < 1) cnt = 1;
                ty = occ_ty_array(g_occ.types[ty].elem_ty, cnt);
            }
        }

        /* C23 `auto x = expr;` type inference */
        if ((storage & 64) && occ_tok_cur()->kind == TK_EQ) {
            occ_tok_match(TK_EQ);
            u32 st = g_occ.text_len, sp = g_occ.patch_cnt, sd = g_occ.data_len, ss = g_occ.peep_saved;
            bool sf = g_occ.failed;
            u32 ep = g_occ.tok_pos;
            g_occ.in_sizeof_eval = true;
            ty = occ_ty_unqual(parse_assign());
            g_occ.in_sizeof_eval = false;
            g_occ.text_len = st; g_occ.patch_cnt = sp; g_occ.data_len = sd; g_occ.peep_saved = ss; g_occ.failed = sf;
            occ_peep_barrier();
            g_occ.tok_pos = ep;
            alloc_local_slot(name, ty, req_align);
            OccLocal *lv = &g_occ.locals[g_occ.local_cnt - 1];
            OccTypeId rt = parse_assign();
            if (occ_ty_is_fp(ty)) {
                if (!occ_ty_is_fp(rt) || rt != ty) occ_emit_convert(rt, ty);
                occ_emit_lea_rbp(lv->rbp_off);
                occ_emit_store(ty);
            } else {
                emit_value_as_rax(rt);
                occ_emit_u8(0x48); occ_emit_u8(0x89); occ_emit_u8(0xC1);
                occ_emit_lea_rbp(lv->rbp_off);
                occ_emit_store(ty);
            }
            continue;
        }

        /* C23 `constexpr` scalar local */
        if ((storage & 128) && occ_tok_match(TK_EQ) && occ_ty_is_int(ty)) {
            i64 cv = eval_const_expr(NULL);
            alloc_local_slot(name, ty, req_align);
            OccLocal *lv = &g_occ.locals[g_occ.local_cnt - 1];
            lv->is_const_val = 1;
            lv->const_ival = cv;
            continue;
        }

        if (is_vla) {
            alloc_local_slot(name, ty, 8);
            OccLocal *lv = &g_occ.locals[g_occ.local_cnt - 1];
            lv->is_vla = 1;
            g_occ.stack_bytes += 8;
            if (g_occ.stack_bytes > g_occ.max_stack_bytes) g_occ.max_stack_bytes = g_occ.stack_bytes;
            lv->vla_size_rbp = -g_occ.stack_bytes;
            u32 after = g_occ.tok_pos;
            g_occ.tok_pos = vla_expr_pos;
            OccTypeId et = parse_expr();
            emit_value_as_rax(et);
            g_occ.tok_pos = after;
            u32 es = occ_ty_elem_size(g_occ.types[ty].elem_ty);
            if (es > 1) { occ_emit_u8(0x48); occ_emit_u8(0x69); occ_emit_u8(0xC0); occ_emit_i32((i32)es); }
            /* Save byte size in vla_size_rbp, allocate 16B-aligned chunk from rsp */
            occ_emit_u8(0x48); occ_emit_u8(0x89); occ_emit_u8(0xC1);
            occ_emit_lea_rbp(lv->vla_size_rbp);
            occ_emit_store(TYID_ULONG);
            occ_emit_u8(0x48); occ_emit_u8(0x89); occ_emit_u8(0xC8); /* rax = bytes */
            occ_emit_u8(0x48); occ_emit_u8(0x83); occ_emit_u8(0xC0); occ_emit_u8(15);
            occ_emit_u8(0x48); occ_emit_u8(0x83); occ_emit_u8(0xE0); occ_emit_u8(0xF0);
            occ_emit_u8(0x48); occ_emit_u8(0x29); occ_emit_u8(0xC4); /* sub rsp, rax */
            occ_emit_u8(0x48); occ_emit_u8(0x89); occ_emit_u8(0xE1); /* rcx = rsp */
            occ_emit_lea_rbp(lv->rbp_off);
            occ_emit_store(TYID_VOID_PTR);
            continue;
        }

        if (storage & 1) { /* static local */
            u64 sva = occ_bss_alloc(occ_ty_size(ty) < 8 ? 8 : occ_ty_size(ty), occ_ty_align(ty));
            if (g_occ.local_cnt < OCC_MAX_LOCALS) {
                OccLocal *lv = &g_occ.locals[g_occ.local_cnt++];
                psh_memset(lv, 0, sizeof(*lv));
                psh_copy_lim(lv->name, name, OCC_NAME_MAX);
                lv->ty = ty;
                lv->is_static = 1;
                lv->static_va = sva;
                lv->scope = g_occ.cur_scope;
            }
            if (occ_tok_match(TK_EQ)) {
                /* Initialize once using hidden static guard byte in BSS */
                u64 gva = occ_bss_alloc(8, 8);
                occ_emit_mov_rax_imm(gva);
                occ_emit_load(TYID_INT);
                occ_emit_u8(0x85); occ_emit_u8(0xC0);
                u32 jskip = occ_emit_jne();
                emit_init_obj(ty, 0, sva, true);
                occ_emit_mov_rax_imm(1);
                occ_emit_u8(0x48); occ_emit_u8(0x89); occ_emit_u8(0xC1);
                occ_emit_mov_rax_imm(gva);
                occ_emit_store(TYID_INT);
                occ_patch_rel32(jskip, g_occ.text_len);
                occ_peep_barrier();
            }
            continue;
        }

        alloc_local_slot(name, ty, req_align);
        OccLocal *lv = &g_occ.locals[g_occ.local_cnt - 1];
        if (occ_tok_match(TK_EQ)) {
            emit_init_obj(lv->ty, lv->rbp_off, 0, false);
        }
    } while (occ_tok_match(TK_COMMA));
    occ_tok_expect(TK_SEMI, "expected ';'");
}

static void parse_block(bool is_func_body) {
    (void)is_func_body;
    occ_tok_expect(TK_LBRACE, "expected '{'");
    g_occ.cur_scope++;
    u32 save_locals = g_occ.local_cnt;
    i32 save_stack = g_occ.stack_bytes;
    u32 save_defers = g_occ.defer_cnt;
    while (!g_occ.failed && occ_tok_cur()->kind != TK_RBRACE && occ_tok_cur()->kind != TK_EOF) {
        u32 before = g_occ.tok_pos;
        skip_attributes();
        if (occ_tok_cur()->kind == TK_RBRACE) break;
        if (occ_tok_match(TK_STATIC_ASSERT)) { parse_static_assert(); continue; }
        /* C23 labels before declarations! */
        if (occ_tok_cur()->kind == TK_IDENT && occ_tok_peek(1)->kind == TK_COLON) {
            parse_stmt();
            if (g_occ.tok_pos == before && !g_occ.failed) { occ_fail("unexpected token", occ_tok_cur()->line); break; }
            continue;
        }
        if (is_type_start(occ_tok_cur()->kind)) parse_local_decl();
        else parse_stmt();
        if (g_occ.tok_pos == before && !g_occ.failed) { occ_fail("unexpected token", occ_tok_cur()->line); break; }
    }
    emit_defers_down_to(g_occ.cur_scope);
    g_occ.defer_cnt = save_defers;
    occ_tok_expect(TK_RBRACE, "expected '}'");
    g_occ.local_cnt = save_locals;
    g_occ.stack_bytes = save_stack;
    g_occ.cur_scope--;
}

static void parse_switch_stmt(const char *opt_label) {
    if (g_occ.loop_depth >= OCC_MAX_LOOPS) { occ_fail("nesting too deep", occ_tok_cur()->line); return; }
    occ_tok_expect(TK_LPAREN, "expected '(' after switch");
    g_occ.cur_scope++;
    u32 save_locals = g_occ.local_cnt;
    i32 save_stack = g_occ.stack_bytes;
    if (is_type_start(occ_tok_cur()->kind)) parse_local_decl();
    OccTypeId ct = parse_expr();
    emit_value_as_rax(ct);
    occ_tok_expect(TK_RPAREN, "expected ')' after switch condition");

    g_occ.stack_bytes += 8;
    if (g_occ.stack_bytes > g_occ.max_stack_bytes) g_occ.max_stack_bytes = g_occ.stack_bytes;
    i32 sw_rbp = -g_occ.stack_bytes;
    occ_emit_u8(0x48); occ_emit_u8(0x89); occ_emit_u8(0xC1);
    occ_emit_lea_rbp(sw_rbp);
    occ_emit_store(TYID_LONG);

    OccLoop *lp = &g_occ.loops[g_occ.loop_depth++];
    psh_memset(lp, 0, sizeof(*lp));
    lp->is_switch = 1;
    lp->scope = g_occ.cur_scope;
    if (opt_label) psh_copy_lim(lp->label, opt_label, OCC_NAME_MAX);

    /* Collect case/default targets in a fast jump-table style dispatch */
    u32 jdispatch = occ_emit_jmp();
    typedef struct { i64 lo; i64 hi; u32 target; u8 is_def; } SwCase;
    SwCase cases[48];
    u32 case_cnt = 0;
    bool has_def = false;
    u32 def_off = 0;

    occ_tok_expect(TK_LBRACE, "expected '{' after switch");
    while (!g_occ.failed && occ_tok_cur()->kind != TK_RBRACE && occ_tok_cur()->kind != TK_EOF) {
        u32 before = g_occ.tok_pos;
        if (occ_tok_match(TK_CASE)) {
            i64 lo = eval_const_expr(NULL);
            i64 hi = lo;
            if (occ_tok_match(TK_ELLIPSIS)) hi = eval_const_expr(NULL); /* C2y case lo ... hi: */
            occ_tok_expect(TK_COLON, "expected ':' after case");
            occ_peep_barrier();
            if (case_cnt < 48) {
                cases[case_cnt].lo = lo; cases[case_cnt].hi = hi;
                cases[case_cnt].target = g_occ.text_len; cases[case_cnt].is_def = 0;
                case_cnt++;
            }
            continue;
        }
        if (occ_tok_match(TK_DEFAULT)) {
            occ_tok_expect(TK_COLON, "expected ':' after default");
            occ_peep_barrier();
            has_def = true;
            def_off = g_occ.text_len;
            continue;
        }
        if (is_type_start(occ_tok_cur()->kind)) parse_local_decl();
        else parse_stmt();
        if (g_occ.tok_pos == before && !g_occ.failed) { occ_fail("unexpected token", occ_tok_cur()->line); break; }
    }
    occ_tok_expect(TK_RBRACE, "expected '}' after switch");
    u32 jend = occ_emit_jmp();

    /* Emit dispatch comparisons */
    occ_patch_rel32(jdispatch, g_occ.text_len);
    occ_peep_barrier();
    occ_emit_lea_rbp(sw_rbp);
    occ_emit_load(TYID_LONG);
    for (u32 i = 0; i < case_cnt; i++) {
        if (cases[i].lo == cases[i].hi) {
            occ_emit_u8(0x48); occ_emit_u8(0xB9); occ_emit_u64((u64)cases[i].lo);
            occ_emit_u8(0x48); occ_emit_u8(0x39); occ_emit_u8(0xC8);
            occ_patch_rel32(occ_emit_je(), cases[i].target);
        } else {
            occ_emit_u8(0x48); occ_emit_u8(0xB9); occ_emit_u64((u64)cases[i].lo);
            occ_emit_u8(0x48); occ_emit_u8(0x39); occ_emit_u8(0xC8);
            occ_emit_u8(0x0F); occ_emit_u8(0x8C); /* jl skip */
            u32 jskip = g_occ.text_len; occ_emit_u32(0);
            occ_emit_u8(0x48); occ_emit_u8(0xB9); occ_emit_u64((u64)cases[i].hi);
            occ_emit_u8(0x48); occ_emit_u8(0x39); occ_emit_u8(0xC8);
            occ_emit_u8(0x0F); occ_emit_u8(0x8E); /* jle target */
            u32 po = g_occ.text_len; occ_emit_u32(0);
            occ_patch_rel32(po, cases[i].target);
            occ_patch_rel32(jskip, g_occ.text_len);
            occ_peep_barrier();
        }
    }
    if (has_def) occ_patch_rel32(occ_emit_jmp(), def_off);
    occ_patch_rel32(jend, g_occ.text_len);
    for (u32 i = 0; i < lp->break_cnt; i++) occ_patch_rel32(lp->break_offs[i], g_occ.text_len);
    occ_peep_barrier();
    g_occ.loop_depth--;
    g_occ.local_cnt = save_locals;
    g_occ.stack_bytes = save_stack;
    g_occ.cur_scope--;
}

static void parse_stmt(void) {
    if (g_occ.failed) return;
    if (g_occ.depth > OCC_MAX_DEPTH) { occ_fail("statement nesting too deep", occ_tok_cur()->line); return; }
    g_occ.depth++;
    skip_attributes();
    u8 k = occ_tok_cur()->kind;

    /* Label or C2y named loop (`outer: for (...)`) */
    if (k == TK_IDENT && occ_tok_peek(1)->kind == TK_COLON) {
        char lname[OCC_NAME_MAX];
        psh_copy_lim(lname, occ_tok_str(occ_tok_cur()), sizeof(lname));
        g_occ.tok_pos += 2;
        u8 nk = occ_tok_cur()->kind;
        if (nk == TK_FOR || nk == TK_WHILE || nk == TK_DO || nk == TK_SWITCH) {
            psh_copy_lim(g_occ.pending_loop_label, lname, OCC_NAME_MAX);
            g_occ.has_pending_loop_label = true;
            parse_stmt();
            g_occ.depth--;
            return;
        }
        /* Regular goto label */
        occ_peep_barrier();
        for (u32 i = 0; i < g_occ.label_cnt; i++) {
            if (psh_strcmp(g_occ.labels[i].name, lname) == 0) {
                occ_fail("duplicate label", occ_tok_cur()->line);
                g_occ.depth--;
                return;
            }
        }
        if (g_occ.label_cnt < OCC_MAX_LABELS) {
            OccGotoLabel *gl = &g_occ.labels[g_occ.label_cnt++];
            psh_copy_lim(gl->name, lname, OCC_NAME_MAX);
            gl->text_off = g_occ.text_len;
            gl->scope = g_occ.cur_scope;
        }
        /* C23 allows label at end of compound block before '}' */
        if (occ_tok_cur()->kind != TK_RBRACE) {
            if (is_type_start(occ_tok_cur()->kind)) parse_local_decl();
            else parse_stmt();
        }
        g_occ.depth--;
        return;
    }

    char loop_lbl[OCC_NAME_MAX]; loop_lbl[0] = 0;
    if (g_occ.has_pending_loop_label) {
        psh_copy_lim(loop_lbl, g_occ.pending_loop_label, OCC_NAME_MAX);
        g_occ.has_pending_loop_label = false;
    }

    if (k == TK_LBRACE) {
        parse_block(false);
    } else if (occ_tok_match(TK_SEMI)) {
        /* empty */
    } else if (occ_tok_match(TK_DEFER)) {
        if (g_occ.in_defer) { occ_fail("nested defer not allowed", occ_tok_cur()->line); g_occ.depth--; return; }
        u32 ds = g_occ.tok_pos;
        /* Skip defer statement body without emitting it now */
        if (occ_tok_cur()->kind == TK_LBRACE) {
            i32 d = 1; g_occ.tok_pos++;
            while (d > 0 && occ_tok_cur()->kind != TK_EOF) {
                u8 tk = occ_tok_cur()->kind;
                if (tk == TK_RETURN || tk == TK_BREAK || tk == TK_CONTINUE || tk == TK_GOTO) {
                    occ_fail("jump statement cannot escape defer body", occ_tok_cur()->line);
                    break;
                }
                g_occ.tok_pos++;
                if (tk == TK_LBRACE) d++;
                else if (tk == TK_RBRACE) d--;
            }
        } else {
            while (occ_tok_cur()->kind != TK_SEMI && occ_tok_cur()->kind != TK_EOF) {
                u8 tk = occ_tok_cur()->kind;
                if (tk == TK_RETURN || tk == TK_BREAK || tk == TK_CONTINUE || tk == TK_GOTO) {
                    occ_fail("jump statement cannot escape defer body", occ_tok_cur()->line);
                    break;
                }
                g_occ.tok_pos++;
            }
            occ_tok_match(TK_SEMI);
        }
        if (g_occ.defer_cnt < OCC_MAX_DEFERS) {
            g_occ.defers[g_occ.defer_cnt].tok_start = ds;
            g_occ.defers[g_occ.defer_cnt].tok_end = g_occ.tok_pos;
            g_occ.defers[g_occ.defer_cnt].scope = g_occ.cur_scope;
            g_occ.defer_cnt++;
        } else {
            occ_fail("too many defer statements", occ_tok_cur()->line);
        }
    } else if (occ_tok_match(TK_RETURN)) {
        if (g_occ.in_defer) { occ_fail("return inside defer not allowed", occ_tok_cur()->line); g_occ.depth--; return; }
        OccTypeId fn_ret = g_occ.funcs[g_occ.cur_func_idx].ret_ty;
        bool has_val = (occ_tok_cur()->kind != TK_SEMI);
        bool is_fp_ret = false;
        OccTypeId rt = TYID_VOID;
        if (has_val) {
            rt = parse_expr();
            if (g_occ.has_sret) {
                occ_emit_u8(0x48); occ_emit_u8(0x89); occ_emit_u8(0xC1); /* rcx = &returned_struct */
                occ_emit_lea_rbp(g_occ.sret_rbp);
                occ_emit_load(TYID_VOID_PTR);                          /* rax = sret_ptr */
                occ_emit_memcpy_rax_from_rcx(occ_ty_size(fn_ret));
                is_fp_ret = false;
            } else {
                occ_emit_convert(rt, fn_ret);
                is_fp_ret = occ_ty_is_fp(fn_ret);
                g_occ.last_in_xmm = is_fp_ret;
            }
        }
        occ_tok_expect(TK_SEMI, "expected ';' after return");
        if (g_occ.defer_cnt > 0) {
            if (has_val && !g_occ.has_sret) {
                if (is_fp_ret) occ_emit_push_xmm0(); else occ_emit_push_rax();
            }
            emit_defers_down_to(1);
            if (has_val && !g_occ.has_sret) {
                if (is_fp_ret) {
                    occ_emit_pop_rax();
                    occ_emit_u8(0x66); occ_emit_u8(0x48); occ_emit_u8(0x0F); occ_emit_u8(0x6E); occ_emit_u8(0xC0);
                } else occ_emit_pop_rax();
            }
        }
        if (g_occ.has_sret) {
            occ_emit_lea_rbp(g_occ.sret_rbp);
            occ_emit_load(TYID_VOID_PTR);
        }
        if (g_occ.ret_patch_cnt < OCC_MAX_LOOP_JMP) {
            g_occ.ret_patches[g_occ.ret_patch_cnt++] = occ_emit_jmp();
        } else {
            occ_fail("too many return statements in function", occ_tok_cur()->line);
        }
    } else if (occ_tok_match(TK_GOTO)) {
        if (g_occ.in_defer) { occ_fail("goto inside defer not allowed", occ_tok_cur()->line); g_occ.depth--; return; }
        if (occ_tok_cur()->kind != TK_IDENT) { occ_fail("expected label after goto", occ_tok_cur()->line); g_occ.depth--; return; }
        char target[OCC_NAME_MAX];
        psh_copy_lim(target, occ_tok_str(occ_tok_cur()), sizeof(target));
        g_occ.tok_pos++;
        occ_tok_expect(TK_SEMI, "expected ';' after goto");
        if (g_occ.goto_cnt < OCC_MAX_GOTOS) {
            OccGotoPatch *gp = &g_occ.gotos[g_occ.goto_cnt++];
            psh_copy_lim(gp->name, target, OCC_NAME_MAX);
            gp->jmp_off = occ_emit_jmp();
            gp->scope = g_occ.cur_scope;
            gp->line = occ_tok_cur()->line;
        }
    } else if (occ_tok_match(TK_BREAK)) {
        char tgt[OCC_NAME_MAX]; tgt[0] = 0;
        if (occ_tok_cur()->kind == TK_IDENT) {
            psh_copy_lim(tgt, occ_tok_str(occ_tok_cur()), sizeof(tgt));
            g_occ.tok_pos++;
        }
        occ_tok_expect(TK_SEMI, "expected ';' after break");
        i32 idx = -1;
        if (tgt[0]) {
            for (i32 i = (i32)g_occ.loop_depth - 1; i >= 0; i--) {
                if (psh_strcmp(g_occ.loops[i].label, tgt) == 0) { idx = i; break; }
            }
        } else if (g_occ.loop_depth > 0) idx = (i32)g_occ.loop_depth - 1;
        if (idx < 0) occ_fail("break outside loop or unknown label", occ_tok_cur()->line);
        else {
            emit_defers_down_to(g_occ.loops[idx].scope);
            OccLoop *lp = &g_occ.loops[idx];
            if (lp->break_cnt < OCC_MAX_LOOP_JMP) lp->break_offs[lp->break_cnt++] = occ_emit_jmp();
        }
    } else if (occ_tok_match(TK_CONTINUE)) {
        char tgt[OCC_NAME_MAX]; tgt[0] = 0;
        if (occ_tok_cur()->kind == TK_IDENT) {
            psh_copy_lim(tgt, occ_tok_str(occ_tok_cur()), sizeof(tgt));
            g_occ.tok_pos++;
        }
        occ_tok_expect(TK_SEMI, "expected ';' after continue");
        i32 idx = -1;
        for (i32 i = (i32)g_occ.loop_depth - 1; i >= 0; i--) {
            if (g_occ.loops[i].is_switch) continue;
            if (!tgt[0] || psh_strcmp(g_occ.loops[i].label, tgt) == 0) { idx = i; break; }
        }
        if (idx < 0) occ_fail("continue outside loop or unknown label", occ_tok_cur()->line);
        else {
            emit_defers_down_to(g_occ.loops[idx].scope);
            OccLoop *lp = &g_occ.loops[idx];
            if (lp->cont_cnt < OCC_MAX_LOOP_JMP) lp->cont_offs[lp->cont_cnt++] = occ_emit_jmp();
        }
    } else if (occ_tok_match(TK_SWITCH)) {
        parse_switch_stmt(loop_lbl);
    } else if (occ_tok_match(TK_IF)) {
        occ_tok_expect(TK_LPAREN, "expected '(' after if");
        g_occ.cur_scope++;
        u32 save_locals = g_occ.local_cnt;
        i32 save_stack = g_occ.stack_bytes;
        /* C2y `if (int x = f(); x > 0)` */
        if (is_type_start(occ_tok_cur()->kind)) parse_local_decl();
        OccTypeId ct = parse_expr();
        occ_emit_to_bool(ct);
        occ_tok_expect(TK_RPAREN, "expected ')' after if condition");
        occ_emit_u8(0x48); occ_emit_u8(0x85); occ_emit_u8(0xC0);
        u32 jelse = occ_emit_je();
        parse_stmt();
        if (occ_tok_match(TK_ELSE)) {
            u32 jend = occ_emit_jmp();
            occ_patch_rel32(jelse, g_occ.text_len);
            occ_peep_barrier();
            parse_stmt();
            occ_patch_rel32(jend, g_occ.text_len);
        } else {
            occ_patch_rel32(jelse, g_occ.text_len);
        }
        occ_peep_barrier();
        g_occ.local_cnt = save_locals;
        g_occ.stack_bytes = save_stack;
        g_occ.cur_scope--;
    } else if (occ_tok_match(TK_WHILE)) {
        if (g_occ.loop_depth >= OCC_MAX_LOOPS) { occ_fail("loops too deep", occ_tok_cur()->line); g_occ.depth--; return; }
        OccLoop *lp = &g_occ.loops[g_occ.loop_depth++];
        psh_memset(lp, 0, sizeof(*lp));
        lp->scope = g_occ.cur_scope + 1;
        psh_copy_lim(lp->label, loop_lbl, OCC_NAME_MAX);
        occ_peep_barrier();
        u32 top = g_occ.text_len;
        occ_tok_expect(TK_LPAREN, "expected '(' after while");
        OccTypeId ct = parse_expr();
        occ_emit_to_bool(ct);
        occ_tok_expect(TK_RPAREN, "expected ')'");
        occ_emit_u8(0x48); occ_emit_u8(0x85); occ_emit_u8(0xC0);
        u32 jexit = occ_emit_je();
        parse_stmt();
        occ_patch_rel32(occ_emit_jmp(), top);
        occ_patch_rel32(jexit, g_occ.text_len);
        occ_peep_barrier();
        for (u32 i = 0; i < lp->break_cnt; i++) occ_patch_rel32(lp->break_offs[i], g_occ.text_len);
        for (u32 i = 0; i < lp->cont_cnt; i++) occ_patch_rel32(lp->cont_offs[i], top);
        g_occ.loop_depth--;
    } else if (occ_tok_match(TK_DO)) {
        if (g_occ.loop_depth >= OCC_MAX_LOOPS) { occ_fail("loops too deep", occ_tok_cur()->line); g_occ.depth--; return; }
        OccLoop *lp = &g_occ.loops[g_occ.loop_depth++];
        psh_memset(lp, 0, sizeof(*lp));
        lp->scope = g_occ.cur_scope + 1;
        psh_copy_lim(lp->label, loop_lbl, OCC_NAME_MAX);
        occ_peep_barrier();
        u32 top = g_occ.text_len;
        parse_stmt();
        occ_peep_barrier();
        u32 cond_pos = g_occ.text_len;
        occ_tok_expect(TK_WHILE, "expected while after do");
        occ_tok_expect(TK_LPAREN, "expected '('");
        OccTypeId ct = parse_expr();
        occ_emit_to_bool(ct);
        occ_tok_expect(TK_RPAREN, "expected ')'");
        occ_tok_expect(TK_SEMI, "expected ';'");
        occ_emit_u8(0x48); occ_emit_u8(0x85); occ_emit_u8(0xC0);
        occ_patch_rel32(occ_emit_jne(), top);
        occ_peep_barrier();
        for (u32 i = 0; i < lp->break_cnt; i++) occ_patch_rel32(lp->break_offs[i], g_occ.text_len);
        for (u32 i = 0; i < lp->cont_cnt; i++) occ_patch_rel32(lp->cont_offs[i], cond_pos);
        g_occ.loop_depth--;
    } else if (occ_tok_match(TK_FOR)) {
        if (g_occ.loop_depth >= OCC_MAX_LOOPS) { occ_fail("loops too deep", occ_tok_cur()->line); g_occ.depth--; return; }
        g_occ.cur_scope++;
        u32 save_locals = g_occ.local_cnt;
        i32 save_stack = g_occ.stack_bytes;
        occ_tok_expect(TK_LPAREN, "expected '(' after for");
        if (is_type_start(occ_tok_cur()->kind)) parse_local_decl();
        else if (!occ_tok_match(TK_SEMI)) { (void)parse_expr(); occ_tok_expect(TK_SEMI, "expected ';'"); }
        occ_peep_barrier();
        u32 cond_top = g_occ.text_len;
        u32 jexit = 0;
        bool has_cond = (occ_tok_cur()->kind != TK_SEMI);
        if (has_cond) {
            OccTypeId ct = parse_expr();
            occ_emit_to_bool(ct);
            occ_emit_u8(0x48); occ_emit_u8(0x85); occ_emit_u8(0xC0);
            jexit = occ_emit_je();
        }
        occ_tok_expect(TK_SEMI, "expected ';'");
        u32 jbody = occ_emit_jmp();
        occ_peep_barrier();
        u32 inc_top = g_occ.text_len;
        if (occ_tok_cur()->kind != TK_RPAREN) (void)parse_expr();
        occ_patch_rel32(occ_emit_jmp(), cond_top);
        occ_tok_expect(TK_RPAREN, "expected ')'");
        occ_patch_rel32(jbody, g_occ.text_len);
        occ_peep_barrier();

        OccLoop *lp = &g_occ.loops[g_occ.loop_depth++];
        psh_memset(lp, 0, sizeof(*lp));
        lp->scope = g_occ.cur_scope + 1;
        psh_copy_lim(lp->label, loop_lbl, OCC_NAME_MAX);
        parse_stmt();
        occ_patch_rel32(occ_emit_jmp(), inc_top);
        occ_peep_barrier();
        if (has_cond) occ_patch_rel32(jexit, g_occ.text_len);
        for (u32 i = 0; i < lp->break_cnt; i++) occ_patch_rel32(lp->break_offs[i], g_occ.text_len);
        for (u32 i = 0; i < lp->cont_cnt; i++) occ_patch_rel32(lp->cont_offs[i], inc_top);
        g_occ.loop_depth--;
        g_occ.local_cnt = save_locals;
        g_occ.stack_bytes = save_stack;
        g_occ.cur_scope--;
    } else {
        (void)parse_expr();
        occ_tok_expect(TK_SEMI, "expected ';'");
    }
    g_occ.depth--;
}

/* ==================== Top-Level Parsing ==================== */

static void parse_top(void) {
    skip_attributes();
    if (occ_tok_cur()->kind == TK_EOF) return;
    if (occ_tok_match(TK_SEMI)) return;
    if (occ_tok_match(TK_STATIC_ASSERT)) { parse_static_assert(); return; }

    u8 storage = 0; u16 req_align = 0;
    OccTypeId base = parse_specifiers(&storage, &req_align);
    if (occ_tok_match(TK_SEMI)) return; /* struct/union/enum definition */

    if (storage & 4) { /* typedef */
        do {
            char nm[OCC_NAME_MAX]; nm[0] = 0;
            OccTypeId ty = parse_declarator(base, nm, NULL);
            if (nm[0]) occ_add_typedef(nm, ty);
        } while (occ_tok_match(TK_COMMA));
        occ_tok_expect(TK_SEMI, "expected ';' after typedef");
        return;
    }

    char name[OCC_NAME_MAX]; name[0] = 0;
    OccTypeId ret_ty = parse_ptrs(base);
    if (occ_tok_cur()->kind != TK_IDENT) {
        occ_fail("expected declaration name", occ_tok_cur()->line);
        return;
    }
    psh_copy_lim(name, occ_tok_str(occ_tok_cur()), sizeof(name));
    g_occ.tok_pos++;

    if (occ_tok_match(TK_LPAREN)) {
        u32 fid = occ_add_or_get_func(name);
        OccFunc *fn = &g_occ.funcs[fid];
        fn->ret_ty = ret_ty;
        fn->is_static = (storage & 1) ? 1 : 0;
        fn->is_inline = (storage & 8) ? 1 : 0;
        fn->is_noreturn = (storage & 16) ? 1 : 0;

        char pnames[OCC_MAX_FSIG_PARAMS][OCC_NAME_MAX];
        OccTypeId ptys[OCC_MAX_FSIG_PARAMS];
        u32 nparams = 0;
        bool is_var = false;
        if (occ_tok_cur()->kind != TK_RPAREN) {
            if (occ_tok_cur()->kind == TK_VOID && occ_tok_peek(1)->kind == TK_RPAREN) {
                g_occ.tok_pos++;
            } else {
                for (;;) {
                    if (occ_tok_match(TK_ELLIPSIS)) { is_var = true; break; }
                    u8 pst = 0; u16 pal = 0;
                    OccTypeId pb = parse_specifiers(&pst, &pal);
                    char pn[OCC_NAME_MAX]; pn[0] = 0;
                    OccTypeId pt = parse_declarator(pb, pn, NULL);
                    pt = occ_ty_decay(pt);
                    if (nparams < OCC_MAX_FSIG_PARAMS) {
                        ptys[nparams] = pt;
                        psh_copy_lim(pnames[nparams], pn, OCC_NAME_MAX);
                        nparams++;
                    }
                    if (!occ_tok_match(TK_COMMA)) break;
                }
            }
        }
        occ_tok_expect(TK_RPAREN, "expected ')'");
        skip_attributes();
        fn->nparams = (u8)nparams;
        fn->is_variadic = is_var ? 1 : 0;
        OccTypeId sig_t = occ_ty_func(ret_ty, ptys, (u8)nparams, is_var);
        fn->sig_idx = (u16)(g_occ.types[sig_t].tag_idx + 1);
        if (occ_tok_match(TK_SEMI)) return; /* forward declaration */

        occ_peep_barrier();
        fn->defined = 1;
        fn->text_off = g_occ.text_len;
        if (psh_strcmp(name, "main") == 0) g_occ.has_main = true;

        g_occ.cur_func_idx = fid;
        g_occ.local_cnt = 0;
        g_occ.stack_bytes = 0;
        g_occ.max_stack_bytes = 0;
        g_occ.ret_patch_cnt = 0;
        g_occ.loop_depth = 0;
        g_occ.defer_cnt = 0;
        g_occ.label_cnt = 0;
        g_occ.goto_cnt = 0;
        g_occ.cur_scope = 0;
        g_occ.eval_sp_delta = 0;

        /* Prologue */
        occ_emit_u8(0x55);
        occ_emit_u8(0x48); occ_emit_u8(0x89); occ_emit_u8(0xE5);
        occ_emit_u8(0x48); occ_emit_u8(0x81); occ_emit_u8(0xEC);
        u32 frame_patch = g_occ.text_len;
        occ_emit_u32(0);

        /* If variadic, allocate 176B SysV register save area (16B aligned) and spill rdi..r9, xmm0..xmm7 */
        g_occ.va_save_rbp = 0;
        g_occ.va_init_gp_off = 0;
        g_occ.va_init_fp_off = 48;
        g_occ.va_init_ovf_off = 16;
        if (is_var) {
            g_occ.stack_bytes += 176;
            while ((g_occ.stack_bytes & 15) != 0) g_occ.stack_bytes++;
            if (g_occ.stack_bytes > g_occ.max_stack_bytes) g_occ.max_stack_bytes = g_occ.stack_bytes;
            g_occ.va_save_rbp = -g_occ.stack_bytes;
            occ_emit_u8(0x48); occ_emit_u8(0x89); occ_emit_u8(0xBD); occ_emit_i32(g_occ.va_save_rbp + 0);
            occ_emit_u8(0x48); occ_emit_u8(0x89); occ_emit_u8(0xB5); occ_emit_i32(g_occ.va_save_rbp + 8);
            occ_emit_u8(0x48); occ_emit_u8(0x89); occ_emit_u8(0x95); occ_emit_i32(g_occ.va_save_rbp + 16);
            occ_emit_u8(0x48); occ_emit_u8(0x89); occ_emit_u8(0x8D); occ_emit_i32(g_occ.va_save_rbp + 24);
            occ_emit_u8(0x4C); occ_emit_u8(0x89); occ_emit_u8(0x85); occ_emit_i32(g_occ.va_save_rbp + 32);
            occ_emit_u8(0x4C); occ_emit_u8(0x89); occ_emit_u8(0x8D); occ_emit_i32(g_occ.va_save_rbp + 40);
            for (u8 xi = 0; xi < 8; xi++) {
                occ_emit_u8(0xF2); occ_emit_u8(0x0F); occ_emit_u8(0x11);
                occ_emit_u8((u8)(0x85 | (xi << 3))); occ_emit_i32(g_occ.va_save_rbp + 48 + (i32)xi * 16);
            }
        }

        /* Spill params into local stack slots (SysV GP + XMM + sret + stack overflow) */
        g_occ.has_sret = occ_ty_is_agg(ret_ty);
        g_occ.sret_rbp = 0;
        u32 gp_i = 0, fp_i = 0, stack_arg_idx = 0;
        if (g_occ.has_sret) {
            g_occ.stack_bytes += 8;
            if (g_occ.stack_bytes > g_occ.max_stack_bytes) g_occ.max_stack_bytes = g_occ.stack_bytes;
            g_occ.sret_rbp = -g_occ.stack_bytes;
            occ_emit_u8(0x48); occ_emit_u8(0x89); occ_emit_u8(0xBD); occ_emit_i32(g_occ.sret_rbp); /* mov [rbp+sret], rdi */
            gp_i = 1;
        }
        for (u32 i = 0; i < nparams; i++) {
            alloc_local_slot(pnames[i][0] ? pnames[i] : "__arg", ptys[i], 8);
            i32 disp = g_occ.locals[g_occ.local_cnt - 1].rbp_off;
            if (occ_ty_is_agg(ptys[i])) {
                occ_emit_u8(0x51); /* push rcx (preserve param #3 across rep movsb) */
                switch (gp_i) {
                case 0: occ_emit_u8(0x48); occ_emit_u8(0x89); occ_emit_u8(0xF9); break; /* mov rcx, rdi */
                case 1: occ_emit_u8(0x48); occ_emit_u8(0x89); occ_emit_u8(0xF1); break; /* mov rcx, rsi */
                case 2: occ_emit_u8(0x48); occ_emit_u8(0x89); occ_emit_u8(0xD1); break; /* mov rcx, rdx */
                case 3: break; /* already in rcx */
                case 4: occ_emit_u8(0x4C); occ_emit_u8(0x89); occ_emit_u8(0xC1); break; /* mov rcx, r8 */
                case 5: occ_emit_u8(0x4C); occ_emit_u8(0x89); occ_emit_u8(0xC9); break; /* mov rcx, r9 */
                default:
                    occ_emit_u8(0x48); occ_emit_u8(0x8B); occ_emit_u8(0x8D); occ_emit_i32(16 + (i32)stack_arg_idx * 8);
                    stack_arg_idx++;
                    break;
                }
                occ_emit_lea_rbp(disp);
                occ_emit_memcpy_rax_from_rcx(occ_ty_size(ptys[i]));
                occ_emit_u8(0x59); /* pop rcx */
                gp_i++;
            } else if (occ_ty_is_fp(ptys[i])) {
                bool f32 = (g_occ.types[ptys[i]].kind == TYK_FLOAT);
                if (fp_i < 8) {
                    occ_emit_u8(f32 ? 0xF3 : 0xF2); occ_emit_u8(0x0F); occ_emit_u8(0x11);
                    occ_emit_u8((u8)(0x85 | (fp_i << 3))); occ_emit_i32(disp);
                } else {
                    occ_emit_u8(0x48); occ_emit_u8(0x8B); occ_emit_u8(0x85); occ_emit_i32(16 + (i32)stack_arg_idx * 8);
                    occ_emit_u8(0x48); occ_emit_u8(0x89); occ_emit_u8(0x85); occ_emit_i32(disp);
                    stack_arg_idx++;
                }
                fp_i++;
            } else {
                switch (gp_i) {
                case 0: occ_emit_u8(0x48); occ_emit_u8(0x89); occ_emit_u8(0xBD); occ_emit_i32(disp); break;
                case 1: occ_emit_u8(0x48); occ_emit_u8(0x89); occ_emit_u8(0xB5); occ_emit_i32(disp); break;
                case 2: occ_emit_u8(0x48); occ_emit_u8(0x89); occ_emit_u8(0x95); occ_emit_i32(disp); break;
                case 3: occ_emit_u8(0x48); occ_emit_u8(0x89); occ_emit_u8(0x8D); occ_emit_i32(disp); break;
                case 4: occ_emit_u8(0x4C); occ_emit_u8(0x89); occ_emit_u8(0x85); occ_emit_i32(disp); break;
                case 5: occ_emit_u8(0x4C); occ_emit_u8(0x89); occ_emit_u8(0x8D); occ_emit_i32(disp); break;
                default:
                    occ_emit_u8(0x48); occ_emit_u8(0x8B); occ_emit_u8(0x85); occ_emit_i32(16 + (i32)stack_arg_idx * 8);
                    occ_emit_u8(0x48); occ_emit_u8(0x89); occ_emit_u8(0x85); occ_emit_i32(disp);
                    stack_arg_idx++;
                    break;
                }
                gp_i++;
            }
        }
        if (is_var) {
            g_occ.va_init_gp_off = (gp_i < 6 ? gp_i : 6U) * 8U;
            g_occ.va_init_fp_off = 48U + (fp_i < 8 ? fp_i : 8U) * 16U;
            g_occ.va_init_ovf_off = 16U + stack_arg_idx * 8U;
        }

        parse_block(true);

        /* Patch goto statements */
        for (u32 gi = 0; gi < g_occ.goto_cnt; gi++) {
            bool found = false;
            for (u32 li = 0; li < g_occ.label_cnt; li++) {
                if (psh_strcmp(g_occ.gotos[gi].name, g_occ.labels[li].name) == 0) {
                    occ_patch_rel32(g_occ.gotos[gi].jmp_off, g_occ.labels[li].text_off);
                    found = true;
                    break;
                }
            }
            if (!found) occ_fail("undefined goto label", g_occ.gotos[gi].line);
        }

        if (psh_strcmp(name, "main") == 0) occ_emit_mov_rax_imm(0);
        for (u32 i = 0; i < g_occ.ret_patch_cnt; i++) occ_patch_rel32(g_occ.ret_patches[i], g_occ.text_len);
        occ_peep_barrier();

        i32 fsz = (g_occ.max_stack_bytes + 15) & ~15;
        if (fsz < 16) fsz = 16;
        occ_patch_imm32(frame_patch, (u32)fsz);

        occ_emit_u8(0x48); occ_emit_u8(0x89); occ_emit_u8(0xEC);
        occ_emit_u8(0x5D);
        occ_emit_u8(0xC3);
        return;
    }

    /* Global variable declaration */
    OccTypeId gt = parse_declarator_suffix(ret_ty, false, false);
    i32 gid = occ_add_global(name, gt);
    if (gid < 0) return;
    OccGlobal *gv = &g_occ.globals[gid];
    gv->ty = gt;
    gv->is_static = (storage & 1) ? 1 : 0;

    if ((storage & 128) && occ_tok_match(TK_EQ) && occ_ty_is_int(gt)) {
        gv->is_const_val = 1;
        gv->const_ival = eval_const_expr(NULL);
        occ_tok_expect(TK_SEMI, "expected ';'");
        return;
    }

    if (occ_tok_match(TK_EQ)) {
        if (occ_ty_is_array(gt) && occ_tok_match(TK_LBRACE)) {
            u32 es = occ_ty_elem_size(g_occ.types[gt].elem_ty);
            u8 tmp[256]; psh_memset(tmp, 0, sizeof(tmp));
            u32 cnt = 0;
            while (!g_occ.failed && occ_tok_cur()->kind != TK_RBRACE && occ_tok_cur()->kind != TK_EOF) {
                i64 cv = eval_const_expr(NULL);
                if ((cnt + 1) * es <= sizeof(tmp)) psh_memcpy(tmp + cnt * es, &cv, es);
                cnt++;
                if (!occ_tok_match(TK_COMMA)) break;
            }
            occ_tok_expect(TK_RBRACE, "expected '}'");
            if (g_occ.types[gt].arr_len == 0) {
                gt = occ_ty_array(g_occ.types[gt].elem_ty, (i32)cnt);
                gv->ty = gt;
            }
            gv->va = occ_data_add_bytes(tmp, occ_ty_size(gt), occ_ty_align(gt));
        } else if (occ_ty_is_fp(gt) && occ_tok_cur()->kind == TK_FLOAT) {
            u64 fb = occ_tok_cur()->val; g_occ.tok_pos++;
            gv->va = occ_data_add_bytes(&fb, occ_ty_size(gt), occ_ty_align(gt));
        } else {
            i64 v = eval_const_expr(NULL);
            gv->va = occ_data_add_bytes(&v, occ_ty_size(gt) < 8 ? 8 : occ_ty_size(gt), 8);
        }
        gv->is_bss = 0;
    } else {
        u32 sz = occ_ty_size(gt);
        if (sz < 8) sz = 8;
        u16 al = occ_ty_align(gt);
        if (req_align > al) al = req_align;
        gv->va = occ_bss_alloc(sz, al);
        gv->is_bss = 1;
    }
    occ_tok_expect(TK_SEMI, "expected ';'");
    (void)is_stmt_mode_tok;
}

void occ_parse_snippet(const char *src, usize len) {
    u32 save_tok_cnt = g_occ.tok_cnt;
    u32 save_tok_pos = g_occ.tok_pos;
    u32 save_str_pos = g_occ.str_pos;
    g_occ.tok_cnt = 0;
    g_occ.tok_pos = 0;
    occ_tokenize(src, len);
    while (!g_occ.failed && occ_tok_cur()->kind != TK_EOF) {
        u32 before = g_occ.tok_pos;
        parse_top();
        if (g_occ.tok_pos == before && !g_occ.failed) { occ_fail("unexpected token", occ_tok_cur()->line); break; }
    }
    g_occ.tok_cnt = save_tok_cnt;
    g_occ.tok_pos = save_tok_pos;
    g_occ.str_pos = save_str_pos;
}

/* ==================== Public Compilation API & CLI Driver ==================== */

static void occ_default_opts(OccOptions *o) {
    psh_memset(o, 0, sizeof(*o));
    o->std_ver = OCC_STD_C2Y;
    o->opt_level = 1;
    o->src_name = "<input>";
}

bool occ_preprocess_only(PosixShell *sh, const char *src, usize src_len,
                         const OccOptions *opts, PshBuf *out, OccResult *res) {
    if (res) psh_memset(res, 0, sizeof(*res));
    psh_memset(&g_occ, 0, sizeof(g_occ));
    g_occ.sh = sh;
    if (opts) psh_memcpy(&g_occ.opts, opts, sizeof(g_occ.opts));
    else occ_default_opts(&g_occ.opts);
    occ_pp_init();
    occ_preprocess(src, src_len, g_occ.opts.src_name, 0);
    if (out && !g_occ.failed) psh_buf_putn(out, g_occ.pp_buf, g_occ.pp_len);
    if (res) {
        res->ok = !g_occ.failed;
        res->lines = g_occ.total_lines;
        res->warnings = g_occ.warnings;
        if (g_occ.failed) psh_copy_lim(res->err, g_occ.err, sizeof(res->err));
    }
    return !g_occ.failed;
}

bool occ_compile_ex(PosixShell *sh, const char *src, usize src_len,
                    const OccOptions *opts,
                    u8 *elf_out, usize elf_cap, OccResult *res) {
    u64 t0 = (sh && sh->ops.get_time_ns) ? sh->ops.get_time_ns(sh->ops.ctx) : 0;
    if (res) psh_memset(res, 0, sizeof(*res));
    psh_memset(&g_occ, 0, sizeof(g_occ));
    g_occ.sh = sh;
    if (opts) psh_memcpy(&g_occ.opts, opts, sizeof(g_occ.opts));
    else occ_default_opts(&g_occ.opts);

    if (!src || src_len == 0 || !elf_out) {
        if (res) psh_copy_lim(res->err, "empty input", sizeof(res->err));
        return false;
    }

    occ_ht_clear();
    occ_types_init();
    occ_pp_init();
    occ_emit_start_stub();

    /* Preprocess & tokenize user source */
    occ_preprocess(src, src_len, g_occ.opts.src_name, 0);
    if (!g_occ.failed) occ_tokenize(g_occ.pp_buf, g_occ.pp_len);
    u32 tok_cnt = g_occ.tok_cnt;
    while (!g_occ.failed && occ_tok_cur()->kind != TK_EOF) {
        u32 before = g_occ.tok_pos;
        parse_top();
        if (g_occ.tok_pos == before && !g_occ.failed) { occ_fail("unexpected token", occ_tok_cur()->line); break; }
    }

    if (!g_occ.failed && !g_occ.has_main) occ_fail("missing main() function", 0);

    /* On-demand standard runtime (only emits what user code calls) */
    if (!g_occ.failed) occ_emit_needed_runtime();

    /* Resolve all call rel32 and function-address patches */
    if (!g_occ.failed) {
        for (u32 i = 0; i < g_occ.patch_cnt; i++) {
            OccCallPatch *cp = &g_occ.patches[i];
            OccFunc *fn = &g_occ.funcs[cp->target_func];
            if (!fn->defined) {
                char msg[128]; msg[0] = 0;
                psh_cat_lim(msg, "undefined reference to '", sizeof(msg));
                psh_cat_lim(msg, fn->name, sizeof(msg));
                psh_cat_lim(msg, "'", sizeof(msg));
                occ_fail(msg, 0);
                break;
            }
            if (cp->is_addr_patch) occ_patch_imm64(cp->at_off, OCC_TEXT_VA + fn->text_off);
            else occ_patch_rel32(cp->at_off, fn->text_off);
        }
    }

    usize elf_len = 0;
    if (!g_occ.failed && !occ_emit_elf64(elf_out, elf_cap, &elf_len)) {
        if (!g_occ.failed) occ_fail("ELF validation failed", 0);
    }

    u64 t1 = (sh && sh->ops.get_time_ns) ? sh->ops.get_time_ns(sh->ops.ctx) : 0;
    if (res) {
        res->ok = !g_occ.failed;
        res->elf_len = elf_len;
        res->text_len = g_occ.text_len;
        res->data_len = g_occ.data_len;
        res->bss_len = g_occ.bss_len;
        res->func_count = g_occ.func_cnt;
        res->compile_ns = (t1 >= t0) ? (t1 - t0) : 0;
        res->tokens = tok_cnt;
        res->lines = g_occ.total_lines;
        res->peephole_saved = g_occ.peep_saved;
        res->warnings = g_occ.warnings;
        if (g_occ.failed) psh_copy_lim(res->err, g_occ.err, sizeof(res->err));
    }
    return !g_occ.failed;
}

bool occ_compile(PosixShell *sh, const char *src, usize src_len,
                 u8 *elf_out, usize elf_cap, OccResult *res) {
    return occ_compile_ex(sh, src, src_len, NULL, elf_out, elf_cap, res);
}

static u8 g_cc_elf_buf[OCC_MAX_ELF];

u8 *occ_shared_elf_buf(usize *out_cap) {
    if (out_cap) *out_cap = sizeof(g_cc_elf_buf);
    return g_cc_elf_buf;
}

i32 occ_cmd_cc(PosixShell *sh, int argc, char **argv, PshBuf *out, PshBuf *err) {
    OccOptions opts;
    occ_default_opts(&opts);
    const char *src_path = NULL;
    const char *out_path = "a.out";
    bool do_run = false, show_stats = false, do_bench = false;

    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (psh_strcmp(a, "-o") == 0 && i + 1 < argc) out_path = argv[++i];
        else if (psh_strcmp(a, "-run") == 0) do_run = true;
        else if (psh_strcmp(a, "-S") == 0) show_stats = true;
        else if (psh_strcmp(a, "-E") == 0) opts.preprocess_only = true;
        else if (psh_strcmp(a, "--bench") == 0) do_bench = true;
        else if (psh_strcmp(a, "-O0") == 0) opts.opt_level = 0;
        else if (psh_strcmp(a, "-O1") == 0) opts.opt_level = 1;
        else if (psh_strcmp(a, "-O2") == 0) opts.opt_level = 2;
        else if (psh_strcmp(a, "-Wall") == 0) opts.warn_all = true;
        else if (psh_strcmp(a, "-Werror") == 0) opts.warn_err = true;
        else if (psh_strcmp(a, "-std=c11") == 0) opts.std_ver = OCC_STD_C11;
        else if (psh_strcmp(a, "-std=c23") == 0) opts.std_ver = OCC_STD_C23;
        else if (psh_strcmp(a, "-std=c2y") == 0 || psh_strcmp(a, "-std=c26") == 0) opts.std_ver = OCC_STD_C2Y;
        else if (psh_strncmp(a, "-D", 2) == 0 && opts.define_cnt < OCC_MAX_CLI_DEFINES) {
            const char *spec = a + 2;
            const char *eq = spec;
            while (*eq && *eq != '=') eq++;
            usize kl = (usize)(eq - spec);
            if (kl > 47) kl = 47;
            psh_memcpy(opts.defines[opts.define_cnt], spec, kl);
            opts.defines[opts.define_cnt][kl] = 0;
            psh_copy_lim(opts.define_vals[opts.define_cnt], *eq == '=' ? eq + 1 : "1", 64);
            opts.define_cnt++;
        } else if (psh_strncmp(a, "-U", 2) == 0 && opts.undef_cnt < OCC_MAX_CLI_UNDEFS) {
            psh_copy_lim(opts.undefs[opts.undef_cnt++], a + 2, 48);
        } else if (psh_strncmp(a, "-I", 2) == 0 && opts.incdir_cnt < OCC_MAX_CLI_INCDIRS) {
            psh_copy_lim(opts.incdirs[opts.incdir_cnt++], a + 2, PSH_MAX_PATH);
        } else if (a[0] != '-') {
            src_path = a;
        }
    }
    if (!src_path) {
        psh_buf_puts(err, "usage: cc [options] <file.c> [-o <out>] | -run | -S | -E | --bench\n");
        psh_buf_puts(err, "  options: -std=c11|c23|c2y -O0|-O1|-O2 -DNAME[=VAL] -UNAME -I<dir> -Wall -Werror\n");
        return 2;
    }

    opts.src_name = src_path;
    char abs_src[PSH_MAX_PATH];
    psh_resolve_path(sh, src_path, abs_src, sizeof(abs_src));
    i64 src_len = psh_vfs_read(sh, abs_src, sh->cmd_tmp_c.data, PSH_IO_CAP);
    if (src_len < 0) {
        psh_buf_puts(err, "cc: "); psh_buf_puts(err, src_path); psh_buf_puts(err, ": No such file\n");
        return 1;
    }

    OccResult res;
    if (opts.preprocess_only) {
        if (!occ_preprocess_only(sh, sh->cmd_tmp_c.data, (usize)src_len, &opts, out, &res)) {
            psh_buf_puts(err, "cc: error: "); psh_buf_puts(err, res.err); psh_buf_putc(err, '\n');
            return 1;
        }
        return 0;
    }

    if (do_bench) {
        u64 t0 = sh->ops.get_time_ns ? sh->ops.get_time_ns(sh->ops.ctx) : 0;
        u32 iters = 50;
        for (u32 i = 0; i < iters; i++) {
            if (!occ_compile_ex(sh, sh->cmd_tmp_c.data, (usize)src_len, &opts,
                                g_cc_elf_buf, sizeof(g_cc_elf_buf), &res)) {
                psh_buf_puts(err, "cc: error: "); psh_buf_puts(err, res.err); psh_buf_putc(err, '\n');
                return 1;
            }
        }
        u64 t1 = sh->ops.get_time_ns ? sh->ops.get_time_ns(sh->ops.ctx) : 0;
        u64 dt_us = (t1 > t0) ? (t1 - t0) / 1000ULL : 1ULL;
        u64 avg_us = dt_us / iters;
        u64 lps = (dt_us > 0) ? ((u64)res.lines * iters * 1000000ULL) / dt_us : 0;
        psh_buf_puts(out, "[OCC-BENCH] "); psh_buf_put_u64(out, iters);
        psh_buf_puts(out, "x "); psh_buf_puts(out, src_path);
        psh_buf_puts(out, ": avg="); psh_buf_put_u64(out, avg_us);
        psh_buf_puts(out, "us  throughput="); psh_buf_put_u64(out, lps);
        psh_buf_puts(out, " lines/s  elf="); psh_buf_put_u64(out, res.elf_len);
        psh_buf_puts(out, "B  peephole_saved="); psh_buf_put_u64(out, res.peephole_saved);
        psh_buf_puts(out, "B\n");
        return 0;
    }

    if (!occ_compile_ex(sh, sh->cmd_tmp_c.data, (usize)src_len, &opts,
                        g_cc_elf_buf, sizeof(g_cc_elf_buf), &res)) {
        psh_buf_puts(err, "cc: error: "); psh_buf_puts(err, res.err); psh_buf_putc(err, '\n');
        return 1;
    }

    if (show_stats) {
        psh_buf_puts(out, "ELF64 x86_64 (W^X): "); psh_buf_put_u64(out, res.elf_len);
        psh_buf_puts(out, " B  (.text="); psh_buf_put_u64(out, res.text_len);
        psh_buf_puts(out, " .data="); psh_buf_put_u64(out, res.data_len);
        psh_buf_puts(out, " .bss="); psh_buf_put_u64(out, res.bss_len);
        psh_buf_puts(out, " funcs="); psh_buf_put_u64(out, res.func_count);
        psh_buf_puts(out, " toks="); psh_buf_put_u64(out, res.tokens);
        psh_buf_puts(out, " time="); psh_buf_put_u64(out, res.compile_ns / 1000ULL);
        psh_buf_puts(out, "us saved="); psh_buf_put_u64(out, res.peephole_saved);
        psh_buf_puts(out, "B)\n");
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
    if (psh_vfs_write(sh, abs_out, (const char *)g_cc_elf_buf, res.elf_len, false, err) < 0) return 1;
    (void)psh_vfs_chmod(sh, abs_out, 0755, NULL);
    psh_buf_puts(out, "cc: built "); psh_buf_puts(out, abs_out);
    psh_buf_puts(out, " ("); psh_buf_put_u64(out, res.elf_len);
    psh_buf_puts(out, " B ELF64 W^X, "); psh_buf_put_u64(out, res.compile_ns / 1000ULL);
    psh_buf_puts(out, " us)\n");
    return 0;
}
