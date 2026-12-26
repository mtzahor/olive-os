#pragma once

#include <olive/types.h>

/* Warm-reset RAM marker & persistent boot log shared format (UEFI loader <-> kernel). */
#define OLIVE_BOOTLOG_MAGIC         0x474F4C4556494C4FULL /* "OLIVELOG" */
#define OLIVE_BOOTLOG_FMT_REV       1U
#define OLIVE_BOOTLOG_SLOT_COUNT    4U
#define OLIVE_BOOTLOG_PRIMARY_IDX   1U
#define OLIVE_BOOTLOG_PRIMARY_SIZE  65536U /* 64 KiB (16 pages), reserved for klog mirror */
#define OLIVE_BOOTLOG_PROBE_SIZE    4096U  /* 4 KiB (1 page) for auxiliary probe slots */

/* Candidate physical addresses probed before any loader allocations */
#define OLIVE_BOOTLOG_SLOT0_PHYS    0x04000000ULL /*  64 MiB ( 4 KiB) */
#define OLIVE_BOOTLOG_SLOT1_PHYS    0x08000000ULL /* 128 MiB (64 KiB, primary) */
#define OLIVE_BOOTLOG_SLOT2_PHYS    0x10000000ULL /* 256 MiB ( 4 KiB) */
#define OLIVE_BOOTLOG_SLOT3_PHYS    0x20000000ULL /* 512 MiB ( 4 KiB, systems with >=512 MiB+) */

/* OliveBootLogHeader.flags */
#define OLIVE_BOOTLOG_FLAG_MARKER_ONLY  (1U << 0)
#define OLIVE_BOOTLOG_FLAG_CLEAN_REBOOT (1U << 1)
#define OLIVE_BOOTLOG_FLAG_PANIC        (1U << 2)
#define OLIVE_BOOTLOG_FLAG_WATCHDOG     (1U << 3)

typedef enum {
    OLIVE_PROBE_UNAVAIL  = 0, /* address not in RAM or overlaps loader image */
    OLIVE_PROBE_ABSENT   = 1, /* in RAM, no magic (cold boot or cleared/overwritten) */
    OLIVE_PROBE_CORRUPT  = 2, /* magic matched, but rev/phys_addr/CRC invalid */
    OLIVE_PROBE_SURVIVED = 3, /* magic + header CRC32 + payload CRC32 all valid */
} OliveRamProbeStatus;

typedef struct {
    u64 magic;
    u32 rev;
    u32 hdr_crc32;
    u64 boot_id;
    u64 seq;
    u32 flags;
    u32 data_len;
    u32 data_cap;
    u32 data_crc32;
    u64 phys_addr;
    u64 reserved;
} OliveBootLogHeader;

_Static_assert(sizeof(OliveBootLogHeader) == 64, "OliveBootLogHeader must be 64 bytes");

typedef struct {
    u64 phys_addr;
    u32 size_bytes;
    u32 status;       /* OliveRamProbeStatus */
    u32 efi_mem_type; /* EFI_MEMORY_TYPE or 0xFFFFFFFFU if not covered */
    u32 reserved_ok;  /* 1 if reserved by loader as EfiLoaderData */
    u64 observed_qword0;
    u64 prev_boot_id;
    u64 prev_seq;
    u32 prev_flags;
    u32 prev_data_len;
} OliveRamProbeSlot;

typedef struct {
    u32 slot_count;
    u32 survived_count;
    u32 eligible_count;
    u32 reserved0;
    OliveRamProbeSlot slots[OLIVE_BOOTLOG_SLOT_COUNT];
} OliveRamProbeInfo;

static inline u64 olive_bootlog_slot_addr(u32 idx) {
    switch (idx) {
    case 0:  return OLIVE_BOOTLOG_SLOT0_PHYS;
    case 1:  return OLIVE_BOOTLOG_SLOT1_PHYS;
    case 2:  return OLIVE_BOOTLOG_SLOT2_PHYS;
    case 3:  return OLIVE_BOOTLOG_SLOT3_PHYS;
    default: return 0;
    }
}

static inline u32 olive_bootlog_slot_size(u32 idx) {
    if (idx == OLIVE_BOOTLOG_PRIMARY_IDX) return OLIVE_BOOTLOG_PRIMARY_SIZE;
    if (idx < OLIVE_BOOTLOG_SLOT_COUNT) return OLIVE_BOOTLOG_PROBE_SIZE;
    return 0;
}

static inline u32 olive_crc32(const void *data, usize len) {
    const u8 *p = (const u8 *)data;
    u32 crc = 0xFFFFFFFFU;
    for (usize i = 0; i < len; i++) {
        crc ^= (u32)p[i];
        for (int b = 0; b < 8; b++) {
            u32 mask = (u32)(-(i32)(crc & 1U));
            crc = (crc >> 1) ^ (0xEDB88320U & mask);
        }
    }
    return ~crc;
}

static inline u32 olive_bootlog_hdr_crc(const OliveBootLogHeader *h) {
    OliveBootLogHeader copy = *h;
    copy.hdr_crc32 = 0;
    return olive_crc32(&copy, sizeof(copy));
}
