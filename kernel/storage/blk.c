#include "blk.h"
#include "fat32.h"
#include "gpt.h"
#include "ufs.h"
#include <olive/syscall.h>
#include "mm/heap.h"
#include "console/kprintf.h"
#include "lib/string.h"
#include "sync/mutex.h"
#include "sched/thread.h"

typedef struct {
    bool active;
    u32  in_flight;
    u32  vol_id;
    u32  dev_id;
    u32  part_idx;
    u32  fs_type;
    u32  part_kind;
    bool is_esp;
    bool is_olive_data;
    bool read_only;
    u64  start_byte;
    u64  size_bytes;
    char label[16];
    void *fs_ctx;
} MountedVol;

static BlkDevice  g_devs[OLIVE_BLK_MAX_DEVS];
static u32        g_dev_count = 0;
static MountedVol g_vols[OLIVE_BLK_MAX_VOLS];
static u32        g_vol_count = 0;
static KernelMutex g_vol_lock = KERNEL_MUTEX_INIT;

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

static void s_copy(char *dst, const char *src, usize cap) {
    usize i = 0;
    while (src && src[i] && i + 1 < cap) { dst[i] = src[i]; i++; }
    dst[i] = 0;
}

static char up_c(char c) {
    return (c >= 'a' && c <= 'z') ? (char)(c - 32) : c;
}

static bool eq_ci(const char *a, const char *b) {
    while (*a && *b) {
        if (up_c(*a) != up_c(*b)) return false;
        a++; b++;
    }
    return *a == 0 && *b == 0;
}

static bool starts_ci(const char *s, const char *prefix) {
    while (*prefix) {
        if (up_c(*s++) != up_c(*prefix++)) return false;
    }
    return true;
}

void blk_init(void) {
    kmutex_init(&g_vol_lock);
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

BlkDevice *blk_get_device(u32 dev_id) {
    if (dev_id >= g_dev_count) return NULL;
    return &g_devs[dev_id];
}

bool blk_read_sectors(BlkDevice *dev, u64 lba, u32 count, void *buf) {
    if (!dev || !dev->read_fn || !buf || count == 0) return false;
    if (lba >= dev->sector_count || (u64)count > dev->sector_count - lba) return false;
    if (!dev->read_fn(dev->ctx, lba, count, buf)) return false;
    __atomic_fetch_add(&dev->reads_ok, 1ULL, __ATOMIC_RELAXED);
    __atomic_fetch_add(&dev->bytes_read, (u64)count * (u64)dev->sector_size, __ATOMIC_RELAXED);
    return true;
}

bool blk_read_bytes(BlkDevice *dev, u64 byte_off, void *buf, usize len) {
    if (!dev || !dev->read_fn || !buf) return false;
    if (len == 0) return true;
    u64 sec_sz = (u64)dev->sector_size;
    if (sec_sz != 512ULL && sec_sz != 4096ULL) return false;
    u64 total_bytes = dev->sector_count * sec_sz;
    if (byte_off >= total_bytes || (u64)len > total_bytes - byte_off) return false;

    u8 *dst = (u8 *)buf;
    usize done = 0;
    u8 *scratch = NULL;
    while (done < len) {
        u64 cur = byte_off + (u64)done;
        u64 lba = cur / sec_sz;
        usize off_in_sec = (usize)(cur % sec_sz);
        if (off_in_sec == 0 && (len - done) >= (usize)sec_sz) {
            u32 secs = (u32)((len - done) / sec_sz);
            u32 max_secs = 65536U / (u32)sec_sz;
            if (secs > max_secs) secs = max_secs;
            if (!blk_read_sectors(dev, lba, secs, dst + done)) {
                if (scratch) kfree(scratch);
                return false;
            }
            done += (usize)secs * (usize)sec_sz;
            continue;
        }
        if (!scratch) {
            scratch = (u8 *)kzalloc((usize)sec_sz);
            if (!scratch) return false;
        }
        usize chunk = (usize)sec_sz - off_in_sec;
        if (chunk > len - done) chunk = len - done;

        if (!blk_read_sectors(dev, lba, 1U, scratch)) {
            kfree(scratch);
            return false;
        }
        memcpy(dst + done, scratch + off_in_sec, chunk);
        done += chunk;
    }

    if (scratch) kfree(scratch);
    return true;
}

bool blk_write_sectors(BlkDevice *dev, u64 lba, u32 count, const void *buf) {
    if (!dev || dev->read_only || !dev->write_fn || !buf || count == 0) return false;
    if (lba >= dev->sector_count || (u64)count > dev->sector_count - lba) return false;
    if (!dev->write_fn(dev->ctx, lba, count, buf)) return false;
    __atomic_fetch_add(&dev->writes_ok, 1ULL, __ATOMIC_RELAXED);
    __atomic_fetch_add(&dev->bytes_written, (u64)count * (u64)dev->sector_size, __ATOMIC_RELAXED);
    return true;
}

bool blk_write_bytes(BlkDevice *dev, u64 byte_off, const void *buf, usize len) {
    if (!dev || dev->read_only || !dev->write_fn || !buf) return false;
    if (len == 0) return true;
    u64 sec_sz = (u64)dev->sector_size;
    if (sec_sz != 512ULL && sec_sz != 4096ULL) return false;
    u64 total_bytes = dev->sector_count * sec_sz;
    if (byte_off >= total_bytes || (u64)len > total_bytes - byte_off) return false;

    const u8 *src = (const u8 *)buf;
    usize done = 0;
    u8 *scratch = NULL;
    while (done < len) {
        u64 cur = byte_off + (u64)done;
        u64 lba = cur / sec_sz;
        usize off_in_sec = (usize)(cur % sec_sz);
        if (off_in_sec == 0 && (len - done) >= (usize)sec_sz) {
            u32 secs = (u32)((len - done) / sec_sz);
            u32 max_secs = 65536U / (u32)sec_sz;
            if (secs > max_secs) secs = max_secs;
            if (!blk_write_sectors(dev, lba, secs, src + done)) {
                if (scratch) kfree(scratch);
                return false;
            }
            done += (usize)secs * (usize)sec_sz;
            continue;
        }
        if (!scratch) {
            scratch = (u8 *)kzalloc((usize)sec_sz);
            if (!scratch) return false;
        }
        usize chunk = (usize)sec_sz - off_in_sec;
        if (chunk > len - done) chunk = len - done;

        /* Read-modify-write whenever modifying a partial sector (critical for 4Kn UFS) */
        if (off_in_sec != 0 || chunk < (usize)sec_sz) {
            if (!blk_read_sectors(dev, lba, 1U, scratch)) {
                kfree(scratch);
                return false;
            }
        }
        memcpy(scratch + off_in_sec, src + done, chunk);
        if (!blk_write_sectors(dev, lba, 1U, scratch)) {
            kfree(scratch);
            return false;
        }
        done += chunk;
    }

    if (scratch) kfree(scratch);
    return true;
}

bool blk_flush(BlkDevice *dev) {
    if (!dev) return false;
    if (dev->read_only || !dev->flush_fn) return true;
    return dev->flush_fn(dev->ctx);
}

i32 blk_register_volume_ex(BlkDevice *dev, u32 part_idx, u32 fs_type,
                           u32 part_kind, bool is_esp, bool is_olive_data,
                           bool read_only, u64 start_byte, u64 size_bytes,
                           const char *label, void *fs_ctx) {
    if (!dev) return -1;
    kmutex_lock(&g_vol_lock);
    if (g_vol_count >= OLIVE_BLK_MAX_VOLS) {
        kmutex_unlock(&g_vol_lock);
        return -1;
    }
    MountedVol *v = &g_vols[g_vol_count];
    memset(v, 0, sizeof(*v));
    v->active = true;
    v->in_flight = 0;
    v->vol_id = g_vol_count;
    v->dev_id = dev->dev_id;
    v->part_idx = part_idx;
    v->fs_type = fs_type;
    v->part_kind = part_kind;
    v->is_esp = is_esp;
    v->is_olive_data = is_olive_data;
    v->read_only = read_only || dev->read_only || !dev->write_fn;
    v->start_byte = start_byte;
    v->size_bytes = size_bytes;
    s_copy(v->label, (label && label[0]) ? label : "FAT32", sizeof(v->label));
    v->fs_ctx = fs_ctx;
    u32 vid = v->vol_id;
    bool ro = v->read_only;
    g_vol_count++;
    kmutex_unlock(&g_vol_lock);
    kprintf("[BLK]  Mounted %s FAT32 vol%u \"%s\" on %s p%u (%lu MiB%s)\n",
            ro ? "read-only" : "read-write",
            vid, (label && label[0]) ? label : "FAT32", dev->name, part_idx,
            size_bytes / (1024ULL * 1024ULL),
            is_esp ? ", ESP" : (is_olive_data ? ", Olive" : ""));
    return (i32)vid;
}

i32 blk_register_volume(BlkDevice *dev, u32 part_idx, u32 fs_type,
                        u64 start_byte, u64 size_bytes, const char *label,
                        void *fs_ctx) {
    return blk_register_volume_ex(dev, part_idx, fs_type, OLIVE_PART_FAT32_DATA,
                                  false, false, true, start_byte, size_bytes, label, fs_ctx);
}

static void scan_partitions(BlkDevice *dev) {
    dev->has_gpt = 0;
    dev->has_linux = 0;
    dev->has_esp = 0;
    dev->esp_part_idx = 0;

    OliveDiskLayout *lay = (OliveDiskLayout *)kzalloc(sizeof(OliveDiskLayout));
    u32 mounted = 0;
    if (lay && gpt_read_layout(dev, lay) == OLIVE_OK && lay->has_gpt) {
        dev->has_gpt = 1U;
        dev->has_linux = lay->has_linux;
        dev->has_esp = lay->has_esp;
        dev->esp_part_idx = lay->esp_part_idx;
        u64 lsz = (u64)lay->gpt_lba_size;
        for (u32 i = 0; i < lay->part_count; i++) {
            const OlivePartEntry *pe = &lay->parts[i];
            if (pe->kind != OLIVE_PART_ESP &&
                pe->kind != OLIVE_PART_OLIVE_DATA &&
                pe->kind != OLIVE_PART_FAT32_DATA) {
                continue;
            }
            bool is_esp = (pe->kind == OLIVE_PART_ESP);
            bool is_olive = (pe->kind == OLIVE_PART_OLIVE_DATA);
            /* Only Olive Data and ESP (strictly path-guarded!) mount RW; generic FAT32 stays RO */
            bool force_ro = dev->read_only || !(is_esp || is_olive);
            u64 off = pe->first_lba * lsz;
            u64 sz  = (pe->last_lba - pe->first_lba + 1ULL) * lsz;
            if (fat32_try_mount_ex(dev, pe->part_idx, pe->kind, is_esp, is_olive, force_ro, off, sz)) {
                mounted++;
            }
        }
    }
    if (lay) kfree(lay);

    if (!dev->has_gpt && mounted == 0) {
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
                    if (fat32_try_mount_ex(dev, p + 1U, OLIVE_PART_FAT32_DATA, false, false,
                                           true, (u64)start_lba * 512ULL, (u64)num_secs * 512ULL)) {
                        mounted++;
                    }
                }
            }
            kfree(mbr);
        }
    }
    if (!dev->has_gpt && mounted == 0) {
        (void)fat32_try_mount_ex(dev, 0, OLIVE_PART_FAT32_DATA, false, false, true,
                                 0, dev->sector_count * (u64)dev->sector_size);
    }
}

static BlkDevice *dev_quiesce_begin(u32 dev_id) {
    kmutex_lock(&g_vol_lock);
    if (dev_id >= g_dev_count) {
        kmutex_unlock(&g_vol_lock);
        return NULL;
    }
    BlkDevice *d = &g_devs[dev_id];
    while (d->rescanning) {
        kmutex_unlock(&g_vol_lock);
        if (sched_is_running()) sched_yield();
        else cpu_pause();
        kmutex_lock(&g_vol_lock);
    }
    d->rescanning = true;
    for (;;) {
        bool busy = false;
        for (u32 i = 0; i < g_vol_count; i++) {
            if (g_vols[i].dev_id == dev_id && g_vols[i].in_flight > 0U) {
                busy = true;
                break;
            }
        }
        if (!busy) break;
        kmutex_unlock(&g_vol_lock);
        if (sched_is_running()) sched_yield();
        else cpu_pause();
        kmutex_lock(&g_vol_lock);
    }
    kmutex_unlock(&g_vol_lock);
    return d;
}

static void dev_quiesce_end(BlkDevice *d) {
    kmutex_lock(&g_vol_lock);
    d->rescanning = false;
    kmutex_unlock(&g_vol_lock);
}

static i32 rescan_quiesced(BlkDevice *d, u32 dev_id) {
    /* Caller holds exclusive d->rescanning = true with zero in_flight ops on dev_id */
    void *to_free[OLIVE_BLK_MAX_VOLS];
    bool to_sync[OLIVE_BLK_MAX_VOLS];
    u32 fc = 0;
    kmutex_lock(&g_vol_lock);
    MountedVol kept[OLIVE_BLK_MAX_VOLS];
    u32 kc = 0;
    for (u32 i = 0; i < g_vol_count; i++) {
        if (g_vols[i].dev_id == dev_id) {
            if (g_vols[i].fs_ctx) {
                to_free[fc] = g_vols[i].fs_ctx;
                to_sync[fc] = (!g_vols[i].read_only && g_vols[i].fs_type == OLIVE_FS_FAT32);
                fc++;
            }
            continue;
        }
        kept[kc] = g_vols[i];
        kept[kc].vol_id = kc;
        kc++;
    }
    memset(g_vols, 0, sizeof(g_vols));
    for (u32 i = 0; i < kc; i++) g_vols[i] = kept[i];
    g_vol_count = kc;
    kmutex_unlock(&g_vol_lock);

    for (u32 i = 0; i < fc; i++) {
        if (to_sync[i]) (void)fat32_sync((Fat32Vol *)to_free[i]);
        kfree(to_free[i]);
    }
    scan_partitions(d);

    kmutex_lock(&g_vol_lock);
    i32 vc = (i32)g_vol_count;
    kmutex_unlock(&g_vol_lock);
    return vc;
}

i32 blk_rescan_device(u32 dev_id) {
    BlkDevice *d = dev_quiesce_begin(dev_id);
    if (!d) return OLIVE_ERR_NOTFOUND;
    i32 vc = rescan_quiesced(d, dev_id);
    dev_quiesce_end(d);
    return vc;
}

i32 blk_register_device_rw(u32 type, const char *name, const char *model,
                           u32 sector_size, u64 sector_count,
                           void *ctx, BlkReadFn read_fn,
                           BlkWriteFn write_fn, BlkFlushFn flush_fn,
                           bool read_only) {
    if (g_dev_count >= OLIVE_BLK_MAX_DEVS || !name || !read_fn) return -1;
    if ((sector_size != 512U && sector_size != 4096U) || sector_count == 0) return -1;

    BlkDevice *d = &g_devs[g_dev_count];
    memset(d, 0, sizeof(*d));
    kmutex_init(&d->gpt_lock);
    d->dev_id = g_dev_count;
    d->type = type;
    d->sector_size = sector_size;
    d->read_only = read_only || !write_fn;
    d->sector_count = sector_count;
    s_copy(d->name, name, sizeof(d->name));
    s_copy(d->model, (model && model[0]) ? model : "Block Device", sizeof(d->model));
    d->ctx = ctx;
    d->read_fn = read_fn;
    d->write_fn = write_fn;
    d->flush_fn = flush_fn;
    g_dev_count++;

    u64 mb = (sector_count * (u64)sector_size) / (1024ULL * 1024ULL);
    kprintf("[BLK]  Registered %s (%s, %lu MiB, %uB sectors, %s)\n",
            d->name, d->model, mb, d->sector_size,
            d->read_only ? "read-only" : "read-write");

    scan_partitions(d);
    return (i32)d->dev_id;
}

i32 blk_register_device(u32 type, const char *name, const char *model,
                        u32 sector_size, u64 sector_count,
                        void *ctx, BlkReadFn read_fn) {
    return blk_register_device_rw(type, name, model, sector_size, sector_count,
                                  ctx, read_fn, NULL, NULL, true);
}

void blk_get_info(OliveStorageInfo *out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));
    kmutex_lock(&g_vol_lock);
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
        di->read_only = d->read_only ? 1U : 0U;
        di->sector_count = d->sector_count;
        di->size_mb = (d->sector_count * (u64)d->sector_size) / (1024ULL * 1024ULL);
        di->reads_ok = __atomic_load_n(&d->reads_ok, __ATOMIC_RELAXED);
        di->bytes_read = __atomic_load_n(&d->bytes_read, __ATOMIC_RELAXED);
        di->writes_ok = __atomic_load_n(&d->writes_ok, __ATOMIC_RELAXED);
        di->bytes_written = __atomic_load_n(&d->bytes_written, __ATOMIC_RELAXED);
        di->has_gpt = d->has_gpt;
        di->has_linux = d->has_linux;
        di->has_esp = d->has_esp;
        di->esp_part_idx = d->esp_part_idx;
        s_copy(di->name, d->name, sizeof(di->name));
        s_copy(di->model, d->model, sizeof(di->model));
    }

    for (u32 i = 0; i < g_vol_count; i++) {
        const MountedVol *v = &g_vols[i];
        const BlkDevice *d = &g_devs[v->dev_id];
        const Fat32Vol *fv = (const Fat32Vol *)v->fs_ctx;
        OliveVolInfo *vi = &out->vols[i];
        vi->vol_id = v->vol_id;
        vi->dev_id = v->dev_id;
        vi->part_idx = v->part_idx;
        vi->fs_type = v->fs_type;
        vi->read_only = v->read_only ? 1U : 0U;
        vi->part_kind = v->part_kind;
        vi->is_esp = v->is_esp ? 1U : 0U;
        vi->is_olive_data = v->is_olive_data ? 1U : 0U;
        if (fv) {
            vi->total_clusters = fv->total_clusters;
            vi->free_clusters = fv->free_clusters;
            vi->free_mb = (u32)(((u64)fv->free_clusters * (u64)fv->cluster_bytes) / (1024ULL * 1024ULL));
        }
        vi->start_lba = v->start_byte / (u64)d->sector_size;
        vi->sector_count = v->size_bytes / (u64)d->sector_size;
        vi->size_mb = v->size_bytes / (1024ULL * 1024ULL);
        s_copy(vi->label, v->label, sizeof(vi->label));
        s_copy(vi->dev_name, d->name, sizeof(vi->dev_name));
    }
    kmutex_unlock(&g_vol_lock);
}

i64 blk_disk_layout(u32 dev_id, OliveDiskLayout *out) {
    if (dev_id >= g_dev_count || !out) return OLIVE_ERR_INVAL;
    i64 rc = gpt_read_layout(&g_devs[dev_id], out);
    if (rc != OLIVE_OK) return rc;
    kmutex_lock(&g_vol_lock);
    for (u32 p = 0; p < out->part_count; p++) {
        for (u32 v = 0; v < g_vol_count; v++) {
            if (g_vols[v].dev_id == dev_id && g_vols[v].part_idx == out->parts[p].part_idx) {
                out->parts[p].mounted_vol = v;
                break;
            }
        }
    }
    kmutex_unlock(&g_vol_lock);
    return OLIVE_OK;
}

/* ==================== Hard Kernel ESP Write Path Guard ==================== */
static bool normalize_esp_path(const char *in, char out[128]) {
    if (!in || !in[0]) return false;
    usize op = 0;
    out[op++] = '/';
    const char *p = in;
    while (*p == '/' || *p == '\\') p++;
    while (*p) {
        char comp[64];
        usize cp = 0;
        while (*p && *p != '/' && *p != '\\') {
            if (cp + 1 >= sizeof(comp)) return false;
            comp[cp++] = *p++;
        }
        comp[cp] = 0;
        while (*p == '/' || *p == '\\') p++;
        if (cp == 0 || (comp[0] == '.' && comp[1] == 0)) continue;
        if (comp[0] == '.' && comp[1] == '.' && comp[2] == 0) return false;
        if (op > 1) {
            if (op + 1 >= 128) return false;
            out[op++] = '/';
        }
        for (usize i = 0; i < cp; i++) {
            if (op + 1 >= 128) return false;
            out[op++] = comp[i];
        }
    }
    out[op] = 0;
    return true;
}

static bool blk_esp_path_allowed(const MountedVol *v, const char *raw_path, bool is_mkdir) {
    if (!v->is_esp) return true;
    char norm[128];
    if (!normalize_esp_path(raw_path, norm)) return false;

    if (eq_ci(norm, "/EFI/OLIVE") || starts_ci(norm, "/EFI/OLIVE/")) return true;
    if (eq_ci(norm, "/loader/entries/olive-os.conf")) return true;
    if (is_mkdir && (eq_ci(norm, "/EFI") || eq_ci(norm, "/EFI/BOOT") ||
                     eq_ci(norm, "/loader") || eq_ci(norm, "/loader/entries"))) {
        return true;
    }
    if (eq_ci(norm, "/EFI/BOOT/BOOTX64.EFI") && !is_mkdir) {
        Fat32Vol *fv = (Fat32Vol *)v->fs_ctx;
        OliveDirEntry st;
        if (fat32_stat(fv, "/EFI/BOOT/BOOTX64.EFI", &st) != OLIVE_OK) {
            return true; /* Does not exist yet -> safe to install */
        }
        if (st.is_dir || st.size == 0) return false;
        return fat32_file_is_olive_bootx64(fv, "/EFI/BOOT/BOOTX64.EFI");
    }
    return false;
}

static i64 vol_acquire(u32 vol_id, bool need_write, MountedVol *snap, Fat32Vol **fv_out) {
    for (;;) {
        kmutex_lock(&g_vol_lock);
        if (vol_id >= g_vol_count) {
            kmutex_unlock(&g_vol_lock);
            return OLIVE_ERR_INVAL;
        }
        MountedVol *v = &g_vols[vol_id];
        if (!v->active || v->fs_type != OLIVE_FS_FAT32 || !v->fs_ctx) {
            kmutex_unlock(&g_vol_lock);
            return OLIVE_ERR_NOTFOUND;
        }
        if (g_devs[v->dev_id].rescanning) {
            kmutex_unlock(&g_vol_lock);
            Thread *cur = sched_current();
            if (cur && (cur->kill_pending || (cur->proc && cur->proc->killed))) {
                return OLIVE_ERR_CLOSED;
            }
            if (sched_is_running()) sched_yield();
            else cpu_pause();
            continue;
        }
        if (need_write && v->read_only) {
            kmutex_unlock(&g_vol_lock);
            return OLIVE_ERR_ACCESS;
        }
        v->in_flight++;
        if (snap) *snap = *v;
        if (fv_out) *fv_out = (Fat32Vol *)v->fs_ctx;
        kmutex_unlock(&g_vol_lock);
        return OLIVE_OK;
    }
}

static void vol_release(Fat32Vol *fv) {
    if (!fv) return;
    kmutex_lock(&g_vol_lock);
    for (u32 i = 0; i < g_vol_count; i++) {
        if (g_vols[i].fs_ctx == fv) {
            if (g_vols[i].in_flight > 0U) g_vols[i].in_flight--;
            break;
        }
    }
    kmutex_unlock(&g_vol_lock);
}

/* ==================== Filesystem & Partition Dispatch ==================== */

i64 blk_list_dir(u32 vol_id, const char *path, OliveDirEntry *out, u32 max_entries) {
    if (!out || max_entries == 0) return OLIVE_ERR_INVAL;
    Fat32Vol *fv = NULL;
    i64 rc = vol_acquire(vol_id, false, NULL, &fv);
    if (rc != OLIVE_OK) return rc;
    i64 res = fat32_list_dir(fv, (path && path[0]) ? path : "/", out, max_entries);
    vol_release(fv);
    return res;
}

i64 blk_stat_path(u32 vol_id, const char *path, OliveDirEntry *out) {
    if (!path || !out) return OLIVE_ERR_INVAL;
    Fat32Vol *fv = NULL;
    i64 rc = vol_acquire(vol_id, false, NULL, &fv);
    if (rc != OLIVE_OK) return rc;
    i64 res = fat32_stat(fv, path, out);
    vol_release(fv);
    return res;
}

i64 blk_read_file(u32 vol_id, const char *path, u32 offset, u8 *out, u32 max_len) {
    if (!path || !out || max_len == 0) return OLIVE_ERR_INVAL;
    Fat32Vol *fv = NULL;
    i64 rc = vol_acquire(vol_id, false, NULL, &fv);
    if (rc != OLIVE_OK) return rc;
    i64 res = fat32_read_file(fv, path, offset, out, max_len);
    vol_release(fv);
    return res;
}

i64 blk_write_file(u32 vol_id, const char *path, u32 offset, const u8 *data, u32 len, u32 flags) {
    if (!path) return OLIVE_ERR_INVAL;
    MountedVol snap;
    Fat32Vol *fv = NULL;
    i64 rc = vol_acquire(vol_id, true, &snap, &fv);
    if (rc != OLIVE_OK) return rc;
    i64 res = blk_esp_path_allowed(&snap, path, false)
                  ? fat32_write_file(fv, path, offset, data, len, flags)
                  : OLIVE_ERR_ACCESS;
    vol_release(fv);
    return res;
}

i64 blk_mkdir(u32 vol_id, const char *path) {
    if (!path) return OLIVE_ERR_INVAL;
    MountedVol snap;
    Fat32Vol *fv = NULL;
    i64 rc = vol_acquire(vol_id, true, &snap, &fv);
    if (rc != OLIVE_OK) return rc;
    i64 res = blk_esp_path_allowed(&snap, path, true)
                  ? fat32_mkdir(fv, path)
                  : OLIVE_ERR_ACCESS;
    vol_release(fv);
    return res;
}

i64 blk_unlink(u32 vol_id, const char *path) {
    if (!path) return OLIVE_ERR_INVAL;
    MountedVol snap;
    Fat32Vol *fv = NULL;
    i64 rc = vol_acquire(vol_id, true, &snap, &fv);
    if (rc != OLIVE_OK) return rc;
    i64 res = blk_esp_path_allowed(&snap, path, false)
                  ? fat32_unlink(fv, path)
                  : OLIVE_ERR_ACCESS;
    vol_release(fv);
    return res;
}

i64 blk_rename(u32 vol_id, const char *old_path, const char *new_path) {
    if (!old_path || !new_path) return OLIVE_ERR_INVAL;
    MountedVol snap;
    Fat32Vol *fv = NULL;
    i64 rc = vol_acquire(vol_id, true, &snap, &fv);
    if (rc != OLIVE_OK) return rc;
    i64 res = (blk_esp_path_allowed(&snap, old_path, false) &&
               blk_esp_path_allowed(&snap, new_path, false))
                  ? fat32_rename(fv, old_path, new_path)
                  : OLIVE_ERR_ACCESS;
    vol_release(fv);
    return res;
}

i64 blk_sync(u32 vol_id, u32 dev_id) {
    if (vol_id == 0xFFFFFFFFU) {
        i64 last_rc = OLIVE_OK;
        for (u32 i = 0; i < OLIVE_BLK_MAX_VOLS; i++) {
            MountedVol snap;
            Fat32Vol *fv = NULL;
            if (vol_acquire(i, false, &snap, &fv) != OLIVE_OK) continue;
            if (snap.read_only || (dev_id < OLIVE_BLK_MAX_DEVS && snap.dev_id != dev_id)) {
                vol_release(fv);
                continue;
            }
            i64 rc = fat32_sync(fv);
            if (rc != OLIVE_OK) {
                kprintf("[BLK]  sync vol%u (dev%u) FAIL rc=%ld\n", i, snap.dev_id, rc);
                last_rc = rc;
            }
            vol_release(fv);
        }
        if (dev_id < g_dev_count) {
            if (!g_devs[dev_id].read_only && !blk_flush(&g_devs[dev_id])) {
                kprintf("[BLK]  flush dev%u (%s) FAIL\n", dev_id, g_devs[dev_id].name);
                last_rc = OLIVE_ERR_FAULT;
            }
        } else {
            for (u32 d = 0; d < g_dev_count; d++) {
                if (g_devs[d].read_only) continue;
                if (!blk_flush(&g_devs[d])) {
                    kprintf("[BLK]  flush dev%u (%s) FAIL\n", d, g_devs[d].name);
                    last_rc = OLIVE_ERR_FAULT;
                }
            }
        }
        return last_rc;
    }
    Fat32Vol *fv = NULL;
    i64 rc = vol_acquire(vol_id, false, NULL, &fv);
    if (rc != OLIVE_OK) return rc;
    i64 res = fat32_sync(fv);
    if (res != OLIVE_OK) {
        kprintf("[BLK]  sync vol%u FAIL rc=%ld\n", vol_id, res);
    }
    vol_release(fv);
    return res;
}

static bool blk_sync_arrays(MountedVol *vols, u32 vol_cnt, BlkDevice *devs, u32 dev_cnt,
                            const char *reason, bool use_locks) {
    u32 vols_synced = 0;
    u32 vols_dirty = 0;
    u32 vol_fails = 0;
    u32 devs_flushed = 0;
    u32 dev_fails = 0;
    const char *why = reason ? reason : "poweroff";

    /* Phase 1: flush every active writable filesystem volume */
    for (u32 i = 0; i < vol_cnt; i++) {
        MountedVol snap;
        Fat32Vol *fv = NULL;
        if (use_locks) {
            if (vol_acquire(i, false, &snap, &fv) != OLIVE_OK) continue;
        } else {
            if (!vols[i].active || vols[i].fs_type != OLIVE_FS_FAT32 || !vols[i].fs_ctx) continue;
            snap = vols[i];
            fv = (Fat32Vol *)vols[i].fs_ctx;
        }
        if (snap.read_only) {
            if (use_locks) vol_release(fv);
            continue;
        }
        bool was_dirty = (fv->vol_dirty || fv->fat_cache_dirty);
        i64 rc = fat32_sync(fv);
        if (rc != OLIVE_OK) {
            vol_fails++;
            kprintf("[PWR] ERROR: failed to flush writable volume vol%u \"%s\" on %s (rc=%ld)\n",
                    snap.vol_id, snap.label,
                    (snap.dev_id < dev_cnt) ? devs[snap.dev_id].name : "?", rc);
        } else {
            vols_synced++;
            if (was_dirty) vols_dirty++;
        }
        if (use_locks) vol_release(fv);
    }

    /* Phase 2: flush every writable block device cache */
    for (u32 d = 0; d < dev_cnt; d++) {
        if (devs[d].read_only) continue;
        if (!blk_flush(&devs[d])) {
            dev_fails++;
            kprintf("[PWR] ERROR: failed to flush drive cache on dev%u (%s)\n",
                    d, devs[d].name);
        } else {
            devs_flushed++;
        }
    }

    if (vol_fails > 0 || dev_fails > 0) {
        kprintf("[PWR] WARNING: storage flush before %s incomplete (%u volume failure(s), %u drive cache failure(s))\n",
                why, vol_fails, dev_fails);
        return false;
    }
    kprintf("[PWR] Flushed %u writable volume(s) (%u dirty) and %u drive cache(s) before %s\n",
            vols_synced, vols_dirty, devs_flushed, why);
    return true;
}

bool blk_sync_all_for_shutdown(const char *reason) {
    return blk_sync_arrays(g_vols, g_vol_count, g_devs, g_dev_count, reason, true);
}

i64 blk_part_create(const OlivePartCreateReq *req) {
    if (!req) return OLIVE_ERR_INVAL;
    BlkDevice *d = dev_quiesce_begin(req->dev_id);
    if (!d) return OLIVE_ERR_INVAL;
    i64 rc = gpt_create_partition(d, req);
    if (rc > 0) (void)rescan_quiesced(d, req->dev_id);
    dev_quiesce_end(d);
    return rc;
}

i64 blk_part_delete(u32 dev_id, u32 part_idx) {
    BlkDevice *d = dev_quiesce_begin(dev_id);
    if (!d) return OLIVE_ERR_INVAL;
    i64 rc = gpt_delete_partition(d, part_idx);
    if (rc == OLIVE_OK) (void)rescan_quiesced(d, dev_id);
    dev_quiesce_end(d);
    return rc;
}

i64 blk_part_format(const OlivePartFormatReq *req) {
    if (!req) return OLIVE_ERR_INVAL;
    BlkDevice *d = dev_quiesce_begin(req->dev_id);
    if (!d) return OLIVE_ERR_INVAL;
    i64 rc = gpt_format_partition(d, req);
    if (rc == OLIVE_OK) (void)rescan_quiesced(d, req->dev_id);
    dev_quiesce_end(d);
    return rc;
}

i64 blk_init_blank_gpt(const OliveInitGptReq *req) {
    if (!req) return OLIVE_ERR_INVAL;
    BlkDevice *d = dev_quiesce_begin(req->dev_id);
    if (!d) return OLIVE_ERR_INVAL;
    i64 rc = gpt_init_blank_disk(d, req);
    if (rc == OLIVE_OK) (void)rescan_quiesced(d, req->dev_id);
    dev_quiesce_end(d);
    return rc;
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
    kmutex_lock(&g_vol_lock);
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
        p = b_str(buf, p, max_len, "\n");
    }
    if (g_dev_count == 0) {
        p = b_str(buf, p, max_len, "  No block storage devices registered\n");
    } else {
        p = b_str(buf, p, max_len, "  Disks:\n");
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
            p = b_str(buf, p, max_len, d->read_only ? "RO  " : "RW  ");
            p = b_str(buf, p, max_len, d->model);
            if (d->has_linux) p = b_str(buf, p, max_len, " [Linux Protected]");
            p = b_str(buf, p, max_len, "\n");
        }
    }
    if (g_vol_count > 0) {
        p = b_str(buf, p, max_len, "  Volumes (FAT32):\n");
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
            p = b_str(buf, p, max_len, " MiB, ");
            p = b_str(buf, p, max_len, v->read_only ? "RO" : (v->is_esp ? "ESP-GUARD" : "RW"));
            p = b_str(buf, p, max_len, ")\n");
        }
    }
    kmutex_unlock(&g_vol_lock);
    buf[p] = 0;
    return (u32)p;
}

typedef struct {
    u8 *data;
    u32 sec_sz;
    u32 sec_cnt;
    bool fail_write;
    bool fail_flush;
    u32 flush_calls;
} MemBlkCtx;

static inline void st_wr16(u8 *p, u16 v) {
    p[0] = (u8)(v & 0xFFU);
    p[1] = (u8)((v >> 8) & 0xFFU);
}

static inline void st_wr32(u8 *p, u32 v) {
    p[0] = (u8)(v & 0xFFU);
    p[1] = (u8)((v >> 8) & 0xFFU);
    p[2] = (u8)((v >> 16) & 0xFFU);
    p[3] = (u8)((v >> 24) & 0xFFU);
}

static bool mem_blk_read(void *ctx, u64 lba, u32 count, void *buf) {
    MemBlkCtx *m = (MemBlkCtx *)ctx;
    if (lba + count > m->sec_cnt) return false;
    memcpy(buf, m->data + lba * m->sec_sz, (usize)count * m->sec_sz);
    return true;
}

static bool mem_blk_write(void *ctx, u64 lba, u32 count, const void *buf) {
    MemBlkCtx *m = (MemBlkCtx *)ctx;
    if (m->fail_write) return false;
    if (lba + count > m->sec_cnt) return false;
    memcpy(m->data + lba * m->sec_sz, buf, (usize)count * m->sec_sz);
    return true;
}

static bool mem_blk_flush(void *ctx) {
    MemBlkCtx *m = (MemBlkCtx *)ctx;
    m->flush_calls++;
    return !m->fail_flush;
}

static bool blk_shutdown_flush_selftest(void) {
    const u32 img_sz = 128U * 512U;
    u8 *img = (u8 *)kzalloc(img_sz);
    if (!img) return false;

    /* Minimal 64 KiB FAT32 with FSInfo at sector 1 so fat32_sync writes FSInfo */
    st_wr16(img + 11, 512);
    img[13] = 1;
    st_wr16(img + 14, 2);
    img[16] = 1;
    st_wr16(img + 17, 0);
    st_wr32(img + 32, 128);
    st_wr32(img + 36, 2);
    st_wr32(img + 44, 2);
    st_wr16(img + 48, 1);
    memcpy(img + 71, "SYNCTEST   ", 11);
    st_wr16(img + 510, 0xAA55);

    u8 *fsi = img + 512;
    st_wr32(fsi + 0, 0x41615252U);
    st_wr32(fsi + 484, 0x61417272U);
    st_wr32(fsi + 488, 0xFFFFFFFFU);
    st_wr32(fsi + 492, 0xFFFFFFFFU);
    st_wr32(fsi + 508, 0xAA550000U);

    u8 *fat = img + 2U * 512U;
    st_wr32(fat + 0 * 4, 0x0FFFFFF8U);
    st_wr32(fat + 1 * 4, 0x0FFFFFFFU);
    st_wr32(fat + 2 * 4, 0x0FFFFFFFU);

    MemBlkCtx mc = { img, 512, 128, false, false, 0 };
    BlkDevice dev;
    memset(&dev, 0, sizeof(dev));
    dev.dev_id = 0;
    dev.sector_size = 512;
    dev.sector_count = 128;
    dev.read_only = false;
    s_copy(dev.name, "mock0", sizeof(dev.name));
    dev.ctx = &mc;
    dev.read_fn = mem_blk_read;
    dev.write_fn = mem_blk_write;
    dev.flush_fn = mem_blk_flush;

    Fat32Vol *vol = (Fat32Vol *)kzalloc(sizeof(Fat32Vol));
    bool ok = false;
    if (!vol || !fat32_mount_ctx(&dev, 0, img_sz, vol)) goto out;

    MountedVol mvol;
    memset(&mvol, 0, sizeof(mvol));
    mvol.active = true;
    mvol.vol_id = 0;
    mvol.dev_id = 0;
    mvol.fs_type = OLIVE_FS_FAT32;
    mvol.read_only = false;
    s_copy(mvol.label, "SYNCTEST", sizeof(mvol.label));
    mvol.fs_ctx = vol;

    static const u8 payload[] = "FLUSH_TEST";
    u32 payload_len = (u32)(sizeof(payload) - 1U);
    if (fat32_write_file(vol, "/TEST.TXT", 0, payload, payload_len,
                         OLIVE_WRITE_CREATE | OLIVE_WRITE_TRUNC) != (i64)payload_len) goto out;
    if (!vol->vol_dirty) goto out;

    /* 1. Drive flush failure -> blk_sync_arrays returns false, vol stays dirty */
    mc.fail_flush = true;
    if (blk_sync_arrays(&mvol, 1, &dev, 1, "selftest", false)) goto out;
    if (!vol->vol_dirty) goto out;

    /* 2. FSInfo write failure -> fat32_sync returns FAULT, vol stays dirty */
    mc.fail_flush = false;
    mc.fail_write = true;
    if (fat32_sync(vol) != OLIVE_ERR_FAULT) goto out;
    if (!vol->vol_dirty) goto out;

    /* 3. Healthy flush -> blk_sync_arrays returns true, clears dirty, flushes device */
    mc.fail_write = false;
    mc.flush_calls = 0;
    if (!blk_sync_arrays(&mvol, 1, &dev, 1, "selftest", false)) goto out;
    if (vol->vol_dirty || mc.flush_calls == 0) goto out;

    ok = true;
out:
    if (vol) kfree(vol);
    kfree(img);
    return ok;
}

bool blk_selftest(void) {
    u8 *mem = (u8 *)kzalloc(8192);
    if (!mem) return false;
    for (u32 i = 0; i < 8192; i++) mem[i] = (u8)(i * 13U + 7U);

    MemBlkCtx m512 = { mem, 512, 16, false, false, 0 };
    BlkDevice d512;
    memset(&d512, 0, sizeof(d512));
    d512.sector_size = 512; d512.sector_count = 16; d512.read_only = false;
    d512.ctx = &m512; d512.read_fn = mem_blk_read; d512.write_fn = mem_blk_write;

    MemBlkCtx m4096 = { mem, 4096, 2, false, false, 0 };
    BlkDevice d4096;
    memset(&d4096, 0, sizeof(d4096));
    d4096.sector_size = 4096; d4096.sector_count = 2; d4096.read_only = false;
    d4096.ctx = &m4096; d4096.read_fn = mem_blk_read; d4096.write_fn = mem_blk_write;

    u8 out[300];
    bool ok = blk_read_bytes(&d512, 500, out, sizeof(out)) &&
              memcmp(out, mem + 500, sizeof(out)) == 0 &&
              blk_read_bytes(&d4096, 4000, out, sizeof(out)) &&
              memcmp(out, mem + 4000, sizeof(out)) == 0;

    /* Verify partial-sector read-modify-write across 4096B boundary */
    u8 patch[64];
    for (u32 i = 0; i < sizeof(patch); i++) patch[i] = (u8)(0xA0U + i);
    u8 before_byte = mem[4060];
    ok = ok && blk_write_bytes(&d4096, 4064, patch, sizeof(patch)) &&
         mem[4060] == before_byte &&
         memcmp(mem + 4064, patch, sizeof(patch)) == 0;

    kfree(mem);
    if (!ok) { kprintf("[TEST] blk_read/write_bytes FAIL\n"); return false; }

    if (!fat32_selftest()) { kprintf("[TEST] fat32_selftest FAIL\n"); return false; }
    if (!blk_shutdown_flush_selftest()) { kprintf("[TEST] blk_shutdown_flush_selftest FAIL\n"); return false; }
    if (!gpt_selftest()) { kprintf("[TEST] gpt_selftest FAIL\n"); return false; }
    if (!ufs_selftest()) { kprintf("[TEST] ufs_selftest FAIL\n"); return false; }
    return true;
}
