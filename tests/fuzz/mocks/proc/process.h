#pragma once
#include <olive/types.h>

typedef struct Process {
    u64 lock;
    u64 pml4_phys;
} Process;

static inline u64 spin_lock_irqsave(u64 *l) { (void)l; return 0; }
static inline void spin_unlock_irqrestore(u64 *l, u64 f) { (void)l; (void)f; }
bool process_vma_overlaps_locked(Process *proc, u64 va, usize size);
