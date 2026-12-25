#include "blk.h"
#include "fat32.h"
#include "ufs.h"
#include <olive/syscall.h>
#include "mm/heap.h"
#include "console/kprintf.h"
#include "lib/string.h"

typedef struct {
    u32 vol_id;
    u32 dev_id;
    u32 part_idx;
    u32 fs_type;
    u64 start_byte;
    u64 size_bytes;
    char label[16];
    void *fs_ctx;
} MountedVol;

static BlkDevice  g_devs[OLIVE_BLK_MAX_DEVS];
static u32        g_dev_count = 0;
static MountedVol g_vols[OLIVE_BLK_MAX_VOLS];
static u32        g_vol_count = 0;

static u32 g_ufs_present = 0;
static u16 g_ufs_vid = 0;
static u16 g_ufs_did = 0;
static u32 g_ufs_ver = 0;
static u32 g_ufs_hcs = 0;
static u32 g_ufs_hce = 0;

static inline u16 le16(const u8 *p) {
    return (u16)p[0] | ((u16)p[1] << 8);
}

static inline u32 le32(const u8 *p) {
    return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24);
}

static inline u64 le64(const u8 *p) {
    return (u64)le32(p) | ((u64)le32(p + 4) << 32);
}

static void s_copy(char *dst, const char *src, usize cap) {
    usize i = 0;
    while (src && src[i] && i + 1 < cap) { dst[i] = src[i]; i++; }
    dst[i] = 0;
}

void blk_init(void) {
    memset(g_devs, 0, sizeof(g_devs));
    memset(g_vols, 0, sizeof(g_vols));
    g_dev_count = 0;
    g_vol_count = 0;
    g_ufs_present = 0;
    g_ufs_vid = g_ufs_did = 0;
    g_ufs_ver = g_ufs_hcs = g_ufs_hce = 0;
}

void blk_set_ufs_ctrl_info(u16 vid, u16 did, u32 ver, u32 hcs, u32 hce) {
    g_ufs_present = 1U;
    g_ufs_vid = vid;
    g_ufs_did = did;
    g_ufs_ver = ver;
    g_ufs_hcs = hcs;
    g_ufs_hce = hce;
}

bool blk_read_sectors(BlkDevice *dev, u64 lba, u32 count, void *buf) {
    if (!dev || !dev->read_fn || !buf || count == 0) return false;
    if (lba >= dev->sector_count || (u64)count > dev->sector_count - lba) return false;
    if (!dev->read_fn(dev->ctx, lba, count, buf)) return false;
    dev->reads_ok++;
    dev->bytes_read += (u64)count * (u64)dev->sector_size;
    return true;
}

bool blk_read_bytes(BlkDevice *dev, u64 byte_off, void *buf, usize len) {
    if (!dev || !dev->read_fn || !buf) return false;
    if (len == 0) return true;
    u64 sec_sz = (u64)dev->sector_size;
    if (sec_sz != 512ULL && sec_sz != 4096ULL) return false;
    u64 total_bytes = dev->sector_count * sec_sz;
    if (byte_off >= total_bytes || (u64)len > total_bytes - byte_off) return false;

    u8 *scratch = (u8 *)kzalloc((usize)sec_sz);
    if (!scratch) return false;

    u8 *dst = (u8 *)buf;
    usize done = 0;
    while (done < len) {
        u64 cur = byte_off + (u64)done;
        u64 lba = cur / sec_sz;
        usize off_in_sec = (usize)(cur % sec_sz);
        usize chunk = (usize)sec_sz - off_in_sec;
        if (chunk > len - done) chunk = len - done;

        if (!blk_read_sectors(dev, lba, 1U, scratch)) {
            kfree(scratch);
            return false;
        }
        memcpy(dst + done, scratch + off_in_sec, chunk);
        done += chunk;
    }

    kfree(scratch);
    return true;
}

i32 blk_register_volume(BlkDevice *dev, u32 part_idx, u32 fs_type,
                        u64 start_byte, u64 size_bytes, const char *label,
                        void *fs_ctx) {
    if (!dev || g_vol_count >= OLIVE_BLK_MAX_VOLS) return -1;
    MountedVol *v = &g_vols[g_vol_count];
    v->vol_id = g_vol_count;
    v->dev_id = dev->dev_id;
    v->part_idx = part_idx;
    v->fs_type = fs_type;
    v->start_byte = start_byte;
    v->size_bytes = size_bytes;
    s_copy(v->label, (label && label[0]) ? label : "FAT32", sizeof(v->label));
    v->fs_ctx = fs_ctx;
    g_vol_count++;
    kprintf("[BLK]  Mounted read-only FAT32 vol%u \"%s\" on %s p%u (%lu MiB)\n",
            v->vol_id, v->label, dev->name, part_idx, size_bytes / (1024ULL * 1024ULL));
    return (i32)v->vol_id;
}

static u32 scan_gpt_with_stride(BlkDevice *dev, u64 lba_sz) {
    u8 *hdr = (u8 *)kzalloc(512);
    if (!hdr) return 0;
    if (!blk_read_bytes(dev, lba_sz, hdr, 512)) {
        kfree(hdr);
        return 0;
    }
    if (memcmp(hdr, "EFI PART", 8) != 0) {
        kfree(hdr);
        return 0;
    }
    u64 entries_lba = le64(hdr + 72);
    u32 num_entries = le32(hdr + 80);
    u32 entry_size = le32(hdr + 84);
    kfree(hdr);

    if (num_entries == 0 || entry_size < 128 || entry_size > 512) return 0;
    if (num_entries > 128) num_entries = 128;

    u8 *ent = (u8 *)kzalloc(entry_size);
    if (!ent) return 0;

    u32 mounted = 0;
    for (u32 i = 0; i < num_entries; i++) {
        u64 eoff = entries_lba * lba_sz + (u64)i * (u64)entry_size;
        if (!blk_read_bytes(dev, eoff, ent, entry_size)) break;
        bool non_zero = false;
        for (int b = 0; b < 16; b++) {
            if (ent[b] != 0) { non_zero = true; break; }
        }
        if (!non_zero) continue;
        u64 first_lba = le64(ent + 32);
        u64 last_lba = le64(ent + 40);
        if (first_lba == 0 || last_lba < first_lba) continue;
        u64 part_off = first_lba * lba_sz;
        u64 part_sz = (last_lba - first_lba + 1ULL) * lba_sz;
        if (fat32_try_mount(dev, i + 1U, part_off, part_sz)) {
            mounted++;
        }
    }

    kfree(ent);
    return mounted;
}

static void scan_partitions(BlkDevice *dev) {
    u32 mounted = scan_gpt_with_stride(dev, (u64)dev->sector_size);
    if (mounted == 0 && dev->sector_size == 4096U) {
        /* Handle 512-byte GPT images exposed through a 4096-byte UFS LUN */
        mounted = scan_gpt_with_stride(dev, 512ULL);
    }
    if (mounted == 0) {
        u8 *mbr = (u8 *)kzalloc(512);
        if (mbr) {
            if (blk_read_bytes(dev, 0, mbr, 512) && le16(mbr + 510) == 0xAA55U) {
                for (u32 p = 0; p < 4; p++) {
                    const u8 *e = mbr + 446 + p * 16;
                    u8 ptype = e[4];
                    if (ptype == 0x00 || ptype == 0xEE) continue;
                    u32 start_lba = le32(e + 8);
                    u32 num_secs = le32(e + 12);
                    if (start_lba == 0 || num_secs == 0) continue;
                    if (fat32_try_mount(dev, p + 1U,
                                        (u64)start_lba * 512ULL,
                                        (u64)num_secs * 512ULL)) {
                        mounted++;
                    }
                }
            }
            kfree(mbr);
        }
    }
    if (mounted == 0) {
        /* Superfloppy fallback */
        (void)fat32_try_mount(dev, 0, 0, dev->sector_count * (u64)dev->sector_size);
    }
}

i32 blk_register_device(u32 type, const char *name, const char *model,
                        u32 sector_size, u64 sector_count,
                        void *ctx, BlkReadFn read_fn) {
    if (g_dev_count >= OLIVE_BLK_MAX_DEVS || !name || !read_fn) return -1;
    if ((sector_size != 512U && sector_size != 4096U) || sector_count == 0) return -1;

    BlkDevice *d = &g_devs[g_dev_count];
    memset(d, 0, sizeof(*d));
    d->dev_id = g_dev_count;
    d->type = type;
    d->sector_size = sector_size;
    d->sector_count = sector_count;
    s_copy(d->name, name, sizeof(d->name));
    s_copy(d->model, (model && model[0]) ? model : "Block Device", sizeof(d->model));
    d->ctx = ctx;
    d->read_fn = read_fn;
    g_dev_count++;

    u64 mb = (sector_count * (u64)sector_size) / (1024ULL * 1024ULL);
    kprintf("[BLK]  Registered %s (%s, %lu MiB, %uB sectors, read-only)\n",
            d->name, d->model, mb, d->sector_size);

    scan_partitions(d);
    return (i32)d->dev_id;
}

void blk_get_info(OliveStorageInfo *out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));
    out->disk_count = g_dev_count;
    out->vol_count = g_vol_count;
    out->ufs_present = g_ufs_present;
    out->ufs_ver = g_ufs_ver;
    out->ufs_hcs = g_ufs_hcs;
    out->ufs_hce = g_ufs_hce;
    out->ufs_vid = g_ufs_vid;
    out->ufs_did = g_ufs_did;

    for (u32 i = 0; i < g_dev_count; i++) {
        const BlkDevice *d = &g_devs[i];
        OliveDiskInfo *di = &out->disks[i];
        di->dev_id = d->dev_id;
        di->type = d->type;
        di->sector_size = d->sector_size;
        di->read_only = 1U;
        di->sector_count = d->sector_count;
        di->size_mb = (d->sector_count * (u64)d->sector_size) / (1024ULL * 1024ULL);
        di->reads_ok = d->reads_ok;
        di->bytes_read = d->bytes_read;
        s_copy(di->name, d->name, sizeof(di->name));
        s_copy(di->model, d->model, sizeof(di->model));
    }

    for (u32 i = 0; i < g_vol_count; i++) {
        const MountedVol *v = &g_vols[i];
        const BlkDevice *d = &g_devs[v->dev_id];
        OliveVolInfo *vi = &out->vols[i];
        vi->vol_id = v->vol_id;
        vi->dev_id = v->dev_id;
        vi->part_idx = v->part_idx;
        vi->fs_type = v->fs_type;
        vi->read_only = 1U;
        vi->start_lba = v->start_byte / (u64)d->sector_size;
        vi->sector_count = v->size_bytes / (u64)d->sector_size;
        vi->size_mb = v->size_bytes / (1024ULL * 1024ULL);
        s_copy(vi->label, v->label, sizeof(vi->label));
        s_copy(vi->dev_name, d->name, sizeof(vi->dev_name));
    }
}

i64 blk_list_dir(u32 vol_id, const char *path, OliveDirEntry *out, u32 max_entries) {
    if (vol_id >= g_vol_count || !out || max_entries == 0) return OLIVE_ERR_INVAL;
    const MountedVol *v = &g_vols[vol_id];
    if (v->fs_type != OLIVE_FS_FAT32 || !v->fs_ctx) return OLIVE_ERR_NOTFOUND;
    return fat32_list_dir((const Fat32Vol *)v->fs_ctx, (path && path[0]) ? path : "/", out, max_entries);
}

i64 blk_read_file(u32 vol_id, const char *path, u32 offset, u8 *out, u32 max_len) {
    if (vol_id >= g_vol_count || !path || !out || max_len == 0) return OLIVE_ERR_INVAL;
    const MountedVol *v = &g_vols[vol_id];
    if (v->fs_type != OLIVE_FS_FAT32 || !v->fs_ctx) return OLIVE_ERR_NOTFOUND;
    return fat32_read_file((const Fat32Vol *)v->fs_ctx, path, offset, out, max_len);
}

static usize b_str(char *dst, usize pos, usize cap, const char *s) {
    while (*s && pos + 1 < cap) dst[pos++] = *s++;
    return pos;
}

static usize b_u64(char *dst, usize pos, usize cap, u64 v) {
    char tmp[24];
    int n = 0;
    if (v == 0) tmp[n++] = '0';
    else while (v > 0) { tmp[n++] = (char)('0' + (v % 10)); v /= 10; }
    while (n > 0 && pos + 1 < cap) dst[pos++] = tmp[--n];
    return pos;
}

static usize b_hex(char *dst, usize pos, usize cap, u64 v, int w) {
    static const char h[] = "0123456789abcdef";
    for (int i = w - 1; i >= 0 && pos + 1 < cap; i--) dst[pos++] = h[(v >> (i * 4)) & 0xF];
    return pos;
}

static const char *blk_type_str(u32 t) {
    if (t == OLIVE_BLK_TYPE_UFS)  return "UFS";
    if (t == OLIVE_BLK_TYPE_NVME) return "NVMe";
    if (t == OLIVE_BLK_TYPE_USB)  return "USB";
    return "BLK";
}

u32 blk_status_text(char *buf, usize max_len) {
    if (!buf || max_len == 0) return 0;
    usize p = 0;
    if (g_ufs_present) {
        p = b_str(buf, p, max_len, "  UFSHCI ");
        p = b_hex(buf, p, max_len, g_ufs_vid, 4);
        p = b_str(buf, p, max_len, ":");
        p = b_hex(buf, p, max_len, g_ufs_did, 4);
        p = b_str(buf, p, max_len, " v");
        p = b_u64(buf, p, max_len, (g_ufs_ver >> 8) & 0xFFU);
        p = b_str(buf, p, max_len, ".");
        p = b_u64(buf, p, max_len, (g_ufs_ver >> 4) & 0x0FU);
        p = b_str(buf, p, max_len, " hcs=0x");
        p = b_hex(buf, p, max_len, g_ufs_hcs, 2);
        p = b_str(buf, p, max_len, " hce=");
        p = b_u64(buf, p, max_len, g_ufs_hce & 1U);
        p = b_str(buf, p, max_len, " (RO)\n");
    }
    if (g_dev_count == 0) {
        p = b_str(buf, p, max_len, "  No block storage devices registered\n");
    } else {
        p = b_str(buf, p, max_len, "  Disks (read-only):\n");
        for (u32 i = 0; i < g_dev_count; i++) {
            const BlkDevice *d = &g_devs[i];
            u64 mb = (d->sector_count * (u64)d->sector_size) / (1024ULL * 1024ULL);
            p = b_str(buf, p, max_len, "    ");
            p = b_str(buf, p, max_len, d->name);
            p = b_str(buf, p, max_len, "  ");
            p = b_str(buf, p, max_len, blk_type_str(d->type));
            p = b_str(buf, p, max_len, "  ");
            p = b_u64(buf, p, max_len, mb);
            p = b_str(buf, p, max_len, " MiB  ");
            p = b_u64(buf, p, max_len, d->sector_size);
            p = b_str(buf, p, max_len, "B  ");
            p = b_str(buf, p, max_len, d->model);
            p = b_str(buf, p, max_len, "\n");
        }
    }
    if (g_vol_count > 0) {
        p = b_str(buf, p, max_len, "  Volumes (FAT32 RO):\n");
        for (u32 i = 0; i < g_vol_count; i++) {
            const MountedVol *v = &g_vols[i];
            const BlkDevice *d = &g_devs[v->dev_id];
            p = b_str(buf, p, max_len, "    vol");
            p = b_u64(buf, p, max_len, v->vol_id);
            p = b_str(buf, p, max_len, "  ");
            p = b_str(buf, p, max_len, v->label);
            p = b_str(buf, p, max_len, "  (");
            p = b_str(buf, p, max_len, d->name);
            p = b_str(buf, p, max_len, " p");
            p = b_u64(buf, p, max_len, v->part_idx);
            p = b_str(buf, p, max_len, ", ");
            p = b_u64(buf, p, max_len, v->size_bytes / (1024ULL * 1024ULL));
            p = b_str(buf, p, max_len, " MiB)\n");
        }
    }
    buf[p] = 0;
    return (u32)p;
}

typedef struct {
    const u8 *data;
    u32 sec_sz;
    u32 sec_cnt;
} MemBlkCtx;

static bool mem_blk_read(void *ctx, u64 lba, u32 count, void *buf) {
    MemBlkCtx *m = (MemBlkCtx *)ctx;
    if (lba + count > m->sec_cnt) return false;
    memcpy(buf, m->data + lba * m->sec_sz, (usize)count * m->sec_sz);
    return true;
}

bool blk_selftest(void) {
    /* Verify blk_read_bytes over both 512B and 4096B virtual devices */
    u8 *mem = (u8 *)kzalloc(8192);
    if (!mem) return false;
    for (u32 i = 0; i < 8192; i++) mem[i] = (u8)(i * 13U + 7U);

    MemBlkCtx m512 = { mem, 512, 16 };
    BlkDevice d512;
    memset(&d512, 0, sizeof(d512));
    d512.sector_size = 512; d512.sector_count = 16; d512.ctx = &m512; d512.read_fn = mem_blk_read;

    MemBlkCtx m4096 = { mem, 4096, 2 };
    BlkDevice d4096;
    memset(&d4096, 0, sizeof(d4096));
    d4096.sector_size = 4096; d4096.sector_count = 2; d4096.ctx = &m4096; d4096.read_fn = mem_blk_read;

    u8 out[300];
    bool ok = blk_read_bytes(&d512, 500, out, sizeof(out)) &&
              memcmp(out, mem + 500, sizeof(out)) == 0 &&
              blk_read_bytes(&d4096, 4000, out, sizeof(out)) &&
              memcmp(out, mem + 4000, sizeof(out)) == 0;
    kfree(mem);
    if (!ok) { kprintf("[TEST] blk_read_bytes FAIL\n"); return false; }

    if (!fat32_selftest()) { kprintf("[TEST] fat32_selftest FAIL\n"); return false; }
    if (!ufs_selftest()) { kprintf("[TEST] ufs_selftest FAIL\n"); return false; }
    return true;
}
