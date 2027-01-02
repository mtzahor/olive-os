#include "cpu.h"
#include "lib/string.h"
#include <olive/syscall.h>

static CpuFeatures g_cpu;

void cpu_init(void) {
    memset(&g_cpu, 0, sizeof(g_cpu));

    u32 a, b, c, d;
    cpuid(0, 0, &a, &b, &c, &d);
    g_cpu.max_leaf = a;
    memcpy(g_cpu.vendor + 0, &b, 4);
    memcpy(g_cpu.vendor + 4, &d, 4);
    memcpy(g_cpu.vendor + 8, &c, 4);
    g_cpu.vendor[12] = 0;

    if (g_cpu.max_leaf >= 1) {
        cpuid(1, 0, &a, &b, &c, &d);
        g_cpu.initial_apic_id = (b >> 24) & 0xFF;
        g_cpu.has_apic = (d & (1U << 9)) != 0;
        g_cpu.has_x2apic = (c & (1U << 21)) != 0;
        g_cpu.has_hypervisor = (c & (1U << 31)) != 0;
        g_cpu.has_tsc_deadline = (c & (1U << 24)) != 0;
        g_cpu.has_avx = (c & (1U << 28)) != 0;
        bool has_mon = (c & (1U << 3)) != 0;
        if (has_mon && !g_cpu.has_hypervisor && g_cpu.max_leaf >= 5) {
            u32 ma = 0, mb = 0, mc = 0, md = 0;
            cpuid(5, 0, &ma, &mb, &mc, &md);
            if ((mc & 1U) != 0) {
                g_cpu.has_mwait = true;
                u32 hint = 0;
                for (int k = 7; k >= 1; k--) {
                    u32 nsub = (md >> (u32)(k * 4)) & 0xFU;
                    if (nsub != 0) {
                        hint = (u32)(k - 1) << 4;
                        break;
                    }
                }
                g_cpu.mwait_cstate_hint = hint;
            }
        }
    }

    if (g_cpu.max_leaf >= 7) {
        cpuid(7, 0, &a, &b, &c, &d);
        g_cpu.has_fsgsbase = (b & (1U << 0)) != 0;
        g_cpu.has_avx2 = (b & (1U << 5)) != 0;
        g_cpu.has_smep = (b & (1U << 7)) != 0;
        g_cpu.has_smap = (b & (1U << 20)) != 0;
        g_cpu.has_clflushopt = (b & (1U << 23)) != 0;
        g_cpu.has_umip = (c & (1U << 2)) != 0;
    }

    /* Intel N150 (Twin Lake / Gracemont) reports TSC ratio directly via leaf 0x15 */
    if (g_cpu.max_leaf >= 0x15) {
        cpuid(0x15, 0, &a, &b, &c, &d);
        g_cpu.tsc_ratio_den = a;
        g_cpu.tsc_ratio_num = b;
        g_cpu.tsc_crystal_hz = c;
    }
    if (g_cpu.max_leaf >= 0x16) {
        cpuid(0x16, 0, &a, &b, &c, &d);
        g_cpu.base_mhz = a & 0xFFFF;
    }

    cpuid(0x80000000U, 0, &a, &b, &c, &d);
    g_cpu.max_ext_leaf = a;

    if (g_cpu.max_ext_leaf >= 0x80000001U) {
        cpuid(0x80000001U, 0, &a, &b, &c, &d);
        g_cpu.has_syscall = (d & (1U << 11)) != 0;
        g_cpu.has_nx = (d & (1U << 20)) != 0;
        g_cpu.has_1g_pages = (d & (1U << 26)) != 0;
    }

    if (g_cpu.max_ext_leaf >= 0x80000004U) {
        u32 *brand = (u32 *)g_cpu.brand;
        for (u32 i = 0; i < 3; i++) {
            cpuid(0x80000002U + i, 0, &brand[i * 4 + 0], &brand[i * 4 + 1],
                  &brand[i * 4 + 2], &brand[i * 4 + 3]);
        }
        g_cpu.brand[48] = 0;
        /* Trim leading spaces */
        char *p = g_cpu.brand;
        while (*p == ' ') p++;
        if (p != g_cpu.brand) memmove(g_cpu.brand, p, strlen(p) + 1);
    }

    if (g_cpu.max_ext_leaf >= 0x80000007U) {
        cpuid(0x80000007U, 0, &a, &b, &c, &d);
        g_cpu.has_invariant_tsc = (d & (1U << 8)) != 0;
    }

    cpu_init_common();
}

void cpu_init_common(void) {
    /* Enforce CR0.WP (ring 0 obeys read-only pages) and enable x87/SSE (MP=1, EM=0, TS=0) */
    u64 cr0 = read_cr0();
    cr0 |= (1ULL << 16);  /* WP */
    cr0 |= (1ULL << 1);   /* MP */
    cr0 &= ~(1ULL << 2);  /* EM = 0 */
    cr0 &= ~(1ULL << 3);  /* TS = 0 */
    cr0 &= ~(1ULL << 29); /* NW = 0 */
    cr0 &= ~(1ULL << 30); /* CD = 0 */
    write_cr0(cr0);

    u64 efer = rdmsr(MSR_IA32_EFER);
    if (g_cpu.has_nx) efer |= (1ULL << 11);      /* NXE */
    if (g_cpu.has_syscall) efer |= (1ULL << 0);  /* SCE */
    wrmsr(MSR_IA32_EFER, efer);

    /* Configure IA32_PAT entry 4 (PA4) = 0x01 (Write-Combining) for GOP framebuffer */
    u64 pat = rdmsr(MSR_IA32_PAT);
    pat &= ~(0xFFULL << 32);
    pat |= (0x01ULL << 32);
    wrmsr(MSR_IA32_PAT, pat);

    /* Enable OSFXSR, OSXMMEXCPT, SMEP, SMAP, and UMIP when supported by hardware. */
    u64 cr4 = read_cr4();
    cr4 |= (1ULL << 9) | (1ULL << 10); /* OSFXSR | OSXMMEXCPT */
    if (g_cpu.has_smep) cr4 |= (1ULL << 20);
    if (g_cpu.has_smap) cr4 |= (1ULL << 21);
    if (g_cpu.has_umip) cr4 |= (1ULL << 11);
    write_cr4(cr4);

    /* Initialize x87/SSE to clean default state (MXCSR = 0x1F80) */
    u32 mxcsr = 0x1F80U;
    __asm__ volatile("fninit; ldmxcsr %0" :: "m"(mxcsr));
}

const CpuFeatures *cpu_features(void) {
    return &g_cpu;
}

u32 cpu_feature_flags(void) {
    u32 f = 0;
    if (g_cpu.has_x2apic) f |= OLIVE_FEAT_X2APIC;
    if (g_cpu.has_tsc_deadline) f |= OLIVE_FEAT_TSC_DEADLINE;
    if (g_cpu.has_invariant_tsc) f |= OLIVE_FEAT_INV_TSC;
    if (g_cpu.has_smep) f |= OLIVE_FEAT_SMEP;
    if (g_cpu.has_smap) f |= OLIVE_FEAT_SMAP;
    if (g_cpu.has_avx2) f |= OLIVE_FEAT_AVX2;
    if (g_cpu.has_fsgsbase) f |= OLIVE_FEAT_FSGSBASE;
    if (g_cpu.has_hypervisor) f |= OLIVE_FEAT_HYPERVISOR;
    return f;
}
