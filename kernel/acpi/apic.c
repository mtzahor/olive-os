#include "apic.h"
#include "acpi.h"
#include "arch/x86_64/cpu.h"
#include "arch/x86_64/idt.h"
#include "mm/vmm.h"
#include "sync/spinlock.h"
#include "console/kprintf.h"

static bool g_x2apic = false;
static volatile u32 *g_lapic_mmio = NULL;
static volatile u32 *g_ioapic_mmio = NULL;

static void pic_mask_all(void) {
    /* Remap legacy dual-8259 PIC away from CPU exceptions and mask every line */
    outb(0x20, 0x11); io_wait();
    outb(0xA0, 0x11); io_wait();
    outb(0x21, 0x20); io_wait();
    outb(0xA1, 0x28); io_wait();
    outb(0x21, 0x04); io_wait();
    outb(0xA1, 0x02); io_wait();
    outb(0x21, 0x01); io_wait();
    outb(0xA1, 0x01); io_wait();
    outb(0x21, 0xFF);
    outb(0xA1, 0xFF);
}

u32 apic_read(u32 reg) {
    if (g_x2apic) {
        return (u32)rdmsr(MSR_X2APIC_BASE + (reg >> 4));
    }
    return g_lapic_mmio[reg >> 2];
}

void apic_write(u32 reg, u32 val) {
    if (g_x2apic) {
        wrmsr(MSR_X2APIC_BASE + (reg >> 4), val);
        return;
    }
    g_lapic_mmio[reg >> 2] = val;
}

bool apic_is_x2apic(void) {
    return g_x2apic;
}

u32 apic_id(void) {
    if (g_x2apic) return apic_read(LAPIC_REG_ID);
    return (apic_read(LAPIC_REG_ID) >> 24) & 0xFF;
}

void apic_eoi(void) {
    apic_write(LAPIC_REG_EOI, 0);
}

void apic_start_timer_periodic(u8 vector, u32 init_count, u32 div_config) {
    apic_write(LAPIC_REG_TIMER_DIV, div_config);
    /* Bit 17 = periodic mode */
    apic_write(LAPIC_REG_LVT_TIMER, (1U << 17) | vector);
    apic_write(LAPIC_REG_TIMER_INIT, init_count);
}

void apic_mask_timer(bool mask) {
    u32 v = apic_read(LAPIC_REG_LVT_TIMER);
    if (mask) v |= (1U << 16);
    else      v &= ~(1U << 16);
    apic_write(LAPIC_REG_LVT_TIMER, v);
}

static void apic_wait_icr_idle(void) {
    if (g_x2apic) return;
    while (apic_read(LAPIC_REG_ICR_LO) & (1U << 12)) {
        cpu_pause();
    }
}

void apic_send_init(u32 dest_apic_id) {
    if (g_x2apic) {
        wrmsr(MSR_X2APIC_BASE + (LAPIC_REG_ICR_LO >> 4),
              ((u64)dest_apic_id << 32) | 0x00004500ULL);
        return;
    }
    apic_wait_icr_idle();
    apic_write(LAPIC_REG_ICR_HI, dest_apic_id << 24);
    apic_write(LAPIC_REG_ICR_LO, 0x00004500U); /* INIT, level assert */
    apic_wait_icr_idle();
}

void apic_send_sipi(u32 dest_apic_id, u8 vector) {
    if (g_x2apic) {
        wrmsr(MSR_X2APIC_BASE + (LAPIC_REG_ICR_LO >> 4),
              ((u64)dest_apic_id << 32) | 0x00004600ULL | vector);
        return;
    }
    apic_wait_icr_idle();
    apic_write(LAPIC_REG_ICR_HI, dest_apic_id << 24);
    apic_write(LAPIC_REG_ICR_LO, 0x00004600U | vector); /* STARTUP */
    apic_wait_icr_idle();
}

void apic_broadcast_ipi(u8 vector) {
    /* Fixed delivery, physical, assert, shorthand = all-excluding-self (0x3 << 18 = 0xC0000) */
    if (g_x2apic) {
        wrmsr(MSR_X2APIC_BASE + (LAPIC_REG_ICR_LO >> 4),
              0x000C4000ULL | (u64)vector);
        return;
    }
    if (!g_lapic_mmio) return;
    apic_wait_icr_idle();
    apic_write(LAPIC_REG_ICR_HI, 0);
    apic_write(LAPIC_REG_ICR_LO, 0x000C4000U | (u32)vector);
    apic_wait_icr_idle();
}

void apic_broadcast_halt(void) {
    apic_broadcast_ipi(IRQ_VEC_HALT);
}

static Spinlock g_ioapic_lock = SPINLOCK_INIT;

static inline u32 ioapic_read_reg(u32 reg) {
    g_ioapic_mmio[0] = reg;
    return g_ioapic_mmio[4];
}

static inline void ioapic_write_reg(u32 reg, u32 val) {
    g_ioapic_mmio[0] = reg;
    g_ioapic_mmio[4] = val;
}

u32 ioapic_irq_to_gsi(u8 isa_irq) {
    const AcpiInfo *ac = acpi_info();
    for (u32 i = 0; i < ac->iso_count; i++) {
        if (ac->isos[i].bus == 0 && ac->isos[i].source_irq == isa_irq) {
            return ac->isos[i].gsi;
        }
    }
    return isa_irq;
}

void ioapic_isa_irq_info(u8 isa_irq, u32 *out_gsi, bool *out_active_low, bool *out_level) {
    u32 gsi = isa_irq;
    bool active_low = false;
    bool level = false;
    const AcpiInfo *ac = acpi_info();
    for (u32 i = 0; i < ac->iso_count; i++) {
        if (ac->isos[i].bus == 0 && ac->isos[i].source_irq == isa_irq) {
            gsi = ac->isos[i].gsi;
            u16 flags = ac->isos[i].flags;
            active_low = (flags & 0x3U) == 0x3U;
            level = ((flags >> 2) & 0x3U) == 0x3U;
            break;
        }
    }
    if (out_gsi) *out_gsi = gsi;
    if (out_active_low) *out_active_low = active_low;
    if (out_level) *out_level = level;
}

bool ioapic_gsi_valid(u32 gsi) {
    u64 flags = spin_lock_irqsave(&g_ioapic_lock);
    if (!g_ioapic_mmio) {
        spin_unlock_irqrestore(&g_ioapic_lock, flags);
        return false;
    }
    u32 max_redir = (ioapic_read_reg(0x01) >> 16) & 0xFFU;
    const AcpiInfo *ac = acpi_info();
    u32 gsi_base = ac->ioapic_count > 0 ? ac->ioapics[0].gsi_base : 0;
    bool ok = (gsi >= gsi_base && (gsi - gsi_base) <= max_redir);
    spin_unlock_irqrestore(&g_ioapic_lock, flags);
    return ok;
}

void ioapic_route_gsi(u32 gsi, u8 vector, u32 dest_apic_id, bool active_low, bool level) {
    u64 flags = spin_lock_irqsave(&g_ioapic_lock);
    if (!g_ioapic_mmio) {
        spin_unlock_irqrestore(&g_ioapic_lock, flags);
        return;
    }
    u32 max_redir = (ioapic_read_reg(0x01) >> 16) & 0xFFU;
    const AcpiInfo *ac = acpi_info();
    u32 gsi_base = ac->ioapic_count > 0 ? ac->ioapics[0].gsi_base : 0;
    if (gsi < gsi_base || (gsi - gsi_base) > max_redir) {
        spin_unlock_irqrestore(&g_ioapic_lock, flags);
        return;
    }
    u32 idx = gsi - gsi_base;

    u32 lo = (u32)vector;
    if (active_low) lo |= (1U << 13);
    if (level)      lo |= (1U << 15);
    /* Physical destination mode (bit 11 = 0), unmasked (bit 16 = 0) */
    u32 hi = (dest_apic_id & 0xFFU) << 24;

    ioapic_write_reg(0x10 + idx * 2 + 1, hi);
    ioapic_write_reg(0x10 + idx * 2 + 0, lo);
    spin_unlock_irqrestore(&g_ioapic_lock, flags);
}

void ioapic_mask_gsi(u32 gsi, bool mask) {
    u64 flags = spin_lock_irqsave(&g_ioapic_lock);
    if (!g_ioapic_mmio) {
        spin_unlock_irqrestore(&g_ioapic_lock, flags);
        return;
    }
    u32 max_redir = (ioapic_read_reg(0x01) >> 16) & 0xFFU;
    const AcpiInfo *ac = acpi_info();
    u32 gsi_base = ac->ioapic_count > 0 ? ac->ioapics[0].gsi_base : 0;
    if (gsi < gsi_base || (gsi - gsi_base) > max_redir) {
        spin_unlock_irqrestore(&g_ioapic_lock, flags);
        return;
    }
    u32 idx = gsi - gsi_base;
    u32 lo = ioapic_read_reg(0x10 + idx * 2);
    if (mask) lo |= (1U << 16);
    else      lo &= ~(1U << 16);
    ioapic_write_reg(0x10 + idx * 2, lo);
    spin_unlock_irqrestore(&g_ioapic_lock, flags);
}

void apic_init_ap(void) {
    u64 apic_base = rdmsr(MSR_IA32_APIC_BASE);
    if (g_x2apic) {
        apic_base |= (1ULL << 11) | (1ULL << 10);
    } else {
        apic_base |= (1ULL << 11);
    }
    wrmsr(MSR_IA32_APIC_BASE, apic_base);
    apic_write(LAPIC_REG_TPR, 0);
    apic_write(LAPIC_REG_SVR, (1U << 8) | IRQ_VEC_SPURIOUS);
}

void apic_init(void) {
    const AcpiInfo *ac = acpi_info();
    if (ac->has_legacy_pic || !ac->valid) {
        pic_mask_all();
    }

    u64 apic_base = rdmsr(MSR_IA32_APIC_BASE);
    bool already_x2 = (apic_base & (1ULL << 10)) != 0;

    if (already_x2 || cpu_features()->has_x2apic) {
        apic_base |= (1ULL << 11) | (1ULL << 10); /* global enable + x2APIC enable */
        wrmsr(MSR_IA32_APIC_BASE, apic_base);
        g_x2apic = true;
    } else {
        u64 lapic_phys = ac->valid ? ac->lapic_phys : (apic_base & 0xFFFFF000ULL);
        apic_base |= (1ULL << 11);
        wrmsr(MSR_IA32_APIC_BASE, apic_base);
        g_lapic_mmio = (volatile u32 *)vmm_map_mmio(lapic_phys, PAGE_SIZE);
        g_x2apic = false;
    }

    /* Enable Local APIC via Spurious Interrupt Vector Register */
    apic_write(LAPIC_REG_TPR, 0);
    apic_write(LAPIC_REG_SVR, (1U << 8) | IRQ_VEC_SPURIOUS);

    /* Map primary I/O APIC (used for keyboard/USB/platform IRQ routing) */
    if (ac->ioapic_count > 0) {
        g_ioapic_mmio = (volatile u32 *)vmm_map_mmio(ac->ioapics[0].phys_addr, PAGE_SIZE);
    }
}
