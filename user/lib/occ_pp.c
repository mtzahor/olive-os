#include "occ_internal.h"

/* Fast C11 / C23 / C2y Preprocessor, Built-in Headers & O(1) Hashed Lexer.
 * Pure integer C11 — ZERO float/double types or SSE/x87 instructions. */

static char g_inc_buf[4][PSH_IO_CAP];

/* ==================== Diagnostics & Hashing ==================== */

void occ_fail(const char *msg, u32 line) {
    if (g_occ.failed) return;
    g_occ.failed = true;
    g_occ.err[0] = 0;
    if (g_occ.cur_file[0]) {
        psh_cat_lim(g_occ.err, g_occ.cur_file, sizeof(g_occ.err));
        psh_cat_lim(g_occ.err, ":", sizeof(g_occ.err));
    }
    if (line > 0) {
        char nb[16];
        psh_fmt_u64(nb, sizeof(nb), line);
        psh_cat_lim(g_occ.err, nb, sizeof(g_occ.err));
        psh_cat_lim(g_occ.err, ": ", sizeof(g_occ.err));
    }
    psh_cat_lim(g_occ.err, msg ? msg : "compile error", sizeof(g_occ.err));
}

void occ_warn(const char *msg, u32 line) {
    g_occ.warnings++;
    if (g_occ.opts.warn_err) occ_fail(msg, line);
}

u32 occ_fnv1a(const char *s, usize len) {
    u32 h = 2166136261U;
    for (usize i = 0; i < len; i++) {
        h ^= (u32)(u8)s[i];
        h *= 16777619U;
    }
    return h;
}

static bool pp_is_id_start(char c) {
    return psh_isalpha(c) || c == '_' || c == '$';
}

static bool pp_is_id_char(char c) {
    return psh_isalnum(c) || c == '_' || c == '$';
}

static bool pp_is_hex(char c) {
    return psh_isxdigit(c);
}

static u32 pp_hex_val(char c) {
    if (c >= '0' && c <= '9') return (u32)(c - '0');
    if (c >= 'a' && c <= 'f') return (u32)(c - 'a' + 10);
    if (c >= 'A' && c <= 'F') return (u32)(c - 'A' + 10);
    return 99U;
}

/* ==================== Pure-Integer IEEE-754 Float/Double Conversion ==================== */

typedef struct { u64 hi; u64 lo; } U128;

static U128 mul64x64(u64 a, u64 b) {
    u64 a0 = a & 0xFFFFFFFFULL, a1 = a >> 32;
    u64 b0 = b & 0xFFFFFFFFULL, b1 = b >> 32;
    u64 p00 = a0 * b0;
    u64 p01 = a0 * b1;
    u64 p10 = a1 * b0;
    u64 p11 = a1 * b1;
    u64 mid = (p00 >> 32) + (p01 & 0xFFFFFFFFULL) + (p10 & 0xFFFFFFFFULL);
    U128 r;
    r.lo = (p00 & 0xFFFFFFFFULL) | (mid << 32);
    r.hi = p11 + (p01 >> 32) + (p10 >> 32) + (mid >> 32);
    return r;
}

typedef struct {
    u64  hi;
    u64  lo;
    i32  exp2;   /* value = (hi*2^64 + lo) * 2^exp2 */
    bool sticky;
} BigFp;

static void bfp_norm(BigFp *x) {
    if (x->hi == 0 && x->lo == 0) { x->exp2 = 0; return; }
    if (x->hi == 0) { x->hi = x->lo; x->lo = 0; x->exp2 -= 64; }
    while ((x->hi & (1ULL << 63)) == 0) {
        x->hi = (x->hi << 1) | (x->lo >> 63);
        x->lo <<= 1;
        x->exp2--;
    }
}

static void bfp_mul(BigFp *a, const BigFp *b) {
    if ((a->hi == 0 && a->lo == 0) || (b->hi == 0 && b->lo == 0)) {
        a->hi = 0; a->lo = 0; a->exp2 = 0; a->sticky = false;
        return;
    }
    U128 hh = mul64x64(a->hi, b->hi);
    U128 hl = mul64x64(a->hi, b->lo);
    U128 lh = mul64x64(a->lo, b->hi);
    u64 mid_lo = (hl.hi) + (lh.hi);
    u64 carry1 = (mid_lo < hl.hi) ? 1ULL : 0ULL;
    u64 drop = hl.lo | lh.lo;
    if (a->lo != 0 && b->lo != 0) drop |= 1ULL;
    u64 new_lo = hh.lo + mid_lo;
    u64 carry2 = (new_lo < hh.lo) ? 1ULL : 0ULL;
    u64 new_hi = hh.hi + carry1 + carry2;
    a->hi = new_hi;
    a->lo = new_lo;
    a->exp2 = a->exp2 + b->exp2 + 128;
    a->sticky = a->sticky || b->sticky || (drop != 0);
    bfp_norm(a);
}

static void bfp_div_by_pow10(BigFp *a, i32 p10) {
    /* Multiply by high-precision reciprocal of 10^p10 using repeated 10^k */
    while (p10 >= 16) {
        /* 1/10^16 = 0.0000000000000001 ≈ 0xE69594BEC44DE15B_4C2EBE687989A9B4 * 2^-181 */
        BigFp inv = { 0xE69594BEC44DE15BULL, 0x4C2EBE687989A9B4ULL, -181, true };
        bfp_mul(a, &inv);
        p10 -= 16;
    }
    while (p10 >= 4) {
        /* 1/10^4 ≈ 0xD1B71758E219652B_D3C36113404EA4A9 * 2^-141 */
        BigFp inv = { 0xD1B71758E219652BULL, 0xD3C36113404EA4A9ULL, -141, true };
        bfp_mul(a, &inv);
        p10 -= 4;
    }
    while (p10 > 0) {
        /* 1/10 ≈ 0xCCCCCCCCCCCCCCCC_CCCCCCCCCCCCCCCD * 2^-131 */
        BigFp inv = { 0xCCCCCCCCCCCCCCCCULL, 0xCCCCCCCCCCCCCCCDULL, -131, true };
        bfp_mul(a, &inv);
        p10--;
    }
}

static void bfp_mul_pow10(BigFp *a, i32 p10) {
    static const struct { u64 hi; u64 lo; i32 e; } p10_tab[] = {
        /* 10^1, 10^2, 10^4, 10^8, 10^16 */
        { 0xA000000000000000ULL, 0ULL, -124 },
        { 0xC800000000000000ULL, 0ULL, -121 },
        { 0x9C40000000000000ULL, 0ULL, -114 },
        { 0xBEBC200000000000ULL, 0ULL, -101 },
        { 0x8E1BC9BF04000000ULL, 0ULL, -74  },
    };
    while (p10 >= 16) {
        BigFp f = { p10_tab[4].hi, p10_tab[4].lo, p10_tab[4].e, false };
        bfp_mul(a, &f);
        p10 -= 16;
    }
    if (p10 & 8) { BigFp f = { p10_tab[3].hi, 0, p10_tab[3].e, false }; bfp_mul(a, &f); }
    if (p10 & 4) { BigFp f = { p10_tab[2].hi, 0, p10_tab[2].e, false }; bfp_mul(a, &f); }
    if (p10 & 2) { BigFp f = { p10_tab[1].hi, 0, p10_tab[1].e, false }; bfp_mul(a, &f); }
    if (p10 & 1) { BigFp f = { p10_tab[0].hi, 0, p10_tab[0].e, false }; bfp_mul(a, &f); }
}

static u64 bfp_to_f64_bits(BigFp x) {
    if (x.hi == 0 && x.lo == 0) return 0ULL;
    bfp_norm(&x);
    /* value = x.hi * 2^(x.exp2 + 64) + x.lo * 2^x.exp2; top bit is at 2^(x.exp2 + 127) */
    i32 bexp = x.exp2 + 127 + 1023;
    if (bexp >= 2047) return 0x7FF0000000000000ULL; /* +Inf */
    if (bexp <= 0) {
        /* Subnormal or underflow */
        i32 shift = 11 + (1 - bexp);
        if (shift >= 65) return 0ULL;
        u64 sig = (shift == 64) ? 0ULL : (x.hi >> shift);
        u64 rem_mask = (shift >= 64) ? ~0ULL : ((1ULL << shift) - 1ULL);
        u64 rem = x.hi & rem_mask;
        bool half = (shift > 0 && shift <= 64) ? ((x.hi & (1ULL << (shift - 1))) != 0) : false;
        bool rest = (x.lo != 0) || x.sticky || (shift > 1 && (rem & ((1ULL << (shift - 1)) - 1ULL)) != 0);
        if (half && (rest || (sig & 1ULL))) sig++;
        return sig;
    }
    /* Normal: 53 bits in top of x.hi -> shift right by 11 */
    u64 sig = x.hi >> 11;
    u64 rem = x.hi & ((1ULL << 11) - 1ULL);
    bool half = (rem & (1ULL << 10)) != 0;
    bool rest = ((rem & ((1ULL << 10) - 1ULL)) != 0) || (x.lo != 0) || x.sticky;
    if (half && (rest || (sig & 1ULL))) {
        sig++;
        if (sig == (1ULL << 53)) {
            sig >>= 1;
            bexp++;
            if (bexp >= 2047) return 0x7FF0000000000000ULL;
        }
    }
    return ((u64)bexp << 52) | (sig & ((1ULL << 52) - 1ULL));
}

bool occ_parse_f64_bits(const char *s, usize len, u64 *out_bits) {
    if (!s || len == 0 || !out_bits) return false;
    usize i = 0;
    bool is_hex = (len >= 2 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X'));
    if (is_hex) {
        i = 2;
        u64 mant = 0;
        u32 sig_bits = 0;
        bool seen_dot = false;
        bool sticky = false;
        i32 frac_bits = 0;
        while (i < len) {
            char c = s[i];
            if (c == '\'') { i++; continue; }
            if (c == '.' && !seen_dot) { seen_dot = true; i++; continue; }
            if (!pp_is_hex(c)) break;
            u32 d = pp_hex_val(c);
            for (int b = 3; b >= 0; b--) {
                u32 bit = (d >> b) & 1U;
                if (sig_bits == 0 && bit == 0) {
                    if (seen_dot) frac_bits++;
                } else if (sig_bits < 63) {
                    mant = (mant << 1) | bit;
                    sig_bits++;
                    if (seen_dot) frac_bits++;
                } else {
                    if (bit) sticky = true;
                    if (!seen_dot) frac_bits--;
                }
            }
            i++;
        }
        i32 bexp = -frac_bits;
        if (i < len && (s[i] == 'p' || s[i] == 'P')) {
            i++;
            bool neg = false;
            if (i < len && (s[i] == '+' || s[i] == '-')) { neg = (s[i] == '-'); i++; }
            i32 ev = 0;
            while (i < len && (psh_isdigit(s[i]) || s[i] == '\'')) {
                if (s[i] != '\'' && ev < 10000) ev = ev * 10 + (s[i] - '0');
                i++;
            }
            bexp += neg ? -ev : ev;
        }
        if (mant == 0) { *out_bits = 0ULL; return true; }
        BigFp fp = { 0, mant, bexp, sticky };
        bfp_norm(&fp);
        *out_bits = bfp_to_f64_bits(fp);
        return true;
    }

    /* Decimal float */
    u64 mant = 0;
    u32 ndig = 0;
    bool seen_dot = false;
    bool sticky = false;
    i32 dec_exp = 0;
    while (i < len) {
        char c = s[i];
        if (c == '\'') { i++; continue; }
        if (c == '.' && !seen_dot) { seen_dot = true; i++; continue; }
        if (!psh_isdigit(c)) break;
        u32 d = (u32)(c - '0');
        if (ndig == 0 && d == 0) {
            if (seen_dot) dec_exp--;
        } else if (ndig < 19) {
            mant = mant * 10ULL + d;
            ndig++;
            if (seen_dot) dec_exp--;
        } else {
            if (d != 0) sticky = true;
            if (!seen_dot) dec_exp++;
        }
        i++;
    }
    if (i < len && (s[i] == 'e' || s[i] == 'E')) {
        i++;
        bool neg = false;
        if (i < len && (s[i] == '+' || s[i] == '-')) { neg = (s[i] == '-'); i++; }
        i32 ev = 0;
        while (i < len && (psh_isdigit(s[i]) || s[i] == '\'')) {
            if (s[i] != '\'' && ev < 1000) ev = ev * 10 + (s[i] - '0');
            i++;
        }
        dec_exp += neg ? -ev : ev;
    }
    if (mant == 0) { *out_bits = 0ULL; return true; }
    if (dec_exp > 320) { *out_bits = 0x7FF0000000000000ULL; return true; }
    if (dec_exp < -350) { *out_bits = 0ULL; return true; }
    BigFp fp = { 0, mant, 0, sticky };
    bfp_norm(&fp);
    if (dec_exp > 0) bfp_mul_pow10(&fp, dec_exp);
    else if (dec_exp < 0) bfp_div_by_pow10(&fp, -dec_exp);
    *out_bits = bfp_to_f64_bits(fp);
    return true;
}

u32 occ_f64_to_f32_bits(u64 d) {
    u32 sign = (u32)(d >> 63);
    i32 exp = (i32)((d >> 52) & 0x7FFULL);
    u64 frac = d & ((1ULL << 52) - 1ULL);
    if (exp == 0x7FF) {
        if (frac != 0) return (sign << 31) | 0x7FC00000U; /* canonical qNaN */
        return (sign << 31) | 0x7F800000U; /* Inf */
    }
    if (exp == 0 && frac == 0) return sign << 31;
    i32 fexp = exp - 1023 + 127;
    if (fexp >= 255) return (sign << 31) | 0x7F800000U;
    if (fexp <= 0) {
        /* Subnormal */
        u64 mant = (1ULL << 52) | frac;
        i32 shift = 29 + (1 - fexp);
        if (shift >= 54) return sign << 31;
        u32 sig = (u32)(mant >> shift);
        u64 rem = mant & ((1ULL << shift) - 1ULL);
        u64 half = 1ULL << (shift - 1);
        if (rem > half || (rem == half && (sig & 1U))) sig++;
        return (sign << 31) | sig;
    }
    u32 sig = (u32)(frac >> 29);
    u64 rem = frac & ((1ULL << 29) - 1ULL);
    u64 half = 1ULL << 28;
    if (rem > half || (rem == half && (sig & 1U))) {
        sig++;
        if (sig == (1U << 23)) {
            sig = 0;
            fexp++;
            if (fexp >= 255) return (sign << 31) | 0x7F800000U;
        }
    }
    return (sign << 31) | ((u32)fexp << 23) | sig;
}

/* ==================== Built-in Standard Headers ==================== */

typedef struct {
    const char *name;
    const char *body;
} OccBuiltinHdr;

static const OccBuiltinHdr g_std_headers[] = {
    { "stdio.h",
      "typedef unsigned long size_t;\n"
      "typedef long ssize_t;\n"
      "typedef void FILE;\n"
      "#define NULL nullptr\n"
      "#define EOF (-1)\n"
      "#define stdout ((FILE*)1)\n"
      "#define stderr ((FILE*)2)\n"
      "int printf(const char *fmt, ...);\n"
      "int fprintf(FILE *fp, const char *fmt, ...);\n"
      "int sprintf(char *buf, const char *fmt, ...);\n"
      "int snprintf(char *buf, size_t n, const char *fmt, ...);\n"
      "int puts(const char *s);\n"
      "int putchar(int c);\n"
      "void write_stdout(const char *buf, size_t len);\n"
    },
    { "stdlib.h",
      "typedef unsigned long size_t;\n"
      "#define NULL nullptr\n"
      "#define EXIT_SUCCESS 0\n"
      "#define EXIT_FAILURE 1\n"
      "#define RAND_MAX 2147483647\n"
      "void *malloc(size_t n);\n"
      "void *calloc(size_t nmemb, size_t sz);\n"
      "void *realloc(void *p, size_t n);\n"
      "void free(void *p);\n"
      "void exit(int code);\n"
      "void _Exit(int code);\n"
      "void abort(void);\n"
      "int atoi(const char *s);\n"
      "long atol(const char *s);\n"
      "long strtol(const char *s, char **endp, int base);\n"
      "unsigned long strtoul(const char *s, char **endp, int base);\n"
      "double strtod(const char *s, char **endp);\n"
      "int abs(int x);\n"
      "long labs(long x);\n"
      "long llabs(long x);\n"
      "void qsort(void *base, size_t nmemb, size_t size, int (*cmp)(const void*, const void*));\n"
      "void *bsearch(const void *key, const void *base, size_t nmemb, size_t size, int (*cmp)(const void*, const void*));\n"
      "int rand(void);\n"
      "void srand(unsigned int seed);\n"
    },
    { "string.h",
      "typedef unsigned long size_t;\n"
      "#define NULL nullptr\n"
      "size_t strlen(const char *s);\n"
      "size_t strnlen(const char *s, size_t max);\n"
      "int strcmp(const char *a, const char *b);\n"
      "int strncmp(const char *a, const char *b, size_t n);\n"
      "char *strcpy(char *dst, const char *src);\n"
      "char *strncpy(char *dst, const char *src, size_t n);\n"
      "char *strcat(char *dst, const char *src);\n"
      "char *strncat(char *dst, const char *src, size_t n);\n"
      "char *strchr(const char *s, int c);\n"
      "char *strrchr(const char *s, int c);\n"
      "char *strstr(const char *h, const char *n);\n"
      "char *strdup(const char *s);\n"
      "char *strndup(const char *s, size_t n);\n"
      "void *memcpy(void *dst, const void *src, size_t n);\n"
      "void *memmove(void *dst, const void *src, size_t n);\n"
      "void *memset(void *dst, int v, size_t n);\n"
      "void *memset_explicit(void *dst, int v, size_t n);\n"
      "int memcmp(const void *a, const void *b, size_t n);\n"
      "void *memchr(const void *s, int c, size_t n);\n"
      "void *memccpy(void *dst, const void *src, int c, size_t n);\n"
    },
    { "stdint.h",
      "typedef signed char int8_t;\n"
      "typedef short int16_t;\n"
      "typedef int int32_t;\n"
      "typedef long int64_t;\n"
      "typedef unsigned char uint8_t;\n"
      "typedef unsigned short uint16_t;\n"
      "typedef unsigned int uint32_t;\n"
      "typedef unsigned long uint64_t;\n"
      "typedef long intptr_t;\n"
      "typedef unsigned long uintptr_t;\n"
      "typedef long ptrdiff_t;\n"
      "typedef long intmax_t;\n"
      "typedef unsigned long uintmax_t;\n"
      "#define INT8_MIN (-128)\n"
      "#define INT8_MAX 127\n"
      "#define UINT8_MAX 255U\n"
      "#define INT16_MIN (-32768)\n"
      "#define INT16_MAX 32767\n"
      "#define UINT16_MAX 65535U\n"
      "#define INT32_MIN (-2147483647 - 1)\n"
      "#define INT32_MAX 2147483647\n"
      "#define UINT32_MAX 4294967295U\n"
      "#define INT64_MAX 9223372036854775807L\n"
      "#define INT64_MIN (-9223372036854775807L - 1L)\n"
      "#define UINT64_MAX 18446744073709551615UL\n"
    },
    { "stdbool.h",
      "#define __bool_true_false_are_defined 1\n"
      "#if __STDC_VERSION__ < 202311L\n"
      "#define bool _Bool\n"
      "#define true 1\n"
      "#define false 0\n"
      "#endif\n"
    },
    { "stddef.h",
      "typedef unsigned long size_t;\n"
      "typedef long ptrdiff_t;\n"
      "typedef int wchar_t;\n"
      "typedef typeof(nullptr) nullptr_t;\n"
      "#define NULL nullptr\n"
      "#define unreachable() do {} while (0)\n"
    },
    { "stdarg.h",
      "typedef struct { unsigned int gp_off; unsigned int fp_off; void *ovf_arg; void *reg_save; } va_list[1];\n"
    },
    { "stdatomic.h",
      "typedef _Atomic _Bool atomic_bool;\n"
      "typedef _Atomic char atomic_char;\n"
      "typedef _Atomic int atomic_int;\n"
      "typedef _Atomic unsigned int atomic_uint;\n"
      "typedef _Atomic long atomic_long;\n"
      "typedef _Atomic unsigned long atomic_ulong;\n"
      "typedef _Atomic int atomic_flag;\n"
      "enum memory_order { memory_order_relaxed, memory_order_consume, memory_order_acquire, memory_order_release, memory_order_acq_rel, memory_order_seq_cst };\n"
      "#define ATOMIC_FLAG_INIT 0\n"
      "#define ATOMIC_VAR_INIT(v) (v)\n"
    },
    { "stdalign.h",
      "#if __STDC_VERSION__ < 202311L\n"
      "#define alignas _Alignas\n"
      "#define alignof _Alignof\n"
      "#endif\n"
      "#define __alignas_is_defined 1\n"
      "#define __alignof_is_defined 1\n"
    },
    { "stdcountof.h",
      "#define countof _Countof\n"
    },
    { "stddefer.h",
      "#define defer _Defer\n"
    },
    { "stdckdint.h",
      "#define __STDC_VERSION_STDCKDINT_H__ 202311L\n"
    },
    { "stdbit.h",
      "#define __STDC_ENDIAN_LITTLE__ 1234\n"
      "#define __STDC_ENDIAN_BIG__ 4321\n"
      "#define __STDC_ENDIAN_NATIVE__ 1234\n"
      "unsigned int stdc_leading_zeros_ui(unsigned int x);\n"
      "unsigned int stdc_leading_zeros_ul(unsigned long x);\n"
      "unsigned int stdc_trailing_zeros_ui(unsigned int x);\n"
      "unsigned int stdc_trailing_zeros_ul(unsigned long x);\n"
      "unsigned int stdc_count_ones_ui(unsigned int x);\n"
      "unsigned int stdc_count_ones_ul(unsigned long x);\n"
      "_Bool stdc_has_single_bit_ui(unsigned int x);\n"
      "_Bool stdc_has_single_bit_ul(unsigned long x);\n"
      "unsigned int stdc_bit_width_ui(unsigned int x);\n"
      "unsigned int stdc_bit_width_ul(unsigned long x);\n"
      "unsigned long stdc_bit_ceil_ul(unsigned long x);\n"
      "unsigned long stdc_bit_floor_ul(unsigned long x);\n"
      "#define stdc_leading_zeros(x) _Generic((x), unsigned int: stdc_leading_zeros_ui, default: stdc_leading_zeros_ul)(x)\n"
      "#define stdc_trailing_zeros(x) _Generic((x), unsigned int: stdc_trailing_zeros_ui, default: stdc_trailing_zeros_ul)(x)\n"
      "#define stdc_count_ones(x) _Generic((x), unsigned int: stdc_count_ones_ui, default: stdc_count_ones_ul)(x)\n"
      "#define stdc_has_single_bit(x) _Generic((x), unsigned int: stdc_has_single_bit_ui, default: stdc_has_single_bit_ul)(x)\n"
      "#define stdc_bit_width(x) _Generic((x), unsigned int: stdc_bit_width_ui, default: stdc_bit_width_ul)(x)\n"
      "#define stdc_bit_ceil(x) stdc_bit_ceil_ul((unsigned long)(x))\n"
      "#define stdc_bit_floor(x) stdc_bit_floor_ul((unsigned long)(x))\n"
    },
    { "threads.h",
      "typedef long thrd_t;\n"
      "typedef int (*thrd_start_t)(void *);\n"
      "typedef struct { int lock; } mtx_t;\n"
      "typedef struct { int seq; } cnd_t;\n"
      "typedef struct { int state; } once_flag;\n"
      "#define ONCE_FLAG_INIT { 0 }\n"
      "enum { thrd_success = 0, thrd_nomem = 1, thrd_timedout = 2, thrd_busy = 3, thrd_error = 4 };\n"
      "enum { mtx_plain = 0, mtx_recursive = 1, mtx_timed = 2 };\n"
      "int thrd_create(thrd_t *thr, thrd_start_t func, void *arg);\n"
      "int thrd_join(thrd_t thr, int *res);\n"
      "thrd_t thrd_current(void);\n"
      "void thrd_yield(void);\n"
      "int mtx_init(mtx_t *m, int type);\n"
      "int mtx_lock(mtx_t *m);\n"
      "int mtx_trylock(mtx_t *m);\n"
      "int mtx_unlock(mtx_t *m);\n"
      "void mtx_destroy(mtx_t *m);\n"
      "int cnd_init(cnd_t *c);\n"
      "int cnd_signal(cnd_t *c);\n"
      "int cnd_broadcast(cnd_t *c);\n"
      "int cnd_wait(cnd_t *c, mtx_t *m);\n"
      "void cnd_destroy(cnd_t *c);\n"
      "void call_once(once_flag *flag, void (*func)(void));\n"
    },
    { "time.h",
      "typedef long time_t;\n"
      "typedef long clock_t;\n"
      "struct timespec { time_t tv_sec; long tv_nsec; };\n"
      "#define CLOCKS_PER_SEC 1000000L\n"
      "#define TIME_UTC 1\n"
      "time_t time(time_t *t);\n"
      "clock_t clock(void);\n"
      "int timespec_get(struct timespec *ts, int base);\n"
      "unsigned long time_ns(void);\n"
      "void sleep_ms(unsigned long ms);\n"
    },
    { "limits.h",
      "#define CHAR_BIT 8\n"
      "#define SCHAR_MIN (-128)\n"
      "#define SCHAR_MAX 127\n"
      "#define UCHAR_MAX 255\n"
      "#define CHAR_MIN (-128)\n"
      "#define CHAR_MAX 127\n"
      "#define SHRT_MIN (-32768)\n"
      "#define SHRT_MAX 32767\n"
      "#define USHRT_MAX 65535\n"
      "#define INT_MIN (-2147483647 - 1)\n"
      "#define INT_MAX 2147483647\n"
      "#define UINT_MAX 4294967295U\n"
      "#define LONG_MAX 9223372036854775807L\n"
      "#define LONG_MIN (-9223372036854775807L - 1L)\n"
      "#define ULONG_MAX 18446744073709551615UL\n"
    },
    { "float.h",
      "#define FLT_RADIX 2\n"
      "#define FLT_MANT_DIG 24\n"
      "#define DBL_MANT_DIG 53\n"
      "#define FLT_DIG 6\n"
      "#define DBL_DIG 15\n"
      "#define FLT_MIN 1.17549435e-38f\n"
      "#define FLT_MAX 3.40282347e+38f\n"
      "#define DBL_MIN 2.2250738585072014e-308\n"
      "#define DBL_MAX 1.7976931348623157e+308\n"
      "#define FLT_EPSILON 1.19209290e-07f\n"
      "#define DBL_EPSILON 2.2204460492503131e-16\n"
    },
    { "ctype.h",
      "int isalpha(int c);\n"
      "int isdigit(int c);\n"
      "int isalnum(int c);\n"
      "int isxdigit(int c);\n"
      "int isspace(int c);\n"
      "int isupper(int c);\n"
      "int islower(int c);\n"
      "int isprint(int c);\n"
      "int ispunct(int c);\n"
      "int iscntrl(int c);\n"
      "int toupper(int c);\n"
      "int tolower(int c);\n"
    },
    { "math.h",
      "#define M_PI 3.14159265358979323846\n"
      "#define M_E  2.71828182845904523536\n"
      "double sqrt(double x);\n"
      "float sqrtf(float x);\n"
      "double fabs(double x);\n"
      "float fabsf(float x);\n"
      "double floor(double x);\n"
      "double ceil(double x);\n"
      "double trunc(double x);\n"
      "double round(double x);\n"
      "double fmod(double x, double y);\n"
      "double fmin(double x, double y);\n"
      "double fmax(double x, double y);\n"
      "double sin(double x);\n"
      "double cos(double x);\n"
      "double tan(double x);\n"
      "double exp(double x);\n"
      "double log(double x);\n"
      "double pow(double x, double y);\n"
      "int isnan(double x);\n"
      "int isinf(double x);\n"
      "int isfinite(double x);\n"
    },
    { "assert.h",
      "void __occ_assert_fail(const char *expr, const char *file, int line);\n"
      "#ifdef NDEBUG\n"
      "#define assert(e) ((void)0)\n"
      "#else\n"
      "#define assert(e) ((e) ? (void)0 : __occ_assert_fail(#e, __FILE__, __LINE__))\n"
      "#endif\n"
    },
    { "errno.h",
      "extern int errno;\n"
      "#define EDOM 33\n"
      "#define ERANGE 34\n"
      "#define EILSEQ 84\n"
      "#define ENOMEM 12\n"
      "#define EINVAL 22\n"
    },
    { "inttypes.h",
      "#include <stdint.h>\n"
      "#define PRId32 \"d\"\n"
      "#define PRIu32 \"u\"\n"
      "#define PRId64 \"ld\"\n"
      "#define PRIu64 \"lu\"\n"
      "#define PRIx64 \"lx\"\n"
      "#define PRIX64 \"lX\"\n"
    },
    { "iso646.h",
      "#define and &&\n"
      "#define or ||\n"
      "#define not !\n"
      "#define bitand &\n"
      "#define bitor |\n"
      "#define xor ^\n"
      "#define compl ~\n"
      "#define and_eq &=\n"
      "#define or_eq |=\n"
      "#define xor_eq ^=\n"
      "#define not_eq !=\n"
    },
    { "stdnoreturn.h",
      "#if __STDC_VERSION__ < 202311L\n"
      "#define noreturn _Noreturn\n"
      "#endif\n"
    },
    { NULL, NULL }
};

static i32 find_std_header(const char *name) {
    for (i32 i = 0; g_std_headers[i].name != NULL; i++) {
        if (psh_strcmp(g_std_headers[i].name, name) == 0) return i;
    }
    return -1;
}

/* ==================== Macro Hash Table ==================== */

static i32 find_macro_slot(const char *name) {
    u32 mask = OCC_HT_MACRO_SZ - 1U;
    u32 h = occ_fnv1a(name, psh_strlen(name)) & mask;
    for (u32 probe = 0; probe < OCC_HT_MACRO_SZ; probe++) {
        u32 idx = (h + probe) & mask;
        i16 ent = g_occ.macro_ht[idx];
        if (ent == 0) return -1;
        if (ent > 0 && psh_strcmp(g_occ.macros[ent - 1].name, name) == 0) {
            return (i32)(ent - 1);
        }
    }
    return -1;
}

static void macro_ht_put(const char *name, i32 macro_idx) {
    u32 mask = OCC_HT_MACRO_SZ - 1U;
    u32 h = occ_fnv1a(name, psh_strlen(name)) & mask;
    for (u32 probe = 0; probe < OCC_HT_MACRO_SZ; probe++) {
        u32 idx = (h + probe) & mask;
        if (g_occ.macro_ht[idx] <= 0 ||
            psh_strcmp(g_occ.macros[g_occ.macro_ht[idx] - 1].name, name) == 0) {
            g_occ.macro_ht[idx] = (i16)(macro_idx + 1);
            return;
        }
    }
}

void occ_pp_undef(const char *name) {
    u32 mask = OCC_HT_MACRO_SZ - 1U;
    u32 h = occ_fnv1a(name, psh_strlen(name)) & mask;
    for (u32 probe = 0; probe < OCC_HT_MACRO_SZ; probe++) {
        u32 idx = (h + probe) & mask;
        i16 ent = g_occ.macro_ht[idx];
        if (ent == 0) return;
        if (ent > 0 && psh_strcmp(g_occ.macros[ent - 1].name, name) == 0) {
            g_occ.macros[ent - 1].name[0] = 0;
            g_occ.macro_ht[idx] = -1; /* tombstone */
            return;
        }
    }
}

static void macro_define_full(const char *name, i8 nparams, u8 is_var,
                              const char params[OCC_MAX_MACRO_PARAMS][20],
                              const char *body, usize body_len) {
    if (!name || !name[0]) return;
    if (g_occ.macro_pool_pos + body_len + 1 >= OCC_MAX_MACRO_POOL) {
        occ_fail("macro pool overflow", 0);
        return;
    }
    i32 idx = find_macro_slot(name);
    if (idx < 0) {
        if (g_occ.macro_cnt >= OCC_MAX_MACROS) {
            occ_fail("too many macros", 0);
            return;
        }
        idx = (i32)g_occ.macro_cnt++;
    }
    OccMacro *m = &g_occ.macros[idx];
    psh_copy_lim(m->name, name, OCC_NAME_MAX);
    m->body_off = g_occ.macro_pool_pos;
    m->body_len = (u16)body_len;
    m->nparams = nparams;
    m->is_variadic = is_var;
    if (body_len > 0) psh_memcpy(g_occ.macro_pool + m->body_off, body, body_len);
    g_occ.macro_pool[m->body_off + body_len] = 0;
    g_occ.macro_pool_pos += (u32)(body_len + 1);
    for (i32 i = 0; i < nparams && i < (i32)OCC_MAX_MACRO_PARAMS; i++) {
        psh_copy_lim(m->params[i], params[i], 20);
    }
    macro_ht_put(m->name, idx);
}

void occ_pp_define_obj(const char *name, const char *val) {
    const char *v = val ? val : "";
    macro_define_full(name, -1, 0, NULL, v, psh_strlen(v));
}

void occ_pp_init(void) {
    psh_memset(g_occ.macro_ht, 0, sizeof(g_occ.macro_ht));
    g_occ.macro_cnt = 0;
    g_occ.macro_pool_pos = 0;
    g_occ.hdr_included_mask = 0;
    g_occ.once_cnt = 0;
    g_occ.pp_counter = 0;
    g_occ.pp_len = 0;
    g_occ.pp_buf[0] = 0;

    occ_pp_define_obj("__STDC__", "1");
    occ_pp_define_obj("__STDC_HOSTED__", "1");
    if (g_occ.opts.std_ver == OCC_STD_C11) {
        occ_pp_define_obj("__STDC_VERSION__", "201112L");
    } else if (g_occ.opts.std_ver == OCC_STD_C23) {
        occ_pp_define_obj("__STDC_VERSION__", "202311L");
    } else {
        occ_pp_define_obj("__STDC_VERSION__", "202600L");
    }
    occ_pp_define_obj("__OLIVE__", "1");
    occ_pp_define_obj("__OCC__", "1");
    occ_pp_define_obj("__x86_64__", "1");
    occ_pp_define_obj("__LP64__", "1");
    occ_pp_define_obj("__SIZEOF_POINTER__", "8");
    occ_pp_define_obj("__SIZEOF_LONG__", "8");
    occ_pp_define_obj("__SIZEOF_INT__", "4");
    occ_pp_define_obj("__SIZEOF_SHORT__", "2");
    occ_pp_define_obj("__SIZEOF_FLOAT__", "4");
    occ_pp_define_obj("__SIZEOF_DOUBLE__", "8");
    occ_pp_define_obj("__STDC_IEC_559__", "1");
    occ_pp_define_obj("__STDC_NO_COMPLEX__", "1");
    occ_pp_define_obj("__DATE__", "\"Jan 01 2027\"");
    occ_pp_define_obj("__TIME__", "\"00:00:00\"");

    for (u32 i = 0; i < g_occ.opts.define_cnt && i < OCC_MAX_CLI_DEFINES; i++) {
        occ_pp_define_obj(g_occ.opts.defines[i], g_occ.opts.define_vals[i]);
    }
    for (u32 i = 0; i < g_occ.opts.undef_cnt && i < OCC_MAX_CLI_UNDEFS; i++) {
        occ_pp_undef(g_occ.opts.undefs[i]);
    }
}

/* ==================== Output Buffer & VFS Helpers ==================== */

static void pp_put(char c) {
    if (g_occ.pp_len + 1 < OCC_MAX_PP_BUF) {
        g_occ.pp_buf[g_occ.pp_len++] = c;
        g_occ.pp_buf[g_occ.pp_len] = 0;
    } else {
        occ_fail("preprocessor buffer overflow", 0);
    }
}

static void pp_puts(const char *s) {
    if (!s) return;
    while (*s && !g_occ.failed) pp_put(*s++);
}

static void pp_putn(const char *s, usize len) {
    for (usize i = 0; i < len && !g_occ.failed; i++) pp_put(s[i]);
}

static bool pp_resolve_vfs(const char *name, char *out_abs, usize cap) {
    if (!g_occ.sh || !name || !name[0]) return false;
    psh_resolve_path(g_occ.sh, name, out_abs, cap);
    if (g_occ.sh->ops.fs_read && g_occ.sh->ops.fs_read(g_occ.sh->ops.ctx,
            (out_abs[0] == '/') ? out_abs + 1 : out_abs, g_inc_buf[0], 1) >= 0) {
        return true;
    }
    for (u32 i = 0; i < g_occ.opts.incdir_cnt && i < OCC_MAX_CLI_INCDIRS; i++) {
        char cand[PSH_MAX_PATH];
        cand[0] = 0;
        psh_cat_lim(cand, g_occ.opts.incdirs[i], sizeof(cand));
        psh_cat_lim(cand, "/", sizeof(cand));
        psh_cat_lim(cand, name, sizeof(cand));
        psh_resolve_path(g_occ.sh, cand, out_abs, cap);
        if (g_occ.sh->ops.fs_read && g_occ.sh->ops.fs_read(g_occ.sh->ops.ctx,
                (out_abs[0] == '/') ? out_abs + 1 : out_abs, g_inc_buf[0], 1) >= 0) {
            return true;
        }
    }
    return false;
}

static bool pp_is_once(const char *abs_p) {
    for (u32 i = 0; i < g_occ.once_cnt; i++) {
        if (psh_strcmp(g_occ.once_files[i], abs_p) == 0) return true;
    }
    return false;
}

static void pp_mark_once(const char *abs_p) {
    if (pp_is_once(abs_p) || g_occ.once_cnt >= OCC_MAX_ONCE_FILES) return;
    psh_copy_lim(g_occ.once_files[g_occ.once_cnt++], abs_p, 64);
}

/* ==================== #if Constant Expression Evaluator ==================== */

typedef struct {
    const char *s;
    usize       len;
    usize       pos;
    bool        err;
} PpExpr;

static void pe_skip(PpExpr *e) {
    while (e->pos < e->len && (e->s[e->pos] == ' ' || e->s[e->pos] == '\t')) e->pos++;
}

static i64 pe_parse_tern(PpExpr *e);

static i64 pe_parse_int(PpExpr *e) {
    u64 v = 0;
    u32 base = 10;
    if (e->pos + 1 < e->len && e->s[e->pos] == '0') {
        char n = e->s[e->pos + 1];
        if (n == 'x' || n == 'X') { base = 16; e->pos += 2; }
        else if (n == 'b' || n == 'B') { base = 2; e->pos += 2; }
        else if (n == 'o' || n == 'O') { base = 8; e->pos += 2; }
        else if (psh_isdigit(n)) { base = 8; e->pos++; }
    }
    while (e->pos < e->len) {
        char c = e->s[e->pos];
        if (c == '\'') { e->pos++; continue; }
        u32 d = pp_hex_val(c);
        if (d >= base) break;
        v = v * base + d;
        e->pos++;
    }
    while (e->pos < e->len && (e->s[e->pos] == 'u' || e->s[e->pos] == 'U' ||
                               e->s[e->pos] == 'l' || e->s[e->pos] == 'L' ||
                               e->s[e->pos] == 'w' || e->s[e->pos] == 'W' ||
                               e->s[e->pos] == 'b' || e->s[e->pos] == 'B')) e->pos++;
    return (i64)v;
}

static i64 pe_parse_primary(PpExpr *e) {
    pe_skip(e);
    if (e->pos >= e->len) return 0;
    char c = e->s[e->pos];
    if (c == '(') {
        e->pos++;
        i64 v = pe_parse_tern(e);
        pe_skip(e);
        if (e->pos < e->len && e->s[e->pos] == ')') e->pos++;
        return v;
    }
    if (c == '\'') {
        e->pos++;
        i64 ch = 0;
        if (e->pos < e->len) {
            if (e->s[e->pos] == '\\' && e->pos + 1 < e->len) {
                e->pos++;
                char esc = e->s[e->pos++];
                if (esc == 'n') ch = '\n';
                else if (esc == 'r') ch = '\r';
                else if (esc == 't') ch = '\t';
                else if (esc == '0') ch = 0;
                else ch = (u8)esc;
            } else ch = (u8)e->s[e->pos++];
        }
        if (e->pos < e->len && e->s[e->pos] == '\'') e->pos++;
        return ch;
    }
    if (psh_isdigit(c)) return pe_parse_int(e);
    if (pp_is_id_start(c)) {
        usize st = e->pos;
        while (e->pos < e->len && pp_is_id_char(e->s[e->pos])) e->pos++;
        char id[OCC_NAME_MAX];
        usize l = e->pos - st;
        if (l >= sizeof(id)) l = sizeof(id) - 1;
        psh_memcpy(id, e->s + st, l); id[l] = 0;
        if (psh_strcmp(id, "defined") == 0) {
            pe_skip(e);
            bool par = (e->pos < e->len && e->s[e->pos] == '(');
            if (par) { e->pos++; pe_skip(e); }
            usize mst = e->pos;
            while (e->pos < e->len && pp_is_id_char(e->s[e->pos])) e->pos++;
            char mn[OCC_NAME_MAX];
            usize ml = e->pos - mst;
            if (ml >= sizeof(mn)) ml = sizeof(mn) - 1;
            psh_memcpy(mn, e->s + mst, ml); mn[ml] = 0;
            if (par) { pe_skip(e); if (e->pos < e->len && e->s[e->pos] == ')') e->pos++; }
            return find_macro_slot(mn) >= 0 ? 1 : 0;
        }
        if (psh_strcmp(id, "__has_include") == 0) {
            pe_skip(e);
            if (e->pos < e->len && e->s[e->pos] == '(') {
                e->pos++; pe_skip(e);
                char q = (e->pos < e->len) ? e->s[e->pos] : 0;
                char endq = (q == '<') ? '>' : '"';
                if (q == '<' || q == '"') e->pos++;
                char fn[PSH_MAX_PATH]; usize fp = 0;
                while (e->pos < e->len && e->s[e->pos] != endq && e->s[e->pos] != ')') {
                    if (fp + 1 < sizeof(fn)) fn[fp++] = e->s[e->pos];
                    e->pos++;
                }
                fn[fp] = 0;
                if (e->pos < e->len && e->s[e->pos] == endq) e->pos++;
                pe_skip(e);
                if (e->pos < e->len && e->s[e->pos] == ')') e->pos++;
                if (q == '<' && find_std_header(fn) >= 0) return 1;
                char abs_p[PSH_MAX_PATH];
                return pp_resolve_vfs(fn, abs_p, sizeof(abs_p)) ? 1 : 0;
            }
            return 0;
        }
        if (psh_strcmp(id, "__has_c_attribute") == 0) {
            pe_skip(e);
            if (e->pos < e->len && e->s[e->pos] == '(') {
                e->pos++; pe_skip(e);
                char an[40]; usize ap = 0;
                while (e->pos < e->len && e->s[e->pos] != ')' && !psh_isspace(e->s[e->pos])) {
                    if (ap + 1 < sizeof(an)) an[ap++] = e->s[e->pos];
                    e->pos++;
                }
                an[ap] = 0;
                while (e->pos < e->len && e->s[e->pos] != ')') e->pos++;
                if (e->pos < e->len) e->pos++;
                if (psh_strcmp(an, "nodiscard") == 0 || psh_strcmp(an, "maybe_unused") == 0 ||
                    psh_strcmp(an, "deprecated") == 0 || psh_strcmp(an, "fallthrough") == 0 ||
                    psh_strcmp(an, "noreturn") == 0 || psh_strcmp(an, "unsequenced") == 0 ||
                    psh_strcmp(an, "reproducible") == 0) return 202311L;
            }
            return 0;
        }
        if (psh_strcmp(id, "true") == 0) return 1;
        if (psh_strcmp(id, "false") == 0) return 0;
        i32 mi = find_macro_slot(id);
        if (mi >= 0 && g_occ.macros[mi].nparams < 0) {
            PpExpr sub = { g_occ.macro_pool + g_occ.macros[mi].body_off,
                           g_occ.macros[mi].body_len, 0, false };
            if (sub.len == 0) return 0;
            return pe_parse_tern(&sub);
        }
        return 0;
    }
    return 0;
}

static i64 pe_parse_unary(PpExpr *e) {
    pe_skip(e);
    if (e->pos >= e->len) return 0;
    char c = e->s[e->pos];
    if (c == '+') { e->pos++; return pe_parse_unary(e); }
    if (c == '-') { e->pos++; return (i64)(0ULL - (u64)pe_parse_unary(e)); }
    if (c == '~') { e->pos++; return ~pe_parse_unary(e); }
    if (c == '!') { e->pos++; return !pe_parse_unary(e); }
    return pe_parse_primary(e);
}

static i64 pe_parse_mul(PpExpr *e) {
    i64 l = pe_parse_unary(e);
    for (;;) {
        pe_skip(e);
        if (e->pos >= e->len) break;
        char c = e->s[e->pos];
        if (c != '*' && c != '/' && c != '%') break;
        e->pos++;
        i64 r = pe_parse_unary(e);
        if (c == '*') l = (i64)((u64)l * (u64)r);
        else if (r == 0) { e->err = true; l = 0; }
        else if (c == '/') l = (l == (-9223372036854775807LL - 1LL) && r == -1) ? l : (l / r);
        else l = (l == (-9223372036854775807LL - 1LL) && r == -1) ? 0 : (l % r);
    }
    return l;
}

static i64 pe_parse_add(PpExpr *e) {
    i64 l = pe_parse_mul(e);
    for (;;) {
        pe_skip(e);
        if (e->pos >= e->len) break;
        char c = e->s[e->pos];
        if (c != '+' && c != '-') break;
        e->pos++;
        i64 r = pe_parse_mul(e);
        l = (c == '+') ? (i64)((u64)l + (u64)r) : (i64)((u64)l - (u64)r);
    }
    return l;
}

static i64 pe_parse_shift(PpExpr *e) {
    i64 l = pe_parse_add(e);
    for (;;) {
        pe_skip(e);
        if (e->pos + 1 >= e->len) break;
        if (e->s[e->pos] == '<' && e->s[e->pos + 1] == '<') {
            e->pos += 2; i64 r = pe_parse_add(e);
            u32 sh = (u32)(r & 63);
            l = (i64)((u64)l << sh);
        } else if (e->s[e->pos] == '>' && e->s[e->pos + 1] == '>') {
            e->pos += 2; i64 r = pe_parse_add(e);
            u32 sh = (u32)(r & 63);
            l = (i64)((u64)l >> sh);
        } else break;
    }
    return l;
}

static i64 pe_parse_rel(PpExpr *e) {
    i64 l = pe_parse_shift(e);
    for (;;) {
        pe_skip(e);
        if (e->pos >= e->len) break;
        char c = e->s[e->pos];
        if (c == '<' && e->pos + 1 < e->len && e->s[e->pos + 1] == '=') { e->pos += 2; l = (l <= pe_parse_shift(e)); }
        else if (c == '>' && e->pos + 1 < e->len && e->s[e->pos + 1] == '=') { e->pos += 2; l = (l >= pe_parse_shift(e)); }
        else if (c == '<' && (e->pos + 1 >= e->len || e->s[e->pos + 1] != '<')) { e->pos++; l = (l < pe_parse_shift(e)); }
        else if (c == '>' && (e->pos + 1 >= e->len || e->s[e->pos + 1] != '>')) { e->pos++; l = (l > pe_parse_shift(e)); }
        else break;
    }
    return l;
}

static i64 pe_parse_eq(PpExpr *e) {
    i64 l = pe_parse_rel(e);
    for (;;) {
        pe_skip(e);
        if (e->pos + 1 >= e->len) break;
        if (e->s[e->pos] == '=' && e->s[e->pos + 1] == '=') { e->pos += 2; l = (l == pe_parse_rel(e)); }
        else if (e->s[e->pos] == '!' && e->s[e->pos + 1] == '=') { e->pos += 2; l = (l != pe_parse_rel(e)); }
        else break;
    }
    return l;
}

static i64 pe_parse_band(PpExpr *e) {
    i64 l = pe_parse_eq(e);
    for (;;) {
        pe_skip(e);
        if (e->pos < e->len && e->s[e->pos] == '&' && (e->pos + 1 >= e->len || e->s[e->pos + 1] != '&')) {
            e->pos++; l &= pe_parse_eq(e);
        } else break;
    }
    return l;
}

static i64 pe_parse_bxor(PpExpr *e) {
    i64 l = pe_parse_band(e);
    for (;;) {
        pe_skip(e);
        if (e->pos < e->len && e->s[e->pos] == '^') { e->pos++; l ^= pe_parse_band(e); }
        else break;
    }
    return l;
}

static i64 pe_parse_bor(PpExpr *e) {
    i64 l = pe_parse_bxor(e);
    for (;;) {
        pe_skip(e);
        if (e->pos < e->len && e->s[e->pos] == '|' && (e->pos + 1 >= e->len || e->s[e->pos + 1] != '|')) {
            e->pos++; l |= pe_parse_bxor(e);
        } else break;
    }
    return l;
}

static i64 pe_parse_land(PpExpr *e) {
    i64 l = pe_parse_bor(e);
    for (;;) {
        pe_skip(e);
        if (e->pos + 1 < e->len && e->s[e->pos] == '&' && e->s[e->pos + 1] == '&') {
            e->pos += 2; i64 r = pe_parse_bor(e); l = (l != 0 && r != 0);
        } else break;
    }
    return l;
}

static i64 pe_parse_lor(PpExpr *e) {
    i64 l = pe_parse_land(e);
    for (;;) {
        pe_skip(e);
        if (e->pos + 1 < e->len && e->s[e->pos] == '|' && e->s[e->pos + 1] == '|') {
            e->pos += 2; i64 r = pe_parse_land(e); l = (l != 0 || r != 0);
        } else break;
    }
    return l;
}

static i64 pe_parse_tern(PpExpr *e) {
    i64 c = pe_parse_lor(e);
    pe_skip(e);
    if (e->pos < e->len && e->s[e->pos] == '?') {
        e->pos++;
        i64 a = pe_parse_tern(e);
        pe_skip(e);
        if (e->pos < e->len && e->s[e->pos] == ':') e->pos++;
        i64 b = pe_parse_tern(e);
        return c ? a : b;
    }
    return c;
}

static i64 pp_eval_if_expr(const char *s, usize len) {
    PpExpr e = { s, len, 0, false };
    return pe_parse_tern(&e);
}

/* ==================== Macro Expansion (Object + Function-Like + __VA_OPT__) ==================== */

typedef struct {
    i32 hide[16];
    u32 hide_cnt;
    u32 line;
} PpExpandCtx;

static bool pp_is_hidden(const PpExpandCtx *ctx, i32 mi) {
    for (u32 i = 0; i < ctx->hide_cnt; i++) {
        if (ctx->hide[i] == mi) return true;
    }
    return false;
}

static void pp_emit_expanded_text(const char *src, usize len, PpExpandCtx *ctx,
                                  char *out, usize out_cap, usize *out_len);

static void pp_str_append(char *out, usize cap, usize *pos, const char *s, usize n) {
    for (usize i = 0; i < n && *pos + 1 < cap; i++) out[(*pos)++] = s[i];
    if (*pos < cap) out[*pos] = 0;
}

static void pp_expand_fn_macro(const OccMacro *m, i32 mi, const char *src, usize len,
                               usize *pi, PpExpandCtx *ctx,
                               char *out, usize out_cap, usize *out_len) {
    usize i = *pi;
    while (i < len && (src[i] == ' ' || src[i] == '\t')) i++;
    if (i >= len || src[i] != '(') {
        pp_str_append(out, out_cap, out_len, m->name, psh_strlen(m->name));
        return;
    }
    i++;
    /* Parse arguments respecting balanced parens & strings */
    static char args[OCC_MAX_MACRO_PARAMS + 1][256];
    usize arg_len[OCC_MAX_MACRO_PARAMS + 1];
    psh_memset(arg_len, 0, sizeof(arg_len));
    u32 argc = 0;
    i32 pdepth = 0;
    u32 va_idx = (u32)(m->nparams >= 0 ? m->nparams : 0);
    bool has_va_content = false;

    while (i < len) {
        char c = src[i];
        if (c == ')' && pdepth == 0) { i++; break; }
        if (c == ',' && pdepth == 0) {
            if (m->is_variadic && argc >= va_idx) {
                /* Append comma & rest to __VA_ARGS__ */
                if (arg_len[va_idx] + 1 < 255) { args[va_idx][arg_len[va_idx]++] = ','; has_va_content = true; }
                i++; continue;
            }
            argc++;
            i++; continue;
        }
        if (c == '"' || c == '\'') {
            char q = c;
            u32 slot = (m->is_variadic && argc >= va_idx) ? va_idx : argc;
            if (slot <= OCC_MAX_MACRO_PARAMS && arg_len[slot] + 1 < 255) {
                args[slot][arg_len[slot]++] = src[i];
                if (slot == va_idx) has_va_content = true;
            }
            i++;
            while (i < len && src[i] != q) {
                if (src[i] == '\\' && i + 1 < len) {
                    if (slot <= OCC_MAX_MACRO_PARAMS && arg_len[slot] + 1 < 255)
                        args[slot][arg_len[slot]++] = src[i];
                    i++;
                }
                if (i < len && slot <= OCC_MAX_MACRO_PARAMS && arg_len[slot] + 1 < 255)
                    args[slot][arg_len[slot]++] = src[i];
                if (i < len) i++;
            }
            if (i < len) {
                if (slot <= OCC_MAX_MACRO_PARAMS && arg_len[slot] + 1 < 255)
                    args[slot][arg_len[slot]++] = src[i];
                i++;
            }
            continue;
        }
        if (c == '(') pdepth++;
        else if (c == ')') pdepth--;
        u32 slot = (m->is_variadic && argc >= va_idx) ? va_idx : argc;
        if (slot <= OCC_MAX_MACRO_PARAMS && arg_len[slot] + 1 < 255) {
            if (!psh_isspace(c) || arg_len[slot] > 0) {
                args[slot][arg_len[slot]++] = c;
                if (slot == va_idx && !psh_isspace(c)) has_va_content = true;
            }
        }
        i++;
    }
    for (u32 k = 0; k <= OCC_MAX_MACRO_PARAMS; k++) {
        while (arg_len[k] > 0 && psh_isspace(args[k][arg_len[k] - 1])) arg_len[k]--;
        args[k][arg_len[k]] = 0;
    }
    *pi = i;

    /* Substitute body into temp buffer handling #, ##, and __VA_OPT__ */
    const char *body = g_occ.macro_pool + m->body_off;
    usize blen = m->body_len;
    char sub[1024];
    usize sp = 0;
    sub[0] = 0;
    usize bi = 0;
    while (bi < blen) {
        char c = body[bi];
        if (c == '"' || c == '\'') {
            char q = c;
            pp_str_append(sub, sizeof(sub), &sp, &body[bi++], 1);
            while (bi < blen && body[bi] != q) {
                if (body[bi] == '\\' && bi + 1 < blen) pp_str_append(sub, sizeof(sub), &sp, &body[bi++], 1);
                if (bi < blen) pp_str_append(sub, sizeof(sub), &sp, &body[bi++], 1);
            }
            if (bi < blen) pp_str_append(sub, sizeof(sub), &sp, &body[bi++], 1);
            continue;
        }
        /* Token paste ##: trim trailing spaces */
        if (c == '#' && bi + 1 < blen && body[bi + 1] == '#') {
            while (sp > 0 && (sub[sp - 1] == ' ' || sub[sp - 1] == '\t')) sp--;
            sub[sp] = 0;
            bi += 2;
            while (bi < blen && (body[bi] == ' ' || body[bi] == '\t')) bi++;
            continue;
        }
        /* Stringification #param */
        if (c == '#') {
            bi++;
            while (bi < blen && (body[bi] == ' ' || body[bi] == '\t')) bi++;
            usize ps = bi;
            while (bi < blen && pp_is_id_char(body[bi])) bi++;
            char pn[24]; usize pl = bi - ps;
            if (pl >= sizeof(pn)) pl = sizeof(pn) - 1;
            psh_memcpy(pn, body + ps, pl); pn[pl] = 0;
            const char *av = "";
            if (m->is_variadic && psh_strcmp(pn, "__VA_ARGS__") == 0) av = args[va_idx];
            else {
                for (i32 k = 0; k < m->nparams; k++) {
                    if (psh_strcmp(m->params[k], pn) == 0) { av = args[k]; break; }
                }
            }
            pp_str_append(sub, sizeof(sub), &sp, "\"", 1);
            for (const char *p = av; *p; p++) {
                if (*p == '"' || *p == '\\') pp_str_append(sub, sizeof(sub), &sp, "\\", 1);
                pp_str_append(sub, sizeof(sub), &sp, p, 1);
            }
            pp_str_append(sub, sizeof(sub), &sp, "\"", 1);
            continue;
        }
        if (pp_is_id_start(c)) {
            usize id_s = bi;
            while (bi < blen && pp_is_id_char(body[bi])) bi++;
            char id[OCC_NAME_MAX]; usize id_l = bi - id_s;
            if (id_l >= sizeof(id)) id_l = sizeof(id) - 1;
            psh_memcpy(id, body + id_s, id_l); id[id_l] = 0;

            /* C23 __VA_OPT__(...) */
            if (psh_strcmp(id, "__VA_OPT__") == 0) {
                while (bi < blen && (body[bi] == ' ' || body[bi] == '\t')) bi++;
                if (bi < blen && body[bi] == '(') {
                    bi++;
                    usize vs = bi;
                    i32 vd = 0;
                    while (bi < blen) {
                        if (body[bi] == '(') vd++;
                        else if (body[bi] == ')') {
                            if (vd == 0) break;
                            vd--;
                        }
                        bi++;
                    }
                    usize vl = bi - vs;
                    if (bi < blen && body[bi] == ')') bi++;
                    if (has_va_content && vl > 0) {
                        const char *vp = body + vs;
                        usize vi = 0;
                        while (vi < vl) {
                            if (pp_is_id_start(vp[vi])) {
                                usize is2 = vi;
                                while (vi < vl && pp_is_id_char(vp[vi])) vi++;
                                char wid[OCC_NAME_MAX]; usize wl = vi - is2;
                                if (wl >= sizeof(wid)) wl = sizeof(wid) - 1;
                                psh_memcpy(wid, vp + is2, wl); wid[wl] = 0;
                                if (m->is_variadic && psh_strcmp(wid, "__VA_ARGS__") == 0) {
                                    pp_str_append(sub, sizeof(sub), &sp, args[va_idx], arg_len[va_idx]);
                                } else {
                                    bool wm = false;
                                    for (i32 k = 0; k < m->nparams; k++) {
                                        if (psh_strcmp(m->params[k], wid) == 0) {
                                            pp_str_append(sub, sizeof(sub), &sp, args[k], arg_len[k]);
                                            wm = true; break;
                                        }
                                    }
                                    if (!wm) pp_str_append(sub, sizeof(sub), &sp, vp + is2, vi - is2);
                                }
                            } else {
                                pp_str_append(sub, sizeof(sub), &sp, &vp[vi++], 1);
                            }
                        }
                    }
                }
                continue;
            }
            if (m->is_variadic && psh_strcmp(id, "__VA_ARGS__") == 0) {
                pp_str_append(sub, sizeof(sub), &sp, args[va_idx], arg_len[va_idx]);
                continue;
            }
            bool matched = false;
            for (i32 k = 0; k < m->nparams; k++) {
                if (psh_strcmp(m->params[k], id) == 0) {
                    pp_str_append(sub, sizeof(sub), &sp, args[k], arg_len[k]);
                    matched = true;
                    break;
                }
            }
            if (!matched) pp_str_append(sub, sizeof(sub), &sp, id, id_l);
            continue;
        }
        pp_str_append(sub, sizeof(sub), &sp, &body[bi++], 1);
    }

    if (ctx->hide_cnt < 16) {
        ctx->hide[ctx->hide_cnt++] = mi;
        pp_emit_expanded_text(sub, sp, ctx, out, out_cap, out_len);
        ctx->hide_cnt--;
    } else {
        pp_str_append(out, out_cap, out_len, sub, sp);
    }
}

static void pp_emit_expanded_text(const char *src, usize len, PpExpandCtx *ctx,
                                  char *out, usize out_cap, usize *out_len) {
    usize i = 0;
    while (i < len && !g_occ.failed && *out_len + 1 < out_cap) {
        char c = src[i];
        if (c >= '0' && c <= '9') {
            /* Consume numeric literal atom so C23 digit separator '\'' is not parsed as a char literal */
            pp_str_append(out, out_cap, out_len, &src[i++], 1);
            while (i < len && (pp_is_id_char(src[i]) || src[i] == '\'' || src[i] == '.')) {
                pp_str_append(out, out_cap, out_len, &src[i++], 1);
            }
            continue;
        }
        if (c == '"' || c == '\'') {
            char q = c;
            pp_str_append(out, out_cap, out_len, &src[i++], 1);
            while (i < len && src[i] != q) {
                if (src[i] == '\\' && i + 1 < len) pp_str_append(out, out_cap, out_len, &src[i++], 1);
                if (i < len) pp_str_append(out, out_cap, out_len, &src[i++], 1);
            }
            if (i < len) pp_str_append(out, out_cap, out_len, &src[i++], 1);
            continue;
        }
        if (pp_is_id_start(c)) {
            usize st = i;
            while (i < len && pp_is_id_char(src[i])) i++;
            char id[OCC_NAME_MAX]; usize l = i - st;
            if (l >= sizeof(id)) l = sizeof(id) - 1;
            psh_memcpy(id, src + st, l); id[l] = 0;

            if (psh_strcmp(id, "__LINE__") == 0) {
                char nb[16]; psh_fmt_u64(nb, sizeof(nb), ctx->line);
                pp_str_append(out, out_cap, out_len, nb, psh_strlen(nb));
                continue;
            }
            if (psh_strcmp(id, "__COUNTER__") == 0) {
                char nb[16]; psh_fmt_u64(nb, sizeof(nb), g_occ.pp_counter++);
                pp_str_append(out, out_cap, out_len, nb, psh_strlen(nb));
                continue;
            }
            if (psh_strcmp(id, "__FILE__") == 0) {
                pp_str_append(out, out_cap, out_len, "\"", 1);
                pp_str_append(out, out_cap, out_len, g_occ.cur_file, psh_strlen(g_occ.cur_file));
                pp_str_append(out, out_cap, out_len, "\"", 1);
                continue;
            }
            i32 mi = find_macro_slot(id);
            if (mi >= 0 && !pp_is_hidden(ctx, mi)) {
                const OccMacro *m = &g_occ.macros[mi];
                if (m->nparams < 0) {
                    if (ctx->hide_cnt < 16) {
                        ctx->hide[ctx->hide_cnt++] = mi;
                        pp_emit_expanded_text(g_occ.macro_pool + m->body_off,
                                              m->body_len, ctx, out, out_cap, out_len);
                        ctx->hide_cnt--;
                    }
                    continue;
                } else {
                    usize peek = i;
                    while (peek < len && (src[peek] == ' ' || src[peek] == '\t')) peek++;
                    if (peek < len && src[peek] == '(') {
                        pp_expand_fn_macro(m, mi, src, len, &i, ctx, out, out_cap, out_len);
                        continue;
                    }
                }
            }
            pp_str_append(out, out_cap, out_len, src + st, i - st);
            continue;
        }
        pp_str_append(out, out_cap, out_len, &src[i++], 1);
    }
}

/* ==================== Main Preprocessor ==================== */

static void pp_emit_embed(const char *arg, usize arg_len, u32 line) {
    usize i = 0;
    while (i < arg_len && psh_isspace(arg[i])) i++;
    char fn[PSH_MAX_PATH]; usize fp = 0;
    if (i < arg_len && (arg[i] == '"' || arg[i] == '<')) {
        char endq = (arg[i] == '<') ? '>' : '"';
        i++;
        while (i < arg_len && arg[i] != endq && fp + 1 < sizeof(fn)) fn[fp++] = arg[i++];
        if (i < arg_len && arg[i] == endq) i++;
    }
    fn[fp] = 0;
    u32 limit = 4096U;
    /* Optional limit(N) */
    for (usize k = i; k + 6 < arg_len; k++) {
        if (psh_strncmp(arg + k, "limit(", 6) == 0) {
            u32 lv = 0;
            for (usize p = k + 6; p < arg_len && psh_isdigit(arg[p]); p++) lv = lv * 10U + (u32)(arg[p] - '0');
            if (lv < limit) limit = lv;
        }
    }
    char abs_p[PSH_MAX_PATH];
    if (!g_occ.sh || !pp_resolve_vfs(fn, abs_p, sizeof(abs_p))) {
        occ_fail("#embed file not found", line);
        return;
    }
    i64 got = psh_vfs_read(g_occ.sh, abs_p, g_inc_buf[3], sizeof(g_inc_buf[3]));
    if (got < 0) { occ_fail("#embed read failed", line); return; }
    usize cnt = (usize)got;
    if (cnt > limit) cnt = limit;
    for (usize b = 0; b < cnt && !g_occ.failed; b++) {
        if (b > 0) pp_put(',');
        char nb[8]; psh_fmt_u64(nb, sizeof(nb), (u8)g_inc_buf[3][b]);
        pp_puts(nb);
    }
}

void occ_preprocess(const char *src, usize len, const char *filename, u32 inc_depth) {
    if (inc_depth > OCC_MAX_INC_DEPTH) { occ_fail("#include nesting too deep", 0); return; }
    char saved_file[64];
    psh_copy_lim(saved_file, g_occ.cur_file, sizeof(saved_file));
    if (filename && filename[0]) psh_copy_lim(g_occ.cur_file, filename, sizeof(g_occ.cur_file));

    /* Conditional compilation stack: bit0 = parent active, bit1 = this branch active, bit2 = any taken */
    u8 if_stk[OCC_MAX_IF_DEPTH];
    u32 if_sp = 0;
    u32 line = 1;
    usize i = 0;

    while (i < len && !g_occ.failed) {
        bool active = (if_sp == 0) || ((if_stk[if_sp - 1] & 2U) != 0);
        usize line_start = i;
        while (i < len && (src[i] == ' ' || src[i] == '\t')) i++;

        if (i < len && src[i] == '#') {
            i++;
            while (i < len && (src[i] == ' ' || src[i] == '\t')) i++;
            char dir[24]; usize dp = 0;
            while (i < len && pp_is_id_char(src[i]) && dp + 1 < sizeof(dir)) dir[dp++] = src[i++];
            dir[dp] = 0;
            while (i < len && (src[i] == ' ' || src[i] == '\t')) i++;

            /* Collect logical line (handling backslash-newline & stripping comments) */
            char darg[512]; usize ap = 0;
            u32 dir_line = line;
            while (i < len) {
                if (src[i] == '\\' && i + 1 < len && src[i + 1] == '\n') { line++; i += 2; continue; }
                if (src[i] == '\\' && i + 2 < len && src[i + 1] == '\r' && src[i + 2] == '\n') { line++; i += 3; continue; }
                if (src[i] == '/' && i + 1 < len && src[i + 1] == '/') {
                    while (i < len && src[i] != '\n') i++;
                    break;
                }
                if (src[i] == '/' && i + 1 < len && src[i + 1] == '*') {
                    i += 2;
                    while (i + 1 < len && !(src[i] == '*' && src[i + 1] == '/')) {
                        if (src[i] == '\n') line++;
                        i++;
                    }
                    if (i + 1 < len) i += 2;
                    if (ap + 1 < sizeof(darg)) darg[ap++] = ' ';
                    continue;
                }
                if (src[i] == '\n') { line++; i++; break; }
                if (src[i] != '\r' && ap + 1 < sizeof(darg)) darg[ap++] = src[i];
                i++;
            }
            while (ap > 0 && psh_isspace(darg[ap - 1])) ap--;
            darg[ap] = 0;

            /* Conditionals always processed regardless of active flag */
            if (psh_strcmp(dir, "ifdef") == 0 || psh_strcmp(dir, "ifndef") == 0) {
                if (if_sp >= OCC_MAX_IF_DEPTH) { occ_fail("#if nesting too deep", dir_line); break; }
                bool is_ndef = (dir[2] == 'n');
                char mn[OCC_NAME_MAX]; usize mp = 0;
                while (mp < ap && pp_is_id_char(darg[mp]) && mp + 1 < sizeof(mn)) { mn[mp] = darg[mp]; mp++; }
                mn[mp] = 0;
                bool cond = (find_macro_slot(mn) >= 0);
                if (is_ndef) cond = !cond;
                u8 st = active ? 1U : 0U;
                if (active && cond) st |= 6U;
                if_stk[if_sp++] = st;
            } else if (psh_strcmp(dir, "if") == 0) {
                if (if_sp >= OCC_MAX_IF_DEPTH) { occ_fail("#if nesting too deep", dir_line); break; }
                bool cond = active && (pp_eval_if_expr(darg, ap) != 0);
                u8 st = active ? 1U : 0U;
                if (cond) st |= 6U;
                if_stk[if_sp++] = st;
            } else if (psh_strcmp(dir, "elif") == 0) {
                if (if_sp == 0) { occ_fail("unmatched #elif", dir_line); break; }
                u8 *st = &if_stk[if_sp - 1];
                if ((*st & 1U) && !(*st & 4U) && pp_eval_if_expr(darg, ap) != 0) *st |= 6U;
                else *st &= ~2U;
            } else if (psh_strcmp(dir, "elifdef") == 0 || psh_strcmp(dir, "elifndef") == 0) {
                if (if_sp == 0) { occ_fail("unmatched #elifdef", dir_line); break; }
                u8 *st = &if_stk[if_sp - 1];
                bool is_ndef = (dir[4] == 'n');
                char mn[OCC_NAME_MAX]; usize mp = 0;
                while (mp < ap && pp_is_id_char(darg[mp]) && mp + 1 < sizeof(mn)) { mn[mp] = darg[mp]; mp++; }
                mn[mp] = 0;
                bool cond = (find_macro_slot(mn) >= 0);
                if (is_ndef) cond = !cond;
                if ((*st & 1U) && !(*st & 4U) && cond) *st |= 6U;
                else *st &= ~2U;
            } else if (psh_strcmp(dir, "else") == 0) {
                if (if_sp == 0) { occ_fail("unmatched #else", dir_line); break; }
                u8 *st = &if_stk[if_sp - 1];
                if ((*st & 1U) && !(*st & 4U)) *st |= 6U;
                else *st &= ~2U;
            } else if (psh_strcmp(dir, "endif") == 0) {
                if (if_sp == 0) { occ_fail("unmatched #endif", dir_line); break; }
                if_sp--;
            } else if (!active) {
                pp_put('\n');
                continue;
            } else if (psh_strcmp(dir, "define") == 0) {
                usize k = 0;
                char mn[OCC_NAME_MAX]; usize mp = 0;
                while (k < ap && pp_is_id_char(darg[k]) && mp + 1 < sizeof(mn)) mn[mp++] = darg[k++];
                mn[mp] = 0;
                if (k < ap && darg[k] == '(') {
                    /* Function-like macro (no space before '(') */
                    k++;
                    char params[OCC_MAX_MACRO_PARAMS][20];
                    i8 nparams = 0;
                    u8 is_var = 0;
                    while (k < ap) {
                        while (k < ap && psh_isspace(darg[k])) k++;
                        if (k < ap && darg[k] == ')') { k++; break; }
                        if (k + 2 < ap && darg[k] == '.' && darg[k + 1] == '.' && darg[k + 2] == '.') {
                            is_var = 1; k += 3;
                            while (k < ap && darg[k] != ')') k++;
                            if (k < ap) k++;
                            break;
                        }
                        usize ps = k;
                        while (k < ap && pp_is_id_char(darg[k])) k++;
                        if (k == ps) break;
                        if (nparams < (i8)OCC_MAX_MACRO_PARAMS) {
                            usize pl = k - ps;
                            if (pl >= 20) pl = 19;
                            psh_memcpy(params[nparams], darg + ps, pl);
                            params[nparams][pl] = 0;
                            nparams++;
                        }
                        while (k < ap && psh_isspace(darg[k])) k++;
                        if (k < ap && darg[k] == ',') k++;
                        else if (k < ap && darg[k] == ')') { k++; break; }
                        else break;
                    }
                    while (k < ap && psh_isspace(darg[k])) k++;
                    macro_define_full(mn, nparams, is_var, params, darg + k, ap - k);
                } else {
                    while (k < ap && psh_isspace(darg[k])) k++;
                    macro_define_full(mn, -1, 0, NULL, darg + k, ap - k);
                }
            } else if (psh_strcmp(dir, "undef") == 0) {
                char mn[OCC_NAME_MAX]; usize mp = 0;
                while (mp < ap && pp_is_id_char(darg[mp]) && mp + 1 < sizeof(mn)) { mn[mp] = darg[mp]; mp++; }
                mn[mp] = 0;
                occ_pp_undef(mn);
            } else if (psh_strcmp(dir, "include") == 0) {
                if (ap >= 2 && (darg[0] == '<' || darg[0] == '"')) {
                    bool is_sys = (darg[0] == '<');
                    char endq = is_sys ? '>' : '"';
                    char fn[PSH_MAX_PATH]; usize fp = 0;
                    for (usize k = 1; k < ap && darg[k] != endq && fp + 1 < sizeof(fn); k++) fn[fp++] = darg[k];
                    fn[fp] = 0;
                    i32 hi = find_std_header(fn);
                    if (is_sys && hi >= 0) {
                        if ((g_occ.hdr_included_mask & (1U << (u32)hi)) == 0) {
                            g_occ.hdr_included_mask |= (1U << (u32)hi);
                            occ_preprocess(g_std_headers[hi].body,
                                           psh_strlen(g_std_headers[hi].body),
                                           fn, inc_depth + 1);
                        }
                    } else if (!is_sys && inc_depth < 3 && g_occ.sh) {
                        char abs_p[PSH_MAX_PATH];
                        if (pp_resolve_vfs(fn, abs_p, sizeof(abs_p)) && !pp_is_once(abs_p)) {
                            i64 got = psh_vfs_read(g_occ.sh, abs_p, g_inc_buf[inc_depth], sizeof(g_inc_buf[0]));
                            if (got > 0) occ_preprocess(g_inc_buf[inc_depth], (usize)got, fn, inc_depth + 1);
                        } else if (hi >= 0 && (g_occ.hdr_included_mask & (1U << (u32)hi)) == 0) {
                            g_occ.hdr_included_mask |= (1U << (u32)hi);
                            occ_preprocess(g_std_headers[hi].body,
                                           psh_strlen(g_std_headers[hi].body),
                                           fn, inc_depth + 1);
                        }
                    }
                }
            } else if (psh_strcmp(dir, "embed") == 0) {
                pp_emit_embed(darg, ap, dir_line);
            } else if (psh_strcmp(dir, "error") == 0) {
                occ_fail(ap > 0 ? darg : "#error directive", dir_line);
                break;
            } else if (psh_strcmp(dir, "warning") == 0) {
                occ_warn(ap > 0 ? darg : "#warning directive", dir_line);
            } else if (psh_strcmp(dir, "line") == 0) {
                u32 nl = 0;
                usize k = 0;
                while (k < ap && psh_isdigit(darg[k])) { nl = nl * 10U + (u32)(darg[k++] - '0'); }
                if (nl > 0) line = nl;
            } else if (psh_strcmp(dir, "pragma") == 0) {
                if (psh_strcmp(darg, "once") == 0 && filename && filename[0]) {
                    pp_mark_once(filename);
                } else if (psh_strncmp(darg, "pack(", 5) == 0) {
                    const char *pa = darg + 5;
                    while (*pa == ' ') pa++;
                    pp_puts(" __occ_pragma_pack(");
                    if (psh_strncmp(pa, "push", 4) == 0) {
                        pp_puts("-1");
                        const char *cm = pa + 4;
                        while (*cm == ' ') cm++;
                        if (*cm == ',') {
                            cm++;
                            while (*cm == ' ') cm++;
                            if (psh_isdigit(*cm)) {
                                pp_puts(") __occ_pragma_pack(");
                                while (psh_isdigit(*cm)) pp_put(*cm++);
                            }
                        }
                    }
                    else if (psh_strncmp(pa, "pop", 3) == 0) pp_puts("-2");
                    else if (psh_isdigit(*pa)) {
                        while (psh_isdigit(*pa)) pp_put(*pa++);
                    } else pp_puts("0");
                    pp_puts(") ");
                }
            }
            pp_put('\n');
            continue;
        }

        /* Non-directive line: preserve line numbers if skipped */
        if (!active) {
            while (i < len && src[i] != '\n') i++;
            if (i < len && src[i] == '\n') { line++; i++; pp_put('\n'); }
            continue;
        }

        /* Gather line stripping comments & line splices, then expand macros */
        char lbuf[2048];
        usize lp = 0;
        u32 cur_line = line;
        i = line_start;
        while (i < len) {
            if (src[i] == '\\' && i + 1 < len && src[i + 1] == '\n') { line++; i += 2; continue; }
            if (src[i] == '\\' && i + 2 < len && src[i + 1] == '\r' && src[i + 2] == '\n') { line++; i += 3; continue; }
            if (src[i] == '/' && i + 1 < len && src[i + 1] == '/') {
                while (i < len && src[i] != '\n') i++;
                continue;
            }
            if (src[i] == '/' && i + 1 < len && src[i + 1] == '*') {
                i += 2;
                while (i + 1 < len && !(src[i] == '*' && src[i + 1] == '/')) {
                    if (src[i] == '\n') { line++; if (lp + 1 < sizeof(lbuf)) lbuf[lp++] = '\n'; }
                    i++;
                }
                if (i + 1 < len) i += 2;
                if (lp + 1 < sizeof(lbuf)) lbuf[lp++] = ' ';
                continue;
            }
            if (src[i] >= '0' && src[i] <= '9') {
                /* Consume numeric literal atom so C23 digit separator '\'' is not parsed as a char literal */
                if (lp + 1 < sizeof(lbuf)) lbuf[lp++] = src[i];
                i++;
                while (i < len && (pp_is_id_char(src[i]) || src[i] == '\'' || src[i] == '.')) {
                    if (lp + 1 < sizeof(lbuf)) lbuf[lp++] = src[i];
                    i++;
                }
                continue;
            }
            if (src[i] == '"' || src[i] == '\'') {
                char q = src[i];
                if (lp + 1 < sizeof(lbuf)) lbuf[lp++] = src[i];
                i++;
                while (i < len && src[i] != q) {
                    if (src[i] == '\\' && i + 1 < len) {
                        if (lp + 1 < sizeof(lbuf)) lbuf[lp++] = src[i];
                        i++;
                    }
                    if (i < len) {
                        if (src[i] == '\n') line++;
                        if (lp + 1 < sizeof(lbuf)) lbuf[lp++] = src[i];
                        i++;
                    }
                }
                if (i < len) {
                    if (lp + 1 < sizeof(lbuf)) lbuf[lp++] = src[i];
                    i++;
                }
                continue;
            }
            if (src[i] == '#' && i + 6 < len && psh_strncmp(src + i, "#embed", 6) == 0 &&
                (src[i + 6] == ' ' || src[i + 6] == '\t')) {
                /* Support inline #embed "..." inside initializers */
                pp_putn(lbuf, lp);
                lp = 0;
                i += 6;
                while (i < len && (src[i] == ' ' || src[i] == '\t')) i++;
                usize es = i;
                while (i < len && src[i] != '\n' && src[i] != '}' && src[i] != ';') i++;
                pp_emit_embed(src + es, i - es, cur_line);
                continue;
            }
            if (src[i] == '\n') { line++; i++; if (lp + 1 < sizeof(lbuf)) lbuf[lp++] = '\n'; break; }
            if (src[i] != '\r' && lp + 1 < sizeof(lbuf)) lbuf[lp++] = src[i];
            i++;
        }
        lbuf[lp] = 0;

        /* Fast path: if no macros could possibly match, emit directly */
        if (g_occ.macro_cnt == 0) {
            pp_putn(lbuf, lp);
        } else {
            char exp[4096];
            usize ep = 0;
            exp[0] = 0;
            PpExpandCtx ectx;
            ectx.hide_cnt = 0;
            ectx.line = cur_line;
            pp_emit_expanded_text(lbuf, lp, &ectx, exp, sizeof(exp), &ep);
            pp_putn(exp, ep);
        }
    }

    if (if_sp > 0 && !g_occ.failed) occ_fail("unterminated #if/#ifdef", line);
    g_occ.total_lines += line;
    psh_copy_lim(g_occ.cur_file, saved_file, sizeof(g_occ.cur_file));
}

/* ==================== O(1) Keyword Hash Table & Lexer ==================== */

typedef struct {
    const char *word;
    u8          kind;
} OccKwEnt;

static const OccKwEnt g_occ_kws[] = {
    { "auto", TK_AUTO }, { "bool", TK_BOOL }, { "_Bool", TK_BOOL },
    { "break", TK_BREAK }, { "case", TK_CASE }, { "char", TK_CHAR },
    { "const", TK_CONST }, { "constexpr", TK_CONSTEXPR }, { "continue", TK_CONTINUE },
    { "default", TK_DEFAULT }, { "defer", TK_DEFER }, { "_Defer", TK_DEFER },
    { "do", TK_DO }, { "double", TK_DOUBLE }, { "else", TK_ELSE },
    { "enum", TK_ENUM }, { "extern", TK_EXTERN }, { "false", TK_FALSE },
    { "float", TK_FLOAT_KW }, { "for", TK_FOR }, { "goto", TK_GOTO },
    { "if", TK_IF }, { "inline", TK_INLINE }, { "int", TK_INT_KW },
    { "long", TK_LONG }, { "nullptr", TK_NULLPTR }, { "register", TK_REGISTER },
    { "restrict", TK_RESTRICT }, { "__restrict", TK_RESTRICT },
    { "return", TK_RETURN }, { "short", TK_SHORT }, { "signed", TK_SIGNED },
    { "sizeof", TK_SIZEOF }, { "static", TK_STATIC },
    { "static_assert", TK_STATIC_ASSERT }, { "_Static_assert", TK_STATIC_ASSERT },
    { "struct", TK_STRUCT }, { "switch", TK_SWITCH },
    { "thread_local", TK_THREAD_LOCAL }, { "_Thread_local", TK_THREAD_LOCAL },
    { "true", TK_TRUE }, { "typedef", TK_TYPEDEF },
    { "typeof", TK_TYPEOF }, { "typeof_unqual", TK_TYPEOF_UNQUAL },
    { "union", TK_UNION }, { "unsigned", TK_UNSIGNED }, { "void", TK_VOID },
    { "volatile", TK_VOLATILE }, { "while", TK_WHILE },
    { "_Alignas", TK_ALIGNAS }, { "alignas", TK_ALIGNAS },
    { "_Alignof", TK_ALIGNOF }, { "alignof", TK_ALIGNOF },
    { "_Atomic", TK_ATOMIC }, { "_BitInt", TK_BITINT },
    { "_Countof", TK_COUNTOF }, { "countof", TK_COUNTOF },
    { "_Generic", TK_GENERIC }, { "_Noreturn", TK_NORETURN }, { "noreturn", TK_NORETURN },
    { "__attribute__", TK_ATTRIBUTE }, { "__builtin_offsetof", TK_OFFSETOF },
    { "offsetof", TK_OFFSETOF },
    { "va_start", TK_VA_START }, { "va_arg", TK_VA_ARG },
    { "va_end", TK_VA_END }, { "va_copy", TK_VA_COPY },
    { "ckd_add", TK_CKD_ADD }, { "ckd_sub", TK_CKD_SUB }, { "ckd_mul", TK_CKD_MUL },
    { "NULL", TK_NULLPTR },
    { NULL, 0 }
};

static i16  g_kw_ht[OCC_HT_KW_SZ];
static bool g_kw_ready = false;

void occ_kw_init(void) {
    if (g_kw_ready) return;
    psh_memset(g_kw_ht, 0, sizeof(g_kw_ht));
    u32 mask = OCC_HT_KW_SZ - 1U;
    for (u32 i = 0; g_occ_kws[i].word != NULL; i++) {
        u32 h = occ_fnv1a(g_occ_kws[i].word, psh_strlen(g_occ_kws[i].word)) & mask;
        for (u32 p = 0; p < OCC_HT_KW_SZ; p++) {
            u32 idx = (h + p) & mask;
            if (g_kw_ht[idx] == 0) { g_kw_ht[idx] = (i16)(i + 1); break; }
        }
    }
    g_kw_ready = true;
}

static u8 kw_lookup(const char *s, usize len) {
    u32 mask = OCC_HT_KW_SZ - 1U;
    u32 h = occ_fnv1a(s, len) & mask;
    for (u32 p = 0; p < OCC_HT_KW_SZ; p++) {
        i16 ent = g_kw_ht[(h + p) & mask];
        if (ent == 0) return TK_IDENT;
        const char *w = g_occ_kws[ent - 1].word;
        if (psh_strlen(w) == len && psh_strncmp(w, s, len) == 0) {
            return g_occ_kws[ent - 1].kind;
        }
    }
    return TK_IDENT;
}

OccTok *occ_tok_cur(void) {
    if (g_occ.tok_pos < g_occ.tok_cnt) return &g_occ.toks[g_occ.tok_pos];
    return &g_occ.toks[g_occ.tok_cnt > 0 ? g_occ.tok_cnt - 1 : 0];
}

OccTok *occ_tok_peek(u32 ahead) {
    u32 idx = g_occ.tok_pos + ahead;
    if (idx < g_occ.tok_cnt) return &g_occ.toks[idx];
    return &g_occ.toks[g_occ.tok_cnt > 0 ? g_occ.tok_cnt - 1 : 0];
}

const char *occ_tok_str(const OccTok *t) {
    if (!t || t->str_off >= OCC_MAX_STR_POOL) return "";
    return g_occ.str_pool + t->str_off;
}

bool occ_tok_match(u8 kind) {
    if (occ_tok_cur()->kind == kind) { g_occ.tok_pos++; return true; }
    return false;
}

bool occ_tok_expect(u8 kind, const char *msg) {
    if (occ_tok_cur()->kind == kind) { g_occ.tok_pos++; return true; }
    occ_fail(msg, occ_tok_cur()->line);
    return false;
}

u32 occ_str_intern(const char *s, usize len) {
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

static void add_tok(u8 kind, u8 flags, u64 val, u32 off, u32 len, u32 line) {
    if (g_occ.tok_cnt >= OCC_MAX_TOKENS) { occ_fail("token limit exceeded", line); return; }
    OccTok *t = &g_occ.toks[g_occ.tok_cnt++];
    t->kind = kind;
    t->flags = flags;
    t->extra = 0;
    t->val = val;
    t->str_off = off;
    t->str_len = len;
    t->line = line;
}

static u32 read_esc(const char *s, usize len, usize *pi) {
    if (*pi >= len) return 0;
    char c = s[(*pi)++];
    if (c == 'n') return '\n';
    if (c == 'r') return '\r';
    if (c == 't') return '\t';
    if (c == 'a') return '\a';
    if (c == 'b') return '\b';
    if (c == 'f') return '\f';
    if (c == 'v') return '\v';
    if (c == '\\') return '\\';
    if (c == '\'') return '\'';
    if (c == '"') return '"';
    if (c == '?') return '?';
    if (c >= '0' && c <= '7') {
        u32 v = (u32)(c - '0');
        for (int k = 0; k < 2 && *pi < len && s[*pi] >= '0' && s[*pi] <= '7'; k++) {
            v = (v << 3) | (u32)(s[(*pi)++] - '0');
        }
        return v;
    }
    if (c == 'x') {
        u32 v = 0;
        while (*pi < len && pp_is_hex(s[*pi])) v = (v << 4) | pp_hex_val(s[(*pi)++]);
        return v;
    }
    if (c == 'u' || c == 'U') {
        int cnt = (c == 'u') ? 4 : 8;
        u32 v = 0;
        for (int k = 0; k < cnt && *pi < len && pp_is_hex(s[*pi]); k++) {
            v = (v << 4) | pp_hex_val(s[(*pi)++]);
        }
        return v;
    }
    return (u32)(u8)c;
}

void occ_tokenize(const char *s, usize len) {
    occ_kw_init();
    usize i = 0;
    u32 line = 1;
    while (i < len && !g_occ.failed) {
        char c = s[i];
        if (c == '\n') { line++; i++; continue; }
        if (psh_isspace(c)) { i++; continue; }

        /* String prefix u8"...", L"...", u"...", U"..." and char prefix */
        if ((c == 'L' || c == 'u' || c == 'U') &&
            ((i + 1 < len && (s[i + 1] == '"' || s[i + 1] == '\'')) ||
             (c == 'u' && i + 2 < len && s[i + 1] == '8' && (s[i + 2] == '"' || s[i + 2] == '\'')))) {
            if (c == 'u' && s[i + 1] == '8') i += 2;
            else i += 1;
            c = s[i];
        }

        /* Numeric literal (int or float, dec/hex/oct/0o/0b, digit separators ') */
        if (psh_isdigit(c) || (c == '.' && i + 1 < len && psh_isdigit(s[i + 1]))) {
            usize st = i;
            bool is_hex = (c == '0' && i + 1 < len && (s[i + 1] == 'x' || s[i + 1] == 'X'));
            bool is_bin = (c == '0' && i + 1 < len && (s[i + 1] == 'b' || s[i + 1] == 'B'));
            bool is_oct_new = (c == '0' && i + 1 < len && (s[i + 1] == 'o' || s[i + 1] == 'O'));
            bool is_fp = false;

            if (is_hex) {
                i += 2;
                while (i < len && (pp_is_hex(s[i]) || s[i] == '\'' || s[i] == '.')) {
                    if (s[i] == '.') is_fp = true;
                    i++;
                }
                if (i < len && (s[i] == 'p' || s[i] == 'P')) {
                    is_fp = true; i++;
                    if (i < len && (s[i] == '+' || s[i] == '-')) i++;
                    while (i < len && (psh_isdigit(s[i]) || s[i] == '\'')) i++;
                }
            } else if (is_bin || is_oct_new) {
                i += 2;
                while (i < len && (psh_isdigit(s[i]) || s[i] == '\'')) i++;
            } else {
                while (i < len && (psh_isdigit(s[i]) || s[i] == '\'' || s[i] == '.')) {
                    if (s[i] == '.') is_fp = true;
                    i++;
                }
                if (i < len && (s[i] == 'e' || s[i] == 'E')) {
                    is_fp = true; i++;
                    if (i < len && (s[i] == '+' || s[i] == '-')) i++;
                    while (i < len && (psh_isdigit(s[i]) || s[i] == '\'')) i++;
                }
            }

            if (is_fp) {
                u8 flags = 0;
                usize num_end = i;
                while (i < len && (s[i] == 'f' || s[i] == 'F' || s[i] == 'l' || s[i] == 'L')) {
                    if (s[i] == 'f' || s[i] == 'F') flags |= TKF_F32;
                    i++;
                }
                u64 dbits = 0;
                (void)occ_parse_f64_bits(s + st, num_end - st, &dbits);
                u64 val = (flags & TKF_F32) ? (u64)occ_f64_to_f32_bits(dbits) : dbits;
                add_tok(TK_FLOAT, flags, val, 0, 0, line);
                continue;
            }

            u64 v = 0;
            u32 base = 10;
            usize k = st;
            if (is_hex) { base = 16; k += 2; }
            else if (is_bin) { base = 2; k += 2; }
            else if (is_oct_new) { base = 8; k += 2; }
            else if (s[k] == '0' && i - st > 1) { base = 8; k++; }
            while (k < i) {
                if (s[k] == '\'') { k++; continue; }
                u32 d = pp_hex_val(s[k++]);
                if (d < base) v = v * base + d;
            }
            u8 flags = (base != 10) ? TKF_NONDEC : 0;
            while (i < len) {
                char sc = s[i];
                if (sc == 'u' || sc == 'U') { flags |= TKF_UNSIGNED; i++; }
                else if (sc == 'l' || sc == 'L') {
                    if (flags & TKF_LONG) flags |= TKF_LONGLONG;
                    flags |= TKF_LONG;
                    i++;
                } else if ((sc == 'w' || sc == 'W') && i + 1 < len && (s[i + 1] == 'b' || s[i + 1] == 'B')) {
                    flags |= TKF_BITINT; i += 2;
                } else break;
            }
            add_tok(TK_INT, flags, v, 0, 0, line);
            continue;
        }

        if (c == '\'') {
            i++;
            u32 ch = 0;
            if (i < len) {
                if (s[i] == '\\') { i++; ch = read_esc(s, len, &i); }
                else ch = (u8)s[i++];
            }
            while (i < len && s[i] != '\'') i++;
            if (i < len) i++;
            add_tok(TK_INT, TKF_CHAR_LIT, (u64)ch, 0, 0, line);
            continue;
        }

        if (c == '"') {
            i++;
            char tmp[1024];
            usize tp = 0;
            while (i < len && s[i] != '"') {
                u32 ch;
                if (s[i] == '\\') { i++; ch = read_esc(s, len, &i); }
                else { if (s[i] == '\n') line++; ch = (u8)s[i++]; }
                if (tp + 1 < sizeof(tmp)) tmp[tp++] = (char)ch;
            }
            if (i < len && s[i] == '"') i++;
            /* Concatenate adjacent string literals per C11 §5.1.1.2 */
            if (g_occ.tok_cnt > 0 && g_occ.toks[g_occ.tok_cnt - 1].kind == TK_STR) {
                OccTok *prev = &g_occ.toks[g_occ.tok_cnt - 1];
                char comb[1024];
                usize cp = 0;
                const char *ps = g_occ.str_pool + prev->str_off;
                for (u32 j = 0; j < prev->str_len && cp + 1 < sizeof(comb); j++) comb[cp++] = ps[j];
                for (usize j = 0; j < tp && cp + 1 < sizeof(comb); j++) comb[cp++] = tmp[j];
                prev->str_off = occ_str_intern(comb, cp);
                prev->str_len = (u32)cp;
            } else {
                u32 off = occ_str_intern(tmp, tp);
                add_tok(TK_STR, 0, 0, off, (u32)tp, line);
            }
            continue;
        }

        if (pp_is_id_start(c)) {
            usize st = i;
            while (i < len && pp_is_id_char(s[i])) i++;
            usize l = i - st;
            if (l == 17 && psh_strncmp(s + st, "__occ_pragma_pack", 17) == 0) {
                while (i < len && s[i] != '(') i++;
                if (i < len) i++;
                bool neg = false;
                if (i < len && s[i] == '-') { neg = true; i++; }
                i64 pv = 0;
                while (i < len && psh_isdigit(s[i])) pv = pv * 10 + (s[i++] - '0');
                while (i < len && s[i] != ')') i++;
                if (i < len) i++;
                add_tok(TK_PRAGMA_PACK, 0, (u64)(neg ? -pv : pv), 0, 0, line);
                continue;
            }
            u8 k = kw_lookup(s + st, l);
            if (k == TK_IDENT) {
                usize store = l < OCC_NAME_MAX ? l : OCC_NAME_MAX - 1;
                u32 off = occ_str_intern(s + st, store);
                add_tok(TK_IDENT, 0, 0, off, (u32)store, line);
            } else {
                add_tok(k, 0, 0, 0, 0, line);
            }
            continue;
        }

        if (i + 2 < len) {
            if (s[i] == '<' && s[i + 1] == '<' && s[i + 2] == '=') { add_tok(TK_SHLEQ, 0, 0, 0, 0, line); i += 3; continue; }
            if (s[i] == '>' && s[i + 1] == '>' && s[i + 2] == '=') { add_tok(TK_SHREQ, 0, 0, 0, 0, line); i += 3; continue; }
            if (s[i] == '.' && s[i + 1] == '.' && s[i + 2] == '.') { add_tok(TK_ELLIPSIS, 0, 0, 0, 0, line); i += 3; continue; }
        }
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
            if (k) { add_tok(k, 0, 0, 0, 0, line); i += 2; continue; }
        }
        i++;
        switch (c) {
        case '(': add_tok(TK_LPAREN, 0, 0, 0, 0, line); break;
        case ')': add_tok(TK_RPAREN, 0, 0, 0, 0, line); break;
        case '{': add_tok(TK_LBRACE, 0, 0, 0, 0, line); break;
        case '}': add_tok(TK_RBRACE, 0, 0, 0, 0, line); break;
        case '[': add_tok(TK_LBRACK, 0, 0, 0, 0, line); break;
        case ']': add_tok(TK_RBRACK, 0, 0, 0, 0, line); break;
        case ';': add_tok(TK_SEMI, 0, 0, 0, 0, line); break;
        case ',': add_tok(TK_COMMA, 0, 0, 0, 0, line); break;
        case ':': add_tok(TK_COLON, 0, 0, 0, 0, line); break;
        case '?': add_tok(TK_QMARK, 0, 0, 0, 0, line); break;
        case '~': add_tok(TK_TILDE, 0, 0, 0, 0, line); break;
        case '!': add_tok(TK_BANG, 0, 0, 0, 0, line); break;
        case '+': add_tok(TK_PLUS, 0, 0, 0, 0, line); break;
        case '-': add_tok(TK_MINUS, 0, 0, 0, 0, line); break;
        case '*': add_tok(TK_STAR, 0, 0, 0, 0, line); break;
        case '/': add_tok(TK_SLASH, 0, 0, 0, 0, line); break;
        case '%': add_tok(TK_PERCENT, 0, 0, 0, 0, line); break;
        case '&': add_tok(TK_AMP, 0, 0, 0, 0, line); break;
        case '|': add_tok(TK_PIPE, 0, 0, 0, 0, line); break;
        case '^': add_tok(TK_CARET, 0, 0, 0, 0, line); break;
        case '<': add_tok(TK_LT, 0, 0, 0, 0, line); break;
        case '>': add_tok(TK_GT, 0, 0, 0, 0, line); break;
        case '=': add_tok(TK_EQ, 0, 0, 0, 0, line); break;
        case '.': add_tok(TK_DOT, 0, 0, 0, 0, line); break;
        default: occ_fail("unexpected character", line); return;
        }
    }
    add_tok(TK_EOF, 0, 0, 0, 0, line);
}
