#include "thread.h"
#include "sched.h"
#include "mm/heap.h"
#include "arch/x86_64/cpu.h"
#include "lib/string.h"

extern void thread_entry_trampoline(void);
extern NORETURN void enter_usermode(u64 entry_va, u64 user_rsp, u64 arg);

static u32 g_next_tid = 1;

static void thread_destroy(CapObject *obj) {
    Thread *t = (Thread *)obj;
    sched_reap_thread(t);
}

static void init_initial_context(Thread *t) {
    u64 *sp = (u64 *)t->kstack_top;
    *--sp = (u64)thread_entry_trampoline; /* return address for context_switch */
    *--sp = 0; /* rbp */
    *--sp = 0; /* rbx */
    *--sp = 0; /* r12 */
    *--sp = 0; /* r13 */
    *--sp = 0; /* r14 */
    *--sp = 0; /* r15 */
    t->context_rsp = (u64)sp;
}

static Thread *alloc_base_thread(const char *name, Process *proc, bool is_user) {
    Thread *t = (Thread *)kzalloc(sizeof(Thread));
    if (!t) return NULL;
    t->kstack_base = (u8 *)kzalloc(THREAD_KSTACK_SIZE);
    if (!t->kstack_base) {
        kfree(t);
        return NULL;
    }
    cap_obj_init(&t->header, CAP_THREAD, thread_destroy);
    t->tid = __atomic_fetch_add(&g_next_tid, 1, __ATOMIC_RELAXED);
    strncpy(t->name, name ? name : "thread", sizeof(t->name) - 1);
    t->proc = proc;
    if (proc) cap_obj_ref(&proc->header);
    t->is_user = is_user;
    t->state = THREAD_READY;
    t->kstack_top = ALIGN_DOWN((u64)(t->kstack_base + THREAD_KSTACK_SIZE), 16);
    /* Initialize clean FXSAVE image: FCW=0x037F (x87 default), MXCSR=0x1F80 (all masked) */
    memset(t->fpu_state, 0, sizeof(t->fpu_state));
    *(u16 *)(t->fpu_state + 0) = 0x037F;
    *(u32 *)(t->fpu_state + 24) = 0x1F80;
    init_initial_context(t);
    return t;
}

Thread *thread_create_kernel(const char *name, KernelThreadFn fn, void *arg) {
    Thread *t = alloc_base_thread(name, NULL, false);
    if (!t) return NULL;
    t->kfn = fn;
    t->karg = arg;
    sched_add_thread(t);
    return t;
}

Thread *thread_create_user(const char *name, Process *proc, u64 entry_va, u64 user_rsp, u64 arg) {
    Thread *t = alloc_base_thread(name, proc, true);
    if (!t) return NULL;
    t->user_entry = entry_va;
    /* Preserve 16n for ELF _start and 16n+8 for C thread entrypoints */
    t->user_rsp = user_rsp & ~0x7ULL;
    t->user_arg = arg;
    sched_add_thread(t);
    return t;
}

/* Called from thread_entry_trampoline with IF=0 and g_sched_lock held */
void thread_start_current(void) {
    sched_after_switch();
    Thread *cur = sched_current();
    if (cur->kill_pending || (cur->proc && cur->proc->killed)) {
        thread_exit_current(cur->exit_code);
    }
    if (cur->is_user) {
        enter_usermode(cur->user_entry, cur->user_rsp, cur->user_arg);
    } else {
        sti();
        cur->kfn(cur->karg);
        thread_exit_current(0);
    }
}

NORETURN void thread_exit_current(i64 code) {
    sched_set_zombie_and_exit(code);
}

i64 thread_join(Thread *target) {
    return sched_join_thread(target);
}
