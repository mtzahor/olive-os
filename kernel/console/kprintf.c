#include "kprintf.h"
#include "bootlog.h"
#include "serial.h"
#include "fb.h"
#include "acpi/apic.h"
#include "arch/x86_64/cpu.h"
#include "sync/spinlock.h"
#include "time/timer.h"
#include <stdarg.h>

#define KLOG_CAP 16384

static Spinlock g_con_lock = SPINLOCK_INIT;
static char g_klog[KLOG_CAP];
static usize g_klog_head = 0;
static usize g_klog_len = 0;
static volatile u32 g_in_panic = 0;

static void klog_push(char c) {
    g_klog[g_klog_head] = c;
    g_klog_head = (g_klog_head + 1) % KLOG_CAP;
    if (g_klog_len < KLOG_CAP) g_klog_len++;
    bootlog_push_locked(c);
}

static void emit_char_locked(char c) {
    klog_push(c);
    serial_putc(c);
    fb_putc(c);
}

static void emit_str_locked(const char *s) {
    if (!s) s = "(null)";
    while (*s) emit_char_locked(*s++);
}

static void emit_uint_locked(u64 val, u32 base, bool upper, int width, char pad) {
    static const char lo[] = "0123456789abcdef";
    static const char hi[] = "0123456789ABCDEF";
    const char *digits = upper ? hi : lo;
    char buf[64];
    int n = 0;
    if (val == 0) {
        buf[n++] = '0';
    } else {
        while (val > 0) {
            buf[n++] = digits[val % base];
            val /= base;
        }
    }
    while (n < width) buf[n++] = pad;
    while (n > 0) emit_char_locked(buf[--n]);
}

static void kvprintf_locked(const char *fmt, va_list ap) {
    while (*fmt) {
        if (*fmt != '%') {
            emit_char_locked(*fmt++);
            continue;
        }
        fmt++;
        char pad = ' ';
        if (*fmt == '0') {
            pad = '0';
            fmt++;
        }
        int width = 0;
        while (*fmt >= '0' && *fmt <= '9') {
            width = width * 10 + (*fmt - '0');
            fmt++;
        }
        bool is_long = false;
        while (*fmt == 'l' || *fmt == 'z') {
            is_long = true;
            fmt++;
        }
        switch (*fmt) {
        case 'c':
            emit_char_locked((char)va_arg(ap, int));
            break;
        case 's':
            emit_str_locked(va_arg(ap, const char *));
            break;
        case 'd':
        case 'i': {
            i64 v = is_long ? va_arg(ap, i64) : (i64)va_arg(ap, int);
            if (v < 0) {
                emit_char_locked('-');
                emit_uint_locked((u64)(-v), 10, false, width > 0 ? width - 1 : 0, pad);
            } else {
                emit_uint_locked((u64)v, 10, false, width, pad);
            }
            break;
        }
        case 'u': {
            u64 v = is_long ? va_arg(ap, u64) : (u64)va_arg(ap, u32);
            emit_uint_locked(v, 10, false, width, pad);
            break;
        }
        case 'x': {
            u64 v = is_long ? va_arg(ap, u64) : (u64)va_arg(ap, u32);
            emit_uint_locked(v, 16, false, width, pad);
            break;
        }
        case 'X': {
            u64 v = is_long ? va_arg(ap, u64) : (u64)va_arg(ap, u32);
            emit_uint_locked(v, 16, true, width, pad);
            break;
        }
        case 'p': {
            u64 v = (u64)(usize)va_arg(ap, void *);
            emit_str_locked("0x");
            emit_uint_locked(v, 16, false, 16, '0');
            break;
        }
        case '%':
            emit_char_locked('%');
            break;
        default:
            emit_char_locked('%');
            emit_char_locked(*fmt);
            break;
        }
        if (*fmt) fmt++;
    }
}

void kprintf(const char *fmt, ...) {
    u64 flags = spin_lock_irqsave(&g_con_lock);
    va_list ap;
    va_start(ap, fmt);
    kvprintf_locked(fmt, ap);
    va_end(ap);
    spin_unlock_irqrestore(&g_con_lock, flags);
}

void kputs_raw(const char *s, usize len) {
    u64 flags = spin_lock_irqsave(&g_con_lock);
    for (usize i = 0; i < len; i++) {
        klog_push(s[i]);
    }
    serial_write(s, len);
    fb_write(s, len);
    spin_unlock_irqrestore(&g_con_lock, flags);
}

usize klog_copy(char *dst, usize max_len) {
    if (!dst || max_len == 0) return 0;
    u64 flags = spin_lock_irqsave(&g_con_lock);
    usize n = g_klog_len < max_len ? g_klog_len : max_len;
    usize start = (g_klog_head + KLOG_CAP - n) % KLOG_CAP;
    for (usize i = 0; i < n; i++) {
        dst[i] = g_klog[(start + i) % KLOG_CAP];
    }
    spin_unlock_irqrestore(&g_con_lock, flags);
    return n;
}

void kprintf_panic(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    kvprintf_locked(fmt, ap);
    va_end(ap);
    bootlog_flush_locked();
}

NORETURN void kpanic(const char *fmt, ...) {
    cli();
    if (__atomic_exchange_n(&g_in_panic, 1U, __ATOMIC_SEQ_CST) != 0) {
        for (;;) {
            cli();
            hlt();
        }
    }
    apic_broadcast_halt();
    /* Force exit splash/GUI so kernel panics are always visible on screen */
    fb_set_gui_active(false);
    fb_set_splash_mode(false);
    fb_clear();
    fb_set_colors(0xFF9C8A, 0x241111);
    fb_draw_status("KERNEL PANIC");
    emit_str_locked("\n[PANIC] ");
    va_list ap;
    va_start(ap, fmt);
    kvprintf_locked(fmt, ap);
    va_end(ap);
    emit_str_locked("\n[PANIC] Flushing boot log and triggering warm reset...\n");
    bootlog_flush_locked();
    if (timer_tsc_freq_hz() > 0) {
        timer_busy_wait_us(200000);
    }
    bootlog_warm_reset(OLIVE_BOOTLOG_FLAG_PANIC);
}
