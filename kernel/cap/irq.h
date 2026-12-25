#pragma once

#include "cap/cap.h"
#include "cap/ipc.h"

/* Hardware IRQ capability forwarding (microkernel driver model). */
typedef struct {
    CapObject header;
    u32 gsi;
    u8 vector;
    u64 signal_bit;
    NotifyObj *target;
} IrqCapObj;

IrqCapObj *irq_cap_create(u32 gsi, u8 vector, NotifyObj *target, u64 signal_bit);
void irq_cap_ack(IrqCapObj *ic);
