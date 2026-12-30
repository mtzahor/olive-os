#include "smp.h"
#include "acpi/apic.h"
#include "arch/x86_64/cpu.h"
#include "arch/x86_64/gdt.h"
#include "arch/x86_64/idt.h"
#include "mm/pmm.h"
#include "mm/vmm.h"
#include "mm/heap.h"
#include "sched/sched.h"
#include "time/timer.h"
#include "console/kprintf.h"
#include "lib/string.h"

#define AP_TRAMPOLINE_PHYS 0x8000ULL
#define AP_MAILBOX_PHYS    0x8F00ULL
#define AP_SIPI_VECTOR     ((u8)(AP_TRAMPOLINE_PHYS >> 12))

typedef struct {
    u64 cr3;
    u64 stack_top;
    u64 entry_fn;
    u64 cpu_ptr;
} PACKED ApMailbox;

extern u8 ap_trampoline_start[];
extern u8 ap_trampoline_end[];
extern void syscall_init(void);

static CpuLocal g_cpus[MAX_CPUS];
static u32 g_cpu_count = 0;
static u32 g_bsp_apic_id = 0;
static volatile u32 g_online_count = 0;

static void install_gs_base(CpuLocal *cpu) {
    cpu->self = cpu;
    wrmsr(MSR_IA32_GS_BASE, (u64)cpu);
    wrmsr(MSR_IA32_KERNEL_GS, 0);
}

void smp_init_bsp(void) {
    memset(g_cpus, 0, sizeof(g_cpus));
    g_bsp_apic_id = apic_id();

    const AcpiInfo *ac = acpi_info();
    if (ac->cpu_count == 0) {
        g_cpu_count = 1;
        g_cpus[0].index = 0;
        g_cpus[0].apic_id = g_bsp_apic_id;
        g_cpus[0].is_bsp = true;
        g_cpus[0].online = true;
    } else {
        g_cpu_count = ac->cpu_count;
        u32 bsp_idx = 0;
        for (u32 i = 0; i < g_cpu_count; i++) {
            g_cpus[i].index = i;
            g_cpus[i].apic_id = ac->cpus[i].apic_id;
            g_cpus[i].is_bsp = (ac->cpus[i].apic_id == g_bsp_apic_id);
            g_cpus[i].online = g_cpus[i].is_bsp;
            if (g_cpus[i].is_bsp) bsp_idx = i;
        }
        /* Keep BSP at index 0 for predictable per-CPU indexing */
        if (bsp_idx != 0) {
            CpuLocal tmp = g_cpus[0];
            g_cpus[0] = g_cpus[bsp_idx];
            g_cpus[bsp_idx] = tmp;
            g_cpus[0].index = 0;
            g_cpus[bsp_idx].index = bsp_idx;
        }
    }

    gdt_init_cpu(&g_cpus[0]);
    install_gs_base(&g_cpus[0]);
    g_online_count = 1;
}

/* C entry point executed by each Application Processor in higher-half 64-bit mode */
NORETURN void ap_main(CpuLocal *cpu) {
    /* Guard against duplicate SIPI delivery waking the same AP twice */
    if (__atomic_exchange_n(&cpu->ap_entered, true, __ATOMIC_ACQ_REL)) {
        for (;;) {
            cli();
            hlt();
        }
    }

    /* Switch immediately to the shared kernel PML4 (drops temp identity map) */
    write_cr3(vmm_kernel_pml4());

    cpu_init_common();
    gdt_init_cpu(cpu);
    idt_load();
    install_gs_base(cpu);
    syscall_init();

    apic_init_ap();
    sched_init_ap(cpu);
    timer_init_ap();

    sched_start_ap(cpu);
}

void smp_mark_ap_online(CpuLocal *cpu) {
    if (!cpu || cpu->is_bsp) return;
    if (!__atomic_exchange_n(&cpu->online, true, __ATOMIC_ACQ_REL)) {
        __atomic_fetch_add(&g_online_count, 1, __ATOMIC_ACQ_REL);
    }
}

static u64 build_ap_pml4(void) {
    /* Must reside below 4 GiB so 32-bit protected mode can load CR3 */
    u64 pml4_phys = pmm_alloc_zero_below(0x100000000ULL);
    kassert(pml4_phys != 0 && pml4_phys < 0x100000000ULL);
    u64 *ap_pml4 = (u64 *)phys_to_virt(pml4_phys);
    const u64 *kpml4 = (const u64 *)phys_to_virt(vmm_kernel_pml4());

    for (u32 i = 256; i < 512; i++) {
        ap_pml4[i] = kpml4[i];
    }

    u64 pdpt_phys = pmm_alloc_zero();
    kassert(pdpt_phys != 0);
    u64 *pdpt = (u64 *)phys_to_virt(pdpt_phys);
    ap_pml4[0] = pdpt_phys | PTE_P | PTE_RW;

    for (u32 g = 0; g < 4; g++) {
        u64 pd_phys = pmm_alloc_zero();
        kassert(pd_phys != 0);
        u64 *pd = (u64 *)phys_to_virt(pd_phys);
        pdpt[g] = pd_phys | PTE_P | PTE_RW;
        for (u32 m = 0; m < 512; m++) {
            u64 pa = ((u64)g << 30) | ((u64)m << 21);
            pd[m] = pa | PTE_P | PTE_RW | PTE_PS;
        }
    }
    return pml4_phys;
}

static void free_ap_pml4(u64 pml4_phys) {
    u64 *ap_pml4 = (u64 *)phys_to_virt(pml4_phys);
    if (ap_pml4[0] & PTE_P) {
        u64 pdpt_phys = ap_pml4[0] & PTE_ADDR_MASK;
        u64 *pdpt = (u64 *)phys_to_virt(pdpt_phys);
        for (u32 g = 0; g < 4; g++) {
            if (pdpt[g] & PTE_P) {
                pmm_free_frame(pdpt[g] & PTE_ADDR_MASK);
            }
        }
        pmm_free_frame(pdpt_phys);
    }
    pmm_free_frame(pml4_phys);
}

void smp_start_aps(void) {
    if (g_cpu_count <= 1) return;

    usize tramp_len = (usize)(ap_trampoline_end - ap_trampoline_start);
    kassert(tramp_len > 0 && tramp_len < (AP_MAILBOX_PHYS - AP_TRAMPOLINE_PHYS));

    u64 ap_pml4 = build_ap_pml4();
    memcpy(phys_to_virt(AP_TRAMPOLINE_PHYS), ap_trampoline_start, tramp_len);
    volatile ApMailbox *mb = (volatile ApMailbox *)phys_to_virt(AP_MAILBOX_PHYS);

    u32 started = 0;
    for (u32 i = 1; i < g_cpu_count; i++) {
        CpuLocal *cpu = &g_cpus[i];
        u8 *ap_stack = (u8 *)kzalloc(16384);
        kassert(ap_stack != NULL);

        mb->cr3 = ap_pml4;
        mb->stack_top = ALIGN_DOWN((u64)(ap_stack + 16384), 16);
        mb->entry_fn = (u64)ap_main;
        mb->cpu_ptr = (u64)cpu;
        __asm__ volatile("mfence" ::: "memory");

        apic_send_init(cpu->apic_id);
        timer_busy_wait_us(10000);

        apic_send_sipi(cpu->apic_id, AP_SIPI_VECTOR);
        for (u32 w = 0; w < 2000; w++) {
            if (__atomic_load_n(&cpu->online, __ATOMIC_ACQUIRE)) break;
            timer_busy_wait_us(100);
        }
        if (!__atomic_load_n(&cpu->online, __ATOMIC_ACQUIRE)) {
            apic_send_sipi(cpu->apic_id, AP_SIPI_VECTOR);
            for (u32 w = 0; w < 5000; w++) {
                if (__atomic_load_n(&cpu->online, __ATOMIC_ACQUIRE)) break;
                timer_busy_wait_us(100);
            }
        }

        if (__atomic_load_n(&cpu->online, __ATOMIC_ACQUIRE)) {
            started++;
        } else {
            kprintf("[SMP] warning: AP #%u (apic_id=%u) did not respond\n", i, cpu->apic_id);
        }
    }

    free_ap_pml4(ap_pml4);
    kprintf("[SMP]  Brought up %u/%u APs (%u total cores online)\n",
            started, g_cpu_count - 1, smp_online_count());
}

u32 smp_cpu_count(void) {
    return g_cpu_count;
}

u32 smp_online_count(void) {
    return __atomic_load_n(&g_online_count, __ATOMIC_ACQUIRE);
}

u32 smp_bsp_apic_id(void) {
    return g_bsp_apic_id;
}

static usize s_str(char *dst, usize pos, usize cap, const char *s) {
    while (*s && pos + 1 < cap) dst[pos++] = *s++;
    return pos;
}

static usize s_u64(char *dst, usize pos, usize cap, u64 v) {
    char tmp[24];
    int n = 0;
    if (v == 0) tmp[n++] = '0';
    else while (v > 0) { tmp[n++] = (char)('0' + (v % 10)); v /= 10; }
    while (n > 0 && pos + 1 < cap) dst[pos++] = tmp[--n];
    return pos;
}

u32 smp_cpus_snapshot_text(char *buf, usize max_len) {
    if (!buf || max_len == 0) return 0;
    usize pos = 0;
    for (u32 i = 0; i < g_cpu_count && pos + 64 < max_len; i++) {
        const CpuLocal *c = &g_cpus[i];
        pos = s_str(buf, pos, max_len, "  cpu");
        pos = s_u64(buf, pos, max_len, c->index);
        pos = s_str(buf, pos, max_len, c->is_bsp ? " [BSP] " : " [AP ] ");
        pos = s_str(buf, pos, max_len, c->online ? "ONLINE  " : "OFFLINE ");
        pos = s_str(buf, pos, max_len, "apic_id=");
        pos = s_u64(buf, pos, max_len, c->apic_id);
        pos = s_str(buf, pos, max_len, " ticks=");
        pos = s_u64(buf, pos, max_len, c->ticks);
        pos = s_str(buf, pos, max_len, "\n");
    }
    buf[pos] = 0;
    return (u32)pos;
}

CpuLocal *smp_cpu(u32 idx) {
    if (idx >= g_cpu_count) return NULL;
    return &g_cpus[idx];
}
