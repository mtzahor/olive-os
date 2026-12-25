#include "process.h"
#include "sched/sched.h"
#include "mm/heap.h"
#include "mm/pmm.h"
#include "mm/vmm.h"
#include "lib/string.h"

static u32 g_next_pid = 1;

static void process_destroy(CapObject *obj) {
    Process *p = (Process *)obj;
    cap_table_destroy(&p->caps);
    vmm_destroy_user_pml4(p->pml4_phys);
    kfree(p);
}

Process *process_create(const char *name) {
    Process *p = (Process *)kzalloc(sizeof(Process));
    if (!p) return NULL;
    p->pml4_phys = vmm_create_user_pml4();
    if (!p->pml4_phys) {
        kfree(p);
        return NULL;
    }
    spin_init(&p->lock);
    cap_obj_init(&p->header, CAP_PROCESS, process_destroy);
    cap_table_init(&p->caps);
    p->pid = __atomic_fetch_add(&g_next_pid, 1, __ATOMIC_RELAXED);
    p->next_mmap_va = 0x0000000010000000ULL;
    p->next_stack_va = 0x00007FFFF0000000ULL;
    strncpy(p->name, name ? name : "unnamed", sizeof(p->name) - 1);
    return p;
}

bool process_alloc_user_stack(Process *proc, usize num_pages, u64 *out_top_va) {
    u64 size = num_pages * PAGE_SIZE;
    u64 flags = spin_lock_irqsave(&proc->lock);
    if (proc->next_stack_va < size + 0x0000000100000000ULL) {
        spin_unlock_irqrestore(&proc->lock, flags);
        return false;
    }
    u64 base = proc->next_stack_va - size;
    proc->next_stack_va = base - 2 * PAGE_SIZE; /* guard pages */
    spin_unlock_irqrestore(&proc->lock, flags);

    for (usize i = 0; i < num_pages; i++) {
        u64 frame = pmm_alloc_zero();
        if (!frame) return false;
        if (!vmm_map_page(proc->pml4_phys, base + i * PAGE_SIZE, frame,
                          PTE_USER | PTE_RW | PTE_NX | PTE_OWNED)) {
            pmm_free_frame(frame);
            return false;
        }
    }
    *out_top_va = base + size;
    return true;
}

void process_kill(Process *p, i64 exit_code) {
    if (!p) return;
    p->killed = true;
    p->exit_code = exit_code;
    sched_kill_process_others(p, exit_code);
    cap_table_destroy(&p->caps);
}

NORETURN void process_fault_current(Process *p, u32 vec, u64 rip, u64 cr2) {
    i64 code = -(i64)(128U + vec);
    if (p) {
        p->crashed = true;
        p->killed = true;
        p->fault_vec = vec;
        p->fault_rip = rip;
        p->fault_cr2 = cr2;
        p->exit_code = code;
        sched_kill_process_others(p, code);
        cap_table_destroy(&p->caps);
    }
    sched_set_zombie_and_exit(code);
}
