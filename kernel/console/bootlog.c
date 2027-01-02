#include "bootlog.h"
#include "kprintf.h"
#include "mm/pmm.h"
#include "arch/x86_64/cpu.h"
#include "acpi/acpi.h"
#include "acpi/apic.h"
#include "time/timer.h"
#include "proc/elf_load.h"
#include "lib/string.h"

#ifndef OLIVE_BUILD_COMMIT
#define OLIVE_BUILD_COMMIT "unknown"
#endif

static OliveBootLogBootInfo g_info;
static bool g_active = false;
static u8 *g_region = NULL;
static u8 *g_payload = NULL;
static OliveBootLogHeader g_hdr;
static u32 g_crc_state = 0xFFFFFFFFU;
static u64 g_boot_id = 0;
static u64 g_boot_seq = 1;

/* Line buffer for secret redaction before mirroring into reserved RAM */
#define LINE_BUF_CAP 256
static char g_line[LINE_BUF_CAP];
static usize g_line_len = 0;

/* Watchdog state (atomic updates from heartbeat_thread, desktop, & timer_irq_handler) */
static volatile u32 g_wd_enabled = 0;
static volatile u64 g_wd_timeout_ticks = 0;
static volatile u64 g_wd_missed_ticks = 0;
static volatile u64 g_wd_kernel_pets = 0;
static volatile u32 g_wd_desktop_enabled = 0;
static volatile u64 g_wd_desktop_timeout_ticks = 0;
static volatile u64 g_wd_desktop_missed_ticks = 0;
static volatile u64 g_wd_desktop_pets = 0;
static volatile u32 g_wd_fired = 0;

static u64 splitmix64(u64 x) {
    x += 0x9E3779B97F4A7C15ULL;
    x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ULL;
    x = (x ^ (x >> 27)) * 0x94D049BB133111EBULL;
    return x ^ (x >> 31);
}

static void flush_range_to_dram(const void *va, usize len) {
    if (!va || len == 0) return;
    u64 start = ALIGN_DOWN((u64)(usize)va, 64ULL);
    u64 end = ALIGN_UP((u64)(usize)va + (u64)len, 64ULL);
    mfence();
    for (u64 p = start; p < end; p += 64ULL) {
        clflush((const void *)(usize)p);
    }
    mfence();
}

static void recompute_full_crc_locked(void) {
    if (!g_payload) return;
    u32 crc = 0xFFFFFFFFU;
    if ((g_hdr.flags & OLIVE_BOOTLOG_FLAG_WRAPPED) != 0) {
        u32 tail = g_hdr.data_cap - g_hdr.write_pos;
        crc = olive_crc32_update(crc, g_payload + g_hdr.write_pos, tail);
        if (g_hdr.write_pos > 0) {
            crc = olive_crc32_update(crc, g_payload, g_hdr.write_pos);
        }
        g_hdr.data_len = g_hdr.data_cap;
    } else {
        crc = olive_crc32_update(crc, g_payload, g_hdr.data_len);
    }
    g_crc_state = crc;
    g_hdr.committed_len = g_hdr.data_len;
    g_hdr.data_crc32 = ~crc;
}

static void commit_header_locked(void) {
    if (!g_region) return;
    g_hdr.hdr_crc32 = olive_bootlog_hdr_crc(&g_hdr);
    memcpy(g_region, &g_hdr, sizeof(g_hdr));
    flush_range_to_dram(g_region, sizeof(g_hdr));
}

static void append_raw_bytes_locked(const u8 *data, usize len) {
    if (!g_active || !g_payload || len == 0) return;
    u32 cap = g_hdr.data_cap;
    bool wrapped_now = false;
    u32 flush_start = g_hdr.write_pos;

    for (usize i = 0; i < len; i++) {
        g_payload[g_hdr.write_pos] = data[i];
        if ((g_hdr.flags & OLIVE_BOOTLOG_FLAG_WRAPPED) == 0) {
            g_crc_state = olive_crc32_update(g_crc_state, &data[i], 1);
            g_hdr.data_len++;
            g_hdr.committed_len = g_hdr.data_len;
        }
        g_hdr.write_pos++;
        if (g_hdr.write_pos >= cap) {
            g_hdr.write_pos = 0;
            g_hdr.flags |= OLIVE_BOOTLOG_FLAG_WRAPPED;
            g_hdr.data_len = cap;
            wrapped_now = true;
        }
    }

    if (wrapped_now || (g_hdr.flags & OLIVE_BOOTLOG_FLAG_WRAPPED) != 0) {
        flush_range_to_dram(g_payload, cap);
        recompute_full_crc_locked();
    } else {
        flush_range_to_dram(g_payload + flush_start, len);
        g_hdr.data_crc32 = ~g_crc_state;
    }
    commit_header_locked();
}

static char lc(char c) {
    return (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c;
}

static bool match_ci_at(const char *buf, usize len, usize pos, const char *needle) {
    usize i = 0;
    while (needle[i]) {
        if (pos + i >= len || lc(buf[pos + i]) != lc(needle[i])) return false;
        i++;
    }
    return true;
}

static bool is_hex_ch(char c) {
    return (c >= '0' && c <= '9') ||
           (c >= 'a' && c <= 'f') ||
           (c >= 'A' && c <= 'F');
}

static bool is_mac_at(const char *buf, usize len, usize pos) {
    if (pos + 17 > len) return false;
    char sep = buf[pos + 2];
    if (sep != ':' && sep != '-') return false;
    if (pos > 0) {
        char prev = buf[pos - 1];
        if (is_hex_ch(prev) || prev == ':' || prev == '-') return false;
    }
    if (pos + 17 < len) {
        char next = buf[pos + 17];
        if (is_hex_ch(next) || next == ':' || next == '-') return false;
    }
    for (usize g = 0; g < 6; g++) {
        usize off = pos + g * 3;
        if (!is_hex_ch(buf[off]) || !is_hex_ch(buf[off + 1])) return false;
        if (g < 5 && buf[off + 2] != sep) return false;
    }
    return true;
}

/* Redact Wi-Fi passwords and MAC addresses before storing lines in RAM boot log */
static void sanitize_and_emit_line_locked(void) {
    if (g_line_len == 0) return;

    /* Stage 1: redact password in "wifi connect <ssid> <password>" */
    char stage1[LINE_BUF_CAP + 16];
    usize s1_len = 0;
    bool redacted_wifi = false;
    static const char k_wifi[] = "wifi connect ";
    const usize kw_len = sizeof(k_wifi) - 1;
    for (usize i = 0; i + kw_len <= g_line_len; i++) {
        if (!match_ci_at(g_line, g_line_len, i, k_wifi)) continue;
        usize p = i + kw_len;
        while (p < g_line_len && (g_line[p] == ' ' || g_line[p] == '\t')) p++;
        if (p < g_line_len && (g_line[p] == '"' || g_line[p] == '\'')) {
            char q = g_line[p++];
            while (p < g_line_len && g_line[p] != q) p++;
            if (p < g_line_len) p++;
        } else {
            while (p < g_line_len && g_line[p] != ' ' && g_line[p] != '\t' &&
                   g_line[p] != '\n' && g_line[p] != '\r') p++;
        }
        while (p < g_line_len && (g_line[p] == ' ' || g_line[p] == '\t')) p++;
        if (p < g_line_len && g_line[p] != '\n' && g_line[p] != '\r') {
            for (usize k = 0; k < p && s1_len < sizeof(stage1) - 16; k++) stage1[s1_len++] = g_line[k];
            const char *red = "[REDACTED]";
            for (usize k = 0; red[k] && s1_len < sizeof(stage1) - 2; k++) stage1[s1_len++] = red[k];
            if (g_line[g_line_len - 1] == '\n' && s1_len < sizeof(stage1)) stage1[s1_len++] = '\n';
            redacted_wifi = true;
            break;
        }
        break;
    }
    if (!redacted_wifi) {
        for (usize k = 0; k < g_line_len && s1_len < sizeof(stage1); k++) stage1[s1_len++] = g_line[k];
    }

    /* Stage 2: redact MAC addresses (XX:XX:XX:XX:XX:XX or XX-XX-XX-XX-XX-XX) */
    char stage2[LINE_BUF_CAP + 16];
    usize s2_len = 0;
    static const char k_mac_red[] = "[REDACTED-MAC]";
    const usize mr_len = sizeof(k_mac_red) - 1;
    usize idx = 0;
    while (idx < s1_len && s2_len < sizeof(stage2)) {
        if (is_mac_at(stage1, s1_len, idx) && s2_len + mr_len <= sizeof(stage2)) {
            for (usize k = 0; k < mr_len; k++) stage2[s2_len++] = k_mac_red[k];
            idx += 17;
        } else {
            stage2[s2_len++] = stage1[idx++];
        }
    }

    append_raw_bytes_locked((const u8 *)stage2, s2_len);
    g_line_len = 0;
}

void bootlog_push_locked(char c) {
    if (!g_active) return;
    if (g_line_len < LINE_BUF_CAP) {
        g_line[g_line_len++] = c;
    }
    if (c == '\n' || g_line_len >= LINE_BUF_CAP) {
        sanitize_and_emit_line_locked();
    }
}

void bootlog_flush_locked(void) {
    if (!g_active) return;
    sanitize_and_emit_line_locked();
}

static void app_str(char *buf, usize *pos, usize cap, const char *s) {
    if (!buf || !pos || !s || cap == 0) return;
    while (*s && *pos + 1 < cap) buf[(*pos)++] = *s++;
    buf[*pos] = 0;
}

static void app_u64_dec(char *buf, usize *pos, usize cap, u64 v) {
    char tmp[24];
    int n = 0;
    if (v == 0) tmp[n++] = '0';
    else {
        while (v > 0) {
            tmp[n++] = (char)('0' + (v % 10ULL));
            v /= 10ULL;
        }
    }
    while (n > 0 && *pos + 1 < cap) buf[(*pos)++] = tmp[--n];
    if (*pos < cap) buf[*pos] = 0;
}

static void app_u64_hex(char *buf, usize *pos, usize cap, u64 v, int digits) {
    static const char hex[] = "0123456789abcdef";
    app_str(buf, pos, cap, "0x");
    for (int i = digits - 1; i >= 0 && *pos + 1 < cap; i--) {
        buf[(*pos)++] = hex[(v >> (i * 4)) & 0xFU];
    }
    if (*pos < cap) buf[*pos] = 0;
}

static const char *save_status_banner(u32 st) {
    switch (st) {
    case OLIVE_LOG_SAVE_OK:         return "SAVED \\LOG.TXT (previous boot log captured)";
    case OLIVE_LOG_SAVE_PARTIAL:    return "SAVED PARTIAL \\LOG.TXT (recovered trailing lines)";
    case OLIVE_LOG_SAVE_CORRUPT:    return "IGNORED CORRUPT (checksum/header mismatch; nothing written)";
    case OLIVE_LOG_SAVE_READONLY:   return "NOT SAVED (boot volume is read-only)";
    case OLIVE_LOG_SAVE_UNVERIFIED: return "NOT SAVED (boot volume could not be verified)";
    case OLIVE_LOG_SAVE_IOERR:      return "NOT SAVED (UEFI write/flush error)";
    default:                        return "COLD BOOT (no previous log in RAM)";
    }
}

void bootlog_init(const OliveBootInfo *bi) {
    memset(&g_info, 0, sizeof(g_info));
    g_active = false;
    g_region = NULL;
    g_payload = NULL;
    g_line_len = 0;
    g_crc_state = 0xFFFFFFFFU;
    memset(&g_hdr, 0, sizeof(g_hdr));

    if (bi) {
        g_info = bi->bootlog;
    }

    g_boot_seq = g_info.prev_seq + 1ULL;
    u64 seed = rdtsc() ^ ((bi ? bi->rsdp_phys : 0ULL) << 13) ^
               (g_info.prev_boot_id * 0x9E3779B97F4A7C15ULL) ^ g_boot_seq;
    g_boot_id = splitmix64(seed);
    if (g_boot_id == 0 || g_boot_id == g_info.prev_boot_id) {
        g_boot_id = splitmix64(seed ^ 0xA5A5A5A55A5A5A5AULL) | 1ULL;
    }

    if (g_info.reserved_ok && g_info.size_bytes == OLIVE_BOOTLOG_SIZE) {
        g_region = (u8 *)phys_to_virt(g_info.phys_addr);
        g_payload = g_region + sizeof(OliveBootLogHeader);
        memset(g_region, 0, g_info.size_bytes);

        g_hdr.magic = OLIVE_BOOTLOG_MAGIC;
        g_hdr.rev = OLIVE_BOOTLOG_FMT_REV;
        g_hdr.boot_id = g_boot_id;
        g_hdr.seq = g_boot_seq;
        g_hdr.flags = OLIVE_BOOTLOG_FLAG_ACTIVE;
        g_hdr.data_cap = OLIVE_BOOTLOG_DATA_CAP;
        g_hdr.write_pos = 0;
        g_hdr.data_len = 0;
        g_hdr.committed_len = 0;
        g_hdr.data_crc32 = ~0xFFFFFFFFU;
        g_hdr.phys_addr = g_info.phys_addr;
        g_active = true;

        /* Backfill early klog lines printed before pmm_init/bootlog_init */
        static char early_buf[16384];
        usize en = klog_copy(early_buf, sizeof(early_buf));
        for (usize i = 0; i < en; i++) {
            bootlog_push_locked(early_buf[i]);
        }
        bootlog_flush_locked();
        commit_header_locked();
        flush_range_to_dram(g_region, g_info.size_bytes);
        wbinvd();
    }

    if (g_info.save_status == OLIVE_LOG_SAVE_OK || g_info.save_status == OLIVE_LOG_SAVE_PARTIAL) {
        kprintf("[BOOTLOG] %s (%u bytes, rotated_old=%u, prev_boot_id=0x%016lx, prev_seq=%lu)\n",
                save_status_banner(g_info.save_status),
                g_info.saved_bytes, g_info.rotated_old,
                g_info.prev_boot_id, g_info.prev_seq);
    } else if (g_info.save_status == OLIVE_LOG_SAVE_CORRUPT ||
               g_info.save_status == OLIVE_LOG_SAVE_READONLY ||
               g_info.save_status == OLIVE_LOG_SAVE_UNVERIFIED ||
               g_info.save_status == OLIVE_LOG_SAVE_IOERR) {
        kprintf("[BOOTLOG] %s: %s\n",
                save_status_banner(g_info.save_status),
                g_info.save_reason[0] ? g_info.save_reason : "unknown");
    } else {
        kprintf("[BOOTLOG] Cold boot (no previous log in RAM)\n");
    }
    kprintf("[BOOTLOG] Mirror %s (phys=0x%08lx size=%uK boot_id=0x%016lx seq=%lu)\n",
            g_active ? "ACTIVE" : "DISABLED",
            g_info.phys_addr, g_info.size_bytes / 1024U, g_boot_id, g_boot_seq);
}

static NORETURN void do_raw_warm_reset(void) {
    /* Try PCI Reset Control Register warm reset (0xCF9=0x06) first */
    outb(0xCF9, 0x02);
    io_wait();
    outb(0xCF9, 0x06);
    io_wait();
    timer_busy_wait_us(50000);
    const AcpiInfo *ac = acpi_info();
    if (ac->has_reset_reg) {
        if (ac->reset_addr_space == 1 && ac->reset_addr != 0) {
            outb((u16)ac->reset_addr, ac->reset_value);
            io_wait();
        } else if (ac->reset_addr_space == 0 && ac->reset_mmio != NULL) {
            *(volatile u8 *)ac->reset_mmio = ac->reset_value;
        }
        timer_busy_wait_us(50000);
    }
    outb(0xCF9, 0x0E);
    timer_busy_wait_us(20000);
    outb(0x64, 0xFE);
    timer_busy_wait_us(20000);
    struct { u16 limit; u64 base; } PACKED null_idtr = { 0, 0 };
    __asm__ volatile("lidt %0; int3" :: "m"(null_idtr));
    for (;;) {
        cli();
        hlt();
    }
}

static void finalize_log_locked(u32 reason_flag, bool mark_finalized) {
    if (!g_active || !g_region) return;
    bootlog_flush_locked();
    g_hdr.flags |= reason_flag;
    if (mark_finalized) g_hdr.flags |= OLIVE_BOOTLOG_FLAG_FINALIZED;
    recompute_full_crc_locked();
    g_hdr.hdr_crc32 = olive_bootlog_hdr_crc(&g_hdr);
    memcpy(g_region, &g_hdr, sizeof(g_hdr));
    flush_range_to_dram(g_region, g_info.size_bytes);
    wbinvd();
}

NORETURN void bootlog_warm_reset(u32 reason_flag) {
    bootlog_watchdog_disable();
    cli();
    apic_broadcast_halt();
    finalize_log_locked(reason_flag, true);
    do_raw_warm_reset();
}

NORETURN void bootlog_test_corrupt_and_reset(void) {
    bootlog_watchdog_disable();
    cli();
    apic_broadcast_halt();
    if (g_active && g_region) {
        finalize_log_locked(OLIVE_BOOTLOG_FLAG_CLEAN_REBOOT, true);
        /* Flip payload CRC32 while keeping header CRC32 valid to test checksum rejection */
        g_hdr.data_crc32 ^= 0xDEADBEEFU;
        g_hdr.hdr_crc32 = olive_bootlog_hdr_crc(&g_hdr);
        memcpy(g_region, &g_hdr, sizeof(g_hdr));
        flush_range_to_dram(g_region, sizeof(g_hdr));
        wbinvd();
    }
    do_raw_warm_reset();
}

NORETURN void bootlog_test_partial_and_reset(void) {
    bootlog_watchdog_disable();
    cli();
    apic_broadcast_halt();
    if (g_active && g_region && g_payload) {
        /* Commit current prefix cleanly WITHOUT setting FINALIZED */
        finalize_log_locked(OLIVE_BOOTLOG_FLAG_ACTIVE, false);
        /* Append trailing bytes advancing data_len/write_pos WITHOUT updating committed_len/data_crc32 */
        static const char tail[] = "PARTIAL_TAIL_LINE_ALIVE\n";
        usize tlen = sizeof(tail) - 1;
        if ((g_hdr.flags & OLIVE_BOOTLOG_FLAG_WRAPPED) == 0 &&
            g_hdr.write_pos + tlen < g_hdr.data_cap) {
            memcpy(g_payload + g_hdr.write_pos, tail, tlen);
            flush_range_to_dram(g_payload + g_hdr.write_pos, tlen);
            g_hdr.write_pos += (u32)tlen;
            g_hdr.data_len += (u32)tlen;
            g_hdr.hdr_crc32 = olive_bootlog_hdr_crc(&g_hdr);
            memcpy(g_region, &g_hdr, sizeof(g_hdr));
            flush_range_to_dram(g_region, sizeof(g_hdr));
            wbinvd();
        }
    }
    do_raw_warm_reset();
}

void bootlog_watchdog_enable(u64 timeout_ticks) {
    __atomic_store_n(&g_wd_missed_ticks, 0ULL, __ATOMIC_SEQ_CST);
    __atomic_store_n(&g_wd_fired, 0U, __ATOMIC_SEQ_CST);
    __atomic_store_n(&g_wd_timeout_ticks, timeout_ticks, __ATOMIC_SEQ_CST);
    __atomic_store_n(&g_wd_enabled, timeout_ticks > 0 ? 1U : 0U, __ATOMIC_SEQ_CST);
}

static volatile u32 g_wd_saved_enabled = 0;
static volatile u32 g_wd_saved_desktop_enabled = 0;

void bootlog_watchdog_disable(void) {
    __atomic_store_n(&g_wd_enabled, 0U, __ATOMIC_SEQ_CST);
    __atomic_store_n(&g_wd_desktop_enabled, 0U, __ATOMIC_SEQ_CST);
}

void bootlog_watchdog_suspend(void) {
    g_wd_saved_enabled = __atomic_exchange_n(&g_wd_enabled, 0U, __ATOMIC_SEQ_CST);
    g_wd_saved_desktop_enabled = __atomic_exchange_n(&g_wd_desktop_enabled, 0U, __ATOMIC_SEQ_CST);
    __atomic_store_n(&g_wd_missed_ticks, 0ULL, __ATOMIC_SEQ_CST);
    __atomic_store_n(&g_wd_desktop_missed_ticks, 0ULL, __ATOMIC_SEQ_CST);
}

void bootlog_watchdog_resume(void) {
    __atomic_store_n(&g_wd_missed_ticks, 0ULL, __ATOMIC_SEQ_CST);
    __atomic_store_n(&g_wd_desktop_missed_ticks, 0ULL, __ATOMIC_SEQ_CST);
    __atomic_store_n(&g_wd_fired, 0U, __ATOMIC_SEQ_CST);
    __atomic_store_n(&g_wd_enabled, g_wd_saved_enabled, __ATOMIC_SEQ_CST);
    __atomic_store_n(&g_wd_desktop_enabled, g_wd_saved_desktop_enabled, __ATOMIC_SEQ_CST);
}

void bootlog_watchdog_pet(void) {
    __atomic_store_n(&g_wd_missed_ticks, 0ULL, __ATOMIC_SEQ_CST);
    __atomic_add_fetch(&g_wd_kernel_pets, 1ULL, __ATOMIC_RELAXED);
}

void bootlog_desktop_watchdog_pet(u64 timeout_ms) {
    __atomic_store_n(&g_wd_desktop_missed_ticks, 0ULL, __ATOMIC_SEQ_CST);
    __atomic_add_fetch(&g_wd_desktop_pets, 1ULL, __ATOMIC_RELAXED);
    if (timeout_ms > 0ULL) {
        if (timeout_ms < 3000ULL) timeout_ms = 3000ULL;
        if (timeout_ms > 120000ULL) timeout_ms = 120000ULL;
        u64 ticks = (timeout_ms * (u64)TIMER_HZ) / 1000ULL;
        if (ticks == 0ULL) ticks = 1ULL;
        __atomic_store_n(&g_wd_desktop_timeout_ticks, ticks, __ATOMIC_SEQ_CST);
    } else if (__atomic_load_n(&g_wd_desktop_timeout_ticks, __ATOMIC_RELAXED) == 0ULL) {
        __atomic_store_n(&g_wd_desktop_timeout_ticks, 20ULL * (u64)TIMER_HZ, __ATOMIC_SEQ_CST);
    }
    __atomic_store_n(&g_wd_desktop_enabled, 1U, __ATOMIC_SEQ_CST);
}

void bootlog_watchdog_tick(u64 rip) {
    if (__atomic_load_n(&g_wd_enabled, __ATOMIC_RELAXED)) {
        u64 missed = __atomic_add_fetch(&g_wd_missed_ticks, 1ULL, __ATOMIC_RELAXED);
        u64 limit = __atomic_load_n(&g_wd_timeout_ticks, __ATOMIC_RELAXED);
        if (limit > 0 && missed >= limit) {
            if (__atomic_exchange_n(&g_wd_fired, 1U, __ATOMIC_SEQ_CST) == 0) {
                cli();
                __atomic_store_n(&g_wd_enabled, 0U, __ATOMIC_SEQ_CST);
                __atomic_store_n(&g_wd_desktop_enabled, 0U, __ATOMIC_SEQ_CST);
                apic_broadcast_halt();
                char sym[96];
                u64 sym_off = 0;
                bool has_sym = elf_resolve_kernel_symbol(rip, sym, sizeof(sym), &sym_off);
                kprintf_panic("\n[WATCHDOG] Hang detected (no heartbeat for %lus, rip=0x%016lx (%s+0x%lx), commit=%s) — triggering warm reset\n",
                              limit / TIMER_HZ, rip, has_sym ? sym : "<unknown>", has_sym ? sym_off : 0ULL, OLIVE_BUILD_COMMIT);
                bootlog_warm_reset(OLIVE_BOOTLOG_FLAG_WATCHDOG);
            }
        }
    }
    if (__atomic_load_n(&g_wd_desktop_enabled, __ATOMIC_RELAXED)) {
        u64 dmissed = __atomic_add_fetch(&g_wd_desktop_missed_ticks, 1ULL, __ATOMIC_RELAXED);
        u64 dlimit = __atomic_load_n(&g_wd_desktop_timeout_ticks, __ATOMIC_RELAXED);
        if (dlimit > 0 && dmissed >= dlimit) {
            if (__atomic_exchange_n(&g_wd_fired, 1U, __ATOMIC_SEQ_CST) == 0) {
                cli();
                __atomic_store_n(&g_wd_enabled, 0U, __ATOMIC_SEQ_CST);
                __atomic_store_n(&g_wd_desktop_enabled, 0U, __ATOMIC_SEQ_CST);
                apic_broadcast_halt();
                char sym[96];
                u64 sym_off = 0;
                bool has_sym = elf_resolve_kernel_symbol(rip, sym, sizeof(sym), &sym_off);
                u64 kpets = __atomic_load_n(&g_wd_kernel_pets, __ATOMIC_RELAXED);
                kprintf_panic("\n[WATCHDOG] Desktop hang detected (no desktop heartbeat for %lus, kernel_pets=%lu, rip=0x%016lx (%s+0x%lx), commit=%s) — triggering warm reset\n",
                              dlimit / TIMER_HZ, kpets, rip, has_sym ? sym : "<unknown>", has_sym ? sym_off : 0ULL, OLIVE_BUILD_COMMIT);
                bootlog_warm_reset(OLIVE_BOOTLOG_FLAG_WATCHDOG);
            }
        }
    }
}

bool bootlog_prev_saved(void) {
    return g_info.save_status == OLIVE_LOG_SAVE_OK || g_info.save_status == OLIVE_LOG_SAVE_PARTIAL;
}

usize bootlog_status_text(char *buf, usize cap) {
    if (!buf || cap == 0) return 0;
    usize p = 0;
    buf[0] = 0;

    app_str(buf, &p, cap, "PERSISTENT BOOT LOG: ");
    app_str(buf, &p, cap, save_status_banner(g_info.save_status));
    app_str(buf, &p, cap, "\n");

    if (g_info.probe_status == OLIVE_PROBE_SURVIVED) {
        app_str(buf, &p, cap, "  Prev boot: id=");
        app_u64_hex(buf, &p, cap, g_info.prev_boot_id, 16);
        app_str(buf, &p, cap, "  seq=");
        app_u64_dec(buf, &p, cap, g_info.prev_seq);
        app_str(buf, &p, cap, "  bytes=");
        app_u64_dec(buf, &p, cap, g_info.saved_bytes);
        app_str(buf, &p, cap, "  old=");
        app_str(buf, &p, cap, g_info.rotated_old ? "LOG.OLD" : "none");
        app_str(buf, &p, cap, "\n");
    } else if (g_info.save_status != OLIVE_LOG_SAVE_NONE && g_info.save_reason[0]) {
        app_str(buf, &p, cap, "  Reason:    ");
        app_str(buf, &p, cap, g_info.save_reason);
        app_str(buf, &p, cap, "\n");
    }

    app_str(buf, &p, cap, "  This boot: id=");
    app_u64_hex(buf, &p, cap, g_boot_id, 16);
    app_str(buf, &p, cap, "  seq=");
    app_u64_dec(buf, &p, cap, g_boot_seq);
    app_str(buf, &p, cap, "  mirror=");
    app_str(buf, &p, cap, g_active ? "ACTIVE" : "OFF");
    if (g_active) {
        app_str(buf, &p, cap, " (");
        app_u64_dec(buf, &p, cap, g_hdr.data_len);
        app_str(buf, &p, cap, "/");
        app_u64_dec(buf, &p, cap, g_hdr.data_cap);
        app_str(buf, &p, cap, "B)");
    }
    app_str(buf, &p, cap, "\n");

    app_str(buf, &p, cap, "  Region:    ");
    app_u64_hex(buf, &p, cap, g_info.phys_addr, 8);
    app_str(buf, &p, cap, " (");
    app_u64_dec(buf, &p, cap, g_info.size_bytes / 1024U);
    app_str(buf, &p, cap, "K)  efi=");
    if (g_info.efi_mem_type == 0xFFFFFFFFU) app_str(buf, &p, cap, "none");
    else app_u64_dec(buf, &p, cap, g_info.efi_mem_type);
    app_str(buf, &p, cap, "  watchdog=");
    if (__atomic_load_n(&g_wd_enabled, __ATOMIC_RELAXED) ||
        __atomic_load_n(&g_wd_desktop_enabled, __ATOMIC_RELAXED)) {
        app_str(buf, &p, cap, "armed (kernel=");
        if (__atomic_load_n(&g_wd_enabled, __ATOMIC_RELAXED)) {
            app_u64_dec(buf, &p, cap, __atomic_load_n(&g_wd_timeout_ticks, __ATOMIC_RELAXED) / TIMER_HZ);
            app_str(buf, &p, cap, "s");
        } else {
            app_str(buf, &p, cap, "off");
        }
        app_str(buf, &p, cap, ", desktop=");
        if (__atomic_load_n(&g_wd_desktop_enabled, __ATOMIC_RELAXED)) {
            app_u64_dec(buf, &p, cap, __atomic_load_n(&g_wd_desktop_timeout_ticks, __ATOMIC_RELAXED) / TIMER_HZ);
            app_str(buf, &p, cap, "s");
        } else {
            app_str(buf, &p, cap, "off");
        }
        app_str(buf, &p, cap, ")\n");
    } else {
        app_str(buf, &p, cap, "off\n");
    }

    app_str(buf, &p, cap, "  Commands:  savelog  bootlog  (writes LOG.TXT/LOG.OLD on boot volume only)\n");
    return p;
}
