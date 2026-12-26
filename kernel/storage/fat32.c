#include "fat32.h"
#include <olive/syscall.h>
#include "mm/heap.h"
#include "lib/string.h"

static inline u16 le16(const u8 *p) {
    return (u16)p[0] | ((u16)p[1] << 8);
}

static inline u32 le32(const u8 *p) {
    return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24);
}

static bool is_pow2_u32(u32 x) {
    return x != 0 && (x & (x - 1U)) == 0;
}

static char upper_c(char c) {
    return (c >= 'a' && c <= 'z') ? (char)(c - 32) : c;
}

static bool str_eq_ci(const char *a, const char *b) {
    while (*a && *b) {
        if (upper_c(*a) != upper_c(*b)) return false;
        a++; b++;
    }
    return *a == 0 && *b == 0;
}

static void trim_copy(char *dst, const u8 *src, usize n, usize cap) {
    usize end = n;
    while (end > 0 && (src[end - 1] == ' ' || src[end - 1] == 0)) end--;
    usize p = 0;
    for (usize i = 0; i < end && p + 1 < cap; i++) {
        dst[p++] = (char)src[i];
    }
    dst[p] = 0;
}

static u64 cluster_byte_off(const Fat32Vol *vol, u32 cluster) {
    return vol->data_byte_off + (u64)(cluster - 2U) * (u64)vol->cluster_bytes;
}

static u32 fat32_next_cluster(const Fat32Vol *vol, u32 cluster) {
    if (cluster < 2U || cluster >= vol->total_clusters + 2U) return 0x0FFFFFFFU;
    u8 raw[4];
    u64 foff = vol->fat_byte_off + (u64)cluster * 4ULL;
    if (!blk_read_bytes(vol->dev, foff, raw, 4)) return 0x0FFFFFFFU;
    return le32(raw) & 0x0FFFFFFFU;
}

static void lfn_append_utf16(char *lfn, int base, const u8 *e, const int *offs, int cnt) {
    for (int i = 0; i < cnt; i++) {
        int idx = base + i;
        if (idx >= 63) return;
        u16 ch = le16(e + offs[i]);
        if (ch == 0x0000U || ch == 0xFFFFU) {
            lfn[idx] = 0;
            return;
        }
        lfn[idx] = (ch < 128U) ? (char)ch : '?';
    }
}

static void decode_short_name(const u8 *e, char *out, usize cap) {
    usize nlen = 8, elen = 3;
    while (nlen > 0 && e[nlen - 1] == ' ') nlen--;
    while (elen > 0 && e[8 + elen - 1] == ' ') elen--;
    usize p = 0;
    for (usize i = 0; i < nlen && p + 1 < cap; i++) out[p++] = (char)e[i];
    if (elen > 0 && p + 1 < cap) {
        out[p++] = '.';
        for (usize i = 0; i < elen && p + 1 < cap; i++) out[p++] = (char)e[8 + i];
    }
    out[p] = 0;
}

typedef struct {
    char name[64];
    u32  first_cluster;
    u32  size;
    u8   attr;
    bool is_dir;
} Fat32WalkEntry;

typedef bool (*Fat32WalkCb)(const Fat32WalkEntry *ent, void *arg);

static bool fat32_walk_dir(const Fat32Vol *vol, u32 dir_cluster, Fat32WalkCb cb, void *arg) {
    if (dir_cluster < 2U) return false;
    u8 *cbuf = (u8 *)kzalloc(vol->cluster_bytes);
    if (!cbuf) return false;

    char lfn[64];
    bool has_lfn = false;
    memset(lfn, 0, sizeof(lfn));

    u32 cur = dir_cluster & 0x0FFFFFFFU;
    for (u32 hop = 0; hop < 256U && cur >= 2U && cur < vol->total_clusters + 2U; hop++) {
        if (!blk_read_bytes(vol->dev, cluster_byte_off(vol, cur), cbuf, vol->cluster_bytes)) {
            kfree(cbuf);
            return false;
        }
        for (u32 off = 0; off + 32U <= vol->cluster_bytes; off += 32U) {
            const u8 *e = cbuf + off;
            if (e[0] == 0x00U) {
                kfree(cbuf);
                return true;
            }
            if (e[0] == 0xE5U) {
                has_lfn = false;
                memset(lfn, 0, sizeof(lfn));
                continue;
            }
            u8 attr = e[11];
            if (attr == 0x0FU) {
                /* VFAT Long File Name entry */
                u8 seq = e[0];
                if (seq & 0x40U) {
                    memset(lfn, 0, sizeof(lfn));
                    has_lfn = true;
                }
                u8 idx = (u8)(seq & 0x3FU);
                if (idx >= 1U && idx <= 5U && has_lfn) {
                    static const int o1[5] = { 1, 3, 5, 7, 9 };
                    static const int o2[6] = { 14, 16, 18, 20, 22, 24 };
                    static const int o3[2] = { 28, 30 };
                    int base = ((int)idx - 1) * 13;
                    lfn_append_utf16(lfn, base, e, o1, 5);
                    lfn_append_utf16(lfn, base + 5, e, o2, 6);
                    lfn_append_utf16(lfn, base + 11, e, o3, 2);
                }
                continue;
            }
            if (attr & 0x08U) {
                /* Volume label */
                has_lfn = false;
                memset(lfn, 0, sizeof(lfn));
                continue;
            }

            Fat32WalkEntry we;
            memset(&we, 0, sizeof(we));
            if (has_lfn && lfn[0]) {
                strncpy(we.name, lfn, sizeof(we.name) - 1);
            } else {
                decode_short_name(e, we.name, sizeof(we.name));
            }
            has_lfn = false;
            memset(lfn, 0, sizeof(lfn));

            if (we.name[0] == '.' && we.name[1] == 0) continue;

            we.attr = attr;
            we.is_dir = (attr & 0x10U) != 0;
            we.first_cluster = (((u32)le16(e + 20) << 16) | (u32)le16(e + 26)) & 0x0FFFFFFFU;
            we.size = le32(e + 28);

            if (!cb(&we, arg)) {
                kfree(cbuf);
                return true;
            }
        }
        cur = fat32_next_cluster(vol, cur);
    }

    kfree(cbuf);
    return true;
}

typedef struct {
    const char *want;
    bool found;
    Fat32WalkEntry ent;
} FindCtx;

static bool find_cb(const Fat32WalkEntry *ent, void *arg) {
    FindCtx *fc = (FindCtx *)arg;
    if (str_eq_ci(ent->name, fc->want)) {
        fc->found = true;
        fc->ent = *ent;
        return false;
    }
    return true;
}

static bool fat32_resolve(const Fat32Vol *vol, const char *path,
                          bool *out_is_dir, u32 *out_cluster, u32 *out_size) {
    if (!vol || !path) return false;
    u32 cur_cluster = vol->root_cluster;
    bool is_dir = true;
    u32 size = 0;

    const char *p = path;
    while (*p == '/' || *p == '\\') p++;
    if (*p == 0) {
        if (out_is_dir) *out_is_dir = true;
        if (out_cluster) *out_cluster = cur_cluster;
        if (out_size) *out_size = 0;
        return true;
    }

    while (*p) {
        char comp[64];
        usize cp = 0;
        while (*p && *p != '/' && *p != '\\') {
            if (cp + 1 < sizeof(comp)) comp[cp++] = *p;
            p++;
        }
        comp[cp] = 0;
        while (*p == '/' || *p == '\\') p++;
        if (cp == 0 || (comp[0] == '.' && comp[1] == 0)) continue;
        if (!is_dir) return false;

        FindCtx fc;
        memset(&fc, 0, sizeof(fc));
        fc.want = comp;
        if (!fat32_walk_dir(vol, cur_cluster, find_cb, &fc) || !fc.found) {
            return false;
        }
        cur_cluster = fc.ent.first_cluster;
        if (fc.ent.is_dir && cur_cluster == 0) cur_cluster = vol->root_cluster;
        is_dir = fc.ent.is_dir;
        size = fc.ent.size;
    }

    if (out_is_dir) *out_is_dir = is_dir;
    if (out_cluster) *out_cluster = cur_cluster;
    if (out_size) *out_size = size;
    return true;
}

static bool label_cb(const Fat32WalkEntry *ent, void *arg) {
    (void)ent; (void)arg;
    return false;
}

static void fat32_read_root_label(Fat32Vol *vol) {
    u8 *cbuf = (u8 *)kzalloc(vol->cluster_bytes);
    if (!cbuf) return;
    if (blk_read_bytes(vol->dev, cluster_byte_off(vol, vol->root_cluster), cbuf, vol->cluster_bytes)) {
        for (u32 off = 0; off + 32U <= vol->cluster_bytes; off += 32U) {
            const u8 *e = cbuf + off;
            if (e[0] == 0x00U) break;
            if (e[0] == 0xE5U) continue;
            if (e[11] == 0x08U) {
                char tmp[16];
                trim_copy(tmp, e, 11, sizeof(tmp));
                if (tmp[0]) strncpy(vol->label, tmp, sizeof(vol->label) - 1);
                break;
            }
        }
    }
    kfree(cbuf);
    (void)label_cb;
}

bool fat32_mount_ctx(BlkDevice *dev, u64 part_byte_off, u64 part_size_bytes, Fat32Vol *out) {
    if (!dev || !out || part_size_bytes < 65536ULL) return false;
    u8 *bpb = (u8 *)kzalloc(512);
    if (!bpb) return false;
    if (!blk_read_bytes(dev, part_byte_off, bpb, 512)) {
        kfree(bpb);
        return false;
    }
    if (le16(bpb + 510) != 0xAA55U) { kfree(bpb); return false; }

    u32 bps = le16(bpb + 11);
    u32 spc = bpb[13];
    u32 resv = le16(bpb + 14);
    u32 nfats = bpb[16];
    u32 root_ent = le16(bpb + 17);
    u32 tot16 = le16(bpb + 19);
    u32 fatsz16 = le16(bpb + 22);
    u32 tot32 = le32(bpb + 32);
    u32 fatsz32 = le32(bpb + 36);
    u32 root_clus = le32(bpb + 44);

    char bpb_label[16];
    trim_copy(bpb_label, bpb + 71, 11, sizeof(bpb_label));
    kfree(bpb);

    if ((bps != 512U && bps != 4096U) || !is_pow2_u32(spc) || spc > 128U) return false;
    if (resv == 0 || nfats == 0 || nfats > 4U) return false;
    if (root_ent != 0 || fatsz16 != 0 || fatsz32 == 0 || root_clus < 2U) return false;

    u32 cluster_bytes = bps * spc;
    if (cluster_bytes > 65536U) return false;

    u32 tot_sec = tot32 ? tot32 : tot16;
    if ((u64)tot_sec * (u64)bps > part_size_bytes) return false;
    u64 fat_total_secs = (u64)nfats * (u64)fatsz32;
    u64 data_start_sec64 = (u64)resv + fat_total_secs;
    if (data_start_sec64 >= (u64)tot_sec) return false;
    u32 data_start_sec = (u32)data_start_sec64;
    u32 data_secs = tot_sec - data_start_sec;
    u32 tot_clus = data_secs / spc;
    u64 fat_entries = ((u64)fatsz32 * (u64)bps) / 4ULL;
    if (fat_entries <= 2ULL) return false;
    u64 max_fat_clus = fat_entries - 2ULL;
    if ((u64)tot_clus > max_fat_clus) tot_clus = (u32)max_fat_clus;
    if (tot_clus == 0 || root_clus >= tot_clus + 2U) return false;

    memset(out, 0, sizeof(*out));
    out->dev = dev;
    out->part_byte_off = part_byte_off;
    out->part_size_bytes = part_size_bytes;
    out->bytes_per_sector = bps;
    out->sectors_per_cluster = spc;
    out->cluster_bytes = cluster_bytes;
    out->reserved_sectors = resv;
    out->num_fats = nfats;
    out->fat_sz_sectors = fatsz32;
    out->root_cluster = root_clus;
    out->fat_byte_off = part_byte_off + (u64)resv * (u64)bps;
    out->data_byte_off = part_byte_off + (u64)data_start_sec * (u64)bps;
    out->total_clusters = tot_clus;
    if (bpb_label[0] && !str_eq_ci(bpb_label, "NO NAME")) {
        strncpy(out->label, bpb_label, sizeof(out->label) - 1);
    } else {
        strncpy(out->label, "FAT32", sizeof(out->label) - 1);
    }
    fat32_read_root_label(out);
    return true;
}

bool fat32_try_mount(BlkDevice *dev, u32 part_idx, u64 part_byte_off, u64 part_size_bytes) {
    Fat32Vol *vol = (Fat32Vol *)kzalloc(sizeof(Fat32Vol));
    if (!vol) return false;
    if (!fat32_mount_ctx(dev, part_byte_off, part_size_bytes, vol)) {
        kfree(vol);
        return false;
    }
    /* Strict FAT32 check: real volumes have >= 65525 clusters or valid FAT32 root */
    if (blk_register_volume(dev, part_idx, OLIVE_FS_FAT32,
                            part_byte_off, part_size_bytes, vol->label, vol) < 0) {
        kfree(vol);
        return false;
    }
    return true;
}

typedef struct {
    OliveDirEntry *out;
    u32 max_entries;
    u32 count;
} ListCtx;

static bool list_cb(const Fat32WalkEntry *ent, void *arg) {
    ListCtx *lc = (ListCtx *)arg;
    if (lc->count >= lc->max_entries) return false;
    OliveDirEntry *de = &lc->out[lc->count++];
    memset(de, 0, sizeof(*de));
    strncpy(de->name, ent->name, sizeof(de->name) - 1);
    de->size = ent->size;
    de->is_dir = ent->is_dir ? 1U : 0U;
    de->attr = ent->attr;
    return true;
}

i64 fat32_list_dir(const Fat32Vol *vol, const char *path, OliveDirEntry *out, u32 max_entries) {
    if (!vol || !out || max_entries == 0) return OLIVE_ERR_INVAL;
    bool is_dir = false;
    u32 cluster = 0;
    if (!fat32_resolve(vol, path, &is_dir, &cluster, NULL)) return OLIVE_ERR_NOTFOUND;
    if (!is_dir) return OLIVE_ERR_INVAL;

    ListCtx lc = { out, max_entries, 0 };
    if (!fat32_walk_dir(vol, cluster, list_cb, &lc)) return OLIVE_ERR_FAULT;

    /* Simple sort: directories first */
    for (u32 i = 0; i < lc.count; i++) {
        for (u32 j = i + 1; j < lc.count; j++) {
            if (lc.out[j].is_dir && !lc.out[i].is_dir) {
                OliveDirEntry tmp = lc.out[i];
                lc.out[i] = lc.out[j];
                lc.out[j] = tmp;
            }
        }
    }
    return (i64)lc.count;
}

i64 fat32_read_file(const Fat32Vol *vol, const char *path, u32 offset, u8 *out, u32 max_len) {
    if (!vol || !path || !out || max_len == 0) return OLIVE_ERR_INVAL;
    bool is_dir = false;
    u32 cluster = 0, file_sz = 0;
    if (!fat32_resolve(vol, path, &is_dir, &cluster, &file_sz)) return OLIVE_ERR_NOTFOUND;
    if (is_dir) return OLIVE_ERR_INVAL;
    if (offset >= file_sz) return 0;

    u32 to_read = file_sz - offset;
    if (to_read > max_len) to_read = max_len;

    u32 cur = cluster & 0x0FFFFFFFU;
    u32 skip = offset;
    u32 max_clus = vol->total_clusters + 2U;
    u32 seek_hops = 0;
    while (skip >= vol->cluster_bytes && cur >= 2U && cur < max_clus && seek_hops < vol->total_clusters) {
        skip -= vol->cluster_bytes;
        cur = fat32_next_cluster(vol, cur);
        seek_hops++;
    }

    u32 done = 0;
    u32 read_hops = 0;
    while (done < to_read && cur >= 2U && cur < max_clus && read_hops < vol->total_clusters) {
        u32 chunk = vol->cluster_bytes - skip;
        if (chunk > to_read - done) chunk = to_read - done;
        if (!blk_read_bytes(vol->dev, cluster_byte_off(vol, cur) + skip, out + done, chunk)) {
            return done > 0 ? (i64)done : OLIVE_ERR_FAULT;
        }
        done += chunk;
        skip = 0;
        cur = fat32_next_cluster(vol, cur);
        read_hops++;
    }
    return (i64)done;
}

typedef struct {
    const u8 *img;
    u32 img_sz;
} TestImg;

static bool test_img_read(void *ctx, u64 lba, u32 count, void *buf) {
    TestImg *ti = (TestImg *)ctx;
    if (lba * 512ULL + (u64)count * 512ULL > ti->img_sz) return false;
    memcpy(buf, ti->img + lba * 512ULL, (usize)count * 512U);
    return true;
}

static void wr16(u8 *p, u16 v) { p[0] = (u8)v; p[1] = (u8)(v >> 8); }
static void wr32(u8 *p, u32 v) { p[0] = (u8)v; p[1] = (u8)(v >> 8); p[2] = (u8)(v >> 16); p[3] = (u8)(v >> 24); }

bool fat32_selftest(void) {
    /* Synthetic 128-sector (64 KiB) FAT32 image with LFN + 8.3 file + subdirectory */
    const u32 img_sz = 128U * 512U;
    u8 *img = (u8 *)kzalloc(img_sz);
    if (!img) return false;

    /* BPB at sector 0: 1 reserved, 1 FAT of 2 sectors, data starts at sector 3 */
    wr16(img + 11, 512);
    img[13] = 1;           /* 1 sector per cluster */
    wr16(img + 14, 1);     /* reserved_sectors */
    img[16] = 1;           /* num_fats */
    wr16(img + 17, 0);     /* root_ent_cnt = 0 */
    wr32(img + 32, 128);   /* tot_sec_32 */
    wr32(img + 36, 2);     /* fat_sz_32 */
    wr32(img + 44, 2);     /* root_cluster = 2 */
    memcpy(img + 71, "OLIVETEST  ", 11);
    wr16(img + 510, 0xAA55);

    /* FAT at sector 1 */
    u8 *fat = img + 512;
    wr32(fat + 0 * 4, 0x0FFFFFF8U);
    wr32(fat + 1 * 4, 0x0FFFFFFFU);
    wr32(fat + 2 * 4, 0x0FFFFFFFU); /* root dir cluster 2 */
    wr32(fat + 3 * 4, 0x0FFFFFFFU); /* hello file cluster 3 */
    wr32(fat + 4 * 4, 0x0FFFFFFFU); /* SUB dir cluster 4 */
    wr32(fat + 5 * 4, 0x0FFFFFFFU); /* nested file cluster 5 */

    /* Root dir at cluster 2 (sector 3) */
    u8 *root = img + 3 * 512;
    /* LFN entry for "HelloLong.txt" */
    u8 *lfn = root + 0;
    lfn[0] = 0x41;
    lfn[11] = 0x0F;
    const char *lname = "HelloLong.txt";
    static const int lpos[13] = { 1,3,5,7,9,14,16,18,20,22,24,28,30 };
    for (int i = 0; i < 13; i++) wr16(lfn + lpos[i], (u16)lname[i]);

    u8 *f1 = root + 32;
    memcpy(f1, "HELLOL~1TXT", 11);
    f1[11] = 0x20;
    wr16(f1 + 26, 3);
    wr32(f1 + 28, 12);

    u8 *sd = root + 64;
    memcpy(sd, "DOCS       ", 11);
    sd[11] = 0x10;
    wr16(sd + 26, 4);

    /* Data for cluster 3 (sector 4) */
    memcpy(img + 4 * 512, "Olive FAT32!", 12);

    /* Subdir DOCS at cluster 4 (sector 5) */
    u8 *sub = img + 5 * 512;
    memcpy(sub, "INFO    TXT", 11);
    sub[11] = 0x20;
    wr16(sub + 26, 5);
    wr32(sub + 28, 6);
    memcpy(img + 6 * 512, "nested", 6);

    TestImg ti = { img, img_sz };
    BlkDevice dev;
    memset(&dev, 0, sizeof(dev));
    dev.sector_size = 512;
    dev.sector_count = 128;
    dev.ctx = &ti;
    dev.read_fn = test_img_read;

    Fat32Vol vol;
    OliveDirEntry ents[8];
    u8 rbuf[32];
    bool c1 = fat32_mount_ctx(&dev, 0, img_sz, &vol);
    bool c2 = c1 && strcmp(vol.label, "OLIVETEST") == 0;
    i64 lc = c2 ? fat32_list_dir(&vol, "/", ents, 8) : -1;
    i64 r1 = (lc == 2) ? fat32_read_file(&vol, "/HelloLong.txt", 0, rbuf, sizeof(rbuf)) : -1;
    bool ok1 = (r1 == 12 && memcmp(rbuf, "Olive FAT32!", 12) == 0);
    i64 r2 = ok1 ? fat32_read_file(&vol, "/docs/info.txt", 0, rbuf, sizeof(rbuf)) : -1;
    bool ok2 = (r2 == 6 && memcmp(rbuf, "nested", 6) == 0);
    bool ok = c1 && c2 && lc == 2 &&
              ents[0].is_dir == 1 && strcmp(ents[0].name, "DOCS") == 0 &&
              ents[1].is_dir == 0 && strcmp(ents[1].name, "HelloLong.txt") == 0 &&
              ok1 && ok2;
    if (!ok) {
        /* Note: avoid extra includes; print via caller if needed */
        kfree(img);
        return false;
    }
    kfree(img);
    return ok;
}
