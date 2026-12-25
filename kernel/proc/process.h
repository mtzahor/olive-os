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
    CapTable caps;
} Process;

Process *process_create(const char *name);
bool process_alloc_user_stack(Process *proc, usize num_pages, u64 *out_top_va);
