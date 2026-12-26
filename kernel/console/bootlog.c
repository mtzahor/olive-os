#include "bootlog.h"
#include "kprintf.h"
#include "mm/pmm.h"
#include "arch/x86_64/cpu.h"
#include "acpi/acpi.h"
#include "lib/string.h"

static OliveRamProbeInfo g_probe;
static u64 g_boot_id = 0;
static u64 g_boot_seq = 1;
static u64 g_prev_boot_id = 0;
static u64 g_prev_seq = 0;
static u32 g_prev_flags = 0;
static u32 g_armed_count = 0;
static u32 g_corrupt_count = 0;

static u64 splitmix64(u64 x) {
    x += 0x9E3779B97F4A7C15ULL;
    x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ULL;
    x = (x ^ (x >> 27)) * 0x94D049BB133111EBULL;
    return x ^ (x >> 31);
}

static void flush_range_to_dram(const void *va, usize len) {
    u64 start = ALIGN_DOWN((u64)(usize)va, 64ULL);
    u64 end = ALIGN_UP((u64)(usize)va + (u64)len, 64ULL);
    mfence();
    for (u64 p = start; p < end; p += 64ULL) {
        clflush((const void *)(usize)p);
    }
    mfence();
    wbinvd();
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

static const char *probe_status_name(u32 st) {
    switch (st) {
    case OLIVE_PROBE_SURVIVED: return "SURVIVED";
    case OLIVE_PROBE_CORRUPT:  return "CORRUPT ";
    case OLIVE_PROBE_ABSENT:   return "ABSENT  ";
    default:                   return "UNAVAIL ";
    }
}

void bootlog_init(const OliveBootInfo *bi) {
    memset(&g_probe, 0, sizeof(g_probe));
    g_prev_boot_id = 0;
    g_prev_seq = 0;
    g_prev_flags = 0;
    g_armed_count = 0;
    g_corrupt_count = 0;

    if (bi) {
        g_probe = bi->ram_probe;
    }

    for (u32 i = 0; i < g_probe.slot_count && i < OLIVE_BOOTLOG_SLOT_COUNT; i++) {
        const OliveRamProbeSlot *s = &g_probe.slots[i];
        if (s->status == OLIVE_PROBE_SURVIVED && s->prev_seq >= g_prev_seq) {
            g_prev_seq = s->prev_seq;
            g_prev_boot_id = s->prev_boot_id;
            g_prev_flags = s->prev_flags;
        } else if (s->status == OLIVE_PROBE_CORRUPT) {
            g_corrupt_count++;
        }
    }

    g_boot_seq = g_prev_seq + 1ULL;
    u64 seed = rdtsc() ^ ((bi ? bi->rsdp_phys : 0ULL) << 13) ^
               (g_prev_boot_id * 0x9E3779B97F4A7C15ULL) ^ g_boot_seq;
    g_boot_id = splitmix64(seed);
    if (g_boot_id == 0 || g_boot_id == g_prev_boot_id) {
        g_boot_id = splitmix64(seed ^ 0xA5A5A5A55A5A5A5AULL) | 1ULL;
    }

    /* Arm fresh markers in every slot reserved by the UEFI loader */
    for (u32 i = 0; i < g_probe.slot_count && i < OLIVE_BOOTLOG_SLOT_COUNT; i++) {
        const OliveRamProbeSlot *s = &g_probe.slots[i];
        if (!s->reserved_ok || s->size_bytes <= sizeof(OliveBootLogHeader)) continue;

        u8 *va = (u8 *)phys_to_virt(s->phys_addr);
        u32 cap = s->size_bytes - (u32)sizeof(OliveBootLogHeader);
        memset(va, 0, s->size_bytes);

        char payload[160];
        usize pp = 0;
        payload[0] = 0;
        app_str(payload, &pp, sizeof(payload), "OLIVE_RAM_MARKER slot=");
        app_u64_dec(payload, &pp, sizeof(payload), i);
        app_str(payload, &pp, sizeof(payload), " phys=");
        app_u64_hex(payload, &pp, sizeof(payload), s->phys_addr, 8);
        app_str(payload, &pp, sizeof(payload), " boot_id=");
        app_u64_hex(payload, &pp, sizeof(payload), g_boot_id, 16);
        app_str(payload, &pp, sizeof(payload), " seq=");
        app_u64_dec(payload, &pp, sizeof(payload), g_boot_seq);
        app_str(payload, &pp, sizeof(payload), "\n");

        if (pp > cap) pp = cap;
        memcpy(va + sizeof(OliveBootLogHeader), payload, pp);

        OliveBootLogHeader hdr;
        memset(&hdr, 0, sizeof(hdr));
        hdr.magic = OLIVE_BOOTLOG_MAGIC;
        hdr.rev = OLIVE_BOOTLOG_FMT_REV;
        hdr.boot_id = g_boot_id;
        hdr.seq = g_boot_seq;
        hdr.flags = OLIVE_BOOTLOG_FLAG_MARKER_ONLY;
        hdr.data_len = (u32)pp;
        hdr.data_cap = cap;
        hdr.data_crc32 = olive_crc32(va + sizeof(OliveBootLogHeader), pp);
        hdr.phys_addr = s->phys_addr;
        hdr.hdr_crc32 = olive_bootlog_hdr_crc(&hdr);
        memcpy(va, &hdr, sizeof(hdr));

        flush_range_to_dram(va, s->size_bytes);
        g_armed_count++;
    }

    if (g_probe.survived_count > 0) {
        kprintf("[RAMPROBE] PASS: RAM marker SURVIVED warm reset (%u/%u slots, prev_boot_id=0x%016lx, prev_seq=%lu -> seq=%lu)\n",
                g_probe.survived_count, g_probe.eligible_count,
                g_prev_boot_id, g_prev_seq, g_boot_seq);
    } else if (g_corrupt_count > 0) {
        kprintf("[RAMPROBE] CORRUPT: %u slot(s) had magic but failed integrity check (0/%u valid)\n",
                g_corrupt_count, g_probe.eligible_count);
    } else {
        kprintf("[RAMPROBE] COLD: No surviving RAM marker from previous boot (0/%u slots)\n",
                g_probe.eligible_count);
    }

    for (u32 i = 0; i < g_probe.slot_count && i < OLIVE_BOOTLOG_SLOT_COUNT; i++) {
        const OliveRamProbeSlot *s = &g_probe.slots[i];
        kprintf("[RAMPROBE] slot=%u phys=0x%08lx size=%uK status=%s efi_type=%u obs0=0x%016lx armed=%s\n",
                i, s->phys_addr, s->size_bytes / 1024U,
                probe_status_name(s->status), s->efi_mem_type,
                s->observed_qword0, s->reserved_ok ? "yes" : "no");
    }
    kprintf("[RAMPROBE] Armed %u slot(s) in RAM (boot_id=0x%016lx, seq=%lu)\n",
            g_armed_count, g_boot_id, g_boot_seq);
}

void bootlog_prepare_warm_reset(u32 reason_flag) {
    for (u32 i = 0; i < g_probe.slot_count && i < OLIVE_BOOTLOG_SLOT_COUNT; i++) {
        const OliveRamProbeSlot *s = &g_probe.slots[i];
        if (!s->reserved_ok || s->size_bytes <= sizeof(OliveBootLogHeader)) continue;
        u8 *va = (u8 *)phys_to_virt(s->phys_addr);
        OliveBootLogHeader hdr;
        memcpy(&hdr, va, sizeof(hdr));
        if (hdr.magic != OLIVE_BOOTLOG_MAGIC || hdr.phys_addr != s->phys_addr) continue;
        hdr.flags |= reason_flag;
        hdr.hdr_crc32 = olive_bootlog_hdr_crc(&hdr);
        memcpy(va, &hdr, sizeof(hdr));
        flush_range_to_dram(va, s->size_bytes);
    }
}

bool bootlog_survived(void) {
    return g_probe.survived_count > 0;
}

usize bootlog_status_text(char *buf, usize cap) {
    if (!buf || cap == 0) return 0;
    usize p = 0;
    buf[0] = 0;

    if (g_probe.survived_count > 0) {
        app_str(buf, &p, cap, "WARM-RESET RAM PROBE: PASS - SURVIVED (");
        app_u64_dec(buf, &p, cap, g_probe.survived_count);
        app_str(buf, &p, cap, "/");
        app_u64_dec(buf, &p, cap, g_probe.eligible_count);
        app_str(buf, &p, cap, " slots)\n");
        app_str(buf, &p, cap, "  Prev boot: id=");
        app_u64_hex(buf, &p, cap, g_prev_boot_id, 16);
        app_str(buf, &p, cap, "  seq=");
        app_u64_dec(buf, &p, cap, g_prev_seq);
        app_str(buf, &p, cap, "  flags=");
        app_u64_hex(buf, &p, cap, g_prev_flags, 4);
        app_str(buf, &p, cap, "\n");
    } else if (g_corrupt_count > 0) {
        app_str(buf, &p, cap, "WARM-RESET RAM PROBE: CORRUPT MARKER DETECTED\n");
    } else {
        app_str(buf, &p, cap, "WARM-RESET RAM PROBE: COLD BOOT (no previous marker)\n");
    }

    app_str(buf, &p, cap, "  This boot: id=");
    app_u64_hex(buf, &p, cap, g_boot_id, 16);
    app_str(buf, &p, cap, "  seq=");
    app_u64_dec(buf, &p, cap, g_boot_seq);
    app_str(buf, &p, cap, "  armed=");
    app_u64_dec(buf, &p, cap, g_armed_count);
    app_str(buf, &p, cap, " slot(s)\n");

    for (u32 i = 0; i < g_probe.slot_count && i < OLIVE_BOOTLOG_SLOT_COUNT; i++) {
        const OliveRamProbeSlot *s = &g_probe.slots[i];
        app_str(buf, &p, cap, "  slot ");
        app_u64_dec(buf, &p, cap, i);
        app_str(buf, &p, cap, "  ");
        app_u64_hex(buf, &p, cap, s->phys_addr, 8);
        app_str(buf, &p, cap, " (");
        u32 kb = s->size_bytes / 1024U;
        if (kb < 10U) app_str(buf, &p, cap, " ");
        app_u64_dec(buf, &p, cap, kb);
        app_str(buf, &p, cap, "K): ");
        app_str(buf, &p, cap, probe_status_name(s->status));
        if (s->efi_mem_type == 0xFFFFFFFFU) {
            app_str(buf, &p, cap, "  efi=none");
        } else {
            app_str(buf, &p, cap, "  efi=");
            app_u64_dec(buf, &p, cap, s->efi_mem_type);
        }
        if (s->status == OLIVE_PROBE_ABSENT || s->status == OLIVE_PROBE_CORRUPT) {
            app_str(buf, &p, cap, "  obs0=");
            app_u64_hex(buf, &p, cap, s->observed_qword0, 16);
        }
        app_str(buf, &p, cap, s->reserved_ok ? "  armed=yes\n" : "  armed=no\n");
    }

    const AcpiInfo *ac = acpi_info();
    app_str(buf, &p, cap, "  ACPI reset: has=");
    app_u64_dec(buf, &p, cap, ac->has_reset_reg ? 1ULL : 0ULL);
    app_str(buf, &p, cap, " space=");
    app_str(buf, &p, cap, ac->reset_addr_space == 1 ? "IO" : (ac->reset_addr_space == 0 ? "MMIO" : "?"));
    app_str(buf, &p, cap, " addr=");
    app_u64_hex(buf, &p, cap, ac->reset_addr, 8);
    app_str(buf, &p, cap, " val=");
    app_u64_hex(buf, &p, cap, ac->reset_value, 2);
    app_str(buf, &p, cap, " (warm path: 0xCF9=0x06)\n");

    if (g_probe.survived_count == 0) {
        app_str(buf, &p, cap, "  Next step: run 'reboot' (warm reset) to verify RAM persistence.\n");
    }
    return p;
}
