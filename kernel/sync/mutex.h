#pragma once

#include <olive/types.h>
#include "arch/x86_64/cpu.h"
#include "sched/sched.h"

/* FIFO-fair yielding ticket mutex for multi-core kernel subsystems (storage/FAT32/GPT).
 * Never hold across interrupt handlers; callers may hold it across slow block I/O. */
typedef struct {
    volatile u32 next_ticket;
    volatile u32 now_serving;
} KernelMutex;

#define KERNEL_MUTEX_INIT { 0U, 0U }

static inline void kmutex_init(KernelMutex *m) {
    __atomic_store_n(&m->next_ticket, 0U, __ATOMIC_RELAXED);
    __atomic_store_n(&m->now_serving, 0U, __ATOMIC_RELEASE);
}

static inline void kmutex_lock(KernelMutex *m) {
    u32 ticket = __atomic_fetch_add(&m->next_ticket, 1U, __ATOMIC_RELAXED);
    while (__atomic_load_n(&m->now_serving, __ATOMIC_ACQUIRE) != ticket) {
        if (sched_is_running()) sched_yield();
        else cpu_pause();
    }
}

static inline void kmutex_unlock(KernelMutex *m) {
    u32 next = __atomic_load_n(&m->now_serving, __ATOMIC_RELAXED) + 1U;
    __atomic_store_n(&m->now_serving, next, __ATOMIC_RELEASE);
}
