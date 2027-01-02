#include "timer.h"
#include "acpi/acpi.h"
#include "acpi/apic.h"
#include "arch/x86_64/cpu.h"
#include "arch/x86_64/idt.h"
#include "mm/vmm.h"
#include "sched/sched.h"
#include "smp/smp.h"
#include "sync/spinlock.h"
#include "console/bootlog.h"
#include "console/kprintf.h"

#define HPET_REG_CAP_ID     0x000
#define HPET_REG_CONFIG     0x010
#define HPET_REG_MAIN_COUNT 0x0F0

static volatile u64 *g_hpet = NULL;
static bool g_hpet_64bit = false;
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
    while ((((hpet_read(HPET_REG_MAIN_COUNT) - start) & (g_hpet_64bit ? ~0ULL : 0xFFFFFFFFULL))) < delta) {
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

void timer_set_slow_tick(bool slow) {
    if (slow) {
        u64 scaled = (u64)g_lapic_ticks_per_irq * 25ULL; /* ~10 Hz (100 ms) */
        if (scaled > 0x7FFFFFFFULL) scaled = 0x7FFFFFFFULL;
        if (scaled < 10000ULL) scaled = 10000ULL;
        apic_start_timer_periodic(IRQ_VEC_TIMER, (u32)scaled, 0x3);
    } else {
        apic_start_timer_periodic(IRQ_VEC_TIMER, g_lapic_ticks_per_irq, 0x3);
    }
}

void timer_init(void) {
    const AcpiInfo *ac = acpi_info();
    const CpuFeatures *cf = cpu_features();

    if (ac->has_hpet) {
        g_hpet = (volatile u64 *)vmm_map_mmio(ac->hpet_phys, PAGE_SIZE);
        u64 cap = hpet_read(HPET_REG_CAP_ID);
        g_hpet_64bit = (cap & (1ULL << 13)) != 0;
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
    if (g_hpet && g_hpet_64bit && g_hpet_freq_hz > 0) {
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

/* ==================== Wall-Clock Time (UEFI + CMOS RTC fallback) ==================== */

#define WALL_MIN_VALID_EPOCH 1704067200ULL /* 2024-01-01T00:00:00Z */

static Spinlock g_wall_lock = SPINLOCK_INIT;
static u64 g_wall_boot_sec = 0;
static u64 g_wall_base_ns  = 0;
static const char *g_wall_src = "UNAVAILABLE";
static OliveTimeInfo g_sys_tz;

static bool is_leap_year(u32 y) {
    return olive_is_leap_year((i32)y);
}

static bool civil_to_unix(u32 y, u32 m, u32 d, u32 hr, u32 mn, u32 sec, u64 *out_sec) {
    static const u8 dim[12] = { 31,28,31,30,31,30,31,31,30,31,30,31 };
    if (y < 2024U || y > 2199U || m < 1U || m > 12U) return false;
    u32 mdays = dim[m - 1U];
    if (m == 2U && is_leap_year(y)) mdays = 29U;
    if (d < 1U || d > mdays || hr > 23U || mn > 59U || sec > 59U) return false;
    i64 days = olive_days_from_civil((i32)y, m, d);
    if (days < 0) return false;
    u64 ep = (u64)days * 86400ULL + (u64)hr * 3600ULL + (u64)mn * 60ULL + (u64)sec;
    if (ep < WALL_MIN_VALID_EPOCH) return false;
    *out_sec = ep;
    return true;
}

static u8 cmos_read_reg(u8 reg) {
    outb(0x70, (u8)(reg & 0x7FU));
    io_wait();
    return inb(0x71);
}

static u8 bcd_to_bin(u8 v) {
    return (u8)((v & 0x0FU) + ((v >> 4) * 10U));
}

static bool cmos_read_unix(u64 *out_sec) {
    u8 s1, m1, h1, d1, mo1, y1, c1;
    u8 s2, m2, h2, d2, mo2, y2, c2;
    u8 regb = 0;
    for (int tries = 0; tries < 8; tries++) {
        u32 spin = 0;
        while ((cmos_read_reg(0x0A) & 0x80U) != 0U && spin < 100000U) spin++;
        s1  = cmos_read_reg(0x00);
        m1  = cmos_read_reg(0x02);
        h1  = cmos_read_reg(0x04);
        d1  = cmos_read_reg(0x07);
        mo1 = cmos_read_reg(0x08);
        y1  = cmos_read_reg(0x09);
        c1  = cmos_read_reg(0x32);

        spin = 0;
        while ((cmos_read_reg(0x0A) & 0x80U) != 0U && spin < 100000U) spin++;
        s2  = cmos_read_reg(0x00);
        m2  = cmos_read_reg(0x02);
        h2  = cmos_read_reg(0x04);
        d2  = cmos_read_reg(0x07);
        mo2 = cmos_read_reg(0x08);
        y2  = cmos_read_reg(0x09);
        c2  = cmos_read_reg(0x32);
        if (s1 == s2 && m1 == m2 && h1 == h2 && d1 == d2 && mo1 == mo2 && y1 == y2 && c1 == c2) {
            regb = cmos_read_reg(0x0B);
            bool pm = (h1 & 0x80U) != 0U;
            h1 &= 0x7FU;
            if ((regb & 0x04U) == 0U) {
                s1  = bcd_to_bin(s1);
                m1  = bcd_to_bin(m1);
                h1  = bcd_to_bin(h1);
                d1  = bcd_to_bin(d1);
                mo1 = bcd_to_bin(mo1);
                y1  = bcd_to_bin(y1);
                c1  = bcd_to_bin(c1);
            }
            if ((regb & 0x02U) == 0U) {
                if (pm && h1 < 12U) h1 = (u8)(h1 + 12U);
                else if (!pm && h1 == 12U) h1 = 0U;
            }
            u32 cent = (c1 >= 20U && c1 <= 21U) ? (u32)c1 : 20U;
            u32 year = cent * 100U + (u32)y1;
            return civil_to_unix(year, mo1, d1, h1, m1, s1, out_sec);
        }
    }
    return false;
}

void timer_init_wall_clock(const OliveBootInfo *bi) {
    u64 flags = spin_lock_irqsave(&g_wall_lock);
    olive_tz_zero(&g_sys_tz, sizeof(g_sys_tz));
    olive_tz_resolve("UTC", &g_sys_tz);
    if (bi && bi->boot_tz_valid &&
        bi->boot_tz_offset_min >= -720 && bi->boot_tz_offset_min <= 840 &&
        bi->boot_tz_offset_min != 0) {
        char spec[16];
        spec[0] = 'U'; spec[1] = 'T'; spec[2] = 'C';
        olive_format_offset(bi->boot_tz_offset_min, true, spec + 3, sizeof(spec) - 3);
        olive_tz_resolve(spec, &g_sys_tz);
    }

    if (bi && bi->boot_time_valid && bi->boot_unix_sec >= WALL_MIN_VALID_EPOCH) {
        g_wall_boot_sec = bi->boot_unix_sec;
        g_wall_base_ns  = timer_now_ns();
        g_wall_src      = "UEFI";
        spin_unlock_irqrestore(&g_wall_lock, flags);
        return;
    }
    spin_unlock_irqrestore(&g_wall_lock, flags);

    u64 rtc_sec = 0;
    if (cmos_read_unix(&rtc_sec) && rtc_sec >= WALL_MIN_VALID_EPOCH) {
        flags = spin_lock_irqsave(&g_wall_lock);
        g_wall_boot_sec = rtc_sec;
        g_wall_base_ns  = timer_now_ns();
        g_wall_src      = "CMOS";
        spin_unlock_irqrestore(&g_wall_lock, flags);
        return;
    }
    flags = spin_lock_irqsave(&g_wall_lock);
    g_wall_boot_sec = 0;
    g_wall_base_ns  = 0;
    g_wall_src      = "UNAVAILABLE";
    spin_unlock_irqrestore(&g_wall_lock, flags);
}

u64 timer_wall_unix_sec(void) {
    u64 flags = spin_lock_irqsave(&g_wall_lock);
    u64 base_sec = g_wall_boot_sec;
    u64 base_ns = g_wall_base_ns;
    spin_unlock_irqrestore(&g_wall_lock, flags);
    if (base_sec == 0) return 0;
    u64 now = timer_now_ns();
    u64 delta = (now >= base_ns) ? (now - base_ns) : 0ULL;
    return base_sec + (delta / 1000000000ULL);
}

void timer_get_time_info(OliveTimeInfo *out) {
    if (!out) return;
    u64 flags = spin_lock_irqsave(&g_wall_lock);
    OliveTimeInfo info = g_sys_tz;
    u64 base_sec = g_wall_boot_sec;
    u64 base_ns = g_wall_base_ns;
    spin_unlock_irqrestore(&g_wall_lock, flags);

    if (!info.tz_name[0]) {
        olive_tz_resolve("UTC", &info);
    }
    if (base_sec != 0) {
        u64 now = timer_now_ns();
        u64 delta = (now >= base_ns) ? (now - base_ns) : 0ULL;
        info.unix_sec = base_sec + (delta / 1000000000ULL);
        info.wall_valid = 1U;
    } else {
        info.unix_sec = 0;
        info.wall_valid = 0U;
    }
    *out = info;
}

i64 timer_set_timezone(const char *tz_spec) {
    if (!tz_spec || !tz_spec[0]) return OLIVE_ERR_INVAL;
    OliveTimeInfo next;
    olive_tz_zero(&next, sizeof(next));
    if (!olive_tz_resolve(tz_spec, &next)) return OLIVE_ERR_INVAL;

    u64 flags = spin_lock_irqsave(&g_wall_lock);
    g_sys_tz = next;
    spin_unlock_irqrestore(&g_wall_lock, flags);

    u64 now_u = timer_wall_unix_sec();
    bool is_dst = false;
    i16 eff = olive_tz_effective_offset(next.tz_offset_min, next.tz_dst_rule, now_u, &is_dst);
    char ob[8];
    olive_format_offset(eff, true, ob, sizeof(ob));
    kprintf("[TIME] Timezone set to %s (%s, UTC%s)\n",
            next.tz_name, is_dst ? next.tz_dst_abbr : next.tz_std_abbr, ob);
    return OLIVE_OK;
}

i64 timer_set_wall_unix_sec(u64 unix_sec) {
    if (unix_sec < WALL_MIN_VALID_EPOCH || unix_sec > 4102444800ULL) return OLIVE_ERR_INVAL;
    u64 flags = spin_lock_irqsave(&g_wall_lock);
    g_wall_boot_sec = unix_sec;
    g_wall_base_ns  = timer_now_ns();
    g_wall_src      = "USER";
    spin_unlock_irqrestore(&g_wall_lock, flags);
    kprintf("[TIME] Wall clock set to %llu UTC\n", (unsigned long long)unix_sec);
    return OLIVE_OK;
}

const char *timer_wall_clock_source(void) {
    return g_wall_src;
}

bool timer_resync_wall_clock(void) {
    u64 rtc_sec = 0;
    if (!cmos_read_unix(&rtc_sec) || rtc_sec < WALL_MIN_VALID_EPOCH) {
        return false;
    }
    u64 flags = spin_lock_irqsave(&g_wall_lock);
    g_wall_boot_sec = rtc_sec;
    g_wall_base_ns  = timer_now_ns();
    if (!g_wall_src || g_wall_src[0] == 'U') {
        if (g_wall_src && g_wall_src[1] == 'N') g_wall_src = "CMOS";
    }
    spin_unlock_irqrestore(&g_wall_lock, flags);
    return true;
}
