#pragma once

#include <olive/types.h>
#include "acpi/acpi.h"
#include "arch/x86_64/gdt.h"

struct Thread;

typedef struct CpuLocal {
    struct CpuLocal *self;        /* offset 0:  %gs:0 */
    u64 kstack_top;               /* offset 8:  %gs:8 (read by syscall.S) */
    u64 syscall_scratch_rsp;      /* offset 16: %gs:16 (used by syscall.S) */

    u32 index;
    u32 apic_id;
    bool is_bsp;
    volatile bool ap_entered;
    volatile bool online;
    volatile bool parked;

    struct Thread *current;
    struct Thread *idle;

    u64 ticks;
    u64 gdt[7] __attribute__((aligned(16)));
    Tss64 tss __attribute__((aligned(16)));
    u8 ist1_stack[16384] __attribute__((aligned(16)));
} CpuLocal;

STATIC_ASSERT(__builtin_offsetof(CpuLocal, self) == 0, "CpuLocal.self offset");
STATIC_ASSERT(__builtin_offsetof(CpuLocal, kstack_top) == 8, "CpuLocal.kstack_top offset");
STATIC_ASSERT(__builtin_offsetof(CpuLocal, syscall_scratch_rsp) == 16, "CpuLocal.syscall_scratch_rsp offset");

static inline CpuLocal *smp_current(void) {
    CpuLocal *cpu;
    __asm__ volatile("mov %%gs:0, %0" : "=r"(cpu));
    return cpu;
}

void smp_init_bsp(void);
void smp_start_aps(void);
void smp_mark_ap_online(CpuLocal *cpu);
u32  smp_cpu_count(void);
u32  smp_online_count(void);
u32  smp_bsp_apic_id(void);
u32  smp_cpus_snapshot_text(char *buf, usize max_len);
CpuLocal *smp_cpu(u32 idx);
