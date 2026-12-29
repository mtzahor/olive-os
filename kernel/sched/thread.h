#pragma once

#include "cap/cap.h"
#include "proc/process.h"

#define THREAD_KSTACK_SIZE 16384

typedef enum {
    THREAD_READY    = 0,
    THREAD_RUNNING  = 1,
    THREAD_BLOCKED  = 2,
    THREAD_SLEEPING = 3,
    THREAD_ZOMBIE   = 4,
} ThreadState;

typedef void (*KernelThreadFn)(void *arg);

typedef struct Thread {
    CapObject header;
    u32 tid;
    char name[32];
    ThreadState state;
    Process *proc; /* NULL for kernel-only threads */

    u8 *kstack_base;
    u64 kstack_top;
    u64 context_rsp;

    /* Kernel thread start info */
    bool is_user;
    KernelThreadFn kfn;
    void *karg;

    /* User thread start info */
    u64 user_entry;
    u64 user_rsp;
    u64 user_arg;

    /* Scheduling / sleep / wait queues */
    u64 wake_time_ns;
    volatile i64 exit_code;
    volatile bool kill_pending;
    volatile bool reap_pending;
    struct Thread *all_next;
    struct Thread *ready_next;
    struct Thread *wait_next;
    struct Thread *reap_next;
    struct Thread *join_waiters;

    /* Synchronous Endpoint IPC buffers */
    struct EndpointObj *active_ep;
    bool ipc_failed;
    bool proc_thread_counted;
    volatile u64 uaccess_fault_rip;
    OliveIpcMsg ipc_req;
    OliveIpcMsg ipc_resp;

    /* 512-byte 16-byte-aligned FXSAVE64 FPU/SSE context */
    u8 fpu_state[512] __attribute__((aligned(16)));
} Thread;

STATIC_ASSERT((__builtin_offsetof(Thread, fpu_state) % 16) == 0, "Thread.fpu_state must be 16-byte aligned");

Thread *thread_create_kernel(const char *name, KernelThreadFn fn, void *arg);
Thread *thread_create_user(const char *name, Process *proc, u64 entry_va, u64 user_rsp, u64 arg);
bool    process_decrement_live_thread(Thread *cur);
void    thread_exit_current(i64 code) NORETURN;
i64     thread_join(Thread *target);
