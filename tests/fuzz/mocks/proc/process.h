#pragma once
#include <olive/types.h>

typedef struct {
    u64 addr;
    u32 size;
    u32 name_off;
} ElfFuncSym;

typedef struct Process {
    u64 lock;
    u64 pml4_phys;
    ElfFuncSym *syms;
    u32         sym_count;
    char       *sym_names;
    usize       sym_names_size;
} Process;

static inline u64 spin_lock_irqsave(u64 *l) { (void)l; return 0; }
static inline void spin_unlock_irqrestore(u64 *l, u64 f) { (void)l; (void)f; }
bool process_vma_overlaps_locked(Process *proc, u64 va, usize size);
