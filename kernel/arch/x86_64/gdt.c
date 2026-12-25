#include "gdt.h"
#include "smp/smp.h"
#include "lib/string.h"

typedef struct {
    u16 limit;
    u64 base;
} PACKED Gdtr;

static u64 make_seg_desc(u8 access, u8 flags) {
    u64 desc = 0;
    desc |= 0xFFFFULL;              /* limit low */
    desc |= (u64)access << 40;
    desc |= (u64)(flags & 0xF) << 52;
    desc |= 0xFULL << 48;           /* limit high */
    return desc;
}

void gdt_init_cpu(CpuLocal *cpu) {
    memset(cpu->gdt, 0, sizeof(cpu->gdt));
    memset(&cpu->tss, 0, sizeof(cpu->tss));

    cpu->gdt[0] = 0;
    cpu->gdt[1] = make_seg_desc(0x9A, 0xA); /* 0x08: Kernel CS (64-bit, DPL 0, RX) */
    cpu->gdt[2] = make_seg_desc(0x92, 0xC); /* 0x10: Kernel DS (DPL 0, RW) */
    cpu->gdt[3] = make_seg_desc(0xF2, 0xC); /* 0x18: User DS   (DPL 3, RW) */
    cpu->gdt[4] = make_seg_desc(0xFA, 0xA); /* 0x20: User CS   (64-bit, DPL 3, RX) */

    cpu->tss.ist1 = (u64)(cpu->ist1_stack + sizeof(cpu->ist1_stack));
    cpu->tss.iomap_base = sizeof(Tss64);

    u64 tss_base = (u64)&cpu->tss;
    u64 tss_limit = sizeof(Tss64) - 1;

    u64 lo = 0;
    lo |= (tss_limit & 0xFFFFULL);
    lo |= (tss_base & 0xFFFFFFULL) << 16;
    lo |= (0x89ULL) << 40; /* Present, 64-bit available TSS */
    lo |= ((tss_limit >> 16) & 0xFULL) << 48;
    lo |= ((tss_base >> 24) & 0xFFULL) << 56;
    u64 hi = (tss_base >> 32) & 0xFFFFFFFFULL;

    cpu->gdt[5] = lo;
    cpu->gdt[6] = hi;

    Gdtr gdtr = {
        .limit = sizeof(cpu->gdt) - 1,
        .base = (u64)cpu->gdt,
    };

    __asm__ volatile(
        "lgdt %0\n\t"
        "pushq $0x08\n\t"
        "lea 1f(%%rip), %%rax\n\t"
        "pushq %%rax\n\t"
        "lretq\n\t"
        "1:\n\t"
        "mov $0x10, %%ax\n\t"
        "mov %%ax, %%ds\n\t"
        "mov %%ax, %%es\n\t"
        "mov %%ax, %%fs\n\t"
        "mov %%ax, %%gs\n\t"
        "mov %%ax, %%ss\n\t"
        "mov $0x28, %%ax\n\t"
        "ltr %%ax\n\t"
        :
        : "m"(gdtr)
        : "rax", "memory"
    );
}

void gdt_set_kernel_stack(CpuLocal *cpu, u64 rsp0) {
    cpu->tss.rsp0 = rsp0;
}
