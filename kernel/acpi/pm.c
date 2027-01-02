#include "pm.h"
#include "acpi.h"
#include "arch/x86_64/cpu.h"
#include "audio/intel_hda.h"
#include "console/bootlog.h"
#include "console/kprintf.h"
#include "console/serial.h"
#include "gpu/intel_xe.h"
#include "input/i2c_hid.h"
#include "input/pointer.h"
#include "input/ps2.h"
#include "lib/string.h"
#include "sched/sched.h"
#include "storage/blk.h"
#include "sync/spinlock.h"
#include "time/timer.h"
#include "usb/xhci.h"
#include <olive/syscall.h>

static Spinlock g_pm_lock = SPINLOCK_INIT;
static volatile u32 g_pm_in_progress = 0U;
static volatile u32 g_bsp_mwait_word __attribute__((aligned(64))) = 0U;

static struct {
    OliveAcpiLidMap lid_map;
    u32 lid_policy;
    u32 lid_simulated; /* 0 = real, 1 = open, 2 = closed */
    u32 lid_last_state;
    u32 lid_events;
    u32 display_blanked;
    u32 suspend_count;
    u32 last_wake_reason;
    u64 last_sleep_ms;
    u64 total_sleep_ms;
} g_pm;

static u32 pm_extract_lid_bit(u8 raw, const OliveAcpiLidMap *m) {
    u32 shift = (u32)m->bit_off;
    u32 width = (u32)m->bit_len;
    if (shift >= 8U || width == 0U || width > 8U || shift + width > 8U) {
        return OLIVE_LID_UNKNOWN;
    }
    u32 mask = (width == 8U) ? 0xFFU : ((1U << width) - 1U);
    u32 v = ((u32)raw >> shift) & mask;
    bool high = (v != 0U);
    if (m->inverted) high = !high;
    return high ? OLIVE_LID_OPEN : OLIVE_LID_CLOSED;
}

const char *pm_wake_reason_name(u32 reason) {
    switch (reason) {
    case OLIVE_WAKE_PWRBTN:   return "power-button";
    case OLIVE_WAKE_SLPBTN:   return "sleep-button";
    case OLIVE_WAKE_LID_OPEN: return "lid-open";
    case OLIVE_WAKE_INPUT:    return "input";
    case OLIVE_WAKE_CONSOLE:  return "console";
    case OLIVE_WAKE_TIMER:    return "timer";
    default:                  return "none";
    }
}

void pm_init(void) {
    u64 flags = spin_lock_irqsave(&g_pm_lock);
    memset(&g_pm, 0, sizeof(g_pm));
    g_pm.lid_policy = OLIVE_LID_ACT_SUSPEND;
    g_pm.lid_last_state = OLIVE_LID_UNKNOWN;
    spin_unlock_irqrestore(&g_pm_lock, flags);
}

static bool pm_validate_lid_map(const OliveAcpiLidMap *map, const AcpiInfo *ac) {
    if (!map || !ac) return false;
    if (map->source == OLIVE_LID_SRC_NONE) return true;
    if (map->source != OLIVE_LID_SRC_EC_IO && map->source != OLIVE_LID_SRC_EC_MMIO) return false;
    if (map->bit_off >= 8U || map->bit_len == 0U || map->bit_len > 8U) return false;
    if ((u32)map->bit_off + (u32)map->bit_len > 8U) return false;
    if (map->inverted > 1U) return false;
    if (map->source == OLIVE_LID_SRC_EC_IO) {
        if (!ac->ec_present) return false;
        return true; /* u8 byte_off is always 0..255 */
    }
    if (!ac->ec_mmio_present || (u32)map->byte_off >= (u32)ac->ec_mmio_len) return false;
    return true;
}

i64 pm_set_lid_map(const OliveAcpiLidMap *map) {
    if (!map) return OLIVE_ERR_INVAL;
    const AcpiInfo *ac = acpi_info();
    if (!pm_validate_lid_map(map, ac)) return OLIVE_ERR_INVAL;

    u64 flags = spin_lock_irqsave(&g_pm_lock);
    if (map->source == OLIVE_LID_SRC_NONE) {
        memset(&g_pm.lid_map, 0, sizeof(g_pm.lid_map));
    } else {
        g_pm.lid_map = *map;
    }
    spin_unlock_irqrestore(&g_pm_lock, flags);
    if (map->source != OLIVE_LID_SRC_NONE) {
        kprintf("[PM]   Lid map set: src=%s off=0x%02x bit=%u:%u inv=%u (%s)\n",
                map->source == OLIVE_LID_SRC_EC_MMIO ? "ec-mmio" : "ec-io",
                (u32)map->byte_off, (u32)map->bit_off, (u32)map->bit_len,
                (u32)map->inverted, map->from_method ? "_LID" : "heuristic");
    }
    return OLIVE_OK;
}

i64 pm_set_lid_cfg(u32 policy, u32 sim_mode) {
    if (policy > OLIVE_LID_ACT_POWEROFF || sim_mode > OLIVE_LID_SIM_CLOSED) {
        return OLIVE_ERR_INVAL;
    }
    u64 flags = spin_lock_irqsave(&g_pm_lock);
    g_pm.lid_policy = policy;
    if (sim_mode == OLIVE_LID_SIM_REAL) {
        g_pm.lid_simulated = 0U;
    } else if (sim_mode == OLIVE_LID_SIM_OPEN) {
        g_pm.lid_simulated = 1U;
    } else if (sim_mode == OLIVE_LID_SIM_CLOSED) {
        g_pm.lid_simulated = 2U;
    }
    spin_unlock_irqrestore(&g_pm_lock, flags);
    return OLIVE_OK;
}

u32 pm_read_lid_state(void) {
    u64 flags = spin_lock_irqsave(&g_pm_lock);
    u32 sim = g_pm.lid_simulated;
    OliveAcpiLidMap map = g_pm.lid_map;
    spin_unlock_irqrestore(&g_pm_lock, flags);

    u32 state = OLIVE_LID_UNKNOWN;
    if (sim == 1U) {
        state = OLIVE_LID_OPEN;
    } else if (sim == 2U) {
        state = OLIVE_LID_CLOSED;
    } else if (map.source == OLIVE_LID_SRC_EC_IO) {
        u8 val = 0;
        if (acpi_ec_read_byte(map.byte_off, &val) == OLIVE_OK) {
            state = pm_extract_lid_bit(val, &map);
        }
    } else if (map.source == OLIVE_LID_SRC_EC_MMIO) {
        u8 val = 0;
        if (acpi_ec_mem_read_byte(map.byte_off, &val) == OLIVE_OK) {
            state = pm_extract_lid_bit(val, &map);
        }
    }

    flags = spin_lock_irqsave(&g_pm_lock);
    if (state != OLIVE_LID_UNKNOWN &&
        g_pm.lid_last_state != OLIVE_LID_UNKNOWN &&
        state != g_pm.lid_last_state) {
        g_pm.lid_events++;
    }
    if (state != OLIVE_LID_UNKNOWN) {
        g_pm.lid_last_state = state;
    }
    spin_unlock_irqrestore(&g_pm_lock, flags);
    return state;
}

void pm_set_display_blank(bool blank) {
    intel_xe_set_display_blank(blank);
    u64 flags = spin_lock_irqsave(&g_pm_lock);
    g_pm.display_blanked = blank ? 1U : 0U;
    spin_unlock_irqrestore(&g_pm_lock, flags);
}

void pm_get_info(OlivePmInfo *out) {
    if (!out) return;
    u32 lid = pm_read_lid_state();
    const AcpiInfo *ac = acpi_info();
    const CpuFeatures *cf = cpu_features();

    u64 flags = spin_lock_irqsave(&g_pm_lock);
    memset(out, 0, sizeof(*out));
    out->s2idle_supported = 1U;
    out->s3_present = ac->has_s3 ? 1U : 0U;
    out->low_power_s0_idle = ac->low_power_s0_idle ? 1U : 0U;
    out->mwait_supported = cf->has_mwait ? 1U : 0U;
    out->mwait_hint = cf->mwait_cstate_hint;
    out->lid_state = (u8)lid;
    out->lid_policy = (u8)g_pm.lid_policy;
    out->lid_simulated = g_pm.lid_simulated ? 1U : 0U;
    out->display_blanked = g_pm.display_blanked ? 1U : 0U;
    out->lid_map = g_pm.lid_map;
    out->suspend_count = g_pm.suspend_count;
    out->last_wake_reason = g_pm.last_wake_reason;
    out->lid_events = g_pm.lid_events;
    out->last_sleep_ms = g_pm.last_sleep_ms;
    out->total_sleep_ms = g_pm.total_sleep_ms;
    spin_unlock_irqrestore(&g_pm_lock, flags);
}

i64 pm_suspend(const OlivePmSuspendReq *req, OlivePmResult *out) {
    if (!req) return OLIVE_ERR_INVAL;
    if (req->mode != OLIVE_PM_MODE_AUTO && req->mode != OLIVE_PM_MODE_S2IDLE) {
        return OLIVE_ERR_INVAL;
    }
    if (req->wake_after_ms > 86400000U) return OLIVE_ERR_INVAL;

    if (__atomic_exchange_n(&g_pm_in_progress, 1U, __ATOMIC_ACQ_REL) != 0U) {
        return OLIVE_ERR_BUSY;
    }

    u32 wake_mask = req->wake_mask ? req->wake_mask : OLIVE_WAKE_DEFAULT;
    if (req->wake_after_ms > 0U) wake_mask |= OLIVE_WAKE_TIMER;
    bool lid_closed_sleep = (req->flags & OLIVE_PM_SUSP_LID_CLOSED) != 0U;
    bool keep_fb = (req->flags & OLIVE_PM_SUSP_KEEP_FB) != 0U;
    u64 debounce_ns = (req->wake_after_ms > 0U && req->wake_after_ms < 200U) ? 0ULL : 150000000ULL;

    /* Flush all writable volumes & drive caches before entering low-power sleep */
    (void)blk_sync_all_for_shutdown("suspend");

    kprintf("[PM] Entering s2idle (wake_ms=%u, mask=0x%x, lid_closed=%u)\n",
            req->wake_after_ms, wake_mask, lid_closed_sleep ? 1U : 0U);
    bootlog_flush_locked();

    /* Clear stale PM1 wake latches and enable power/sleep buttons */
    (void)acpi_clear_pm1_sts((u16)(OLIVE_ACPI_PM1_PWRBTN_STS |
                                   OLIVE_ACPI_PM1_SLPBTN_STS |
                                   OLIVE_ACPI_PM1_RTC_STS));
    acpi_set_pm1_en((u16)(OLIVE_ACPI_PM1_PWRBTN_STS | OLIVE_ACPI_PM1_SLPBTN_STS));

    if (!keep_fb) {
        intel_xe_set_display_blank(true);
    }
    intel_hda_suspend();
    bootlog_watchdog_suspend();

    u32 aps_total = 0U;
    u32 aps_parked = sched_suspend_quiesce(&aps_total);
    timer_set_slow_tick(true);

    u64 t0_ns = timer_now_ns();
    u64 ev0 = input_wake_event_count();
    u32 wake_reason = 0U;
    u32 poll_div = 0U;

    for (;;) {
        __atomic_store_n(&g_bsp_mwait_word, 0U, __ATOMIC_RELAXED);
        cpu_deep_idle(&g_bsp_mwait_word);

        u64 now_ns = timer_now_ns();
        u64 elapsed_ns = (now_ns >= t0_ns) ? (now_ns - t0_ns) : 0ULL;
        u64 elapsed_ms = elapsed_ns / 1000000ULL;

        if ((wake_mask & OLIVE_WAKE_TIMER) && req->wake_after_ms > 0U &&
            elapsed_ms >= (u64)req->wake_after_ms) {
            wake_reason = OLIVE_WAKE_TIMER;
            break;
        }

        if (elapsed_ns >= debounce_ns) {
            u16 sts = 0U;
            if (acpi_read_pm1_sts(&sts)) {
                if ((wake_mask & OLIVE_WAKE_PWRBTN) && (sts & OLIVE_ACPI_PM1_PWRBTN_STS)) {
                    wake_reason = OLIVE_WAKE_PWRBTN;
                    break;
                }
                if ((wake_mask & OLIVE_WAKE_SLPBTN) && (sts & OLIVE_ACPI_PM1_SLPBTN_STS)) {
                    wake_reason = OLIVE_WAKE_SLPBTN;
                    break;
                }
            }

            if ((wake_mask & OLIVE_WAKE_CONSOLE) && serial_has_rx()) {
                wake_reason = OLIVE_WAKE_CONSOLE;
                break;
            }

            u32 cur_lid = OLIVE_LID_UNKNOWN;
            if ((poll_div++ & 1U) == 0U || lid_closed_sleep) {
                cur_lid = pm_read_lid_state();
            }
            if ((wake_mask & OLIVE_WAKE_LID_OPEN) && lid_closed_sleep && cur_lid == OLIVE_LID_OPEN) {
                wake_reason = OLIVE_WAKE_LID_OPEN;
                break;
            }

            if ((wake_mask & OLIVE_WAKE_INPUT) && !lid_closed_sleep && cur_lid != OLIVE_LID_CLOSED) {
                ps2_poll_once();
                i2c_hid_poll_once();
                xhci_poll_once();
                if (input_wake_event_count() != ev0) {
                    wake_reason = OLIVE_WAKE_INPUT;
                    break;
                }
            }
        }
    }

    u64 slept_ms = (timer_now_ns() >= t0_ns) ? ((timer_now_ns() - t0_ns) / 1000000ULL) : 0ULL;

    timer_set_slow_tick(false);
    (void)acpi_clear_pm1_sts((u16)(OLIVE_ACPI_PM1_PWRBTN_STS |
                                   OLIVE_ACPI_PM1_SLPBTN_STS |
                                   OLIVE_ACPI_PM1_RTC_STS));
    bool rtc_ok = timer_resync_wall_clock();
    if (!keep_fb) {
        intel_xe_set_display_blank(false);
    }
    intel_hda_resume();
    sched_suspend_resume();
    bootlog_watchdog_resume();

    u64 flags = spin_lock_irqsave(&g_pm_lock);
    g_pm.suspend_count++;
    g_pm.last_wake_reason = wake_reason;
    g_pm.last_sleep_ms = slept_ms;
    g_pm.total_sleep_ms += slept_ms;
    if (!keep_fb) g_pm.display_blanked = 0U;
    spin_unlock_irqrestore(&g_pm_lock, flags);

    __atomic_store_n(&g_pm_in_progress, 0U, __ATOMIC_RELEASE);

    u64 resume_sec = timer_wall_unix_sec();
    kprintf("[PM] Resumed from s2idle (wake=%s, slept=%lums, aps=%u/%u, rtc=%s)\n",
            pm_wake_reason_name(wake_reason), slept_ms, aps_parked, aps_total,
            rtc_ok ? "resynced" : "kept");

    if (out) {
        memset(out, 0, sizeof(*out));
        out->wake_reason = wake_reason;
        out->aps_parked = aps_parked;
        out->aps_total = aps_total;
        out->rtc_resynced = rtc_ok ? 1U : 0U;
        out->slept_ms = slept_ms;
        out->resume_unix_sec = resume_sec;
    }
    return OLIVE_OK;
}

bool pm_selftest(void) {
    /* Bitfield extraction and polarity inversion checks */
    OliveAcpiLidMap m = { .source = OLIVE_LID_SRC_EC_IO, .byte_off = 0x10, .bit_off = 3, .bit_len = 1, .inverted = 0 };
    if (pm_extract_lid_bit(0x08U, &m) != OLIVE_LID_OPEN) return false;
    if (pm_extract_lid_bit(0x00U, &m) != OLIVE_LID_CLOSED) return false;
    m.inverted = 1;
    if (pm_extract_lid_bit(0x08U, &m) != OLIVE_LID_CLOSED) return false;
    if (pm_extract_lid_bit(0x00U, &m) != OLIVE_LID_OPEN) return false;
    m.bit_off = 7; m.bit_len = 2; /* overflow past byte */
    if (pm_extract_lid_bit(0xFFU, &m) != OLIVE_LID_UNKNOWN) return false;

    /* Map validation checks (synthetic AcpiInfo, no hardware I/O) */
    AcpiInfo fake_ac;
    memset(&fake_ac, 0, sizeof(fake_ac));
    OliveAcpiLidMap bad_io = { .source = OLIVE_LID_SRC_EC_IO, .byte_off = 1, .bit_off = 0, .bit_len = 1, .inverted = 0 };
    if (pm_validate_lid_map(&bad_io, &fake_ac)) return false;
    fake_ac.ec_present = true;
    if (!pm_validate_lid_map(&bad_io, &fake_ac)) return false;
    OliveAcpiLidMap bad_mmio = { .source = OLIVE_LID_SRC_EC_MMIO, .byte_off = 0x40, .bit_off = 0, .bit_len = 1, .inverted = 0 };
    if (pm_validate_lid_map(&bad_mmio, &fake_ac)) return false;
    fake_ac.ec_mmio_present = true;
    fake_ac.ec_mmio_len = 0x20;
    if (pm_validate_lid_map(&bad_mmio, &fake_ac)) return false;
    bad_mmio.byte_off = 0x10;
    if (!pm_validate_lid_map(&bad_mmio, &fake_ac)) return false;
    OliveAcpiLidMap bad_src = { .source = 9, .byte_off = 0, .bit_off = 0, .bit_len = 1, .inverted = 0 };
    if (pm_validate_lid_map(&bad_src, &fake_ac)) return false;
    return true;
}
