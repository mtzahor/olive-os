#!/usr/bin/env python3
"""Execution-based differential test suite for Olive C Compiler (occ) vs clang.

Compiles T01..T07 with both occ (via host ASan+UBSan test_occ --compile) and
host clang, runs clang binaries natively, boots Olive OS once in headless QEMU
with a disposable FAT32 disk holding T01.ELF..T09.ELF + RUN.SH, executes every
compiled binary inside Olive OS, and compares stdout and exit code byte-for-byte.
"""

from __future__ import annotations

import argparse
import difflib
import os
import re
import select
import shutil
import signal
import subprocess
import sys
import tempfile
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent

DIFF_TESTS: list[tuple[str, str, str, list[str]]] = [
    (
        "T01",
        "mixed_signed",
        "c11",
        [
            "#include <stdio.h>\n",
            "#include <stdint.h>\n",
            "int main(void) {\n",
            "  int neg = -1;\n",
            "  unsigned int u1 = 1u;\n",
            "  int s10 = -10;\n",
            "  unsigned int u3 = 3u;\n",
            "  unsigned int ubig = 0x80000000u;\n",
            "  int s8 = -8;\n",
            "  unsigned int u2 = 2u;\n",
            "  unsigned char uc = 200u;\n",
            "  unsigned short us = 60000u;\n",
            "  long lneg = -5L;\n",
            "  unsigned long ul1 = 1UL;\n",
            "  long l100 = -100L;\n",
            "  unsigned long ul7 = 7UL;\n",
            "  printf(\"cmp=%d,%d,%d,%d,%d,%d\\n\",\n",
            "    neg < u1, neg > u1, neg <= u1, neg >= u1, neg == 0xFFFFFFFFu, neg != 0xFFFFFFFFu);\n",
            "  printf(\"cmp2=%d,%d,%d,%d\\n\",\n",
            "    lneg < ul1, lneg > ul1, (int)(0x80000000 > 0), (int)(0xFFFFFFFF > -1));\n",
            "  printf(\"div=%u,%u,%lu,%lu\\n\",\n",
            "    s10 / u3, s10 % u3, l100 / ul7, l100 % ul7);\n",
            "  printf(\"sdiv=%d,%d,%ld,%ld\\n\",\n",
            "    s10 / 3, s10 % 3, l100 / 7L, l100 % 7L);\n",
            "  printf(\"shr=%d,%u,%ld,%lu\\n\",\n",
            "    s8 >> 1, ubig >> 1, (-16L) >> 2, 0x8000000000000000UL >> 1);\n",
            "  printf(\"shru=%d,%u\\n\", s8 >> u2, ubig >> 1);\n",
            "  printf(\"un=%d,%u,%d,%u\\n\", -1, (unsigned int)(-(int)u1), ~0, ~0u);\n",
            "  printf(\"promo=%d,%d,%u\\n\", uc - 250, us - 65000, u1 - u2);\n",
            "  unsigned int cu = 5u; cu -= 10u; cu /= 2u;\n",
            "  int cs = -10; cs >>= 1;\n",
            "  unsigned int mu = 0xFFFFFFFFu; mu += 2u;\n",
            "  printf(\"ceq=%u,%d,%u\\n\", cu, cs, mu);\n",
            "  int t = (1 ? neg : u1) > 0;\n",
            "  int t2 = (0 ? neg : u1) > 0;\n",
            "  printf(\"tern=%d,%d\\n\", t, t2);\n",
            "  unsigned int hx = 0xFFFFFFFF; unsigned long hx64 = 0xFFFFFFFFFFFFFFFF;\n",
            "  printf(\"lit=%u,%lu\\n\", hx, hx64);\n",
            "  return (neg < u1) ? 1 : 0;\n",
            "}\n",
        ],
    ),
    (
        "T02",
        "u2d",
        "c11",
        [
            "#include <stdio.h>\n",
            "#include <stdint.h>\n",
            "static double ret_u64_d(unsigned long x) { return x; }\n",
            "static double ret_u32_d(unsigned int x) { return x; }\n",
            "static unsigned long ret_d_u64(double x) { return (unsigned long)x; }\n",
            "static unsigned int ret_d_u32(double x) { return (unsigned int)x; }\n",
            "static unsigned long assign_d_u64(double x) { unsigned long u = x; return u; }\n",
            "static unsigned int assign_d_u32(double x) { unsigned int u = x; return u; }\n",
            "static double assign_u64_d(unsigned long x) { double d = x; return d; }\n",
            "static double assign_u32_d(unsigned int x) { double d = x; return d; }\n",
            "static double assign_u8_d(unsigned char x) { double d = x; return d; }\n",
            "static double assign_u16_d(unsigned short x) { double d = x; return d; }\n",
            "static float assign_u64_f(unsigned long x) { float f = x; return f; }\n",
            "static double take_d(double d) { return d; }\n",
            "int main(void) {\n",
            "  unsigned long vals[] = {\n",
            "    0UL, 1UL, 0x7FFFFFFFFFFFFFFFUL, 0x8000000000000000UL,\n",
            "    0xC000000000000000UL, 0xFFFFFFFFFFFFF800UL, 0xFFFFFFFFFFFFFFFFUL\n",
            "  };\n",
            "  unsigned int u32s[] = { 0U, 1U, 0x80000000U, 0xFFFFFFFFU, 1U - 2U, ~0U };\n",
            "  for (int i = 0; i < 6; i++) {\n",
            "    double d1 = u32s[i];\n",
            "    double d2 = (double)u32s[i];\n",
            "    double d3 = assign_u32_d(u32s[i]);\n",
            "    double d4 = ret_u32_d(u32s[i]);\n",
            "    double d5 = take_d(u32s[i]);\n",
            "    printf(\"u32[%d]=%.0f,%.0f,%.0f,%.0f,%.0f\\n\", i, d1, d2, d3, d4, d5);\n",
            "  }\n",
            "  printf(\"narrow=%.0f,%.0f,%.0f,%.0f\\n\",\n",
            "    assign_u8_d(255U), (double)(unsigned char)200U,\n",
            "    assign_u16_d(65535U), (double)(unsigned short)50000U);\n",
            "  for (int i = 0; i < 7; i++) {\n",
            "    double d1 = vals[i];\n",
            "    double d2 = (double)vals[i];\n",
            "    double d3 = assign_u64_d(vals[i]);\n",
            "    double d4 = ret_u64_d(vals[i]);\n",
            "    double d5 = take_d(vals[i]);\n",
            "    double d6 = vals[i] + 0.0;\n",
            "    printf(\"u64[%d]=%.0f,%.0f,%.0f,%.0f,%.0f,%.0f\\n\", i, d1, d2, d3, d4, d5, d6);\n",
            "  }\n",
            "  printf(\"f32=%.0f,%.0f\\n\", (double)assign_u64_f(0x8000000000000000UL), (double)assign_u64_f(0xFFFFFFFFUL));\n",
            "  double hi = 9223372036854775808.0;\n",
            "  double hi2 = 13835058055282163712.0;\n",
            "  double u32hi = 4294967295.0;\n",
            "  printf(\"d2u=%lu,%lu,%u,%u\\n\", ret_d_u64(hi), assign_d_u64(hi2), ret_d_u32(u32hi), assign_d_u32(u32hi));\n",
            "  return 0;\n",
            "}\n",
        ],
    ),
    (
        "T03",
        "structs",
        "c11",
        [
            "#include <stdio.h>\n",
            "#include <stdint.h>\n",
            "struct S4 { int a; };\n",
            "struct S8 { int a; int b; };\n",
            "struct S12 { int a; int b; int c; };\n",
            "struct S16 { long a; long b; };\n",
            "struct S24 { long a; long b; long c; };\n",
            "struct S48 { long v[6]; };\n",
            "#pragma pack(push, 1)\n",
            "struct P5 { char c; int x; };\n",
            "#pragma pack(pop)\n",
            "struct BF { unsigned int a : 5; unsigned int b : 3; int s : 4; };\n",
            "struct FP { double x; float y; int z; };\n",
            "struct Nest { struct S8 p; struct P5 q; };\n",
            "union U { int i; long l; };\n",
            "static int sum_s4(struct S4 s) { s.a = 999; return s.a - 999 + 1; }\n",
            "static int take_s4(struct S4 s) { int r = s.a; s.a = 999; return r; }\n",
            "static int take_s8(struct S8 s) { int r = s.a + s.b; s.a = 0; return r; }\n",
            "static int take_s12(struct S12 s) { int r = s.a + s.b + s.c; s.c = -1; return r; }\n",
            "static long take_s16(struct S16 s) { long r = s.a * 10 + s.b; s.b = 0; return r; }\n",
            "static long take_s24(struct S24 s) { return s.a + s.b + s.c; }\n",
            "static long take_s48(struct S48 s) {\n",
            "  long t = 0; for (int i = 0; i < 6; i++) { t += s.v[i]; s.v[i] = 0; } return t;\n",
            "}\n",
            "static int take_p5(struct P5 p) { return (int)p.c + p.x; }\n",
            "static int take_bf(struct BF b) { return (int)b.a + (int)b.b + b.s; }\n",
            "static double take_fp(struct FP f) { return f.x + (double)f.y + (double)f.z; }\n",
            "static int take_nest(struct Nest n) { return n.p.a + n.p.b + (int)n.q.c + n.q.x; }\n",
            "static long take_u(union U u) { return u.l; }\n",
            "static struct S8 make_s8(int a, int b) { struct S8 r = { a, b }; return r; }\n",
            "static struct S24 make_s24(long a, long b, long c) { struct S24 r = { a, b, c }; return r; }\n",
            "static struct S8 add_s8(struct S8 x, struct S8 y) { return make_s8(x.a + y.a, x.b + y.b); }\n",
            "static long mix_many(int a, struct S8 s1, double d, struct S12 s2, int b, struct S24 s3, int c, int e) {\n",
            "  return a + s1.a + s1.b + (long)d + s2.a + s2.b + s2.c + b + s3.a + s3.b + s3.c + c + e;\n",
            "}\n",
            "static struct S48 make_s48(long base) {\n",
            "  struct S48 r; for (int i = 0; i < 6; i++) r.v[i] = base + i; return r;\n",
            "}\n",
            "int main(void) {\n",
            "  struct S4 s4 = { 7 };\n",
            "  struct S8 s8 = { 3, 4 };\n",
            "  struct S12 s12 = { 10, 20, 30 };\n",
            "  struct S16 s16 = { 5, 6 };\n",
            "  struct S24 s24 = { 100, 200, 300 };\n",
            "  struct S48 s48 = make_s48(1);\n",
            "  struct P5 p5 = { 'A', 1234 };\n",
            "  struct BF bf = { 17, 5, -3 };\n",
            "  struct FP fp = { 2.5, 1.25f, 3 };\n",
            "  struct Nest ns = { { 1, 2 }, { 3, 4 } };\n",
            "  union U un; un.l = 0x11223344L;\n",
            "  printf(\"sz=%d,%d,%d,%d,%d,%d\\n\",\n",
            "    take_s4(s4), take_s8(s8), take_s12(s12),\n",
            "    (int)take_s16(s16), (int)take_s24(s24), (int)take_s48(s48));\n",
            "  printf(\"keep=%d,%d,%d,%ld\\n\", s4.a, s8.a, s12.c, s48.v[0] + s48.v[5]);\n",
            "  printf(\"other=%d,%d,%.2f,%d,%ld\\n\",\n",
            "    take_p5(p5), take_bf(bf), take_fp(fp), take_nest(ns), take_u(un));\n",
            "  struct S8 r1 = make_s8(11, 22);\n",
            "  struct S8 r2 = add_s8(make_s8(1, 2), make_s8(10, 20));\n",
            "  struct S24 r3 = make_s24(7, 8, 9);\n",
            "  r1 = add_s8(r1, r2);\n",
            "  printf(\"ret=%d,%d,%d,%d,%d\\n\", r1.a, r1.b, make_s8(9, 8).b, (int)r3.c, (int)make_s48(10).v[3]);\n",
            "  long (*fp_s48)(struct S48) = take_s48;\n",
            "  printf(\"fnptr=%ld,cl=%d\\n\", fp_s48(make_s48(2)), take_s8((struct S8){ 40, 2 }));\n",
            "  printf(\"mix=%ld\\n\", mix_many(1, s8, 5.0, s12, 2, s24, 3, 4));\n",
            "  return sum_s4(s4) - 1;\n",
            "}\n",
        ],
    ),
    (
        "T04",
        "ctrl_va",
        "c11",
        [
            "#include <stdio.h>\n",
            "#include <stdarg.h>\n",
            "static int fib(int n) { if (n <= 1) return n; return fib(n - 1) + fib(n - 2); }\n",
            "static int acc(int x) { static int s = 0; s += x; return s; }\n",
            "static int apply(int (*f)(int), int v) { return f(v); }\n",
            "static double vmix(int n, ...) {\n",
            "  va_list ap; va_start(ap, n);\n",
            "  double s = 0.0;\n",
            "  for (int i = 0; i < n; i++) {\n",
            "    if ((i & 1) == 0) s += (double)va_arg(ap, int);\n",
            "    else s += va_arg(ap, double);\n",
            "  }\n",
            "  va_end(ap);\n",
            "  return s;\n",
            "}\n",
            "int main(void) {\n",
            "  int x = apply(acc, 5) + apply(acc, 6);\n",
            "  int sw = 0;\n",
            "  switch (x) { case 1: sw = 1; break; case 16: sw = 99; break; default: sw = -1; }\n",
            "  if (sw == 99) goto ok;\n",
            "  sw = 0;\n",
            "ok:\n",
            "  printf(\"fib=%d,acc=%d,sw=%d,va=%.1f\\n\", fib(10), x, sw, vmix(4, 1, 2.5, 3, 4.5));\n",
            "  return 0;\n",
            "}\n",
        ],
    ),
    (
        "T05",
        "init_gen",
        "c11",
        [
            "#include <stdio.h>\n",
            "#include <stddef.h>\n",
            "#include <stdalign.h>\n",
            "#pragma pack(push, 1)\n",
            "struct Pack { char a; int b; };\n",
            "#pragma pack(pop)\n",
            "struct Anon { union { int x; short y; }; int a : 5; unsigned int b : 3; };\n",
            "int main(void) {\n",
            "  int b[5] = { [2] = 10, [4] = 20 };\n",
            "  int m[2][3] = { { 1, 2, 3 }, { 4, 5, 6 } };\n",
            "  int n = 6; int v[n]; v[0] = 2; v[5] = 3;\n",
            "  int *p = (int[3]){ 1, 2, 3 };\n",
            "  struct Anon an = { .x = 99, .a = -3, .b = 7 };\n",
            "  alignas(16) int q = 4;\n",
            "  int g = _Generic(1, int: 10, double: 20, default: 0)\n",
            "        + _Generic(1.5, int: 10, double: 20, default: 0)\n",
            "        + _Generic(\"hi\", char*: 30, default: 0);\n",
            "  printf(\"pack=%d,off=%d,al=%d,bf=%d,%u\\n\",\n",
            "    (int)sizeof(struct Pack), (int)offsetof(struct Anon, x), (int)alignof(double),\n",
            "    an.a, an.b);\n",
            "  printf(\"arr=%d,%d,%d,%d,g=%d,q=%d\\n\",\n",
            "    b[2] + b[4], m[1][2], v[0] + v[5], (int)sizeof(v), g, q + p[2]);\n",
            "  return 0;\n",
            "}\n",
        ],
    ),
    (
        "T06",
        "c23_clang",
        "c23",
        [
            "#include <stdio.h>\n",
            "#include <stdint.h>\n",
            "#include <stdckdint.h>\n",
            "enum ByteEnum : uint8_t { BE_ZERO, BE_ONE };\n",
            "#ifdef NOPE\n",
            "#error bad\n",
            "#elifdef __STDC_VERSION__\n",
            "#define SUM(a, ...) (a __VA_OPT__(+ __VA_ARGS__))\n",
            "#endif\n",
            "[[nodiscard]] static int foo([[maybe_unused]] int u) { return 0b1100'0011; }\n",
            "int main(void) {\n",
            "  auto a = foo(1);\n",
            "  typeof(a) b = 10;\n",
            "  typeof_unqual(const int) c = 5;\n",
            "  _BitInt(12) bi = -5;\n",
            "  unsigned _BitInt(5) ubi = 37;\n",
            "  long r = 0;\n",
            "  bool ov = ckd_add(&r, 1L, 2L);\n",
            "  printf(\"c23=%d,%d,%d,%d,%d,%ld,%d,%d,%d\\n\",\n",
            "    (int)sizeof(enum ByteEnum), a, b + c, (int)bi, (int)ubi,\n",
            "    r, ov ? 1 : 0, SUM(10) + SUM(10, 5), nullptr == 0 ? 1 : 0);\n",
            "  return 0;\n",
            "}\n",
        ],
    ),
    (
        "T07",
        "stdlib_fp",
        "c11",
        [
            "#include <stdio.h>\n",
            "#include <stdlib.h>\n",
            "#include <string.h>\n",
            "#include <ctype.h>\n",
            "#include <math.h>\n",
            "static int cmp_i(const void *a, const void *b) { return *(const int*)a - *(const int*)b; }\n",
            "int main(void) {\n",
            "  int *p = calloc(5, sizeof(int));\n",
            "  p[0] = 4; p[1] = 1; p[2] = 5; p[3] = 2; p[4] = 3;\n",
            "  qsort(p, 5, sizeof(int), cmp_i);\n",
            "  int k = 4; int *f = bsearch(&k, p, 5, sizeof(int), cmp_i);\n",
            "  p = realloc(p, 8 * sizeof(int)); p[5] = 9;\n",
            "  char buf[64];\n",
            "  snprintf(buf, sizeof(buf), \"%s-%d-%d\", \"ok\", p[0], f ? *f : -1);\n",
            "  printf(\"std=%s,%d,%d,%c,p5=%d\\n\",\n",
            "    buf, (int)strlen(buf), isalpha('A') ? 1 : 0, tolower('Z'), p[5]);\n",
            "  free(p);\n",
            "  printf(\"fp=%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f\\n\",\n",
            "    sqrt(9.0), fabs(-3.5), floor(2.9), ceil(2.1), round(2.6),\n",
            "    fmod(7.5, 2.0), fmin(3.0, fmax(1.0, 2.0)));\n",
            "  return 0;\n",
            "}\n",
        ],
    ),
]

EXPECTED_ONLY_TESTS: list[tuple[str, str, str, list[str], int, str]] = [
    (
        "T08",
        "c2y_only",
        "c2y",
        [
            "#include <stdio.h>\n",
            "#include <stdbit.h>\n",
            "#include <stdcountof.h>\n",
            "#include <stddefer.h>\n",
            "constexpr int MASK = 0b1100'0011;\n",
            "static int g_log;\n",
            "static void push_d(int d) { g_log = g_log * 10 + d; }\n",
            "static int with_defer(void) { defer push_d(1); defer push_d(2); return 77; }\n",
            "int main(void) {\n",
            "  int arr[7] = {};\n",
            "  int mat[3][4] = {};\n",
            "  int hit = 0;\n",
            "  outer: for (int i = 0; i < 4; i++) {\n",
            "    for (int j = 0; j < 4; j++) {\n",
            "      if (i == 2 && j == 1) { hit = i * 10 + j; break outer; }\n",
            "    }\n",
            "  }\n",
            "  int sw = 0;\n",
            "  if (int x = 12; x > 10) {\n",
            "    switch (int y = x; y) {\n",
            "    case 10 ... 15: sw = y + 1; break;\n",
            "    default: break;\n",
            "    }\n",
            "  }\n",
            "  int rv = with_defer();\n",
            "  printf(\"c2y=%d,%u,%d,%d,%d,%d,%d,%d\\n\",\n",
            "    MASK, stdc_count_ones(0b101101UL), (int)(countof(arr) + countof(mat) + countof(mat[0])),\n",
            "    hit, sw, rv, g_log, 0o755);\n",
            "  return 0;\n",
            "}\n",
        ],
        0,
        "c2y=195,4,14,21,13,77,21,493\n",
    ),
    (
        "T09",
        "thrd_atom",
        "c11",
        [
            "#include <stdio.h>\n",
            "#include <stdatomic.h>\n",
            "#include <threads.h>\n",
            "static atomic_int g_cnt;\n",
            "static mtx_t g_mtx;\n",
            "static int g_sum;\n",
            "static int worker(void *arg) {\n",
            "  int id = *(int*)arg;\n",
            "  for (int i = 0; i < 100; i++) {\n",
            "    atomic_fetch_add(&g_cnt, 1);\n",
            "    mtx_lock(&g_mtx);\n",
            "    g_sum += id;\n",
            "    mtx_unlock(&g_mtx);\n",
            "  }\n",
            "  return id * 10;\n",
            "}\n",
            "int main(void) {\n",
            "  mtx_init(&g_mtx, mtx_plain);\n",
            "  thrd_t t1, t2;\n",
            "  int a = 1, b = 2;\n",
            "  thrd_create(&t1, worker, &a);\n",
            "  thrd_create(&t2, worker, &b);\n",
            "  int r1 = 0, r2 = 0;\n",
            "  thrd_join(t1, &r1);\n",
            "  thrd_join(t2, &r2);\n",
            "  int e = 200;\n",
            "  int cas = atomic_compare_exchange_strong(&g_cnt, &e, 250) ? 1 : 0;\n",
            "  printf(\"thr=%d,%d,%d,%d\\n\", atomic_load(&g_cnt), g_sum, r1 + r2, cas);\n",
            "  return 0;\n",
            "}\n",
        ],
        0,
        "thr=250,300,30,1\n",
    ),
]


def run_cmd(cmd: list[str], cwd: Path | None = None) -> subprocess.CompletedProcess[str]:
    return subprocess.run(cmd, cwd=cwd, text=True, capture_output=True)


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--occ", required=True, help="Path to build/tests/test_occ")
    ap.add_argument("--cc", required=True, help="Path to host clang")
    ap.add_argument("--ovmf", required=True, help="Path to OVMF_CODE firmware")
    ap.add_argument("--image", required=True, help="Path to build/olive-esp.img")
    ap.add_argument("--timeout", type=float, default=120.0)
    args = ap.parse_args()

    occ_bin = str(Path(args.occ).resolve())
    cc_bin = args.cc
    ovmf_path = args.ovmf
    esp_img = str(Path(args.image).resolve())

    env = os.environ.copy()
    env["UBSAN_OPTIONS"] = "print_stacktrace=1:halt_on_error=1"
    env["ASAN_OPTIONS"] = "detect_leaks=0:halt_on_error=1:abort_on_error=1"

    expected: dict[str, tuple[int, str]] = {}
    all_names: list[str] = []

    with tempfile.TemporaryDirectory(prefix="olive_occ_diff_") as tmp:
        tdir = Path(tmp)

        # 1. Compile T01..T07 with both occ and clang, and run clang reference binaries
        for tid, label, std, lines in DIFF_TESTS:
            src_p = tdir / f"{tid}.c"
            elf_p = tdir / f"{tid}.ELF"
            ref_p = tdir / f"{tid}_clang"
            src_p.write_text("".join(lines), encoding="utf-8")

            r_occ = subprocess.run(
                [occ_bin, "--compile", str(src_p), str(elf_p), f"-std={std}"],
                text=True, capture_output=True, env=env,
            )
            if r_occ.returncode != 0:
                print(f"[OCC-DIFF] FAIL compile {tid} ({label}) with occ:\n{r_occ.stderr}", file=sys.stderr)
                return 1

            r_cc = subprocess.run(
                [cc_bin, f"-std={std}", "-O2", "-w", str(src_p), "-lm", "-o", str(ref_p)],
                text=True, capture_output=True,
            )
            if r_cc.returncode != 0:
                print(f"[OCC-DIFF] FAIL compile {tid} ({label}) with clang:\n{r_cc.stderr}", file=sys.stderr)
                return 1

            r_ref = subprocess.run([str(ref_p)], text=True, capture_output=True, timeout=10)
            expected[tid] = (r_ref.returncode, r_ref.stdout)
            all_names.append(tid)
            print(f"  [REF] {tid} ({label}): clang rc={r_ref.returncode} ({len(r_ref.stdout)}B)")

        # 2. Compile T08..T09 (C2y/threads extensions) with occ
        for tid, label, std, lines, exp_rc, exp_out in EXPECTED_ONLY_TESTS:
            src_p = tdir / f"{tid}.c"
            elf_p = tdir / f"{tid}.ELF"
            src_p.write_text("".join(lines), encoding="utf-8")
            r_occ = subprocess.run(
                [occ_bin, "--compile", str(src_p), str(elf_p), f"-std={std}"],
                text=True, capture_output=True, env=env,
            )
            if r_occ.returncode != 0:
                print(f"[OCC-DIFF] FAIL compile {tid} ({label}) with occ:\n{r_occ.stderr}", file=sys.stderr)
                return 1
            expected[tid] = (exp_rc, exp_out)
            all_names.append(tid)
            print(f"  [EXP] {tid} ({label}): expected rc={exp_rc} ({len(exp_out)}B)")

        # 3. Pack T01.ELF..T09.ELF + OCC.TAG into a disposable FAT32 image
        tag_p = tdir / "OCC.TAG"
        tag_p.write_text("OLIVE_OCC_DIFF_TEST\n", encoding="utf-8")
        diff_img = tdir / "occ-diff.img"
        mk_args = [sys.executable, str(ROOT / "tools" / "mkimage.py"), "-o", str(diff_img),
                   f"OCC.TAG={tag_p}"]
        for tid in all_names:
            mk_args.append(f"{tid}.ELF={tdir / (tid + '.ELF')}")
        r_mk = run_cmd(mk_args)
        if r_mk.returncode != 0:
            print(f"[OCC-DIFF] FAIL mkimage:\n{r_mk.stderr}", file=sys.stderr)
            return 1

        # 4. Boot Olive OS headless (shell.elf) and execute every ELF from the FAT32 disk
        qemu_cmd = [
            "qemu-system-x86_64",
            "-machine", "q35",
            "-accel", "tcg,thread=single",
            "-cpu", "qemu64,+apic",
            "-smp", "4",
            "-m", "512M",
            "-vga", "none",
            "-drive", f"id=nvme0,if=none,format=raw,readonly=on,file.locking=off,file={diff_img}",
            "-device", "nvme,drive=nvme0,serial=OLIVEOCC01",
            "-drive", f"if=pflash,format=raw,readonly=on,file={ovmf_path}",
            "-drive", f"format=raw,file={esp_img},snapshot=on,file.locking=off",
            "-display", "none",
            "-serial", "stdio",
            "-no-reboot",
        ]

        proc = subprocess.Popen(
            qemu_cmd,
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            bufsize=0,
        )

        chunks: list[bytes] = []
        full = ""
        start = time.monotonic()
        prompt_ready = False
        sent_find = False
        sent_run = False
        sent_shutdown = False
        mnt_dir = ""
        exited_cleanly = False

        try:
            assert proc.stdout is not None and proc.stdin is not None
            fd = proc.stdout.fileno()
            while time.monotonic() - start < args.timeout:
                r, _, _ = select.select([fd], [], [], 0.1)
                if r:
                    raw = os.read(fd, 4096)
                    if not raw:
                        break
                    chunks.append(raw)
                    full = b"".join(chunks).decode("utf-8", errors="replace")

                if not prompt_ready and "olive>" in full:
                    prompt_ready = True
                if prompt_ready and not sent_find:
                    proc.stdin.write(b"for v in /mnt/vol0 /mnt/vol1 /mnt/vol2; do if test -f $v/OCC.TAG; then echo OCC_MNT=$v; fi; done\n")
                    proc.stdin.flush()
                    sent_find = True
                if sent_find and not sent_run:
                    m = re.search(r"OCC_MNT=(/mnt/vol\d+)", full)
                    if m:
                        mnt_dir = m.group(1)
                        run_lines = []
                        for tid in all_names:
                            run_lines.append(
                                f"echo ===OCC_BEGIN {tid}===; {mnt_dir}/{tid}.ELF; echo ===OCC_END {tid} RC=$?==="
                            )
                        for rl in run_lines:
                            line = (rl + "\n").encode("ascii")
                            for off in range(0, len(line), 24):
                                proc.stdin.write(line[off:off + 24])
                                proc.stdin.flush()
                                if off + 24 < len(line):
                                    time.sleep(0.03)
                            time.sleep(0.15)
                        sent_run = True
                if sent_run and not sent_shutdown:
                    if f"===OCC_END {all_names[-1]} RC=" in full:
                        proc.stdin.write(b"shutdown\n")
                        proc.stdin.flush()
                        sent_shutdown = True
                if sent_shutdown and proc.poll() is not None:
                    exited_cleanly = (proc.returncode == 0)
                    break

            if sent_shutdown and proc.poll() is None:
                try:
                    exited_cleanly = (proc.wait(timeout=10.0) == 0)
                except subprocess.TimeoutExpired:
                    exited_cleanly = False
        finally:
            if proc.poll() is None:
                proc.send_signal(signal.SIGTERM)
                try:
                    proc.wait(timeout=3)
                except subprocess.TimeoutExpired:
                    proc.kill()
                    proc.wait()

        if "[PANIC]" in full:
            print("[OCC-DIFF] FAIL: kernel panic in QEMU!\n" + full[-3000:], file=sys.stderr)
            return 1
        if not sent_run:
            print("[OCC-DIFF] FAIL: could not locate OCC.TAG mount in QEMU!\n" + full[-3000:], file=sys.stderr)
            return 1

        # 5. Parse output and diff every single binary byte-for-byte
        norm = full.replace("\r\n", "\n").replace("\r", "\n")
        failures = 0
        for tid in all_names:
            exp_rc, exp_out = expected[tid]
            pat = re.compile(
                rf"===OCC_BEGIN {re.escape(tid)}===\n(.*?)===OCC_END {re.escape(tid)} RC=(\d+)===",
                re.DOTALL,
            )
            m = pat.search(norm)
            if not m:
                print(f"[OCC-DIFF] FAIL {tid}: missing output delimiters in QEMU log", file=sys.stderr)
                failures += 1
                continue
            got_out = m.group(1)
            got_rc = int(m.group(2))
            if got_rc != exp_rc or got_out != exp_out:
                print(f"[OCC-DIFF] MISMATCH {tid}: rc occ={got_rc} vs expected={exp_rc}", file=sys.stderr)
                diff = difflib.unified_diff(
                    exp_out.splitlines(keepends=True),
                    got_out.splitlines(keepends=True),
                    fromfile=f"{tid}.expected",
                    tofile=f"{tid}.occ",
                )
                sys.stderr.writelines(diff)
                failures += 1
            else:
                print(f"  [PASS] {tid}: exact match (rc={got_rc}, {len(got_out)}B)")

        if failures > 0 or not exited_cleanly:
            if failures > 0:
                print(f"\n[OCC-DIFF] FAILED ({failures} mismatch(es))", file=sys.stderr)
            else:
                print("\n[OCC-DIFF] FAILED: QEMU did not shut down cleanly", file=sys.stderr)
            return 1

    print(f"[OCC-DIFF] ALL {len(all_names)} compiled binaries matched clang/expected byte-for-byte!")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
