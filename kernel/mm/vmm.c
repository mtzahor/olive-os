#include "vmm.h"
#include "pmm.h"
#include "arch/x86_64/cpu.h"
#include "arch/x86_64/idt.h"
#include "acpi/apic.h"
#include "smp/smp.h"
#include "time/timer.h"
#include "lib/string.h"
#include "console/kprintf.h"
#include "sync/spinlock.h"

static Spinlock g_mmio_lock = SPINLOCK_INIT;
static u64 g_kernel_pml4 = 0;
static u64 g_mmio_next = MMIO_VIRT_BASE;

/* Cross-core TLB shootdown rendezvous state (generation + per-CPU ack) */
#define TLB_MAX_TRACKED_CPUS 64U
static volatile u32   g_tlb_busy = 0;
static volatile u64   g_tlb_gen = 0;
static volatile u64   g_tlb_ack[TLB_MAX_TRACKED_CPUS];
static volatile u64   g_tlb_pml4 = 0;
static volatile u64   g_tlb_va = 0;
static volatile usize g_tlb_pages = 0;

static inline u64 *get_table(u64 phys) {
    return (u64 *)phys_to_virt(phys);
}

void vmm_invlpg(u64 virt) {
    __asm__ volatile("invlpg (%0)" :: "r"(virt) : "memory");
}

static u64 ensure_table(u64 *parent, u64 idx, bool user) {
    u64 entry = __atomic_load_n(&parent[idx], __ATOMIC_ACQUIRE);
    if (entry & PTE_P) {
        if (entry & PTE_PS) return 0; /* cannot descend into huge page */
        if (user && !(entry & PTE_USER)) {
            __atomic_or_fetch(&parent[idx], PTE_USER, __ATOMIC_ACQ_REL);
        }
        return entry & PTE_ADDR_MASK;
    }
    u64 next = pmm_alloc_zero();
    if (next == 0) return 0;
    u64 flags = PTE_P | PTE_RW | (user ? PTE_USER : 0);
    __atomic_store_n(&parent[idx], next | flags, __ATOMIC_RELEASE);
    return next;
}

void vmm_init(void) {
    u64 boot_cr3 = read_cr3() & PTE_ADDR_MASK;
    u64 *boot_pml4 = get_table(boot_cr3);

    g_kernel_pml4 = pmm_alloc_zero();
    kassert(g_kernel_pml4 != 0);
    u64 *kpml4 = get_table(g_kernel_pml4);

    /* Copy upper-half mappings (HHDM, FB_VIRT, KERNEL_BASE) and drop identity map */
    for (u32 i = 256; i < 512; i++) {
        kpml4[i] = boot_pml4[i];
    }

    /* Pre-allocate top-level PDPTs for MMIO and kernel heap so all user
     * address spaces share future MMIO/heap growth automatically. */
    kassert(ensure_table(kpml4, (MMIO_VIRT_BASE >> 39) & 0x1FF, false) != 0);
    kassert(ensure_table(kpml4, (HEAP_VIRT_BASE >> 39) & 0x1FF, false) != 0);

    write_cr3(g_kernel_pml4);
}

u64 vmm_kernel_pml4(void) {
    return g_kernel_pml4;
}

u64 vmm_create_user_pml4(void) {
    u64 pml4_phys = pmm_alloc_zero();
    if (pml4_phys == 0) return 0;
    u64 *dst = get_table(pml4_phys);
    const u64 *src = get_table(g_kernel_pml4);
    /* Share kernel upper half (supervisor-only, Ring 3 cannot access) */
    for (u32 i = 256; i < 512; i++) {
        dst[i] = src[i];
    }
    return pml4_phys;
}

static void free_pt_level(u64 table_phys, int level) {
    u64 *t = get_table(table_phys);
    if (level > 1) {
        for (u32 i = 0; i < 512; i++) {
            u64 e = t[i];
            if ((e & PTE_P) && !(e & PTE_PS)) {
                free_pt_level(e & PTE_ADDR_MASK, level - 1);
            }
        }
    } else {
        for (u32 i = 0; i < 512; i++) {
            u64 e = t[i];
            if ((e & PTE_P) && (e & PTE_OWNED)) {
                pmm_free_frame(e & PTE_ADDR_MASK);
            }
        }
    }
    pmm_free_frame(table_phys);
}

void vmm_destroy_user_pml4(u64 pml4_phys) {
    if (pml4_phys == 0 || pml4_phys == g_kernel_pml4) return;
    if ((read_cr3() & PTE_ADDR_MASK) == pml4_phys) {
        write_cr3(g_kernel_pml4);
    }
    u64 *pml4 = get_table(pml4_phys);
    for (u32 i = 0; i < 256; i++) {
        u64 e = pml4[i];
        if ((e & PTE_P) && !(e & PTE_PS)) {
            free_pt_level(e & PTE_ADDR_MASK, 3);
        }
    }
    pmm_free_frame(pml4_phys);
}

bool vmm_map_page(u64 pml4_phys, u64 virt, u64 phys, u64 flags) {
    bool user = (flags & PTE_USER) != 0;
    u64 *pml4 = get_table(pml4_phys);

    u64 pdpt_phys = ensure_table(pml4, (virt >> 39) & 0x1FF, user);
    if (!pdpt_phys) return false;
    u64 pd_phys = ensure_table(get_table(pdpt_phys), (virt >> 30) & 0x1FF, user);
    if (!pd_phys) return false;
    u64 pt_phys = ensure_table(get_table(pd_phys), (virt >> 21) & 0x1FF, user);
    if (!pt_phys) return false;

    u64 *pt = get_table(pt_phys);
    __atomic_store_n(&pt[(virt >> 12) & 0x1FF], (phys & PTE_ADDR_MASK) | flags | PTE_P, __ATOMIC_RELEASE);
    if ((read_cr3() & PTE_ADDR_MASK) == pml4_phys) {
        vmm_invlpg(virt);
    }
    return true;
}

void vmm_unmap_page(u64 pml4_phys, u64 virt) {
    u64 *pml4 = get_table(pml4_phys);
    u64 e = pml4[(virt >> 39) & 0x1FF];
    if (!(e & PTE_P)) return;
    u64 *pdpt = get_table(e & PTE_ADDR_MASK);
    e = pdpt[(virt >> 30) & 0x1FF];
    if (!(e & PTE_P) || (e & PTE_PS)) return;
    u64 *pd = get_table(e & PTE_ADDR_MASK);
    e = pd[(virt >> 21) & 0x1FF];
    if (!(e & PTE_P) || (e & PTE_PS)) return;
    u64 *pt = get_table(e & PTE_ADDR_MASK);
    __atomic_store_n(&pt[(virt >> 12) & 0x1FF], 0ULL, __ATOMIC_RELEASE);
    if ((read_cr3() & PTE_ADDR_MASK) == pml4_phys) {
        vmm_invlpg(virt);
    }
}

static u64 get_pte(u64 pml4_phys, u64 virt) {
    u64 *pml4 = get_table(pml4_phys);
    u64 e = pml4[(virt >> 39) & 0x1FF];
    if (!(e & PTE_P)) return 0;
    u64 *pdpt = get_table(e & PTE_ADDR_MASK);
    e = pdpt[(virt >> 30) & 0x1FF];
    if (!(e & PTE_P)) return 0;
    if (e & PTE_PS) return e;
    u64 *pd = get_table(e & PTE_ADDR_MASK);
    e = pd[(virt >> 21) & 0x1FF];
    if (!(e & PTE_P)) return 0;
    if (e & PTE_PS) return e;
    u64 *pt = get_table(e & PTE_ADDR_MASK);
    return pt[(virt >> 12) & 0x1FF];
}

u64 vmm_virt_to_phys(u64 pml4_phys, u64 virt) {
    u64 *pml4 = get_table(pml4_phys);
    u64 e = pml4[(virt >> 39) & 0x1FF];
    if (!(e & PTE_P)) return 0;
    u64 *pdpt = get_table(e & PTE_ADDR_MASK);
    e = pdpt[(virt >> 30) & 0x1FF];
    if (!(e & PTE_P)) return 0;
    if (e & PTE_PS) return (e & 0x000FFFFFC0000000ULL) | (virt & 0x3FFFFFFFULL);
    u64 *pd = get_table(e & PTE_ADDR_MASK);
    e = pd[(virt >> 21) & 0x1FF];
    if (!(e & PTE_P)) return 0;
    if (e & PTE_PS) return (e & 0x000FFFFFFFE00000ULL) | (virt & 0x1FFFFFULL);
    u64 *pt = get_table(e & PTE_ADDR_MASK);
    e = pt[(virt >> 12) & 0x1FF];
    if (!(e & PTE_P)) return 0;
    return (e & PTE_ADDR_MASK) | (virt & 0xFFFULL);
}

void *vmm_map_mmio(u64 phys, usize size) {
    u64 off = phys & (PAGE_SIZE - 1);
    u64 p_start = ALIGN_DOWN(phys, PAGE_SIZE);
    u64 total = ALIGN_UP(off + size, PAGE_SIZE);

    u64 flags = spin_lock_irqsave(&g_mmio_lock);
    u64 v_base = g_mmio_next;
    g_mmio_next += total + PAGE_SIZE; /* 1 guard page between mappings */

    for (u64 i = 0; i < total; i += PAGE_SIZE) {
        if (!vmm_map_page(g_kernel_pml4, v_base + i, p_start + i,
                          PTE_RW | PTE_PCD | PTE_PWT | PTE_NX)) {
            spin_unlock_irqrestore(&g_mmio_lock, flags);
            kpanic("VMM: failed to map MMIO phys=0x%lx", p_start + i);
        }
    }
    spin_unlock_irqrestore(&g_mmio_lock, flags);
    return (void *)(v_base + off);
}

void vmm_upgrade_fb_wc(u64 fb_virt, usize size) {
    u64 start = ALIGN_DOWN(fb_virt, PAGE_SIZE);
    u64 end = ALIGN_UP(fb_virt + size, PAGE_SIZE);
    for (u64 va = start; va < end; va += PAGE_SIZE) {
        u64 pa = vmm_virt_to_phys(g_kernel_pml4, va);
        if (pa == 0) continue;
        /* PAT=1, PCD=0, PWT=0 selects IA32_PAT entry PA4 = Write-Combining */
        vmm_map_page(g_kernel_pml4, va, pa, PTE_RW | PTE_PAT4K | PTE_NX);
    }
}

bool vmm_validate_user_range(u64 pml4_phys, u64 va, usize len, bool require_write) {
    if (len == 0) return true;
    /* Reject non-canonical or kernel-half addresses */
    if (va >= 0x0000800000000000ULL) return false;
    if (va + len < va) return false;
    if (va + len > 0x0000800000000000ULL) return false;

    u64 cur = ALIGN_DOWN(va, PAGE_SIZE);
    u64 end = ALIGN_UP(va + len, PAGE_SIZE);
    for (; cur < end; cur += PAGE_SIZE) {
        u64 pte = get_pte(pml4_phys, cur);
        if (!(pte & PTE_P) || !(pte & PTE_USER)) return false;
        if (require_write && !(pte & PTE_RW)) return false;
    }
    return true;
}

static void local_flush_tlb_range(u64 va, usize num_pages) {
    if (num_pages > 0 && num_pages <= 16) {
        for (usize i = 0; i < num_pages; i++) {
            vmm_invlpg(va + (u64)i * PAGE_SIZE);
        }
    } else {
        write_cr3(read_cr3());
    }
}

static void tlb_shootdown_isr(InterruptFrame *frame) {
    (void)frame;
    u64 gen = __atomic_load_n(&g_tlb_gen, __ATOMIC_ACQUIRE);
    u64 pml4 = __atomic_load_n(&g_tlb_pml4, __ATOMIC_ACQUIRE);
    u64 va = __atomic_load_n(&g_tlb_va, __ATOMIC_RELAXED);
    usize pages = __atomic_load_n(&g_tlb_pages, __ATOMIC_RELAXED);
    if (pml4 == 0 || (read_cr3() & PTE_ADDR_MASK) == pml4) {
        local_flush_tlb_range(va, pages);
    }
    apic_eoi();
    CpuLocal *cpu = smp_current();
    if (cpu && cpu->index < TLB_MAX_TRACKED_CPUS) {
        __atomic_store_n(&g_tlb_ack[cpu->index], gen, __ATOMIC_RELEASE);
    }
}

void vmm_init_tlb_shootdown(void) {
    idt_register_handler(IRQ_VEC_TLB_SHOOTDOWN, tlb_shootdown_isr);
}

void vmm_tlb_shootdown(u64 pml4_phys, u64 va, usize num_pages) {
    if (pml4_phys == 0 || (read_cr3() & PTE_ADDR_MASK) == pml4_phys) {
        local_flush_tlb_range(va, num_pages);
    }
    if (smp_online_count() <= 1) return;

    bool was_if = (read_rflags() & (1ULL << 9)) != 0;
    for (;;) {
        u32 expected = 0;
        if (__atomic_compare_exchange_n(&g_tlb_busy, &expected, 1,
                                        false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
            break;
        }
        /* Keep interrupts enabled while waiting only if caller entered with IF=1 */
        if (was_if) sti();
        cpu_pause();
    }
    cli();

    u32 online = smp_online_count();
    if (online > 1) {
        CpuLocal *self = smp_current();
        u32 self_idx = self ? self->index : TLB_MAX_TRACKED_CPUS;
        u32 ncpus = smp_cpu_count();
        if (ncpus > TLB_MAX_TRACKED_CPUS) ncpus = TLB_MAX_TRACKED_CPUS;

        __atomic_store_n(&g_tlb_pml4, pml4_phys, __ATOMIC_RELEASE);
        __atomic_store_n(&g_tlb_va, va, __ATOMIC_RELEASE);
        __atomic_store_n(&g_tlb_pages, num_pages, __ATOMIC_RELEASE);
        u64 gen = __atomic_add_fetch(&g_tlb_gen, 1ULL, __ATOMIC_RELEASE);

        apic_broadcast_ipi(IRQ_VEC_TLB_SHOOTDOWN);

        u64 deadline = timer_now_ns() + 50000000ULL; /* 50ms safety bound */
        for (;;) {
            bool all_acked = true;
            for (u32 i = 0; i < ncpus; i++) {
                if (i == self_idx) continue;
                CpuLocal *c = smp_cpu(i);
                if (!c || !c->online) continue;
                if (__atomic_load_n(&g_tlb_ack[i], __ATOMIC_ACQUIRE) < gen) {
                    all_acked = false;
                    break;
                }
            }
            if (all_acked || timer_now_ns() >= deadline) break;
            cpu_pause();
        }
    }

    __atomic_store_n(&g_tlb_busy, 0, __ATOMIC_RELEASE);
    if (was_if) sti();
    else cli();
}
