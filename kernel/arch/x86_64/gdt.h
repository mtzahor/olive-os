#pragma once

#include <olive/types.h>

/* Segment selectors matching SYSCALL/SYSRET STAR layout */
#define SEL_KERNEL_CS 0x08
#define SEL_KERNEL_DS 0x10
#define SEL_USER_DS   0x1B /* 0x18 | RPL 3 */
#define SEL_USER_CS   0x23 /* 0x20 | RPL 3 */
#define SEL_TSS       0x28

typedef struct {
    u32 reserved0;
    u64 rsp0;
    u64 rsp1;
    u64 rsp2;
    u64 reserved1;
    u64 ist1;
    u64 ist2;
    u64 ist3;
    u64 ist4;
    u64 ist5;
    u64 ist6;
    u64 ist7;
    u64 reserved2;
    u16 reserved3;
    u16 iomap_base;
} PACKED Tss64;

struct CpuLocal;
void gdt_init_cpu(struct CpuLocal *cpu);
void gdt_set_kernel_stack(struct CpuLocal *cpu, u64 rsp0);
