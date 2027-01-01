#include "process.h"
#include "elf_load.h"
#include "gpu/intel_xe.h"
#include "sched/sched.h"
#include "sched/thread.h"
#include "mm/heap.h"
#include "mm/pmm.h"
#include "mm/vmm.h"
#include "lib/string.h"

static u32 g_next_pid = 1;

static void process_destroy(CapObject *obj) {
    Process *p = (Process *)obj;
    intel_xe_on_process_exit(p->pid);
    cap_table_destroy(&p->caps);
    vmm_destroy_user_pml4(p->pml4_phys);
    process_release_all_vmas(p);
    elf_free_proc_syms(p);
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
    if (!proc || num_pages == 0 || !out_top_va) return false;
    u64 size = num_pages * PAGE_SIZE;
    u64 flags = spin_lock_irqsave(&proc->lock);
    u64 prev_next = proc->next_stack_va;
    if (prev_next < size + 2 * PAGE_SIZE + 0x00007FFF00000000ULL) {
        spin_unlock_irqrestore(&proc->lock, flags);
        return false;
    }
    u64 base = prev_next - size;
    proc->next_stack_va = base - 2 * PAGE_SIZE; /* guard pages */

    for (usize i = 0; i < num_pages; i++) {
        u64 frame = pmm_alloc_zero();
        if (!frame || !vmm_map_page(proc->pml4_phys, base + i * PAGE_SIZE, frame,
                                    PTE_USER | PTE_RW | PTE_NX | PTE_OWNED)) {
            if (frame) pmm_free_frame(frame);
            for (usize j = 0; j < i; j++) {
                u64 va = base + j * PAGE_SIZE;
                u64 pa = vmm_virt_to_phys(proc->pml4_phys, va);
                vmm_unmap_page(proc->pml4_phys, va);
                if (pa) pmm_free_frame(pa & PTE_ADDR_MASK);
            }
            proc->next_stack_va = prev_next;
            spin_unlock_irqrestore(&proc->lock, flags);
            return false;
        }
    }
    spin_unlock_irqrestore(&proc->lock, flags);
    *out_top_va = base + size;
    return true;
}

bool process_vma_overlaps_locked(Process *proc, u64 va, usize size) {
    if (size == 0 || size > (~0ULL) - va) return true;
    u64 end = va + size;
    for (u32 i = 0; i < PROC_MAX_VMAS; i++) {
        if (!proc->vmas[i].used) continue;
        u64 vs = proc->vmas[i].va;
        u64 ve = vs + proc->vmas[i].size;
        if (va < ve && end > vs) return true;
    }
    for (usize off = 0; off < size; off += PAGE_SIZE) {
        if (vmm_virt_to_phys(proc->pml4_phys, va + off) != 0) return true;
    }
    return false;
}

i64 process_vma_add_locked(Process *proc, u64 va, usize size, CapObject *obj, u32 prot) {
    for (u32 i = 0; i < PROC_MAX_VMAS; i++) {
        if (!proc->vmas[i].used) {
            if (obj) cap_obj_ref(obj);
            proc->vmas[i].va = va;
            proc->vmas[i].size = size;
            proc->vmas[i].obj = obj;
            proc->vmas[i].prot = prot;
            proc->vmas[i].used = true;
            return OLIVE_OK;
        }
    }
    return OLIVE_ERR_FULL;
}

i64 process_unmap_vma(Process *proc, u64 va, usize size) {
    if (!proc || va == 0 || va >= 0x0000800000000000ULL || !IS_ALIGNED(va, PAGE_SIZE)) {
        return OLIVE_ERR_INVAL;
    }
    if (size == 0 || size > (~0ULL) - (PAGE_SIZE - 1)) {
        return OLIVE_ERR_INVAL;
    }
    usize aligned_sz = ALIGN_UP(size, PAGE_SIZE);

    CapObject *obj = NULL;
    u64 flags = spin_lock_irqsave(&proc->lock);
    bool found = false;
    for (u32 i = 0; i < PROC_MAX_VMAS; i++) {
        if (proc->vmas[i].used && proc->vmas[i].va == va && proc->vmas[i].size == aligned_sz) {
            obj = proc->vmas[i].obj;
            proc->vmas[i].va = 0;
            proc->vmas[i].size = 0;
            proc->vmas[i].obj = NULL;
            proc->vmas[i].prot = 0;
            proc->vmas[i].used = false;
            found = true;
            break;
        }
    }
    if (!found) {
        spin_unlock_irqrestore(&proc->lock, flags);
        return OLIVE_ERR_INVAL;
    }
    usize pages = aligned_sz / PAGE_SIZE;
    for (usize i = 0; i < pages; i++) {
        vmm_unmap_page(proc->pml4_phys, va + (u64)i * PAGE_SIZE);
    }
    spin_unlock_irqrestore(&proc->lock, flags);

    vmm_tlb_shootdown(proc->pml4_phys, va, pages);
    if (obj) cap_obj_unref(obj);
    return OLIVE_OK;
}

void process_release_all_vmas(Process *proc) {
    for (u32 i = 0; i < PROC_MAX_VMAS; i++) {
        if (proc->vmas[i].used) {
            CapObject *obj = proc->vmas[i].obj;
            proc->vmas[i].va = 0;
            proc->vmas[i].size = 0;
            proc->vmas[i].obj = NULL;
            proc->vmas[i].prot = 0;
            proc->vmas[i].used = false;
            if (obj) cap_obj_unref(obj);
        }
    }
}

void process_kill_descendants(u32 parent_pid, i64 exit_code) {
    if (parent_pid == 0) return;
    u32 pid_q[32];
    u32 qh = 0, qt = 0;
    pid_q[qt++] = parent_pid;

    while (qh < qt) {
        u32 ppid = pid_q[qh++];
        Process *children[16];
        u32 cnt = sched_collect_children(ppid, children, 16);
        for (u32 i = 0; i < cnt; i++) {
            Process *child = children[i];
            if (!__atomic_exchange_n(&child->killed, true, __ATOMIC_ACQ_REL)) {
                child->exit_code = exit_code;
                sched_kill_process_others(child, exit_code);
                intel_xe_on_process_exit(child->pid);
                cap_table_destroy(&child->caps);
                if (qt < 32) {
                    pid_q[qt++] = child->pid;
                }
            }
            cap_obj_unref(&child->header);
        }
    }
}

void process_kill(Process *p, i64 exit_code) {
    if (!p) return;
    bool first = !__atomic_exchange_n(&p->killed, true, __ATOMIC_ACQ_REL);
    if (first) {
        p->exit_code = exit_code;
    }
    sched_kill_process_others(p, exit_code);
    intel_xe_on_process_exit(p->pid);
    cap_table_destroy(&p->caps);
    process_kill_descendants(p->pid, exit_code);
}

NORETURN void process_fault_current(Process *p, u32 vec, u64 rip, u64 cr2) {
    i64 code = -(i64)(128U + vec);
    if (p) {
        p->crashed = true;
        __atomic_store_n(&p->killed, true, __ATOMIC_RELEASE);
        p->fault_vec = vec;
        p->fault_rip = rip;
        p->fault_cr2 = cr2;
        p->exit_code = code;
        sched_kill_process_others(p, code);
        intel_xe_on_process_exit(p->pid);
        cap_table_destroy(&p->caps);
        process_kill_descendants(p->pid, code);
    }
    thread_exit_current(code);
}
