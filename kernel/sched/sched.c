#include "sched.h"
#include "smp/smp.h"
#include "arch/x86_64/cpu.h"
#include "arch/x86_64/gdt.h"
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

static void idle_thread_fn(void *arg) {
    (void)arg;
    for (;;) {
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

void sched_sleep_ms(u64 ms) {
    u64 flags = spin_lock_irqsave(&g_sched_lock);
    CpuLocal *cpu = smp_current();
    cpu->current->wake_time_ns = timer_now_ns() + ms * 1000000ULL;
    cpu->current->state = THREAD_SLEEPING;
    reschedule_locked(false);
    irq_restore(flags);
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
    Thread *cur = cpu->current;
    if (cur->kill_pending && cur->state == THREAD_RUNNING) {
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
        irq_restore(flags);
        return;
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
        if (cur->kill_pending || (cur->proc && cur->proc->killed)) {
            Thread **pp = &target->join_waiters;
            while (*pp) {
                if (*pp == cur) {
                    *pp = cur->wait_next;
                    cur->wait_next = NULL;
                    break;
                }
                pp = &(*pp)->wait_next;
            }
            spin_unlock_irqrestore(&g_sched_lock, flags);
            return OLIVE_ERR_CLOSED;
        }
    }
    i64 code = target->exit_code;
    spin_unlock_irqrestore(&g_sched_lock, flags);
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
    /* Ensure no CPU is still actively executing on target's kernel stack */
    for (int spin = 0; spin < 200000; spin++) {
        u64 flags = spin_lock_irqsave(&g_sched_lock);
        if (target->state != THREAD_ZOMBIE) {
            spin_unlock_irqrestore(&g_sched_lock, flags);
            return;
        }
        bool active = false;
        u32 ncpus = smp_cpu_count();
        for (u32 i = 0; i < ncpus; i++) {
            CpuLocal *c = smp_cpu(i);
            if (c && c->current == target) {
                active = true;
                break;
            }
        }
        if (active) {
            spin_unlock_irqrestore(&g_sched_lock, flags);
            cpu_pause();
            continue;
        }
        Thread **pp = &g_all_head;
        bool removed = false;
        while (*pp) {
            if (*pp == target) {
                *pp = target->all_next;
                target->all_next = NULL;
                removed = true;
                break;
            }
            pp = &(*pp)->all_next;
        }
        spin_unlock_irqrestore(&g_sched_lock, flags);
        if (removed) {
            if (target->proc) cap_obj_unref(&target->proc->header);
            kfree(target->kstack_base);
            kfree(target);
        }
        return;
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
