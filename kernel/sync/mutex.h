#pragma once

#include <olive/types.h>
#include "arch/x86_64/cpu.h"
#include "sched/sched.h"

/* Yielding mutex for multi-core kernel subsystems (storage/FAT32/GPT).
 * Never hold across interrupt handlers; callers may hold it across slow block I/O. */
typedef struct {
    volatile u32 locked;
} KernelMutex;

#define KERNEL_MUTEX_INIT { 0 }

static inline void kmutex_init(KernelMutex *m) {
    __atomic_store_n(&m->locked, 0U, __ATOMIC_RELEASE);
}

static inline void kmutex_lock(KernelMutex *m) {
    while (__atomic_exchange_n(&m->locked, 1U, __ATOMIC_ACQUIRE) != 0U) {
        if (sched_is_running()) sched_yield();
        else cpu_pause();
    }
}

static inline void kmutex_unlock(KernelMutex *m) {
    __atomic_store_n(&m->locked, 0U, __ATOMIC_RELEASE);
}
