#include "serial.h"
#include "arch/x86_64/cpu.h"

#define COM1_PORT 0x3F8

static bool g_serial_ok = false;

void serial_init(void) {
    /* Probe scratch register (COM1+7): absent hardware reads 0xFF */
    outb(COM1_PORT + 7, 0x5A);
    if (inb(COM1_PORT + 7) != 0x5A) {
        g_serial_ok = false;
        return;
    }

    outb(COM1_PORT + 1, 0x00); /* disable interrupts */
    outb(COM1_PORT + 3, 0x80); /* enable DLAB */
    outb(COM1_PORT + 0, 0x01); /* 115200 baud divisor lo */
    outb(COM1_PORT + 1, 0x00); /* divisor hi */
    outb(COM1_PORT + 3, 0x03); /* 8N1 */
    outb(COM1_PORT + 2, 0xC7); /* enable FIFO, clear, 14-byte threshold */
    outb(COM1_PORT + 4, 0x0B); /* IRQs enabled, RTS/DSR set */

    /* Loopback self-test */
    outb(COM1_PORT + 4, 0x1E);
    outb(COM1_PORT + 0, 0xAE);
    if (inb(COM1_PORT + 0) != 0xAE) {
        g_serial_ok = false;
        return;
    }

    outb(COM1_PORT + 4, 0x0F); /* normal operation */
    g_serial_ok = true;
}

bool serial_present(void) {
    return g_serial_ok;
}

void serial_putc(char c) {
    if (!g_serial_ok) return;
    if (c == '\n') serial_putc('\r');
    u32 spins = 0;
    while (!(inb(COM1_PORT + 5) & 0x20)) {
        if (++spins > 100000) return;
    }
    outb(COM1_PORT + 0, (u8)c);
}

void serial_write(const char *s, usize len) {
    if (!g_serial_ok) return;
    for (usize i = 0; i < len; i++) {
        serial_putc(s[i]);
    }
}

int serial_try_getc(void) {
    if (!g_serial_ok) return -1;
    if (!(inb(COM1_PORT + 5) & 0x01)) return -1;
    u8 c = inb(COM1_PORT + 0);
    if (c == '\r') c = '\n';
    if (c == 0x7F) c = '\b';
    return (int)c;
}

bool serial_has_rx(void) {
    return g_serial_ok && (inb(COM1_PORT + 5) & 0x01U) != 0U;
}
