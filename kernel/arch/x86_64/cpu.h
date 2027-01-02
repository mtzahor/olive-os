#pragma once

#include <olive/types.h>

/* MSR indices */
#define MSR_IA32_APIC_BASE    0x0000001BU
#define MSR_IA32_PAT          0x00000277U
#define MSR_IA32_EFER         0xC0000080U
#define MSR_IA32_STAR         0xC0000081U
#define MSR_IA32_LSTAR        0xC0000082U
#define MSR_IA32_FMASK        0xC0000084U
#define MSR_IA32_FS_BASE      0xC0000100U
#define MSR_IA32_GS_BASE      0xC0000101U
#define MSR_IA32_KERNEL_GS    0xC0000102U
#define MSR_IA32_TSC_DEADLINE 0x000006E0U

/* x2APIC MSR base */
#define MSR_X2APIC_BASE       0x00000800U

typedef struct {
    char vendor[16];
    char brand[52];
    u32  max_leaf;
    u32  max_ext_leaf;
    u32  initial_apic_id;
    bool has_apic;
    bool has_x2apic;
    bool has_hypervisor;
    bool has_tsc_deadline;
    bool has_invariant_tsc;
    bool has_smep;
    bool has_smap;
    bool has_umip;
    bool has_avx;
    bool has_avx2;
    bool has_clflushopt;
    bool has_fsgsbase;
    bool has_nx;
    bool has_1g_pages;
    bool has_syscall;
    bool has_mwait;
    u32  mwait_cstate_hint;
    u32  tsc_crystal_hz;
    u32  tsc_ratio_num;
    u32  tsc_ratio_den;
    u32  base_mhz;
} CpuFeatures;

static inline void outb(u16 port, u8 val) {
    __asm__ volatile("outb %0, %1" :: "a"(val), "Nd"(port));
}

static inline u8 inb(u16 port) {
    u8 val;
    __asm__ volatile("inb %1, %0" : "=a"(val) : "Nd"(port));
    return val;
}

static inline void outw(u16 port, u16 val) {
    __asm__ volatile("outw %0, %1" :: "a"(val), "Nd"(port));
}

static inline u16 inw(u16 port) {
    u16 val;
    __asm__ volatile("inw %1, %0" : "=a"(val) : "Nd"(port));
    return val;
}

static inline u32 inl(u16 port) {
    u32 val;
    __asm__ volatile("inl %1, %0" : "=a"(val) : "Nd"(port));
    return val;
}

static inline void io_wait(void) {
    outb(0x80, 0);
}

static inline void cli(void) {
    __asm__ volatile("cli" ::: "memory");
}

static inline void sti(void) {
    __asm__ volatile("sti" ::: "memory");
}

static inline void hlt(void) {
    __asm__ volatile("hlt" ::: "memory");
}

static inline void cpu_pause(void) {
    __asm__ volatile("pause" ::: "memory");
}

static inline void clflush(const void *p) {
    __asm__ volatile("clflush (%0)" :: "r"(p) : "memory");
}

static inline void mfence(void) {
    __asm__ volatile("mfence" ::: "memory");
}

static inline void wbinvd(void) {
    __asm__ volatile("wbinvd" ::: "memory");
}

static inline u64 read_rflags(void) {
    u64 flags;
    __asm__ volatile("pushfq; pop %0" : "=r"(flags));
    return flags;
}

static inline u64 irq_save(void) {
    u64 flags = read_rflags();
    cli();
    return flags;
}

static inline void irq_restore(u64 flags) {
    if (flags & (1ULL << 9)) sti();
}

static inline u64 rdmsr(u32 msr) {
    u32 lo, hi;
    __asm__ volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(msr));
    return ((u64)hi << 32) | lo;
}

static inline void wrmsr(u32 msr, u64 val) {
    __asm__ volatile("wrmsr" :: "c"(msr), "a"((u32)val), "d"((u32)(val >> 32)));
}

static inline void stac(void) {
    __asm__ volatile("stac" ::: "memory");
}

static inline void clac(void) {
    __asm__ volatile("clac" ::: "memory");
}

static inline void fxsave(void *area) {
    __asm__ volatile("fxsave64 (%0)" :: "r"(area) : "memory");
}

static inline void fxrstor(const void *area) {
    __asm__ volatile("fxrstor64 (%0)" :: "r"(area) : "memory");
}

static inline u64 read_cr0(void) {
    u64 v;
    __asm__ volatile("mov %%cr0, %0" : "=r"(v));
    return v;
}

static inline void write_cr0(u64 v) {
    __asm__ volatile("mov %0, %%cr0" :: "r"(v) : "memory");
}

static inline u64 read_cr2(void) {
    u64 v;
    __asm__ volatile("mov %%cr2, %0" : "=r"(v));
    return v;
}

static inline u64 read_cr3(void) {
    u64 v;
    __asm__ volatile("mov %%cr3, %0" : "=r"(v));
    return v;
}

static inline void write_cr3(u64 v) {
    __asm__ volatile("mov %0, %%cr3" :: "r"(v) : "memory");
}

static inline u64 read_cr4(void) {
    u64 v;
    __asm__ volatile("mov %%cr4, %0" : "=r"(v));
    return v;
}

static inline void write_cr4(u64 v) {
    __asm__ volatile("mov %0, %%cr4" :: "r"(v) : "memory");
}

static inline u64 rdtsc(void) {
    u32 lo, hi;
    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return ((u64)hi << 32) | lo;
}

static inline void cpuid(u32 leaf, u32 subleaf, u32 *eax, u32 *ebx, u32 *ecx, u32 *edx) {
    __asm__ volatile("cpuid"
                     : "=a"(*eax), "=b"(*ebx), "=c"(*ecx), "=d"(*edx)
                     : "a"(leaf), "c"(subleaf));
}

void cpu_init(void);
void cpu_init_common(void);
const CpuFeatures *cpu_features(void);
u32 cpu_feature_flags(void);

static inline void cpu_deep_idle(volatile u32 *monitor_addr) {
    const CpuFeatures *cf = cpu_features();
    if (cf->has_mwait && monitor_addr) {
        u32 hint = cf->mwait_cstate_hint;
        __asm__ volatile("monitor" :: "a"(monitor_addr), "c"(0U), "d"(0U) : "memory");
        __asm__ volatile("sti; mwait" :: "a"(hint), "c"(0U) : "memory");
        return;
    }
    __asm__ volatile("sti; hlt" ::: "memory");
}
