#pragma once

#include "cap/cap.h"
#include "sync/spinlock.h"

#define PROC_MAX_VMAS 128

typedef struct {
    u64        va;
    usize      size;
    CapObject *obj; /* refcounted VmoObj or MmioCapObj */
    u32        prot;
    bool       used;
} ProcessVma;

typedef struct {
    u64 addr;
    u32 size;
    u32 name_off;
} ElfFuncSym;

typedef struct Process {
    CapObject header;
    Spinlock lock;
    u32 pid;
    u32 parent_pid;
    char name[32];
    u64 pml4_phys;
    u64 next_mmap_va;
    u64 next_stack_va;
    volatile u32 live_threads;
    volatile bool killed;
    volatile bool crashed;
    volatile u32  fault_vec;
    volatile i64  exit_code;
    volatile u64  fault_rip;
    volatile u64  fault_cr2;
    ElfFuncSym *syms;
    u32         sym_count;
    char       *sym_names;
    usize       sym_names_size;
    CapTable caps;
    ProcessVma vmas[PROC_MAX_VMAS];
} Process;

Process *process_create(const char *name);
bool process_alloc_user_stack(Process *proc, usize num_pages, u64 *out_top_va);
bool process_vma_overlaps_locked(Process *proc, u64 va, usize size);
i64  process_vma_add_locked(Process *proc, u64 va, usize size, CapObject *obj, u32 prot);
i64  process_unmap_vma(Process *proc, u64 va, usize size);
void process_release_all_vmas(Process *proc);
void process_kill(Process *p, i64 exit_code);
void process_kill_descendants(u32 parent_pid, i64 exit_code);
NORETURN void process_fault_current(Process *p, u32 vec, u64 rip, u64 cr2);
