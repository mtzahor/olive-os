#pragma once

#include <olive/types.h>
#include "arch/x86_64/cpu.h"

typedef struct {
    volatile u32 next_ticket;
    volatile u32 now_serving;
} Spinlock;

#define SPINLOCK_INIT { 0, 0 }

static inline void spin_init(Spinlock *l) {
    l->next_ticket = 0;
    l->now_serving = 0;
}

static inline void spin_lock(Spinlock *l) {
    u32 ticket = __atomic_fetch_add(&l->next_ticket, 1, __ATOMIC_RELAXED);
    while (__atomic_load_n(&l->now_serving, __ATOMIC_ACQUIRE) != ticket) {
        cpu_pause();
    }
}

static inline void spin_unlock(Spinlock *l) {
    u32 next = l->now_serving + 1;
    __atomic_store_n(&l->now_serving, next, __ATOMIC_RELEASE);
}

static inline u64 spin_lock_irqsave(Spinlock *l) {
    u64 flags = irq_save();
    spin_lock(l);
    return flags;
}

static inline void spin_unlock_irqrestore(Spinlock *l, u64 flags) {
    spin_unlock(l);
    irq_restore(flags);
}
