#pragma once

#include "cap/cap.h"
#include "sync/spinlock.h"

typedef struct Process {
    CapObject header;
    Spinlock lock;
    u32 pid;
    char name[32];
    u64 pml4_phys;
    u64 next_mmap_va;
    u64 next_stack_va;
    volatile bool killed;
    volatile bool crashed;
    volatile u32  fault_vec;
    volatile i64  exit_code;
    volatile u64  fault_rip;
    volatile u64  fault_cr2;
    CapTable caps;
} Process;

Process *process_create(const char *name);
bool process_alloc_user_stack(Process *proc, usize num_pages, u64 *out_top_va);
void process_kill(Process *p, i64 exit_code);
NORETURN void process_fault_current(Process *p, u32 vec, u64 rip, u64 cr2);
