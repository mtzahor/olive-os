#pragma once

#include <olive/types.h>

typedef struct {
    volatile u32 locked;
} KernelMutex;

#define KERNEL_MUTEX_INIT { 0 }

static inline void kmutex_init(KernelMutex *m) { m->locked = 0U; }
static inline void kmutex_lock(KernelMutex *m) { (void)m; }
static inline void kmutex_unlock(KernelMutex *m) { (void)m; }
static inline bool sched_is_running(void) { return false; }
static inline void sched_yield(void) {}
