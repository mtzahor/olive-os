#pragma once

#include <olive/types.h>

/* Persistent warm-reset boot log shared format (UEFI loader <-> kernel).
 * Confirmed on both QEMU+OVMF and Intel N150 hardware: 0x08000000 (64 KiB) survives warm reset. */
#define OLIVE_BOOTLOG_MAGIC         0x474F4C4556494C4FULL /* "OLIVELOG" */
#define OLIVE_BOOTLOG_FMT_REV       2U
#define OLIVE_BOOTLOG_PHYS          0x08000000ULL         /* 128 MiB */
#define OLIVE_BOOTLOG_SIZE          65536U                /* 64 KiB (16 pages) */
#define OLIVE_BOOTLOG_DATA_CAP      (OLIVE_BOOTLOG_SIZE - 64U) /* 65472 bytes */

/* OliveBootLogHeader.flags */
#define OLIVE_BOOTLOG_FLAG_ACTIVE       (1U << 0)
#define OLIVE_BOOTLOG_FLAG_CLEAN_REBOOT (1U << 1)
#define OLIVE_BOOTLOG_FLAG_PANIC        (1U << 2)
#define OLIVE_BOOTLOG_FLAG_WATCHDOG     (1U << 3)
#define OLIVE_BOOTLOG_FLAG_WRAPPED      (1U << 4)
#define OLIVE_BOOTLOG_FLAG_FINALIZED    (1U << 5)

typedef enum {
    OLIVE_PROBE_UNAVAIL  = 0, /* address not in RAM or overlaps loader image */
    OLIVE_PROBE_ABSENT   = 1, /* in RAM, no magic (cold boot or cleared/overwritten) */
    OLIVE_PROBE_CORRUPT  = 2, /* magic matched, but rev/phys_addr/CRC invalid */
    OLIVE_PROBE_SURVIVED = 3, /* magic + header CRC32 + payload CRC32 (or committed prefix) valid */
} OliveRamProbeStatus;

typedef enum {
    OLIVE_LOG_SAVE_NONE       = 0, /* no previous boot log present */
    OLIVE_LOG_SAVE_OK         = 1, /* full verified log saved to \LOG.TXT */
    OLIVE_LOG_SAVE_PARTIAL    = 2, /* partial log recovered and saved to \LOG.TXT */
    OLIVE_LOG_SAVE_CORRUPT    = 3, /* magic matched but checksum/header invalid; ignored */
    OLIVE_LOG_SAVE_READONLY   = 4, /* boot volume is read-only; nothing written */
    OLIVE_LOG_SAVE_UNVERIFIED = 5, /* boot device handle could not be verified; nothing written */
    OLIVE_LOG_SAVE_IOERR      = 6, /* UEFI filesystem write/flush failed */
} OliveBootLogSaveStatus;

typedef struct {
    u64 magic;         /* OLIVE_BOOTLOG_MAGIC */
    u32 rev;           /* OLIVE_BOOTLOG_FMT_REV */
    u32 hdr_crc32;     /* IEEE CRC-32 of header with hdr_crc32=0 */
    u64 boot_id;
    u64 seq;
    u32 flags;
    u32 data_cap;      /* OLIVE_BOOTLOG_DATA_CAP */
    u32 write_pos;     /* ring cursor in [0, data_cap) */
    u32 data_len;      /* total valid bytes in payload (<= data_cap) */
    u32 committed_len; /* chronological prefix covered by data_crc32 (<= data_len) */
    u32 data_crc32;    /* IEEE CRC-32 of chronological bytes [0..committed_len) */
    u64 phys_addr;     /* OLIVE_BOOTLOG_PHYS */
} OliveBootLogHeader;

_Static_assert(sizeof(OliveBootLogHeader) == 64, "OliveBootLogHeader must be 64 bytes");

typedef struct {
    u64  phys_addr;
    u32  size_bytes;
    u32  efi_mem_type;
    u32  reserved_ok;
    u32  probe_status;   /* OliveRamProbeStatus */
    u32  save_status;    /* OliveBootLogSaveStatus */
    u32  rotated_old;    /* 1 if previous LOG.TXT was rotated to LOG.OLD */
    u32  saved_bytes;
    u32  prev_flags;
    u64  prev_boot_id;
    u64  prev_seq;
    u64  observed_qword0;
    u64  save_efi_status;
    char save_reason[64];
} OliveBootLogBootInfo;

static inline u32 olive_crc32_update(u32 crc_state, const void *data, usize len) {
    const u8 *p = (const u8 *)data;
    u32 crc = crc_state;
    for (usize i = 0; i < len; i++) {
        crc ^= (u32)p[i];
        for (int b = 0; b < 8; b++) {
            u32 mask = (u32)(-(i32)(crc & 1U));
            crc = (crc >> 1) ^ (0xEDB88320U & mask);
        }
    }
    return crc;
}

static inline u32 olive_crc32(const void *data, usize len) {
    return ~olive_crc32_update(0xFFFFFFFFU, data, len);
}

static inline u32 olive_bootlog_hdr_crc(const OliveBootLogHeader *h) {
    OliveBootLogHeader copy = *h;
    copy.hdr_crc32 = 0;
    return olive_crc32(&copy, sizeof(copy));
}
