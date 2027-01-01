#include "gpt.h"
#include "fat32.h"
#include <olive/syscall.h>
#include "mm/heap.h"
#include "time/timer.h"
#include "lib/string.h"

/* Pure Ring 0 integer-only Linux-safe GPT partition manager.
 * Hard invariant: ONLY partitions classified as OLIVE_PART_OLIVE_DATA may be
 * deleted or formatted. Linux, Swap, LVM, LUKS, Windows, ESP, and Unknown
 * partitions are ALWAYS protected with OLIVE_ERR_ACCESS. */

static inline u16 le16(const u8 *p) { return (u16)p[0] | ((u16)p[1] << 8); }
static inline u32 le32(const u8 *p) {
    return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24);
}
static inline u64 le64(const u8 *p) {
    return (u64)le32(p) | ((u64)le32(p + 4) << 32);
}
static inline void wr16(u8 *p, u16 v) { p[0] = (u8)v; p[1] = (u8)(v >> 8); }
static inline void wr32(u8 *p, u32 v) {
    p[0] = (u8)v; p[1] = (u8)(v >> 8); p[2] = (u8)(v >> 16); p[3] = (u8)(v >> 24);
}
static inline void wr64(u8 *p, u64 v) { wr32(p, (u32)v); wr32(p + 4, (u32)(v >> 32)); }

static void s_copy(char *dst, const char *src, usize cap) {
    usize i = 0;
    while (src && src[i] && i + 1 < cap) { dst[i] = src[i]; i++; }
    dst[i] = 0;
}

static void s_append(char *dst, usize *pos, usize cap, const char *src) {
    while (*src && *pos + 1 < cap) dst[(*pos)++] = *src++;
    dst[*pos] = 0;
}

static bool guid_is_zero(const u8 g[16]) {
    for (int i = 0; i < 16; i++) if (g[i]) return false;
    return true;
}

static bool guid_eq(const u8 a[16], const u8 b[16]) {
    return memcmp(a, b, 16) == 0;
}

/* Mixed-endian (UEFI/GPT) Type GUIDs */
static const u8 GUID_ESP[16] = {
    0x28,0x73,0x2A,0xC1, 0x1F,0xF8, 0xD2,0x11, 0xBA,0x4B, 0x00,0xA0,0xC9,0x3E,0xC9,0x3B
};
static const u8 GUID_LINUX_FS[16] = {
    0xAF,0x3D,0xC6,0x0F, 0x83,0x84, 0x72,0x47, 0x8E,0x79, 0x3D,0x69,0xD8,0x47,0x7D,0xE4
};
static const u8 GUID_LINUX_ROOT_X64[16] = {
    0x4F,0x68,0xBC,0xE3, 0xE8,0xCD, 0xD2,0x4D, 0xB3,0x03, 0xD2,0x8A,0x3B,0x13,0xB2,0xC7
};
static const u8 GUID_LINUX_HOME[16] = {
    0x33,0x81,0x3A,0x93, 0x20,0x16, 0x1A,0x4A, 0xB5,0x2D, 0x24,0x8A,0xD1,0x58,0xE7,0xAF
};
static const u8 GUID_LINUX_SWAP[16] = {
    0x6D,0xFD,0x57,0x06, 0xAB,0xA4, 0xC4,0x43, 0x84,0xE5, 0x09,0x33,0xC8,0x4B,0x4F,0x4F
};
static const u8 GUID_LINUX_LVM[16] = {
    0x79,0xD3,0xD6,0xE6, 0x07,0xF5, 0xC2,0x44, 0xA2,0x3C, 0x23,0x8F,0x2A,0x3D,0xF9,0x28
};
static const u8 GUID_MS_RESERVED[16] = {
    0x16,0xE3,0xC9,0xE3, 0x5C,0x0B, 0xB8,0x4D, 0x81,0x7D, 0xF9,0x2D,0xF0,0x02,0x15,0xAE
};
static const u8 GUID_MS_BASIC_DATA[16] = {
    0xA2,0xA0,0xD0,0xEB, 0xE5,0xB9, 0x33,0x44, 0x87,0xC0, 0x68,0xB6,0xB7,0x26,0x99,0xC7
};

u32 gpt_crc32(const u8 *data, usize len) {
    u32 crc = 0xFFFFFFFFU;
    for (usize i = 0; i < len; i++) {
        crc ^= data[i];
        for (int b = 0; b < 8; b++) {
            u32 mask = -(crc & 1U);
            crc = (crc >> 1) ^ (0xEDB88320U & mask);
        }
    }
    return ~crc;
}

static void decode_utf16le(const u8 *src, usize bytes, char *dst, usize cap) {
    usize p = 0;
    for (usize i = 0; i + 1 < bytes && p + 1 < cap; i += 2) {
        u16 ch = le16(src + i);
        if (ch == 0) break;
        dst[p++] = (ch < 128U) ? (char)ch : '?';
    }
    dst[p] = 0;
}

static void encode_utf16le(const char *src, u8 *dst, usize dst_bytes) {
    memset(dst, 0, dst_bytes);
    usize p = 0;
    for (usize i = 0; src && src[i] && p + 1 < dst_bytes; i++, p += 2) {
        wr16(dst + p, (u16)(u8)src[i]);
    }
}

static bool starts_with_ci(const char *s, const char *prefix) {
    while (*prefix) {
        char a = *s++, b = *prefix++;
        if (a >= 'a' && a <= 'z') a = (char)(a - 32);
        if (b >= 'a' && b <= 'z') b = (char)(b - 32);
        if (a != b) return false;
    }
    return true;
}

static bool detect_gpt_lba_size(BlkDevice *dev, u32 *out_lba_sz, u8 hdr_out[512]) {
    u32 try_sz[2] = { dev->sector_size, 512U };
    int count = (dev->sector_size == 4096U) ? 2 : 1;
    for (int i = 0; i < count; i++) {
        u32 lsz = try_sz[i];
        if (blk_read_bytes(dev, (u64)lsz, hdr_out, 512) &&
            memcmp(hdr_out, "EFI PART", 8) == 0) {
            if (out_lba_sz) *out_lba_sz = lsz;
            return true;
        }
    }
    if (out_lba_sz) *out_lba_sz = dev->sector_size;
    return false;
}

static void inspect_esp_bootloaders(BlkDevice *dev, u64 part_off, u64 part_sz, OliveDiskLayout *out) {
    Fat32Vol *fv = (Fat32Vol *)kzalloc(sizeof(Fat32Vol));
    if (!fv) return;
    if (!fat32_mount_ctx(dev, part_off, part_sz, fv)) {
        kfree(fv);
        return;
    }

    OliveDirEntry ents[16];
    usize bp = 0;
    out->esp_bootloaders[0] = 0;
    i64 ne = fat32_list_dir(fv, "/EFI", ents, 16);
    if (ne > 0) {
        for (i64 i = 0; i < ne; i++) {
            if (!ents[i].is_dir) continue;
            if (ents[i].name[0] == '.' &&
                (ents[i].name[1] == 0 || (ents[i].name[1] == '.' && ents[i].name[2] == 0))) {
                continue;
            }
            if (bp > 0) s_append(out->esp_bootloaders, &bp, sizeof(out->esp_bootloaders), ", ");
            s_append(out->esp_bootloaders, &bp, sizeof(out->esp_bootloaders), ents[i].name);
            if (starts_with_ci(ents[i].name, "systemd")) out->esp_has_systemd_boot = 1U;
            if (starts_with_ci(ents[i].name, "ubuntu") ||
                starts_with_ci(ents[i].name, "fedora") ||
                starts_with_ci(ents[i].name, "debian") ||
                starts_with_ci(ents[i].name, "arch")   ||
                starts_with_ci(ents[i].name, "grub")   ||
                starts_with_ci(ents[i].name, "opensuse") ||
                starts_with_ci(ents[i].name, "linux")) {
                out->esp_has_linux_boot = 1U;
            }
        }
    }

    OliveDirEntry le[8];
    if (fat32_list_dir(fv, "/loader/entries", le, 8) >= 0) {
        out->esp_has_systemd_boot = 1U;
    }

    OliveDirEntry bx;
    if (fat32_stat(fv, "/EFI/BOOT/BOOTX64.EFI", &bx) == OLIVE_OK && !bx.is_dir && bx.size > 0) {
        if (!fat32_file_is_olive_bootx64(fv, "/EFI/BOOT/BOOTX64.EFI")) {
            out->esp_bootx64_is_non_olive = 1U;
        }
    }

    kfree(fv);
}

static void classify_partition(BlkDevice *dev, const u8 tguid[16], const char *name,
                               u64 part_off, u64 part_sz, u32 *out_kind, char fs_hint[20]) {
    *out_kind = OLIVE_PART_UNKNOWN;
    s_copy(fs_hint, "unknown", 20);

    if (guid_eq(tguid, GUID_ESP)) {
        *out_kind = OLIVE_PART_ESP;
        s_copy(fs_hint, "EFI FAT32", 20);
        return;
    }
    if (guid_eq(tguid, GUID_LINUX_SWAP)) {
        *out_kind = OLIVE_PART_LINUX_SWAP;
        s_copy(fs_hint, "linux-swap", 20);
        return;
    }
    if (guid_eq(tguid, GUID_LINUX_LVM)) {
        *out_kind = OLIVE_PART_LINUX_LVM;
        s_copy(fs_hint, "LVM2", 20);
        return;
    }
    if (guid_eq(tguid, GUID_LINUX_FS) || guid_eq(tguid, GUID_LINUX_ROOT_X64) ||
        guid_eq(tguid, GUID_LINUX_HOME)) {
        *out_kind = OLIVE_PART_LINUX_FS;
        s_copy(fs_hint, "Linux FS", 20);
    } else if (guid_eq(tguid, GUID_MS_RESERVED)) {
        *out_kind = OLIVE_PART_WINDOWS;
        s_copy(fs_hint, "Windows MSR", 20);
        return;
    }

    /* Superblock sniffing (never modifies disk) */
    u8 sig[64];
    if (part_sz >= 1024 && blk_read_bytes(dev, part_off, sig, sizeof(sig))) {
        if (memcmp(sig, "LUKS\xba\xbe", 6) == 0) {
            *out_kind = OLIVE_PART_LUKS;
            s_copy(fs_hint, "LUKS", 20);
            return;
        }
        if (memcmp(sig, "XFSB", 4) == 0) {
            *out_kind = OLIVE_PART_LINUX_FS;
            s_copy(fs_hint, "XFS", 20);
            return;
        }
        if (memcmp(sig + 3, "NTFS    ", 8) == 0) {
            *out_kind = OLIVE_PART_WINDOWS;
            s_copy(fs_hint, "NTFS", 20);
            return;
        }
    }
    if (part_sz >= 2048 && blk_read_bytes(dev, part_off + 1080ULL, sig, 2)) {
        if (le16(sig) == 0xEF53U) {
            *out_kind = OLIVE_PART_LINUX_FS;
            s_copy(fs_hint, "ext2/3/4", 20);
            return;
        }
    }
    if (part_sz >= 4100 && blk_read_bytes(dev, part_off + 4086ULL, sig, 10)) {
        if (memcmp(sig, "SWAPSPACE2", 10) == 0) {
            *out_kind = OLIVE_PART_LINUX_SWAP;
            s_copy(fs_hint, "linux-swap", 20);
            return;
        }
    }
    if (part_sz >= 1024 && blk_read_bytes(dev, part_off + 512ULL, sig, 8)) {
        if (memcmp(sig, "LABELONE", 8) == 0) {
            *out_kind = OLIVE_PART_LINUX_LVM;
            s_copy(fs_hint, "LVM2", 20);
            return;
        }
    }
    if (part_sz >= 66000 && blk_read_bytes(dev, part_off + 65600ULL, sig, 8)) {
        if (memcmp(sig, "_BHRfS_M", 8) == 0) {
            *out_kind = OLIVE_PART_LINUX_FS;
            s_copy(fs_hint, "btrfs", 20);
            return;
        }
    }

    if (guid_eq(tguid, GUID_MS_BASIC_DATA)) {
        if (starts_with_ci(name, "Olive OS")) {
            *out_kind = OLIVE_PART_OLIVE_DATA;
            s_copy(fs_hint, "Olive FAT32", 20);
            return;
        }
        Fat32Vol *fv = (Fat32Vol *)kzalloc(sizeof(Fat32Vol));
        if (fv) {
            if (fat32_mount_ctx(dev, part_off, part_sz, fv)) {
                OliveDirEntry tag;
                if (starts_with_ci(fv->label, "OLIVE-DATA") ||
                    fat32_stat(fv, "/OLIVEOS.TAG", &tag) == OLIVE_OK) {
                    *out_kind = OLIVE_PART_OLIVE_DATA;
                    s_copy(fs_hint, "Olive FAT32", 20);
                } else {
                    *out_kind = OLIVE_PART_FAT32_DATA;
                    s_copy(fs_hint, "FAT32", 20);
                }
            }
            kfree(fv);
        }
    }
}

static bool disk_is_blank(BlkDevice *dev) {
    u8 sec[512];
    if (!blk_read_bytes(dev, 0, sec, 512)) return false;
    if (le16(sec + 510) == 0xAA55U) return false;
    if (blk_read_bytes(dev, 512ULL, sec, 512) && memcmp(sec, "EFI PART", 8) == 0) return false;
    if (dev->sector_size == 4096U &&
        blk_read_bytes(dev, 4096ULL, sec, 512) && memcmp(sec, "EFI PART", 8) == 0) return false;
    if (blk_read_bytes(dev, 1080ULL, sec, 2) && le16(sec) == 0xEF53U) return false;
    if (blk_read_bytes(dev, 0ULL, sec, 16) && memcmp(sec, "LUKS\xba\xbe", 6) == 0) return false;
    return true;
}

static bool validate_header_crc(const u8 hdr[512]) {
    u32 hsz = le32(hdr + 12);
    if (hsz < 92 || hsz > 512) return false;
    u8 copy[512];
    memcpy(copy, hdr, hsz);
    wr32(copy + 16, 0);
    return gpt_crc32(copy, hsz) == le32(hdr + 16);
}

static bool load_and_verify_gpt(BlkDevice *dev, u32 *out_lsz, u8 hdr[512],
                                u8 **out_entries, u32 *out_num, u32 *out_esz) {
    u32 lsz = dev->sector_size;
    if (!detect_gpt_lba_size(dev, &lsz, hdr)) return false;
    if (!validate_header_crc(hdr)) return false;

    u64 entries_lba = le64(hdr + 72);
    u32 num_entries = le32(hdr + 80);
    u32 entry_size = le32(hdr + 84);
    if (num_entries == 0 || num_entries > 256U ||
        entry_size < 128U || entry_size > 512U ||
        (entry_size & (entry_size - 1U)) != 0U) {
        return false;
    }

    usize ent_bytes = (usize)num_entries * (usize)entry_size;
    u8 *entries = (u8 *)kzalloc(ent_bytes);
    if (!entries) return false;
    if (!blk_read_bytes(dev, entries_lba * (u64)lsz, entries, ent_bytes)) {
        kfree(entries);
        return false;
    }

    /* Strictly verify GPT partition entry-array CRC32 before trusting or modifying entries */
    if (gpt_crc32(entries, ent_bytes) != le32(hdr + 88)) {
        kfree(entries);
        return false;
    }

    if (out_lsz) *out_lsz = lsz;
    if (out_num) *out_num = num_entries;
    if (out_esz) *out_esz = entry_size;
    if (out_entries) *out_entries = entries;
    else kfree(entries);
    return true;
}

static i64 gpt_read_layout_locked(BlkDevice *dev, OliveDiskLayout *out) {
    if (!dev || !out) return OLIVE_ERR_INVAL;
    memset(out, 0, sizeof(*out));
    out->dev_id = dev->dev_id;
    out->sector_size = dev->sector_size;
    out->read_only = dev->read_only ? 1U : 0U;
    out->sector_count = dev->sector_count;
    out->size_mb = (dev->sector_count * (u64)dev->sector_size) / (1024ULL * 1024ULL);

    u8 mbr[512];
    if (blk_read_bytes(dev, 0, mbr, 512) && le16(mbr + 510) == 0xAA55U) {
        out->has_mbr = 1U;
    }

    u32 lsz = dev->sector_size;
    u8 hdr[512];
    if (!detect_gpt_lba_size(dev, &lsz, hdr)) {
        out->gpt_lba_size = dev->sector_size;
        out->is_blank = (!out->has_mbr && disk_is_blank(dev)) ? 1U : 0U;
        return OLIVE_OK;
    }

    out->has_gpt = 1U;
    out->gpt_lba_size = lsz;
    out->first_usable_lba = le64(hdr + 40);
    out->last_usable_lba = le64(hdr + 48);

    u8 *entries = NULL;
    u32 num_entries = 0, entry_size = 0;
    if (!load_and_verify_gpt(dev, &lsz, hdr, &entries, &num_entries, &entry_size)) {
        out->gpt_valid = 0U;
        return OLIVE_OK;
    }
    out->gpt_valid = 1U;

    for (u32 i = 0; i < num_entries; i++) {
        const u8 *ent = entries + (usize)i * (usize)entry_size;
        if (guid_is_zero(ent)) continue;
        u64 flba = le64(ent + 32);
        u64 llba = le64(ent + 40);
        if (flba == 0 || llba < flba) continue;

        if (out->part_count >= OLIVE_BLK_MAX_PARTS) continue;
        OlivePartEntry *pe = &out->parts[out->part_count++];
        memset(pe, 0, sizeof(*pe));
        pe->part_idx = i + 1U;
        pe->first_lba = flba;
        pe->last_lba = llba;
        pe->size_mb = ((llba - flba + 1ULL) * (u64)lsz) / (1024ULL * 1024ULL);
        pe->mounted_vol = 0xFFFFFFFFU;
        memcpy(pe->type_guid, ent, 16);
        decode_utf16le(ent + 56, 72, pe->name, sizeof(pe->name));

        u32 kind = OLIVE_PART_UNKNOWN;
        classify_partition(dev, pe->type_guid, pe->name,
                           flba * (u64)lsz, (llba - flba + 1ULL) * (u64)lsz,
                           &kind, pe->fs_hint);
        pe->kind = kind;
        pe->is_protected = (kind == OLIVE_PART_OLIVE_DATA) ? 0U : 1U;

        if (kind == OLIVE_PART_ESP) {
            out->has_esp = 1U;
            if (out->esp_part_idx == 0) out->esp_part_idx = pe->part_idx;
            inspect_esp_bootloaders(dev, flba * (u64)lsz, (llba - flba + 1ULL) * (u64)lsz, out);
        } else if (kind == OLIVE_PART_LINUX_FS || kind == OLIVE_PART_LINUX_SWAP ||
                   kind == OLIVE_PART_LINUX_LVM || kind == OLIVE_PART_LUKS) {
            out->has_linux = 1U;
        }
    }
    kfree(entries);

    /* Sort parts by first_lba to compute free-space gaps cleanly */
    u64 order_s[OLIVE_BLK_MAX_PARTS];
    u64 order_e[OLIVE_BLK_MAX_PARTS];
    u32 ocnt = out->part_count;
    for (u32 i = 0; i < ocnt; i++) {
        order_s[i] = out->parts[i].first_lba;
        order_e[i] = out->parts[i].last_lba;
    }
    for (u32 i = 0; i < ocnt; i++) {
        for (u32 j = i + 1; j < ocnt; j++) {
            if (order_s[j] < order_s[i]) {
                u64 ts = order_s[i]; order_s[i] = order_s[j]; order_s[j] = ts;
                u64 te = order_e[i]; order_e[i] = order_e[j]; order_e[j] = te;
            }
        }
    }

    u64 align = (1024ULL * 1024ULL) / (u64)lsz;
    if (align == 0) align = 1;
    u64 min_gap_lbas = (40ULL * 1024ULL * 1024ULL) / (u64)lsz;
    u64 cursor = out->first_usable_lba;
    for (u32 i = 0; i < ocnt && out->gap_count < OLIVE_BLK_MAX_GAPS; i++) {
        if (order_s[i] > cursor) {
            u64 g0 = ((cursor + align - 1ULL) / align) * align;
            u64 g1 = ((order_s[i] / align) * align);
            if (g1 > g0 && (g1 - g0) >= min_gap_lbas) {
                OliveFreeGap *g = &out->gaps[out->gap_count++];
                g->first_lba = g0;
                g->last_lba = g1 - 1ULL;
                g->size_mb = ((g->last_lba - g->first_lba + 1ULL) * (u64)lsz) / (1024ULL * 1024ULL);
            }
        }
        if (order_e[i] + 1ULL > cursor) cursor = order_e[i] + 1ULL;
    }
    if (out->last_usable_lba > cursor && out->gap_count < OLIVE_BLK_MAX_GAPS) {
        u64 g0 = ((cursor + align - 1ULL) / align) * align;
        u64 g1 = (((out->last_usable_lba + 1ULL) / align) * align);
        if (g1 > g0 && (g1 - g0) >= min_gap_lbas) {
            OliveFreeGap *g = &out->gaps[out->gap_count++];
            g->first_lba = g0;
            g->last_lba = g1 - 1ULL;
            g->size_mb = ((g->last_lba - g->first_lba + 1ULL) * (u64)lsz) / (1024ULL * 1024ULL);
        }
    }
    return OLIVE_OK;
}

i64 gpt_read_layout(BlkDevice *dev, OliveDiskLayout *out) {
    if (!dev || !out) return OLIVE_ERR_INVAL;
    kmutex_lock(&dev->gpt_lock);
    i64 rc = gpt_read_layout_locked(dev, out);
    kmutex_unlock(&dev->gpt_lock);
    return rc;
}

static bool write_both_gpts(BlkDevice *dev, u32 lsz, u8 hdr[512], u8 *entries, u32 num_entries, u32 entry_size) {
    u64 entries_bytes = (u64)num_entries * (u64)entry_size;
    u64 entry_lbas = (entries_bytes + (u64)lsz - 1ULL) / (u64)lsz;
    u64 p_entries_lba = le64(hdr + 72);
    u64 cur_lba = le64(hdr + 24);
    u64 bak_lba = le64(hdr + 32);
    if (bak_lba <= entry_lbas + 1ULL) return false;
    u64 b_entries_lba = bak_lba - entry_lbas;

    u32 ent_crc = gpt_crc32(entries, (usize)entries_bytes);

    /* Primary entry array + header */
    if (!blk_write_bytes(dev, p_entries_lba * (u64)lsz, entries, (usize)entries_bytes)) return false;
    wr32(hdr + 88, ent_crc);
    wr32(hdr + 16, 0);
    wr32(hdr + 16, gpt_crc32(hdr, le32(hdr + 12)));
    if (!blk_write_bytes(dev, cur_lba * (u64)lsz, hdr, 512)) return false;

    /* Backup entry array + header */
    if (!blk_write_bytes(dev, b_entries_lba * (u64)lsz, entries, (usize)entries_bytes)) return false;
    u8 bhdr[512];
    memcpy(bhdr, hdr, 512);
    wr64(bhdr + 24, bak_lba);
    wr64(bhdr + 32, cur_lba);
    wr64(bhdr + 72, b_entries_lba);
    wr32(bhdr + 88, ent_crc);
    wr32(bhdr + 16, 0);
    wr32(bhdr + 16, gpt_crc32(bhdr, le32(bhdr + 12)));
    if (!blk_write_bytes(dev, bak_lba * (u64)lsz, bhdr, 512)) return false;

    return blk_flush(dev);
}

static void make_unique_guid(u8 g[16], u64 seed) {
    u64 x = seed ^ timer_now_ns() ^ 0xA17E0001DEADBEEFULL;
    for (int i = 0; i < 16; i++) {
        x = x * 6364136223846793005ULL + 1442695040888963407ULL;
        g[i] = (u8)(x >> 32);
    }
    g[7] = (u8)((g[7] & 0x0FU) | 0x40U); /* UUID v4 */
    g[8] = (u8)((g[8] & 0x3FU) | 0x80U);
}

static i64 gpt_create_partition_locked(BlkDevice *dev, const OlivePartCreateReq *req) {
    u32 lsz = 0;
    u8 hdr[512];
    u8 *entries = NULL;
    u32 num_entries = 0, entry_size = 0;
    if (!load_and_verify_gpt(dev, &lsz, hdr, &entries, &num_entries, &entry_size)) {
        return OLIVE_ERR_INVAL;
    }

    u64 first_u = le64(hdr + 40);
    u64 last_u = le64(hdr + 48);
    u64 align = (1024ULL * 1024ULL) / (u64)lsz;
    if (align == 0) align = 1;
    u64 min_lbas = (40ULL * 1024ULL * 1024ULL) / (u64)lsz;
    u64 start = ((req->start_lba + align - 1ULL) / align) * align;

    u64 end = 0;
    if (req->size_mb == 0) {
        u64 max_end = (((last_u + 1ULL) / align) * align) - 1ULL;
        for (u32 i = 0; i < num_entries; i++) {
            const u8 *e = entries + (usize)i * (usize)entry_size;
            if (guid_is_zero(e)) continue;
            u64 fl = le64(e + 32);
            if (fl > start) {
                u64 cand = ((fl / align) * align);
                if (cand > 0 && cand - 1ULL < max_end) max_end = cand - 1ULL;
            }
        }
        end = max_end;
    } else {
        if (req->size_mb > (~0ULL) / (1024ULL * 1024ULL)) {
            kfree(entries);
            return OLIVE_ERR_INVAL;
        }
        u64 lbas = (req->size_mb * 1024ULL * 1024ULL) / (u64)lsz;
        if (lbas < min_lbas || start > last_u || lbas > (last_u - start + 1ULL)) {
            kfree(entries);
            return OLIVE_ERR_INVAL;
        }
        end = start + lbas - 1ULL;
    }
    if (start < first_u || end > last_u || end <= start || (end - start + 1ULL) < min_lbas) {
        kfree(entries);
        return OLIVE_ERR_INVAL;
    }

    /* Strictly verify non-overlap against EVERY existing entry and find free slot */
    i32 free_slot = -1;
    for (u32 i = 0; i < num_entries; i++) {
        const u8 *e = entries + (usize)i * (usize)entry_size;
        if (guid_is_zero(e)) {
            if (free_slot < 0) free_slot = (i32)i;
            continue;
        }
        u64 fl = le64(e + 32);
        u64 ll = le64(e + 40);
        if (ll >= start && fl <= end) {
            kfree(entries);
            return OLIVE_ERR_BUSY;
        }
    }
    if (free_slot < 0) {
        kfree(entries);
        return OLIVE_ERR_FULL;
    }

    u8 *slot = entries + (usize)free_slot * (usize)entry_size;
    memset(slot, 0, entry_size);
    memcpy(slot, GUID_MS_BASIC_DATA, 16);
    make_unique_guid(slot + 16, (u64)free_slot + start);
    wr64(slot + 32, start);
    wr64(slot + 40, end);

    char gname[36];
    if (req->name[0] && starts_with_ci(req->name, "Olive OS")) {
        s_copy(gname, req->name, sizeof(gname));
    } else if (req->name[0]) {
        usize gp = 0;
        s_append(gname, &gp, sizeof(gname), "Olive OS ");
        s_append(gname, &gp, sizeof(gname), req->name);
    } else {
        s_copy(gname, "Olive OS Data", sizeof(gname));
    }
    encode_utf16le(gname, slot + 56, 72);

    bool ok = write_both_gpts(dev, lsz, hdr, entries, num_entries, entry_size);
    kfree(entries);
    if (!ok) return OLIVE_ERR_FAULT;

    if (req->format_fat32) {
        u64 part_off = start * (u64)lsz;
        u64 part_sz  = (end - start + 1ULL) * (u64)lsz;
        i64 frc = fat32_format_range(dev, part_off, part_sz,
                                     req->label[0] ? req->label : "OLIVE-DATA", true);
        if (frc != OLIVE_OK) return frc;
    }
    return (i64)(free_slot + 1);
}

i64 gpt_create_partition(BlkDevice *dev, const OlivePartCreateReq *req) {
    if (!dev || !req) return OLIVE_ERR_INVAL;
    if (dev->read_only || !dev->write_fn) return OLIVE_ERR_ACCESS;
    kmutex_lock(&dev->gpt_lock);
    i64 rc = gpt_create_partition_locked(dev, req);
    kmutex_unlock(&dev->gpt_lock);
    return rc;
}

static i64 gpt_delete_partition_locked(BlkDevice *dev, u32 part_idx) {
    u32 lsz = 0;
    u8 hdr[512];
    u8 *entries = NULL;
    u32 num_entries = 0, entry_size = 0;
    if (!load_and_verify_gpt(dev, &lsz, hdr, &entries, &num_entries, &entry_size)) {
        return OLIVE_ERR_INVAL;
    }
    if (part_idx > num_entries) {
        kfree(entries);
        return OLIVE_ERR_INVAL;
    }

    u8 *e = entries + (usize)(part_idx - 1U) * (usize)entry_size;
    if (guid_is_zero(e)) { kfree(entries); return OLIVE_ERR_NOTFOUND; }

    char name[36], hint[20];
    decode_utf16le(e + 56, 72, name, sizeof(name));
    u64 fl = le64(e + 32), ll = le64(e + 40);
    u32 kind = OLIVE_PART_UNKNOWN;
    classify_partition(dev, e, name, fl * (u64)lsz, (ll - fl + 1ULL) * (u64)lsz, &kind, hint);
    if (kind != OLIVE_PART_OLIVE_DATA) {
        kfree(entries);
        return OLIVE_ERR_ACCESS; /* HARD PROTECTION: never delete Linux/ESP/Windows/Unknown */
    }

    memset(e, 0, entry_size);
    bool ok = write_both_gpts(dev, lsz, hdr, entries, num_entries, entry_size);
    kfree(entries);
    return ok ? OLIVE_OK : OLIVE_ERR_FAULT;
}

i64 gpt_delete_partition(BlkDevice *dev, u32 part_idx) {
    if (!dev || part_idx == 0) return OLIVE_ERR_INVAL;
    if (dev->read_only || !dev->write_fn) return OLIVE_ERR_ACCESS;
    kmutex_lock(&dev->gpt_lock);
    i64 rc = gpt_delete_partition_locked(dev, part_idx);
    kmutex_unlock(&dev->gpt_lock);
    return rc;
}

i64 gpt_format_partition(BlkDevice *dev, const OlivePartFormatReq *req) {
    if (!dev || !req || req->part_idx == 0) return OLIVE_ERR_INVAL;
    if (dev->read_only || !dev->write_fn) return OLIVE_ERR_ACCESS;

    kmutex_lock(&dev->gpt_lock);
    OliveDiskLayout *lay = (OliveDiskLayout *)kzalloc(sizeof(OliveDiskLayout));
    if (!lay) {
        kmutex_unlock(&dev->gpt_lock);
        return OLIVE_ERR_NOMEM;
    }
    i64 rc = gpt_read_layout_locked(dev, lay);
    if (rc != OLIVE_OK || !lay->gpt_valid) {
        kfree(lay);
        kmutex_unlock(&dev->gpt_lock);
        return OLIVE_ERR_INVAL;
    }

    i64 ret = OLIVE_ERR_NOTFOUND;
    for (u32 i = 0; i < lay->part_count; i++) {
        const OlivePartEntry *pe = &lay->parts[i];
        if (pe->part_idx != req->part_idx) continue;
        if (pe->kind != OLIVE_PART_OLIVE_DATA) {
            ret = OLIVE_ERR_ACCESS; /* HARD PROTECTION: never format Linux/ESP/Windows/Unknown */
            break;
        }
        u64 lsz = lay->gpt_lba_size;
        ret = fat32_format_range(dev, pe->first_lba * lsz,
                                 (pe->last_lba - pe->first_lba + 1ULL) * lsz,
                                 req->label[0] ? req->label : "OLIVE-DATA", true);
        break;
    }
    kfree(lay);
    kmutex_unlock(&dev->gpt_lock);
    return ret;
}

static i64 gpt_init_blank_disk_locked(BlkDevice *dev, const OliveInitGptReq *req) {
    if (!disk_is_blank(dev)) return OLIVE_ERR_ACCESS; /* HARD PROTECTION: never wipe existing disk */

    u64 total_bytes = dev->sector_count * (u64)dev->sector_size;
    if (total_bytes < 128ULL * 1024ULL * 1024ULL) return OLIVE_ERR_INVAL;

    u32 lsz = dev->sector_size;
    u64 total_lbas = dev->sector_count;
    u32 num_entries = 128U;
    u32 entry_size = 128U;
    u64 ent_bytes = (u64)num_entries * (u64)entry_size;
    u64 ent_lbas = (ent_bytes + (u64)lsz - 1ULL) / (u64)lsz;
    u64 first_u = 2ULL + ent_lbas;
    u64 last_u  = total_lbas - 2ULL - ent_lbas;
    u64 align = (1024ULL * 1024ULL) / (u64)lsz;
    if (align == 0) align = 1;

    u64 esp_mb = req->esp_size_mb ? req->esp_size_mb : 64U;
    if (esp_mb < 40U) esp_mb = 40U;
    if (esp_mb > 1024U) esp_mb = 1024U;
    u64 esp_start = align;
    if (esp_start < first_u) esp_start = ((first_u + align - 1ULL) / align) * align;
    u64 esp_lbas = (esp_mb * 1024ULL * 1024ULL) / (u64)lsz;
    u64 esp_end = esp_start + esp_lbas - 1ULL;

    u64 data_start = esp_end + 1ULL;
    u64 data_end = (((last_u + 1ULL) / align) * align) - 1ULL;
    if (req->data_size_mb > 0) {
        u64 want = ((u64)req->data_size_mb * 1024ULL * 1024ULL) / (u64)lsz;
        if (data_start + want - 1ULL < data_end) data_end = data_start + want - 1ULL;
    }
    if (data_end <= data_start + (40ULL * 1024ULL * 1024ULL) / (u64)lsz) return OLIVE_ERR_INVAL;

    /* Protective MBR at LBA 0 */
    u8 mbr[512];
    memset(mbr, 0, sizeof(mbr));
    mbr[446 + 4] = 0xEE;
    wr32(mbr + 446 + 8, 1U);
    u64 span = (total_lbas - 1ULL > 0xFFFFFFFFULL) ? 0xFFFFFFFFULL : (total_lbas - 1ULL);
    wr32(mbr + 446 + 12, (u32)span);
    wr16(mbr + 510, 0xAA55U);
    if (!blk_write_bytes(dev, 0, mbr, 512)) return OLIVE_ERR_FAULT;

    u8 hdr[512];
    memset(hdr, 0, sizeof(hdr));
    memcpy(hdr, "EFI PART", 8);
    wr32(hdr + 8, 0x00010000U);
    wr32(hdr + 12, 92U);
    wr64(hdr + 24, 1ULL);
    wr64(hdr + 32, total_lbas - 1ULL);
    wr64(hdr + 40, first_u);
    wr64(hdr + 48, last_u);
    make_unique_guid(hdr + 56, total_lbas);
    wr64(hdr + 72, 2ULL);
    wr32(hdr + 80, num_entries);
    wr32(hdr + 84, entry_size);

    u8 *entries = (u8 *)kzalloc((usize)ent_bytes);
    if (!entries) return OLIVE_ERR_NOMEM;

    /* Partition 1: EFI System Partition */
    u8 *p1 = entries;
    memcpy(p1, GUID_ESP, 16);
    make_unique_guid(p1 + 16, esp_start);
    wr64(p1 + 32, esp_start);
    wr64(p1 + 40, esp_end);
    encode_utf16le("EFI System", p1 + 56, 72);

    /* Partition 2: Olive OS Data */
    u8 *p2 = entries + entry_size;
    memcpy(p2, GUID_MS_BASIC_DATA, 16);
    make_unique_guid(p2 + 16, data_start);
    wr64(p2 + 32, data_start);
    wr64(p2 + 40, data_end);
    encode_utf16le("Olive OS Data", p2 + 56, 72);

    bool ok = write_both_gpts(dev, lsz, hdr, entries, num_entries, entry_size);
    kfree(entries);
    if (!ok) return OLIVE_ERR_FAULT;

    i64 rc = fat32_format_range(dev, esp_start * (u64)lsz,
                                (esp_end - esp_start + 1ULL) * (u64)lsz, "OLIVEOS", false);
    if (rc != OLIVE_OK) return rc;
    return fat32_format_range(dev, data_start * (u64)lsz,
                              (data_end - data_start + 1ULL) * (u64)lsz,
                              req->data_label[0] ? req->data_label : "OLIVE-DATA", true);
}

i64 gpt_init_blank_disk(BlkDevice *dev, const OliveInitGptReq *req) {
    if (!dev || !req) return OLIVE_ERR_INVAL;
    if (dev->read_only || !dev->write_fn) return OLIVE_ERR_ACCESS;
    kmutex_lock(&dev->gpt_lock);
    i64 rc = gpt_init_blank_disk_locked(dev, req);
    kmutex_unlock(&dev->gpt_lock);
    return rc;
}

/* ==================== Deterministic Self-Test (Sparse Virtual Disk) ==================== */

typedef struct {
    u64 lba;
    u8  data[512];
} SparseSec;

typedef struct {
    SparseSec *secs;
    u32 count;
    u32 cap;
} SparseDisk;

static bool sp_read(void *ctx, u64 lba, u32 count, void *buf) {
    SparseDisk *sd = (SparseDisk *)ctx;
    u8 *dst = (u8 *)buf;
    for (u32 n = 0; n < count; n++) {
        memset(dst + n * 512U, 0, 512);
        for (u32 i = 0; i < sd->count; i++) {
            if (sd->secs[i].lba == lba + n) {
                memcpy(dst + n * 512U, sd->secs[i].data, 512);
                break;
            }
        }
    }
    return true;
}

static bool sp_write(void *ctx, u64 lba, u32 count, const void *buf) {
    SparseDisk *sd = (SparseDisk *)ctx;
    const u8 *src = (const u8 *)buf;
    for (u32 n = 0; n < count; n++) {
        bool found = false;
        for (u32 i = 0; i < sd->count; i++) {
            if (sd->secs[i].lba == lba + n) {
                memcpy(sd->secs[i].data, src + n * 512U, 512);
                found = true;
                break;
            }
        }
        if (!found) {
            if (sd->count >= sd->cap) return false;
            sd->secs[sd->count].lba = lba + n;
            memcpy(sd->secs[sd->count].data, src + n * 512U, 512);
            sd->count++;
        }
    }
    return true;
}

static bool sp_flush(void *ctx) { (void)ctx; return true; }

bool gpt_selftest(void) {
    /* 1. Verify standard IEEE CRC32 vector ("123456789" -> 0xCBF43926) */
    if (gpt_crc32((const u8 *)"123456789", 9) != 0xCBF43926U) return false;

    /* 2. Build sparse 512 MiB disk with a protected Linux ext4 partition */
    SparseDisk sd;
    sd.cap = 160;
    sd.count = 0;
    sd.secs = (SparseSec *)kzalloc(sizeof(SparseSec) * sd.cap);
    if (!sd.secs) return false;

    BlkDevice dev;
    memset(&dev, 0, sizeof(dev));
    dev.sector_size = 512;
    dev.sector_count = 1048576ULL; /* 512 MiB */
    dev.read_only = false;
    dev.ctx = &sd;
    dev.read_fn = sp_read;
    dev.write_fn = sp_write;
    dev.flush_fn = sp_flush;

    u8 hdr[512];
    memset(hdr, 0, sizeof(hdr));
    memcpy(hdr, "EFI PART", 8);
    wr32(hdr + 8, 0x00010000U);
    wr32(hdr + 12, 92U);
    wr64(hdr + 24, 1ULL);
    wr64(hdr + 32, dev.sector_count - 1ULL);
    wr64(hdr + 40, 34ULL);
    wr64(hdr + 48, dev.sector_count - 34ULL);
    wr64(hdr + 72, 2ULL);
    wr32(hdr + 80, 128U);
    wr32(hdr + 84, 128U);

    u8 *entries = (u8 *)kzalloc(128 * 128);
    OliveDiskLayout *lay = (OliveDiskLayout *)kzalloc(sizeof(OliveDiskLayout));
    bool ok = false;
    if (!entries || !lay) goto out;

    /* Protective MBR */
    u8 mbr[512];
    memset(mbr, 0, sizeof(mbr));
    wr16(mbr + 510, 0xAA55U);
    sp_write(&sd, 0, 1, mbr);

    /* Partition 1: Linux ext4 at LBA 2048..206847 (100 MiB) */
    memcpy(entries, GUID_LINUX_FS, 16);
    wr64(entries + 32, 2048ULL);
    wr64(entries + 40, 206847ULL);
    encode_utf16le("LinuxRoot", entries + 56, 72);
    u8 ext_sb[512];
    memset(ext_sb, 0, sizeof(ext_sb));
    wr16(ext_sb + (1080 - 1024), 0xEF53U);
    sp_write(&sd, 2048ULL + 2ULL, 1, ext_sb);

    if (!write_both_gpts(&dev, 512, hdr, entries, 128, 128)) goto out;

    /* Read layout -> must flag Linux + protected + 1 free gap */
    if (gpt_read_layout(&dev, lay) != OLIVE_OK) goto out;
    if (!lay->gpt_valid || !lay->has_linux || lay->part_count != 1 || lay->gap_count != 1) goto out;
    if (lay->parts[0].kind != OLIVE_PART_LINUX_FS || !lay->parts[0].is_protected) goto out;

    /* Hard guards: delete/format Linux & init blank disk MUST return OLIVE_ERR_ACCESS */
    if (gpt_delete_partition(&dev, 1) != OLIVE_ERR_ACCESS) goto out;
    OlivePartFormatReq freq; memset(&freq, 0, sizeof(freq)); freq.part_idx = 1;
    if (gpt_format_partition(&dev, &freq) != OLIVE_ERR_ACCESS) goto out;
    OliveInitGptReq ireq; memset(&ireq, 0, sizeof(ireq));
    if (gpt_init_blank_disk(&dev, &ireq) != OLIVE_ERR_ACCESS) goto out;

    /* Reject overlapping partition creation */
    OlivePartCreateReq bad; memset(&bad, 0, sizeof(bad));
    bad.start_lba = 4096ULL; bad.size_mb = 64;
    if (gpt_create_partition(&dev, &bad) != OLIVE_ERR_BUSY) goto out;

    /* Create valid Olive OS Data partition inside free gap */
    OlivePartCreateReq good; memset(&good, 0, sizeof(good));
    good.start_lba = lay->gaps[0].first_lba; good.size_mb = 64; good.format_fat32 = 0;
    i64 np = gpt_create_partition(&dev, &good);
    if (np != 2) goto out;

    if (gpt_read_layout(&dev, lay) != OLIVE_OK) goto out;
    if (!lay->gpt_valid || lay->part_count != 2 || lay->parts[1].kind != OLIVE_PART_OLIVE_DATA ||
        lay->parts[1].is_protected != 0) goto out;

    /* Verify backup GPT CRC32 matches */
    u8 bhdr[512];
    sp_read(&sd, dev.sector_count - 1ULL, 1, bhdr);
    if (!validate_header_crc(bhdr)) goto out;

    /* Deleting Olive Data partition succeeds and leaves Linux untouched */
    if (gpt_delete_partition(&dev, 2) != OLIVE_OK) goto out;
    if (gpt_read_layout(&dev, lay) != OLIVE_OK) goto out;
    if (!lay->gpt_valid || lay->part_count != 1 || lay->parts[0].kind != OLIVE_PART_LINUX_FS) goto out;

    /* Flip 1 bit in GPT entry array without updating CRC -> MUST fail closed */
    u8 ent_sec[512];
    sp_read(&sd, 2ULL, 1, ent_sec);
    ent_sec[10] ^= 0x01U;
    sp_write(&sd, 2ULL, 1, ent_sec);
    if (gpt_read_layout(&dev, lay) != OLIVE_OK || lay->gpt_valid != 0 || lay->part_count != 0) goto out;
    if (gpt_create_partition(&dev, &good) != OLIVE_ERR_INVAL) goto out;
    if (gpt_delete_partition(&dev, 1) != OLIVE_ERR_INVAL) goto out;
    if (gpt_format_partition(&dev, &freq) != OLIVE_ERR_INVAL) goto out;
    ent_sec[10] ^= 0x01U;
    sp_write(&sd, 2ULL, 1, ent_sec);
    if (gpt_read_layout(&dev, lay) != OLIVE_OK || !lay->gpt_valid || lay->part_count != 1) goto out;
    ok = true;

out:
    if (lay) kfree(lay);
    if (entries) kfree(entries);
    kfree(sd.secs);
    return ok;
}
