#pragma once

#include <olive/types.h>

/* Local APIC register offsets */
#define LAPIC_REG_ID          0x020
#define LAPIC_REG_VERSION     0x030
#define LAPIC_REG_TPR         0x080
#define LAPIC_REG_EOI         0x0B0
#define LAPIC_REG_SVR         0x0F0
#define LAPIC_REG_ICR_LO      0x300
#define LAPIC_REG_ICR_HI      0x310
#define LAPIC_REG_LVT_TIMER   0x320
#define LAPIC_REG_LVT_ERROR   0x370
#define LAPIC_REG_TIMER_INIT  0x380
#define LAPIC_REG_TIMER_CURR  0x390
#define LAPIC_REG_TIMER_DIV   0x3E0

void apic_init(void);
void apic_init_ap(void);
bool apic_is_x2apic(void);
u32  apic_id(void);
u32  apic_read(u32 reg);
void apic_write(u32 reg, u32 val);
void apic_eoi(void);
void apic_start_timer_periodic(u8 vector, u32 init_count, u32 div_config);
void apic_mask_timer(bool mask);
void apic_send_init(u32 dest_apic_id);
void apic_send_sipi(u32 dest_apic_id, u8 vector);
void apic_broadcast_ipi(u8 vector);
void apic_broadcast_halt(void);

u32  ioapic_irq_to_gsi(u8 isa_irq);
void ioapic_isa_irq_info(u8 isa_irq, u32 *out_gsi, bool *out_active_low, bool *out_level);
bool ioapic_gsi_valid(u32 gsi);
void ioapic_route_gsi(u32 gsi, u8 vector, u32 dest_apic_id, bool active_low, bool level);
void ioapic_mask_gsi(u32 gsi, bool mask);
