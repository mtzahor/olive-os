#pragma once

#include "thread.h"
#include "sync/spinlock.h"

struct CpuLocal;

void    sched_init_bsp(void);
void    sched_init_ap(struct CpuLocal *cpu);
void    sched_add_thread(Thread *t);
Thread *sched_current(void);
void    sched_wake(Thread *t);
void    sched_block(void);
void    sched_block_release(Spinlock *lk);
void    sched_sleep_release(Spinlock *lk, u64 timeout_ms);
void    sched_sleep_ms(u64 ms);
void    sched_yield(void);
bool    sched_is_running(void);
void    sched_on_tick(void);
void    sched_after_switch(void);
i64     sched_join_thread(Thread *target);
void    sched_reap_thread(Thread *target);
u32     sched_reap_deferred(void);
u32     sched_collect_children(u32 parent_pid, Process **out, u32 max_out);
u32     sched_shutdown_reap_all(const char *reason);
u32     sched_suspend_quiesce(u32 *out_total_aps);
void    sched_suspend_resume(void);
void    sched_kill_process_others(Process *p, i64 exit_code);
bool    sched_process_has_live_threads(Process *p, Thread *exclude);
void    sched_set_zombie_and_exit(i64 code) NORETURN;
u32     sched_thread_count(void);
u32     sched_snapshot(char *buf, usize max_len);
NORETURN void sched_start_bsp(void);
NORETURN void sched_start_ap(struct CpuLocal *cpu);
