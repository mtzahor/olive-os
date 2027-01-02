#include "sched.h"
#include "smp/smp.h"
#include "acpi/apic.h"
#include "arch/x86_64/cpu.h"
#include "arch/x86_64/gdt.h"
#include "arch/x86_64/idt.h"
#include "mm/vmm.h"
#include "mm/heap.h"
#include "time/timer.h"
#include "console/kprintf.h"

extern void context_switch(u64 *old_rsp, u64 new_rsp);

static Spinlock g_sched_lock = SPINLOCK_INIT;
static Thread *g_all_head = NULL;
static Thread *g_ready_head = NULL;
static Thread *g_ready_tail = NULL;
static volatile bool g_sched_go = false;
static volatile u64 g_reaped_threads = 0;
static volatile u32 g_sched_suspended __attribute__((aligned(64))) = 0;
static volatile u32 g_suspend_owner_cpu = 0xFFFFFFFFU;
static Thread *g_sched_suspend_owner = NULL;

static bool is_running_on_any_cpu_locked(Thread *t) {
    u32 ncpus = smp_cpu_count();
    for (u32 i = 0; i < ncpus; i++) {
        CpuLocal *c = smp_cpu(i);
        if (c && c->current == t) return true;
    }
    return false;
}

static void idle_thread_fn(void *arg) {
    (void)arg;
    CpuLocal *cpu = smp_current();
    if (cpu && !cpu->is_bsp) {
        smp_mark_ap_online(cpu);
    }
    for (;;) {
        if (__atomic_load_n(&g_sched_suspended, __ATOMIC_ACQUIRE) &&
            cpu && cpu->index != __atomic_load_n(&g_suspend_owner_cpu, __ATOMIC_ACQUIRE)) {
            cli();
            apic_mask_timer(true);
            __atomic_store_n(&cpu->parked, true, __ATOMIC_RELEASE);
            while (__atomic_load_n(&g_sched_suspended, __ATOMIC_ACQUIRE)) {
                cpu_deep_idle(&g_sched_suspended);
                cli();
            }
            __atomic_store_n(&cpu->parked, false, __ATOMIC_RELEASE);
            timer_init_ap();
            sti();
            continue;
        }
        sti();
        hlt();
    }
}

static bool is_idle_thread(Thread *t) {
    u32 n = smp_cpu_count();
    for (u32 i = 0; i < n; i++) {
        CpuLocal *c = smp_cpu(i);
        if (c && c->idle == t) return true;
    }
    return false;
}

static void enqueue_ready_locked(Thread *t) {
    if (!t || is_idle_thread(t)) return;
    t->state = THREAD_READY;
    t->ready_next = NULL;
    if (!g_ready_tail) {
        g_ready_head = t;
        g_ready_tail = t;
    } else {
        g_ready_tail->ready_next = t;
        g_ready_tail = t;
    }
}

static Thread *dequeue_ready_locked(void) {
    Thread *t = g_ready_head;
    if (!t) return NULL;
    g_ready_head = t->ready_next;
    if (!g_ready_head) g_ready_tail = NULL;
    t->ready_next = NULL;
    return t;
}

static void switch_to_locked(CpuLocal *cpu, Thread *prev, Thread *next) {
    if (next == prev) {
        next->state = THREAD_RUNNING;
        spin_unlock(&g_sched_lock);
        return;
    }

    next->state = THREAD_RUNNING;
    cpu->current = next;
    cpu->kstack_top = next->kstack_top;
    gdt_set_kernel_stack(cpu, next->kstack_top);

    /* Save outgoing thread's FPU/SSE state and restore incoming thread's state */
    fxsave(prev->fpu_state);
    fxrstor(next->fpu_state);

    u64 next_cr3 = next->proc ? next->proc->pml4_phys : vmm_kernel_pml4();
    if ((read_cr3() & PTE_ADDR_MASK) != next_cr3) {
        write_cr3(next_cr3);
    }

    /* g_sched_lock remains held across context_switch and is released in
     * sched_after_switch() (or thread_start_current() on a new thread's first run). */
    context_switch(&prev->context_rsp, next->context_rsp);
    spin_unlock(&g_sched_lock);
}

void sched_after_switch(void) {
    spin_unlock(&g_sched_lock);
}

static void reschedule_locked(bool requeue_current) {
    CpuLocal *cpu = smp_current();
    Thread *prev = cpu->current;
    if (!prev) {
        spin_unlock(&g_sched_lock);
        return;
    }

    if (__atomic_load_n(&g_sched_suspended, __ATOMIC_ACQUIRE)) {
        if (cpu->index == __atomic_load_n(&g_suspend_owner_cpu, __ATOMIC_ACQUIRE) &&
            prev == g_sched_suspend_owner) {
            spin_unlock(&g_sched_lock);
            return;
        }
        if (requeue_current && prev->state == THREAD_RUNNING && prev != cpu->idle) {
            enqueue_ready_locked(prev);
        }
        if (prev != cpu->idle) {
            switch_to_locked(cpu, prev, cpu->idle);
            return;
        }
        spin_unlock(&g_sched_lock);
        return;
    }

    if (requeue_current && prev->state == THREAD_RUNNING && prev != cpu->idle) {
        enqueue_ready_locked(prev);
    }

    Thread *next = NULL;
    if (__atomic_load_n(&g_sched_go, __ATOMIC_ACQUIRE)) {
        next = dequeue_ready_locked();
    }
    if (!next) {
        if (prev->state == THREAD_RUNNING) {
            spin_unlock(&g_sched_lock);
            return;
        }
        next = cpu->idle;
    }
    switch_to_locked(cpu, prev, next);
}

void sched_init_bsp(void) {
    CpuLocal *bsp = smp_cpu(0);
    spin_init(&g_sched_lock);
    g_all_head = NULL;
    g_ready_head = NULL;
    g_ready_tail = NULL;
    g_sched_go = false;

    bsp->idle = thread_create_kernel("idle-0", idle_thread_fn, NULL);
    kassert(bsp->idle != NULL);
}

void sched_init_ap(CpuLocal *cpu) {
    char name[16] = "idle-";
    u32 idx = cpu->index;
    usize p = 5;
    if (idx >= 10) name[p++] = (char)('0' + (idx / 10));
    name[p++] = (char)('0' + (idx % 10));
    name[p] = 0;

    cpu->idle = thread_create_kernel(name, idle_thread_fn, NULL);
    kassert(cpu->idle != NULL);
}

void sched_add_thread(Thread *t) {
    u64 flags = spin_lock_irqsave(&g_sched_lock);
    t->all_next = g_all_head;
    g_all_head = t;
    /* Only enqueue non-idle threads (name check avoids racing before cpu->idle assignment) */
    if (!(t->name[0] == 'i' && t->name[1] == 'd' && t->name[2] == 'l' &&
          t->name[3] == 'e' && t->name[4] == '-')) {
        enqueue_ready_locked(t);
    }
    spin_unlock_irqrestore(&g_sched_lock, flags);
}

Thread *sched_current(void) {
    CpuLocal *cpu = smp_current();
    return cpu ? cpu->current : NULL;
}

void sched_wake(Thread *t) {
    u64 flags = spin_lock_irqsave(&g_sched_lock);
    if (t && (t->state == THREAD_BLOCKED || t->state == THREAD_SLEEPING)) {
        enqueue_ready_locked(t);
    }
    spin_unlock_irqrestore(&g_sched_lock, flags);
}

void sched_block(void) {
    u64 flags = spin_lock_irqsave(&g_sched_lock);
    CpuLocal *cpu = smp_current();
    cpu->current->state = THREAD_BLOCKED;
    reschedule_locked(false);
    irq_restore(flags);
}

void sched_block_release(Spinlock *lk) {
    /* Caller holds lk with IF=0 and has already queued current thread on waitq. */
    spin_lock(&g_sched_lock);
    CpuLocal *cpu = smp_current();
    cpu->current->state = THREAD_BLOCKED;
    spin_unlock(lk);
    reschedule_locked(false);
    /* Returns with lk unlocked and IF=0. */
}

void sched_sleep_release(Spinlock *lk, u64 timeout_ms) {
    /* Caller holds lk with IF=0 and has already queued current thread on waitq. */
    spin_lock(&g_sched_lock);
    CpuLocal *cpu = smp_current();
    cpu->current->wake_time_ns = timer_now_ns() + timeout_ms * 1000000ULL;
    cpu->current->state = THREAD_SLEEPING;
    spin_unlock(lk);
    reschedule_locked(false);
    /* Returns with lk unlocked and IF=0. */
}

void sched_sleep_ms(u64 ms) {
    u64 flags = spin_lock_irqsave(&g_sched_lock);
    CpuLocal *cpu = smp_current();
    cpu->current->wake_time_ns = timer_now_ns() + ms * 1000000ULL;
    cpu->current->state = THREAD_SLEEPING;
    reschedule_locked(false);
    irq_restore(flags);
}

bool sched_is_running(void) {
    return __atomic_load_n(&g_sched_go, __ATOMIC_ACQUIRE);
}

void sched_yield(void) {
    u64 flags = spin_lock_irqsave(&g_sched_lock);
    reschedule_locked(true);
    irq_restore(flags);
}

void sched_on_tick(void) {
    if (!__atomic_load_n(&g_sched_go, __ATOMIC_ACQUIRE)) return;
    CpuLocal *cpu = smp_current();
    if (!cpu || !cpu->current) return;

    u64 flags = spin_lock_irqsave(&g_sched_lock);
    if (cpu->is_bsp) {
        u64 now = timer_now_ns();
        for (Thread *t = g_all_head; t; t = t->all_next) {
            if (t->state == THREAD_SLEEPING && now >= t->wake_time_ns) {
                enqueue_ready_locked(t);
            }
        }
    }
    reschedule_locked(true);
    irq_restore(flags);
}

i64 sched_join_thread(Thread *target) {
    if (!target) return OLIVE_ERR_INVAL;
    u64 flags = spin_lock_irqsave(&g_sched_lock);
    CpuLocal *cpu = smp_current();
    Thread *cur = cpu->current;
    if (target == cur) {
        spin_unlock_irqrestore(&g_sched_lock, flags);
        return OLIVE_ERR_INVAL;
    }
    while (target->state != THREAD_ZOMBIE) {
        if (cur->kill_pending || (cur->proc && cur->proc->killed)) {
            spin_unlock_irqrestore(&g_sched_lock, flags);
            return OLIVE_ERR_CLOSED;
        }
        cur->wait_next = target->join_waiters;
        target->join_waiters = cur;
        cur->state = THREAD_BLOCKED;
        reschedule_locked(false);
        spin_lock(&g_sched_lock);
        Thread **pp = &target->join_waiters;
        while (*pp) {
            if (*pp == cur) {
                *pp = cur->wait_next;
                cur->wait_next = NULL;
                break;
            }
            pp = &(*pp)->wait_next;
        }
        if (cur->kill_pending || (cur->proc && cur->proc->killed)) {
            spin_unlock_irqrestore(&g_sched_lock, flags);
            return OLIVE_ERR_CLOSED;
        }
    }
    i64 code = target->exit_code;
    spin_unlock_irqrestore(&g_sched_lock, flags);
    (void)sched_reap_deferred();
    return code;
}

void sched_kill_process_others(Process *p, i64 exit_code) {
    if (!p) return;
    u64 flags = spin_lock_irqsave(&g_sched_lock);
    CpuLocal *cpu = smp_current();
    Thread *cur = cpu ? cpu->current : NULL;
    for (Thread *t = g_all_head; t; t = t->all_next) {
        if (t->proc != p || t == cur || t->state == THREAD_ZOMBIE) continue;
        t->exit_code = exit_code;
        t->kill_pending = true;
        if (t->state == THREAD_BLOCKED || t->state == THREAD_SLEEPING) {
            enqueue_ready_locked(t);
        }
    }
    spin_unlock_irqrestore(&g_sched_lock, flags);
}

bool sched_process_has_live_threads(Process *p, Thread *exclude) {
    if (!p) return false;
    u64 flags = spin_lock_irqsave(&g_sched_lock);
    bool live = false;
    for (Thread *t = g_all_head; t; t = t->all_next) {
        if (t->proc == p && t != exclude && t->state != THREAD_ZOMBIE) {
            live = true;
            break;
        }
    }
    spin_unlock_irqrestore(&g_sched_lock, flags);
    return live;
}

void sched_reap_thread(Thread *target) {
    if (!target) return;
    u64 flags = spin_lock_irqsave(&g_sched_lock);
    target->reap_pending = true;
    bool removed = false;
    if (target->state == THREAD_ZOMBIE && !is_running_on_any_cpu_locked(target)) {
        Thread **pp = &g_all_head;
        while (*pp) {
            if (*pp == target) {
                *pp = target->all_next;
                target->all_next = NULL;
                removed = true;
                break;
            }
            pp = &(*pp)->all_next;
        }
    }
    spin_unlock_irqrestore(&g_sched_lock, flags);
    if (removed) {
        __atomic_fetch_add(&g_reaped_threads, 1, __ATOMIC_RELAXED);
        if (target->proc) cap_obj_unref(&target->proc->header);
        kfree(target->kstack_base);
        kfree(target);
    }
}

u32 sched_reap_deferred(void) {
    Thread *dead = NULL;
    u64 flags = spin_lock_irqsave(&g_sched_lock);
    Thread **pp = &g_all_head;
    while (*pp) {
        Thread *t = *pp;
        if (t->state == THREAD_ZOMBIE && t->reap_pending && !is_running_on_any_cpu_locked(t)) {
            *pp = t->all_next;
            t->all_next = NULL;
            t->reap_next = dead;
            dead = t;
        } else {
            pp = &t->all_next;
        }
    }
    spin_unlock_irqrestore(&g_sched_lock, flags);

    u32 count = 0;
    while (dead) {
        Thread *next = dead->reap_next;
        dead->reap_next = NULL;
        if (dead->proc) cap_obj_unref(&dead->proc->header);
        kfree(dead->kstack_base);
        kfree(dead);
        __atomic_fetch_add(&g_reaped_threads, 1, __ATOMIC_RELAXED);
        count++;
        dead = next;
    }
    return count;
}

u32 sched_collect_children(u32 parent_pid, Process **out, u32 max_out) {
    if (!out || max_out == 0 || parent_pid == 0) return 0;
    u64 flags = spin_lock_irqsave(&g_sched_lock);
    u32 cnt = 0;
    for (Thread *t = g_all_head; t && cnt < max_out; t = t->all_next) {
        Process *p = t->proc;
        if (!p || p->parent_pid != parent_pid || p->killed) continue;
        bool dup = false;
        for (u32 i = 0; i < cnt; i++) {
            if (out[i] == p) { dup = true; break; }
        }
        if (dup) continue;
        cap_obj_ref(&p->header);
        out[cnt++] = p;
    }
    spin_unlock_irqrestore(&g_sched_lock, flags);
    return cnt;
}

static u32 collect_live_user_procs(Process *exclude, bool skip_init, Process **out, u32 max_out) {
    if (!out || max_out == 0) return 0;
    u64 flags = spin_lock_irqsave(&g_sched_lock);
    u32 cnt = 0;
    for (Thread *t = g_all_head; t && cnt < max_out; t = t->all_next) {
        Process *p = t->proc;
        if (!p || p == exclude || t->state == THREAD_ZOMBIE) continue;
        if (skip_init && p->pid <= 1) continue;
        bool dup = false;
        for (u32 i = 0; i < cnt; i++) {
            if (out[i] == p) { dup = true; break; }
        }
        if (dup) continue;
        cap_obj_ref(&p->header);
        out[cnt++] = p;
    }
    spin_unlock_irqrestore(&g_sched_lock, flags);
    return cnt;
}

static u32 count_live_user_threads(Process *exclude, bool skip_init) {
    u64 flags = spin_lock_irqsave(&g_sched_lock);
    u32 cnt = 0;
    for (Thread *t = g_all_head; t; t = t->all_next) {
        Process *p = t->proc;
        if (!p || p == exclude || t->state == THREAD_ZOMBIE) continue;
        if (skip_init && p->pid <= 1) continue;
        cnt++;
    }
    spin_unlock_irqrestore(&g_sched_lock, flags);
    return cnt;
}

u32 sched_shutdown_reap_all(const char *reason) {
    Thread *cur = sched_current();
    Process *cur_proc = cur ? cur->proc : NULL;
    u64 reaped_before = __atomic_load_n(&g_reaped_threads, __ATOMIC_RELAXED);

    /* Phase 1: Kill all non-caller user processes except init (pid > 1) */
    Process *procs[32];
    u32 np = collect_live_user_procs(cur_proc, true, procs, 32);
    for (u32 i = 0; i < np; i++) {
        process_kill(procs[i], -15);
        cap_obj_unref(&procs[i]->header);
    }
    for (int i = 0; i < 30; i++) {
        (void)sched_reap_deferred();
        if (count_live_user_threads(cur_proc, true) == 0) break;
        sched_sleep_ms(5);
    }

    /* Phase 2: Close caller caps so remaining peers/thread caps drop, then reap all including init */
    if (cur_proc) {
        cap_table_destroy(&cur_proc->caps);
    }
    np = collect_live_user_procs(cur_proc, false, procs, 32);
    for (u32 i = 0; i < np; i++) {
        process_kill(procs[i], -15);
        cap_obj_unref(&procs[i]->header);
    }
    for (int i = 0; i < 30; i++) {
        u32 r = sched_reap_deferred();
        if (count_live_user_threads(cur_proc, false) == 0 && r == 0) break;
        sched_sleep_ms(5);
    }
    (void)sched_reap_deferred();

    u32 reaped = (u32)(__atomic_load_n(&g_reaped_threads, __ATOMIC_RELAXED) - reaped_before);
    u32 rem = count_live_user_threads(cur_proc, false);
    kprintf("[PWR] Reaped %u user thread(s) (%u remaining) before %s\n",
            reaped, rem, reason ? reason : "poweroff");
    return reaped;
}

u32 sched_suspend_quiesce(u32 *out_total_aps) {
    u64 flags = spin_lock_irqsave(&g_sched_lock);
    CpuLocal *me = smp_current();
    u32 my_idx = me ? me->index : 0U;
    __atomic_store_n(&g_suspend_owner_cpu, my_idx, __ATOMIC_RELEASE);
    g_sched_suspend_owner = me ? me->current : NULL;
    __atomic_store_n(&g_sched_suspended, 1U, __ATOMIC_RELEASE);
    spin_unlock_irqrestore(&g_sched_lock, flags);

    apic_broadcast_ipi(IRQ_VEC_WAKE);

    u32 ncpus = smp_cpu_count();
    u32 total_aps = 0;
    for (u32 i = 0; i < ncpus; i++) {
        CpuLocal *c = smp_cpu(i);
        if (c && i != my_idx && __atomic_load_n(&c->online, __ATOMIC_ACQUIRE)) {
            total_aps++;
        }
    }

    u32 parked = 0;
    for (u32 w = 0; w < 500; w++) {
        parked = 0;
        for (u32 i = 0; i < ncpus; i++) {
            CpuLocal *c = smp_cpu(i);
            if (c && i != my_idx && __atomic_load_n(&c->online, __ATOMIC_ACQUIRE) &&
                __atomic_load_n(&c->parked, __ATOMIC_ACQUIRE)) {
                parked++;
            }
        }
        if (parked >= total_aps) break;
        if ((w % 20U) == 19U) apic_broadcast_ipi(IRQ_VEC_WAKE);
        timer_busy_wait_us(500);
    }
    if (out_total_aps) *out_total_aps = total_aps;
    return parked;
}

void sched_suspend_resume(void) {
    u64 flags = spin_lock_irqsave(&g_sched_lock);
    __atomic_store_n(&g_sched_suspended, 0U, __ATOMIC_RELEASE);
    g_sched_suspend_owner = NULL;
    __atomic_store_n(&g_suspend_owner_cpu, 0xFFFFFFFFU, __ATOMIC_RELEASE);
    spin_unlock_irqrestore(&g_sched_lock, flags);

    apic_broadcast_ipi(IRQ_VEC_WAKE);

    u32 ncpus = smp_cpu_count();
    for (u32 w = 0; w < 200; w++) {
        bool any_parked = false;
        for (u32 i = 0; i < ncpus; i++) {
            CpuLocal *c = smp_cpu(i);
            if (c && __atomic_load_n(&c->parked, __ATOMIC_ACQUIRE)) {
                any_parked = true;
                break;
            }
        }
        if (!any_parked) break;
        if ((w % 20U) == 19U) apic_broadcast_ipi(IRQ_VEC_WAKE);
        timer_busy_wait_us(500);
    }
}

NORETURN void sched_set_zombie_and_exit(i64 code) {
    cli();
    spin_lock(&g_sched_lock);
    CpuLocal *cpu = smp_current();
    Thread *cur = cpu->current;
    cur->exit_code = code;
    cur->state = THREAD_ZOMBIE;

    Thread *w = cur->join_waiters;
    cur->join_waiters = NULL;
    while (w) {
        Thread *next = w->wait_next;
        w->wait_next = NULL;
        if (w->state == THREAD_BLOCKED || w->state == THREAD_SLEEPING) {
            enqueue_ready_locked(w);
        }
        w = next;
    }

    reschedule_locked(false);
    for (;;) {
        cli();
        hlt();
    }
}

u32 sched_thread_count(void) {
    u64 flags = spin_lock_irqsave(&g_sched_lock);
    u32 n = 0;
    for (Thread *t = g_all_head; t; t = t->all_next) n++;
    spin_unlock_irqrestore(&g_sched_lock, flags);
    return n;
}

static const char *state_name(ThreadState s) {
    switch (s) {
    case THREAD_READY:    return "READY";
    case THREAD_RUNNING:  return "RUN  ";
    case THREAD_BLOCKED:  return "BLOCK";
    case THREAD_SLEEPING: return "SLEEP";
    case THREAD_ZOMBIE:   return "DEAD ";
    default:              return "?    ";
    }
}

static usize append_str(char *dst, usize pos, usize cap, const char *s) {
    while (*s && pos + 1 < cap) dst[pos++] = *s++;
    return pos;
}

static usize append_u64(char *dst, usize pos, usize cap, u64 v) {
    char tmp[24];
    int n = 0;
    if (v == 0) tmp[n++] = '0';
    else while (v > 0) { tmp[n++] = (char)('0' + (v % 10)); v /= 10; }
    while (n > 0 && pos + 1 < cap) dst[pos++] = tmp[--n];
    return pos;
}

u32 sched_snapshot(char *buf, usize max_len) {
    if (!buf || max_len == 0) return 0;
    u64 flags = spin_lock_irqsave(&g_sched_lock);
    usize pos = 0;
    for (Thread *t = g_all_head; t && pos + 64 < max_len; t = t->all_next) {
        pos = append_str(buf, pos, max_len, "  pid=");
        pos = append_u64(buf, pos, max_len, t->proc ? t->proc->pid : 0);
        pos = append_str(buf, pos, max_len, " tid=");
        pos = append_u64(buf, pos, max_len, t->tid);
        pos = append_str(buf, pos, max_len, " [");
        pos = append_str(buf, pos, max_len, state_name(t->state));
        pos = append_str(buf, pos, max_len, "] ");
        pos = append_str(buf, pos, max_len, t->proc ? t->proc->name : "kernel");
        pos = append_str(buf, pos, max_len, "/");
        pos = append_str(buf, pos, max_len, t->name);
        pos = append_str(buf, pos, max_len, "\n");
    }
    buf[pos] = 0;
    spin_unlock_irqrestore(&g_sched_lock, flags);
    return (u32)pos;
}

NORETURN void sched_start_ap(CpuLocal *cpu) {
    cli();
    static u64 s_ap_boot_rsp[MAX_CPUS];
    spin_lock(&g_sched_lock);
    Thread *first = cpu->idle;
    first->state = THREAD_RUNNING;
    cpu->current = first;
    cpu->kstack_top = first->kstack_top;
    gdt_set_kernel_stack(cpu, first->kstack_top);
    write_cr3(vmm_kernel_pml4());
    context_switch(&s_ap_boot_rsp[cpu->index], first->context_rsp);
    kpanic("sched_start_ap returned");
}

NORETURN void sched_start_bsp(void) {
    cli();
    CpuLocal *bsp = smp_cpu(0);
    __atomic_store_n(&g_sched_go, true, __ATOMIC_RELEASE);

    spin_lock(&g_sched_lock);
    Thread *first = dequeue_ready_locked();
    if (!first) first = bsp->idle;

    static u64 s_bsp_boot_rsp = 0;
    first->state = THREAD_RUNNING;
    bsp->current = first;
    bsp->kstack_top = first->kstack_top;
    gdt_set_kernel_stack(bsp, first->kstack_top);

    u64 next_cr3 = first->proc ? first->proc->pml4_phys : vmm_kernel_pml4();
    write_cr3(next_cr3);
    fxrstor(first->fpu_state);

    context_switch(&s_bsp_boot_rsp, first->context_rsp);
    kpanic("sched_start_bsp returned unexpectedly");
}
