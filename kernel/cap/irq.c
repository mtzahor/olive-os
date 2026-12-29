#include "irq.h"
#include "acpi/apic.h"
#include "arch/x86_64/idt.h"
#include "mm/heap.h"
#include "smp/smp.h"
#include "sync/spinlock.h"

static Spinlock g_irq_lock = SPINLOCK_INIT;
static IrqCapObj *g_irq_routes[256];

static void irq_cap_dispatch(InterruptFrame *frame) {
    u8 vec = (u8)frame->vector;
    u64 flags = spin_lock_irqsave(&g_irq_lock);
    IrqCapObj *ic = g_irq_routes[vec];
    if (ic && ic->target) {
        ioapic_mask_gsi(ic->gsi, true); /* mask until userspace driver acks */
        notify_signal(ic->target, ic->signal_bit);
    }
    spin_unlock_irqrestore(&g_irq_lock, flags);
    apic_eoi();
}

static void irq_cap_destroy(CapObject *obj) {
    IrqCapObj *ic = (IrqCapObj *)obj;
    ioapic_mask_gsi(ic->gsi, true);
    u64 flags = spin_lock_irqsave(&g_irq_lock);
    if (g_irq_routes[ic->vector] == ic) g_irq_routes[ic->vector] = NULL;
    spin_unlock_irqrestore(&g_irq_lock, flags);
    if (ic->target) cap_obj_unref(&ic->target->header);
    kfree(ic);
}

IrqCapObj *irq_cap_create(u32 gsi, u8 vector, NotifyObj *target, u64 signal_bit) {
    /* Restrict to dedicated unreserved IRQ vectors (keep keyboard/mouse/IPI/spurious safe) */
    if (vector < 48 || vector >= 0xF0 || vector == IRQ_VEC_SPURIOUS || !target || !ioapic_gsi_valid(gsi)) return NULL;
    IrqCapObj *ic = (IrqCapObj *)kzalloc(sizeof(IrqCapObj));
    if (!ic) return NULL;
    cap_obj_init(&ic->header, CAP_IRQ, irq_cap_destroy);
    ic->gsi = gsi;
    ic->vector = vector;
    ic->signal_bit = signal_bit;
    cap_obj_ref(&target->header);
    ic->target = target;

    u64 flags = spin_lock_irqsave(&g_irq_lock);
    if (g_irq_routes[vector] != NULL) {
        spin_unlock_irqrestore(&g_irq_lock, flags);
        cap_obj_unref(&target->header);
        kfree(ic);
        return NULL;
    }
    g_irq_routes[vector] = ic;
    spin_unlock_irqrestore(&g_irq_lock, flags);

    idt_register_handler(vector, irq_cap_dispatch);
    ioapic_route_gsi(gsi, vector, smp_bsp_apic_id(), false, false);
    return ic;
}

void irq_cap_ack(IrqCapObj *ic) {
    if (!ic) return;
    ioapic_mask_gsi(ic->gsi, false);
}
