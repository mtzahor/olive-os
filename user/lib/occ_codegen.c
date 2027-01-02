#include "occ_internal.h"

/* Olive C Compiler (occ): Type Pool, Struct/Union/Bitfield Layout,
 * O(1) Symbol Hash Tables, x86_64 + SSE2 Codegen with Online Peephole Optimizer,
 * On-Demand Standard Runtime & W^X ELF64 Emitter.
 * Pure integer C11 — ZERO float/double types inside compiler code! */

/* ==================== Type Pool & Layout Engine ==================== */

static void set_builtin_ty(OccTypeId id, u8 kind, u8 flags, u32 size, u16 align, OccTypeId elem) {
    OccTypeDesc *d = &g_occ.types[id];
    psh_memset(d, 0, sizeof(*d));
    d->kind = kind;
    d->flags = flags;
    d->size = size;
    d->align = align;
    d->elem_ty = elem;
}

void occ_types_init(void) {
    g_occ.type_cnt = TYID_BUILTIN_COUNT;
    g_occ.tag_cnt = 0;
    g_occ.field_cnt = 0;
    g_occ.fsig_cnt = 0;
    g_occ.typedef_cnt = 0;
    g_occ.pack_sp = 0;
    g_occ.cur_pack = 0;

    set_builtin_ty(TYID_VOID, TYK_VOID, 0, 0, 1, 0);
    set_builtin_ty(TYID_BOOL, TYK_BOOL, TYF_UNSIGNED, 1, 1, 0);
    set_builtin_ty(TYID_SCHAR, TYK_CHAR, 0, 1, 1, 0);
    set_builtin_ty(TYID_UCHAR, TYK_CHAR, TYF_UNSIGNED, 1, 1, 0);
    set_builtin_ty(TYID_SHORT, TYK_SHORT, 0, 2, 2, 0);
    set_builtin_ty(TYID_USHORT, TYK_SHORT, TYF_UNSIGNED, 2, 2, 0);
    set_builtin_ty(TYID_INT, TYK_INT, 0, 4, 4, 0);
    set_builtin_ty(TYID_UINT, TYK_INT, TYF_UNSIGNED, 4, 4, 0);
    set_builtin_ty(TYID_LONG, TYK_LONG, 0, 8, 8, 0);
    set_builtin_ty(TYID_ULONG, TYK_LONG, TYF_UNSIGNED, 8, 8, 0);
    set_builtin_ty(TYID_FLOAT, TYK_FLOAT, 0, 4, 4, 0);
    set_builtin_ty(TYID_DOUBLE, TYK_DOUBLE, 0, 8, 8, 0);
    set_builtin_ty(TYID_NULLPTR, TYK_NULLPTR, 0, 8, 8, 0);
    set_builtin_ty(TYID_CHAR_PTR, TYK_PTR, 0, 8, 8, TYID_SCHAR);
    set_builtin_ty(TYID_VOID_PTR, TYK_PTR, 0, 8, 8, TYID_VOID);
    set_builtin_ty(TYID_CONST_CHAR_PTR, TYK_PTR, 0, 8, 8,
                   occ_ty_with_flags(TYID_SCHAR, TYF_CONST));
}

OccTypeId occ_ty_new(u8 kind, u8 flags) {
    if (g_occ.type_cnt >= OCC_MAX_TYPES) { occ_fail("type pool overflow", 0); return TYID_LONG; }
    OccTypeId id = (OccTypeId)g_occ.type_cnt++;
    psh_memset(&g_occ.types[id], 0, sizeof(OccTypeDesc));
    g_occ.types[id].kind = kind;
    g_occ.types[id].flags = flags;
    g_occ.types[id].align = 1;
    return id;
}

static OccTypeId occ_ty_clone(OccTypeId src) {
    if (src >= g_occ.type_cnt) return TYID_LONG;
    if (g_occ.type_cnt >= OCC_MAX_TYPES) { occ_fail("type pool overflow", 0); return src; }
    OccTypeId id = (OccTypeId)g_occ.type_cnt++;
    g_occ.types[id] = g_occ.types[src];
    return id;
}

OccTypeId occ_ty_with_flags(OccTypeId id, u8 add_flags) {
    if (id >= g_occ.type_cnt || add_flags == 0) return id;
    if ((g_occ.types[id].flags & add_flags) == add_flags) return id;
    OccTypeId n = occ_ty_clone(id);
    g_occ.types[n].flags |= add_flags;
    return n;
}

OccTypeId occ_ty_unqual(OccTypeId id) {
    if (id >= g_occ.type_cnt) return id;
    u8 drop = (TYF_CONST | TYF_VOLATILE | TYF_RESTRICT | TYF_ATOMIC | TYF_CONSTEXPR);
    if ((g_occ.types[id].flags & drop) == 0) return id;
    OccTypeId n = occ_ty_clone(id);
    g_occ.types[n].flags &= ~drop;
    return n;
}

OccTypeId occ_ty_ptr(OccTypeId elem) {
    if (elem == TYID_SCHAR) return TYID_CHAR_PTR;
    if (elem == TYID_VOID)  return TYID_VOID_PTR;
    for (u32 i = TYID_BUILTIN_COUNT; i < g_occ.type_cnt; i++) {
        if (g_occ.types[i].kind == TYK_PTR && g_occ.types[i].flags == 0 && g_occ.types[i].elem_ty == elem) {
            return (OccTypeId)i;
        }
    }
    OccTypeId id = occ_ty_new(TYK_PTR, 0);
    g_occ.types[id].elem_ty = elem;
    g_occ.types[id].size = 8;
    g_occ.types[id].align = 8;
    return id;
}

OccTypeId occ_ty_array(OccTypeId elem, i32 len) {
    OccTypeId id = occ_ty_new(TYK_ARRAY, 0);
    g_occ.types[id].elem_ty = elem;
    g_occ.types[id].arr_len = len;
    u32 es = occ_ty_size(elem);
    u16 al = occ_ty_align(elem);
    if (len > 0 && es > 0) {
        u64 prod = (u64)es * (u64)len;
        if (prod > 16384ULL) prod = 16384ULL;
        g_occ.types[id].size = (u32)prod;
    } else {
        g_occ.types[id].size = 0;
    }
    g_occ.types[id].align = al > 0 ? al : 1;
    return id;
}

OccTypeId occ_ty_vla(OccTypeId elem) {
    OccTypeId id = occ_ty_new(TYK_VLA, 0);
    g_occ.types[id].elem_ty = elem;
    g_occ.types[id].size = 8; /* pointer to runtime stack storage */
    g_occ.types[id].align = 8;
    return id;
}

OccTypeId occ_ty_bitint(u16 bits, bool is_unsigned) {
    if (bits < 1) bits = 1;
    if (bits > 64) bits = 64;
    OccTypeId id = occ_ty_new(TYK_BITINT, is_unsigned ? TYF_UNSIGNED : 0);
    g_occ.types[id].bitint_bits = bits;
    if (bits <= 8)       { g_occ.types[id].size = 1; g_occ.types[id].align = 1; }
    else if (bits <= 16) { g_occ.types[id].size = 2; g_occ.types[id].align = 2; }
    else if (bits <= 32) { g_occ.types[id].size = 4; g_occ.types[id].align = 4; }
    else                 { g_occ.types[id].size = 8; g_occ.types[id].align = 8; }
    return id;
}

OccTypeId occ_ty_func(OccTypeId ret, const OccTypeId *params, u8 nparams, bool is_variadic) {
    u8 np = nparams > OCC_MAX_FSIG_PARAMS ? OCC_MAX_FSIG_PARAMS : nparams;
    u8 iv = is_variadic ? 1 : 0;
    /* Deduplicate identical function signatures to conserve fsig/type pools */
    for (u32 i = TYID_BUILTIN_COUNT; i < g_occ.type_cnt; i++) {
        if (g_occ.types[i].kind != TYK_FUNC || g_occ.types[i].flags != 0) continue;
        u16 si = g_occ.types[i].tag_idx;
        if (si >= g_occ.fsig_cnt) continue;
        const OccFuncSig *fs = &g_occ.fsigs[si];
        if (fs->ret_ty != ret || fs->nparams != np || fs->is_variadic != iv) continue;
        bool same = true;
        for (u8 p = 0; p < np; p++) {
            if (fs->param_tys[p] != params[p]) { same = false; break; }
        }
        if (same) return (OccTypeId)i;
    }
    if (g_occ.fsig_cnt >= OCC_MAX_FSIGS) { occ_fail("too many function signatures", 0); return TYID_LONG; }
    u16 si = (u16)g_occ.fsig_cnt++;
    OccFuncSig *fs = &g_occ.fsigs[si];
    fs->ret_ty = ret;
    fs->nparams = np;
    fs->is_variadic = iv;
    for (u8 i = 0; i < np; i++) fs->param_tys[i] = params[i];
    OccTypeId id = occ_ty_new(TYK_FUNC, 0);
    g_occ.types[id].tag_idx = si;
    g_occ.types[id].size = 8;
    g_occ.types[id].align = 8;
    return id;
}

OccTypeId occ_ty_decay(OccTypeId id) {
    if (id >= g_occ.type_cnt) return id;
    u8 k = g_occ.types[id].kind;
    if (k == TYK_ARRAY || k == TYK_VLA) return occ_ty_ptr(g_occ.types[id].elem_ty);
    if (k == TYK_FUNC) return occ_ty_ptr(id);
    return occ_ty_unqual(id);
}

OccTypeId occ_ty_deref(OccTypeId id) {
    if (id >= g_occ.type_cnt) return TYID_LONG;
    u8 k = g_occ.types[id].kind;
    if (k == TYK_PTR || k == TYK_ARRAY || k == TYK_VLA) return g_occ.types[id].elem_ty;
    return TYID_LONG;
}

bool occ_ty_is_fp(OccTypeId id) {
    if (id >= g_occ.type_cnt) return false;
    u8 k = g_occ.types[id].kind;
    return k == TYK_FLOAT || k == TYK_DOUBLE;
}

bool occ_ty_is_int(OccTypeId id) {
    if (id >= g_occ.type_cnt) return false;
    u8 k = g_occ.types[id].kind;
    return k == TYK_BOOL || k == TYK_CHAR || k == TYK_SHORT ||
           k == TYK_INT || k == TYK_LONG || k == TYK_BITINT || k == TYK_ENUM;
}

bool occ_ty_is_arith(OccTypeId id) {
    return occ_ty_is_int(id) || occ_ty_is_fp(id);
}

bool occ_ty_is_ptr(OccTypeId id) {
    if (id >= g_occ.type_cnt) return false;
    u8 k = g_occ.types[id].kind;
    return k == TYK_PTR || k == TYK_NULLPTR;
}

bool occ_ty_is_array(OccTypeId id) {
    if (id >= g_occ.type_cnt) return false;
    u8 k = g_occ.types[id].kind;
    return k == TYK_ARRAY || k == TYK_VLA;
}

bool occ_ty_is_agg(OccTypeId id) {
    if (id >= g_occ.type_cnt) return false;
    u8 k = g_occ.types[id].kind;
    return k == TYK_STRUCT || k == TYK_UNION;
}

bool occ_ty_is_scalar(OccTypeId id) {
    return occ_ty_is_arith(id) || occ_ty_is_ptr(id) || occ_ty_is_array(id);
}

bool occ_ty_is_unsigned(OccTypeId id) {
    if (id >= g_occ.type_cnt) return false;
    if (g_occ.types[id].kind == TYK_ENUM) {
        u16 ti = g_occ.types[id].tag_idx;
        if (ti < g_occ.tag_cnt) return occ_ty_is_unsigned(g_occ.tags[ti].enum_base);
    }
    return (g_occ.types[id].flags & TYF_UNSIGNED) != 0;
}

bool occ_ty_is_atomic(OccTypeId id) {
    if (id >= g_occ.type_cnt) return false;
    return (g_occ.types[id].flags & TYF_ATOMIC) != 0;
}

u32 occ_ty_size(OccTypeId id) {
    if (id >= g_occ.type_cnt) return 8;
    const OccTypeDesc *d = &g_occ.types[id];
    if (d->kind == TYK_STRUCT || d->kind == TYK_UNION) {
        if (d->tag_idx < g_occ.tag_cnt) return g_occ.tags[d->tag_idx].size;
    }
    if (d->kind == TYK_ENUM) {
        if (d->tag_idx < g_occ.tag_cnt) return occ_ty_size(g_occ.tags[d->tag_idx].enum_base);
        return 4;
    }
    if (d->kind == TYK_ARRAY) {
        u32 es = occ_ty_size(d->elem_ty);
        if (d->arr_len > 0 && es > 0) {
            u64 prod = (u64)es * (u64)d->arr_len;
            return prod > 16384ULL ? 16384U : (u32)prod;
        }
        return 0;
    }
    return d->size;
}

u16 occ_ty_align(OccTypeId id) {
    if (id >= g_occ.type_cnt) return 8;
    const OccTypeDesc *d = &g_occ.types[id];
    if (d->kind == TYK_STRUCT || d->kind == TYK_UNION) {
        if (d->tag_idx < g_occ.tag_cnt) return g_occ.tags[d->tag_idx].align ? g_occ.tags[d->tag_idx].align : 1;
    }
    if (d->kind == TYK_ENUM) {
        if (d->tag_idx < g_occ.tag_cnt) return occ_ty_align(g_occ.tags[d->tag_idx].enum_base);
        return 4;
    }
    if (d->kind == TYK_ARRAY) return occ_ty_align(d->elem_ty);
    return d->align ? d->align : 1;
}

u32 occ_ty_elem_size(OccTypeId id) {
    u32 sz = occ_ty_size(id);
    return sz > 0 ? sz : 1;
}

OccTypeId occ_ty_promote(OccTypeId id) {
    if (id >= g_occ.type_cnt) return TYID_INT;
    u8 k = g_occ.types[id].kind;
    if (k == TYK_BOOL || k == TYK_CHAR || k == TYK_SHORT) return TYID_INT;
    if (k == TYK_ENUM) {
        u16 ti = g_occ.types[id].tag_idx;
        OccTypeId eb = (ti < g_occ.tag_cnt) ? g_occ.tags[ti].enum_base : TYID_INT;
        return occ_ty_size(eb) < 4 ? TYID_INT : eb;
    }
    return occ_ty_unqual(id);
}

static u32 occ_ty_int_bits(OccTypeId id) {
    if (id >= g_occ.type_cnt) return 64;
    if (g_occ.types[id].kind == TYK_BITINT) return g_occ.types[id].bitint_bits;
    return occ_ty_size(id) * 8U;
}

OccTypeId occ_ty_usual_arith(OccTypeId a, OccTypeId b) {
    a = occ_ty_unqual(a);
    b = occ_ty_unqual(b);
    if (occ_ty_is_fp(a) || occ_ty_is_fp(b)) {
        if (g_occ.types[a].kind == TYK_DOUBLE || g_occ.types[b].kind == TYK_DOUBLE) return TYID_DOUBLE;
        return TYID_FLOAT;
    }
    a = occ_ty_promote(a);
    b = occ_ty_promote(b);
    if (a == b) return a;
    bool a_bi = (g_occ.types[a].kind == TYK_BITINT);
    bool b_bi = (g_occ.types[b].kind == TYK_BITINT);
    if (a_bi || b_bi) {
        u32 ba = occ_ty_int_bits(a), bb = occ_ty_int_bits(b);
        if (ba > bb) return a;
        if (bb > ba) return b;
        /* Equal width: standard integer type takes precedence over _BitInt */
        if (a_bi && !b_bi) return b;
        if (b_bi && !a_bi) return a;
        return occ_ty_is_unsigned(a) ? a : b;
    }
    u32 sa = occ_ty_size(a), sb = occ_ty_size(b);
    bool ua = occ_ty_is_unsigned(a), ub = occ_ty_is_unsigned(b);
    if (sa > sb) return a;
    if (sb > sa) return b;
    return (ua || ub) ? (sa >= 8 ? TYID_ULONG : TYID_UINT) : a;
}

bool occ_ty_compatible(OccTypeId a, OccTypeId b) {
    a = occ_ty_unqual(a);
    b = occ_ty_unqual(b);
    if (a == b) return true;
    if (a >= g_occ.type_cnt || b >= g_occ.type_cnt) return false;
    const OccTypeDesc *da = &g_occ.types[a];
    const OccTypeDesc *db = &g_occ.types[b];
    if (da->kind != db->kind) return false;
    if (da->kind == TYK_PTR) return occ_ty_compatible(da->elem_ty, db->elem_ty);
    if (da->kind == TYK_ARRAY) return da->arr_len == db->arr_len && occ_ty_compatible(da->elem_ty, db->elem_ty);
    if (da->kind == TYK_STRUCT || da->kind == TYK_UNION || da->kind == TYK_ENUM) {
        return da->tag_idx == db->tag_idx;
    }
    if (da->kind == TYK_BITINT) {
        return da->bitint_bits == db->bitint_bits && ((da->flags ^ db->flags) & TYF_UNSIGNED) == 0;
    }
    if (da->kind == TYK_FUNC) {
        if (da->tag_idx >= g_occ.fsig_cnt || db->tag_idx >= g_occ.fsig_cnt) return false;
        const OccFuncSig *fa = &g_occ.fsigs[da->tag_idx];
        const OccFuncSig *fb = &g_occ.fsigs[db->tag_idx];
        if (fa->nparams != fb->nparams || fa->is_variadic != fb->is_variadic) return false;
        if (!occ_ty_compatible(fa->ret_ty, fb->ret_ty)) return false;
        for (u8 i = 0; i < fa->nparams; i++) {
            if (!occ_ty_compatible(fa->param_tys[i], fb->param_tys[i])) return false;
        }
        return true;
    }
    return ((da->flags ^ db->flags) & TYF_UNSIGNED) == 0;
}

/* ==================== O(1) Symbol Hash Tables ==================== */

void occ_ht_clear(void) {
    psh_memset(g_occ.func_ht, 0, sizeof(g_occ.func_ht));
    psh_memset(g_occ.global_ht, 0, sizeof(g_occ.global_ht));
    psh_memset(g_occ.tag_ht, 0, sizeof(g_occ.tag_ht));
    psh_memset(g_occ.typedef_ht, 0, sizeof(g_occ.typedef_ht));
}

i32 occ_find_func(const char *name) {
    u32 mask = OCC_HT_FUNC_SZ - 1U;
    u32 h = occ_fnv1a(name, psh_strlen(name)) & mask;
    for (u32 p = 0; p < OCC_HT_FUNC_SZ; p++) {
        i16 ent = g_occ.func_ht[(h + p) & mask];
        if (ent == 0) return -1;
        if (psh_strcmp(g_occ.funcs[ent - 1].name, name) == 0) return (i32)(ent - 1);
    }
    return -1;
}

u32 occ_add_or_get_func(const char *name) {
    i32 idx = occ_find_func(name);
    if (idx >= 0) return (u32)idx;
    if (g_occ.func_cnt >= OCC_MAX_FUNCS) { occ_fail("too many functions", 0); return 0; }
    u32 id = g_occ.func_cnt++;
    psh_memset(&g_occ.funcs[id], 0, sizeof(OccFunc));
    psh_copy_lim(g_occ.funcs[id].name, name, OCC_NAME_MAX);
    g_occ.funcs[id].ret_ty = TYID_INT;
    u32 mask = OCC_HT_FUNC_SZ - 1U;
    u32 h = occ_fnv1a(g_occ.funcs[id].name, psh_strlen(g_occ.funcs[id].name)) & mask;
    for (u32 p = 0; p < OCC_HT_FUNC_SZ; p++) {
        u32 slot = (h + p) & mask;
        if (g_occ.func_ht[slot] == 0) { g_occ.func_ht[slot] = (i16)(id + 1); break; }
    }
    return id;
}

i32 occ_find_global(const char *name) {
    u32 mask = OCC_HT_GLOBAL_SZ - 1U;
    u32 h = occ_fnv1a(name, psh_strlen(name)) & mask;
    for (u32 p = 0; p < OCC_HT_GLOBAL_SZ; p++) {
        i16 ent = g_occ.global_ht[(h + p) & mask];
        if (ent == 0) return -1;
        if (psh_strcmp(g_occ.globals[ent - 1].name, name) == 0) return (i32)(ent - 1);
    }
    return -1;
}

i32 occ_add_global(const char *name, OccTypeId ty) {
    i32 ex = occ_find_global(name);
    if (ex >= 0) return ex;
    if (g_occ.global_cnt >= OCC_MAX_GLOBALS) { occ_fail("too many globals", 0); return -1; }
    i32 id = (i32)g_occ.global_cnt++;
    psh_memset(&g_occ.globals[id], 0, sizeof(OccGlobal));
    psh_copy_lim(g_occ.globals[id].name, name, OCC_NAME_MAX);
    g_occ.globals[id].ty = ty;
    u32 mask = OCC_HT_GLOBAL_SZ - 1U;
    u32 h = occ_fnv1a(g_occ.globals[id].name, psh_strlen(g_occ.globals[id].name)) & mask;
    for (u32 p = 0; p < OCC_HT_GLOBAL_SZ; p++) {
        u32 slot = (h + p) & mask;
        if (g_occ.global_ht[slot] == 0) { g_occ.global_ht[slot] = (i16)(id + 1); break; }
    }
    return id;
}

i32 occ_find_local(const char *name) {
    for (i32 i = (i32)g_occ.local_cnt - 1; i >= 0; i--) {
        if (psh_strcmp(g_occ.locals[i].name, name) == 0) return i;
    }
    return -1;
}

i32 occ_find_typedef(const char *name) {
    u32 mask = OCC_HT_TYPEDEF_SZ - 1U;
    u32 h = occ_fnv1a(name, psh_strlen(name)) & mask;
    for (u32 p = 0; p < OCC_HT_TYPEDEF_SZ; p++) {
        i16 ent = g_occ.typedef_ht[(h + p) & mask];
        if (ent == 0) return -1;
        if (psh_strcmp(g_occ.typedefs[ent - 1].name, name) == 0) return (i32)(ent - 1);
    }
    return -1;
}

void occ_add_typedef(const char *name, OccTypeId ty) {
    i32 ex = occ_find_typedef(name);
    if (ex >= 0) { g_occ.typedefs[ex].ty = ty; return; }
    if (g_occ.typedef_cnt >= OCC_MAX_TYPEDEFS) { occ_fail("too many typedefs", 0); return; }
    u32 id = g_occ.typedef_cnt++;
    psh_copy_lim(g_occ.typedefs[id].name, name, OCC_NAME_MAX);
    g_occ.typedefs[id].ty = ty;
    u32 mask = OCC_HT_TYPEDEF_SZ - 1U;
    u32 h = occ_fnv1a(g_occ.typedefs[id].name, psh_strlen(g_occ.typedefs[id].name)) & mask;
    for (u32 p = 0; p < OCC_HT_TYPEDEF_SZ; p++) {
        u32 slot = (h + p) & mask;
        if (g_occ.typedef_ht[slot] == 0) { g_occ.typedef_ht[slot] = (i16)(id + 1); break; }
    }
}

i32 occ_find_tag(const char *name) {
    if (!name || !name[0]) return -1;
    u32 mask = OCC_HT_TAG_SZ - 1U;
    u32 h = occ_fnv1a(name, psh_strlen(name)) & mask;
    for (u32 p = 0; p < OCC_HT_TAG_SZ; p++) {
        i16 ent = g_occ.tag_ht[(h + p) & mask];
        if (ent == 0) return -1;
        if (psh_strcmp(g_occ.tags[ent - 1].name, name) == 0) return (i32)(ent - 1);
    }
    return -1;
}

u16 occ_add_or_get_tag(const char *name, u8 is_union, u8 is_enum) {
    if (name && name[0]) {
        i32 ex = occ_find_tag(name);
        if (ex >= 0) return (u16)ex;
    }
    if (g_occ.tag_cnt >= OCC_MAX_TAGS) { occ_fail("too many struct/union/enum tags", 0); return 0; }
    u16 id = (u16)g_occ.tag_cnt++;
    OccTag *tg = &g_occ.tags[id];
    psh_memset(tg, 0, sizeof(*tg));
    tg->is_union = is_union;
    tg->is_enum = is_enum;
    tg->align = 1;
    tg->enum_base = TYID_INT;
    if (name && name[0]) {
        psh_copy_lim(tg->name, name, OCC_NAME_MAX);
        u32 mask = OCC_HT_TAG_SZ - 1U;
        u32 h = occ_fnv1a(tg->name, psh_strlen(tg->name)) & mask;
        for (u32 p = 0; p < OCC_HT_TAG_SZ; p++) {
            u32 slot = (h + p) & mask;
            if (g_occ.tag_ht[slot] == 0) { g_occ.tag_ht[slot] = (i16)(id + 1); break; }
        }
    }
    return id;
}

void occ_layout_tag(u16 tag_idx) {
    if (tag_idx >= g_occ.tag_cnt) return;
    OccTag *tg = &g_occ.tags[tag_idx];
    u32 off = 0;
    u16 max_al = tg->align ? tg->align : 1;
    u32 bf_unit_bits = 0;
    u32 bf_used_bits = 0;
    u32 bf_unit_off = 0;

    for (u16 i = 0; i < tg->field_cnt; i++) {
        OccField *f = &g_occ.fields[tg->field_start + i];
        u32 fsz = occ_ty_size(f->ty);
        u16 fal = occ_ty_align(f->ty);
        if (g_occ.cur_pack > 0 && fal > g_occ.cur_pack) fal = g_occ.cur_pack;
        if (fal < 1) fal = 1;
        if (fal > max_al) max_al = fal;

        if (tg->is_union) {
            f->byte_off = 0;
            f->bit_off = 0;
            if (fsz > off) off = fsz;
            continue;
        }

        if (f->bit_width > 0) {
            u32 unit_sz = fsz > 0 ? fsz : 4;
            u32 unit_bits = unit_sz * 8U;
            if (bf_unit_bits != unit_bits || bf_used_bits + f->bit_width > unit_bits) {
                while ((off % fal) != 0) off++;
                bf_unit_off = off;
                bf_unit_bits = unit_bits;
                bf_used_bits = 0;
                off += unit_sz;
            }
            f->byte_off = (u16)bf_unit_off;
            f->bit_off = (u8)bf_used_bits;
            bf_used_bits += f->bit_width;
            continue;
        }

        bf_unit_bits = 0;
        bf_used_bits = 0;
        while ((off % fal) != 0) off++;
        f->byte_off = (u16)off;
        f->bit_off = 0;
        if (g_occ.types[f->ty].kind == TYK_ARRAY && g_occ.types[f->ty].arr_len <= 0) {
            tg->has_flex_array = 1;
        } else {
            off += fsz;
        }
    }
    while ((off % max_al) != 0) off++;
    tg->size = off;
    tg->align = max_al;
    tg->complete = 1;
}

static bool find_field_rec(u16 tag_idx, const char *name, u32 base_off, u32 *out_off, OccField *out_f, u32 depth) {
    if (tag_idx >= g_occ.tag_cnt || depth > 6) return false;
    const OccTag *tg = &g_occ.tags[tag_idx];
    for (u16 i = 0; i < tg->field_cnt; i++) {
        const OccField *f = &g_occ.fields[tg->field_start + i];
        if (!f->is_anon && f->name[0] && psh_strcmp(f->name, name) == 0) {
            *out_off = base_off + f->byte_off;
            *out_f = *f;
            return true;
        }
        if (f->is_anon && occ_ty_is_agg(f->ty)) {
            if (find_field_rec(g_occ.types[f->ty].tag_idx, name, base_off + f->byte_off, out_off, out_f, depth + 1)) {
                return true;
            }
        }
    }
    return false;
}

bool occ_find_field(u16 tag_idx, const char *name, u32 *out_off, OccField *out_f) {
    return find_field_rec(tag_idx, name, 0, out_off, out_f, 0);
}

/* ==================== x86_64 + SSE2 Code Emission & Online Peephole ==================== */

void occ_peep_barrier(void) {
    g_occ.peep_kind = PEEP_NONE;
}

void occ_emit_u8(u8 b) {
    if (g_occ.text_len >= OCC_MAX_TEXT) { occ_fail(".text overflow", 0); return; }
    g_occ.text[g_occ.text_len++] = b;
}

void occ_emit_u32(u32 v) {
    occ_emit_u8((u8)(v & 0xFFU));
    occ_emit_u8((u8)((v >> 8) & 0xFFU));
    occ_emit_u8((u8)((v >> 16) & 0xFFU));
    occ_emit_u8((u8)((v >> 24) & 0xFFU));
}

void occ_emit_i32(i32 v) { occ_emit_u32((u32)v); }

void occ_emit_u64(u64 v) {
    occ_emit_u32((u32)(v & 0xFFFFFFFFULL));
    occ_emit_u32((u32)(v >> 32));
}

void occ_patch_rel32(u32 patch_off, u32 target_off) {
    if (patch_off + 4 > g_occ.text_len) return;
    i32 rel = (i32)((i64)target_off - (i64)(patch_off + 4));
    u32 u = (u32)rel;
    g_occ.text[patch_off + 0] = (u8)(u & 0xFFU);
    g_occ.text[patch_off + 1] = (u8)((u >> 8) & 0xFFU);
    g_occ.text[patch_off + 2] = (u8)((u >> 16) & 0xFFU);
    g_occ.text[patch_off + 3] = (u8)((u >> 24) & 0xFFU);
}

void occ_patch_imm32(u32 patch_off, u32 val) {
    if (patch_off + 4 > g_occ.text_len) return;
    g_occ.text[patch_off + 0] = (u8)(val & 0xFFU);
    g_occ.text[patch_off + 1] = (u8)((val >> 8) & 0xFFU);
    g_occ.text[patch_off + 2] = (u8)((val >> 16) & 0xFFU);
    g_occ.text[patch_off + 3] = (u8)((val >> 24) & 0xFFU);
}

void occ_patch_imm64(u32 patch_off, u64 val) {
    if (patch_off + 8 > g_occ.text_len) return;
    for (u32 i = 0; i < 8; i++) g_occ.text[patch_off + i] = (u8)((val >> (i * 8)) & 0xFFU);
}

u32 occ_emit_jmp(void) { occ_peep_barrier(); occ_emit_u8(0xE9); u32 o = g_occ.text_len; occ_emit_u32(0); return o; }
u32 occ_emit_je(void)  { occ_peep_barrier(); occ_emit_u8(0x0F); occ_emit_u8(0x84); u32 o = g_occ.text_len; occ_emit_u32(0); return o; }
u32 occ_emit_jne(void) { occ_peep_barrier(); occ_emit_u8(0x0F); occ_emit_u8(0x85); u32 o = g_occ.text_len; occ_emit_u32(0); return o; }

void occ_emit_mov_rax_imm(u64 v) {
    u32 st = g_occ.text_len;
    if (g_occ.opts.opt_level >= 1) {
        if (v == 0) {
            occ_emit_u8(0x31); occ_emit_u8(0xC0); /* xor eax, eax (2B vs 10B) */
            g_occ.peep_saved += 8;
        } else if (v <= 0x7FFFFFFFULL) {
            occ_emit_u8(0xB8); occ_emit_u32((u32)v); /* mov eax, imm32 (5B vs 10B) */
            g_occ.peep_saved += 5;
        } else if ((i64)v >= -2147483648LL && (i64)v < 0) {
            occ_emit_u8(0x48); occ_emit_u8(0xC7); occ_emit_u8(0xC0); occ_emit_i32((i32)(i64)v); /* 7B vs 10B */
            g_occ.peep_saved += 3;
        } else {
            occ_emit_u8(0x48); occ_emit_u8(0xB8); occ_emit_u64(v);
        }
    } else {
        occ_emit_u8(0x48); occ_emit_u8(0xB8); occ_emit_u64(v);
    }
    g_occ.peep_kind = PEEP_MOV_RAX_IMM;
    g_occ.peep_start = st;
    g_occ.peep_end = g_occ.text_len;
    g_occ.peep_imm = (i64)v;
}

void occ_emit_mov_xmm0_bits(u64 bits, bool is_f32) {
    occ_peep_barrier();
    if (bits == 0 && g_occ.opts.opt_level >= 1) {
        occ_emit_u8(0x66); occ_emit_u8(0x0F); occ_emit_u8(0xEF); occ_emit_u8(0xC0); /* pxor xmm0, xmm0 */
        return;
    }
    if (is_f32) {
        occ_emit_u8(0xB8); occ_emit_u32((u32)bits); /* mov eax, imm32 */
        occ_emit_u8(0x66); occ_emit_u8(0x0F); occ_emit_u8(0x6E); occ_emit_u8(0xC0); /* movd xmm0, eax */
    } else {
        occ_emit_u8(0x48); occ_emit_u8(0xB8); occ_emit_u64(bits);
        occ_emit_u8(0x66); occ_emit_u8(0x48); occ_emit_u8(0x0F); occ_emit_u8(0x6E); occ_emit_u8(0xC0); /* movq xmm0, rax */
    }
}

void occ_emit_lea_rbp(i32 disp) {
    occ_peep_barrier();
    occ_emit_u8(0x48); occ_emit_u8(0x8D);
    if (disp >= -128 && disp <= 127 && g_occ.opts.opt_level >= 1) {
        occ_emit_u8(0x45); occ_emit_u8((u8)(i8)disp);
        g_occ.peep_saved += 3;
    } else {
        occ_emit_u8(0x85); occ_emit_i32(disp);
    }
}

void occ_emit_push_rax(void) {
    u32 st = g_occ.text_len;
    occ_emit_u8(0x50);
    g_occ.eval_sp_delta += 8;
    g_occ.peep_kind = PEEP_PUSH_RAX;
    g_occ.peep_start = st;
    g_occ.peep_end = g_occ.text_len;
}

void occ_emit_pop_rax(void) {
    if (g_occ.opts.opt_level >= 1 && g_occ.peep_kind == PEEP_PUSH_RAX &&
        g_occ.peep_end == g_occ.text_len) {
        g_occ.text_len = g_occ.peep_start;
        g_occ.eval_sp_delta -= 8;
        g_occ.peep_kind = PEEP_NONE;
        g_occ.peep_saved += 2;
        return;
    }
    occ_emit_u8(0x58);
    g_occ.eval_sp_delta -= 8;
    g_occ.peep_kind = PEEP_NONE;
}

void occ_emit_pop_rcx(void) {
    if (g_occ.opts.opt_level >= 1 && g_occ.peep_kind == PEEP_PUSH_RAX &&
        g_occ.peep_end == g_occ.text_len) {
        g_occ.text_len = g_occ.peep_start;
        g_occ.eval_sp_delta -= 8;
        occ_emit_u8(0x48); occ_emit_u8(0x89); occ_emit_u8(0xC1); /* mov rcx, rax */
        g_occ.peep_kind = PEEP_NONE;
        g_occ.peep_saved += 1;
        return;
    }
    occ_emit_u8(0x59);
    g_occ.eval_sp_delta -= 8;
    g_occ.peep_kind = PEEP_NONE;
}

void occ_emit_push_xmm0(void) {
    occ_peep_barrier();
    occ_emit_u8(0x66); occ_emit_u8(0x48); occ_emit_u8(0x0F); occ_emit_u8(0x7E); occ_emit_u8(0xC0); /* movq rax, xmm0 */
    occ_emit_u8(0x50); /* push rax */
    g_occ.eval_sp_delta += 8;
}

void occ_emit_pop_xmm1(void) {
    occ_peep_barrier();
    occ_emit_u8(0x59); /* pop rcx */
    occ_emit_u8(0x66); occ_emit_u8(0x48); occ_emit_u8(0x0F); occ_emit_u8(0x6E); occ_emit_u8(0xC9); /* movq xmm1, rcx */
    g_occ.eval_sp_delta -= 8;
}

void occ_emit_align_call(i32 *out_pad) {
    occ_peep_barrier();
    if ((g_occ.eval_sp_delta & 15) != 0) {
        occ_emit_u8(0x48); occ_emit_u8(0x83); occ_emit_u8(0xEC); occ_emit_u8(8); /* sub rsp, 8 */
        g_occ.eval_sp_delta += 8;
        if (out_pad) *out_pad = 8;
    } else {
        if (out_pad) *out_pad = 0;
    }
}

void occ_emit_unalign_call(i32 pad) {
    if (pad > 0) {
        occ_emit_u8(0x48); occ_emit_u8(0x83); occ_emit_u8(0xC4); occ_emit_u8((u8)pad); /* add rsp, pad */
        g_occ.eval_sp_delta -= pad;
    }
}

/* ==================== Loads, Stores, Bitfields & _BitInt ==================== */

static void emit_mask_bitint(u16 bits, bool is_unsigned) {
    if (bits >= 64 || bits == 0) return;
    u8 sh = (u8)(64 - bits);
    occ_emit_u8(0x48); occ_emit_u8(0xC1); occ_emit_u8(0xE0); occ_emit_u8(sh); /* shl rax, 64-N */
    occ_emit_u8(0x48); occ_emit_u8(0xC1); occ_emit_u8(is_unsigned ? 0xE8 : 0xF8); occ_emit_u8(sh); /* shr/sar rax, 64-N */
}

void occ_emit_load(OccTypeId ty) {
    occ_peep_barrier();
    if (ty >= g_occ.type_cnt) return;
    const OccTypeDesc *d = &g_occ.types[ty];
    if (d->kind == TYK_ARRAY || d->kind == TYK_VLA || d->kind == TYK_STRUCT ||
        d->kind == TYK_UNION || d->kind == TYK_FUNC) {
        return; /* address already in rax */
    }
    if (d->kind == TYK_DOUBLE) {
        occ_emit_u8(0xF2); occ_emit_u8(0x0F); occ_emit_u8(0x10); occ_emit_u8(0x00); /* movsd xmm0, [rax] */
        return;
    }
    if (d->kind == TYK_FLOAT) {
        occ_emit_u8(0xF3); occ_emit_u8(0x0F); occ_emit_u8(0x10); occ_emit_u8(0x00); /* movss xmm0, [rax] */
        return;
    }
    u32 sz = occ_ty_size(ty);
    bool uns = occ_ty_is_unsigned(ty);
    if (sz >= 8 || d->kind == TYK_PTR || d->kind == TYK_NULLPTR) {
        occ_emit_u8(0x48); occ_emit_u8(0x8B); occ_emit_u8(0x00);
    } else if (sz == 4) {
        if (uns) { occ_emit_u8(0x8B); occ_emit_u8(0x00); }
        else { occ_emit_u8(0x48); occ_emit_u8(0x63); occ_emit_u8(0x00); }
    } else if (sz == 2) {
        occ_emit_u8(0x48); occ_emit_u8(0x0F); occ_emit_u8(uns ? 0xB7 : 0xBF); occ_emit_u8(0x00);
    } else {
        occ_emit_u8(0x48); occ_emit_u8(0x0F); occ_emit_u8(uns ? 0xB6 : 0xBE); occ_emit_u8(0x00);
    }
    if (d->kind == TYK_BITINT) emit_mask_bitint(d->bitint_bits, uns);
    if (d->flags & TYF_ATOMIC) { occ_emit_u8(0x0F); occ_emit_u8(0xAE); occ_emit_u8(0xF0); } /* mfence (seq_cst) */
}

void occ_emit_load_bf(OccTypeId ty, u8 bit_off, u8 bit_width) {
    occ_emit_load(ty);
    bool uns = occ_ty_is_unsigned(ty);
    if (bit_width == 0 || bit_width >= 64) return;
    u8 lsh = (u8)(64 - (bit_off + bit_width));
    u8 rsh = (u8)(64 - bit_width);
    if (lsh > 0) { occ_emit_u8(0x48); occ_emit_u8(0xC1); occ_emit_u8(0xE0); occ_emit_u8(lsh); }
    occ_emit_u8(0x48); occ_emit_u8(0xC1); occ_emit_u8(uns ? 0xE8 : 0xF8); occ_emit_u8(rsh);
}

/* Store rcx (or xmm0 for float/double) into [rax] */
void occ_emit_store(OccTypeId ty) {
    occ_peep_barrier();
    if (ty >= g_occ.type_cnt) return;
    const OccTypeDesc *d = &g_occ.types[ty];
    if (d->kind == TYK_DOUBLE) {
        occ_emit_u8(0xF2); occ_emit_u8(0x0F); occ_emit_u8(0x11); occ_emit_u8(0x00); /* movsd [rax], xmm0 */
        return;
    }
    if (d->kind == TYK_FLOAT) {
        occ_emit_u8(0xF3); occ_emit_u8(0x0F); occ_emit_u8(0x11); occ_emit_u8(0x00); /* movss [rax], xmm0 */
        return;
    }
    if (occ_ty_is_agg(ty)) {
        occ_emit_memcpy_rax_from_rcx(occ_ty_size(ty));
        return;
    }
    u32 sz = occ_ty_size(ty);
    if (d->flags & TYF_ATOMIC) {
        if (sz >= 8 || d->kind == TYK_PTR)      { occ_emit_u8(0x48); occ_emit_u8(0x87); occ_emit_u8(0x08); } /* xchg [rax], rcx */
        else if (sz == 4)                        { occ_emit_u8(0x87); occ_emit_u8(0x08); }
        else if (sz == 2)                        { occ_emit_u8(0x66); occ_emit_u8(0x87); occ_emit_u8(0x08); }
        else                                     { occ_emit_u8(0x86); occ_emit_u8(0x08); }
        return;
    }
    if (sz >= 8 || d->kind == TYK_PTR || d->kind == TYK_NULLPTR) {
        occ_emit_u8(0x48); occ_emit_u8(0x89); occ_emit_u8(0x08);
    } else if (sz == 4) {
        occ_emit_u8(0x89); occ_emit_u8(0x08);
    } else if (sz == 2) {
        occ_emit_u8(0x66); occ_emit_u8(0x89); occ_emit_u8(0x08);
    } else {
        occ_emit_u8(0x88); occ_emit_u8(0x08);
    }
}

/* Store rcx into bitfield at [rax] (bit_off, bit_width) */
void occ_emit_store_bf(OccTypeId ty, u8 bit_off, u8 bit_width) {
    occ_peep_barrier();
    u64 mask = (bit_width >= 64) ? ~0ULL : (((1ULL << bit_width) - 1ULL) << bit_off);
    u64 raw_m = (bit_width >= 64) ? ~0ULL : ((1ULL << bit_width) - 1ULL);
    /* Save addr in rdx, new val in rcx */
    occ_emit_u8(0x48); occ_emit_u8(0x89); occ_emit_u8(0xC2); /* mov rdx, rax */
    occ_emit_load(ty); /* rax = old word */
    /* Clear field bits: r8 = ~mask */
    occ_emit_u8(0x49); occ_emit_u8(0xB8); occ_emit_u64(~mask);
    occ_emit_u8(0x4C); occ_emit_u8(0x21); occ_emit_u8(0xC0); /* and rax, r8 */
    /* Prepare new bits in rcx */
    occ_emit_u8(0x49); occ_emit_u8(0xB8); occ_emit_u64(raw_m);
    occ_emit_u8(0x4C); occ_emit_u8(0x21); occ_emit_u8(0xC1); /* and rcx, r8 */
    if (bit_off > 0) { occ_emit_u8(0x48); occ_emit_u8(0xC1); occ_emit_u8(0xE1); occ_emit_u8(bit_off); }
    occ_emit_u8(0x48); occ_emit_u8(0x09); occ_emit_u8(0xC1); /* or rcx, rax */
    occ_emit_u8(0x48); occ_emit_u8(0x89); occ_emit_u8(0xD0); /* mov rax, rdx */
    occ_emit_store(occ_ty_unqual(ty));
}

void occ_emit_memcpy_rax_from_rcx(u32 bytes) {
    if (bytes == 0) return;
    occ_peep_barrier();
    /* Preserve rdi, rsi across rep movsb */
    occ_emit_u8(0x57); /* push rdi */
    occ_emit_u8(0x56); /* push rsi */
    occ_emit_u8(0x48); occ_emit_u8(0x89); occ_emit_u8(0xC7); /* mov rdi, rax */
    occ_emit_u8(0x48); occ_emit_u8(0x89); occ_emit_u8(0xCE); /* mov rsi, rcx */
    occ_emit_u8(0xB9); occ_emit_u32(bytes);                  /* mov ecx, bytes */
    occ_emit_u8(0xF3); occ_emit_u8(0xA4);                    /* rep movsb */
    occ_emit_u8(0x5E); /* pop rsi */
    occ_emit_u8(0x5F); /* pop rdi */
}

/* ==================== Conversions & Arithmetic Codegen ==================== */

void occ_emit_to_bool(OccTypeId ty) {
    occ_peep_barrier();
    if (occ_ty_is_fp(ty)) {
        bool f32 = (g_occ.types[ty].kind == TYK_FLOAT);
        occ_emit_u8(f32 ? 0x0F : 0x66);
        if (!f32) occ_emit_u8(0x0F);
        occ_emit_u8(0x57); occ_emit_u8(0xC9); /* xorps/xorpd xmm1, xmm1 */
        if (!f32) occ_emit_u8(0x66);
        occ_emit_u8(0x0F); occ_emit_u8(0x2E); occ_emit_u8(0xC1); /* ucomiss/ucomisd xmm0, xmm1 */
        occ_emit_u8(0x0F); occ_emit_u8(0x95); occ_emit_u8(0xC0); /* setne al */
        occ_emit_u8(0x0F); occ_emit_u8(0x9A); occ_emit_u8(0xC1); /* setp cl (NaN is truthy) */
        occ_emit_u8(0x08); occ_emit_u8(0xC8);                    /* or al, cl */
        occ_emit_u8(0x48); occ_emit_u8(0x0F); occ_emit_u8(0xB6); occ_emit_u8(0xC0);
        return;
    }
    occ_emit_u8(0x48); occ_emit_u8(0x85); occ_emit_u8(0xC0); /* test rax, rax */
    occ_emit_u8(0x0F); occ_emit_u8(0x95); occ_emit_u8(0xC0); /* setne al */
    occ_emit_u8(0x48); occ_emit_u8(0x0F); occ_emit_u8(0xB6); occ_emit_u8(0xC0);
}

void occ_emit_convert(OccTypeId from_ty, OccTypeId to_ty) {
    from_ty = occ_ty_unqual(from_ty);
    to_ty = occ_ty_unqual(to_ty);
    if (from_ty == to_ty || to_ty == TYID_VOID) return;
    if (from_ty >= g_occ.type_cnt || to_ty >= g_occ.type_cnt) return;
    bool from_fp = occ_ty_is_fp(from_ty);
    bool to_fp = occ_ty_is_fp(to_ty);
    if (!g_occ.in_runtime_compile && (from_fp || to_fp)) g_occ.uses_fp = true;
    bool from_f32 = (g_occ.types[from_ty].kind == TYK_FLOAT);
    bool to_f32 = (g_occ.types[to_ty].kind == TYK_FLOAT);

    if (from_fp && to_fp) {
        if (from_f32 && !to_f32) {
            occ_emit_u8(0xF3); occ_emit_u8(0x0F); occ_emit_u8(0x5A); occ_emit_u8(0xC0); /* cvtss2sd xmm0, xmm0 */
        } else if (!from_f32 && to_f32) {
            occ_emit_u8(0xF2); occ_emit_u8(0x0F); occ_emit_u8(0x5A); occ_emit_u8(0xC0); /* cvtsd2ss xmm0, xmm0 */
        }
        return;
    }
    if (!from_fp && to_fp) {
        occ_peep_barrier();
        const OccTypeDesc *fd = &g_occ.types[from_ty];
        bool f_uns = occ_ty_is_unsigned(from_ty);
        u32 f_sz = occ_ty_size(from_ty);
        if (fd->kind == TYK_BITINT && fd->bitint_bits < 64) {
            emit_mask_bitint(fd->bitint_bits, f_uns);
            occ_emit_u8(to_f32 ? 0xF3 : 0xF2);
            occ_emit_u8(0x48); occ_emit_u8(0x0F); occ_emit_u8(0x2A); occ_emit_u8(0xC0); /* cvtsi2ss/sd xmm0, rax */
        } else if (fd->kind == TYK_BOOL || (fd->kind == TYK_CHAR && f_uns)) {
            occ_emit_u8(0x48); occ_emit_u8(0x0F); occ_emit_u8(0xB6); occ_emit_u8(0xC0); /* movzx rax, al */
            occ_emit_u8(to_f32 ? 0xF3 : 0xF2);
            occ_emit_u8(0x48); occ_emit_u8(0x0F); occ_emit_u8(0x2A); occ_emit_u8(0xC0);
        } else if (fd->kind == TYK_CHAR) {
            occ_emit_u8(0x48); occ_emit_u8(0x0F); occ_emit_u8(0xBE); occ_emit_u8(0xC0); /* movsx rax, al */
            occ_emit_u8(to_f32 ? 0xF3 : 0xF2);
            occ_emit_u8(0x48); occ_emit_u8(0x0F); occ_emit_u8(0x2A); occ_emit_u8(0xC0);
        } else if (fd->kind == TYK_SHORT && f_uns) {
            occ_emit_u8(0x48); occ_emit_u8(0x0F); occ_emit_u8(0xB7); occ_emit_u8(0xC0); /* movzx rax, ax */
            occ_emit_u8(to_f32 ? 0xF3 : 0xF2);
            occ_emit_u8(0x48); occ_emit_u8(0x0F); occ_emit_u8(0x2A); occ_emit_u8(0xC0);
        } else if (fd->kind == TYK_SHORT) {
            occ_emit_u8(0x48); occ_emit_u8(0x0F); occ_emit_u8(0xBF); occ_emit_u8(0xC0); /* movsx rax, ax */
            occ_emit_u8(to_f32 ? 0xF3 : 0xF2);
            occ_emit_u8(0x48); occ_emit_u8(0x0F); occ_emit_u8(0x2A); occ_emit_u8(0xC0);
        } else if (f_sz == 4) {
            if (f_uns) { occ_emit_u8(0x89); occ_emit_u8(0xC0); } /* mov eax, eax (zero-extend u32 -> u64) */
            else { occ_emit_u8(0x48); occ_emit_u8(0x63); occ_emit_u8(0xC0); } /* movsxd rax, eax */
            occ_emit_u8(to_f32 ? 0xF3 : 0xF2);
            occ_emit_u8(0x48); occ_emit_u8(0x0F); occ_emit_u8(0x2A); occ_emit_u8(0xC0);
        } else if (f_uns && f_sz >= 8) {
            /* u64 -> double/float accurately (handles high bit) */
            occ_emit_u8(0x48); occ_emit_u8(0x85); occ_emit_u8(0xC0); /* test rax, rax */
            occ_emit_u8(0x0F); occ_emit_u8(0x88);
            u32 jneg = g_occ.text_len; occ_emit_u32(0); /* js rel32 */
            occ_emit_u8(to_f32 ? 0xF3 : 0xF2); occ_emit_u8(0x48); occ_emit_u8(0x0F); occ_emit_u8(0x2A); occ_emit_u8(0xC0);
            u32 jdone = occ_emit_jmp();
            occ_patch_rel32(jneg, g_occ.text_len);
            occ_peep_barrier();
            /* high bit set: (rax >> 1) | (rax & 1), convert, add self */
            occ_emit_u8(0x48); occ_emit_u8(0x89); occ_emit_u8(0xC1);
            occ_emit_u8(0x48); occ_emit_u8(0xD1); occ_emit_u8(0xE8);
            occ_emit_u8(0x83); occ_emit_u8(0xE1); occ_emit_u8(0x01);
            occ_emit_u8(0x48); occ_emit_u8(0x09); occ_emit_u8(0xC8);
            occ_emit_u8(to_f32 ? 0xF3 : 0xF2); occ_emit_u8(0x48); occ_emit_u8(0x0F); occ_emit_u8(0x2A); occ_emit_u8(0xC0);
            occ_emit_u8(to_f32 ? 0xF3 : 0xF2); occ_emit_u8(0x0F); occ_emit_u8(0x58); occ_emit_u8(0xC0);
            occ_patch_rel32(jdone, g_occ.text_len);
            occ_peep_barrier();
        } else {
            occ_emit_u8(to_f32 ? 0xF3 : 0xF2);
            occ_emit_u8(0x48); occ_emit_u8(0x0F); occ_emit_u8(0x2A); occ_emit_u8(0xC0); /* cvtsi2ss/sd xmm0, rax */
        }
        return;
    }
    if (from_fp && !to_fp) {
        occ_peep_barrier();
        if (g_occ.types[to_ty].kind == TYK_BOOL) {
            occ_emit_to_bool(from_ty);
            return;
        }
        if (occ_ty_is_unsigned(to_ty) && occ_ty_size(to_ty) >= 8) {
            /* float/double -> uint64_t accurately including [2^63, 2^64) */
            u64 u63_va = occ_get_fp_u63_va(from_f32);
            occ_emit_mov_rax_imm(u63_va);
            occ_emit_u8(from_f32 ? 0xF3 : 0xF2);
            occ_emit_u8(0x0F); occ_emit_u8(0x10); occ_emit_u8(0x08); /* movss/sd xmm1, [rax] */
            if (!from_f32) occ_emit_u8(0x66);
            occ_emit_u8(0x0F); occ_emit_u8(0x2E); occ_emit_u8(0xC1); /* ucomiss/sd xmm0, xmm1 */
            occ_emit_u8(0x0F); occ_emit_u8(0x83);                   /* jae hi */
            u32 jhi = g_occ.text_len; occ_emit_u32(0);
            occ_emit_u8(from_f32 ? 0xF3 : 0xF2);
            occ_emit_u8(0x48); occ_emit_u8(0x0F); occ_emit_u8(0x2C); occ_emit_u8(0xC0);
            u32 jdone = occ_emit_jmp();
            occ_patch_rel32(jhi, g_occ.text_len);
            occ_peep_barrier();
            occ_emit_u8(from_f32 ? 0xF3 : 0xF2);
            occ_emit_u8(0x0F); occ_emit_u8(0x5C); occ_emit_u8(0xC1); /* subss/sd xmm0, xmm1 */
            occ_emit_u8(from_f32 ? 0xF3 : 0xF2);
            occ_emit_u8(0x48); occ_emit_u8(0x0F); occ_emit_u8(0x2C); occ_emit_u8(0xC0);
            occ_emit_u8(0x48); occ_emit_u8(0xB9); occ_emit_u64(0x8000000000000000ULL);
            occ_emit_u8(0x48); occ_emit_u8(0x09); occ_emit_u8(0xC8); /* or rax, rcx */
            occ_patch_rel32(jdone, g_occ.text_len);
            occ_peep_barrier();
            return;
        }
        occ_emit_u8(from_f32 ? 0xF3 : 0xF2);
        occ_emit_u8(0x48); occ_emit_u8(0x0F); occ_emit_u8(0x2C); occ_emit_u8(0xC0); /* cvttss2si/cvttsd2si rax, xmm0 */
        /* Truncate if narrower */
        from_ty = TYID_LONG;
    }
    /* Integer -> Integer */
    const OccTypeDesc *td = &g_occ.types[to_ty];
    if (td->kind == TYK_BOOL) {
        occ_emit_to_bool(from_ty);
    } else if (td->kind == TYK_BITINT) {
        emit_mask_bitint(td->bitint_bits, occ_ty_is_unsigned(to_ty));
    } else if (td->kind == TYK_CHAR) {
        occ_emit_u8(0x48); occ_emit_u8(0x0F); occ_emit_u8(occ_ty_is_unsigned(to_ty) ? 0xB6 : 0xBE); occ_emit_u8(0xC0);
    } else if (td->kind == TYK_SHORT) {
        occ_emit_u8(0x48); occ_emit_u8(0x0F); occ_emit_u8(occ_ty_is_unsigned(to_ty) ? 0xB7 : 0xBF); occ_emit_u8(0xC0);
    } else if (td->kind == TYK_INT || td->kind == TYK_ENUM) {
        if (occ_ty_is_unsigned(to_ty)) { occ_emit_u8(0x89); occ_emit_u8(0xC0); }
        else { occ_emit_u8(0x48); occ_emit_u8(0x63); occ_emit_u8(0xC0); }
    }
}

void occ_emit_binop_fp(u8 op, OccTypeId ty) {
    bool f32 = (g_occ.types[ty].kind == TYK_FLOAT);
    u8 pfx = f32 ? 0xF3 : 0xF2;
    u8 ins = 0x58; /* add */
    if (op == TK_MINUS || op == TK_MINUSEQ) ins = 0x5C;
    else if (op == TK_STAR || op == TK_STAREQ) ins = 0x59;
    else if (op == TK_SLASH || op == TK_SLASHEQ) ins = 0x5E;
    occ_emit_u8(pfx); occ_emit_u8(0x0F); occ_emit_u8(ins); occ_emit_u8(0xC1); /* op xmm0, xmm1 */
}

void occ_emit_cmp_fp(u8 op, OccTypeId ty) {
    bool f32 = (g_occ.types[ty].kind == TYK_FLOAT);
    /* Compare xmm0 vs xmm1 */
    if (!f32) occ_emit_u8(0x66);
    occ_emit_u8(0x0F); occ_emit_u8(0x2E); occ_emit_u8(0xC1); /* ucomiss/ucomisd xmm0, xmm1 */
    if (op == TK_EQEQ) {
        occ_emit_u8(0x0F); occ_emit_u8(0x94); occ_emit_u8(0xC0); /* sete al */
        occ_emit_u8(0x0F); occ_emit_u8(0x9B); occ_emit_u8(0xC1); /* setnp cl */
        occ_emit_u8(0x20); occ_emit_u8(0xC8);                    /* and al, cl */
    } else if (op == TK_NEQ) {
        occ_emit_u8(0x0F); occ_emit_u8(0x95); occ_emit_u8(0xC0); /* setne al */
        occ_emit_u8(0x0F); occ_emit_u8(0x9A); occ_emit_u8(0xC1); /* setp cl */
        occ_emit_u8(0x08); occ_emit_u8(0xC8);                    /* or al, cl */
    } else if (op == TK_GT || op == TK_GE) {
        occ_emit_u8(0x0F); occ_emit_u8(op == TK_GT ? 0x97 : 0x93); occ_emit_u8(0xC0); /* seta / setae */
    } else {
        /* For < and <=, swap operands (xmm1 vs xmm0) so CF=0 & PF=0 checks cleanly for NaN */
        if (!f32) occ_emit_u8(0x66);
        occ_emit_u8(0x0F); occ_emit_u8(0x2E); occ_emit_u8(0xC8); /* ucomiss/ucomisd xmm1, xmm0 */
        occ_emit_u8(0x0F); occ_emit_u8(op == TK_LT ? 0x97 : 0x93); occ_emit_u8(0xC0);
    }
    occ_emit_u8(0x48); occ_emit_u8(0x0F); occ_emit_u8(0xB6); occ_emit_u8(0xC0);
}

void occ_emit_neg_fp(OccTypeId ty) {
    bool f32 = (g_occ.types[ty].kind == TYK_FLOAT);
    u64 mva = occ_get_fp_neg_mask_va(f32);
    occ_emit_mov_rax_imm(mva);
    if (!f32) occ_emit_u8(0x66);
    occ_emit_u8(0x0F); occ_emit_u8(0x57); occ_emit_u8(0x00); /* xorps/xorpd xmm0, [rax] */
}

static bool is_pow2(u64 v, u8 *out_shift) {
    if (v == 0 || (v & (v - 1ULL)) != 0) return false;
    u8 s = 0;
    while ((v >> s) > 1ULL) s++;
    *out_shift = s;
    return true;
}

static bool fits_i32(i64 v) {
    return v >= -2147483648LL && v <= 2147483647LL;
}

bool occ_try_peep_binop_imm(u8 op, OccTypeId cty, u32 push_off) {
    if (g_occ.opts.opt_level < 1) return false;
    if (g_occ.peep_kind != PEEP_MOV_RAX_IMM) return false;
    if (g_occ.peep_end != g_occ.text_len) return false;
    if (g_occ.peep_start != push_off + 1) return false;

    bool is_ptr = occ_ty_is_ptr(cty);
    bool is_bi = (cty < g_occ.type_cnt && g_occ.types[cty].kind == TYK_BITINT);
    if (is_bi) return false;
    bool uns = is_ptr || occ_ty_is_unsigned(cty);
    bool is32 = !is_ptr && (occ_ty_size(cty) == 4);

    i64 imm = g_occ.peep_imm;
    u64 uimm = is32 ? (u64)(u32)imm : (u64)imm;
    u8 sh = 0;
    u32 old_bytes = (g_occ.text_len - push_off) + 4U; /* vs mov rcx,rax + pop rax */

    if (op == TK_PLUS || op == TK_MINUS) {
        if (imm == 0) {
            g_occ.text_len = push_off;
            g_occ.eval_sp_delta -= 8;
            if (is32) {
                if (uns) { occ_emit_u8(0x89); occ_emit_u8(0xC0); }
                else { occ_emit_u8(0x48); occ_emit_u8(0x63); occ_emit_u8(0xC0); }
            }
            g_occ.peep_kind = PEEP_NONE;
            g_occ.peep_saved += old_bytes;
            return true;
        }
        if (!fits_i32(imm)) return false;
        g_occ.text_len = push_off;
        g_occ.eval_sp_delta -= 8;
        if (!is32) occ_emit_u8(0x48);
        if (imm >= -128 && imm <= 127) {
            occ_emit_u8(0x83);
            occ_emit_u8(op == TK_PLUS ? 0xC0 : 0xE8);
            occ_emit_u8((u8)(i8)imm);
        } else {
            occ_emit_u8(op == TK_PLUS ? 0x05 : 0x2D);
            occ_emit_i32((i32)imm);
        }
        if (is32 && !uns) { occ_emit_u8(0x48); occ_emit_u8(0x63); occ_emit_u8(0xC0); }
        g_occ.peep_kind = PEEP_NONE;
        if (old_bytes > 5) g_occ.peep_saved += old_bytes - 5;
        return true;
    }
    if (op == TK_STAR) {
        if (imm == 1) {
            g_occ.text_len = push_off;
            g_occ.eval_sp_delta -= 8;
            if (is32) {
                if (uns) { occ_emit_u8(0x89); occ_emit_u8(0xC0); }
                else { occ_emit_u8(0x48); occ_emit_u8(0x63); occ_emit_u8(0xC0); }
            }
            g_occ.peep_kind = PEEP_NONE;
            g_occ.peep_saved += old_bytes;
            return true;
        }
        if (uimm > 0 && is_pow2(uimm, &sh) && sh < (is32 ? 32 : 64)) {
            g_occ.text_len = push_off;
            g_occ.eval_sp_delta -= 8;
            if (!is32) occ_emit_u8(0x48);
            occ_emit_u8(0xC1); occ_emit_u8(0xE0); occ_emit_u8(sh);
            if (is32 && !uns) { occ_emit_u8(0x48); occ_emit_u8(0x63); occ_emit_u8(0xC0); }
            g_occ.peep_kind = PEEP_NONE;
            g_occ.peep_saved += old_bytes > 4 ? old_bytes - 4 : 0;
            return true;
        }
        if (fits_i32(imm)) {
            g_occ.text_len = push_off;
            g_occ.eval_sp_delta -= 8;
            if (!is32) occ_emit_u8(0x48);
            occ_emit_u8(0x69); occ_emit_u8(0xC0); occ_emit_i32((i32)imm);
            if (is32 && !uns) { occ_emit_u8(0x48); occ_emit_u8(0x63); occ_emit_u8(0xC0); }
            g_occ.peep_kind = PEEP_NONE;
            g_occ.peep_saved += old_bytes > 7 ? old_bytes - 7 : 0;
            return true;
        }
        return false;
    }
    if (op == TK_SLASH && uns && uimm > 0 && is_pow2(uimm, &sh) && sh < (is32 ? 32 : 64)) {
        g_occ.text_len = push_off;
        g_occ.eval_sp_delta -= 8;
        if (sh > 0) {
            if (!is32) occ_emit_u8(0x48);
            occ_emit_u8(0xC1); occ_emit_u8(0xE8); occ_emit_u8(sh);
        } else if (is32) {
            occ_emit_u8(0x89); occ_emit_u8(0xC0);
        }
        g_occ.peep_kind = PEEP_NONE;
        g_occ.peep_saved += old_bytes > 4 ? old_bytes - 4 : 0;
        return true;
    }
    if (op == TK_PERCENT && uns && uimm > 0 && is_pow2(uimm, &sh) && fits_i32((i64)(uimm - 1ULL))) {
        g_occ.text_len = push_off;
        g_occ.eval_sp_delta -= 8;
        if (!is32) occ_emit_u8(0x48);
        occ_emit_u8(0x25); occ_emit_i32((i32)(uimm - 1ULL));
        g_occ.peep_kind = PEEP_NONE;
        g_occ.peep_saved += old_bytes > 6 ? old_bytes - 6 : 0;
        return true;
    }
    if (op == TK_SHL || op == TK_SHR) {
        u8 s = (u8)(uimm & (is32 ? 31U : 63U));
        g_occ.text_len = push_off;
        g_occ.eval_sp_delta -= 8;
        if (s > 0) {
            if (!is32) occ_emit_u8(0x48);
            occ_emit_u8(0xC1);
            occ_emit_u8(op == TK_SHL ? 0xE0 : (uns ? 0xE8 : 0xF8));
            occ_emit_u8(s);
        }
        if (is32) {
            if (uns) { occ_emit_u8(0x89); occ_emit_u8(0xC0); }
            else { occ_emit_u8(0x48); occ_emit_u8(0x63); occ_emit_u8(0xC0); }
        }
        g_occ.peep_kind = PEEP_NONE;
        g_occ.peep_saved += old_bytes > 4 ? old_bytes - 4 : 0;
        return true;
    }
    if ((op == TK_AMP || op == TK_PIPE || op == TK_CARET) && fits_i32(imm)) {
        g_occ.text_len = push_off;
        g_occ.eval_sp_delta -= 8;
        if (!is32) occ_emit_u8(0x48);
        occ_emit_u8(op == TK_AMP ? 0x25 : (op == TK_PIPE ? 0x0D : 0x35));
        occ_emit_i32((i32)imm);
        if (is32 && !uns) { occ_emit_u8(0x48); occ_emit_u8(0x63); occ_emit_u8(0xC0); }
        g_occ.peep_kind = PEEP_NONE;
        g_occ.peep_saved += old_bytes > 6 ? old_bytes - 6 : 0;
        return true;
    }
    return false;
}

/* Expects lhs in rax, rhs in rcx; performs op using exact C common type cty */
void occ_emit_binop_int(u8 op, OccTypeId cty) {
    bool is_ptr = occ_ty_is_ptr(cty);
    bool is_bi = (cty < g_occ.type_cnt && g_occ.types[cty].kind == TYK_BITINT);
    bool uns = is_ptr || occ_ty_is_unsigned(cty);
    bool is32 = !is_ptr && !is_bi && (occ_ty_size(cty) == 4);

    if (is_bi && (op == TK_SLASH || op == TK_SLASHEQ || op == TK_PERCENT ||
                  op == TK_MODEQ || op == TK_SHR || op == TK_SHREQ)) {
        u16 bits = g_occ.types[cty].bitint_bits;
        if (bits > 0 && bits < 64) {
            u8 sh = (u8)(64 - bits);
            occ_emit_u8(0x48); occ_emit_u8(0xC1); occ_emit_u8(0xE0); occ_emit_u8(sh);
            occ_emit_u8(0x48); occ_emit_u8(0xC1); occ_emit_u8(uns ? 0xE8 : 0xF8); occ_emit_u8(sh);
            if (op != TK_SHR && op != TK_SHREQ) {
                occ_emit_u8(0x48); occ_emit_u8(0xC1); occ_emit_u8(0xE1); occ_emit_u8(sh);
                occ_emit_u8(0x48); occ_emit_u8(0xC1); occ_emit_u8(uns ? 0xE9 : 0xF9); occ_emit_u8(sh);
            }
        }
    }

    switch (op) {
    case TK_PLUS:    case TK_PLUSEQ:  if (!is32) occ_emit_u8(0x48); occ_emit_u8(0x01); occ_emit_u8(0xC8); break;
    case TK_MINUS:   case TK_MINUSEQ: if (!is32) occ_emit_u8(0x48); occ_emit_u8(0x29); occ_emit_u8(0xC8); break;
    case TK_STAR:    case TK_STAREQ:  if (!is32) occ_emit_u8(0x48); occ_emit_u8(0x0F); occ_emit_u8(0xAF); occ_emit_u8(0xC1); break;
    case TK_AMP:     case TK_ANDEQ:   if (!is32) occ_emit_u8(0x48); occ_emit_u8(0x21); occ_emit_u8(0xC8); break;
    case TK_PIPE:    case TK_OREQ:    if (!is32) occ_emit_u8(0x48); occ_emit_u8(0x09); occ_emit_u8(0xC8); break;
    case TK_CARET:   case TK_XOREQ:   if (!is32) occ_emit_u8(0x48); occ_emit_u8(0x31); occ_emit_u8(0xC8); break;
    case TK_SHL:     case TK_SHLEQ:   if (!is32) occ_emit_u8(0x48); occ_emit_u8(0xD3); occ_emit_u8(0xE0); break;
    case TK_SHR:     case TK_SHREQ:   if (!is32) occ_emit_u8(0x48); occ_emit_u8(0xD3); occ_emit_u8(uns ? 0xE8 : 0xF8); break;
    case TK_SLASH:   case TK_SLASHEQ:
    case TK_PERCENT: case TK_MODEQ:
        if (uns) {
            if (!is32) occ_emit_u8(0x48);
            occ_emit_u8(0x31); occ_emit_u8(0xD2); /* xor edx/rdx, edx/rdx */
            if (!is32) occ_emit_u8(0x48);
            occ_emit_u8(0xF7); occ_emit_u8(0xF1); /* div ecx/rcx */
        } else {
            if (!is32) occ_emit_u8(0x48);
            occ_emit_u8(0x99);                    /* cdq / cqo */
            if (!is32) occ_emit_u8(0x48);
            occ_emit_u8(0xF7); occ_emit_u8(0xF9); /* idiv ecx/rcx */
        }
        if (op == TK_PERCENT || op == TK_MODEQ) {
            if (!is32) occ_emit_u8(0x48);
            occ_emit_u8(0x89); occ_emit_u8(0xD0); /* mov eax/rax, edx/rdx */
        }
        break;
    default: break;
    }

    if (is32 && !uns) {
        occ_emit_u8(0x48); occ_emit_u8(0x63); occ_emit_u8(0xC0); /* movsxd rax, eax */
    } else if (is_bi) {
        emit_mask_bitint(g_occ.types[cty].bitint_bits, uns);
    }
    (void)is_pow2;
}

void occ_emit_call_func(const char *name) {
    occ_peep_barrier();
    u32 id = occ_add_or_get_func(name);
    occ_emit_u8(0xE8);
    if (g_occ.patch_cnt < OCC_MAX_PATCHES) {
        g_occ.patches[g_occ.patch_cnt].at_off = g_occ.text_len;
        g_occ.patches[g_occ.patch_cnt].target_func = (u16)id;
        g_occ.patches[g_occ.patch_cnt].is_addr_patch = 0;
        g_occ.patch_cnt++;
    } else {
        occ_fail("call patch overflow", 0);
    }
    occ_emit_u32(0);
}

void occ_emit_addr_of_func(u16 fid) {
    occ_peep_barrier();
    occ_emit_u8(0x48); occ_emit_u8(0xB8); /* movabs rax, imm64 */
    if (g_occ.patch_cnt < OCC_MAX_PATCHES) {
        g_occ.patches[g_occ.patch_cnt].at_off = g_occ.text_len;
        g_occ.patches[g_occ.patch_cnt].target_func = fid;
        g_occ.patches[g_occ.patch_cnt].is_addr_patch = 1;
        g_occ.patch_cnt++;
    } else {
        occ_fail("patch overflow", 0);
    }
    occ_emit_u64(0);
}

/* ==================== Data & BSS Allocation ==================== */

u64 occ_data_add_bytes(const void *bytes, usize len, u32 align) {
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

u64 occ_data_add_str(const char *s, usize len) {
    u64 va = occ_data_add_bytes(s, len, 1);
    u8 z = 0;
    (void)occ_data_add_bytes(&z, 1, 1);
    return va;
}

u64 occ_bss_alloc(u32 size, u32 align) {
    if (align < 1) align = 1;
    while ((g_occ.bss_len % align) != 0) g_occ.bss_len++;
    u64 va = OCC_DATA_VA + OCC_MAX_DATA + g_occ.bss_len;
    g_occ.bss_len += size > 0 ? size : 1;
    return va;
}

u64 occ_get_fp_neg_mask_va(bool is_f32) {
    if (is_f32) {
        if (!g_occ.fp_neg_f32_va) {
            u32 m[4] = { 0x80000000U, 0, 0, 0 };
            g_occ.fp_neg_f32_va = occ_data_add_bytes(m, 16, 16);
        }
        return g_occ.fp_neg_f32_va;
    }
    if (!g_occ.fp_neg_f64_va) {
        u64 m[2] = { 0x8000000000000000ULL, 0 };
        g_occ.fp_neg_f64_va = occ_data_add_bytes(m, 16, 16);
    }
    return g_occ.fp_neg_f64_va;
}

u64 occ_get_fp_abs_mask_va(bool is_f32) {
    if (is_f32) {
        if (!g_occ.fp_abs_f32_va) {
            u32 m[4] = { 0x7FFFFFFFU, 0, 0, 0 };
            g_occ.fp_abs_f32_va = occ_data_add_bytes(m, 16, 16);
        }
        return g_occ.fp_abs_f32_va;
    }
    if (!g_occ.fp_abs_f64_va) {
        u64 m[2] = { 0x7FFFFFFFFFFFFFFFULL, 0 };
        g_occ.fp_abs_f64_va = occ_data_add_bytes(m, 16, 16);
    }
    return g_occ.fp_abs_f64_va;
}

u64 occ_get_u64_bias_va(void) {
    if (!g_occ.fp_u64_bias_va) {
        u64 b = 0x43F0000000000000ULL; /* 2^64 */
        g_occ.fp_u64_bias_va = occ_data_add_bytes(&b, 8, 8);
    }
    return g_occ.fp_u64_bias_va;
}

u64 occ_get_fp_u63_va(bool is_f32) {
    if (is_f32) {
        if (!g_occ.fp_u63_f32_va) {
            u32 b = 0x5F000000U; /* 2^63f */
            g_occ.fp_u63_f32_va = occ_data_add_bytes(&b, 4, 4);
        }
        return g_occ.fp_u63_f32_va;
    }
    if (!g_occ.fp_u63_f64_va) {
        u64 b = 0x43E0000000000000ULL; /* 2^63 */
        g_occ.fp_u63_f64_va = occ_data_add_bytes(&b, 8, 8);
    }
    return g_occ.fp_u63_f64_va;
}

/* ==================== On-Demand Native x86_64 Runtime ==================== */

void occ_emit_start_stub(void) {
    occ_peep_barrier();
    g_occ.off_start = g_occ.text_len;
    occ_emit_u8(0x48); occ_emit_u8(0x31); occ_emit_u8(0xED); /* xor rbp, rbp */
    occ_emit_call_func("main");
    occ_emit_u8(0x48); occ_emit_u8(0x89); occ_emit_u8(0xC7); /* mov rdi, rax */
    occ_emit_u8(0xB8); occ_emit_u32(SYS_EXIT);               /* mov eax, SYS_EXIT */
    occ_emit_u8(0x0F); occ_emit_u8(0x05);                    /* syscall */
    occ_emit_u8(0xEB); occ_emit_u8(0xFE);                    /* jmp $ */
}

static bool rt_is_needed(const char *name) {
    i32 id = occ_find_func(name);
    if (id < 0 || g_occ.funcs[id].defined) return false;
    for (u32 i = 0; i < g_occ.patch_cnt; i++) {
        if (g_occ.patches[i].target_func == (u16)id) return true;
    }
    return false;
}

static void rt_begin_asm(const char *name, bool variadic) {
    occ_peep_barrier();
    u32 id = occ_add_or_get_func(name);
    g_occ.funcs[id].defined = 1;
    g_occ.funcs[id].is_rt_builtin = 1;
    g_occ.funcs[id].is_variadic = variadic ? 1 : 0;
    g_occ.funcs[id].text_off = g_occ.text_len;
}

static void rt_emit_spin_lock(u64 lock_va) {
    occ_emit_mov_rax_imm(lock_va);
    occ_peep_barrier();
    u32 spin = g_occ.text_len;
    occ_emit_u8(0xB9); occ_emit_u32(1);           /* mov ecx, 1 */
    occ_emit_u8(0x87); occ_emit_u8(0x08);         /* xchg [rax], ecx */
    occ_emit_u8(0x85); occ_emit_u8(0xC9);         /* test ecx, ecx */
    u32 jgot = occ_emit_je();                     /* jz got_lock */
    occ_emit_u8(0xF3); occ_emit_u8(0x90);         /* pause */
    occ_patch_rel32(occ_emit_jmp(), spin);        /* jmp spin */
    occ_patch_rel32(jgot, g_occ.text_len);
    occ_peep_barrier();
}

static void rt_emit_spin_unlock(u64 lock_va) {
    occ_emit_mov_rax_imm(lock_va);
    occ_emit_u8(0xC7); occ_emit_u8(0x00); occ_emit_u32(0); /* mov dword ptr [rax], 0 */
}

static void rt_emit_write_stdout(void) {
    if (!g_occ.stdout_lock_va) g_occ.stdout_lock_va = occ_bss_alloc(8, 8);
    rt_begin_asm("write_stdout", false);
    occ_emit_u8(0x55); occ_emit_u8(0x48); occ_emit_u8(0x89); occ_emit_u8(0xE5);
    occ_emit_u8(0x41); occ_emit_u8(0x54); /* push r12 */
    occ_emit_u8(0x41); occ_emit_u8(0x55); /* push r13 */
    occ_emit_u8(0x48); occ_emit_u8(0x81); occ_emit_u8(0xEC); occ_emit_u32(112);
    occ_emit_u8(0x49); occ_emit_u8(0x89); occ_emit_u8(0xFC); /* r12 = buf */
    occ_emit_u8(0x49); occ_emit_u8(0x89); occ_emit_u8(0xF5); /* r13 = len */
    /* Acquire lock so multi-threaded printf never interleaves chunks */
    rt_emit_spin_lock(g_occ.stdout_lock_va);
    u32 loop_top = g_occ.text_len;
    occ_emit_u8(0x4D); occ_emit_u8(0x85); occ_emit_u8(0xED); /* test r13, r13 */
    u32 jdone = occ_emit_je();
    occ_emit_u8(0x4C); occ_emit_u8(0x89); occ_emit_u8(0xE9); /* rcx = r13 */
    occ_emit_u8(0x48); occ_emit_u8(0x83); occ_emit_u8(0xF9); occ_emit_u8(64);
    occ_emit_u8(0x76); occ_emit_u8(0x05);
    occ_emit_u8(0xB9); occ_emit_u32(64);
    occ_emit_u8(0x48); occ_emit_u8(0xC7); occ_emit_u8(0x04); occ_emit_u8(0x24); occ_emit_u32(1);
    occ_emit_u8(0x89); occ_emit_u8(0x4C); occ_emit_u8(0x24); occ_emit_u8(0x08);
    occ_emit_u8(0xC7); occ_emit_u8(0x44); occ_emit_u8(0x24); occ_emit_u8(0x0C); occ_emit_u32(0);
    occ_emit_u8(0x48); occ_emit_u8(0xC7); occ_emit_u8(0x44); occ_emit_u8(0x24); occ_emit_u8(96); occ_emit_u32(0);
    occ_emit_u8(0x48); occ_emit_u8(0x8D); occ_emit_u8(0x7C); occ_emit_u8(0x24); occ_emit_u8(0x10);
    occ_emit_u8(0x4C); occ_emit_u8(0x89); occ_emit_u8(0xE6);
    occ_emit_u8(0x49); occ_emit_u8(0x01); occ_emit_u8(0xCC);
    occ_emit_u8(0x49); occ_emit_u8(0x29); occ_emit_u8(0xCD);
    occ_emit_u8(0xF3); occ_emit_u8(0xA4);
    u32 send_retry = g_occ.text_len;
    occ_emit_u8(0xBF); occ_emit_u32(1);
    occ_emit_u8(0x48); occ_emit_u8(0x89); occ_emit_u8(0xE6);
    occ_emit_u8(0xB8); occ_emit_u32(SYS_CHAN_SEND);
    occ_emit_u8(0x0F); occ_emit_u8(0x05);
    occ_emit_u8(0x48); occ_emit_u8(0x83); occ_emit_u8(0xF8); occ_emit_u8(0xFA);
    u32 jnext = occ_emit_jne();
    occ_emit_u8(0xB8); occ_emit_u32(SYS_YIELD);
    occ_emit_u8(0x0F); occ_emit_u8(0x05);
    occ_patch_rel32(occ_emit_jmp(), send_retry);
    occ_patch_rel32(jnext, g_occ.text_len);
    occ_patch_rel32(occ_emit_jmp(), loop_top);
    occ_patch_rel32(jdone, g_occ.text_len);
    rt_emit_spin_unlock(g_occ.stdout_lock_va);
    occ_emit_u8(0x48); occ_emit_u8(0x81); occ_emit_u8(0xC4); occ_emit_u32(112);
    occ_emit_u8(0x41); occ_emit_u8(0x5D);
    occ_emit_u8(0x41); occ_emit_u8(0x5C);
    occ_emit_u8(0x5D);
    occ_emit_u8(0xC3);
}

/* Emit a SysV variadic shim saving gp (6*8=48B) + fp (8*16=128B) save area at [rsp] */
static void rt_emit_reg_save_area(void) {
    occ_emit_u8(0x48); occ_emit_u8(0x81); occ_emit_u8(0xEC); occ_emit_u32(192);
    /* GP save at [rsp+0..47] */
    occ_emit_u8(0x48); occ_emit_u8(0x89); occ_emit_u8(0x3C); occ_emit_u8(0x24);
    occ_emit_u8(0x48); occ_emit_u8(0x89); occ_emit_u8(0x74); occ_emit_u8(0x24); occ_emit_u8(8);
    occ_emit_u8(0x48); occ_emit_u8(0x89); occ_emit_u8(0x54); occ_emit_u8(0x24); occ_emit_u8(16);
    occ_emit_u8(0x48); occ_emit_u8(0x89); occ_emit_u8(0x4C); occ_emit_u8(0x24); occ_emit_u8(24);
    occ_emit_u8(0x4C); occ_emit_u8(0x89); occ_emit_u8(0x44); occ_emit_u8(0x24); occ_emit_u8(32);
    occ_emit_u8(0x4C); occ_emit_u8(0x89); occ_emit_u8(0x4C); occ_emit_u8(0x24); occ_emit_u8(40);
    /* XMM save at [rsp+48..175] (16B slots; MUST use disp32 since 48+5*16=128 > +127!) */
    for (u8 x = 0; x < 8; x++) {
        occ_emit_u8(0xF2); occ_emit_u8(0x0F); occ_emit_u8(0x11);
        occ_emit_u8((u8)(0x84 | (x << 3))); occ_emit_u8(0x24); occ_emit_i32(48 + (i32)x * 16);
    }
    /* Save pointer to caller stack-overflow args (rbp+16) at [rsp+176] (gp[22]) */
    occ_emit_u8(0x48); occ_emit_u8(0x8D); occ_emit_u8(0x45); occ_emit_u8(0x10);
    occ_emit_u8(0x48); occ_emit_u8(0x89); occ_emit_u8(0x84); occ_emit_u8(0x24); occ_emit_i32(176);
}

/* Built-in C runtime snippets compiled on demand */
static const char g_rt_strlen[] =
    "unsigned long strlen(const char *s){unsigned long n=0;while(s[n])n++;return n;}\n";
static const char g_rt_str_extra[] =
    "unsigned long strnlen(const char *s,unsigned long m){unsigned long n=0;while(n<m&&s[n])n++;return n;}\n"
    "int strcmp(const char *a,const char *b){unsigned long i=0;while(a[i]&&a[i]==b[i])i++;return (unsigned char)a[i]-(unsigned char)b[i];}\n"
    "int strncmp(const char *a,const char *b,unsigned long n){unsigned long i=0;while(i<n&&a[i]&&a[i]==b[i])i++;return i==n?0:(unsigned char)a[i]-(unsigned char)b[i];}\n"
    "char *strcpy(char *d,const char *s){unsigned long i=0;while((d[i]=s[i]))i++;return d;}\n"
    "char *strncpy(char *d,const char *s,unsigned long n){unsigned long i=0;while(i<n&&s[i]){d[i]=s[i];i++;}while(i<n)d[i++]=0;return d;}\n"
    "char *strcat(char *d,const char *s){unsigned long i=0;while(d[i])i++;unsigned long j=0;while((d[i+j]=s[j]))j++;return d;}\n"
    "char *strncat(char *d,const char *s,unsigned long n){unsigned long i=0;while(d[i])i++;unsigned long j=0;while(j<n&&s[j]){d[i+j]=s[j];j++;}d[i+j]=0;return d;}\n"
    "char *strchr(const char *s,int c){while(*s){if(*s==(char)c)return (char*)s;s++;}return c==0?(char*)s:0;}\n"
    "char *strrchr(const char *s,int c){const char *r=0;do{if(*s==(char)c)r=s;}while(*s++);return (char*)r;}\n"
    "char *strstr(const char *h,const char *n){if(!*n)return (char*)h;for(;*h;h++){unsigned long i=0;while(n[i]&&h[i]==n[i])i++;if(!n[i])return (char*)h;}return 0;}\n"
    "void *memcpy(void *d,const void *s,unsigned long n){unsigned char *dd=d;const unsigned char *ss=s;for(unsigned long i=0;i<n;i++)dd[i]=ss[i];return d;}\n"
    "void *memmove(void *d,const void *s,unsigned long n){unsigned char *dd=d;const unsigned char *ss=s;if(dd<ss){for(unsigned long i=0;i<n;i++)dd[i]=ss[i];}else{for(unsigned long i=n;i>0;i--)dd[i-1]=ss[i-1];}return d;}\n"
    "void *memset(void *d,int v,unsigned long n){unsigned char *dd=d;for(unsigned long i=0;i<n;i++)dd[i]=(unsigned char)v;return d;}\n"
    "void *memset_explicit(void *d,int v,unsigned long n){volatile unsigned char *dd=d;for(unsigned long i=0;i<n;i++)dd[i]=(unsigned char)v;return d;}\n"
    "int memcmp(const void *a,const void *b,unsigned long n){const unsigned char *aa=a;const unsigned char *bb=b;for(unsigned long i=0;i<n;i++){if(aa[i]!=bb[i])return (int)aa[i]-(int)bb[i];}return 0;}\n"
    "void *memchr(const void *s,int c,unsigned long n){const unsigned char *p=s;for(unsigned long i=0;i<n;i++){if(p[i]==(unsigned char)c)return (void*)(p+i);}return 0;}\n"
    "void *memccpy(void *d,const void *s,int c,unsigned long n){unsigned char *dd=d;const unsigned char *ss=s;for(unsigned long i=0;i<n;i++){dd[i]=ss[i];if(ss[i]==(unsigned char)c)return dd+i+1;}return 0;}\n";

static const char g_rt_strdup[] =
    "char *strdup(const char *s){unsigned long n=strlen(s)+1;char *p=malloc(n);if(p)memcpy(p,s,n);return p;}\n"
    "char *strndup(const char *s,unsigned long m){unsigned long n=strnlen(s,m);char *p=malloc(n+1);if(p){memcpy(p,s,n);p[n]=0;}return p;}\n";

static const char g_rt_puts[] =
    "int putchar(int c){char b[2];b[0]=(char)c;write_stdout(b,1);return c;}\n"
    "int puts(const char *s){write_stdout(s,strlen(s));putchar(10);return 0;}\n";

static const char g_rt_printf_base[] =
    "static void __p_out(char *dst,unsigned long cap,unsigned long *pos,char c){if(dst){if(*pos+1<cap)dst[*pos]=c;}else putchar(c);(*pos)++;}\n"
    "static void __p_str(char *dst,unsigned long cap,unsigned long *pos,const char *s){if(!s)s=\"(null)\";while(*s)__p_out(dst,cap,pos,*s++);}\n"
    "static void __p_uint(char *dst,unsigned long cap,unsigned long *pos,unsigned long u,unsigned int base,int upper,int w,char pad){char b[68];const char *d=upper?\"0123456789ABCDEF\":\"0123456789abcdef\";unsigned int i=0;if(u==0)b[i++]='0';while(u>0){b[i++]=d[u%base];u/=base;}while((int)i<w)b[i++]=pad;while(i>0)__p_out(dst,cap,pos,b[--i]);}\n"
    "static unsigned long __p_gp(unsigned long *gp,int *gi){int k=(*gi)++;return k<6?gp[k]:((unsigned long*)gp[22])[k-6];}\n";

static const char g_rt_printf_fp[] =
    "static void __p_fp(char *dst,unsigned long cap,unsigned long *pos,double x,int prec){if(x!=x){__p_str(dst,cap,pos,\"nan\");return;}if(x<0.0){__p_out(dst,cap,pos,'-');x=-x;}if(x>1.7976931348623157e+308){__p_str(dst,cap,pos,\"inf\");return;}if(prec<0)prec=6;if(x>=18446744073709551616.0){unsigned long h=(unsigned long)(x*0.5);__p_uint(dst,cap,pos,h/500000000UL,10,0,0,' ');__p_uint(dst,cap,pos,(h%500000000UL)*2UL,10,0,9,'0');x=0.0;}else{if(x<9007199254740992.0){double r=0.5;for(unsigned int i=0;i<(unsigned int)prec;i++)r*=0.1;x+=r;}unsigned long ip=(unsigned long)x;__p_uint(dst,cap,pos,ip,10,0,0,' ');x-=(double)ip;}if(prec==0)return;__p_out(dst,cap,pos,'.');for(unsigned int i=0;i<(unsigned int)prec;i++){x*=10.0;int d=(int)x;if(d>9)d=9;if(d<0)d=0;__p_out(dst,cap,pos,(char)('0'+d));x-=(double)d;}}\n";

static const char g_rt_printf_nofp[] =
    "static void __p_fp(char *dst,unsigned long cap,unsigned long *pos,double x,int prec){(void)dst;(void)cap;(void)pos;(void)x;(void)prec;}\n";

static const char g_rt_printf_vfmt[] =
    "int __occ_vfmt(char *dst,unsigned long cap,const char *f,unsigned long *gp,double *fp,int gstart,int fstart){unsigned long pos=0;int gi=gstart,fi=fstart;while(*f){if(*f=='%'&&f[1]){f++;int pad=' ',w=0,prec=-1,is_l=0;if(*f=='0'){pad='0';f++;}while(*f>='0'&&*f<='9')w=w*10+(*f++-'0');if(*f=='.'){f++;prec=0;while(*f>='0'&&*f<='9')prec=prec*10+(*f++-'0');}while(*f=='l'||*f=='z'||*f=='h'){if(*f=='l')is_l++;f++;}char c=*f++;if(c=='d'||c=='i'){long rv=(long)__p_gp(gp,&gi);long v=is_l?rv:(long)(int)rv;unsigned long u=(unsigned long)v;if(v<0){__p_out(dst,cap,&pos,'-');u=(unsigned long)(-(v+1))+1UL;w--;}__p_uint(dst,cap,&pos,u,10,0,w,(char)pad);}else if(c=='u'||c=='x'||c=='X'||c=='o'||c=='b'||c=='B'){unsigned long rv=__p_gp(gp,&gi);unsigned long u=is_l?rv:(unsigned long)(unsigned int)rv;unsigned int bs=c=='u'?10U:(c=='o'?8U:(c=='b'||c=='B'?2U:16U));__p_uint(dst,cap,&pos,u,bs,c=='X'||c=='B',w,(char)pad);}else if(c=='p'){__p_str(dst,cap,&pos,\"0x\");__p_uint(dst,cap,&pos,__p_gp(gp,&gi),16,0,0,'0');}else if(c=='s'){__p_str(dst,cap,&pos,(const char*)__p_gp(gp,&gi));}else if(c=='c'){__p_out(dst,cap,&pos,(char)__p_gp(gp,&gi));}else if(c=='f'||c=='e'||c=='g'){__p_fp(dst,cap,&pos,fp[fi],prec);fi+=2;}else{__p_out(dst,cap,&pos,c);}}else{__p_out(dst,cap,&pos,*f++);}}if(dst&&cap>0)dst[pos<cap?pos:cap-1]=0;return (int)pos;}\n";

static const char g_rt_malloc[] =
    "typedef struct _OccBlk{unsigned long sz;unsigned long used;struct _OccBlk *next;}OccBlk;\n"
    "static OccBlk *__occ_heap_head;\n"
    "static int __occ_heap_lock;\n"
    "static void __occ_hlock(void){int v=1;while(atomic_exchange(&__occ_heap_lock,1)!=0){syscall3(1,0,0,0);}(void)v;}\n"
    "static void __occ_hunlock(void){atomic_store(&__occ_heap_lock,0);}\n"
    "void *malloc(unsigned long n){if(n==0)n=16;n=(n+15UL)&~15UL;__occ_hlock();OccBlk *b=__occ_heap_head;while(b){if(!b->used&&b->sz>=n){if(b->sz>=n+48UL){OccBlk *sp=(OccBlk*)((unsigned char*)b+32UL+n);sp->sz=b->sz-n-32UL;sp->used=0;sp->next=b->next;b->sz=n;b->next=sp;}b->used=1;__occ_hunlock();return (unsigned char*)b+32UL;}b=b->next;}unsigned long csz=(n+32UL+262143UL)&~262143UL;long vmo=syscall3(50,csz,0,0);if(vmo<=0){__occ_hunlock();return 0;}unsigned long va=0;if(syscall4(51,(unsigned long)vmo,0,3,(unsigned long)&va)!=0||va==0){__occ_hunlock();return 0;}OccBlk *nb=(OccBlk*)va;nb->sz=csz-32UL;nb->used=1;nb->next=__occ_heap_head;__occ_heap_head=nb;if(nb->sz>=n+48UL){OccBlk *sp=(OccBlk*)((unsigned char*)nb+32UL+n);sp->sz=nb->sz-n-32UL;sp->used=0;sp->next=nb->next;nb->sz=n;nb->next=sp;}__occ_hunlock();return (unsigned char*)nb+32UL;}\n"
    "void free(void *p){if(!p)return;__occ_hlock();OccBlk *b=(OccBlk*)((unsigned char*)p-32UL);b->used=0;__occ_hunlock();}\n"
    "void *calloc(unsigned long nm,unsigned long sz){unsigned long tot=nm*sz;void *p=malloc(tot);if(p)memset(p,0,tot);return p;}\n"
    "void *realloc(void *p,unsigned long n){if(!p)return malloc(n);if(n==0){free(p);return 0;}OccBlk *b=(OccBlk*)((unsigned char*)p-32UL);if(b->sz>=n)return p;void *np=malloc(n);if(!np)return 0;memcpy(np,p,b->sz);free(p);return np;}\n";

static const char g_rt_stdlib[] =
    "static unsigned long __occ_rng=88172645463325252ULL;\n"
    "void srand(unsigned int s){__occ_rng=s?s:1UL;}\n"
    "int rand(void){unsigned long x=__occ_rng;x^=x<<13;x^=x>>7;x^=x<<17;__occ_rng=x;return (int)(x&2147483647UL);}\n"
    "int abs(int x){return x<0?-x:x;}\n"
    "long labs(long x){return x<0?-x:x;}\n"
    "long llabs(long x){return x<0?-x:x;}\n"
    "long strtol(const char *s,char **endp,int base){while(*s==' '||*s=='\\t'||*s=='\\n')s++;int neg=0;if(*s=='-'){neg=1;s++;}else if(*s=='+')s++;if(base==0){if(s[0]=='0'&&(s[1]=='x'||s[1]=='X')){base=16;s+=2;}else if(s[0]=='0'){base=8;s++;}else base=10;}long v=0;while(*s){int d=99;if(*s>='0'&&*s<='9')d=*s-'0';else if(*s>='a'&&*s<='f')d=*s-'a'+10;else if(*s>='A'&&*s<='F')d=*s-'A'+10;if(d>=base)break;v=v*base+d;s++;}if(endp)*endp=(char*)s;return neg?-v:v;}\n"
    "unsigned long strtoul(const char *s,char **endp,int base){return (unsigned long)strtol(s,endp,base);}\n"
    "int atoi(const char *s){return (int)strtol(s,0,10);}\n"
    "long atol(const char *s){return strtol(s,0,10);}\n"
    "static void __occ_swap(unsigned char *a,unsigned char *b,unsigned long sz){for(unsigned long i=0;i<sz;i++){unsigned char t=a[i];a[i]=b[i];b[i]=t;}}\n"
    "void qsort(void *base,unsigned long n,unsigned long sz,int (*cmp)(const void*,const void*)){unsigned char *p=base;if(n<2||sz==0)return;for(unsigned long i=1;i<n;i++){unsigned long j=i;while(j>0&&cmp(p+(j-1)*sz,p+j*sz)>0){__occ_swap(p+(j-1)*sz,p+j*sz,sz);j--;}}}\n"
    "void *bsearch(const void *key,const void *base,unsigned long n,unsigned long sz,int (*cmp)(const void*,const void*)){const unsigned char *p=base;unsigned long lo=0,hi=n;while(lo<hi){unsigned long mid=lo+(hi-lo)/2;const void *el=p+mid*sz;int c=cmp(key,el);if(c==0)return (void*)el;if(c<0)hi=mid;else lo=mid+1;}return 0;}\n";

static const char g_rt_ctype[] =
    "int isalpha(int c){return (c>='a'&&c<='z')||(c>='A'&&c<='Z');}\n"
    "int isdigit(int c){return c>='0'&&c<='9';}\n"
    "int isalnum(int c){return isalpha(c)||isdigit(c);}\n"
    "int isxdigit(int c){return isdigit(c)||(c>='a'&&c<='f')||(c>='A'&&c<='F');}\n"
    "int isspace(int c){return c==' '||c=='\\t'||c=='\\n'||c=='\\r'||c=='\\v'||c=='\\f';}\n"
    "int isupper(int c){return c>='A'&&c<='Z';}\n"
    "int islower(int c){return c>='a'&&c<='z';}\n"
    "int isprint(int c){return c>=32&&c<127;}\n"
    "int iscntrl(int c){return (c>=0&&c<32)||c==127;}\n"
    "int ispunct(int c){return isprint(c)&&!isspace(c)&&!isalnum(c);}\n"
    "int toupper(int c){return islower(c)?c-32:c;}\n"
    "int tolower(int c){return isupper(c)?c+32:c;}\n";

static const char g_rt_math[] =
    "double floor(double x){long i=(long)x;return (double)(x<(double)i?i-1:i);}\n"
    "double ceil(double x){long i=(long)x;return (double)(x>(double)i?i+1:i);}\n"
    "double trunc(double x){return (double)(long)x;}\n"
    "double round(double x){return x>=0.0?floor(x+0.5):ceil(x-0.5);}\n"
    "double fmod(double x,double y){if(y==0.0)return 0.0;return x-trunc(x/y)*y;}\n"
    "double fmin(double x,double y){return x<y?x:y;}\n"
    "double fmax(double x,double y){return x>y?x:y;}\n"
    "int isnan(double x){return x!=x;}\n"
    "int isinf(double x){return fabs(x)>1.7976931348623157e+308;}\n"
    "int isfinite(double x){return !isnan(x)&&!isinf(x);}\n"
    "double sin(double x){double p=6.283185307179586;while(x>3.141592653589793)x-=p;while(x<-3.141592653589793)x+=p;double t=x,s=x,x2=x*x;for(int i=1;i<=8;i++){t*=-x2/(double)((2*i)*(2*i+1));s+=t;}return s;}\n"
    "double cos(double x){double p=6.283185307179586;while(x>3.141592653589793)x-=p;while(x<-3.141592653589793)x+=p;double t=1.0,s=1.0,x2=x*x;for(int i=1;i<=8;i++){t*=-x2/(double)((2*i-1)*(2*i));s+=t;}return s;}\n"
    "double tan(double x){return sin(x)/cos(x);}\n"
    "double exp(double x){double t=1.0,s=1.0;for(int i=1;i<=20;i++){t*=x/(double)i;s+=t;}return s;}\n"
    "double log(double x){if(x<=0.0)return 0.0;double k=0.0;while(x>2.0){x*=0.5;k+=0.6931471805599453;}while(x<0.5){x*=2.0;k-=0.6931471805599453;}double y=(x-1.0)/(x+1.0);double y2=y*y;double t=y,s=0.0;for(int i=1;i<=19;i+=2){s+=t/(double)i;t*=y2;}return 2.0*s+k;}\n"
    "double pow(double x,double y){if(y==0.0)return 1.0;if(x<=0.0)return 0.0;return exp(y*log(x));}\n";

static const char g_rt_stdbit[] =
    "unsigned int stdc_leading_zeros_ul(unsigned long x){if(x==0)return 64U;unsigned int n=0;while((x&(1UL<<63))==0){n++;x<<=1;}return n;}\n"
    "unsigned int stdc_leading_zeros_ui(unsigned int x){if(x==0)return 32U;unsigned int n=0;while((x&(1U<<31))==0){n++;x<<=1;}return n;}\n"
    "unsigned int stdc_trailing_zeros_ul(unsigned long x){if(x==0)return 64U;unsigned int n=0;while((x&1UL)==0){n++;x>>=1;}return n;}\n"
    "unsigned int stdc_trailing_zeros_ui(unsigned int x){if(x==0)return 32U;unsigned int n=0;while((x&1U)==0){n++;x>>=1;}return n;}\n"
    "unsigned int stdc_count_ones_ul(unsigned long x){unsigned int n=0;while(x){x&=x-1UL;n++;}return n;}\n"
    "unsigned int stdc_count_ones_ui(unsigned int x){unsigned int n=0;while(x){x&=x-1U;n++;}return n;}\n"
    "_Bool stdc_has_single_bit_ul(unsigned long x){return x!=0&&(x&(x-1UL))==0;}\n"
    "_Bool stdc_has_single_bit_ui(unsigned int x){return x!=0&&(x&(x-1U))==0;}\n"
    "unsigned int stdc_bit_width_ul(unsigned long x){return 64U-stdc_leading_zeros_ul(x);}\n"
    "unsigned int stdc_bit_width_ui(unsigned int x){return 32U-stdc_leading_zeros_ui(x);}\n"
    "unsigned long stdc_bit_ceil_ul(unsigned long x){if(x<=1UL)return 1UL;return 1UL<<stdc_bit_width_ul(x-1UL);}\n"
    "unsigned long stdc_bit_floor_ul(unsigned long x){if(x==0)return 0UL;return 1UL<<(stdc_bit_width_ul(x)-1U);}\n";

static const char g_rt_threads[] =
    "typedef struct{int (*fn)(void*);void *arg;}__OccThrdArg;\n"
    "void __occ_thrd_tramp(void *p){__OccThrdArg *a=p;int r=a->fn(a->arg);free(a);exit(r);}\n"
    "int thrd_create(long *thr,int (*fn)(void*),void *arg){void *stk=malloc(32768UL);if(!stk)return 1;__OccThrdArg *a=malloc(sizeof(__OccThrdArg));if(!a){free(stk);return 1;}a->fn=fn;a->arg=arg;unsigned long top=((unsigned long)stk+32768UL)&~15UL;unsigned int cap=0;long rc=syscall4(60,(unsigned long)__occ_thrd_tramp,top,(unsigned long)a,(unsigned long)&cap);if(rc!=0||cap==0){free(a);free(stk);return 4;}if(thr)*thr=(long)cap;return 0;}\n"
    "int thrd_join(long thr,int *res){long rc=syscall3(61,(unsigned long)thr,0,0);syscall3(11,(unsigned long)thr,0,0);if(res)*res=(int)rc;return 0;}\n"
    "long thrd_current(void){return syscall3(62,0,0,0);}\n"
    "void thrd_yield(void){syscall3(1,0,0,0);}\n"
    "typedef struct{int lock;}mtx_t;\n"
    "int mtx_init(mtx_t *m,int t){(void)t;m->lock=0;return 0;}\n"
    "int mtx_lock(mtx_t *m){while(atomic_exchange(&m->lock,1)!=0){thrd_yield();}return 0;}\n"
    "int mtx_trylock(mtx_t *m){return atomic_exchange(&m->lock,1)==0?0:3;}\n"
    "int mtx_unlock(mtx_t *m){atomic_store(&m->lock,0);return 0;}\n"
    "void mtx_destroy(mtx_t *m){m->lock=0;}\n"
    "typedef struct{int seq;}cnd_t;\n"
    "int cnd_init(cnd_t *c){c->seq=0;return 0;}\n"
    "int cnd_signal(cnd_t *c){atomic_fetch_add(&c->seq,1);return 0;}\n"
    "int cnd_broadcast(cnd_t *c){atomic_fetch_add(&c->seq,1);return 0;}\n"
    "int cnd_wait(cnd_t *c,mtx_t *m){int s=atomic_load(&c->seq);mtx_unlock(m);while(atomic_load(&c->seq)==s){thrd_yield();}mtx_lock(m);return 0;}\n"
    "void cnd_destroy(cnd_t *c){(void)c;}\n"
    "typedef struct{int state;}once_flag;\n"
    "void call_once(once_flag *f,void (*fn)(void)){int exp=0;if(atomic_compare_exchange_strong(&f->state,&exp,1)){fn();atomic_store(&f->state,2);}else{while(atomic_load(&f->state)!=2){thrd_yield();}}}\n";

static const char g_rt_time[] =
    "typedef struct{long tv_sec;long tv_nsec;}timespec;\n"
    "long time(long *t){long v=syscall3(96,0,0,0);if(t)*t=v;return v;}\n"
    "long clock(void){return (long)(time_ns()/1000UL);}\n"
    "int timespec_get(timespec *ts,int base){if(base!=1||!ts)return 0;long s=syscall3(96,0,0,0);unsigned long ns=time_ns();ts->tv_sec=s;ts->tv_nsec=(long)(ns%1000000000UL);return 1;}\n";

static const char g_rt_assert[] =
    "void __occ_assert_fail(const char *e,const char *f,int l){printf(\"ASSERTION FAILED: %s (%s:%d)\\n\",e,f,l);abort();}\n";

static const char g_rt_errno[] = "int errno = 0;\n";

static void rt_compile_c(const char *src) {
    g_occ.in_runtime_compile = true;
    occ_parse_snippet(src, psh_strlen(src));
    g_occ.in_runtime_compile = false;
}

void occ_emit_needed_runtime(void) {
    /* Iteratively satisfy transitive runtime dependencies (bounded to 4 passes) */
    for (int pass = 0; pass < 4 && !g_occ.failed; pass++) {
        bool any = false;

        if (rt_is_needed("printf")) {
            any = true;
            rt_begin_asm("printf", true);
            occ_emit_u8(0x55); occ_emit_u8(0x48); occ_emit_u8(0x89); occ_emit_u8(0xE5);
            rt_emit_reg_save_area();
            /* __occ_vfmt(NULL, 0, fmt=rdi, gp=rsp, fp=rsp+48, gstart=1, fstart=0) */
            occ_emit_u8(0x48); occ_emit_u8(0x89); occ_emit_u8(0xFA); /* rdx = fmt (rdi) */
            occ_emit_u8(0x31); occ_emit_u8(0xFF);                   /* rdi = NULL */
            occ_emit_u8(0x31); occ_emit_u8(0xF6);                   /* rsi = 0 */
            occ_emit_u8(0x48); occ_emit_u8(0x89); occ_emit_u8(0xE1); /* rcx = rsp (gp) */
            occ_emit_u8(0x4C); occ_emit_u8(0x8D); occ_emit_u8(0x44); occ_emit_u8(0x24); occ_emit_u8(48); /* r8 = fp */
            occ_emit_u8(0x41); occ_emit_u8(0xB9); occ_emit_u32(1);   /* r9 = gstart=1 */
            occ_emit_u8(0x6A); occ_emit_u8(0);                       /* push fstart=0 */
            occ_emit_u8(0x6A); occ_emit_u8(0);                       /* keep 16B align */
            occ_emit_call_func("__occ_vfmt");
            occ_emit_u8(0x48); occ_emit_u8(0x89); occ_emit_u8(0xEC);
            occ_emit_u8(0x5D); occ_emit_u8(0xC3);
        }
        if (rt_is_needed("fprintf")) {
            any = true;
            rt_begin_asm("fprintf", true);
            occ_emit_u8(0x55); occ_emit_u8(0x48); occ_emit_u8(0x89); occ_emit_u8(0xE5);
            rt_emit_reg_save_area();
            occ_emit_u8(0x48); occ_emit_u8(0x89); occ_emit_u8(0xF2); /* rdx = fmt (rsi) */
            occ_emit_u8(0x31); occ_emit_u8(0xFF);
            occ_emit_u8(0x31); occ_emit_u8(0xF6);
            occ_emit_u8(0x48); occ_emit_u8(0x89); occ_emit_u8(0xE1);
            occ_emit_u8(0x4C); occ_emit_u8(0x8D); occ_emit_u8(0x44); occ_emit_u8(0x24); occ_emit_u8(48);
            occ_emit_u8(0x41); occ_emit_u8(0xB9); occ_emit_u32(2);   /* gstart=2 */
            occ_emit_u8(0x6A); occ_emit_u8(0);
            occ_emit_u8(0x6A); occ_emit_u8(0);
            occ_emit_call_func("__occ_vfmt");
            occ_emit_u8(0x48); occ_emit_u8(0x89); occ_emit_u8(0xEC);
            occ_emit_u8(0x5D); occ_emit_u8(0xC3);
        }
        if (rt_is_needed("sprintf")) {
            any = true;
            rt_begin_asm("sprintf", true);
            occ_emit_u8(0x55); occ_emit_u8(0x48); occ_emit_u8(0x89); occ_emit_u8(0xE5);
            rt_emit_reg_save_area();
            occ_emit_u8(0x48); occ_emit_u8(0x89); occ_emit_u8(0xF2); /* rdx = fmt (rsi) */
            occ_emit_u8(0xBE); occ_emit_u32(16384);                  /* rsi = cap */
            occ_emit_u8(0x48); occ_emit_u8(0x89); occ_emit_u8(0xE1);
            occ_emit_u8(0x4C); occ_emit_u8(0x8D); occ_emit_u8(0x44); occ_emit_u8(0x24); occ_emit_u8(48);
            occ_emit_u8(0x41); occ_emit_u8(0xB9); occ_emit_u32(2);
            occ_emit_u8(0x6A); occ_emit_u8(0);
            occ_emit_u8(0x6A); occ_emit_u8(0);
            occ_emit_call_func("__occ_vfmt");
            occ_emit_u8(0x48); occ_emit_u8(0x89); occ_emit_u8(0xEC);
            occ_emit_u8(0x5D); occ_emit_u8(0xC3);
        }
        if (rt_is_needed("snprintf")) {
            any = true;
            rt_begin_asm("snprintf", true);
            occ_emit_u8(0x55); occ_emit_u8(0x48); occ_emit_u8(0x89); occ_emit_u8(0xE5);
            rt_emit_reg_save_area();
            /* rdi=dst, rsi=cap, rdx=fmt already match! */
            occ_emit_u8(0x48); occ_emit_u8(0x89); occ_emit_u8(0xE1);
            occ_emit_u8(0x4C); occ_emit_u8(0x8D); occ_emit_u8(0x44); occ_emit_u8(0x24); occ_emit_u8(48);
            occ_emit_u8(0x41); occ_emit_u8(0xB9); occ_emit_u32(3);
            occ_emit_u8(0x6A); occ_emit_u8(0);
            occ_emit_u8(0x6A); occ_emit_u8(0);
            occ_emit_call_func("__occ_vfmt");
            occ_emit_u8(0x48); occ_emit_u8(0x89); occ_emit_u8(0xEC);
            occ_emit_u8(0x5D); occ_emit_u8(0xC3);
        }
        if (rt_is_needed("__occ_vfmt")) {
            any = true;
            i32 pid = occ_find_func("putchar");
            if (pid < 0 || !g_occ.funcs[pid].defined) rt_compile_c(g_rt_puts);
            rt_compile_c(g_rt_printf_base);
            rt_compile_c(g_occ.uses_fp ? g_rt_printf_fp : g_rt_printf_nofp);
            rt_compile_c(g_rt_printf_vfmt);
        } else if (rt_is_needed("puts") || rt_is_needed("putchar")) {
            any = true;
            rt_compile_c(g_rt_puts);
        }
        if (rt_is_needed("__occ_assert_fail")) { any = true; rt_compile_c(g_rt_assert); }
        if (rt_is_needed("strdup") || rt_is_needed("strndup")) { any = true; rt_compile_c(g_rt_strdup); }
        if (rt_is_needed("thrd_create") || rt_is_needed("thrd_join") || rt_is_needed("thrd_current") ||
            rt_is_needed("thrd_yield") || rt_is_needed("mtx_init") || rt_is_needed("mtx_lock") ||
            rt_is_needed("mtx_trylock") || rt_is_needed("mtx_unlock") || rt_is_needed("mtx_destroy") ||
            rt_is_needed("cnd_init") || rt_is_needed("cnd_signal") || rt_is_needed("cnd_broadcast") ||
            rt_is_needed("cnd_wait") || rt_is_needed("cnd_destroy") || rt_is_needed("call_once")) {
            any = true; rt_compile_c(g_rt_threads);
        }
        if (rt_is_needed("malloc") || rt_is_needed("calloc") || rt_is_needed("realloc") || rt_is_needed("free")) {
            any = true; rt_compile_c(g_rt_malloc);
        }
        if (rt_is_needed("atoi") || rt_is_needed("atol") || rt_is_needed("strtol") ||
            rt_is_needed("strtoul") || rt_is_needed("abs") || rt_is_needed("labs") ||
            rt_is_needed("llabs") || rt_is_needed("qsort") || rt_is_needed("bsearch") ||
            rt_is_needed("rand") || rt_is_needed("srand")) {
            any = true; rt_compile_c(g_rt_stdlib);
        }
        if (rt_is_needed("strlen")) { any = true; rt_compile_c(g_rt_strlen); }
        if (rt_is_needed("strnlen") || rt_is_needed("strcmp") || rt_is_needed("strncmp") ||
            rt_is_needed("strcpy") || rt_is_needed("strncpy") || rt_is_needed("strcat") ||
            rt_is_needed("strncat") || rt_is_needed("strchr") || rt_is_needed("strrchr") ||
            rt_is_needed("strstr") || rt_is_needed("memcpy") || rt_is_needed("memmove") ||
            rt_is_needed("memset") || rt_is_needed("memset_explicit") || rt_is_needed("memcmp") ||
            rt_is_needed("memchr") || rt_is_needed("memccpy")) {
            any = true; rt_compile_c(g_rt_str_extra);
        }
        if (rt_is_needed("isalpha") || rt_is_needed("isdigit") || rt_is_needed("isalnum") ||
            rt_is_needed("isxdigit") || rt_is_needed("isspace") || rt_is_needed("isupper") ||
            rt_is_needed("islower") || rt_is_needed("isprint") || rt_is_needed("ispunct") ||
            rt_is_needed("iscntrl") || rt_is_needed("toupper") || rt_is_needed("tolower")) {
            any = true; rt_compile_c(g_rt_ctype);
        }
        if (rt_is_needed("floor") || rt_is_needed("ceil") || rt_is_needed("trunc") ||
            rt_is_needed("round") || rt_is_needed("fmod") || rt_is_needed("fmin") ||
            rt_is_needed("fmax") || rt_is_needed("sin") || rt_is_needed("cos") ||
            rt_is_needed("tan") || rt_is_needed("exp") || rt_is_needed("log") ||
            rt_is_needed("pow") || rt_is_needed("isnan") || rt_is_needed("isinf") ||
            rt_is_needed("isfinite")) {
            any = true; rt_compile_c(g_rt_math);
        }
        if (rt_is_needed("stdc_leading_zeros_ul") || rt_is_needed("stdc_leading_zeros_ui") ||
            rt_is_needed("stdc_trailing_zeros_ul") || rt_is_needed("stdc_trailing_zeros_ui") ||
            rt_is_needed("stdc_count_ones_ul") || rt_is_needed("stdc_count_ones_ui") ||
            rt_is_needed("stdc_has_single_bit_ul") || rt_is_needed("stdc_has_single_bit_ui") ||
            rt_is_needed("stdc_bit_width_ul") || rt_is_needed("stdc_bit_width_ui") ||
            rt_is_needed("stdc_bit_ceil_ul") || rt_is_needed("stdc_bit_floor_ul")) {
            any = true; rt_compile_c(g_rt_stdbit);
        }
        if (rt_is_needed("time") || rt_is_needed("clock") || rt_is_needed("timespec_get")) {
            any = true; rt_compile_c(g_rt_time);
        }
        if (rt_is_needed("sqrt")) {
            any = true; rt_begin_asm("sqrt", false);
            occ_emit_u8(0xF2); occ_emit_u8(0x0F); occ_emit_u8(0x51); occ_emit_u8(0xC0); occ_emit_u8(0xC3);
        }
        if (rt_is_needed("sqrtf")) {
            any = true; rt_begin_asm("sqrtf", false);
            occ_emit_u8(0xF3); occ_emit_u8(0x0F); occ_emit_u8(0x51); occ_emit_u8(0xC0); occ_emit_u8(0xC3);
        }
        if (rt_is_needed("fabs")) {
            any = true;
            u64 mva = occ_get_fp_abs_mask_va(false);
            rt_begin_asm("fabs", false);
            occ_emit_mov_rax_imm(mva);
            occ_emit_u8(0x66); occ_emit_u8(0x0F); occ_emit_u8(0x54); occ_emit_u8(0x00); occ_emit_u8(0xC3);
        }
        if (rt_is_needed("fabsf")) {
            any = true;
            u64 mva = occ_get_fp_abs_mask_va(true);
            rt_begin_asm("fabsf", false);
            occ_emit_mov_rax_imm(mva);
            occ_emit_u8(0x0F); occ_emit_u8(0x54); occ_emit_u8(0x00); occ_emit_u8(0xC3);
        }
        if (rt_is_needed("write_stdout")) { any = true; rt_emit_write_stdout(); }
        if (rt_is_needed("syscall3")) {
            any = true; rt_begin_asm("syscall3", false);
            occ_emit_u8(0x48); occ_emit_u8(0x89); occ_emit_u8(0xF8);
            occ_emit_u8(0x48); occ_emit_u8(0x89); occ_emit_u8(0xF7);
            occ_emit_u8(0x48); occ_emit_u8(0x89); occ_emit_u8(0xD6);
            occ_emit_u8(0x48); occ_emit_u8(0x89); occ_emit_u8(0xCA);
            occ_emit_u8(0x0F); occ_emit_u8(0x05); occ_emit_u8(0xC3);
        }
        if (rt_is_needed("syscall4")) {
            any = true; rt_begin_asm("syscall4", false);
            occ_emit_u8(0x48); occ_emit_u8(0x89); occ_emit_u8(0xF8); /* rax = num (rdi) */
            occ_emit_u8(0x48); occ_emit_u8(0x89); occ_emit_u8(0xF7); /* rdi = a0 (rsi) */
            occ_emit_u8(0x48); occ_emit_u8(0x89); occ_emit_u8(0xD6); /* rsi = a1 (rdx) */
            occ_emit_u8(0x48); occ_emit_u8(0x89); occ_emit_u8(0xCA); /* rdx = a2 (rcx) */
            occ_emit_u8(0x4D); occ_emit_u8(0x89); occ_emit_u8(0xC2); /* r10 = a3 (r8) */
            occ_emit_u8(0x0F); occ_emit_u8(0x05); occ_emit_u8(0xC3);
        }
        if (rt_is_needed("exit") || rt_is_needed("_Exit")) {
            if (rt_is_needed("exit")) {
                any = true; rt_begin_asm("exit", false);
                occ_emit_u8(0xB8); occ_emit_u32(SYS_EXIT); occ_emit_u8(0x0F); occ_emit_u8(0x05); occ_emit_u8(0xEB); occ_emit_u8(0xFE);
            }
            if (rt_is_needed("_Exit")) {
                any = true; rt_begin_asm("_Exit", false);
                occ_emit_u8(0xB8); occ_emit_u32(SYS_EXIT); occ_emit_u8(0x0F); occ_emit_u8(0x05); occ_emit_u8(0xEB); occ_emit_u8(0xFE);
            }
        }
        if (rt_is_needed("abort")) {
            any = true; rt_begin_asm("abort", false);
            occ_emit_u8(0xBF); occ_emit_u32(134); occ_emit_u8(0xB8); occ_emit_u32(SYS_EXIT);
            occ_emit_u8(0x0F); occ_emit_u8(0x05); occ_emit_u8(0xEB); occ_emit_u8(0xFE);
        }
        if (rt_is_needed("time_ns")) {
            any = true; rt_begin_asm("time_ns", false);
            occ_emit_u8(0xB8); occ_emit_u32(SYS_GET_TIME_NS); occ_emit_u8(0x0F); occ_emit_u8(0x05); occ_emit_u8(0xC3);
        }
        if (rt_is_needed("sleep_ms")) {
            any = true; rt_begin_asm("sleep_ms", false);
            occ_emit_u8(0xB8); occ_emit_u32(SYS_SLEEP_MS); occ_emit_u8(0x0F); occ_emit_u8(0x05); occ_emit_u8(0xC3);
        }
        (void)g_rt_errno;
        if (!any) break;
    }
}

/* ==================== W^X ELF64 Emitter & Validator ==================== */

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

bool occ_emit_elf64(u8 *out, usize cap, usize *out_len) {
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
