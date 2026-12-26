#include "timer.h"
#include "acpi/acpi.h"
#include "acpi/apic.h"
#include "arch/x86_64/cpu.h"
#include "arch/x86_64/idt.h"
#include "mm/vmm.h"
#include "sched/sched.h"
#include "smp/smp.h"
#include "console/bootlog.h"

#define HPET_REG_CAP_ID     0x000
#define HPET_REG_CONFIG     0x010
#define HPET_REG_MAIN_COUNT 0x0F0

static volatile u64 *g_hpet = NULL;
static u64 g_hpet_period_fs = 0;
static u64 g_hpet_freq_hz = 0;
static u64 g_tsc_freq_hz = 0;
static u64 g_tsc_start = 0;
static u64 g_hpet_start = 0;
static volatile u64 g_ticks = 0;
static u32 g_lapic_ticks_per_irq = 0;

static inline u64 hpet_read(u32 reg) {
    return g_hpet[reg >> 3];
}

static inline void hpet_write(u32 reg, u64 val) {
    g_hpet[reg >> 3] = val;
}

static void hpet_wait_ns(u64 ns) {
    if (!g_hpet || g_hpet_period_fs == 0) return;
    /* delta_ticks = ns * 1e6 / period_fs */
    u64 start = hpet_read(HPET_REG_MAIN_COUNT);
    u64 delta = (ns * 1000000ULL) / g_hpet_period_fs;
    if (delta == 0) delta = 1;
    while ((hpet_read(HPET_REG_MAIN_COUNT) - start) < delta) {
        cpu_pause();
    }
}

static void timer_irq_handler(InterruptFrame *frame) {
    CpuLocal *cpu = smp_current();
    cpu->ticks++;
    if (cpu->is_bsp) {
        g_ticks++;
        apic_eoi();
        bootlog_watchdog_tick(frame ? frame->rip : 0ULL);
    } else {
        apic_eoi();
    }
    sched_on_tick();
}

void timer_init_ap(void) {
    apic_start_timer_periodic(IRQ_VEC_TIMER, g_lapic_ticks_per_irq, 0x3);
}

void timer_init(void) {
    const AcpiInfo *ac = acpi_info();
    const CpuFeatures *cf = cpu_features();

    if (ac->has_hpet) {
        g_hpet = (volatile u64 *)vmm_map_mmio(ac->hpet_phys, PAGE_SIZE);
        u64 cap = hpet_read(HPET_REG_CAP_ID);
        g_hpet_period_fs = cap >> 32;
        if (g_hpet_period_fs > 0 && g_hpet_period_fs <= 0x05F5E100ULL) {
            g_hpet_freq_hz = 1000000000000000ULL / g_hpet_period_fs;
            u64 cfg = hpet_read(HPET_REG_CONFIG);
            cfg |= 1ULL; /* ENABLE_CNF */
            hpet_write(HPET_REG_CONFIG, cfg);
            g_hpet_start = hpet_read(HPET_REG_MAIN_COUNT);
        } else {
            g_hpet = NULL;
            g_hpet_period_fs = 0;
        }
    }

    /* Calibrate TSC frequency: CPUID 0x15 first (exact on Intel N150), else HPET */
    if (cf->tsc_crystal_hz != 0 && cf->tsc_ratio_den != 0 && cf->tsc_ratio_num != 0) {
        g_tsc_freq_hz = ((u64)cf->tsc_crystal_hz * cf->tsc_ratio_num) / cf->tsc_ratio_den;
    } else if (g_hpet) {
        u64 t0 = rdtsc();
        hpet_wait_ns(10000000ULL); /* 10 ms */
        u64 t1 = rdtsc();
        g_tsc_freq_hz = (t1 - t0) * 100ULL;
    } else if (cf->base_mhz != 0) {
        g_tsc_freq_hz = (u64)cf->base_mhz * 1000000ULL;
    } else {
        g_tsc_freq_hz = 1000000000ULL; /* conservative 1 GHz fallback */
    }
    g_tsc_start = rdtsc();

    /* Calibrate Local APIC timer over 1/TIMER_HZ seconds (4 ms at 250 Hz) */
    const u64 tick_ns = 1000000000ULL / TIMER_HZ;
    apic_write(LAPIC_REG_TIMER_DIV, 0x3); /* divide by 16 */
    if (g_hpet) {
        apic_write(LAPIC_REG_LVT_TIMER, (1U << 16)); /* masked */
        apic_write(LAPIC_REG_TIMER_INIT, 0xFFFFFFFFU);
        hpet_wait_ns(tick_ns);
        u32 curr = apic_read(LAPIC_REG_TIMER_CURR);
        g_lapic_ticks_per_irq = 0xFFFFFFFFU - curr;
    }
    if (g_lapic_ticks_per_irq < 1000) {
        /* Fallback safe count if VM timer was extremely slow/fast */
        g_lapic_ticks_per_irq = 625000U;
    }

    idt_register_handler(IRQ_VEC_TIMER, timer_irq_handler);
    apic_start_timer_periodic(IRQ_VEC_TIMER, g_lapic_ticks_per_irq, 0x3);
}

bool timer_has_hpet(void) {
    return g_hpet != NULL;
}

u64 timer_ticks(void) {
    return g_ticks;
}

u64 timer_freq_hz(void) {
    return TIMER_HZ;
}

u64 timer_tsc_freq_hz(void) {
    return g_tsc_freq_hz;
}

static inline u64 muldiv64(u64 a, u64 b, u64 d) {
    /* Overflow-safe 64-bit (a * b) / d using 128-bit intermediate */
    u64 q = a / d;
    u64 r = a % d;
    u64 hi = q * b;
    /* Compute (r * b) / d using hardware divq when r*b fits in 128 bits and quotient < 2^64 */
    u64 prod_lo, prod_hi;
    __asm__("mulq %3" : "=a"(prod_lo), "=d"(prod_hi) : "a"(r), "r"(b));
    if (prod_hi < d) {
        u64 frac_q, frac_r;
        __asm__("divq %4" : "=a"(frac_q), "=d"(frac_r) : "a"(prod_lo), "d"(prod_hi), "r"(d));
        return hi + frac_q;
    }
    /* Fallback: shift down divisor precision if extreme value */
    return hi + (r * (b / d));
}

u64 timer_now_ns(void) {
    if (g_hpet && g_hpet_freq_hz > 0) {
        u64 elapsed = hpet_read(HPET_REG_MAIN_COUNT) - g_hpet_start;
        return muldiv64(elapsed, g_hpet_period_fs, 1000000ULL);
    }
    if (g_tsc_freq_hz > 0) {
        return muldiv64(rdtsc() - g_tsc_start, 1000000000ULL, g_tsc_freq_hz);
    }
    return g_ticks * (1000000000ULL / TIMER_HZ);
}

void timer_busy_wait_us(u64 us) {
    if (g_hpet) {
        hpet_wait_ns(us * 1000ULL);
        return;
    }
    u64 target = timer_now_ns() + us * 1000ULL;
    while (timer_now_ns() < target) cpu_pause();
}
