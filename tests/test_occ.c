#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <olive/types.h>
#include "occ.h"

/* Host ASan + UBSan conformance & benchmark suite for Olive C Compiler (occ).
 * Covers C11, C23 (ISO/IEC 9899:2024), and accepted C2y working-draft features. */

static u8 g_elf[OCC_MAX_ELF];
static PosixShell g_sh;

static i64 mock_fs_read(void *ctx, const char *path, char *out, usize cap) {
    (void)ctx;
    if (strcmp(path, "etc/hostname") == 0) {
        const char *s = "olive\n";
        usize n = strlen(s);
        if (n >= cap) n = cap - 1;
        memcpy(out, s, n);
        out[n] = 0;
        return (i64)n;
    }
    if (strcmp(path, "tmp/inc.h") == 0) {
        const char *s = "#pragma once\n#define INC_VAL 42\n";
        usize n = strlen(s);
        if (n >= cap) n = cap - 1;
        memcpy(out, s, n);
        out[n] = 0;
        return (i64)n;
    }
    return -1;
}

static void expect_ok(const char *label, const char *src, const OccOptions *opts, OccResult *out_res) {
    OccResult res;
    bool ok = occ_compile_ex(&g_sh, src, strlen(src), opts, g_elf, sizeof(g_elf), &res);
    if (!ok) {
        fprintf(stderr, "FAIL [%s]: %s\n", label, res.err);
        abort();
    }
    assert(res.elf_len > 0 && res.elf_len <= OCC_MAX_ELF);
    assert(occ_validate_elf(g_elf, res.elf_len));
    if (out_res) *out_res = res;
}

static void expect_fail(const char *label, const char *src, const OccOptions *opts) {
    OccResult res;
    bool ok = occ_compile_ex(&g_sh, src, strlen(src), opts, g_elf, sizeof(g_elf), &res);
    if (ok) {
        fprintf(stderr, "FAIL [%s]: expected compile error, but succeeded!\n", label);
        abort();
    }
}

static int cli_compile(int argc, char **argv) {
    if (argc < 4) {
        fprintf(stderr, "usage: %s --compile <in.c> <out.elf> [-std=c11|c23|c2y] [-O0|-O1|-O2]\n", argv[0]);
        return 2;
    }
    const char *in_path = argv[2];
    const char *out_path = argv[3];
    OccOptions o;
    memset(&o, 0, sizeof(o));
    o.std_ver = OCC_STD_C2Y;
    o.opt_level = 1;
    o.src_name = in_path;
    for (int i = 4; i < argc; i++) {
        if (strcmp(argv[i], "-std=c11") == 0) o.std_ver = OCC_STD_C11;
        else if (strcmp(argv[i], "-std=c23") == 0) o.std_ver = OCC_STD_C23;
        else if (strcmp(argv[i], "-std=c2y") == 0 || strcmp(argv[i], "-std=c26") == 0) o.std_ver = OCC_STD_C2Y;
        else if (strcmp(argv[i], "-O0") == 0) o.opt_level = 0;
        else if (strcmp(argv[i], "-O1") == 0) o.opt_level = 1;
        else if (strcmp(argv[i], "-O2") == 0) o.opt_level = 2;
        else {
            fprintf(stderr, "unknown option: %s\n", argv[i]);
            return 2;
        }
    }
    FILE *fi = fopen(in_path, "rb");
    if (!fi) { perror(in_path); return 1; }
    fseek(fi, 0, SEEK_END);
    long fsz = ftell(fi);
    fseek(fi, 0, SEEK_SET);
    if (fsz <= 0 || fsz > 262144L) { fclose(fi); fprintf(stderr, "invalid input size: %ld\n", fsz); return 1; }
    char *src = (char *)malloc((size_t)fsz + 1);
    if (!src) { fclose(fi); return 1; }
    size_t nr = fread(src, 1, (size_t)fsz, fi);
    fclose(fi);
    src[nr] = 0;

    OccResult res;
    bool ok = occ_compile_ex(&g_sh, src, nr, &o, g_elf, sizeof(g_elf), &res);
    free(src);
    if (!ok) {
        fprintf(stderr, "occ error: %s\n", res.err);
        return 1;
    }
    if (!occ_validate_elf(g_elf, res.elf_len)) {
        fprintf(stderr, "occ produced invalid ELF\n");
        return 1;
    }
    FILE *fo = fopen(out_path, "wb");
    if (!fo) { perror(out_path); return 1; }
    size_t nw = fwrite(g_elf, 1, res.elf_len, fo);
    fclose(fo);
    if (nw != res.elf_len) {
        fprintf(stderr, "short write to %s\n", out_path);
        return 1;
    }
    return 0;
}

int main(int argc, char **argv) {
    memset(&g_sh, 0, sizeof(g_sh));
    g_sh.ops.fs_read = mock_fs_read;
    strcpy(g_sh.cwd, "/");

    if (argc >= 2 && strcmp(argv[1], "--compile") == 0) {
        return cli_compile(argc, argv);
    }

    /* 1. Minimal hello world stays < 8192B (RAMFS limit) */
    OccResult r_hello;
    const char *hello_src =
        "#include <stdio.h>\n"
        "int fib(int n){if(n<=1)return n;return fib(n-1)+fib(n-2);}\n"
        "int main(void){printf(\"hi %d\\n\",fib(10));return 0;}\n";
    expect_ok("hello-size", hello_src, NULL, &r_hello);
    assert(r_hello.elf_len < 8192U);

    /* 2. C11 Preprocessor: macros, #, ##, variadic, #ifdef/#elif/#else, #include "..." */
    expect_ok("pp-macros",
        "#include \"/tmp/inc.h\"\n"
        "#include \"/tmp/inc.h\"\n"
        "#define CAT(a, b) a ## b\n"
        "#define STR(x) #x\n"
        "#define ADD(a, b) ((a) + (b))\n"
        "#if defined(INC_VAL) && (INC_VAL == 42)\n"
        "int CAT(my, var) = ADD(INC_VAL, 8);\n"
        "#else\n"
        "#error broken preprocessor\n"
        "#endif\n"
        "int main(void){ const char *s = STR(olive); return myvar + s[0]; }\n",
        NULL, NULL);

    /* 3. C23 Preprocessor: #elifdef, #elifndef, __VA_OPT__, __has_include, __has_c_attribute, #embed */
    expect_ok("pp-c23",
        "#define HAVE_IT 1\n"
        "#ifdef NOPE\n"
        "#error nope\n"
        "#elifdef HAVE_IT\n"
        "int g_a = 1;\n"
        "#endif\n"
        "#if __has_include(<stdint.h>) && __has_c_attribute(nodiscard)\n"
        "#define SUM(a, ...) (a __VA_OPT__(+ __VA_ARGS__))\n"
        "#else\n"
        "#error has_include\n"
        "#endif\n"
        "static const unsigned char host[] = { #embed \"/etc/hostname\" };\n"
        "int main(void){ return SUM(10) + SUM(10, 5) + host[0] + g_a; }\n",
        NULL, NULL);

    /* 4. Preprocessor-only mode (-E) + CLI -D defines */
    {
        OccOptions o; memset(&o, 0, sizeof(o));
        o.std_ver = OCC_STD_C23; o.opt_level = 1; o.src_name = "e.c";
        o.define_cnt = 1; strcpy(o.defines[0], "MAGIC"); strcpy(o.define_vals[0], "777");
        PshBuf pb; psh_buf_reset(&pb);
        OccResult pr;
        assert(occ_preprocess_only(&g_sh, "int x = MAGIC;\n", 15, &o, &pb, &pr));
        assert(strstr(pb.data, "777") != NULL);
    }

    /* 5. C11 __STDC_VERSION__ check */
    {
        OccOptions o; memset(&o, 0, sizeof(o));
        o.std_ver = OCC_STD_C11; o.opt_level = 1; o.src_name = "c11.c";
        expect_ok("stdc-c11", "_Static_assert(__STDC_VERSION__ == 201112L, \"c11\"); int main(void){return 0;}\n", &o, NULL);
        o.std_ver = OCC_STD_C23;
        expect_ok("stdc-c23", "static_assert(__STDC_VERSION__ == 202311L); int main(void){return 0;}\n", &o, NULL);
    }

    /* 6. Structs, unions, anonymous members, bitfields, #pragma pack, offsetof, _Alignas/_Alignof */
    expect_ok("structs-bitfields",
        "#include <stddef.h>\n"
        "#include <stdalign.h>\n"
        "#pragma pack(push, 1)\n"
        "struct Packed { char a; int b; };\n"
        "#pragma pack(pop)\n"
        "_Static_assert(sizeof(struct Packed) == 5, \"packed size\");\n"
        "struct Node { union { int x; short y; }; unsigned int a : 5; unsigned int b : 3; };\n"
        "_Static_assert(offsetof(struct Node, x) == 0, \"anon\");\n"
        "int main(void){ struct Node n = { .x = 99, .a = 7, .b = 2 }; alignas(16) int q = 4; return n.a + n.b + q + (int)alignof(double); }\n",
        NULL, NULL);

    /* 7. Designated & empty initializers, compound literals, multi-dim arrays, VLAs */
    expect_ok("init-vla-md",
        "int main(void){\n"
        "  int a[4] = {};\n"
        "  int b[5] = { [2] = 10, [4] = 20 };\n"
        "  int m[2][3] = {};\n"
        "  m[1][2] = 7;\n"
        "  int n = 6; int v[n]; v[5] = 3;\n"
        "  int *p = (int[3]){ 1, 2, 3 };\n"
        "  return a[0] + b[2] + b[4] + m[1][2] + v[5] + p[2] + (int)sizeof(v);\n"
        "}\n",
        NULL, NULL);

    /* 8. Function pointers, static locals, switch, goto, labels at end of block, va_list */
    expect_ok("fnptr-switch-goto-va",
        "#include <stdarg.h>\n"
        "static int inc(int x){ static int s = 0; s += x; return s; }\n"
        "static int apply(int (*f)(int), int v){ return f(v); }\n"
        "static int vsum(int n, ...){ va_list ap; va_start(ap, n); int s = 0; for (int i=0; i<n; i++) s += va_arg(ap, int); va_end(ap); return s; }\n"
        "int main(void){\n"
        "  int x = apply(inc, 5) + vsum(3, 1, 2, 3);\n"
        "  switch (x) { case 1: x = 0; break; case 11: x = 9; break; default: x = -1; }\n"
        "  if (x == 9) goto end;\n"
        "  x = 0;\n"
        "end:\n"
        "}\n",
        NULL, NULL);

    /* 9. IEEE-754 float/double, decimal & hex floats, math.h */
    expect_ok("fp-sse2-math",
        "#include <math.h>\n"
        "#include <float.h>\n"
        "int main(void){\n"
        "  double a = 3.141592653589793;\n"
        "  double b = 0x1.8p+1;\n"
        "  float f = 1.5f + 2.25f;\n"
        "  double r = sqrt(a * b) + sin(0.5) + cos(0.5) + exp(1.0) + log(2.0) + pow(2.0, 3.0) + (double)f;\n"
        "  return r > 0.0 ? 0 : 1;\n"
        "}\n",
        NULL, NULL);

    /* 10. C11 _Generic */
    expect_ok("generic",
        "int main(void){\n"
        "  int i = _Generic(1, int: 10, double: 20, default: 0);\n"
        "  int d = _Generic(1.5, int: 10, double: 20, default: 0);\n"
        "  int s = _Generic(\"hi\", char*: 30, default: 0);\n"
        "  return i + d + s;\n"
        "}\n",
        NULL, NULL);

    /* 11. C11 _Atomic & <threads.h> SMP */
    expect_ok("atomics-threads",
        "#include <stdatomic.h>\n"
        "#include <threads.h>\n"
        "static atomic_int g;\n"
        "static mtx_t m;\n"
        "static int w(void *p){ (void)p; atomic_fetch_add(&g, 1); mtx_lock(&m); mtx_unlock(&m); return 0; }\n"
        "int main(void){ mtx_init(&m, mtx_plain); thrd_t t; thrd_create(&t, w, 0); int r=0; thrd_join(t, &r); int e=1; atomic_compare_exchange_strong(&g, &e, 2); return atomic_load(&g) + r; }\n",
        NULL, NULL);

    /* 12. C23 language features: auto, typeof, constexpr, nullptr, _BitInt, 0b, ', enum : uint8_t, [[attr]], stdckdint, stdbit */
    expect_ok("c23-full",
        "#include <stdint.h>\n"
        "#include <stdckdint.h>\n"
        "#include <stdbit.h>\n"
        "constexpr int MASK = 0b1100'0011;\n"
        "enum ByteEnum : uint8_t { BE_ZERO, BE_ONE };\n"
        "static_assert(sizeof(enum ByteEnum) == 1);\n"
        "[[nodiscard]] static int foo([[maybe_unused]] int u) { return MASK; }\n"
        "int main(void){\n"
        "  auto a = foo(1);\n"
        "  typeof(a) b = 10;\n"
        "  typeof_unqual(const int) c = 5;\n"
        "  _BitInt(12) bi = -5;\n"
        "  unsigned _BitInt(5) ubi = 37;\n"
        "  long r = 0; bool ov = ckd_add(&r, 1L, 2L);\n"
        "  unsigned int pop = stdc_count_ones(0b1011UL);\n"
        "  return (int)(a + b + c + bi + ubi + (ov ? 1 : 0) + pop + (nullptr == 0 ? 0 : 1));\n"
        "}\n",
        NULL, NULL);

    /* 13. C2y features: defer, _Countof/countof, named loops, if/switch decl, case lo ... hi:, 0o */
    expect_ok("c2y-full",
        "#include <stdcountof.h>\n"
        "#include <stddefer.h>\n"
        "static int g;\n"
        "static void bump(int x){ g += x; }\n"
        "static int with_defer(void){ defer bump(1); defer bump(2); return 9; }\n"
        "int main(void){\n"
        "  int arr[7] = {};\n"
        "  int mat[3][4] = {};\n"
        "  int n = (int)(countof(arr) + countof(mat) + countof(mat[0]));\n"
        "  int hit = 0;\n"
        "  outer: for (int i = 0; i < 4; i++) {\n"
        "    for (int j = 0; j < 4; j++) {\n"
        "      if (i == 2 && j == 1) { hit = 1; break outer; }\n"
        "    }\n"
        "  }\n"
        "  if (int x = 12; x > 10) {\n"
        "    switch (int y = x; y) {\n"
        "    case 10 ... 15: hit += 2; break;\n"
        "    default: break;\n"
        "    }\n"
        "  }\n"
        "  return n + hit + with_defer() + (0o755 == 493 ? 0 : 1);\n"
        "}\n",
        NULL, NULL);

    /* 14. Standard library linkage: malloc/qsort/bsearch/string/ctype/time */
    expect_ok("stdlib-all",
        "#include <stdio.h>\n"
        "#include <stdlib.h>\n"
        "#include <string.h>\n"
        "#include <ctype.h>\n"
        "#include <time.h>\n"
        "static int cmp(const void *a, const void *b){ return *(const int*)a - *(const int*)b; }\n"
        "int main(void){\n"
        "  int *p = calloc(4, sizeof(int)); p[0]=3; p[1]=1; p[2]=2; p[3]=4;\n"
        "  qsort(p, 4, sizeof(int), cmp);\n"
        "  int k=2; int *f = bsearch(&k, p, 4, sizeof(int), cmp);\n"
        "  char buf[64]; snprintf(buf, sizeof(buf), \"%b %s\", 10, \"ok\");\n"
        "  char *d = strdup(buf); memset_explicit(d, 0, strlen(d)); free(d); free(p);\n"
        "  struct timespec ts; timespec_get(&ts, TIME_UTC);\n"
        "  return (f && isalpha('A') && tolower('A')=='a') ? 0 : 1;\n"
        "}\n",
        NULL, NULL);

    /* 15. Peephole optimizer reduces code size (-O2 vs -O0) */
    {
        const char *osrc =
            "int calc(int x){ return x + 0 + 1 + 2 + 3 + 4; }\n"
            "int main(void){ return calc(10) + calc(20) + calc(0); }\n";
        OccOptions o0; memset(&o0, 0, sizeof(o0)); o0.std_ver = OCC_STD_C2Y; o0.opt_level = 0; o0.src_name = "o.c";
        OccOptions o2; memset(&o2, 0, sizeof(o2)); o2.std_ver = OCC_STD_C2Y; o2.opt_level = 2; o2.src_name = "o.c";
        OccResult r0, r2;
        expect_ok("opt-O0", osrc, &o0, &r0);
        expect_ok("opt-O2", osrc, &o2, &r2);
        assert(r2.text_len < r0.text_len);
        printf("[OCC-TEST] Peephole -O0=%zuB -> -O2=%zuB (saved %uB)\n",
               r0.text_len, r2.text_len, r2.peephole_saved);
    }

    /* 16. Negative constraint tests (must fail cleanly) */
    expect_fail("neg-static-assert", "static_assert(0, \"boom\"); int main(void){return 0;}\n", NULL);
    expect_fail("neg-countof-ptr",   "int main(void){ int *p = 0; return (int)_Countof(p); }\n", NULL);
    expect_fail("neg-break-outside", "int main(void){ break; return 0; }\n", NULL);
    expect_fail("neg-defer-return",  "int main(void){ defer return 1; return 0; }\n", NULL);
    expect_fail("neg-generic-miss",  "int main(void){ return _Generic(1, double: 2); }\n", NULL);
    expect_fail("neg-pp-error",      "#error intentional failure\nint main(void){return 0;}\n", NULL);
    expect_fail("neg-div0-const",    "int x = 1 / 0; int main(void){return x;}\n", NULL);
    expect_fail("neg-undef-sym",     "int main(void){ return no_such_func(); }\n", NULL);
    expect_fail("neg-dup-label",     "int main(void){ L: ; L: ; return 0; }\n", NULL);
    expect_fail("neg-missing-main",  "int helper(void){ return 1; }\n", NULL);

    /* 17. Speed benchmark (200 iterations) */
    {
        clock_t t0 = clock();
        const int iters = 200;
        OccResult br;
        for (int i = 0; i < iters; i++) {
            expect_ok("bench", hello_src, NULL, &br);
        }
        clock_t t1 = clock();
        double total_ms = ((double)(t1 - t0) * 1000.0) / (double)CLOCKS_PER_SEC;
        double avg_us = (total_ms * 1000.0) / (double)iters;
        printf("[OCC-TEST] Speed: %d compiles in %.2f ms (avg %.1f us/compile, elf=%zuB)\n",
               iters, total_ms, avg_us, br.elf_len);
    }

    printf("[OCC-TEST] All C11, C23, and C2y conformance & constraint tests PASSED\n");
    return 0;
}
