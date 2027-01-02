#include "web_js.h"

/* Freestanding pure-integer JavaScript (ES5 + ES6–ES2023 subset) engine.
 * ZERO float/double C types, ZERO libc, ZERO unsafe C APIs. */

/* ==================== Pure-Integer IEEE-754 Binary64 ==================== */

#define F64_EXP_MASK  0x7FF0000000000000ULL
#define F64_MANT_MASK 0x000FFFFFFFFFFFFFULL
#define F64_IMPLICIT  0x0010000000000000ULL
#define F64_SIGN      0x8000000000000000ULL
#define F64_QNAN      0x7FF8000000000000ULL
#define F64_INF_POS   0x7FF0000000000000ULL
#define F64_ZERO      0x0000000000000000ULL
#define F64_ONE       0x3FF0000000000000ULL

static u64 f64_pack(u64 sign, i32 exp, u64 mant) {
    if (mant == 0) return sign;
    while (mant >= (F64_IMPLICIT << 1)) { mant >>= 1; exp++; }
    while (mant < F64_IMPLICIT && exp > -1022) { mant <<= 1; exp--; }
    if (exp > 1023) return sign | F64_INF_POS;
    if (exp < -1022) {
        i32 sh = -1022 - exp;
        if (sh >= 53) return sign;
        return sign | (mant >> sh);
    }
    return sign | ((u64)(exp + 1023) << 52) | (mant & F64_MANT_MASK);
}

static void f64_unpack(u64 a, u64 *sign, i32 *exp, u64 *mant) {
    *sign = a & F64_SIGN;
    u32 be = (u32)((a >> 52) & 0x7FFU);
    u64 m = a & F64_MANT_MASK;
    if (be == 0) {
        *exp = -1022;
        *mant = m;
    } else {
        *exp = (i32)be - 1023;
        *mant = F64_IMPLICIT | m;
    }
}

bool js_f64_isnan(u64 a) {
    return (a & F64_EXP_MASK) == F64_EXP_MASK && (a & F64_MANT_MASK) != 0;
}

static bool f64_isinf(u64 a) {
    return (a & F64_EXP_MASK) == F64_EXP_MASK && (a & F64_MANT_MASK) == 0;
}

u64 js_f64_abs(u64 a) { return a & ~F64_SIGN; }
u64 js_f64_neg(u64 a) { return js_f64_isnan(a) ? a : (a ^ F64_SIGN); }

u64 js_f64_from_i64(i64 x) {
    if (x == 0) return F64_ZERO;
    u64 sign = 0;
    u64 ux = (u64)x;
    if (x < 0) { sign = F64_SIGN; ux = (~ux) + 1ULL; }
    i32 exp = 52;
    while (ux >= (F64_IMPLICIT << 1)) { ux >>= 1; exp++; }
    while (ux < F64_IMPLICIT) { ux <<= 1; exp--; }
    return sign | ((u64)(exp + 1023) << 52) | (ux & F64_MANT_MASK);
}

i64 js_f64_to_i64(u64 a) {
    if (js_f64_isnan(a) || f64_isinf(a)) return 0;
    u64 sign = 0, mant = 0; i32 exp = 0;
    f64_unpack(a, &sign, &exp, &mant);
    if (mant == 0 || exp < 0) return 0;
    if (exp >= 63) return sign ? (-9223372036854775807LL - 1LL) : 9223372036854775807LL;
    u64 ux = (exp >= 52) ? (mant << (exp - 52)) : (mant >> (52 - exp));
    return sign ? -(i64)ux : (i64)ux;
}

u64 js_f64_add(u64 a, u64 b) {
    if (js_f64_isnan(a) || js_f64_isnan(b)) return F64_QNAN;
    if (f64_isinf(a)) return (f64_isinf(b) && ((a ^ b) & F64_SIGN)) ? F64_QNAN : a;
    if (f64_isinf(b)) return b;
    u64 sa = 0, sb = 0, ma = 0, mb = 0; i32 ea = 0, eb = 0;
    f64_unpack(a, &sa, &ea, &ma);
    f64_unpack(b, &sb, &eb, &mb);
    if (ma == 0) return (mb == 0) ? (sa & sb) : b;
    if (mb == 0) return a;
    if (ea < eb) {
        u64 ts = sa; sa = sb; sb = ts;
        i32 te = ea; ea = eb; eb = te;
        u64 tm = ma; ma = mb; mb = tm;
    }
    i32 diff = ea - eb;
    if (diff > 60) return a;
    mb >>= diff;
    if (sa == sb) {
        u64 r = ma + mb;
        return f64_pack(sa, ea, r);
    }
    if (ma >= mb) {
        u64 r = ma - mb;
        return r == 0 ? F64_ZERO : f64_pack(sa, ea, r);
    }
    return f64_pack(sb, ea, mb - ma);
}

u64 js_f64_sub(u64 a, u64 b) { return js_f64_add(a, js_f64_neg(b)); }

static void u64_mul128(u64 a, u64 b, u64 *hi, u64 *lo) {
    u64 a0 = a & 0xFFFFFFFFULL, a1 = a >> 32;
    u64 b0 = b & 0xFFFFFFFFULL, b1 = b >> 32;
    u64 p00 = a0 * b0, p01 = a0 * b1, p10 = a1 * b0, p11 = a1 * b1;
    u64 mid = (p00 >> 32) + (p01 & 0xFFFFFFFFULL) + (p10 & 0xFFFFFFFFULL);
    *lo = (p00 & 0xFFFFFFFFULL) | (mid << 32);
    *hi = p11 + (p01 >> 32) + (p10 >> 32) + (mid >> 32);
}

u64 js_f64_mul(u64 a, u64 b) {
    if (js_f64_isnan(a) || js_f64_isnan(b)) return F64_QNAN;
    u64 sign = (a ^ b) & F64_SIGN;
    if (f64_isinf(a) || f64_isinf(b)) {
        if ((a & ~F64_SIGN) == 0 || (b & ~F64_SIGN) == 0) return F64_QNAN;
        return sign | F64_INF_POS;
    }
    u64 sa = 0, sb = 0, ma = 0, mb = 0; i32 ea = 0, eb = 0;
    f64_unpack(a, &sa, &ea, &ma);
    f64_unpack(b, &sb, &eb, &mb);
    if (ma == 0 || mb == 0) return sign;
    u64 hi = 0, lo = 0;
    u64_mul128(ma, mb, &hi, &lo);
    /* Both mantissas are 53-bit: product is 105..106 bits -> shift right 52 */
    u64 r = (hi << 12) | (lo >> 52);
    return f64_pack(sign, ea + eb, r);
}

u64 js_f64_div(u64 a, u64 b) {
    if (js_f64_isnan(a) || js_f64_isnan(b)) return F64_QNAN;
    u64 sign = (a ^ b) & F64_SIGN;
    if ((b & ~F64_SIGN) == 0) {
        if ((a & ~F64_SIGN) == 0) return F64_QNAN;
        return sign | F64_INF_POS;
    }
    if (f64_isinf(a)) return f64_isinf(b) ? F64_QNAN : (sign | F64_INF_POS);
    if (f64_isinf(b)) return sign;
    u64 sa = 0, sb = 0, ma = 0, mb = 0; i32 ea = 0, eb = 0;
    f64_unpack(a, &sa, &ea, &ma);
    f64_unpack(b, &sb, &eb, &mb);
    if (ma == 0) return sign;
    while (ma < F64_IMPLICIT) { ma <<= 1; ea--; }
    while (mb < F64_IMPLICIT) { mb <<= 1; eb--; }
    u64 q = 0;
    u64 rem = ma;
    for (int i = 52; i >= 0; i--) {
        if (rem >= mb) { q |= (1ULL << i); rem -= mb; }
        rem <<= 1;
    }
    return f64_pack(sign, ea - eb, q);
}

i32 js_f64_cmp(u64 a, u64 b) {
    if (js_f64_isnan(a) || js_f64_isnan(b)) return -2;
    if (((a | b) & ~F64_SIGN) == 0) return 0;
    bool na = (a & F64_SIGN) != 0, nb = (b & F64_SIGN) != 0;
    if (na != nb) return na ? -1 : 1;
    u64 aa = a & ~F64_SIGN, bb = b & ~F64_SIGN;
    if (aa == bb) return 0;
    i32 r = aa < bb ? -1 : 1;
    return na ? -r : r;
}

u64 js_f64_floor(u64 a) {
    if (js_f64_isnan(a) || f64_isinf(a)) return a;
    i64 iv = js_f64_to_i64(a);
    u64 fv = js_f64_from_i64(iv);
    if (js_f64_cmp(a, fv) < 0) return js_f64_sub(fv, F64_ONE);
    return fv;
}

u64 js_f64_ceil(u64 a) {
    if (js_f64_isnan(a) || f64_isinf(a)) return a;
    i64 iv = js_f64_to_i64(a);
    u64 fv = js_f64_from_i64(iv);
    if (js_f64_cmp(a, fv) > 0) return js_f64_add(fv, F64_ONE);
    return fv;
}

u64 js_f64_sqrt(u64 a) {
    if (js_f64_isnan(a) || (a & F64_SIGN)) return ((a & ~F64_SIGN) == 0) ? a : F64_QNAN;
    if ((a & ~F64_SIGN) == 0 || f64_isinf(a)) return a;
    u64 half = 0x3FE0000000000000ULL;
    u64 x = a;
    u64 sa = 0, ma = 0; i32 ea = 0;
    f64_unpack(a, &sa, &ea, &ma);
    x = f64_pack(0, ea / 2, F64_IMPLICIT);
    for (int i = 0; i < 16; i++) {
        u64 nx = js_f64_mul(half, js_f64_add(x, js_f64_div(a, x)));
        if (nx == x) break;
        x = nx;
    }
    return x;
}

u64 js_f64_sin(u64 a) {
    if (js_f64_isnan(a) || f64_isinf(a)) return F64_QNAN;
    const u64 PI = 0x400921FB54442D18ULL;
    const u64 TWO_PI = 0x401921FB54442D18ULL;
    /* Range reduce */
    u64 k = js_f64_floor(js_f64_div(js_f64_add(a, PI), TWO_PI));
    u64 x = js_f64_sub(a, js_f64_mul(k, TWO_PI));
    u64 x2 = js_f64_mul(x, x);
    u64 term = x, sum = x;
    for (i64 i = 1; i <= 10; i++) {
        term = js_f64_neg(js_f64_div(js_f64_mul(term, x2), js_f64_from_i64((2 * i) * (2 * i + 1))));
        sum = js_f64_add(sum, term);
    }
    return sum;
}

u64 js_f64_cos(u64 a) {
    const u64 HALF_PI = 0x3FF921FB54442D18ULL;
    return js_f64_sin(js_f64_add(a, HALF_PI));
}

u64 js_f64_parse(const char *s, usize len) {
    if (!s || len == 0) return F64_QNAN;
    usize i = 0;
    while (i < len && web_isspace(s[i])) i++;
    if (i >= len) return F64_ZERO;
    bool neg = false;
    if (s[i] == '-') { neg = true; i++; }
    else if (s[i] == '+') i++;
    if (i + 8 <= len && web_slice_eq_ci(s + i, 8, "Infinity")) return neg ? (F64_SIGN | F64_INF_POS) : F64_INF_POS;
    if (i + 3 <= len && web_slice_eq_ci(s + i, 3, "NaN")) return F64_QNAN;
    /* Hex integer 0x... */
    if (i + 2 < len && s[i] == '0' && (s[i + 1] == 'x' || s[i + 1] == 'X')) {
        i += 2;
        u64 v = 0;
        while (i < len) {
            char c = s[i];
            u32 d = 99;
            if (c >= '0' && c <= '9') d = (u32)(c - '0');
            else if (c >= 'a' && c <= 'f') d = (u32)(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') d = (u32)(c - 'A' + 10);
            if (d >= 16U) break;
            v = (v << 4) | d;
            i++;
        }
        return js_f64_from_i64(neg ? -(i64)v : (i64)v);
    }
    const u64 TEN = 0x4024000000000000ULL;
    u64 val = F64_ZERO;
    bool any = false;
    while (i < len && web_isdigit(s[i])) {
        val = js_f64_add(js_f64_mul(val, TEN), js_f64_from_i64(s[i] - '0'));
        any = true; i++;
    }
    if (i < len && s[i] == '.') {
        i++;
        u64 frac = F64_ZERO, div = F64_ONE;
        while (i < len && web_isdigit(s[i])) {
            frac = js_f64_add(js_f64_mul(frac, TEN), js_f64_from_i64(s[i] - '0'));
            div = js_f64_mul(div, TEN);
            any = true; i++;
        }
        val = js_f64_add(val, js_f64_div(frac, div));
    }
    if (!any) return F64_QNAN;
    if (i < len && (s[i] == 'e' || s[i] == 'E')) {
        i++;
        bool eneg = false;
        if (i < len && s[i] == '-') { eneg = true; i++; }
        else if (i < len && s[i] == '+') i++;
        i32 ev = 0;
        while (i < len && web_isdigit(s[i])) { if (ev < 400) ev = ev * 10 + (s[i] - '0'); i++; }
        for (i32 k = 0; k < ev; k++) val = eneg ? js_f64_div(val, TEN) : js_f64_mul(val, TEN);
    }
    return neg ? js_f64_neg(val) : val;
}

static usize fmt_i64_raw(i64 v, char *out, usize cap) {
    char tmp[24]; int n = 0;
    bool neg = v < 0;
    u64 u = neg ? ((~(u64)v) + 1ULL) : (u64)v;
    if (u == 0) tmp[n++] = '0';
    else while (u > 0 && n < 22) { tmp[n++] = (char)('0' + (u % 10ULL)); u /= 10ULL; }
    usize p = 0;
    if (neg && p + 1 < cap) out[p++] = '-';
    while (n > 0 && p + 1 < cap) out[p++] = tmp[--n];
    if (cap > 0) out[p] = 0;
    return p;
}

usize js_f64_fmt(u64 a, char *out, usize cap) {
    if (!out || cap == 0) return 0;
    if (js_f64_isnan(a)) { web_strcpy(out, "NaN", cap); return web_strlen(out); }
    if (f64_isinf(a)) { web_strcpy(out, (a & F64_SIGN) ? "-Infinity" : "Infinity", cap); return web_strlen(out); }
    if ((a & ~F64_SIGN) == 0) { web_strcpy(out, "0", cap); return 1; }
    usize p = 0;
    if (a & F64_SIGN) { out[p++] = '-'; a = js_f64_abs(a); }
    i64 ip = js_f64_to_i64(a);
    u64 fv = js_f64_from_i64(ip);
    if (fv == a) {
        p += fmt_i64_raw(ip, out + p, cap - p);
        return p;
    }
    p += fmt_i64_raw(ip, out + p, cap - p);
    if (p + 1 < cap) out[p++] = '.';
    const u64 TEN = 0x4024000000000000ULL;
    u64 frac = js_f64_sub(a, fv);
    usize fstart = p;
    for (int i = 0; i < 6 && p + 1 < cap; i++) {
        frac = js_f64_mul(frac, TEN);
        i64 d = js_f64_to_i64(frac);
        if (d < 0) d = 0;
        if (d > 9) d = 9;
        out[p++] = (char)('0' + d);
        frac = js_f64_sub(frac, js_f64_from_i64(d));
    }
    while (p > fstart && out[p - 1] == '0') p--;
    if (p == fstart && p > 0) p--;
    out[p] = 0;
    return p;
}

/* ==================== Value & Pool Helpers ==================== */

JsVal js_undef(void) { JsVal v = { JS_UNDEF, 0, 0, 0, 0 }; return v; }
JsVal js_null(void)  { JsVal v = { JS_NULL,  0, 0, 0, 0 }; return v; }
JsVal js_bool(bool b){ JsVal v = { JS_BOOL,  0, 0, 0, b ? 1ULL : 0ULL }; return v; }
JsVal js_int(i64 n)  { JsVal v = { JS_INT,   0, 0, 0, (u64)n }; return v; }
JsVal js_num_bits(u64 bits) {
    if (!js_f64_isnan(bits) && !f64_isinf(bits)) {
        i64 iv = js_f64_to_i64(bits);
        if (iv >= -9007199254740991LL && iv <= 9007199254740991LL && js_f64_from_i64(iv) == bits) {
            return js_int(iv);
        }
    }
    JsVal v = { JS_NUM, 0, 0, 0, bits };
    return v;
}
JsVal js_dom_val(i32 node_idx) { JsVal v = { JS_DOM, 0, 0, 0, (u64)(i64)node_idx }; return v; }

static u32 js_str_intern(JsVm *vm, const char *s, usize len) {
    if (vm->str_used == 0) vm->str_used = 1;
    if (!s || len == 0) return 0;
    if (len >= JS_STR_POOL || vm->str_used + len + 1U > JS_STR_POOL) return 0;
    u32 off = vm->str_used;
    web_memcpy(vm->str_pool + off, s, len);
    vm->str_pool[off + len] = 0;
    vm->str_used += (u32)(len + 1U);
    return off;
}

JsVal js_str_make(JsVm *vm, const char *s, usize len) {
    JsVal v = { JS_STR, 0, 0, 0, 0 };
    if (!s || len == 0) return v;
    u32 off = js_str_intern(vm, s, len);
    if (off == 0) return v;
    v.len = (u32)len;
    v.v = (u64)off;
    return v;
}

JsVal js_str_c(JsVm *vm, const char *s) { return js_str_make(vm, s, s ? web_strlen(s) : 0); }

const char *js_str_ptr(const JsVm *vm, JsVal v, usize *out_len) {
    if (v.type != JS_STR || v.v == 0 || v.v >= JS_STR_POOL) {
        if (out_len) *out_len = 0;
        return "";
    }
    if (out_len) *out_len = v.len;
    return vm->str_pool + (u32)v.v;
}

JsVal js_native_reg(JsVm *vm, JsNativeFn fn) {
    for (u32 i = 0; i < vm->native_cnt; i++) {
        if (vm->natives[i] == fn) {
            JsVal v = { JS_NATIVE, 0, 0, 0, (u64)i };
            return v;
        }
    }
    if (vm->native_cnt >= JS_MAX_NATIVES) return js_undef();
    u32 id = vm->native_cnt++;
    vm->natives[id] = fn;
    JsVal v = { JS_NATIVE, 0, 0, 0, (u64)id };
    return v;
}

i32 js_obj_new(JsVm *vm, u8 kind) {
    if (vm->obj_cnt >= JS_MAX_OBJS) return -1;
    i32 id = (i32)(vm->obj_cnt++);
    JsObj *o = &vm->objs[id];
    web_zero(o, sizeof(*o));
    o->kind = kind;
    o->in_use = 1;
    o->proto = -1;
    o->first_prop = -1;
    o->extra_node = WEB_NODE_NONE;
    o->color_val = WEB_RGB(15, 23, 42);
    return id;
}

i32 js_arr_new(JsVm *vm, u32 init_cap) {
    i32 id = js_obj_new(vm, JS_OBJ_ARRAY);
    if (id < 0) return -1;
    if (init_cap < 8) init_cap = 8;
    if (vm->arr_used + init_cap > JS_MAX_ARR_ELEMS) init_cap = JS_MAX_ARR_ELEMS - vm->arr_used;
    vm->objs[id].arr_start = vm->arr_used;
    vm->objs[id].arr_cap = init_cap;
    vm->objs[id].arr_len = 0;
    vm->arr_used += init_cap;
    return id;
}

void js_arr_push(JsVm *vm, i32 arr_idx, JsVal v) {
    if (arr_idx < 0 || (u32)arr_idx >= vm->obj_cnt) return;
    JsObj *o = &vm->objs[arr_idx];
    if (o->arr_len < o->arr_cap) {
        vm->arr_elems[o->arr_start + o->arr_len++] = v;
        return;
    }
    u32 new_cap = o->arr_cap ? o->arr_cap * 2U : 8U;
    if (vm->arr_used + new_cap > JS_MAX_ARR_ELEMS) return;
    u32 ns = vm->arr_used;
    for (u32 i = 0; i < o->arr_len; i++) vm->arr_elems[ns + i] = vm->arr_elems[o->arr_start + i];
    vm->arr_used += new_cap;
    o->arr_start = ns;
    o->arr_cap = new_cap;
    vm->arr_elems[ns + o->arr_len++] = v;
}

JsVal js_arr_get(const JsVm *vm, i32 arr_idx, u32 idx) {
    if (arr_idx < 0 || (u32)arr_idx >= vm->obj_cnt) return js_undef();
    const JsObj *o = &vm->objs[arr_idx];
    if (idx >= o->arr_len) return js_undef();
    return vm->arr_elems[o->arr_start + idx];
}

void js_obj_set(JsVm *vm, i32 obj_idx, const char *key, usize klen, JsVal val) {
    if (obj_idx < 0 || (u32)obj_idx >= vm->obj_cnt || !key || klen == 0) return;
    JsObj *o = &vm->objs[obj_idx];
    i32 p = o->first_prop;
    u32 guard = 0;
    while (p >= 0 && (u32)p < vm->prop_cnt && guard++ < JS_MAX_PROPS) {
        JsProp *pr = &vm->props[p];
        if (web_slice_eq(vm->str_pool + pr->key_off, pr->key_len, key, klen)) {
            pr->val = val;
            return;
        }
        p = pr->next;
    }
    if (vm->prop_cnt >= JS_MAX_PROPS) return;
    u32 koff = js_str_intern(vm, key, klen);
    if (koff == 0) return;
    i32 np = (i32)(vm->prop_cnt++);
    vm->props[np].key_off = koff;
    vm->props[np].key_len = (u16)klen;
    vm->props[np].pad = 0;
    vm->props[np].val = val;
    vm->props[np].next = o->first_prop;
    o->first_prop = np;
}

void js_obj_set_c(JsVm *vm, i32 obj_idx, const char *key, JsVal val) {
    js_obj_set(vm, obj_idx, key, web_strlen(key), val);
}

JsVal js_obj_get(const JsVm *vm, i32 obj_idx, const char *key, usize klen) {
    u32 depth = 0;
    while (obj_idx >= 0 && (u32)obj_idx < vm->obj_cnt && depth++ < 16U) {
        const JsObj *o = &vm->objs[obj_idx];
        i32 p = o->first_prop;
        u32 guard = 0;
        while (p >= 0 && (u32)p < vm->prop_cnt && guard++ < JS_MAX_PROPS) {
            const JsProp *pr = &vm->props[p];
            if (web_slice_eq(vm->str_pool + pr->key_off, pr->key_len, key, klen)) return pr->val;
            p = pr->next;
        }
        obj_idx = o->proto;
    }
    return js_undef();
}

JsVal js_obj_get_c(const JsVm *vm, i32 obj_idx, const char *key) {
    return js_obj_get(vm, obj_idx, key, web_strlen(key));
}

JsVal js_error(JsVm *vm, const char *kind, const char *msg) {
    i32 id = js_obj_new(vm, JS_OBJ_PLAIN);
    if (id < 0) return js_undef();
    js_obj_set_c(vm, id, "name", js_str_c(vm, kind ? kind : "Error"));
    js_obj_set_c(vm, id, "message", js_str_c(vm, msg ? msg : "error"));
    JsVal v = { JS_ERROR, 0, 0, 0, (u64)(u32)id };
    return v;
}

JsVal js_throw_err(JsVm *vm, const char *kind, const char *msg) {
    JsVal e = js_error(vm, kind, msg);
    vm->throwing = true;
    vm->thrown = e;
    vm->err_msg[0] = 0;
    web_strcpy(vm->err_msg, kind ? kind : "Error", sizeof(vm->err_msg));
    usize p = web_strlen(vm->err_msg);
    if (p + 2 < sizeof(vm->err_msg)) { vm->err_msg[p++] = ':'; vm->err_msg[p++] = ' '; vm->err_msg[p] = 0; }
    if (msg) {
        for (usize i = 0; msg[i] && p + 1 < sizeof(vm->err_msg); i++) vm->err_msg[p++] = msg[i];
        vm->err_msg[p] = 0;
    }
    return js_undef();
}

/* ==================== Type Conversions ==================== */

bool js_is_truthy(const JsVm *vm, JsVal v) {
    switch (v.type) {
    case JS_UNDEF:
    case JS_NULL: return false;
    case JS_BOOL: return v.v != 0;
    case JS_INT:  return v.v != 0;
    case JS_NUM:  return !js_f64_isnan(v.v) && (v.v & ~F64_SIGN) != 0;
    case JS_STR:  return v.len > 0;
    default: (void)vm; return true;
    }
}

u64 js_to_f64_bits(const JsVm *vm, JsVal v) {
    switch (v.type) {
    case JS_INT:  return js_f64_from_i64((i64)v.v);
    case JS_NUM:  return v.v;
    case JS_BOOL: return v.v ? F64_ONE : F64_ZERO;
    case JS_NULL: return F64_ZERO;
    case JS_STR:  { usize l = 0; const char *s = js_str_ptr(vm, v, &l); return js_f64_parse(s, l); }
    default:      return F64_QNAN;
    }
}

i64 js_to_i64(const JsVm *vm, JsVal v) {
    switch (v.type) {
    case JS_INT:  return (i64)v.v;
    case JS_NUM:  return js_f64_to_i64(v.v);
    case JS_BOOL: return v.v ? 1 : 0;
    case JS_STR:  { usize l = 0; const char *s = js_str_ptr(vm, v, &l); return js_f64_to_i64(js_f64_parse(s, l)); }
    default:      return 0;
    }
}

usize js_val_to_cstr(const JsVm *vm, JsVal v, char *out, usize cap) {
    if (!out || cap == 0) return 0;
    out[0] = 0;
    switch (v.type) {
    case JS_UNDEF: web_strcpy(out, "undefined", cap); return web_strlen(out);
    case JS_NULL:  web_strcpy(out, "null", cap); return web_strlen(out);
    case JS_BOOL:  web_strcpy(out, v.v ? "true" : "false", cap); return web_strlen(out);
    case JS_INT:   return fmt_i64_raw((i64)v.v, out, cap);
    case JS_NUM:   return js_f64_fmt(v.v, out, cap);
    case JS_STR: {
        usize l = 0;
        const char *s = js_str_ptr(vm, v, &l);
        usize cl = l < cap - 1 ? l : cap - 1;
        web_memcpy(out, s, cl); out[cl] = 0;
        return cl;
    }
    case JS_ARR: {
        const JsObj *o = &vm->objs[(u32)v.v];
        usize p = 0;
        for (u32 i = 0; i < o->arr_len && p + 2 < cap; i++) {
            if (i > 0) out[p++] = ',';
            char item[64];
            usize il = js_val_to_cstr(vm, vm->arr_elems[o->arr_start + i], item, sizeof(item));
            for (usize k = 0; k < il && p + 1 < cap; k++) out[p++] = item[k];
        }
        out[p] = 0;
        return p;
    }
    case JS_ERROR: {
        JsVal nm = js_obj_get_c(vm, (i32)v.v, "name");
        JsVal ms = js_obj_get_c(vm, (i32)v.v, "message");
        char nb[32], mb[128];
        js_val_to_cstr(vm, nm, nb, sizeof(nb));
        js_val_to_cstr(vm, ms, mb, sizeof(mb));
        web_strcpy(out, nb, cap);
        usize p = web_strlen(out);
        if (p + 2 < cap) { out[p++] = ':'; out[p++] = ' '; out[p] = 0; }
        for (usize i = 0; mb[i] && p + 1 < cap; i++) out[p++] = mb[i];
        out[p] = 0;
        return p;
    }
    case JS_DOM: {
        i32 ni = (i32)(i64)v.v;
        if (ni == -1) web_strcpy(out, "[object Document]", cap);
        else if (ni == -2) web_strcpy(out, "[object Window]", cap);
        else web_strcpy(out, "[object Element]", cap);
        return web_strlen(out);
    }
    case JS_FUNC:
    case JS_NATIVE:
        web_strcpy(out, "[Function]", cap);
        return web_strlen(out);
    default:
        web_strcpy(out, "[object Object]", cap);
        return web_strlen(out);
    }
}

static bool js_strict_eq(const JsVm *vm, JsVal a, JsVal b) {
    if (a.type == JS_INT && b.type == JS_NUM) return js_f64_cmp(js_f64_from_i64((i64)a.v), b.v) == 0;
    if (a.type == JS_NUM && b.type == JS_INT) return js_f64_cmp(a.v, js_f64_from_i64((i64)b.v)) == 0;
    if (a.type != b.type) return false;
    switch (a.type) {
    case JS_UNDEF:
    case JS_NULL: return true;
    case JS_BOOL:
    case JS_INT:
    case JS_OBJ:
    case JS_ARR:
    case JS_FUNC:
    case JS_NATIVE:
    case JS_DOM:
    case JS_ERROR: return a.v == b.v;
    case JS_NUM:  return js_f64_cmp(a.v, b.v) == 0;
    case JS_STR: {
        usize al = 0, bl = 0;
        const char *as = js_str_ptr(vm, a, &al);
        const char *bs = js_str_ptr(vm, b, &bl);
        return web_slice_eq(as, al, bs, bl);
    }
    default: return false;
    }
}

static bool js_loose_eq(const JsVm *vm, JsVal a, JsVal b) {
    if ((a.type == JS_NULL || a.type == JS_UNDEF) && (b.type == JS_NULL || b.type == JS_UNDEF)) return true;
    if (a.type == b.type) return js_strict_eq(vm, a, b);
    if ((a.type == JS_INT || a.type == JS_NUM || a.type == JS_BOOL) &&
        (b.type == JS_INT || b.type == JS_NUM || b.type == JS_BOOL || b.type == JS_STR)) {
        return js_f64_cmp(js_to_f64_bits(vm, a), js_to_f64_bits(vm, b)) == 0;
    }
    if (a.type == JS_STR && (b.type == JS_INT || b.type == JS_NUM || b.type == JS_BOOL)) {
        return js_f64_cmp(js_to_f64_bits(vm, a), js_to_f64_bits(vm, b)) == 0;
    }
    return false;
}

bool js_parse_css_color_hex(const char *s, usize len, u32 *out_argb) {
    if (!s || len == 0 || !out_argb) return false;
    if (web_slice_eq_ci(s, len, "red"))    { *out_argb = WEB_RGB(239, 68, 68); return true; }
    if (web_slice_eq_ci(s, len, "green"))  { *out_argb = WEB_RGB(34, 197, 94); return true; }
    if (web_slice_eq_ci(s, len, "blue"))   { *out_argb = WEB_RGB(59, 130, 246); return true; }
    if (web_slice_eq_ci(s, len, "white"))  { *out_argb = WEB_RGB(255, 255, 255); return true; }
    if (web_slice_eq_ci(s, len, "black"))  { *out_argb = WEB_RGB(0, 0, 0); return true; }
    if (web_slice_eq_ci(s, len, "orange")) { *out_argb = WEB_RGB(249, 115, 22); return true; }
    if (web_slice_eq_ci(s, len, "purple")) { *out_argb = WEB_RGB(168, 85, 247); return true; }
    if (web_slice_eq_ci(s, len, "yellow")) { *out_argb = WEB_RGB(234, 179, 8); return true; }
    if (s[0] != '#') return false;
    if (len == 4) {
        u32 r = 0, g = 0, b = 0;
        const char *h = s + 1;
        u32 d[3];
        for (int i = 0; i < 3; i++) {
            char c = web_lower(h[i]);
            if (c >= '0' && c <= '9') d[i] = (u32)(c - '0');
            else if (c >= 'a' && c <= 'f') d[i] = (u32)(c - 'a' + 10);
            else return false;
        }
        r = d[0] * 17U; g = d[1] * 17U; b = d[2] * 17U;
        *out_argb = WEB_RGB(r, g, b);
        return true;
    }
    if (len == 7 || len == 9) {
        u32 v = 0;
        for (usize i = 1; i < len; i++) {
            char c = web_lower(s[i]);
            u32 d;
            if (c >= '0' && c <= '9') d = (u32)(c - '0');
            else if (c >= 'a' && c <= 'f') d = (u32)(c - 'a' + 10);
            else return false;
            v = (v << 4) | d;
        }
        if (len == 7) *out_argb = 0xFF000000U | v;
        else *out_argb = ((v & 0xFFU) << 24) | (v >> 8);
        return true;
    }
    return false;
}

/* ==================== Environments ==================== */

static i32 js_env_new(JsVm *vm, i32 parent) {
    if (vm->env_cnt >= JS_MAX_ENVS) return parent;
    i32 id = (i32)(vm->env_cnt++);
    vm->envs[id].parent = parent;
    vm->envs[id].first_bind = -1;
    vm->envs[id].in_use = 1;
    return id;
}

void js_env_def(JsVm *vm, i32 env, const char *name, usize nlen, JsVal val, bool is_const) {
    if (env < 0 || (u32)env >= vm->env_cnt || !name || nlen == 0) return;
    i32 b = vm->envs[env].first_bind;
    u32 guard = 0;
    while (b >= 0 && (u32)b < vm->bind_cnt && guard++ < JS_MAX_BINDINGS) {
        if (web_slice_eq(vm->str_pool + vm->binds[b].name_off, vm->binds[b].name_len, name, nlen)) {
            vm->binds[b].val = val;
            vm->binds[b].is_const = is_const ? 1 : 0;
            return;
        }
        b = vm->binds[b].next;
    }
    if (vm->bind_cnt >= JS_MAX_BINDINGS) return;
    u32 noff = js_str_intern(vm, name, nlen);
    if (noff == 0) return;
    i32 nb = (i32)(vm->bind_cnt++);
    vm->binds[nb].name_off = noff;
    vm->binds[nb].name_len = (u16)nlen;
    vm->binds[nb].is_const = is_const ? 1 : 0;
    vm->binds[nb].val = val;
    vm->binds[nb].next = vm->envs[env].first_bind;
    vm->envs[env].first_bind = nb;
}

void js_env_def_c(JsVm *vm, i32 env, const char *name, JsVal val) {
    js_env_def(vm, env, name, web_strlen(name), val, false);
}

static bool js_env_get(JsVm *vm, i32 env, const char *name, usize nlen, JsVal *out) {
    u32 ed = 0;
    while (env >= 0 && (u32)env < vm->env_cnt && ed++ < JS_MAX_DEPTH) {
        i32 b = vm->envs[env].first_bind;
        u32 guard = 0;
        while (b >= 0 && (u32)b < vm->bind_cnt && guard++ < JS_MAX_BINDINGS) {
            if (web_slice_eq(vm->str_pool + vm->binds[b].name_off, vm->binds[b].name_len, name, nlen)) {
                *out = vm->binds[b].val;
                return true;
            }
            b = vm->binds[b].next;
        }
        env = vm->envs[env].parent;
    }
    return false;
}

static bool js_env_set(JsVm *vm, i32 env, const char *name, usize nlen, JsVal val) {
    u32 ed = 0;
    while (env >= 0 && (u32)env < vm->env_cnt && ed++ < JS_MAX_DEPTH) {
        i32 b = vm->envs[env].first_bind;
        u32 guard = 0;
        while (b >= 0 && (u32)b < vm->bind_cnt && guard++ < JS_MAX_BINDINGS) {
            if (web_slice_eq(vm->str_pool + vm->binds[b].name_off, vm->binds[b].name_len, name, nlen)) {
                if (vm->binds[b].is_const) {
                    js_throw_err(vm, "TypeError", "Assignment to constant variable");
                    return true;
                }
                vm->binds[b].val = val;
                return true;
            }
            b = vm->binds[b].next;
        }
        env = vm->envs[env].parent;
    }
    return false;
}

/* ==================== Lexer ==================== */

enum {
    JT_EOF = 0, JT_NUM, JT_STR, JT_IDENT, JT_TEMPLATE, JT_REGEX,
    JT_LPAREN, JT_RPAREN, JT_LBRACE, JT_RBRACE, JT_LBRACK, JT_RBRACK,
    JT_DOT, JT_ELLIPSIS, JT_QDOT, JT_COMMA, JT_SEMI, JT_COLON, JT_QMARK, JT_QQ,
    JT_ARROW,
    JT_PLUS, JT_MINUS, JT_STAR, JT_STARSTAR, JT_SLASH, JT_MOD,
    JT_PLUSPLUS, JT_MINUSMINUS,
    JT_EQ, JT_EQEQ, JT_EQEQEQ, JT_NEQ, JT_NEQEQ,
    JT_LT, JT_LE, JT_GT, JT_GE, JT_SHL, JT_SHR,
    JT_AND, JT_OR, JT_XOR, JT_NOT, JT_TILDE,
    JT_ANDAND, JT_OROR,
    JT_PLUSEQ, JT_MINUSEQ, JT_STAREQ, JT_SLASHEQ, JT_MODEQ, JT_ANDEQ, JT_OREQ, JT_QQEQ,
    /* Keywords */
    JT_VAR, JT_LET, JT_CONST, JT_FUNCTION, JT_CLASS, JT_EXTENDS, JT_RETURN,
    JT_IF, JT_ELSE, JT_WHILE, JT_DO, JT_FOR, JT_IN, JT_OF, JT_SWITCH, JT_CASE, JT_DEFAULT,
    JT_BREAK, JT_CONTINUE, JT_TRY, JT_CATCH, JT_FINALLY, JT_THROW,
    JT_NEW, JT_THIS, JT_TYPEOF, JT_INSTANCEOF, JT_DELETE, JT_VOID,
    JT_TRUE, JT_FALSE, JT_NULL, JT_UNDEFINED
};

static bool js_is_id_start(char c) { return web_isalpha(c) || c == '_' || c == '$'; }
static bool js_is_id_char(char c)  { return web_isalnum(c) || c == '_' || c == '$'; }

static u8 js_kw_lookup(const char *s, usize l) {
    switch (l) {
    case 2:
        if (web_slice_eq(s, l, "if", 2)) return JT_IF;
        if (web_slice_eq(s, l, "do", 2)) return JT_DO;
        if (web_slice_eq(s, l, "in", 2)) return JT_IN;
        if (web_slice_eq(s, l, "of", 2)) return JT_OF;
        break;
    case 3:
        if (web_slice_eq(s, l, "var", 3)) return JT_VAR;
        if (web_slice_eq(s, l, "let", 3)) return JT_LET;
        if (web_slice_eq(s, l, "for", 3)) return JT_FOR;
        if (web_slice_eq(s, l, "try", 3)) return JT_TRY;
        if (web_slice_eq(s, l, "new", 3)) return JT_NEW;
        break;
    case 4:
        if (web_slice_eq(s, l, "else", 4)) return JT_ELSE;
        if (web_slice_eq(s, l, "case", 4)) return JT_CASE;
        if (web_slice_eq(s, l, "this", 4)) return JT_THIS;
        if (web_slice_eq(s, l, "void", 4)) return JT_VOID;
        if (web_slice_eq(s, l, "true", 4)) return JT_TRUE;
        if (web_slice_eq(s, l, "null", 4)) return JT_NULL;
        break;
    case 5:
        if (web_slice_eq(s, l, "const", 5)) return JT_CONST;
        if (web_slice_eq(s, l, "class", 5)) return JT_CLASS;
        if (web_slice_eq(s, l, "while", 5)) return JT_WHILE;
        if (web_slice_eq(s, l, "break", 5)) return JT_BREAK;
        if (web_slice_eq(s, l, "catch", 5)) return JT_CATCH;
        if (web_slice_eq(s, l, "throw", 5)) return JT_THROW;
        if (web_slice_eq(s, l, "false", 5)) return JT_FALSE;
        break;
    case 6:
        if (web_slice_eq(s, l, "return", 6)) return JT_RETURN;
        if (web_slice_eq(s, l, "switch", 6)) return JT_SWITCH;
        if (web_slice_eq(s, l, "typeof", 6)) return JT_TYPEOF;
        if (web_slice_eq(s, l, "delete", 6)) return JT_DELETE;
        break;
    case 7:
        if (web_slice_eq(s, l, "extends", 7)) return JT_EXTENDS;
        if (web_slice_eq(s, l, "default", 7)) return JT_DEFAULT;
        if (web_slice_eq(s, l, "finally", 7)) return JT_FINALLY;
        break;
    case 8:
        if (web_slice_eq(s, l, "function", 8)) return JT_FUNCTION;
        if (web_slice_eq(s, l, "continue", 8)) return JT_CONTINUE;
        break;
    case 9:
        if (web_slice_eq(s, l, "undefined", 9)) return JT_UNDEFINED;
        break;
    case 10:
        if (web_slice_eq(s, l, "instanceof", 10)) return JT_INSTANCEOF;
        break;
    default: break;
    }
    return JT_IDENT;
}

static bool js_prev_allows_regex(u8 prev) {
    return prev == JT_EOF || prev == JT_LPAREN || prev == JT_LBRACK || prev == JT_LBRACE ||
           prev == JT_COMMA || prev == JT_SEMI || prev == JT_COLON || prev == JT_QMARK ||
           prev == JT_EQ || prev == JT_EQEQ || prev == JT_EQEQEQ || prev == JT_NEQ ||
           prev == JT_NEQEQ || prev == JT_ANDAND || prev == JT_OROR || prev == JT_NOT ||
           prev == JT_RETURN || prev == JT_THROW || prev == JT_CASE;
}

static void js_lex_next(JsVm *vm) {
    u8 prev = vm->tok;
    const char *s = vm->src;
    usize len = vm->src_len;
    usize i = vm->pos;
    bool saw_nl = false;

    while (i < len) {
        char c = s[i];
        if (c == '\n' || c == '\r') { saw_nl = true; i++; continue; }
        if (c == ' ' || c == '\t' || c == '\f') { i++; continue; }
        if (c == '/' && i + 1 < len && s[i + 1] == '/') {
            while (i < len && s[i] != '\n') i++;
            continue;
        }
        if (c == '/' && i + 1 < len && s[i + 1] == '*') {
            i += 2;
            while (i + 1 < len && !(s[i] == '*' && s[i + 1] == '/')) {
                if (s[i] == '\n') saw_nl = true;
                i++;
            }
            if (i + 1 < len) i += 2; else i = len;
            continue;
        }
        break;
    }
    vm->tok_flag = saw_nl ? 1 : 0;
    vm->pos = i;
    if (i >= len) { vm->tok = JT_EOF; vm->tok_off = 0; vm->tok_len = 0; return; }

    char c = s[i];
    /* String literal */
    if (c == '"' || c == '\'') {
        char q = c; i++;
        usize tp = 0;
        while (i < len && s[i] != q) {
            if (s[i] == '\\' && i + 1 < len) {
                i++;
                char e = s[i++];
                char out = e;
                if (e == 'n') out = '\n';
                else if (e == 'r') out = '\r';
                else if (e == 't') out = '\t';
                else if (e == '0') out = '\0';
                if (tp + 1 < sizeof(vm->scratch_a)) vm->scratch_a[tp++] = out;
            } else {
                if (tp + 1 < sizeof(vm->scratch_a)) vm->scratch_a[tp++] = s[i];
                i++;
            }
        }
        if (i < len && s[i] == q) i++;
        vm->tok_off = js_str_intern(vm, vm->scratch_a, tp);
        vm->tok_len = (u32)tp;
        vm->pos = i;
        vm->tok = JT_STR;
        return;
    }

    /* Template literal raw body (parsed in parser) */
    if (c == '`') {
        i++;
        usize st = i;
        i32 br = 0;
        while (i < len) {
            if (s[i] == '\\' && i + 1 < len) { i += 2; continue; }
            if (s[i] == '$' && i + 1 < len && s[i + 1] == '{') { br++; i += 2; continue; }
            if (s[i] == '}' && br > 0) { br--; i++; continue; }
            if (s[i] == '`' && br == 0) break;
            i++;
        }
        vm->tok_off = js_str_intern(vm, s + st, i - st);
        vm->tok_len = (u32)(i - st);
        if (i < len && s[i] == '`') i++;
        vm->pos = i;
        vm->tok = JT_TEMPLATE;
        return;
    }

    /* Regex literal */
    if (c == '/' && js_prev_allows_regex(prev) && i + 1 < len && s[i + 1] != '/' && s[i + 1] != '*') {
        i++;
        usize st = i;
        bool in_cls = false;
        while (i < len && s[i] != '\n') {
            if (s[i] == '\\' && i + 1 < len) { i += 2; continue; }
            if (s[i] == '[') in_cls = true;
            else if (s[i] == ']') in_cls = false;
            else if (s[i] == '/' && !in_cls) break;
            i++;
        }
        usize plen = i - st;
        if (i < len && s[i] == '/') i++;
        u32 fl = 0;
        while (i < len && web_isalpha(s[i])) {
            if (s[i] == 'i') fl |= 1;
            else if (s[i] == 'g') fl |= 2;
            i++;
        }
        vm->tok_off = js_str_intern(vm, s + st, plen);
        vm->tok_len = (u32)plen;
        vm->tok_num = fl;
        vm->pos = i;
        vm->tok = JT_REGEX;
        return;
    }

    /* Number literal */
    if (web_isdigit(c) || (c == '.' && i + 1 < len && web_isdigit(s[i + 1]))) {
        usize st = i;
        bool is_fp = false;
        if (c == '0' && i + 1 < len && (s[i + 1] == 'x' || s[i + 1] == 'X')) {
            i += 2;
            while (i < len && (web_isalnum(s[i]))) i++;
        } else {
            while (i < len && (web_isdigit(s[i]) || s[i] == '_')) i++;
            if (i < len && s[i] == '.') {
                is_fp = true; i++;
                while (i < len && web_isdigit(s[i])) i++;
            }
            if (i < len && (s[i] == 'e' || s[i] == 'E')) {
                is_fp = true; i++;
                if (i < len && (s[i] == '+' || s[i] == '-')) i++;
                while (i < len && web_isdigit(s[i])) i++;
            }
        }
        u64 bits = js_f64_parse(s + st, i - st);
        if (!is_fp) {
            i64 iv = js_f64_to_i64(bits);
            if (js_f64_from_i64(iv) == bits) {
                vm->tok_num = (u64)iv;
                vm->tok_is_f64 = false;
            } else {
                vm->tok_num = bits;
                vm->tok_is_f64 = true;
            }
        } else {
            vm->tok_num = bits;
            vm->tok_is_f64 = true;
        }
        vm->pos = i;
        vm->tok = JT_NUM;
        return;
    }

    /* Identifier / keyword */
    if (js_is_id_start(c)) {
        usize st = i;
        while (i < len && js_is_id_char(s[i])) i++;
        usize il = i - st;
        u8 kw = js_kw_lookup(s + st, il);
        vm->tok = kw;
        if (kw == JT_IDENT) {
            vm->tok_off = js_str_intern(vm, s + st, il);
            vm->tok_len = (u32)il;
        } else {
            vm->tok_off = (u32)st;
            vm->tok_len = (u32)il;
        }
        vm->pos = i;
        return;
    }

    /* Punctuation & operators */
    char n1 = (i + 1 < len) ? s[i + 1] : 0;
    char n2 = (i + 2 < len) ? s[i + 2] : 0;
    vm->pos = i + 1;
    switch (c) {
    case '(': vm->tok = JT_LPAREN; return;
    case ')': vm->tok = JT_RPAREN; return;
    case '{': vm->tok = JT_LBRACE; return;
    case '}': vm->tok = JT_RBRACE; return;
    case '[': vm->tok = JT_LBRACK; return;
    case ']': vm->tok = JT_RBRACK; return;
    case ',': vm->tok = JT_COMMA; return;
    case ';': vm->tok = JT_SEMI; return;
    case ':': vm->tok = JT_COLON; return;
    case '~': vm->tok = JT_TILDE; return;
    case '^': vm->tok = JT_XOR; return;
    case '.':
        if (n1 == '.' && n2 == '.') { vm->pos = i + 3; vm->tok = JT_ELLIPSIS; return; }
        vm->tok = JT_DOT; return;
    case '?':
        if (n1 == '.') { vm->pos = i + 2; vm->tok = JT_QDOT; return; }
        if (n1 == '?' && n2 == '=') { vm->pos = i + 3; vm->tok = JT_QQEQ; return; }
        if (n1 == '?') { vm->pos = i + 2; vm->tok = JT_QQ; return; }
        vm->tok = JT_QMARK; return;
    case '+':
        if (n1 == '+') { vm->pos = i + 2; vm->tok = JT_PLUSPLUS; return; }
        if (n1 == '=') { vm->pos = i + 2; vm->tok = JT_PLUSEQ; return; }
        vm->tok = JT_PLUS; return;
    case '-':
        if (n1 == '-') { vm->pos = i + 2; vm->tok = JT_MINUSMINUS; return; }
        if (n1 == '=') { vm->pos = i + 2; vm->tok = JT_MINUSEQ; return; }
        vm->tok = JT_MINUS; return;
    case '*':
        if (n1 == '*') { vm->pos = i + 2; vm->tok = JT_STARSTAR; return; }
        if (n1 == '=') { vm->pos = i + 2; vm->tok = JT_STAREQ; return; }
        vm->tok = JT_STAR; return;
    case '/':
        if (n1 == '=') { vm->pos = i + 2; vm->tok = JT_SLASHEQ; return; }
        vm->tok = JT_SLASH; return;
    case '%':
        if (n1 == '=') { vm->pos = i + 2; vm->tok = JT_MODEQ; return; }
        vm->tok = JT_MOD; return;
    case '=':
        if (n1 == '=' && n2 == '=') { vm->pos = i + 3; vm->tok = JT_EQEQEQ; return; }
        if (n1 == '=') { vm->pos = i + 2; vm->tok = JT_EQEQ; return; }
        if (n1 == '>') { vm->pos = i + 2; vm->tok = JT_ARROW; return; }
        vm->tok = JT_EQ; return;
    case '!':
        if (n1 == '=' && n2 == '=') { vm->pos = i + 3; vm->tok = JT_NEQEQ; return; }
        if (n1 == '=') { vm->pos = i + 2; vm->tok = JT_NEQ; return; }
        vm->tok = JT_NOT; return;
    case '<':
        if (n1 == '<') { vm->pos = i + 2; vm->tok = JT_SHL; return; }
        if (n1 == '=') { vm->pos = i + 2; vm->tok = JT_LE; return; }
        vm->tok = JT_LT; return;
    case '>':
        if (n1 == '>') { vm->pos = i + 2; vm->tok = JT_SHR; return; }
        if (n1 == '=') { vm->pos = i + 2; vm->tok = JT_GE; return; }
        vm->tok = JT_GT; return;
    case '&':
        if (n1 == '&' && n2 == '=') { vm->pos = i + 3; vm->tok = JT_ANDEQ; return; }
        if (n1 == '&') { vm->pos = i + 2; vm->tok = JT_ANDAND; return; }
        vm->tok = JT_AND; return;
    case '|':
        if (n1 == '|' && n2 == '=') { vm->pos = i + 3; vm->tok = JT_OREQ; return; }
        if (n1 == '|') { vm->pos = i + 2; vm->tok = JT_OROR; return; }
        vm->tok = JT_OR; return;
    default:
        vm->tok = JT_SEMI;
        return;
    }
}

/* ==================== AST Builder ==================== */

static i16 ast_new(JsVm *vm, u8 kind) {
    if (vm->ast_cnt >= JS_MAX_AST) {
        js_throw_err(vm, "SyntaxError", "AST limit exceeded");
        return -1;
    }
    i16 id = (i16)(vm->ast_cnt++);
    JsAst *n = &vm->ast[id];
    web_zero(n, sizeof(*n));
    n->kind = kind;
    n->a = -1; n->b = -1; n->c = -1; n->d = -1; n->next = -1;
    return id;
}

static bool js_match(JsVm *vm, u8 t) {
    if (vm->tok == t) { js_lex_next(vm); return true; }
    return false;
}

static void js_expect(JsVm *vm, u8 t, const char *msg) {
    if (vm->tok == t) { js_lex_next(vm); return; }
    if (!vm->throwing) js_throw_err(vm, "SyntaxError", msg);
}

static void js_eat_semi(JsVm *vm) {
    if (vm->tok == JT_SEMI) js_lex_next(vm);
}

static i16 parse_expr(JsVm *vm);
static i16 parse_assign(JsVm *vm);
static i16 parse_stmt(JsVm *vm);
static i16 parse_block(JsVm *vm);

static i16 parse_params_list(JsVm *vm) {
    i16 head = -1, tail = -1;
    while (!vm->throwing && vm->tok != JT_RPAREN && vm->tok != JT_EOF) {
        bool rest = js_match(vm, JT_ELLIPSIS);
        if (vm->tok != JT_IDENT) break;
        i16 p = ast_new(vm, JSA_IDENT);
        if (p < 0) break;
        vm->ast[p].aux = rest ? 1 : 0;
        vm->ast[p].str_off = vm->tok_off;
        vm->ast[p].str_len = vm->tok_len;
        js_lex_next(vm);
        if (js_match(vm, JT_EQ)) {
            vm->ast[p].a = parse_assign(vm); /* default param */
        }
        if (head < 0) head = p; else vm->ast[tail].next = p;
        tail = p;
        if (!js_match(vm, JT_COMMA)) break;
    }
    return head;
}

static i16 parse_func_node(JsVm *vm, bool is_decl) {
    i16 n = ast_new(vm, is_decl ? JSA_FUNC_DECL : JSA_FUNC_EXPR);
    if (n < 0) return -1;
    if (vm->tok == JT_IDENT) {
        vm->ast[n].str_off = vm->tok_off;
        vm->ast[n].str_len = vm->tok_len;
        js_lex_next(vm);
    }
    js_expect(vm, JT_LPAREN, "expected '('");
    vm->ast[n].a = parse_params_list(vm);
    js_expect(vm, JT_RPAREN, "expected ')'");
    vm->ast[n].b = parse_block(vm);
    return n;
}

static i16 parse_primary(JsVm *vm) {
    if (vm->throwing) return -1;
    if (++vm->ast_depth > JS_MAX_DEPTH) {
        vm->ast_depth--;
        js_throw_err(vm, "SyntaxError", "expression nesting too deep");
        return -1;
    }
    i16 res = -1;
    u8 t = vm->tok;
    if (t == JT_NUM) {
        res = ast_new(vm, vm->tok_is_f64 ? JSA_LIT_NUM : JSA_LIT_INT);
        if (res >= 0) vm->ast[res].num_val = vm->tok_num;
        js_lex_next(vm);
    } else if (t == JT_STR || t == JT_TEMPLATE) {
        res = ast_new(vm, t == JT_STR ? JSA_LIT_STR : JSA_TEMPLATE);
        if (res >= 0) { vm->ast[res].str_off = vm->tok_off; vm->ast[res].str_len = vm->tok_len; }
        js_lex_next(vm);
    } else if (t == JT_REGEX) {
        res = ast_new(vm, JSA_LIT_REGEX);
        if (res >= 0) { vm->ast[res].str_off = vm->tok_off; vm->ast[res].str_len = vm->tok_len; vm->ast[res].num_val = vm->tok_num; }
        js_lex_next(vm);
    } else if (t == JT_TRUE || t == JT_FALSE) {
        res = ast_new(vm, JSA_LIT_BOOL);
        if (res >= 0) vm->ast[res].aux = (t == JT_TRUE) ? 1 : 0;
        js_lex_next(vm);
    } else if (t == JT_NULL) {
        res = ast_new(vm, JSA_LIT_NULL); js_lex_next(vm);
    } else if (t == JT_UNDEFINED) {
        res = ast_new(vm, JSA_LIT_UNDEF); js_lex_next(vm);
    } else if (t == JT_THIS) {
        res = ast_new(vm, JSA_THIS); js_lex_next(vm);
    } else if (t == JT_FUNCTION) {
        js_lex_next(vm);
        res = parse_func_node(vm, false);
    } else if (t == JT_IDENT) {
        u32 ioff = vm->tok_off, ilen = vm->tok_len;
        js_lex_next(vm);
        if (vm->tok == JT_ARROW && !vm->tok_flag) {
            js_lex_next(vm);
            res = ast_new(vm, JSA_ARROW);
            i16 p = ast_new(vm, JSA_IDENT);
            if (p >= 0) { vm->ast[p].str_off = ioff; vm->ast[p].str_len = ilen; }
            if (res >= 0) {
                vm->ast[res].a = p;
                vm->ast[res].b = (vm->tok == JT_LBRACE) ? parse_block(vm) : parse_assign(vm);
                vm->ast[res].aux = (vm->ast[res].b >= 0 && vm->ast[vm->ast[res].b].kind == JSA_BLOCK) ? 1 : 0;
            }
        } else {
            res = ast_new(vm, JSA_IDENT);
            if (res >= 0) { vm->ast[res].str_off = ioff; vm->ast[res].str_len = ilen; }
        }
    } else if (t == JT_LPAREN) {
        usize save_pos = vm->pos;
        u8 save_tok = vm->tok;
        /* Speculatively detect arrow function: () => ..., (a, b) => ... */
        usize scan = vm->pos;
        i32 depth = 1;
        while (scan < vm->src_len && depth > 0) {
            char ch = vm->src[scan++];
            if (ch == '(') depth++;
            else if (ch == ')') depth--;
        }
        while (scan < vm->src_len && (vm->src[scan] == ' ' || vm->src[scan] == '\t')) scan++;
        bool is_arrow = (depth == 0 && scan + 1 < vm->src_len && vm->src[scan] == '=' && vm->src[scan + 1] == '>');
        (void)save_pos; (void)save_tok;
        js_lex_next(vm);
        if (is_arrow) {
            i16 params = parse_params_list(vm);
            js_expect(vm, JT_RPAREN, "expected ')'");
            js_expect(vm, JT_ARROW, "expected '=>'");
            res = ast_new(vm, JSA_ARROW);
            if (res >= 0) {
                vm->ast[res].a = params;
                vm->ast[res].b = (vm->tok == JT_LBRACE) ? parse_block(vm) : parse_assign(vm);
                vm->ast[res].aux = (vm->ast[res].b >= 0 && vm->ast[vm->ast[res].b].kind == JSA_BLOCK) ? 1 : 0;
            }
        } else {
            res = parse_expr(vm);
            js_expect(vm, JT_RPAREN, "expected ')'");
        }
    } else if (t == JT_LBRACK) {
        js_lex_next(vm);
        res = ast_new(vm, JSA_ARRAY);
        i16 head = -1, tail = -1;
        while (!vm->throwing && vm->tok != JT_RBRACK && vm->tok != JT_EOF) {
            i16 el = -1;
            if (js_match(vm, JT_ELLIPSIS)) {
                el = ast_new(vm, JSA_SPREAD);
                if (el >= 0) vm->ast[el].a = parse_assign(vm);
            } else {
                el = parse_assign(vm);
            }
            if (el >= 0) { if (head < 0) head = el; else vm->ast[tail].next = el; tail = el; }
            if (!js_match(vm, JT_COMMA)) break;
        }
        if (res >= 0) vm->ast[res].a = head;
        js_expect(vm, JT_RBRACK, "expected ']'");
    } else if (t == JT_LBRACE) {
        js_lex_next(vm);
        res = ast_new(vm, JSA_OBJECT);
        i16 head = -1, tail = -1;
        while (!vm->throwing && vm->tok != JT_RBRACE && vm->tok != JT_EOF) {
            if (js_match(vm, JT_ELLIPSIS)) {
                i16 sp = ast_new(vm, JSA_SPREAD);
                if (sp >= 0) vm->ast[sp].a = parse_assign(vm);
                if (sp >= 0) { if (head < 0) head = sp; else vm->ast[tail].next = sp; tail = sp; }
                if (!js_match(vm, JT_COMMA)) break;
                continue;
            }
            u32 koff = 0, klen = 0;
            if (vm->tok == JT_IDENT || vm->tok == JT_STR || vm->tok == JT_NUM) {
                if (vm->tok == JT_NUM) {
                    char nb[32]; usize nl = fmt_i64_raw((i64)vm->tok_num, nb, sizeof(nb));
                    koff = js_str_intern(vm, nb, nl); klen = (u32)nl;
                } else {
                    koff = vm->tok_off; klen = vm->tok_len;
                }
                js_lex_next(vm);
            } else {
                break;
            }
            i16 pr = ast_new(vm, JSA_PROP);
            if (pr >= 0) { vm->ast[pr].str_off = koff; vm->ast[pr].str_len = klen; }
            if (js_match(vm, JT_COLON)) {
                if (pr >= 0) vm->ast[pr].a = parse_assign(vm);
            } else if (vm->tok == JT_LPAREN) {
                /* Method shorthand { foo(x) { ... } } */
                i16 fn = ast_new(vm, JSA_FUNC_EXPR);
                js_lex_next(vm);
                if (fn >= 0) { vm->ast[fn].a = parse_params_list(vm); }
                js_expect(vm, JT_RPAREN, "expected ')'");
                if (fn >= 0) { vm->ast[fn].b = parse_block(vm); }
                if (pr >= 0) vm->ast[pr].a = fn;
            } else {
                /* Shorthand { a } */
                i16 id = ast_new(vm, JSA_IDENT);
                if (id >= 0) { vm->ast[id].str_off = koff; vm->ast[id].str_len = klen; }
                if (pr >= 0) vm->ast[pr].a = id;
            }
            if (pr >= 0) { if (head < 0) head = pr; else vm->ast[tail].next = pr; tail = pr; }
            if (!js_match(vm, JT_COMMA)) break;
        }
        if (res >= 0) vm->ast[res].a = head;
        js_expect(vm, JT_RBRACE, "expected '}'");
    } else if (t == JT_NEW) {
        js_lex_next(vm);
        i16 cal = parse_primary(vm);
        while (vm->tok == JT_DOT) {
            js_lex_next(vm);
            if (vm->tok != JT_IDENT) break;
            i16 m = ast_new(vm, JSA_MEMBER);
            if (m >= 0) {
                vm->ast[m].a = cal;
                vm->ast[m].str_off = vm->tok_off;
                vm->ast[m].str_len = vm->tok_len;
                cal = m;
            }
            js_lex_next(vm);
        }
        i16 args = -1, tail = -1;
        if (js_match(vm, JT_LPAREN)) {
            while (!vm->throwing && vm->tok != JT_RPAREN && vm->tok != JT_EOF) {
                i16 a = parse_assign(vm);
                if (a >= 0) { if (args < 0) args = a; else vm->ast[tail].next = a; tail = a; }
                if (!js_match(vm, JT_COMMA)) break;
            }
            js_expect(vm, JT_RPAREN, "expected ')'");
        }
        res = ast_new(vm, JSA_NEW);
        if (res >= 0) { vm->ast[res].a = cal; vm->ast[res].b = args; }
    } else {
        js_throw_err(vm, "SyntaxError", "unexpected token");
    }
    vm->ast_depth--;
    return res;
}

static i16 parse_postfix(JsVm *vm) {
    i16 e = parse_primary(vm);
    while (!vm->throwing) {
        if (vm->tok == JT_DOT || vm->tok == JT_QDOT) {
            bool opt = (vm->tok == JT_QDOT);
            js_lex_next(vm);
            if (opt && vm->tok == JT_LPAREN) goto call_op;
            if (opt && vm->tok == JT_LBRACK) goto idx_op;
            i16 m = ast_new(vm, JSA_MEMBER);
            if (m >= 0) {
                vm->ast[m].a = e;
                vm->ast[m].aux = opt ? 1 : 0;
                if (vm->tok == JT_IDENT || (vm->tok >= JT_VAR && vm->tok <= JT_UNDEFINED)) {
                    if (vm->tok == JT_IDENT) {
                        vm->ast[m].str_off = vm->tok_off;
                        vm->ast[m].str_len = vm->tok_len;
                    } else if (vm->tok_off + vm->tok_len <= vm->src_len) {
                        vm->ast[m].str_off = js_str_intern(vm, vm->src + vm->tok_off, vm->tok_len);
                        vm->ast[m].str_len = vm->tok_len;
                    }
                    js_lex_next(vm);
                }
                e = m;
            } else break;
            continue;
        }
        if (vm->tok == JT_LBRACK) {
        idx_op:
            js_lex_next(vm);
            i16 m = ast_new(vm, JSA_MEMBER);
            if (m >= 0) {
                vm->ast[m].a = e;
                vm->ast[m].b = parse_expr(vm);
                e = m;
            }
            js_expect(vm, JT_RBRACK, "expected ']'");
            continue;
        }
        if (vm->tok == JT_LPAREN) {
        call_op:
            js_lex_next(vm);
            i16 head = -1, tail = -1;
            while (!vm->throwing && vm->tok != JT_RPAREN && vm->tok != JT_EOF) {
                i16 a = -1;
                if (js_match(vm, JT_ELLIPSIS)) {
                    a = ast_new(vm, JSA_SPREAD);
                    if (a >= 0) vm->ast[a].a = parse_assign(vm);
                } else {
                    a = parse_assign(vm);
                }
                if (a >= 0) { if (head < 0) head = a; else vm->ast[tail].next = a; tail = a; }
                if (!js_match(vm, JT_COMMA)) break;
            }
            js_expect(vm, JT_RPAREN, "expected ')'");
            i16 c = ast_new(vm, JSA_CALL);
            if (c >= 0) { vm->ast[c].a = e; vm->ast[c].b = head; e = c; }
            continue;
        }
        if ((vm->tok == JT_PLUSPLUS || vm->tok == JT_MINUSMINUS) && !vm->tok_flag) {
            bool dec = (vm->tok == JT_MINUSMINUS);
            js_lex_next(vm);
            i16 u = ast_new(vm, JSA_UPDATE);
            if (u >= 0) { vm->ast[u].a = e; vm->ast[u].aux = (u8)(1 | (dec ? 2 : 0)); e = u; }
            continue;
        }
        break;
    }
    return e;
}

static i16 parse_unary(JsVm *vm) {
    u8 t = vm->tok;
    if (t == JT_PLUSPLUS || t == JT_MINUSMINUS) {
        bool dec = (t == JT_MINUSMINUS);
        js_lex_next(vm);
        i16 u = ast_new(vm, JSA_UPDATE);
        if (u >= 0) { vm->ast[u].a = parse_unary(vm); vm->ast[u].aux = dec ? 2 : 0; }
        return u;
    }
    if (t == JT_NOT || t == JT_TILDE || t == JT_PLUS || t == JT_MINUS ||
        t == JT_TYPEOF || t == JT_VOID || t == JT_DELETE) {
        js_lex_next(vm);
        i16 u = ast_new(vm, JSA_UNARY);
        if (u >= 0) { vm->ast[u].aux = t; vm->ast[u].a = parse_unary(vm); }
        return u;
    }
    return parse_postfix(vm);
}

static int bin_prec(u8 t) {
    switch (t) {
    case JT_QQ:
    case JT_OROR:     return 1;
    case JT_ANDAND:   return 2;
    case JT_OR:       return 3;
    case JT_XOR:      return 4;
    case JT_AND:      return 5;
    case JT_EQEQ: case JT_EQEQEQ: case JT_NEQ: case JT_NEQEQ: return 6;
    case JT_LT: case JT_LE: case JT_GT: case JT_GE: case JT_IN: case JT_INSTANCEOF: return 7;
    case JT_SHL: case JT_SHR: return 8;
    case JT_PLUS: case JT_MINUS: return 9;
    case JT_STAR: case JT_SLASH: case JT_MOD: return 10;
    case JT_STARSTAR: return 11;
    default: return 0;
    }
}

static i16 parse_binary(JsVm *vm, int min_p) {
    i16 left = parse_unary(vm);
    while (!vm->throwing) {
        int p = bin_prec(vm->tok);
        if (p < min_p) break;
        u8 op = vm->tok;
        js_lex_next(vm);
        int next_p = (op == JT_STARSTAR) ? p : (p + 1);
        i16 right = parse_binary(vm, next_p);
        i16 n = ast_new(vm, JSA_BINARY);
        if (n >= 0) { vm->ast[n].aux = op; vm->ast[n].a = left; vm->ast[n].b = right; left = n; }
    }
    return left;
}

static i16 parse_ternary(JsVm *vm) {
    i16 cond = parse_binary(vm, 1);
    if (js_match(vm, JT_QMARK)) {
        i16 t = parse_assign(vm);
        js_expect(vm, JT_COLON, "expected ':'");
        i16 f = parse_assign(vm);
        i16 n = ast_new(vm, JSA_TERNARY);
        if (n >= 0) { vm->ast[n].a = cond; vm->ast[n].b = t; vm->ast[n].c = f; return n; }
    }
    return cond;
}

static i16 parse_assign(JsVm *vm) {
    i16 l = parse_ternary(vm);
    u8 t = vm->tok;
    if (t == JT_EQ || t == JT_PLUSEQ || t == JT_MINUSEQ || t == JT_STAREQ ||
        t == JT_SLASHEQ || t == JT_MODEQ || t == JT_ANDEQ || t == JT_OREQ || t == JT_QQEQ) {
        js_lex_next(vm);
        i16 r = parse_assign(vm);
        i16 n = ast_new(vm, JSA_ASSIGN);
        if (n >= 0) { vm->ast[n].aux = t; vm->ast[n].a = l; vm->ast[n].b = r; return n; }
    }
    return l;
}

static i16 parse_expr(JsVm *vm) {
    i16 l = parse_assign(vm);
    while (js_match(vm, JT_COMMA)) {
        i16 r = parse_assign(vm);
        i16 n = ast_new(vm, JSA_SEQ);
        if (n >= 0) { vm->ast[n].a = l; vm->ast[n].b = r; l = n; }
    }
    return l;
}

static i16 parse_var_decl(JsVm *vm, u8 kind_flag) {
    i16 head = -1, tail = -1;
    do {
        i16 d = ast_new(vm, JSA_VAR_DECL);
        if (d < 0) break;
        vm->ast[d].aux = kind_flag;
        if (vm->tok == JT_LBRACE) {
            /* Destructuring object pattern { a, b } */
            js_lex_next(vm);
            i16 p = ast_new(vm, JSA_PAT_OBJ);
            i16 ph = -1, pt = -1;
            while (!vm->throwing && vm->tok != JT_RBRACE && vm->tok != JT_EOF) {
                if (vm->tok != JT_IDENT) break;
                i16 id = ast_new(vm, JSA_IDENT);
                if (id >= 0) { vm->ast[id].str_off = vm->tok_off; vm->ast[id].str_len = vm->tok_len; }
                js_lex_next(vm);
                if (js_match(vm, JT_COLON) && vm->tok == JT_IDENT && id >= 0) {
                    vm->ast[id].b = ast_new(vm, JSA_IDENT);
                    if (vm->ast[id].b >= 0) {
                        vm->ast[vm->ast[id].b].str_off = vm->tok_off;
                        vm->ast[vm->ast[id].b].str_len = vm->tok_len;
                    }
                    js_lex_next(vm);
                }
                if (js_match(vm, JT_EQ) && id >= 0) vm->ast[id].a = parse_assign(vm);
                if (id >= 0) { if (ph < 0) ph = id; else vm->ast[pt].next = id; pt = id; }
                if (!js_match(vm, JT_COMMA)) break;
            }
            js_expect(vm, JT_RBRACE, "expected '}'");
            if (p >= 0) vm->ast[p].a = ph;
            vm->ast[d].a = p;
        } else if (vm->tok == JT_LBRACK) {
            /* Destructuring array pattern [ a, b ] */
            js_lex_next(vm);
            i16 p = ast_new(vm, JSA_PAT_ARR);
            i16 ph = -1, pt = -1;
            while (!vm->throwing && vm->tok != JT_RBRACK && vm->tok != JT_EOF) {
                bool rest = js_match(vm, JT_ELLIPSIS);
                if (vm->tok != JT_IDENT) break;
                i16 id = ast_new(vm, JSA_IDENT);
                if (id >= 0) {
                    vm->ast[id].aux = rest ? 1 : 0;
                    vm->ast[id].str_off = vm->tok_off;
                    vm->ast[id].str_len = vm->tok_len;
                }
                js_lex_next(vm);
                if (js_match(vm, JT_EQ) && id >= 0) vm->ast[id].a = parse_assign(vm);
                if (id >= 0) { if (ph < 0) ph = id; else vm->ast[pt].next = id; pt = id; }
                if (!js_match(vm, JT_COMMA)) break;
            }
            js_expect(vm, JT_RBRACK, "expected ']'");
            if (p >= 0) vm->ast[p].a = ph;
            vm->ast[d].a = p;
        } else if (vm->tok == JT_IDENT) {
            vm->ast[d].str_off = vm->tok_off;
            vm->ast[d].str_len = vm->tok_len;
            js_lex_next(vm);
        } else {
            break;
        }
        if (js_match(vm, JT_EQ)) vm->ast[d].b = parse_assign(vm);
        if (head < 0) head = d; else vm->ast[tail].next = d;
        tail = d;
    } while (js_match(vm, JT_COMMA));
    return head;
}

static i16 parse_block(JsVm *vm) {
    js_expect(vm, JT_LBRACE, "expected '{'");
    i16 b = ast_new(vm, JSA_BLOCK);
    i16 head = -1, tail = -1;
    while (!vm->throwing && vm->tok != JT_RBRACE && vm->tok != JT_EOF) {
        usize before = vm->pos;
        u8 bt = vm->tok;
        i16 st = parse_stmt(vm);
        if (st >= 0) {
            if (head < 0) head = st; else vm->ast[tail].next = st;
            while (vm->ast[st].next >= 0) st = vm->ast[st].next;
            tail = st;
        }
        if (vm->pos == before && vm->tok == bt && !vm->throwing) { js_lex_next(vm); }
    }
    js_expect(vm, JT_RBRACE, "expected '}'");
    if (b >= 0) vm->ast[b].a = head;
    return b;
}

static i16 parse_class(JsVm *vm) {
    i16 cls = ast_new(vm, JSA_CLASS_DECL);
    if (cls >= 0 && vm->tok == JT_IDENT) {
        vm->ast[cls].str_off = vm->tok_off;
        vm->ast[cls].str_len = vm->tok_len;
        js_lex_next(vm);
    }
    if (js_match(vm, JT_EXTENDS)) {
        if (cls >= 0) vm->ast[cls].a = parse_postfix(vm);
    }
    js_expect(vm, JT_LBRACE, "expected '{' in class");
    i16 head = -1, tail = -1;
    while (!vm->throwing && vm->tok != JT_RBRACE && vm->tok != JT_EOF) {
        if (vm->tok == JT_SEMI) { js_lex_next(vm); continue; }
        if (vm->tok != JT_IDENT) { js_lex_next(vm); continue; }
        u32 moff = vm->tok_off, mlen = vm->tok_len;
        js_lex_next(vm);
        i16 m = ast_new(vm, JSA_FUNC_EXPR);
        if (m >= 0) { vm->ast[m].str_off = moff; vm->ast[m].str_len = mlen; }
        js_expect(vm, JT_LPAREN, "expected '(' in method");
        if (m >= 0) vm->ast[m].a = parse_params_list(vm);
        js_expect(vm, JT_RPAREN, "expected ')'");
        if (m >= 0) vm->ast[m].b = parse_block(vm);
        if (m >= 0) { if (head < 0) head = m; else vm->ast[tail].next = m; tail = m; }
    }
    js_expect(vm, JT_RBRACE, "expected '}' after class");
    if (cls >= 0) vm->ast[cls].b = head;
    return cls;
}

static i16 parse_stmt(JsVm *vm) {
    if (vm->throwing) return -1;
    if (++vm->ast_depth > JS_MAX_DEPTH) {
        vm->ast_depth--;
        js_throw_err(vm, "SyntaxError", "statement nesting too deep");
        return -1;
    }
    i16 res = -1;
    u8 t = vm->tok;
    if (t == JT_SEMI) { js_lex_next(vm); res = ast_new(vm, JSA_EMPTY); }
    else if (t == JT_LBRACE) res = parse_block(vm);
    else if (t == JT_VAR || t == JT_LET || t == JT_CONST) {
        u8 kf = (t == JT_VAR) ? 0 : (t == JT_LET ? 1 : 2);
        js_lex_next(vm);
        res = parse_var_decl(vm, kf);
        js_eat_semi(vm);
    } else if (t == JT_FUNCTION) {
        js_lex_next(vm);
        res = parse_func_node(vm, true);
    } else if (t == JT_CLASS) {
        js_lex_next(vm);
        res = parse_class(vm);
    } else if (t == JT_IF) {
        js_lex_next(vm);
        js_expect(vm, JT_LPAREN, "expected '(' after if");
        res = ast_new(vm, JSA_IF);
        if (res >= 0) vm->ast[res].a = parse_expr(vm);
        js_expect(vm, JT_RPAREN, "expected ')'");
        if (res >= 0) vm->ast[res].b = parse_stmt(vm);
        if (js_match(vm, JT_ELSE) && res >= 0) vm->ast[res].c = parse_stmt(vm);
    } else if (t == JT_WHILE) {
        js_lex_next(vm);
        js_expect(vm, JT_LPAREN, "expected '(' after while");
        res = ast_new(vm, JSA_WHILE);
        if (res >= 0) vm->ast[res].a = parse_expr(vm);
        js_expect(vm, JT_RPAREN, "expected ')'");
        if (res >= 0) vm->ast[res].b = parse_stmt(vm);
    } else if (t == JT_DO) {
        js_lex_next(vm);
        res = ast_new(vm, JSA_DO_WHILE);
        if (res >= 0) vm->ast[res].a = parse_stmt(vm);
        js_expect(vm, JT_WHILE, "expected while");
        js_expect(vm, JT_LPAREN, "expected '('");
        if (res >= 0) vm->ast[res].b = parse_expr(vm);
        js_expect(vm, JT_RPAREN, "expected ')'");
        js_eat_semi(vm);
    } else if (t == JT_FOR) {
        js_lex_next(vm);
        js_expect(vm, JT_LPAREN, "expected '(' after for");
        i16 init = -1;
        if (vm->tok != JT_SEMI) {
            if (vm->tok == JT_VAR || vm->tok == JT_LET || vm->tok == JT_CONST) {
                u8 kf = (vm->tok == JT_VAR) ? 0 : (vm->tok == JT_LET ? 1 : 2);
                js_lex_next(vm);
                init = parse_var_decl(vm, kf);
            } else {
                init = parse_expr(vm);
            }
        }
        if (vm->tok == JT_OF || vm->tok == JT_IN) {
            bool is_of = (vm->tok == JT_OF);
            js_lex_next(vm);
            res = ast_new(vm, is_of ? JSA_FOR_OF : JSA_FOR_IN);
            if (res >= 0) { vm->ast[res].a = init; vm->ast[res].b = parse_expr(vm); }
            js_expect(vm, JT_RPAREN, "expected ')'");
            if (res >= 0) vm->ast[res].c = parse_stmt(vm);
        } else {
            res = ast_new(vm, JSA_FOR);
            if (res >= 0) vm->ast[res].a = init;
            js_expect(vm, JT_SEMI, "expected ';'");
            if (vm->tok != JT_SEMI && res >= 0) vm->ast[res].b = parse_expr(vm);
            js_expect(vm, JT_SEMI, "expected ';'");
            if (vm->tok != JT_RPAREN && res >= 0) vm->ast[res].c = parse_expr(vm);
            js_expect(vm, JT_RPAREN, "expected ')'");
            if (res >= 0) vm->ast[res].d = parse_stmt(vm);
        }
    } else if (t == JT_SWITCH) {
        js_lex_next(vm);
        js_expect(vm, JT_LPAREN, "expected '('");
        res = ast_new(vm, JSA_SWITCH);
        if (res >= 0) vm->ast[res].a = parse_expr(vm);
        js_expect(vm, JT_RPAREN, "expected ')'");
        js_expect(vm, JT_LBRACE, "expected '{'");
        i16 ch = -1, ct = -1;
        while (!vm->throwing && vm->tok != JT_RBRACE && vm->tok != JT_EOF) {
            i16 cnode = ast_new(vm, JSA_CASE);
            if (js_match(vm, JT_CASE)) { if (cnode >= 0) vm->ast[cnode].a = parse_expr(vm); }
            else if (js_match(vm, JT_DEFAULT)) { if (cnode >= 0) vm->ast[cnode].aux = 1; }
            else { js_lex_next(vm); continue; }
            js_expect(vm, JT_COLON, "expected ':'");
            i16 sh = -1, st = -1;
            while (!vm->throwing && vm->tok != JT_CASE && vm->tok != JT_DEFAULT &&
                   vm->tok != JT_RBRACE && vm->tok != JT_EOF) {
                i16 s = parse_stmt(vm);
                if (s >= 0) {
                    if (sh < 0) sh = s; else vm->ast[st].next = s;
                    while (vm->ast[s].next >= 0) s = vm->ast[s].next;
                    st = s;
                }
            }
            if (cnode >= 0) {
                vm->ast[cnode].b = sh;
                if (ch < 0) ch = cnode; else vm->ast[ct].next = cnode;
                ct = cnode;
            }
        }
        js_expect(vm, JT_RBRACE, "expected '}'");
        if (res >= 0) vm->ast[res].b = ch;
    } else if (t == JT_RETURN) {
        js_lex_next(vm);
        res = ast_new(vm, JSA_RETURN);
        if (vm->tok != JT_SEMI && vm->tok != JT_RBRACE && vm->tok != JT_EOF && !vm->tok_flag) {
            if (res >= 0) vm->ast[res].a = parse_expr(vm);
        }
        js_eat_semi(vm);
    } else if (t == JT_THROW) {
        js_lex_next(vm);
        res = ast_new(vm, JSA_THROW);
        if (res >= 0) vm->ast[res].a = parse_expr(vm);
        js_eat_semi(vm);
    } else if (t == JT_BREAK) {
        js_lex_next(vm); res = ast_new(vm, JSA_BREAK); js_eat_semi(vm);
    } else if (t == JT_CONTINUE) {
        js_lex_next(vm); res = ast_new(vm, JSA_CONTINUE); js_eat_semi(vm);
    } else if (t == JT_TRY) {
        js_lex_next(vm);
        res = ast_new(vm, JSA_TRY);
        if (res >= 0) vm->ast[res].a = parse_block(vm);
        if (js_match(vm, JT_CATCH)) {
            if (js_match(vm, JT_LPAREN)) {
                if (vm->tok == JT_IDENT && res >= 0) {
                    vm->ast[res].str_off = vm->tok_off;
                    vm->ast[res].str_len = vm->tok_len;
                    js_lex_next(vm);
                }
                js_expect(vm, JT_RPAREN, "expected ')'");
            }
            if (res >= 0) vm->ast[res].b = parse_block(vm);
        }
        if (js_match(vm, JT_FINALLY) && res >= 0) vm->ast[res].c = parse_block(vm);
    } else {
        i16 e = parse_expr(vm);
        res = ast_new(vm, JSA_EXPR_STMT);
        if (res >= 0) vm->ast[res].a = e;
        js_eat_semi(vm);
    }
    vm->ast_depth--;
    return res;
}

/* ==================== Evaluator ==================== */

static JsVal eval_node(JsVm *vm, i16 id, i32 env, JsVal this_val);

static bool step_tick(JsVm *vm) {
    if (vm->steps_used++ >= vm->step_budget) {
        if (!vm->timed_out) {
            vm->timed_out = true;
            js_throw_err(vm, "RangeError", "Script execution step budget exceeded");
        }
        return false;
    }
    return !vm->throwing;
}

static bool regex_match_at(const char *pat, usize plen, const char *s, usize slen, bool ci, usize *out_end, u32 *budget, u32 depth) {
    if (depth > 64U || !budget || *budget == 0U) return false;
    (*budget)--;
    if (plen == 0) { *out_end = 0; return true; }
    if (pat[0] == '$') {
        if (slen == 0) return regex_match_at(pat + 1, plen - 1, s, slen, ci, out_end, budget, depth + 1U);
        return false;
    }
    if (pat[0] == '|') return false;
    /* Handle single-atom with optional quantifier */
    usize step = 1;
    bool is_cls = false;
    if (pat[0] == '\\' && plen >= 2) step = 2;
    else if (pat[0] == '[') {
        is_cls = true;
        while (step < plen && pat[step] != ']') step++;
        if (step < plen) step++;
    }
    char q = (step < plen && (pat[step] == '*' || pat[step] == '+' || pat[step] == '?')) ? pat[step] : 0;
    usize next_p = step + (q ? 1 : 0);

    u32 max_rep = (q == '*' || q == '+') ? (u32)slen : 1U;
    u32 min_rep = (q == '+' || q == 0) ? 1U : 0U;
    u32 matched = 0;
    while (matched < max_rep && matched < slen) {
        char c = s[matched];
        bool ok = false;
        if (is_cls) {
            bool neg = (step > 2 && pat[1] == '^');
            usize k = neg ? 2 : 1;
            bool hit = false;
            while (k + 1 < step) {
                if (k + 2 < step - 1 && pat[k + 1] == '-') {
                    char a = pat[k], b = pat[k + 2];
                    char cc = ci ? web_lower(c) : c;
                    if (cc >= (ci ? web_lower(a) : a) && cc <= (ci ? web_lower(b) : b)) hit = true;
                    k += 3;
                } else {
                    char p = pat[k++];
                    if ((ci ? web_lower(c) : c) == (ci ? web_lower(p) : p)) hit = true;
                }
            }
            ok = neg ? !hit : hit;
        } else if (pat[0] == '.') {
            ok = (c != '\n');
        } else if (pat[0] == '\\' && step == 2) {
            char e = pat[1];
            if (e == 'd') ok = web_isdigit(c);
            else if (e == 'w') ok = web_isalnum(c) || c == '_';
            else if (e == 's') ok = web_isspace(c);
            else ok = (c == e);
        } else {
            ok = (ci ? (web_lower(c) == web_lower(pat[0])) : (c == pat[0]));
        }
        if (!ok) break;
        matched++;
    }
    for (i32 r = (i32)matched; r >= (i32)min_rep; r--) {
        if (*budget == 0U) return false;
        usize sub_end = 0;
        if (regex_match_at(pat + next_p, plen - next_p, s + r, slen - (usize)r, ci, &sub_end, budget, depth + 1U)) {
            *out_end = (usize)r + sub_end;
            return true;
        }
    }
    return false;
}

static bool js_regex_test(const char *pat, usize plen, const char *s, usize slen, bool ci, usize *out_start, usize *out_end) {
    /* Split top-level alternation '|' */
    u32 budget = 4096U;
    usize st = 0;
    for (usize i = 0; i <= plen && budget > 0U; i++) {
        if (i == plen || pat[i] == '|') {
            const char *alt = pat + st;
            usize al = i - st;
            bool anchored = (al > 0 && alt[0] == '^');
            if (anchored) { alt++; al--; }
            for (usize pos = 0; pos <= slen && budget > 0U; pos++) {
                usize end = 0;
                if (regex_match_at(alt, al, s + pos, slen - pos, ci, &end, &budget, 0U)) {
                    if (out_start) *out_start = pos;
                    if (out_end) *out_end = pos + end;
                    return true;
                }
                if (anchored) break;
            }
            st = i + 1;
        }
    }
    return false;
}

JsVal js_promise_make(JsVm *vm, u8 state, JsVal result) {
    i32 id = js_obj_new(vm, JS_OBJ_PROMISE);
    if (id < 0) return js_undef();
    vm->objs[id].aux = state;
    js_obj_set_c(vm, id, "__value", result);
    JsVal v = { JS_OBJ, 0, 0, 0, (u64)(u32)id };
    return v;
}

static JsVal js_get_member(JsVm *vm, JsVal obj, const char *key, usize klen);
static void  js_set_member(JsVm *vm, JsVal obj, const char *key, usize klen, JsVal val);

JsVal js_call_fn(JsVm *vm, JsVal callee, JsVal this_val, const JsVal *args, u32 argc) {
    if (vm->throwing || ++vm->call_depth > JS_MAX_DEPTH) {
        if (!vm->throwing) js_throw_err(vm, "RangeError", "Maximum call stack size exceeded");
        if (vm->call_depth > 0) vm->call_depth--;
        return js_undef();
    }
    JsVal ret = js_undef();
    if (callee.type == JS_NATIVE) {
        u32 id = (u32)callee.v;
        if (id < vm->native_cnt && vm->natives[id]) {
            ret = vm->natives[id](vm, this_val, args, argc);
        }
    } else if (callee.type == JS_FUNC) {
        u32 fid = (u32)callee.v;
        if (fid < vm->func_cnt && vm->funcs[fid].in_use) {
            JsFunc *fn = &vm->funcs[fid];
            i32 fenv = js_env_new(vm, fn->env);
            JsVal bound_this = fn->is_arrow ? fn->bound_this : this_val;
            i16 p = fn->params_ast;
            u32 ai = 0;
            while (p >= 0 && !vm->throwing) {
                const JsAst *pa = &vm->ast[p];
                if (pa->aux) { /* rest param ...args */
                    i32 ra = js_arr_new(vm, argc > ai ? argc - ai : 4);
                    while (ai < argc) js_arr_push(vm, ra, args[ai++]);
                    JsVal rv = { JS_ARR, 0, 0, 0, (u64)(u32)ra };
                    js_env_def(vm, fenv, vm->str_pool + pa->str_off, pa->str_len, rv, false);
                } else {
                    JsVal av = (ai < argc) ? args[ai] : js_undef();
                    if (av.type == JS_UNDEF && pa->a >= 0) av = eval_node(vm, pa->a, fenv, bound_this);
                    js_env_def(vm, fenv, vm->str_pool + pa->str_off, pa->str_len, av, false);
                    ai++;
                }
                p = pa->next;
            }
            bool prev_ret = vm->returning; JsVal prev_rv = vm->ret_val;
            vm->returning = false; vm->ret_val = js_undef();
            JsVal bv = eval_node(vm, fn->body_ast, fenv, bound_this);
            if (vm->returning) ret = vm->ret_val;
            else if (fn->is_arrow && fn->body_ast >= 0 && vm->ast[fn->body_ast].kind != JSA_BLOCK) ret = bv;
            vm->returning = prev_ret; vm->ret_val = prev_rv;
        }
    } else {
        js_throw_err(vm, "TypeError", "Value is not a function");
    }
    vm->call_depth--;
    return ret;
}

/* ==================== Built-in Array / String / Object / Promise Methods ==================== */

static JsVal nat_arr_push(JsVm *vm, JsVal tv, const JsVal *args, u32 argc) {
    if (tv.type != JS_ARR) return js_int(0);
    for (u32 i = 0; i < argc; i++) js_arr_push(vm, (i32)tv.v, args[i]);
    return js_int((i64)vm->objs[(u32)tv.v].arr_len);
}
static JsVal nat_arr_pop(JsVm *vm, JsVal tv, const JsVal *args, u32 argc) {
    (void)args; (void)argc;
    if (tv.type != JS_ARR) return js_undef();
    JsObj *o = &vm->objs[(u32)tv.v];
    if (o->arr_len == 0) return js_undef();
    return vm->arr_elems[o->arr_start + (--o->arr_len)];
}
static JsVal nat_arr_join(JsVm *vm, JsVal tv, const JsVal *args, u32 argc) {
    if (tv.type != JS_ARR) return js_str_c(vm, "");
    char sep[32] = ","; usize sl = 1;
    if (argc > 0) sl = js_val_to_cstr(vm, args[0], sep, sizeof(sep));
    const JsObj *o = &vm->objs[(u32)tv.v];
    usize p = 0;
    for (u32 i = 0; i < o->arr_len && p + 2 < sizeof(vm->scratch_b); i++) {
        if (i > 0) for (usize k = 0; k < sl && p + 1 < sizeof(vm->scratch_b); k++) vm->scratch_b[p++] = sep[k];
        char ib[128];
        usize il = js_val_to_cstr(vm, vm->arr_elems[o->arr_start + i], ib, sizeof(ib));
        for (usize k = 0; k < il && p + 1 < sizeof(vm->scratch_b); k++) vm->scratch_b[p++] = ib[k];
    }
    return js_str_make(vm, vm->scratch_b, p);
}
static JsVal nat_arr_foreach(JsVm *vm, JsVal tv, const JsVal *args, u32 argc) {
    if (tv.type != JS_ARR || argc < 1) return js_undef();
    u32 n = vm->objs[(u32)tv.v].arr_len;
    for (u32 i = 0; i < n && !vm->throwing; i++) {
        JsVal ca[3] = { js_arr_get(vm, (i32)tv.v, i), js_int((i64)i), tv };
        (void)js_call_fn(vm, args[0], js_undef(), ca, 3);
    }
    return js_undef();
}
static JsVal nat_arr_map(JsVm *vm, JsVal tv, const JsVal *args, u32 argc) {
    if (tv.type != JS_ARR || argc < 1) return tv;
    u32 n = vm->objs[(u32)tv.v].arr_len;
    i32 out = js_arr_new(vm, n);
    for (u32 i = 0; i < n && !vm->throwing; i++) {
        JsVal ca[3] = { js_arr_get(vm, (i32)tv.v, i), js_int((i64)i), tv };
        js_arr_push(vm, out, js_call_fn(vm, args[0], js_undef(), ca, 3));
    }
    JsVal rv = { JS_ARR, 0, 0, 0, (u64)(u32)out };
    return rv;
}
static JsVal nat_arr_filter(JsVm *vm, JsVal tv, const JsVal *args, u32 argc) {
    if (tv.type != JS_ARR || argc < 1) return tv;
    u32 n = vm->objs[(u32)tv.v].arr_len;
    i32 out = js_arr_new(vm, 8);
    for (u32 i = 0; i < n && !vm->throwing; i++) {
        JsVal el = js_arr_get(vm, (i32)tv.v, i);
        JsVal ca[3] = { el, js_int((i64)i), tv };
        if (js_is_truthy(vm, js_call_fn(vm, args[0], js_undef(), ca, 3))) js_arr_push(vm, out, el);
    }
    JsVal rv = { JS_ARR, 0, 0, 0, (u64)(u32)out };
    return rv;
}
static JsVal nat_arr_reduce(JsVm *vm, JsVal tv, const JsVal *args, u32 argc) {
    if (tv.type != JS_ARR || argc < 1) return js_undef();
    u32 n = vm->objs[(u32)tv.v].arr_len;
    u32 st = 0;
    JsVal acc = (argc >= 2) ? args[1] : (n > 0 ? js_arr_get(vm, (i32)tv.v, st++) : js_undef());
    for (u32 i = st; i < n && !vm->throwing; i++) {
        JsVal ca[3] = { acc, js_arr_get(vm, (i32)tv.v, i), js_int((i64)i) };
        acc = js_call_fn(vm, args[0], js_undef(), ca, 3);
    }
    return acc;
}
static JsVal nat_arr_find(JsVm *vm, JsVal tv, const JsVal *args, u32 argc) {
    if (tv.type != JS_ARR || argc < 1) return js_undef();
    u32 n = vm->objs[(u32)tv.v].arr_len;
    for (u32 i = 0; i < n && !vm->throwing; i++) {
        JsVal el = js_arr_get(vm, (i32)tv.v, i);
        JsVal ca[2] = { el, js_int((i64)i) };
        if (js_is_truthy(vm, js_call_fn(vm, args[0], js_undef(), ca, 2))) return el;
    }
    return js_undef();
}
static JsVal nat_arr_includes(JsVm *vm, JsVal tv, const JsVal *args, u32 argc) {
    if (tv.type != JS_ARR || argc < 1) return js_bool(false);
    u32 n = vm->objs[(u32)tv.v].arr_len;
    for (u32 i = 0; i < n; i++) if (js_strict_eq(vm, js_arr_get(vm, (i32)tv.v, i), args[0])) return js_bool(true);
    return js_bool(false);
}
static JsVal nat_arr_slice(JsVm *vm, JsVal tv, const JsVal *args, u32 argc) {
    if (tv.type != JS_ARR) return tv;
    i32 n = (i32)vm->objs[(u32)tv.v].arr_len;
    i32 s = (argc >= 1) ? (i32)js_to_i64(vm, args[0]) : 0;
    i32 e = (argc >= 2) ? (i32)js_to_i64(vm, args[1]) : n;
    if (s < 0) s = n + s;
    if (e < 0) e = n + e;
    if (s < 0) s = 0;
    if (e > n) e = n;
    i32 out = js_arr_new(vm, e > s ? (u32)(e - s) : 4);
    for (i32 i = s; i < e; i++) js_arr_push(vm, out, js_arr_get(vm, (i32)tv.v, (u32)i));
    JsVal rv = { JS_ARR, 0, 0, 0, (u64)(u32)out };
    return rv;
}

static JsVal nat_str_to_upper(JsVm *vm, JsVal tv, const JsVal *a, u32 ac) {
    (void)a; (void)ac; usize l = 0; const char *s = js_str_ptr(vm, tv, &l);
    if (l >= sizeof(vm->scratch_b)) l = sizeof(vm->scratch_b) - 1;
    for (usize i = 0; i < l; i++) vm->scratch_b[i] = web_upper(s[i]);
    return js_str_make(vm, vm->scratch_b, l);
}
static JsVal nat_str_to_lower(JsVm *vm, JsVal tv, const JsVal *a, u32 ac) {
    (void)a; (void)ac; usize l = 0; const char *s = js_str_ptr(vm, tv, &l);
    if (l >= sizeof(vm->scratch_b)) l = sizeof(vm->scratch_b) - 1;
    for (usize i = 0; i < l; i++) vm->scratch_b[i] = web_lower(s[i]);
    return js_str_make(vm, vm->scratch_b, l);
}
static JsVal nat_str_trim(JsVm *vm, JsVal tv, const JsVal *a, u32 ac) {
    (void)a; (void)ac; usize l = 0; const char *s = js_str_ptr(vm, tv, &l);
    while (l > 0 && web_isspace(*s)) { s++; l--; }
    while (l > 0 && web_isspace(s[l - 1])) l--;
    return js_str_make(vm, s, l);
}
static JsVal nat_str_slice(JsVm *vm, JsVal tv, const JsVal *a, u32 ac) {
    usize l = 0; const char *s = js_str_ptr(vm, tv, &l);
    i32 st = ac >= 1 ? (i32)js_to_i64(vm, a[0]) : 0;
    i32 en = ac >= 2 ? (i32)js_to_i64(vm, a[1]) : (i32)l;
    if (st < 0) st = (i32)l + st;
    if (en < 0) en = (i32)l + en;
    if (st < 0) st = 0;
    if (en > (i32)l) en = (i32)l;
    if (en <= st) return js_str_c(vm, "");
    return js_str_make(vm, s + st, (usize)(en - st));
}
static JsVal nat_str_includes(JsVm *vm, JsVal tv, const JsVal *a, u32 ac) {
    if (ac < 1) return js_bool(false);
    usize hl = 0; const char *hs = js_str_ptr(vm, tv, &hl);
    char nd[256]; usize nl = js_val_to_cstr(vm, a[0], nd, sizeof(nd));
    if (nl == 0) return js_bool(true);
    for (usize i = 0; i + nl <= hl; i++) if (web_slice_eq(hs + i, nl, nd, nl)) return js_bool(true);
    return js_bool(false);
}
static JsVal nat_str_indexof(JsVm *vm, JsVal tv, const JsVal *a, u32 ac) {
    if (ac < 1) return js_int(-1);
    usize hl = 0; const char *hs = js_str_ptr(vm, tv, &hl);
    char nd[256]; usize nl = js_val_to_cstr(vm, a[0], nd, sizeof(nd));
    if (nl == 0) return js_int(0);
    for (usize i = 0; i + nl <= hl; i++) if (web_slice_eq(hs + i, nl, nd, nl)) return js_int((i64)i);
    return js_int(-1);
}
static JsVal nat_str_split(JsVm *vm, JsVal tv, const JsVal *a, u32 ac) {
    usize l = 0; const char *s = js_str_ptr(vm, tv, &l);
    char sep[64]; usize sl = (ac >= 1) ? js_val_to_cstr(vm, a[0], sep, sizeof(sep)) : 0;
    i32 arr = js_arr_new(vm, 8);
    if (sl == 0) {
        for (usize i = 0; i < l; i++) js_arr_push(vm, arr, js_str_make(vm, s + i, 1));
    } else {
        usize st = 0;
        for (usize i = 0; i <= l; i++) {
            if (i + sl <= l && web_slice_eq(s + i, sl, sep, sl)) {
                js_arr_push(vm, arr, js_str_make(vm, s + st, i - st));
                i += sl - 1;
                st = i + 1;
            }
        }
        js_arr_push(vm, arr, js_str_make(vm, s + st, l - st));
    }
    JsVal rv = { JS_ARR, 0, 0, 0, (u64)(u32)arr };
    return rv;
}
static JsVal nat_str_replace(JsVm *vm, JsVal tv, const JsVal *a, u32 ac) {
    if (ac < 2) return tv;
    usize l = 0; const char *s = js_str_ptr(vm, tv, &l);
    char pat[128], rep[128];
    usize pl = js_val_to_cstr(vm, a[0], pat, sizeof(pat));
    usize rl = js_val_to_cstr(vm, a[1], rep, sizeof(rep));
    if (pl == 0) return tv;
    usize p = 0;
    for (usize i = 0; i < l && p + 1 < sizeof(vm->scratch_b); i++) {
        if (i + pl <= l && web_slice_eq(s + i, pl, pat, pl)) {
            for (usize k = 0; k < rl && p + 1 < sizeof(vm->scratch_b); k++) vm->scratch_b[p++] = rep[k];
            i += pl - 1;
            /* Copy remainder (single replace) */
            for (usize j = i + 1; j < l && p + 1 < sizeof(vm->scratch_b); j++) vm->scratch_b[p++] = s[j];
            return js_str_make(vm, vm->scratch_b, p);
        }
        vm->scratch_b[p++] = s[i];
    }
    return js_str_make(vm, vm->scratch_b, p);
}
static JsVal nat_str_startswith(JsVm *vm, JsVal tv, const JsVal *a, u32 ac) {
    if (ac < 1) return js_bool(false);
    usize l = 0; const char *s = js_str_ptr(vm, tv, &l);
    char pre[128]; usize pl = js_val_to_cstr(vm, a[0], pre, sizeof(pre));
    return js_bool(pl <= l && web_slice_eq(s, pl, pre, pl));
}
static JsVal nat_str_endswith(JsVm *vm, JsVal tv, const JsVal *a, u32 ac) {
    if (ac < 1) return js_bool(false);
    usize l = 0; const char *s = js_str_ptr(vm, tv, &l);
    char suf[128]; usize sl = js_val_to_cstr(vm, a[0], suf, sizeof(suf));
    return js_bool(sl <= l && web_slice_eq(s + l - sl, sl, suf, sl));
}
static JsVal nat_str_charat(JsVm *vm, JsVal tv, const JsVal *a, u32 ac) {
    usize l = 0; const char *s = js_str_ptr(vm, tv, &l);
    i32 idx = ac >= 1 ? (i32)js_to_i64(vm, a[0]) : 0;
    if (idx < 0 || (usize)idx >= l) return js_str_c(vm, "");
    return js_str_make(vm, s + idx, 1);
}

static JsVal nat_regex_test(JsVm *vm, JsVal tv, const JsVal *a, u32 ac) {
    if (tv.type != JS_OBJ || ac < 1) return js_bool(false);
    const JsObj *o = &vm->objs[(u32)tv.v];
    char s[512]; usize sl = js_val_to_cstr(vm, a[0], s, sizeof(s));
    return js_bool(js_regex_test(vm->str_pool + o->str_off, o->str_len, s, sl, (o->flags_bits & 1U) != 0, NULL, NULL));
}

static JsVal nat_promise_then(JsVm *vm, JsVal tv, const JsVal *a, u32 ac) {
    if (tv.type != JS_OBJ || vm->objs[(u32)tv.v].kind != JS_OBJ_PROMISE) return tv;
    JsObj *o = &vm->objs[(u32)tv.v];
    JsVal val = js_obj_get_c(vm, (i32)tv.v, "__value");
    if (o->aux == 1 && ac >= 1 && (a[0].type == JS_FUNC || a[0].type == JS_NATIVE)) {
        JsVal r = js_call_fn(vm, a[0], js_undef(), &val, 1);
        if (vm->throwing) { vm->throwing = false; return js_promise_make(vm, 2, vm->thrown); }
        if (r.type == JS_OBJ && vm->objs[(u32)r.v].kind == JS_OBJ_PROMISE) return r;
        return js_promise_make(vm, 1, r);
    }
    if (o->aux == 2 && ac >= 2 && (a[1].type == JS_FUNC || a[1].type == JS_NATIVE)) {
        JsVal r = js_call_fn(vm, a[1], js_undef(), &val, 1);
        if (vm->throwing) { vm->throwing = false; return js_promise_make(vm, 2, vm->thrown); }
        return js_promise_make(vm, 1, r);
    }
    return tv;
}
static JsVal nat_promise_catch(JsVm *vm, JsVal tv, const JsVal *a, u32 ac) {
    if (ac < 1) return tv;
    JsVal args2[2] = { js_undef(), a[0] };
    return nat_promise_then(vm, tv, args2, 2);
}

static JsVal nat_map_set(JsVm *vm, JsVal tv, const JsVal *a, u32 ac) {
    if (tv.type != JS_OBJ || ac < 2) return tv;
    char k[128]; usize kl = js_val_to_cstr(vm, a[0], k, sizeof(k));
    js_obj_set(vm, (i32)tv.v, k, kl, a[1]);
    return tv;
}
static JsVal nat_map_get(JsVm *vm, JsVal tv, const JsVal *a, u32 ac) {
    if (tv.type != JS_OBJ || ac < 1) return js_undef();
    char k[128]; usize kl = js_val_to_cstr(vm, a[0], k, sizeof(k));
    return js_obj_get(vm, (i32)tv.v, k, kl);
}
static JsVal nat_map_has(JsVm *vm, JsVal tv, const JsVal *a, u32 ac) {
    JsVal v = nat_map_get(vm, tv, a, ac);
    return js_bool(v.type != JS_UNDEF);
}
static JsVal nat_set_add(JsVm *vm, JsVal tv, const JsVal *a, u32 ac) {
    if (tv.type != JS_OBJ || ac < 1) return tv;
    char k[128]; usize kl = js_val_to_cstr(vm, a[0], k, sizeof(k));
    js_obj_set(vm, (i32)tv.v, k, kl, js_bool(true));
    return tv;
}

static JsVal nat_number_fn(JsVm *vm, JsVal tv, const JsVal *a, u32 ac) {
    (void)tv;
    if (ac < 1) return js_int(0);
    return js_num_bits(js_to_f64_bits(vm, a[0]));
}
static JsVal nat_string_fn(JsVm *vm, JsVal tv, const JsVal *a, u32 ac) {
    (void)tv;
    if (ac < 1) return js_str_c(vm, "");
    char buf[512];
    usize l = js_val_to_cstr(vm, a[0], buf, sizeof(buf));
    return js_str_make(vm, buf, l);
}
static JsVal nat_boolean_fn(JsVm *vm, JsVal tv, const JsVal *a, u32 ac) {
    (void)tv;
    return js_bool(ac >= 1 && js_is_truthy(vm, a[0]));
}

static JsVal js_get_member(JsVm *vm, JsVal obj, const char *key, usize klen) {
    if (obj.type == JS_UNDEF || obj.type == JS_NULL) return js_undef();
    if (obj.type == JS_DOM) return js_dom_get_prop(vm, (i32)(i64)obj.v, key, klen);
    if (obj.type == JS_STR) {
        if (web_slice_eq(key, klen, "length", 6)) return js_int((i64)obj.len);
        if (web_slice_eq(key, klen, "toUpperCase", 11)) return js_native_reg(vm, nat_str_to_upper);
        if (web_slice_eq(key, klen, "toLowerCase", 11)) return js_native_reg(vm, nat_str_to_lower);
        if (web_slice_eq(key, klen, "trim", 4)) return js_native_reg(vm, nat_str_trim);
        if (web_slice_eq(key, klen, "slice", 5) || web_slice_eq(key, klen, "substring", 9)) return js_native_reg(vm, nat_str_slice);
        if (web_slice_eq(key, klen, "includes", 8)) return js_native_reg(vm, nat_str_includes);
        if (web_slice_eq(key, klen, "indexOf", 7)) return js_native_reg(vm, nat_str_indexof);
        if (web_slice_eq(key, klen, "split", 5)) return js_native_reg(vm, nat_str_split);
        if (web_slice_eq(key, klen, "replace", 7) || web_slice_eq(key, klen, "replaceAll", 10)) return js_native_reg(vm, nat_str_replace);
        if (web_slice_eq(key, klen, "startsWith", 10)) return js_native_reg(vm, nat_str_startswith);
        if (web_slice_eq(key, klen, "endsWith", 8)) return js_native_reg(vm, nat_str_endswith);
        if (web_slice_eq(key, klen, "charAt", 6)) return js_native_reg(vm, nat_str_charat);
        return js_undef();
    }
    if (obj.type == JS_ARR) {
        i32 oi = (i32)obj.v;
        if (oi < 0 || (u32)oi >= vm->obj_cnt) return js_undef();
        JsObj *o = &vm->objs[oi];
        if (web_slice_eq(key, klen, "length", 6)) return js_int((i64)o->arr_len);
        if (web_slice_eq(key, klen, "push", 4)) return js_native_reg(vm, nat_arr_push);
        if (web_slice_eq(key, klen, "pop", 3)) return js_native_reg(vm, nat_arr_pop);
        if (web_slice_eq(key, klen, "join", 4)) return js_native_reg(vm, nat_arr_join);
        if (web_slice_eq(key, klen, "forEach", 7)) return js_native_reg(vm, nat_arr_foreach);
        if (web_slice_eq(key, klen, "map", 3)) return js_native_reg(vm, nat_arr_map);
        if (web_slice_eq(key, klen, "filter", 6)) return js_native_reg(vm, nat_arr_filter);
        if (web_slice_eq(key, klen, "reduce", 6)) return js_native_reg(vm, nat_arr_reduce);
        if (web_slice_eq(key, klen, "find", 4)) return js_native_reg(vm, nat_arr_find);
        if (web_slice_eq(key, klen, "includes", 8)) return js_native_reg(vm, nat_arr_includes);
        if (web_slice_eq(key, klen, "slice", 5)) return js_native_reg(vm, nat_arr_slice);
        /* Numeric index */
        if (klen > 0 && web_isdigit(key[0])) {
            u32 idx = 0;
            for (usize i = 0; i < klen && web_isdigit(key[i]); i++) idx = idx * 10U + (u32)(key[i] - '0');
            return js_arr_get(vm, oi, idx);
        }
        return js_obj_get(vm, oi, key, klen);
    }
    if (obj.type == JS_OBJ || obj.type == JS_ERROR) {
        i32 oi = (i32)obj.v;
        if (oi < 0 || (u32)oi >= vm->obj_cnt) return js_undef();
        JsObj *o = &vm->objs[oi];
        if (o->kind == JS_OBJ_REGEX && web_slice_eq(key, klen, "test", 4)) return js_native_reg(vm, nat_regex_test);
        if (o->kind == JS_OBJ_PROMISE) {
            if (web_slice_eq(key, klen, "then", 4)) return js_native_reg(vm, nat_promise_then);
            if (web_slice_eq(key, klen, "catch", 5)) return js_native_reg(vm, nat_promise_catch);
            if (web_slice_eq(key, klen, "finally", 7)) return js_native_reg(vm, nat_promise_then);
        }
        if (o->kind == JS_OBJ_MAP) {
            if (web_slice_eq(key, klen, "set", 3)) return js_native_reg(vm, nat_map_set);
            if (web_slice_eq(key, klen, "get", 3)) return js_native_reg(vm, nat_map_get);
            if (web_slice_eq(key, klen, "has", 3)) return js_native_reg(vm, nat_map_has);
            if (web_slice_eq(key, klen, "size", 4)) {
                u32 cnt = 0, guard = 0;
                i32 p = o->first_prop;
                while (p >= 0 && (u32)p < vm->prop_cnt && guard++ < JS_MAX_PROPS) { cnt++; p = vm->props[p].next; }
                return js_int((i64)cnt);
            }
        }
        if (o->kind == JS_OBJ_SET) {
            if (web_slice_eq(key, klen, "add", 3)) return js_native_reg(vm, nat_set_add);
            if (web_slice_eq(key, klen, "has", 3)) return js_native_reg(vm, nat_map_has);
            if (web_slice_eq(key, klen, "size", 4)) {
                u32 cnt = 0, guard = 0;
                i32 p = o->first_prop;
                while (p >= 0 && (u32)p < vm->prop_cnt && guard++ < JS_MAX_PROPS) { cnt++; p = vm->props[p].next; }
                return js_int((i64)cnt);
            }
        }
        JsVal sv = js_special_obj_get(vm, oi, key, klen);
        if (sv.type != JS_UNDEF) return sv;
        return js_obj_get(vm, oi, key, klen);
    }
    return js_undef();
}

static void js_set_member(JsVm *vm, JsVal obj, const char *key, usize klen, JsVal val) {
    if (obj.type == JS_DOM) { js_dom_set_prop(vm, (i32)(i64)obj.v, key, klen, val); return; }
    if (obj.type == JS_ARR && klen > 0 && web_isdigit(key[0])) {
        u32 idx = 0;
        for (usize i = 0; i < klen && web_isdigit(key[i]); i++) idx = idx * 10U + (u32)(key[i] - '0');
        JsObj *o = &vm->objs[(u32)obj.v];
        while (o->arr_len <= idx && o->arr_len < JS_MAX_ARR_ELEMS) js_arr_push(vm, (i32)obj.v, js_undef());
        if (idx < o->arr_len) vm->arr_elems[o->arr_start + idx] = val;
        return;
    }
    if (obj.type == JS_OBJ || obj.type == JS_ERROR) {
        js_special_obj_set(vm, (i32)obj.v, key, klen, val);
        js_obj_set(vm, (i32)obj.v, key, klen, val);
    }
}

/* ==================== Binary Ops ==================== */

static JsVal js_eval_binary(JsVm *vm, u8 op, JsVal l, JsVal r) {
    if (op == JT_PLUS) {
        if (l.type == JS_STR || r.type == JS_STR) {
            char lb[512], rb[512];
            usize ll = js_val_to_cstr(vm, l, lb, sizeof(lb));
            usize rl = js_val_to_cstr(vm, r, rb, sizeof(rb));
            usize tot = ll + rl;
            if (tot >= sizeof(vm->scratch_b)) tot = sizeof(vm->scratch_b) - 1;
            web_memcpy(vm->scratch_b, lb, ll < tot ? ll : tot);
            if (ll < tot) web_memcpy(vm->scratch_b + ll, rb, tot - ll);
            return js_str_make(vm, vm->scratch_b, tot);
        }
        if (l.type == JS_INT && r.type == JS_INT) return js_int((i64)l.v + (i64)r.v);
        return js_num_bits(js_f64_add(js_to_f64_bits(vm, l), js_to_f64_bits(vm, r)));
    }
    if (op == JT_MINUS) {
        if (l.type == JS_INT && r.type == JS_INT) return js_int((i64)l.v - (i64)r.v);
        return js_num_bits(js_f64_sub(js_to_f64_bits(vm, l), js_to_f64_bits(vm, r)));
    }
    if (op == JT_STAR) {
        if (l.type == JS_INT && r.type == JS_INT) return js_int((i64)l.v * (i64)r.v);
        return js_num_bits(js_f64_mul(js_to_f64_bits(vm, l), js_to_f64_bits(vm, r)));
    }
    if (op == JT_SLASH) {
        return js_num_bits(js_f64_div(js_to_f64_bits(vm, l), js_to_f64_bits(vm, r)));
    }
    if (op == JT_MOD) {
        if (l.type == JS_INT && r.type == JS_INT && (i64)r.v != 0) return js_int((i64)l.v % (i64)r.v);
        return js_num_bits(F64_QNAN);
    }
    if (op == JT_STARSTAR) {
        i64 b = js_to_i64(vm, r);
        u64 base = js_to_f64_bits(vm, l);
        u64 res = F64_ONE;
        i64 n = b < 0 ? -b : b;
        if (n > 256) n = 256;
        for (i64 i = 0; i < n; i++) res = js_f64_mul(res, base);
        if (b < 0) res = js_f64_div(F64_ONE, res);
        return js_num_bits(res);
    }
    if (op == JT_EQEQEQ) return js_bool(js_strict_eq(vm, l, r));
    if (op == JT_NEQEQ)  return js_bool(!js_strict_eq(vm, l, r));
    if (op == JT_EQEQ)   return js_bool(js_loose_eq(vm, l, r));
    if (op == JT_NEQ)    return js_bool(!js_loose_eq(vm, l, r));
    if (op == JT_LT || op == JT_LE || op == JT_GT || op == JT_GE) {
        i32 c;
        if (l.type == JS_STR && r.type == JS_STR) {
            usize al = 0, bl = 0;
            const char *as = js_str_ptr(vm, l, &al), *bs = js_str_ptr(vm, r, &bl);
            usize ml = al < bl ? al : bl;
            c = 0;
            for (usize i = 0; i < ml; i++) if (as[i] != bs[i]) { c = (u8)as[i] < (u8)bs[i] ? -1 : 1; break; }
            if (c == 0) c = (al < bl) ? -1 : (al > bl ? 1 : 0);
        } else {
            c = js_f64_cmp(js_to_f64_bits(vm, l), js_to_f64_bits(vm, r));
            if (c == -2) return js_bool(false);
        }
        return js_bool(op == JT_LT ? c < 0 : (op == JT_LE ? c <= 0 : (op == JT_GT ? c > 0 : c >= 0)));
    }
    if (op == JT_AND) return js_int(js_to_i64(vm, l) & js_to_i64(vm, r));
    if (op == JT_OR)  return js_int(js_to_i64(vm, l) | js_to_i64(vm, r));
    if (op == JT_XOR) return js_int(js_to_i64(vm, l) ^ js_to_i64(vm, r));
    if (op == JT_SHL) return js_int((i64)((u64)js_to_i64(vm, l) << (js_to_i64(vm, r) & 63)));
    if (op == JT_SHR) return js_int(js_to_i64(vm, l) >> (js_to_i64(vm, r) & 63));
    if (op == JT_IN && r.type == JS_OBJ) {
        char k[64]; usize kl = js_val_to_cstr(vm, l, k, sizeof(k));
        return js_bool(js_obj_get(vm, (i32)r.v, k, kl).type != JS_UNDEF);
    }
    return js_undef();
}

static JsVal eval_template(JsVm *vm, const char *raw, usize len, i32 env, JsVal this_val) {
    char buf[2048];
    usize p = 0;
    usize i = 0;
    while (i < len && p + 1 < sizeof(buf)) {
        if (raw[i] == '\\' && i + 1 < len) {
            i++;
            buf[p++] = raw[i] == 'n' ? '\n' : (raw[i] == 't' ? '\t' : raw[i]);
            i++;
        } else if (raw[i] == '$' && i + 1 < len && raw[i + 1] == '{') {
            i += 2;
            usize es = i; i32 bd = 1;
            while (i < len && bd > 0) {
                if (raw[i] == '{') bd++;
                else if (raw[i] == '}') bd--;
                if (bd > 0) i++;
            }
            usize el = i - es;
            if (i < len) i++;
            /* Sub-eval expression preserving outer lexer state */
            const char *ss = vm->src; usize sl = vm->src_len, sp = vm->pos;
            u8 st = vm->tok, sf = vm->tok_flag; u32 so = vm->tok_off, sln = vm->tok_len;
            u64 sn = vm->tok_num; bool si = vm->tok_is_f64;
            vm->src = raw + es; vm->src_len = el; vm->pos = 0; vm->tok = JT_EOF;
            js_lex_next(vm);
            i16 expr = parse_expr(vm);
            JsVal ev = (expr >= 0 && !vm->throwing) ? eval_node(vm, expr, env, this_val) : js_undef();
            vm->src = ss; vm->src_len = sl; vm->pos = sp; vm->tok = st; vm->tok_flag = sf;
            vm->tok_off = so; vm->tok_len = sln; vm->tok_num = sn; vm->tok_is_f64 = si;
            char eb[256]; usize ebl = js_val_to_cstr(vm, ev, eb, sizeof(eb));
            for (usize k = 0; k < ebl && p + 1 < sizeof(buf); k++) buf[p++] = eb[k];
        } else {
            buf[p++] = raw[i++];
        }
    }
    return js_str_make(vm, buf, p);
}

static JsVal eval_node(JsVm *vm, i16 id, i32 env, JsVal this_val) {
    if (id < 0 || (u32)id >= vm->ast_cnt || !step_tick(vm)) return js_undef();
    const JsAst *n = &vm->ast[id];
    switch (n->kind) {
    case JSA_EMPTY: return js_undef();
    case JSA_LIT_UNDEF: return js_undef();
    case JSA_LIT_NULL:  return js_null();
    case JSA_LIT_BOOL:  return js_bool(n->aux != 0);
    case JSA_LIT_INT:   return js_int((i64)n->num_val);
    case JSA_LIT_NUM:   return js_num_bits(n->num_val);
    case JSA_LIT_STR:   return js_str_make(vm, vm->str_pool + n->str_off, n->str_len);
    case JSA_TEMPLATE:  return eval_template(vm, vm->str_pool + n->str_off, n->str_len, env, this_val);
    case JSA_LIT_REGEX: {
        i32 ro = js_obj_new(vm, JS_OBJ_REGEX);
        if (ro < 0) return js_undef();
        vm->objs[ro].str_off = n->str_off;
        vm->objs[ro].str_len = n->str_len;
        vm->objs[ro].flags_bits = (u32)n->num_val;
        JsVal rv = { JS_OBJ, 0, 0, 0, (u64)(u32)ro };
        return rv;
    }
    case JSA_THIS: return this_val;
    case JSA_IDENT: {
        JsVal out = js_undef();
        if (js_env_get(vm, env, vm->str_pool + n->str_off, n->str_len, &out)) return out;
        return js_obj_get(vm, vm->global_obj, vm->str_pool + n->str_off, n->str_len);
    }
    case JSA_BLOCK: {
        i32 benv = js_env_new(vm, env);
        JsVal last = js_undef();
        i16 s = n->a;
        while (s >= 0 && !vm->throwing && !vm->returning && !vm->breaking && !vm->continuing) {
            last = eval_node(vm, s, benv, this_val);
            s = vm->ast[s].next;
        }
        return last;
    }
    case JSA_EXPR_STMT: return eval_node(vm, n->a, env, this_val);
    case JSA_VAR_DECL: {
        JsVal v = (n->b >= 0) ? eval_node(vm, n->b, env, this_val) : js_undef();
        if (n->a >= 0) {
            const JsAst *pat = &vm->ast[n->a];
            if (pat->kind == JSA_PAT_OBJ && v.type == JS_OBJ) {
                i16 p = pat->a;
                while (p >= 0) {
                    const JsAst *idn = &vm->ast[p];
                    JsVal pv = js_get_member(vm, v, vm->str_pool + idn->str_off, idn->str_len);
                    if (pv.type == JS_UNDEF && idn->a >= 0) pv = eval_node(vm, idn->a, env, this_val);
                    const JsAst *tgt = (idn->b >= 0) ? &vm->ast[idn->b] : idn;
                    js_env_def(vm, env, vm->str_pool + tgt->str_off, tgt->str_len, pv, n->aux == 2);
                    p = idn->next;
                }
            } else if (pat->kind == JSA_PAT_ARR && v.type == JS_ARR) {
                i16 p = pat->a; u32 idx = 0;
                while (p >= 0) {
                    const JsAst *idn = &vm->ast[p];
                    JsVal pv;
                    if (idn->aux) {
                        i32 ra = js_arr_new(vm, 4);
                        u32 alen = vm->objs[(u32)v.v].arr_len;
                        for (u32 k = idx; k < alen; k++) js_arr_push(vm, ra, js_arr_get(vm, (i32)v.v, k));
                        pv = (JsVal){ JS_ARR, 0, 0, 0, (u64)(u32)ra };
                    } else {
                        pv = js_arr_get(vm, (i32)v.v, idx++);
                        if (pv.type == JS_UNDEF && idn->a >= 0) pv = eval_node(vm, idn->a, env, this_val);
                    }
                    js_env_def(vm, env, vm->str_pool + idn->str_off, idn->str_len, pv, n->aux == 2);
                    p = idn->next;
                }
            }
        } else {
            js_env_def(vm, env, vm->str_pool + n->str_off, n->str_len, v, n->aux == 2);
        }
        return js_undef();
    }
    case JSA_FUNC_DECL:
    case JSA_FUNC_EXPR:
    case JSA_ARROW: {
        if (vm->func_cnt >= JS_MAX_FUNCS) { js_throw_err(vm, "RangeError", "Function pool full"); return js_undef(); }
        u32 fid = vm->func_cnt++;
        JsFunc *fn = &vm->funcs[fid];
        web_zero(fn, sizeof(*fn));
        fn->in_use = 1;
        fn->params_ast = n->a;
        fn->body_ast = n->b;
        fn->env = env;
        fn->name_off = n->str_off;
        fn->name_len = n->str_len;
        fn->is_arrow = (n->kind == JSA_ARROW) ? 1 : 0;
        fn->bound_this = this_val;
        fn->super_proto = -1;
        JsVal fv = { JS_FUNC, 0, 0, 0, (u64)fid };
        if (n->kind == JSA_FUNC_DECL && n->str_len > 0) {
            js_env_def(vm, env, vm->str_pool + n->str_off, n->str_len, fv, false);
        }
        return fv;
    }
    case JSA_CLASS_DECL: {
        i32 proto = js_obj_new(vm, JS_OBJ_PLAIN);
        i16 m = n->b;
        u32 ctor_fid = 0; bool has_ctor = false;
        while (m >= 0) {
            const JsAst *ma = &vm->ast[m];
            JsVal mv = eval_node(vm, m, env, this_val);
            if (web_slice_eq(vm->str_pool + ma->str_off, ma->str_len, "constructor", 11)) {
                ctor_fid = (u32)mv.v; has_ctor = true;
            } else {
                js_obj_set(vm, proto, vm->str_pool + ma->str_off, ma->str_len, mv);
            }
            m = ma->next;
        }
        if (!has_ctor && vm->func_cnt < JS_MAX_FUNCS) {
            ctor_fid = vm->func_cnt++;
            web_zero(&vm->funcs[ctor_fid], sizeof(JsFunc));
            vm->funcs[ctor_fid].in_use = 1;
            vm->funcs[ctor_fid].body_ast = -1;
            vm->funcs[ctor_fid].params_ast = -1;
            vm->funcs[ctor_fid].env = env;
        }
        vm->funcs[ctor_fid].is_class = 1;
        vm->funcs[ctor_fid].super_proto = proto;
        JsVal cv = { JS_FUNC, 0, 0, 0, (u64)ctor_fid };
        if (n->str_len > 0) js_env_def(vm, env, vm->str_pool + n->str_off, n->str_len, cv, false);
        return cv;
    }
    case JSA_ARRAY: {
        i32 a = js_arr_new(vm, 8);
        i16 el = n->a;
        while (el >= 0 && !vm->throwing) {
            if (vm->ast[el].kind == JSA_SPREAD) {
                JsVal sv = eval_node(vm, vm->ast[el].a, env, this_val);
                if (sv.type == JS_ARR) {
                    u32 sn = vm->objs[(u32)sv.v].arr_len;
                    for (u32 k = 0; k < sn; k++) js_arr_push(vm, a, js_arr_get(vm, (i32)sv.v, k));
                }
            } else {
                js_arr_push(vm, a, eval_node(vm, el, env, this_val));
            }
            el = vm->ast[el].next;
        }
        JsVal rv = { JS_ARR, 0, 0, 0, (u64)(u32)a };
        return rv;
    }
    case JSA_OBJECT: {
        i32 o = js_obj_new(vm, JS_OBJ_PLAIN);
        i16 pr = n->a;
        while (pr >= 0 && !vm->throwing) {
            const JsAst *pa = &vm->ast[pr];
            if (pa->kind == JSA_SPREAD) {
                JsVal sv = eval_node(vm, pa->a, env, this_val);
                if (sv.type == JS_OBJ) {
                    i32 sp = vm->objs[(u32)sv.v].first_prop;
                    while (sp >= 0) {
                        js_obj_set(vm, o, vm->str_pool + vm->props[sp].key_off, vm->props[sp].key_len, vm->props[sp].val);
                        sp = vm->props[sp].next;
                    }
                }
            } else {
                JsVal pv = eval_node(vm, pa->a, env, this_val);
                js_obj_set(vm, o, vm->str_pool + pa->str_off, pa->str_len, pv);
            }
            pr = pa->next;
        }
        JsVal rv = { JS_OBJ, 0, 0, 0, (u64)(u32)o };
        return rv;
    }
    case JSA_MEMBER: {
        JsVal obj = eval_node(vm, n->a, env, this_val);
        if (n->aux && (obj.type == JS_UNDEF || obj.type == JS_NULL)) return js_undef();
        if (n->b >= 0) {
            JsVal kv = eval_node(vm, n->b, env, this_val);
            char kb[128]; usize kl = js_val_to_cstr(vm, kv, kb, sizeof(kb));
            return js_get_member(vm, obj, kb, kl);
        }
        return js_get_member(vm, obj, vm->str_pool + n->str_off, n->str_len);
    }
    case JSA_CALL: {
        JsVal ct = this_val;
        JsVal callee;
        if (n->a >= 0 && vm->ast[n->a].kind == JSA_MEMBER) {
            const JsAst *ma = &vm->ast[n->a];
            ct = eval_node(vm, ma->a, env, this_val);
            if (ma->aux && (ct.type == JS_UNDEF || ct.type == JS_NULL)) return js_undef();
            if (ma->b >= 0) {
                JsVal kv = eval_node(vm, ma->b, env, this_val);
                char kb[128]; usize kl = js_val_to_cstr(vm, kv, kb, sizeof(kb));
                callee = js_get_member(vm, ct, kb, kl);
            } else {
                callee = js_get_member(vm, ct, vm->str_pool + ma->str_off, ma->str_len);
            }
        } else {
            callee = eval_node(vm, n->a, env, this_val);
        }
        JsVal args[16]; u32 argc = 0;
        i16 a = n->b;
        while (a >= 0 && argc < 16 && !vm->throwing) {
            if (vm->ast[a].kind == JSA_SPREAD) {
                JsVal sv = eval_node(vm, vm->ast[a].a, env, this_val);
                if (sv.type == JS_ARR) {
                    u32 sn = vm->objs[(u32)sv.v].arr_len;
                    for (u32 k = 0; k < sn && argc < 16; k++) args[argc++] = js_arr_get(vm, (i32)sv.v, k);
                }
            } else {
                args[argc++] = eval_node(vm, a, env, this_val);
            }
            a = vm->ast[a].next;
        }
        return js_call_fn(vm, callee, ct, args, argc);
    }
    case JSA_NEW: {
        JsVal ctor = eval_node(vm, n->a, env, this_val);
        JsVal args[12]; u32 argc = 0;
        i16 a = n->b;
        while (a >= 0 && argc < 12 && !vm->throwing) {
            args[argc++] = eval_node(vm, a, env, this_val);
            a = vm->ast[a].next;
        }
        if (ctor.type == JS_NATIVE) return js_call_fn(vm, ctor, js_undef(), args, argc);
        if (ctor.type == JS_FUNC) {
            i32 oi = js_obj_new(vm, JS_OBJ_PLAIN);
            if (oi < 0) return js_undef();
            vm->objs[oi].proto = vm->funcs[(u32)ctor.v].super_proto;
            JsVal inst = { JS_OBJ, 0, 0, 0, (u64)(u32)oi };
            JsVal r = js_call_fn(vm, ctor, inst, args, argc);
            return (r.type == JS_OBJ) ? r : inst;
        }
        return js_undef();
    }
    case JSA_UNARY: {
        JsVal v = eval_node(vm, n->a, env, this_val);
        if (n->aux == JT_NOT) return js_bool(!js_is_truthy(vm, v));
        if (n->aux == JT_TILDE) return js_int(~js_to_i64(vm, v));
        if (n->aux == JT_PLUS) return js_num_bits(js_to_f64_bits(vm, v));
        if (n->aux == JT_MINUS) {
            if (v.type == JS_INT) return js_int(-(i64)v.v);
            return js_num_bits(js_f64_neg(js_to_f64_bits(vm, v)));
        }
        if (n->aux == JT_VOID) return js_undef();
        if (n->aux == JT_TYPEOF) {
            switch (v.type) {
            case JS_UNDEF: return js_str_c(vm, "undefined");
            case JS_BOOL:  return js_str_c(vm, "boolean");
            case JS_INT:
            case JS_NUM:   return js_str_c(vm, "number");
            case JS_STR:   return js_str_c(vm, "string");
            case JS_FUNC:
            case JS_NATIVE:return js_str_c(vm, "function");
            default:       return js_str_c(vm, "object");
            }
        }
        return js_bool(true);
    }
    case JSA_UPDATE: {
        bool is_post = (n->aux & 1) != 0;
        bool is_dec = (n->aux & 2) != 0;
        JsVal old = eval_node(vm, n->a, env, this_val);
        JsVal nv = js_int(js_to_i64(vm, old) + (is_dec ? -1 : 1));
        if (n->a >= 0) {
            const JsAst *la = &vm->ast[n->a];
            if (la->kind == JSA_IDENT) {
                if (!js_env_set(vm, env, vm->str_pool + la->str_off, la->str_len, nv))
                    js_obj_set(vm, vm->global_obj, vm->str_pool + la->str_off, la->str_len, nv);
            } else if (la->kind == JSA_MEMBER) {
                JsVal obj = eval_node(vm, la->a, env, this_val);
                if (la->b >= 0) {
                    char kb[64]; usize kl = js_val_to_cstr(vm, eval_node(vm, la->b, env, this_val), kb, sizeof(kb));
                    js_set_member(vm, obj, kb, kl, nv);
                } else {
                    js_set_member(vm, obj, vm->str_pool + la->str_off, la->str_len, nv);
                }
            }
        }
        return is_post ? old : nv;
    }
    case JSA_BINARY: {
        JsVal l = eval_node(vm, n->a, env, this_val);
        if (n->aux == JT_ANDAND) return js_is_truthy(vm, l) ? eval_node(vm, n->b, env, this_val) : l;
        if (n->aux == JT_OROR)   return js_is_truthy(vm, l) ? l : eval_node(vm, n->b, env, this_val);
        if (n->aux == JT_QQ)     return (l.type != JS_NULL && l.type != JS_UNDEF) ? l : eval_node(vm, n->b, env, this_val);
        JsVal r = eval_node(vm, n->b, env, this_val);
        return js_eval_binary(vm, n->aux, l, r);
    }
    case JSA_ASSIGN: {
        JsVal val;
        if (n->aux == JT_EQ) {
            val = eval_node(vm, n->b, env, this_val);
        } else {
            JsVal cur = eval_node(vm, n->a, env, this_val);
            if (n->aux == JT_ANDEQ && !js_is_truthy(vm, cur)) return cur;
            if (n->aux == JT_OREQ && js_is_truthy(vm, cur)) return cur;
            if (n->aux == JT_QQEQ && cur.type != JS_NULL && cur.type != JS_UNDEF) return cur;
            JsVal rhs = eval_node(vm, n->b, env, this_val);
            u8 bop = JT_PLUS;
            if (n->aux == JT_MINUSEQ) bop = JT_MINUS;
            else if (n->aux == JT_STAREQ) bop = JT_STAR;
            else if (n->aux == JT_SLASHEQ) bop = JT_SLASH;
            else if (n->aux == JT_MODEQ) bop = JT_MOD;
            else if (n->aux == JT_ANDEQ || n->aux == JT_OREQ || n->aux == JT_QQEQ) { val = rhs; goto store_it; }
            val = js_eval_binary(vm, bop, cur, rhs);
        }
    store_it:
        if (n->a >= 0) {
            const JsAst *la = &vm->ast[n->a];
            if (la->kind == JSA_IDENT) {
                if (!js_env_set(vm, env, vm->str_pool + la->str_off, la->str_len, val))
                    js_obj_set(vm, vm->global_obj, vm->str_pool + la->str_off, la->str_len, val);
            } else if (la->kind == JSA_MEMBER) {
                JsVal obj = eval_node(vm, la->a, env, this_val);
                if (la->b >= 0) {
                    char kb[128]; usize kl = js_val_to_cstr(vm, eval_node(vm, la->b, env, this_val), kb, sizeof(kb));
                    js_set_member(vm, obj, kb, kl, val);
                } else {
                    js_set_member(vm, obj, vm->str_pool + la->str_off, la->str_len, val);
                }
            }
        }
        return val;
    }
    case JSA_TERNARY: {
        JsVal c = eval_node(vm, n->a, env, this_val);
        return eval_node(vm, js_is_truthy(vm, c) ? n->b : n->c, env, this_val);
    }
    case JSA_SEQ:
        (void)eval_node(vm, n->a, env, this_val);
        return eval_node(vm, n->b, env, this_val);
    case JSA_IF:
        if (js_is_truthy(vm, eval_node(vm, n->a, env, this_val))) return eval_node(vm, n->b, env, this_val);
        if (n->c >= 0) return eval_node(vm, n->c, env, this_val);
        return js_undef();
    case JSA_WHILE:
        while (!vm->throwing && !vm->returning && step_tick(vm)) {
            if (!js_is_truthy(vm, eval_node(vm, n->a, env, this_val))) break;
            (void)eval_node(vm, n->b, env, this_val);
            if (vm->breaking) { vm->breaking = false; break; }
            if (vm->continuing) vm->continuing = false;
        }
        return js_undef();
    case JSA_DO_WHILE:
        do {
            (void)eval_node(vm, n->a, env, this_val);
            if (vm->breaking) { vm->breaking = false; break; }
            if (vm->continuing) vm->continuing = false;
        } while (!vm->throwing && !vm->returning && step_tick(vm) &&
                 js_is_truthy(vm, eval_node(vm, n->b, env, this_val)));
        return js_undef();
    case JSA_FOR: {
        i32 fenv = js_env_new(vm, env);
        if (n->a >= 0) {
            i16 cur = n->a;
            while (cur >= 0 && !vm->throwing) {
                (void)eval_node(vm, cur, fenv, this_val);
                if (vm->ast[cur].kind != JSA_VAR_DECL) break;
                cur = vm->ast[cur].next;
            }
        }
        while (!vm->throwing && !vm->returning && step_tick(vm)) {
            if (n->b >= 0 && !js_is_truthy(vm, eval_node(vm, n->b, fenv, this_val))) break;
            (void)eval_node(vm, n->d, fenv, this_val);
            if (vm->breaking) { vm->breaking = false; break; }
            if (vm->continuing) vm->continuing = false;
            if (n->c >= 0) (void)eval_node(vm, n->c, fenv, this_val);
        }
        return js_undef();
    }
    case JSA_FOR_OF:
    case JSA_FOR_IN: {
        JsVal seq = eval_node(vm, n->b, env, this_val);
        i32 fenv = js_env_new(vm, env);
        const JsAst *lhs = (n->a >= 0) ? &vm->ast[n->a] : NULL;
        if (!lhs) return js_undef();
        if (n->kind == JSA_FOR_OF && seq.type == JS_ARR) {
            u32 len = vm->objs[(u32)seq.v].arr_len;
            for (u32 i = 0; i < len && !vm->throwing && !vm->returning && step_tick(vm); i++) {
                JsVal el = js_arr_get(vm, (i32)seq.v, i);
                if (lhs->kind == JSA_VAR_DECL) js_env_def(vm, fenv, vm->str_pool + lhs->str_off, lhs->str_len, el, false);
                else if (lhs->kind == JSA_IDENT) js_env_set(vm, env, vm->str_pool + lhs->str_off, lhs->str_len, el);
                (void)eval_node(vm, n->c, fenv, this_val);
                if (vm->breaking) { vm->breaking = false; break; }
                if (vm->continuing) vm->continuing = false;
            }
        } else if (n->kind == JSA_FOR_IN && seq.type == JS_OBJ) {
            i32 p = vm->objs[(u32)seq.v].first_prop;
            while (p >= 0 && !vm->throwing && !vm->returning && step_tick(vm)) {
                JsVal kv = js_str_make(vm, vm->str_pool + vm->props[p].key_off, vm->props[p].key_len);
                if (lhs->kind == JSA_VAR_DECL) js_env_def(vm, fenv, vm->str_pool + lhs->str_off, lhs->str_len, kv, false);
                else if (lhs->kind == JSA_IDENT) js_env_set(vm, env, vm->str_pool + lhs->str_off, lhs->str_len, kv);
                (void)eval_node(vm, n->c, fenv, this_val);
                if (vm->breaking) { vm->breaking = false; break; }
                if (vm->continuing) vm->continuing = false;
                p = vm->props[p].next;
            }
        }
        return js_undef();
    }
    case JSA_SWITCH: {
        JsVal sv = eval_node(vm, n->a, env, this_val);
        bool matched = false;
        i16 def_c = -1;
        i16 c = n->b;
        while (c >= 0 && !vm->throwing && !vm->returning) {
            if (vm->ast[c].aux) { def_c = c; }
            else if (matched || js_strict_eq(vm, sv, eval_node(vm, vm->ast[c].a, env, this_val))) {
                matched = true;
                i16 s = vm->ast[c].b;
                while (s >= 0 && !vm->throwing && !vm->returning && !vm->breaking) {
                    (void)eval_node(vm, s, env, this_val);
                    s = vm->ast[s].next;
                }
                if (vm->breaking) { vm->breaking = false; return js_undef(); }
            }
            c = vm->ast[c].next;
        }
        if (!matched && def_c >= 0) {
            i16 s = vm->ast[def_c].b;
            while (s >= 0 && !vm->throwing && !vm->returning && !vm->breaking) {
                (void)eval_node(vm, s, env, this_val);
                s = vm->ast[s].next;
            }
            if (vm->breaking) vm->breaking = false;
        }
        return js_undef();
    }
    case JSA_RETURN:
        vm->ret_val = (n->a >= 0) ? eval_node(vm, n->a, env, this_val) : js_undef();
        vm->returning = true;
        return vm->ret_val;
    case JSA_BREAK:    vm->breaking = true; return js_undef();
    case JSA_CONTINUE: vm->continuing = true; return js_undef();
    case JSA_THROW:
        vm->thrown = eval_node(vm, n->a, env, this_val);
        vm->throwing = true;
        (void)js_val_to_cstr(vm, vm->thrown, vm->err_msg, sizeof(vm->err_msg));
        return js_undef();
    case JSA_TRY: {
        (void)eval_node(vm, n->a, env, this_val);
        if (vm->throwing && !vm->timed_out && n->b >= 0) {
            JsVal err = vm->thrown;
            vm->throwing = false;
            i32 cenv = js_env_new(vm, env);
            if (n->str_len > 0) js_env_def(vm, cenv, vm->str_pool + n->str_off, n->str_len, err, false);
            (void)eval_node(vm, n->b, cenv, this_val);
        }
        if (n->c >= 0) {
            bool prev_t = vm->throwing; JsVal prev_e = vm->thrown;
            vm->throwing = false;
            (void)eval_node(vm, n->c, env, this_val);
            if (!vm->throwing) { vm->throwing = prev_t; vm->thrown = prev_e; }
        }
        return js_undef();
    }
    default: return js_undef();
    }
}

/* ==================== Built-in Global Functions & Objects ==================== */

static JsVal nat_parse_int(JsVm *vm, JsVal tv, const JsVal *a, u32 ac) {
    (void)tv; if (ac < 1) return js_num_bits(F64_QNAN);
    char s[64]; usize l = js_val_to_cstr(vm, a[0], s, sizeof(s));
    i32 base = (ac >= 2) ? (i32)js_to_i64(vm, a[1]) : 10;
    if (base < 2 || base > 36) base = 10;
    usize i = 0; while (i < l && web_isspace(s[i])) i++;
    bool neg = false; if (i < l && s[i] == '-') { neg = true; i++; } else if (i < l && s[i] == '+') i++;
    if (base == 16 && i + 2 <= l && s[i] == '0' && (s[i + 1] == 'x' || s[i + 1] == 'X')) i += 2;
    i64 v = 0; bool any = false;
    while (i < l) {
        char c = web_lower(s[i]);
        i32 d = web_isdigit(c) ? (c - '0') : ((c >= 'a' && c <= 'z') ? (c - 'a' + 10) : 99);
        if (d >= base) break;
        v = v * base + d; any = true; i++;
    }
    return any ? js_int(neg ? -v : v) : js_num_bits(F64_QNAN);
}
static JsVal nat_parse_float(JsVm *vm, JsVal tv, const JsVal *a, u32 ac) {
    (void)tv; if (ac < 1) return js_num_bits(F64_QNAN);
    char s[64]; usize l = js_val_to_cstr(vm, a[0], s, sizeof(s));
    return js_num_bits(js_f64_parse(s, l));
}
static JsVal nat_isnan(JsVm *vm, JsVal tv, const JsVal *a, u32 ac) {
    (void)tv; return js_bool(ac < 1 || js_f64_isnan(js_to_f64_bits(vm, a[0])));
}
static JsVal nat_isfinite(JsVm *vm, JsVal tv, const JsVal *a, u32 ac) {
    (void)tv; if (ac < 1) return js_bool(false);
    u64 b = js_to_f64_bits(vm, a[0]);
    return js_bool(!js_f64_isnan(b) && !f64_isinf(b));
}
static JsVal nat_math_abs(JsVm *vm, JsVal tv, const JsVal *a, u32 ac) {
    (void)tv; if (ac < 1) return js_num_bits(F64_QNAN);
    return js_num_bits(js_f64_abs(js_to_f64_bits(vm, a[0])));
}
static JsVal nat_math_floor(JsVm *vm, JsVal tv, const JsVal *a, u32 ac) {
    (void)tv; if (ac < 1) return js_num_bits(F64_QNAN);
    return js_num_bits(js_f64_floor(js_to_f64_bits(vm, a[0])));
}
static JsVal nat_math_ceil(JsVm *vm, JsVal tv, const JsVal *a, u32 ac) {
    (void)tv; if (ac < 1) return js_num_bits(F64_QNAN);
    return js_num_bits(js_f64_ceil(js_to_f64_bits(vm, a[0])));
}
static JsVal nat_math_round(JsVm *vm, JsVal tv, const JsVal *a, u32 ac) {
    (void)tv; if (ac < 1) return js_num_bits(F64_QNAN);
    return js_num_bits(js_f64_floor(js_f64_add(js_to_f64_bits(vm, a[0]), 0x3FE0000000000000ULL)));
}
static JsVal nat_math_sqrt(JsVm *vm, JsVal tv, const JsVal *a, u32 ac) {
    (void)tv; if (ac < 1) return js_num_bits(F64_QNAN);
    return js_num_bits(js_f64_sqrt(js_to_f64_bits(vm, a[0])));
}
static JsVal nat_math_sin(JsVm *vm, JsVal tv, const JsVal *a, u32 ac) {
    (void)tv; if (ac < 1) return js_num_bits(F64_QNAN);
    return js_num_bits(js_f64_sin(js_to_f64_bits(vm, a[0])));
}
static JsVal nat_math_cos(JsVm *vm, JsVal tv, const JsVal *a, u32 ac) {
    (void)tv; if (ac < 1) return js_num_bits(F64_QNAN);
    return js_num_bits(js_f64_cos(js_to_f64_bits(vm, a[0])));
}
static JsVal nat_math_min(JsVm *vm, JsVal tv, const JsVal *a, u32 ac) {
    (void)tv; if (ac == 0) return js_num_bits(F64_INF_POS);
    u64 m = js_to_f64_bits(vm, a[0]);
    for (u32 i = 1; i < ac; i++) { u64 v = js_to_f64_bits(vm, a[i]); if (js_f64_cmp(v, m) < 0) m = v; }
    return js_num_bits(m);
}
static JsVal nat_math_max(JsVm *vm, JsVal tv, const JsVal *a, u32 ac) {
    (void)tv; if (ac == 0) return js_num_bits(F64_SIGN | F64_INF_POS);
    u64 m = js_to_f64_bits(vm, a[0]);
    for (u32 i = 1; i < ac; i++) { u64 v = js_to_f64_bits(vm, a[i]); if (js_f64_cmp(v, m) > 0) m = v; }
    return js_num_bits(m);
}
static JsVal nat_math_pow(JsVm *vm, JsVal tv, const JsVal *a, u32 ac) {
    (void)tv; if (ac < 2) return js_num_bits(F64_QNAN);
    return js_eval_binary(vm, JT_STARSTAR, a[0], a[1]);
}
static JsVal nat_math_random(JsVm *vm, JsVal tv, const JsVal *a, u32 ac) {
    (void)vm; (void)tv; (void)a; (void)ac;
    static u64 rng = 0x9E3779B97F4A7C15ULL;
    rng ^= rng >> 12; rng ^= rng << 25; rng ^= rng >> 27;
    u64 r = (rng * 2685821657736338717ULL) & 0xFFFFFU;
    return js_num_bits(js_f64_div(js_f64_from_i64((i64)r), js_f64_from_i64(1048576)));
}

/* JSON.parse & JSON.stringify */
static JsVal json_parse_val(JsVm *vm, const char *s, usize len, usize *pi, u32 depth) {
    if (depth > 24U) return js_undef();
    while (*pi < len && web_isspace(s[*pi])) (*pi)++;
    if (*pi >= len) return js_undef();
    char c = s[*pi];
    if (c == '"') {
        (*pi)++; usize st = *pi;
        while (*pi < len && s[*pi] != '"') { if (s[*pi] == '\\' && *pi + 1 < len) *pi += 2; else (*pi)++; }
        JsVal r = js_str_make(vm, s + st, *pi - st);
        if (*pi < len) (*pi)++;
        return r;
    }
    if (c == '{') {
        (*pi)++; i32 o = js_obj_new(vm, JS_OBJ_PLAIN);
        while (*pi < len) {
            while (*pi < len && web_isspace(s[*pi])) (*pi)++;
            if (*pi < len && s[*pi] == '}') { (*pi)++; break; }
            JsVal k = json_parse_val(vm, s, len, pi, depth + 1);
            while (*pi < len && web_isspace(s[*pi])) (*pi)++;
            if (*pi < len && s[*pi] == ':') (*pi)++;
            JsVal v = json_parse_val(vm, s, len, pi, depth + 1);
            char kb[64]; usize kl = js_val_to_cstr(vm, k, kb, sizeof(kb));
            js_obj_set(vm, o, kb, kl, v);
            while (*pi < len && web_isspace(s[*pi])) (*pi)++;
            if (*pi < len && s[*pi] == ',') (*pi)++;
        }
        return (JsVal){ JS_OBJ, 0, 0, 0, (u64)(u32)o };
    }
    if (c == '[') {
        (*pi)++; i32 a = js_arr_new(vm, 8);
        while (*pi < len) {
            while (*pi < len && web_isspace(s[*pi])) (*pi)++;
            if (*pi < len && s[*pi] == ']') { (*pi)++; break; }
            js_arr_push(vm, a, json_parse_val(vm, s, len, pi, depth + 1));
            while (*pi < len && web_isspace(s[*pi])) (*pi)++;
            if (*pi < len && s[*pi] == ',') (*pi)++;
        }
        return (JsVal){ JS_ARR, 0, 0, 0, (u64)(u32)a };
    }
    if (web_slice_eq_ci(s + *pi, 4 <= len - *pi ? 4 : 0, "true")) { *pi += 4; return js_bool(true); }
    if (web_slice_eq_ci(s + *pi, 5 <= len - *pi ? 5 : 0, "false")) { *pi += 5; return js_bool(false); }
    if (web_slice_eq_ci(s + *pi, 4 <= len - *pi ? 4 : 0, "null")) { *pi += 4; return js_null(); }
    usize st = *pi;
    while (*pi < len && (web_isdigit(s[*pi]) || s[*pi] == '-' || s[*pi] == '+' || s[*pi] == '.' || s[*pi] == 'e' || s[*pi] == 'E')) (*pi)++;
    if (*pi == st) { (*pi)++; return js_undef(); }
    return js_num_bits(js_f64_parse(s + st, *pi - st));
}

static JsVal nat_json_parse(JsVm *vm, JsVal tv, const JsVal *a, u32 ac) {
    (void)tv; if (ac < 1) return js_throw_err(vm, "SyntaxError", "JSON.parse requires string");
    usize l = 0; const char *s = js_str_ptr(vm, a[0], &l);
    usize p = 0;
    return json_parse_val(vm, s, l, &p, 0);
}

static void json_str_rec(const JsVm *vm, JsVal v, char *out, usize *p, usize cap, u32 depth) {
    if (depth > 16U || *p + 4 >= cap) return;
    if (v.type == JS_NULL || v.type == JS_UNDEF) { const char *t = "null"; for (int i = 0; i < 4; i++) out[(*p)++] = t[i]; return; }
    if (v.type == JS_BOOL) { const char *t = v.v ? "true" : "false"; usize tl = web_strlen(t); for (usize i = 0; i < tl && *p + 1 < cap; i++) out[(*p)++] = t[i]; return; }
    if (v.type == JS_INT || v.type == JS_NUM) { char nb[48]; usize nl = js_val_to_cstr(vm, v, nb, sizeof(nb)); for (usize i = 0; i < nl && *p + 1 < cap; i++) out[(*p)++] = nb[i]; return; }
    if (v.type == JS_STR) {
        out[(*p)++] = '"';
        usize l = 0; const char *s = js_str_ptr(vm, v, &l);
        for (usize i = 0; i < l && *p + 3 < cap; i++) {
            if (s[i] == '"' || s[i] == '\\') { out[(*p)++] = '\\'; out[(*p)++] = s[i]; }
            else out[(*p)++] = s[i];
        }
        out[(*p)++] = '"';
        return;
    }
    if (v.type == JS_ARR) {
        out[(*p)++] = '[';
        const JsObj *o = &vm->objs[(u32)v.v];
        for (u32 i = 0; i < o->arr_len && *p + 2 < cap; i++) {
            if (i > 0) out[(*p)++] = ',';
            json_str_rec(vm, vm->arr_elems[o->arr_start + i], out, p, cap, depth + 1);
        }
        out[(*p)++] = ']';
        return;
    }
    if (v.type == JS_OBJ) {
        out[(*p)++] = '{';
        i32 pr = vm->objs[(u32)v.v].first_prop;
        bool first = true;
        while (pr >= 0 && *p + 4 < cap) {
            if (!first) out[(*p)++] = ',';
            first = false;
            out[(*p)++] = '"';
            const JsProp *pp = &vm->props[pr];
            for (u16 i = 0; i < pp->key_len && *p + 2 < cap; i++) out[(*p)++] = vm->str_pool[pp->key_off + i];
            out[(*p)++] = '"'; out[(*p)++] = ':';
            json_str_rec(vm, pp->val, out, p, cap, depth + 1);
            pr = pp->next;
        }
        out[(*p)++] = '}';
        return;
    }
    const char *t = "null"; for (int i = 0; i < 4; i++) out[(*p)++] = t[i];
}
static JsVal nat_json_stringify(JsVm *vm, JsVal tv, const JsVal *a, u32 ac) {
    (void)tv; if (ac < 1) return js_undef();
    usize p = 0;
    json_str_rec(vm, a[0], vm->scratch_b, &p, sizeof(vm->scratch_b), 0);
    vm->scratch_b[p] = 0;
    return js_str_make(vm, vm->scratch_b, p);
}

static JsVal nat_obj_keys(JsVm *vm, JsVal tv, const JsVal *a, u32 ac) {
    (void)tv; i32 arr = js_arr_new(vm, 8);
    if (ac >= 1 && a[0].type == JS_OBJ) {
        i32 p = vm->objs[(u32)a[0].v].first_prop;
        while (p >= 0) {
            js_arr_push(vm, arr, js_str_make(vm, vm->str_pool + vm->props[p].key_off, vm->props[p].key_len));
            p = vm->props[p].next;
        }
    }
    return (JsVal){ JS_ARR, 0, 0, 0, (u64)(u32)arr };
}
static JsVal nat_obj_values(JsVm *vm, JsVal tv, const JsVal *a, u32 ac) {
    (void)tv; i32 arr = js_arr_new(vm, 8);
    if (ac >= 1 && a[0].type == JS_OBJ) {
        i32 p = vm->objs[(u32)a[0].v].first_prop;
        while (p >= 0) { js_arr_push(vm, arr, vm->props[p].val); p = vm->props[p].next; }
    }
    return (JsVal){ JS_ARR, 0, 0, 0, (u64)(u32)arr };
}
static JsVal nat_arr_isarray(JsVm *vm, JsVal tv, const JsVal *a, u32 ac) {
    (void)vm; (void)tv; return js_bool(ac >= 1 && a[0].type == JS_ARR);
}
static JsVal nat_map_ctor(JsVm *vm, JsVal tv, const JsVal *a, u32 ac) {
    (void)tv; (void)a; (void)ac;
    return (JsVal){ JS_OBJ, 0, 0, 0, (u64)(u32)js_obj_new(vm, JS_OBJ_MAP) };
}
static JsVal nat_set_ctor(JsVm *vm, JsVal tv, const JsVal *a, u32 ac) {
    (void)tv; (void)a; (void)ac;
    return (JsVal){ JS_OBJ, 0, 0, 0, (u64)(u32)js_obj_new(vm, JS_OBJ_SET) };
}
static JsVal nat_promise_resolve(JsVm *vm, JsVal tv, const JsVal *a, u32 ac) {
    (void)tv; return js_promise_make(vm, 1, ac >= 1 ? a[0] : js_undef());
}
static JsVal nat_promise_reject(JsVm *vm, JsVal tv, const JsVal *a, u32 ac) {
    (void)tv; return js_promise_make(vm, 2, ac >= 1 ? a[0] : js_undef());
}
static JsVal nat_eval_fn(JsVm *vm, JsVal tv, const JsVal *a, u32 ac) {
    (void)tv;
    if (ac < 1) return js_undef();
    if (vm->sec && !web_csp_allow(vm->sec, WEB_CSP_SCRIPT, NULL, false, true)) {
        return js_throw_err(vm, "EvalError", "Refused to evaluate a string as JavaScript (CSP)");
    }
    usize l = 0; const char *s = js_str_ptr(vm, a[0], &l);
    return js_vm_eval(vm, s, l, "eval");
}
static JsVal nat_date_now(JsVm *vm, JsVal tv, const JsVal *a, u32 ac) {
    (void)tv; (void)a; (void)ac;
    return js_int(vm->host.now_ms_fn ? (i64)vm->host.now_ms_fn(vm->host.ctx) : 1798891200000LL);
}
static JsVal nat_error_ctor(JsVm *vm, JsVal tv, const JsVal *a, u32 ac) {
    (void)tv; char msg[160]; msg[0] = 0;
    if (ac >= 1) js_val_to_cstr(vm, a[0], msg, sizeof(msg));
    return js_error(vm, "Error", msg);
}
static JsVal nat_enc_uri(JsVm *vm, JsVal tv, const JsVal *a, u32 ac) {
    (void)tv; if (ac < 1) return js_str_c(vm, "");
    static const char hx[] = "0123456789ABCDEF";
    char s[512]; usize sl = js_val_to_cstr(vm, a[0], s, sizeof(s));
    usize p = 0;
    for (usize i = 0; i < sl && p + 4 < sizeof(vm->scratch_b); i++) {
        u8 c = (u8)s[i];
        if (web_isalnum((char)c) || c == '-' || c == '_' || c == '.' || c == '~') vm->scratch_b[p++] = (char)c;
        else { vm->scratch_b[p++] = '%'; vm->scratch_b[p++] = hx[c >> 4]; vm->scratch_b[p++] = hx[c & 15]; }
    }
    return js_str_make(vm, vm->scratch_b, p);
}
static JsVal nat_btoa(JsVm *vm, JsVal tv, const JsVal *a, u32 ac) {
    (void)tv; if (ac < 1) return js_str_c(vm, "");
    static const char bt[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    usize l = 0; const char *s = js_str_ptr(vm, a[0], &l);
    usize p = 0;
    for (usize i = 0; i < l && p + 5 < sizeof(vm->scratch_b); i += 3) {
        u32 n = ((u32)(u8)s[i] << 16) | (i + 1 < l ? ((u32)(u8)s[i + 1] << 8) : 0) | (i + 2 < l ? (u32)(u8)s[i + 2] : 0);
        vm->scratch_b[p++] = bt[(n >> 18) & 63];
        vm->scratch_b[p++] = bt[(n >> 12) & 63];
        vm->scratch_b[p++] = (i + 1 < l) ? bt[(n >> 6) & 63] : '=';
        vm->scratch_b[p++] = (i + 2 < l) ? bt[n & 63] : '=';
    }
    return js_str_make(vm, vm->scratch_b, p);
}
static JsVal nat_atob(JsVm *vm, JsVal tv, const JsVal *a, u32 ac) {
    (void)tv; if (ac < 1) return js_str_c(vm, "");
    usize l = 0; const char *s = js_str_ptr(vm, a[0], &l);
    usize p = 0; u32 buf = 0; int bits = 0;
    for (usize i = 0; i < l && p + 1 < sizeof(vm->scratch_b); i++) {
        char c = s[i]; if (c == '=') break;
        i32 v = -1;
        if (c >= 'A' && c <= 'Z') v = c - 'A';
        else if (c >= 'a' && c <= 'z') v = c - 'a' + 26;
        else if (c >= '0' && c <= '9') v = c - '0' + 52;
        else if (c == '+') v = 62; else if (c == '/') v = 63;
        if (v < 0) continue;
        buf = (buf << 6) | (u32)v; bits += 6;
        if (bits >= 8) { bits -= 8; vm->scratch_b[p++] = (char)((buf >> bits) & 0xFFU); }
    }
    return js_str_make(vm, vm->scratch_b, p);
}

/* ==================== VM Lifecycle & Entry Points ==================== */

void js_vm_reset(JsVm *vm) {
    WebEngine *eng = vm->eng;
    WebSecurity *sec = vm->sec;
    JsHostCallbacks host;
    web_memcpy(&host, &vm->host, sizeof(host));
    web_zero(vm, sizeof(*vm));
    vm->eng = eng;
    vm->sec = sec;
    web_memcpy(&vm->host, &host, sizeof(host));
    vm->step_budget = JS_DEFAULT_BUDGET;
    vm->str_used = 1;
    vm->next_timer_id = 1;
    vm->cur_event_obj = -1;

    vm->global_env = js_env_new(vm, -1);
    vm->global_obj = js_obj_new(vm, JS_OBJ_PLAIN);

    /* Built-ins */
    vm->math_obj = js_obj_new(vm, JS_OBJ_MATH);
    js_obj_set_c(vm, vm->math_obj, "PI", js_num_bits(0x400921FB54442D18ULL));
    js_obj_set_c(vm, vm->math_obj, "E", js_num_bits(0x4005BF0A8B145769ULL));
    js_obj_set_c(vm, vm->math_obj, "abs", js_native_reg(vm, nat_math_abs));
    js_obj_set_c(vm, vm->math_obj, "floor", js_native_reg(vm, nat_math_floor));
    js_obj_set_c(vm, vm->math_obj, "ceil", js_native_reg(vm, nat_math_ceil));
    js_obj_set_c(vm, vm->math_obj, "round", js_native_reg(vm, nat_math_round));
    js_obj_set_c(vm, vm->math_obj, "sqrt", js_native_reg(vm, nat_math_sqrt));
    js_obj_set_c(vm, vm->math_obj, "sin", js_native_reg(vm, nat_math_sin));
    js_obj_set_c(vm, vm->math_obj, "cos", js_native_reg(vm, nat_math_cos));
    js_obj_set_c(vm, vm->math_obj, "min", js_native_reg(vm, nat_math_min));
    js_obj_set_c(vm, vm->math_obj, "max", js_native_reg(vm, nat_math_max));
    js_obj_set_c(vm, vm->math_obj, "pow", js_native_reg(vm, nat_math_pow));
    js_obj_set_c(vm, vm->math_obj, "random", js_native_reg(vm, nat_math_random));
    js_env_def_c(vm, vm->global_env, "Math", (JsVal){ JS_OBJ, 0, 0, 0, (u64)(u32)vm->math_obj });

    vm->json_obj = js_obj_new(vm, JS_OBJ_JSON);
    js_obj_set_c(vm, vm->json_obj, "parse", js_native_reg(vm, nat_json_parse));
    js_obj_set_c(vm, vm->json_obj, "stringify", js_native_reg(vm, nat_json_stringify));
    js_env_def_c(vm, vm->global_env, "JSON", (JsVal){ JS_OBJ, 0, 0, 0, (u64)(u32)vm->json_obj });

    i32 obj_ns = js_obj_new(vm, JS_OBJ_PLAIN);
    js_obj_set_c(vm, obj_ns, "keys", js_native_reg(vm, nat_obj_keys));
    js_obj_set_c(vm, obj_ns, "values", js_native_reg(vm, nat_obj_values));
    js_env_def_c(vm, vm->global_env, "Object", (JsVal){ JS_OBJ, 0, 0, 0, (u64)(u32)obj_ns });

    i32 arr_ns = js_obj_new(vm, JS_OBJ_PLAIN);
    js_obj_set_c(vm, arr_ns, "isArray", js_native_reg(vm, nat_arr_isarray));
    js_env_def_c(vm, vm->global_env, "Array", (JsVal){ JS_OBJ, 0, 0, 0, (u64)(u32)arr_ns });

    i32 prom_ns = js_obj_new(vm, JS_OBJ_PLAIN);
    js_obj_set_c(vm, prom_ns, "resolve", js_native_reg(vm, nat_promise_resolve));
    js_obj_set_c(vm, prom_ns, "reject", js_native_reg(vm, nat_promise_reject));
    js_env_def_c(vm, vm->global_env, "Promise", (JsVal){ JS_OBJ, 0, 0, 0, (u64)(u32)prom_ns });

    i32 date_ns = js_obj_new(vm, JS_OBJ_PLAIN);
    js_obj_set_c(vm, date_ns, "now", js_native_reg(vm, nat_date_now));
    js_env_def_c(vm, vm->global_env, "Date", (JsVal){ JS_OBJ, 0, 0, 0, (u64)(u32)date_ns });

    js_env_def_c(vm, vm->global_env, "Number", js_native_reg(vm, nat_number_fn));
    js_env_def_c(vm, vm->global_env, "String", js_native_reg(vm, nat_string_fn));
    js_env_def_c(vm, vm->global_env, "Boolean", js_native_reg(vm, nat_boolean_fn));
    js_env_def_c(vm, vm->global_env, "Map", js_native_reg(vm, nat_map_ctor));
    js_env_def_c(vm, vm->global_env, "Set", js_native_reg(vm, nat_set_ctor));
    js_env_def_c(vm, vm->global_env, "Error", js_native_reg(vm, nat_error_ctor));
    js_env_def_c(vm, vm->global_env, "TypeError", js_native_reg(vm, nat_error_ctor));
    js_env_def_c(vm, vm->global_env, "RangeError", js_native_reg(vm, nat_error_ctor));
    js_env_def_c(vm, vm->global_env, "ReferenceError", js_native_reg(vm, nat_error_ctor));
    js_env_def_c(vm, vm->global_env, "SyntaxError", js_native_reg(vm, nat_error_ctor));
    js_env_def_c(vm, vm->global_env, "parseInt", js_native_reg(vm, nat_parse_int));
    js_env_def_c(vm, vm->global_env, "parseFloat", js_native_reg(vm, nat_parse_float));
    js_env_def_c(vm, vm->global_env, "isNaN", js_native_reg(vm, nat_isnan));
    js_env_def_c(vm, vm->global_env, "isFinite", js_native_reg(vm, nat_isfinite));
    js_env_def_c(vm, vm->global_env, "encodeURIComponent", js_native_reg(vm, nat_enc_uri));
    js_env_def_c(vm, vm->global_env, "btoa", js_native_reg(vm, nat_btoa));
    js_env_def_c(vm, vm->global_env, "atob", js_native_reg(vm, nat_atob));
    js_env_def_c(vm, vm->global_env, "eval", js_native_reg(vm, nat_eval_fn));
    js_env_def_c(vm, vm->global_env, "NaN", js_num_bits(F64_QNAN));
    js_env_def_c(vm, vm->global_env, "Infinity", js_num_bits(F64_INF_POS));

    js_dom_install(vm);
}

void js_vm_init(JsVm *vm, WebEngine *eng, WebSecurity *sec, const JsHostCallbacks *host) {
    web_zero(vm, sizeof(*vm));
    vm->eng = eng;
    vm->sec = sec;
    if (host) web_memcpy(&vm->host, host, sizeof(*host));
    js_vm_reset(vm);
}

JsVal js_vm_eval(JsVm *vm, const char *code, usize len, const char *source_name) {
    (void)source_name;
    if (!vm || !code || len == 0) return js_undef();
    vm->src = code;
    vm->src_len = len;
    vm->pos = 0;
    vm->tok = JT_EOF;
    vm->throwing = false;
    vm->returning = false;
    vm->breaking = false;
    vm->continuing = false;
    vm->timed_out = false;
    vm->steps_used = 0;
    vm->err_msg[0] = 0;

    js_lex_next(vm);
    JsVal last = js_undef();
    JsVal win = js_dom_val(-2);
    while (!vm->throwing && vm->tok != JT_EOF) {
        usize before = vm->pos;
        u8 bt = vm->tok;
        i16 st = parse_stmt(vm);
        while (st >= 0 && !vm->throwing) {
            last = eval_node(vm, st, vm->global_env, win);
            st = vm->ast[st].next;
        }
        if (vm->pos == before && vm->tok == bt && !vm->throwing) js_lex_next(vm);
    }
    if (vm->throwing && vm->sec && vm->err_msg[0]) {
        web_sec_console_add(vm->sec, WEB_CON_ERROR, vm->err_msg);
    }
    return vm->throwing ? js_undef() : last;
}
