#include "ps2.h"
#include "kbd.h"
#include "pointer.h"
#include "acpi/acpi.h"
#include "acpi/apic.h"
#include "arch/x86_64/cpu.h"
#include "arch/x86_64/idt.h"
#include "sync/spinlock.h"
#include "sched/thread.h"
#include "sched/sched.h"
#include "smp/smp.h"
#include "time/timer.h"
#include "console/kprintf.h"

#define PS2_DATA      0x60
#define PS2_STATUS    0x64
#define PS2_CMD       0x64
#define IRQ_VEC_KBD   33
#define IRQ_VEC_MOUSE 34

static Spinlock g_ps2_lock = SPINLOCK_INIT;
static bool g_ps2_ok = false;
static bool g_aux_ok = false;
static bool g_aux_wheel = false;
static u8   g_aux_dev_id = 0;
static u8   g_aux_pkt[4];
static u8   g_aux_idx = 0;
static u64  g_aux_pkts = 0;

static bool ps2_wait_write(void) {
    for (int i = 0; i < 200; i++) {
        if ((inb(PS2_STATUS) & 0x02U) == 0) return true;
        timer_busy_wait_us(100);
    }
    return false;
}

static bool ps2_wait_read(void) {
    for (int i = 0; i < 200; i++) {
        if (inb(PS2_STATUS) & 0x01U) return true;
        timer_busy_wait_us(100);
    }
    return false;
}

static void ps2_aux_byte(u8 b) {
    if (g_aux_idx == 0) {
        /* Byte 0 MUST have sync bit 3 (0x08) set */
        if (!(b & 0x08U)) return;
        g_aux_pkt[0] = b;
        g_aux_idx = 1;
        return;
    }
    g_aux_pkt[g_aux_idx++] = b;
    u8 need = g_aux_wheel ? 4 : 3;
    if (g_aux_idx < need) return;
    g_aux_idx = 0;

    u8 hdr = g_aux_pkt[0];
    /* Drop overflow packets */
    if (hdr & 0xC0U) return;

    u32 buttons = 0;
    if (hdr & 0x01U) buttons |= OLIVE_BTN_LEFT;
    if (hdr & 0x02U) buttons |= OLIVE_BTN_RIGHT;
    if (hdr & 0x04U) buttons |= OLIVE_BTN_MIDDLE;

    i32 dx = (i32)(i8)g_aux_pkt[1];
    i32 dy = -(i32)(i8)g_aux_pkt[2]; /* PS/2 Y is up-positive; screen Y is down-positive */
    i32 wheel = 0;
    if (g_aux_wheel) {
        i8 z;
        if (g_aux_dev_id == 4U) {
            u8 raw = g_aux_pkt[3] & 0x0FU;
            z = (i8)(raw | ((raw & 0x08U) ? 0xF0U : 0U));
        } else {
            z = (i8)g_aux_pkt[3];
            if (z > 7) z = 7;
            if (z < -8) z = -8;
        }
        wheel = (i32)z;
    }
    input_push_rel(dx, dy, wheel, buttons);
    g_aux_pkts++;
    if (g_aux_pkts == 1 || (g_aux_pkts % 100) == 0) {
        input_set_source_status("PS/2", g_aux_wheel ? "keyboard + AUX mouse/touchpad (wheel, RX active)"
                                                    : "keyboard + AUX mouse/touchpad (3B, RX active)");
    }
}

static bool ps2_aux_write(u8 val) {
    if (!ps2_wait_write()) return false;
    outb(PS2_CMD, 0xD4);
    if (!ps2_wait_write()) return false;
    outb(PS2_DATA, val);
    return true;
}

static bool ps2_aux_cmd_ack(u8 cmd) {
    if (!ps2_aux_write(cmd)) return false;
    /* Drain up to 8 bytes looking for 0xFA ACK (skips stray buffered bytes on EC touchpads) */
    for (int i = 0; i < 8; i++) {
        if (!ps2_wait_read()) return false;
        u8 b = inb(PS2_DATA);
        if (b == 0xFA) return true;
        if (b == 0xFE) return false;
    }
    return false;
}

static void ps2_drain(void) {
    u64 flags = spin_lock_irqsave(&g_ps2_lock);
    for (int i = 0; i < 64; i++) {
        u8 st = inb(PS2_STATUS);
        if (st == 0xFF || !(st & 0x01U)) break;
        u8 byte = inb(PS2_DATA);
        if (st & 0x20U) {
            if (g_aux_ok) ps2_aux_byte(byte);
        } else {
            kbd_ps2_scancode(byte);
        }
    }
    spin_unlock_irqrestore(&g_ps2_lock, flags);
}

static void ps2_irq_handler(InterruptFrame *frame) {
    (void)frame;
    ps2_drain();
    apic_eoi();
}

void ps2_poll_once(void) {
    if (!g_ps2_ok) return;
    ps2_drain();
}

static void ps2_poll_thread(void *arg) {
    (void)arg;
    for (;;) {
        ps2_drain();
        sched_sleep_ms(10);
    }
}

void ps2_init(void) {
    const AcpiInfo *ac = acpi_info();
    u8 st = inb(PS2_STATUS);
    if (st == 0xFF) {
        g_ps2_ok = false;
        kprintf("[PS2]  i8042 controller absent (fadt_8042=%u)\n", ac->has_8042 ? 1U : 0U);
        return;
    }

    /* Flush stale bytes sitting in output buffer */
    for (int i = 0; i < 64 && (inb(PS2_STATUS) & 0x01U); i++) {
        (void)inb(PS2_DATA);
    }

    /* Explicitly enable first PS/2 port (keyboard) and second port (AUX mouse/touchpad) */
    if (ps2_wait_write()) {
        outb(PS2_CMD, 0xAE);
    }
    if (ps2_wait_write()) {
        outb(PS2_CMD, 0xA8);
    }

    /* Read controller configuration byte, enable IRQ1 + IRQ12 + Set2->Set1 translation */
    u8 cfg = 0;
    if (ps2_wait_write()) {
        outb(PS2_CMD, 0x20);
        if (ps2_wait_read()) {
            cfg = inb(PS2_DATA);
            cfg |= (1U << 0) | (1U << 1) | (1U << 6); /* IRQ1 | IRQ12 | translation */
            cfg &= ~((1U << 4) | (1U << 5));          /* clear port 1 & port 2 clock disable */
            if (ps2_wait_write()) {
                outb(PS2_CMD, 0x60);
                if (ps2_wait_write()) {
                    outb(PS2_DATA, cfg);
                }
            }
        }
    }

    /* Send Enable Scanning (0xF4) to keyboard and drain ACK (0xFA) if returned */
    if (ps2_wait_write()) {
        outb(PS2_DATA, 0xF4);
        if (ps2_wait_read()) {
            (void)inb(PS2_DATA);
        }
    }

    /* Probe & initialize AUX mouse/touchpad without spamming failing 0xD4 commands */
    g_aux_ok = false;
    g_aux_wheel = false;
    g_aux_dev_id = 0;
    g_aux_idx = 0;
    g_aux_pkts = 0;
    bool aux_defaults = ps2_aux_cmd_ack(0xF6); /* Set Defaults */
    if (aux_defaults) {
        if (ps2_aux_cmd_ack(0xF3) && ps2_aux_cmd_ack(200) &&
            ps2_aux_cmd_ack(0xF3) && ps2_aux_cmd_ack(100) &&
            ps2_aux_cmd_ack(0xF3) && ps2_aux_cmd_ack(80)) {
            if (ps2_aux_cmd_ack(0xF2) && ps2_wait_read()) {
                u8 dev_id = inb(PS2_DATA);
                if (dev_id == 3 || dev_id == 4) {
                    g_aux_wheel = true;
                    g_aux_dev_id = dev_id;
                }
            }
        }
        if (ps2_aux_cmd_ack(0xF3)) (void)ps2_aux_cmd_ack(100);
        if (ps2_aux_cmd_ack(0xF4)) g_aux_ok = true;
    } else if (ps2_aux_cmd_ack(0xF4)) {
        g_aux_ok = true;
    }

    /* Finalize i8042 config byte AFTER AUX probing: disable IRQ12 if no AUX present */
    if (ps2_wait_write()) {
        outb(PS2_CMD, 0x20);
        if (ps2_wait_read()) {
            cfg = inb(PS2_DATA);
            cfg |= (1U << 0) | (1U << 6); /* IRQ1 | Set2->Set1 translation */
            cfg &= ~(1U << 4);            /* clear port 1 clock disable */
            if (g_aux_ok) {
                cfg |= (1U << 1);         /* IRQ12 enable */
                cfg &= ~(1U << 5);        /* clear port 2 clock disable */
            } else {
                cfg &= ~(1U << 1);        /* keep IRQ12 disabled if AUX absent */
            }
            if (ps2_wait_write()) {
                outb(PS2_CMD, 0x60);
                if (ps2_wait_write()) {
                    outb(PS2_DATA, cfg);
                }
            }
        }
    }

    /* Re-ensure Port 1 keyboard scanning is enabled after AUX probe */
    if (ps2_wait_write()) {
        outb(PS2_CMD, 0xAE);
    }
    if (ps2_wait_write()) {
        outb(PS2_DATA, 0xF4);
        if (ps2_wait_read()) {
            (void)inb(PS2_DATA);
        }
    }

    /* Flush any remaining bytes */
    for (int i = 0; i < 32 && (inb(PS2_STATUS) & 0x01U); i++) {
        (void)inb(PS2_DATA);
    }

    u32 gsi = 1;
    bool active_low = false;
    bool level = false;
    ioapic_isa_irq_info(1, &gsi, &active_low, &level);

    idt_register_handler(IRQ_VEC_KBD, ps2_irq_handler);
    ioapic_route_gsi(gsi, IRQ_VEC_KBD, smp_bsp_apic_id(), active_low, level);

    if (g_aux_ok) {
        u32 m_gsi = 12;
        bool m_low = false, m_lvl = false;
        ioapic_isa_irq_info(12, &m_gsi, &m_low, &m_lvl);
        idt_register_handler(IRQ_VEC_MOUSE, ps2_irq_handler);
        ioapic_route_gsi(m_gsi, IRQ_VEC_MOUSE, smp_bsp_apic_id(), m_low, m_lvl);
        kprintf("[PS2]  AUX mouse/touchpad active (wheel=%u GSI=%u IRQ+poll)\n",
                g_aux_wheel ? 1U : 0U, m_gsi);
        input_set_source_status("PS/2", g_aux_wheel ? "keyboard + AUX mouse/touchpad (wheel)"
                                                    : "keyboard + AUX mouse/touchpad (3B)");
    } else {
        input_set_source_status("PS/2", "keyboard only");
    }

    g_ps2_ok = true;
    kprintf("[PS2]  i8042 active (fadt_8042=%u cfg=0x%02x GSI=%u IRQ+poll)\n",
            ac->has_8042 ? 1U : 0U, (u32)cfg, gsi);
}

void ps2_start_poll_thread(void) {
    if (!g_ps2_ok) return;
    thread_create_kernel("ps2-poll", ps2_poll_thread, NULL);
}

bool ps2_present(void) {
    return g_ps2_ok;
}
