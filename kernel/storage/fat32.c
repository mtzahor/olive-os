#include "fat32.h"
#include <olive/syscall.h>
#include "mm/heap.h"
#include "time/timer.h"
#include "lib/string.h"

static inline u16 le16(const u8 *p) {
    return (u16)p[0] | ((u16)p[1] << 8);
}

static inline u32 le32(const u8 *p) {
    return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24);
}

static inline void wr16(u8 *p, u16 v) {
    p[0] = (u8)v;
    p[1] = (u8)(v >> 8);
}

static inline void wr32(u8 *p, u32 v) {
    p[0] = (u8)v;
    p[1] = (u8)(v >> 8);
    p[2] = (u8)(v >> 16);
    p[3] = (u8)(v >> 24);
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

static bool fat32_fat_flush(Fat32Vol *vol) {
    if (!vol || !vol->fat_cache_valid || !vol->fat_cache_dirty) return true;
    if (vol->read_only) { vol->fat_cache_dirty = false; return false; }
    u32 fat_stride = vol->fat_sz_sectors * vol->bytes_per_sector;
    u32 blk_off = vol->fat_cache_sec * FAT32_CACHE_BYTES;
    if (blk_off >= fat_stride) { vol->fat_cache_dirty = false; return false; }
    u32 chunk = fat_stride - blk_off;
    if (chunk > FAT32_CACHE_BYTES) chunk = FAT32_CACHE_BYTES;
    for (u32 f = 0; f < vol->num_fats; f++) {
        u64 off = vol->fat_byte_off + (u64)f * (u64)fat_stride + (u64)blk_off;
        if (!blk_write_bytes(vol->dev, off, vol->fat_cache, chunk)) return false;
    }
    vol->fat_cache_dirty = false;
    return true;
}

static bool fat32_fat_load(Fat32Vol *vol, u32 sec_idx) {
    if (!vol) return false;
    if (vol->fat_cache_valid && vol->fat_cache_sec == sec_idx) return true;
    u32 fat_stride = vol->fat_sz_sectors * vol->bytes_per_sector;
    u32 blk_off = sec_idx * FAT32_CACHE_BYTES;
    if (blk_off >= fat_stride) return false;
    if (!fat32_fat_flush(vol)) return false;
    u32 chunk = fat_stride - blk_off;
    if (chunk > FAT32_CACHE_BYTES) chunk = FAT32_CACHE_BYTES;
    if (chunk < FAT32_CACHE_BYTES) memset(vol->fat_cache + chunk, 0, FAT32_CACHE_BYTES - chunk);
    if (!blk_read_bytes(vol->dev, vol->fat_byte_off + (u64)blk_off, vol->fat_cache, chunk)) {
        vol->fat_cache_valid = false;
        return false;
    }
    vol->fat_cache_sec = sec_idx;
    vol->fat_cache_valid = true;
    vol->fat_cache_dirty = false;
    return true;
}

static void fat32_wr_cursor_reset(Fat32Vol *vol) {
    vol->last_wr_ent_clus = 0;
    vol->last_wr_ent_off = 0;
    vol->last_wr_cidx = 0;
    vol->last_wr_clus = 0;
    vol->last_rd_first_clus = 0;
    vol->last_rd_cidx = 0;
    vol->last_rd_clus = 0;
}

static u32 fat32_next_cluster(const Fat32Vol *vol, u32 cluster) {
    if (cluster < 2U || cluster >= vol->total_clusters + 2U) return 0x0FFFFFFFU;
    u32 byte_in_fat = cluster * 4U;
    u32 sec_idx = byte_in_fat / FAT32_CACHE_BYTES;
    if (vol->fat_cache_valid && vol->fat_cache_sec == sec_idx) {
        return le32(vol->fat_cache + (byte_in_fat % FAT32_CACHE_BYTES)) & 0x0FFFFFFFU;
    }
    u8 raw[4];
    u64 foff = vol->fat_byte_off + (u64)byte_in_fat;
    if (!blk_read_bytes(vol->dev, foff, raw, 4)) return 0x0FFFFFFFU;
    return le32(raw) & 0x0FFFFFFFU;
}

static u32 fat32_next_cluster_cached(Fat32Vol *vol, u32 cluster) {
    if (cluster < 2U || cluster >= vol->total_clusters + 2U) return 0x0FFFFFFFU;
    u32 byte_in_fat = cluster * 4U;
    u32 sec_idx = byte_in_fat / FAT32_CACHE_BYTES;
    if (!fat32_fat_load(vol, sec_idx)) return 0x0FFFFFFFU;
    return le32(vol->fat_cache + (byte_in_fat % FAT32_CACHE_BYTES)) & 0x0FFFFFFFU;
}

static bool fat32_set_entry(Fat32Vol *vol, u32 cluster, u32 value) {
    if (!vol || vol->read_only || cluster < 2U || cluster >= vol->total_clusters + 2U) return false;
    u32 byte_in_fat = cluster * 4U;
    u32 sec_idx = byte_in_fat / FAT32_CACHE_BYTES;
    u32 in_sec = byte_in_fat % FAT32_CACHE_BYTES;
    if (!fat32_fat_load(vol, sec_idx)) return false;
    u32 old = le32(vol->fat_cache + in_sec);
    u32 next = (old & 0xF0000000U) | (value & 0x0FFFFFFFU);
    if (next == old) return true;
    wr32(vol->fat_cache + in_sec, next);
    vol->fat_cache_dirty = true;
    return true;
}

static bool zero_cluster_data(Fat32Vol *vol, u32 cluster) {
    u64 base = cluster_byte_off(vol, cluster);
    u8 *zbig = (u8 *)kzalloc(vol->cluster_bytes);
    if (zbig) {
        bool ok = blk_write_bytes(vol->dev, base, zbig, vol->cluster_bytes);
        kfree(zbig);
        return ok;
    }
    u8 zbuf[512];
    memset(zbuf, 0, sizeof(zbuf));
    for (u32 off = 0; off < vol->cluster_bytes; off += sizeof(zbuf)) {
        u32 chunk = vol->cluster_bytes - off;
        if (chunk > sizeof(zbuf)) chunk = sizeof(zbuf);
        if (!blk_write_bytes(vol->dev, base + off, zbuf, chunk)) return false;
    }
    return true;
}

static u32 fat32_alloc_cluster(Fat32Vol *vol, bool zero_it) {
    if (!vol || vol->read_only) return 0;
    u32 start = vol->next_free_cluster;
    u32 max_c = vol->total_clusters + 2U;
    if (start < 2U || start >= max_c) start = 2U;
    const u32 ents_per_blk = FAT32_CACHE_BYTES / 4U;

    for (int pass = 0; pass < 2; pass++) {
        u32 from = (pass == 0) ? start : 2U;
        u32 to   = (pass == 0) ? max_c : start;
        u32 c = from;
        while (c < to) {
            u32 sec_idx = (c * 4U) / FAT32_CACHE_BYTES;
            if (!fat32_fat_load(vol, sec_idx)) return 0;
            u32 base_c = sec_idx * ents_per_blk;
            u32 end_c = base_c + ents_per_blk;
            if (end_c > to) end_c = to;
            for (u32 cur = c; cur < end_c; cur++) {
                u32 in_sec = (cur - base_c) * 4U;
                u32 val = le32(vol->fat_cache + in_sec) & 0x0FFFFFFFU;
                if (val == 0) {
                    u32 old = le32(vol->fat_cache + in_sec);
                    wr32(vol->fat_cache + in_sec, (old & 0xF0000000U) | 0x0FFFFFFFU);
                    vol->fat_cache_dirty = true;
                    if (zero_it && !zero_cluster_data(vol, cur)) {
                        (void)fat32_set_entry(vol, cur, 0);
                        return 0;
                    }
                    if (vol->free_clusters > 0) vol->free_clusters--;
                    vol->next_free_cluster = (cur + 1U < max_c) ? (cur + 1U) : 2U;
                    return cur;
                }
            }
            c = end_c;
        }
    }
    return 0;
}

static void fat32_free_chain(Fat32Vol *vol, u32 first_cluster) {
    if (!vol || vol->read_only || first_cluster < 2U) return;
    u32 max_c = vol->total_clusters + 2U;
    u32 cur = first_cluster & 0x0FFFFFFFU;
    for (u32 hop = 0; hop < vol->total_clusters && cur >= 2U && cur < max_c; hop++) {
        u32 nxt = fat32_next_cluster_cached(vol, cur);
        if (nxt == 0U) break;
        if (fat32_set_entry(vol, cur, 0)) {
            if (vol->free_clusters < vol->total_clusters) vol->free_clusters++;
            if (cur < vol->next_free_cluster || vol->next_free_cluster < 2U) {
                vol->next_free_cluster = cur;
            }
        }
        if (nxt >= 0x0FFFFFF8U || nxt < 2U) break;
        cur = nxt;
    }
}

static bool fat32_flush_fsinfo(Fat32Vol *vol) {
    if (!vol || vol->read_only) return false;
    if (vol->fsinfo_sector == 0 || vol->fsinfo_sector >= vol->reserved_sectors) return true;
    u8 fsi[512];
    memset(fsi, 0, sizeof(fsi));
    wr32(fsi + 0, 0x41615252U);
    wr32(fsi + 484, 0x61417272U);
    wr32(fsi + 488, vol->free_clusters);
    u32 nf_out = (vol->free_clusters == 0U) ? 0xFFFFFFFFU : vol->next_free_cluster;
    wr32(fsi + 492, nf_out);
    wr32(fsi + 508, 0xAA550000U);
    bool ok = true;
    u64 off = vol->part_byte_off + (u64)vol->fsinfo_sector * (u64)vol->bytes_per_sector;
    if (!blk_write_bytes(vol->dev, off, fsi, 512)) {
        ok = false;
    }
    if (vol->bk_boot_sec > 0U && (u32)vol->bk_boot_sec + 1U < vol->reserved_sectors) {
        u64 boff = vol->part_byte_off + (u64)(vol->bk_boot_sec + 1U) * (u64)vol->bytes_per_sector;
        if (!blk_write_bytes(vol->dev, boff, fsi, 512)) {
            ok = false;
        }
    }
    return ok;
}

static bool fat32_zero_file_range(Fat32Vol *vol, u32 first_clus, u32 from_off, u32 to_off) {
    if (from_off >= to_off || first_clus < 2U) return true;
    u32 max_c = vol->total_clusters + 2U;
    u32 cidx = 0;
    u32 cur = first_clus & 0x0FFFFFFFU;
    u32 start_cidx = from_off / vol->cluster_bytes;
    u32 in_off = from_off % vol->cluster_bytes;
    while (cidx < start_cidx && cur >= 2U && cur < max_c) {
        u32 nxt = fat32_next_cluster_cached(vol, cur);
        if (nxt >= 0x0FFFFFF8U || nxt < 2U) return true;
        cur = nxt;
        cidx++;
    }
    u8 zbuf[512];
    memset(zbuf, 0, sizeof(zbuf));
    u32 pos = from_off;
    while (pos < to_off && cur >= 2U && cur < max_c) {
        u32 clus_rem = vol->cluster_bytes - in_off;
        u32 total_rem = to_off - pos;
        u32 cbytes = (clus_rem < total_rem) ? clus_rem : total_rem;
        u64 base = cluster_byte_off(vol, cur) + (u64)in_off;
        u32 off = 0;
        while (off < cbytes) {
            u32 chunk = cbytes - off;
            if (chunk > sizeof(zbuf)) chunk = sizeof(zbuf);
            if (!blk_write_bytes(vol->dev, base + off, zbuf, chunk)) return false;
            off += chunk;
        }
        pos += cbytes;
        in_off = 0;
        if (pos < to_off) {
            u32 nxt = fat32_next_cluster_cached(vol, cur);
            if (nxt >= 0x0FFFFFF8U || nxt < 2U) break;
            cur = nxt;
        }
    }
    return true;
}

static void encode_fat_datetime(u16 *out_date, u16 *out_time) {
    OliveTimeInfo ti;
    timer_get_time_info(&ti);
    if (!ti.wall_valid || ti.unix_sec < 315532800ULL) {
        /* 2026-01-01 00:00:00 fallback when wall clock unavailable */
        if (out_date) *out_date = (u16)(((2026U - 1980U) << 9) | (1U << 5) | 1U);
        if (out_time) *out_time = 0;
        return;
    }
    OliveDateTime dt;
    olive_unix_to_datetime(ti.unix_sec, &ti, &dt);
    u32 year = (dt.year < 1980) ? 1980U : ((dt.year > 2107) ? 2107U : (u32)dt.year);
    u32 month = (u32)dt.month;
    u32 day = (u32)dt.day;
    u32 hour = (u32)dt.hour;
    u32 min = (u32)dt.minute;
    u32 s2 = (u32)(dt.second / 2U);
    if (out_date) *out_date = (u16)(((year - 1980U) << 9) | (month << 5) | day);
    if (out_time) *out_time = (u16)((hour << 11) | (min << 5) | s2);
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
    /* Location metadata for mutators */
    u32  entry_cluster;
    u32  entry_off;
    u32  lfn_count;
} Fat32WalkEntry;

typedef bool (*Fat32WalkCb)(const Fat32WalkEntry *ent, void *arg);

static u8 lfn_checksum(const u8 short11[11]);

static bool fat32_walk_dir(const Fat32Vol *vol, u32 dir_cluster, Fat32WalkCb cb, void *arg) {
    if (dir_cluster < 2U) return false;
    u8 *cbuf = (u8 *)kzalloc(vol->cluster_bytes);
    if (!cbuf) return false;

    char lfn[64];
    bool has_lfn = false;
    u8 lfn_csum = 0;
    u8 lfn_expect_seq = 0;
    u32 lfn_run = 0;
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
                lfn_csum = 0;
                lfn_expect_seq = 0;
                lfn_run = 0;
                memset(lfn, 0, sizeof(lfn));
                continue;
            }
            u8 attr = e[11];
            if (attr == 0x0FU) {
                u8 seq = e[0];
                u8 idx = (u8)(seq & 0x3FU);
                if (seq & 0x40U) {
                    memset(lfn, 0, sizeof(lfn));
                    if (idx >= 1U && idx <= 20U) {
                        has_lfn = true;
                        lfn_csum = e[13];
                        lfn_expect_seq = (u8)(idx - 1U);
                        lfn_run = 0;
                    } else {
                        has_lfn = false;
                        lfn_csum = 0;
                        lfn_expect_seq = 0;
                        lfn_run = 0;
                    }
                } else if (!has_lfn || idx == 0U || idx != lfn_expect_seq || e[13] != lfn_csum) {
                    has_lfn = false;
                    lfn_csum = 0;
                    lfn_expect_seq = 0;
                    lfn_run = 0;
                    continue;
                } else {
                    lfn_expect_seq = (u8)(idx - 1U);
                }
                if (has_lfn) {
                    lfn_run++;
                    if (idx >= 1U && idx <= 5U) {
                        static const int o1[5] = { 1, 3, 5, 7, 9 };
                        static const int o2[6] = { 14, 16, 18, 20, 22, 24 };
                        static const int o3[2] = { 28, 30 };
                        int base = ((int)idx - 1) * 13;
                        lfn_append_utf16(lfn, base, e, o1, 5);
                        lfn_append_utf16(lfn, base + 5, e, o2, 6);
                        lfn_append_utf16(lfn, base + 11, e, o3, 2);
                    }
                }
                continue;
            }
            if (attr & 0x08U) {
                has_lfn = false;
                lfn_csum = 0;
                lfn_expect_seq = 0;
                lfn_run = 0;
                memset(lfn, 0, sizeof(lfn));
                continue;
            }

            Fat32WalkEntry we;
            memset(&we, 0, sizeof(we));
            bool lfn_ok = has_lfn && lfn_expect_seq == 0U && lfn_csum == lfn_checksum(e);
            if (lfn_ok && lfn[0]) {
                strncpy(we.name, lfn, sizeof(we.name) - 1);
                we.lfn_count = lfn_run;
            } else {
                decode_short_name(e, we.name, sizeof(we.name));
                we.lfn_count = lfn_ok ? lfn_run : 0U;
            }
            has_lfn = false;
            lfn_csum = 0;
            lfn_expect_seq = 0;
            lfn_run = 0;
            memset(lfn, 0, sizeof(lfn));

            if (we.name[0] == '.' && we.name[1] == 0) continue;

            we.attr = attr;
            we.is_dir = (attr & 0x10U) != 0;
            we.first_cluster = (((u32)le16(e + 20) << 16) | (u32)le16(e + 26)) & 0x0FFFFFFFU;
            we.size = le32(e + 28);
            we.entry_cluster = cur;
            we.entry_off = off;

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

static bool fat32_resolve_ex(const Fat32Vol *vol, const char *path,
                             bool *out_is_dir, u32 *out_cluster, u32 *out_size,
                             Fat32WalkEntry *out_ent) {
    if (!vol || !path) return false;
    u32 cur_cluster = vol->root_cluster;
    bool is_dir = true;
    u32 size = 0;
    Fat32WalkEntry last;
    memset(&last, 0, sizeof(last));

    const char *p = path;
    while (*p == '/' || *p == '\\') p++;
    if (*p == 0) {
        if (out_is_dir) *out_is_dir = true;
        if (out_cluster) *out_cluster = cur_cluster;
        if (out_size) *out_size = 0;
        if (out_ent) *out_ent = last;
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
        last = fc.ent;
        cur_cluster = fc.ent.first_cluster;
        if (fc.ent.is_dir && cur_cluster == 0) cur_cluster = vol->root_cluster;
        is_dir = fc.ent.is_dir;
        size = fc.ent.size;
    }

    if (out_is_dir) *out_is_dir = is_dir;
    if (out_cluster) *out_cluster = cur_cluster;
    if (out_size) *out_size = size;
    if (out_ent) *out_ent = last;
    return true;
}

static bool fat32_resolve(const Fat32Vol *vol, const char *path,
                          bool *out_is_dir, u32 *out_cluster, u32 *out_size) {
    return fat32_resolve_ex(vol, path, out_is_dir, out_cluster, out_size, NULL);
}

static bool split_parent_base(const char *path, char parent[128], char base[64]) {
    if (!path || !path[0]) return false;
    usize len = strlen(path);
    while (len > 1 && (path[len - 1] == '/' || path[len - 1] == '\\')) len--;
    if (len == 0 || (len == 1 && (path[0] == '/' || path[0] == '\\'))) return false;

    usize slash = len;
    while (slash > 0 && path[slash - 1] != '/' && path[slash - 1] != '\\') slash--;
    usize blen = len - slash;
    if (blen == 0 || blen >= 63) return false;
    if (blen == 1 && path[slash] == '.') return false;
    if (blen == 2 && path[slash] == '.' && path[slash + 1] == '.') return false;

    memcpy(base, path + slash, blen);
    base[blen] = 0;

    if (slash <= 1) {
        parent[0] = '/';
        parent[1] = 0;
    } else {
        usize plen = slash - 1;
        if (plen >= 127) return false;
        memcpy(parent, path, plen);
        parent[plen] = 0;
    }
    return true;
}

static bool is_valid_short_char(char c) {
    if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) return true;
    const char *ok = "$%'-_@~`!(){}^#&";
    for (int i = 0; ok[i]; i++) if (ok[i] == c) return true;
    return false;
}

static bool try_exact_short_name(const char *name, u8 out11[11]) {
    memset(out11, ' ', 11);
    const char *dot = NULL;
    for (const char *p = name; *p; p++) {
        if (*p == '.') {
            if (dot) return false;
            dot = p;
        } else if (!is_valid_short_char(*p) || (*p >= 'a' && *p <= 'z')) {
            return false;
        }
    }
    usize stem_len = dot ? (usize)(dot - name) : strlen(name);
    usize ext_len  = dot ? strlen(dot + 1) : 0;
    if (stem_len == 0 || stem_len > 8 || ext_len > 3) return false;
    for (usize i = 0; i < stem_len; i++) out11[i] = (u8)name[i];
    for (usize i = 0; i < ext_len; i++)  out11[8 + i] = (u8)dot[1 + i];
    return true;
}

static u8 lfn_checksum(const u8 short11[11]) {
    u8 sum = 0;
    for (int i = 0; i < 11; i++) {
        sum = (u8)(((sum & 1U) ? 0x80U : 0U) + (sum >> 1) + short11[i]);
    }
    return sum;
}

typedef struct {
    u8 target[11];
    bool exists;
} ShortExistsCtx;

static bool short_exists_cb(const Fat32WalkEntry *ent, void *arg) {
    (void)ent; (void)arg;
    return true;
}

static bool dir_has_short_name(const Fat32Vol *vol, u32 dir_cluster, const u8 short11[11]) {
    u8 *cbuf = (u8 *)kzalloc(vol->cluster_bytes);
    if (!cbuf) return false;
    u32 cur = dir_cluster & 0x0FFFFFFFU;
    for (u32 hop = 0; hop < 256U && cur >= 2U && cur < vol->total_clusters + 2U; hop++) {
        if (!blk_read_bytes(vol->dev, cluster_byte_off(vol, cur), cbuf, vol->cluster_bytes)) break;
        for (u32 off = 0; off + 32U <= vol->cluster_bytes; off += 32U) {
            const u8 *e = cbuf + off;
            if (e[0] == 0x00U) { kfree(cbuf); return false; }
            if (e[0] == 0xE5U || e[11] == 0x0FU || (e[11] & 0x08U)) continue;
            if (memcmp(e, short11, 11) == 0) { kfree(cbuf); return true; }
        }
        cur = fat32_next_cluster(vol, cur);
    }
    kfree(cbuf);
    (void)short_exists_cb;
    return false;
}

static bool generate_short_alias(const Fat32Vol *vol, u32 dir_cluster, const char *name, u8 out11[11]) {
    memset(out11, ' ', 11);
    const char *dot = NULL;
    for (const char *p = name; *p; p++) if (*p == '.') dot = p;
    usize stem_len = dot ? (usize)(dot - name) : strlen(name);
    usize ext_len  = dot ? strlen(dot + 1) : 0;

    char clean_stem[9];
    usize sp = 0;
    for (usize i = 0; i < stem_len && sp < 8; i++) {
        char c = upper_c(name[i]);
        if (is_valid_short_char(c)) clean_stem[sp++] = c;
    }
    if (sp == 0) { clean_stem[0] = 'F'; clean_stem[1] = 'I'; clean_stem[2] = 'L'; clean_stem[3] = 'E'; sp = 4; }
    clean_stem[sp] = 0;

    char clean_ext[4];
    usize ep = 0;
    if (dot) {
        for (usize i = 0; i < ext_len && ep < 3; i++) {
            char c = upper_c(dot[1 + i]);
            if (is_valid_short_char(c)) clean_ext[ep++] = c;
        }
    }
    clean_ext[ep] = 0;

    for (u32 n = 1; n <= 999; n++) {
        memset(out11, ' ', 11);
        char num[8];
        usize np = 0;
        u32 v = n;
        char rev[8]; int rn = 0;
        while (v > 0 && rn < 6) { rev[rn++] = (char)('0' + (v % 10)); v /= 10; }
        num[np++] = '~';
        while (rn > 0) num[np++] = rev[--rn];
        usize copy_stem = (sp + np > 8) ? (8 - np) : sp;
        for (usize i = 0; i < copy_stem; i++) out11[i] = (u8)clean_stem[i];
        for (usize i = 0; i < np; i++) out11[copy_stem + i] = (u8)num[i];
        for (usize i = 0; i < ep; i++) out11[8 + i] = (u8)clean_ext[i];
        if (!dir_has_short_name(vol, dir_cluster, out11)) return true;
    }
    return false;
}

static void fill_lfn_entry(u8 ent[32], u8 seq, u8 cksum, const char *name, usize nlen, int start_idx) {
    memset(ent, 0xFF, 32);
    ent[0] = seq;
    ent[11] = 0x0F;
    ent[12] = 0;
    ent[13] = cksum;
    ent[26] = 0;
    ent[27] = 0;
    static const int offs[13] = { 1,3,5,7,9,14,16,18,20,22,24,28,30 };
    for (int i = 0; i < 13; i++) {
        usize idx = (usize)(start_idx + i);
        if (idx < nlen) {
            wr16(ent + offs[i], (u16)(u8)name[idx]);
        } else if (idx == nlen) {
            wr16(ent + offs[i], 0x0000U);
            break;
        }
    }
}

/* Allocate `need` contiguous 32-byte slots inside dir_cluster (growing dir chain if full). */
static bool fat32_insert_dir_entries(Fat32Vol *vol, u32 dir_cluster,
                                     const u8 *entries, u32 need,
                                     u32 *out_short_cluster, u32 *out_short_off) {
    u8 *cbuf = (u8 *)kzalloc(vol->cluster_bytes);
    if (!cbuf) return false;
    u32 max_c = vol->total_clusters + 2U;
    u32 per_clus = vol->cluster_bytes / 32U;

    u32 cur = dir_cluster & 0x0FFFFFFFU;
    u32 prev = cur;
    bool at_eoc = false;
    for (u32 hop = 0; hop < 256U && cur >= 2U && cur < max_c; hop++) {
        if (!blk_read_bytes(vol->dev, cluster_byte_off(vol, cur), cbuf, vol->cluster_bytes)) {
            kfree(cbuf);
            return false;
        }
        u32 run = 0;
        u32 run_start = 0;
        for (u32 idx = 0; idx < per_clus; idx++) {
            u8 first = cbuf[idx * 32U];
            if (first == 0x00U || first == 0xE5U) {
                if (run == 0) run_start = idx;
                run++;
                if (run == need) {
                    for (u32 j = 0; j < run_start; j++) {
                        if (cbuf[j * 32U] == 0x00U) cbuf[j * 32U] = 0xE5U;
                    }
                    memcpy(cbuf + run_start * 32U, entries, need * 32U);
                    bool ok = blk_write_bytes(vol->dev, cluster_byte_off(vol, cur),
                                              cbuf, vol->cluster_bytes);
                    kfree(cbuf);
                    if (ok && out_short_cluster) *out_short_cluster = cur;
                    if (ok && out_short_off) *out_short_off = (run_start + need - 1U) * 32U;
                    return ok;
                }
            } else {
                run = 0;
            }
        }
        prev = cur;
        u32 nxt = fat32_next_cluster(vol, cur);
        if (nxt >= 0x0FFFFFF8U) {
            at_eoc = true;
            break;
        }
        if (nxt < 2U || nxt >= max_c) {
            at_eoc = false;
            break;
        }
        bool patched = false;
        for (u32 j = 0; j < per_clus; j++) {
            if (cbuf[j * 32U] == 0x00U) {
                cbuf[j * 32U] = 0xE5U;
                patched = true;
            }
        }
        if (patched && !blk_write_bytes(vol->dev, cluster_byte_off(vol, cur),
                                        cbuf, vol->cluster_bytes)) {
            kfree(cbuf);
            return false;
        }
        cur = nxt;
    }

    if (!at_eoc) {
        kfree(cbuf);
        return false;
    }
    /* Directory full — allocate and link a new zeroed cluster */
    if (need > per_clus) {
        kfree(cbuf);
        return false;
    }
    u32 new_c = fat32_alloc_cluster(vol, true);
    if (new_c == 0) {
        (void)fat32_fat_flush(vol);
        (void)fat32_flush_fsinfo(vol);
        kfree(cbuf);
        return false;
    }
    bool patched_prev = false;
    for (u32 j = 0; j < per_clus; j++) {
        if (cbuf[j * 32U] == 0x00U) {
            cbuf[j * 32U] = 0xE5U;
            patched_prev = true;
        }
    }
    if (patched_prev && !blk_write_bytes(vol->dev, cluster_byte_off(vol, prev),
                                         cbuf, vol->cluster_bytes)) {
        fat32_free_chain(vol, new_c);
        (void)fat32_fat_flush(vol);
        (void)fat32_flush_fsinfo(vol);
        kfree(cbuf);
        return false;
    }
    memset(cbuf, 0, vol->cluster_bytes);
    memcpy(cbuf, entries, need * 32U);
    if (!blk_write_bytes(vol->dev, cluster_byte_off(vol, new_c), cbuf, vol->cluster_bytes)) {
        fat32_free_chain(vol, new_c);
        (void)fat32_fat_flush(vol);
        (void)fat32_flush_fsinfo(vol);
        kfree(cbuf);
        return false;
    }
    kfree(cbuf);
    if (!fat32_set_entry(vol, prev, new_c)) {
        fat32_free_chain(vol, new_c);
        (void)fat32_fat_flush(vol);
        (void)fat32_flush_fsinfo(vol);
        return false;
    }
    if (!fat32_fat_flush(vol)) {
        (void)fat32_set_entry(vol, prev, 0x0FFFFFFFU);
        fat32_free_chain(vol, new_c);
        return false;
    }
    if (out_short_cluster) *out_short_cluster = new_c;
    if (out_short_off) *out_short_off = (need - 1U) * 32U;
    return true;
}

static bool fat32_create_entry(Fat32Vol *vol, u32 dir_cluster, const char *name,
                               u8 attr, u32 first_cluster, u32 file_size,
                               Fat32WalkEntry *out_ent) {
    usize nlen = strlen(name);
    if (nlen == 0 || nlen >= 63) return false;

    u8 short11[11];
    bool need_lfn = !try_exact_short_name(name, short11);
    if (need_lfn && !generate_short_alias(vol, dir_cluster, name, short11)) return false;

    u32 lfn_cnt = need_lfn ? (u32)((nlen + 12) / 13) : 0U;
    u32 total_ents = lfn_cnt + 1U;
    u8 buf[6 * 32];
    memset(buf, 0, sizeof(buf));
    if (total_ents > 6U) return false;

    u8 cksum = lfn_checksum(short11);
    for (u32 i = 0; i < lfn_cnt; i++) {
        u8 seq = (u8)(lfn_cnt - i);
        if (i == 0) seq |= 0x40U;
        fill_lfn_entry(buf + i * 32U, seq, cksum, name, nlen, (int)(lfn_cnt - 1U - i) * 13);
    }

    u8 *se = buf + lfn_cnt * 32U;
    memcpy(se, short11, 11);
    se[11] = attr;
    u16 fdate = 0, ftime = 0;
    encode_fat_datetime(&fdate, &ftime);
    wr16(se + 14, ftime);
    wr16(se + 16, fdate);
    wr16(se + 18, fdate);
    wr16(se + 20, (u16)(first_cluster >> 16));
    wr16(se + 22, ftime);
    wr16(se + 24, fdate);
    wr16(se + 26, (u16)(first_cluster & 0xFFFFU));
    wr32(se + 28, file_size);

    u32 ec = 0, eo = 0;
    if (!fat32_insert_dir_entries(vol, dir_cluster, buf, total_ents, &ec, &eo)) return false;
    if (out_ent) {
        memset(out_ent, 0, sizeof(*out_ent));
        strncpy(out_ent->name, name, sizeof(out_ent->name) - 1);
        out_ent->attr = attr;
        out_ent->is_dir = (attr & 0x10U) != 0;
        out_ent->first_cluster = first_cluster;
        out_ent->size = file_size;
        out_ent->entry_cluster = ec;
        out_ent->entry_off = eo;
        out_ent->lfn_count = lfn_cnt;
    }
    return true;
}

static bool fat32_update_short_entry(Fat32Vol *vol, u32 entry_cluster, u32 entry_off,
                                     u32 first_cluster, u32 file_size) {
    u8 se[32];
    u64 off = cluster_byte_off(vol, entry_cluster) + entry_off;
    if (!blk_read_bytes(vol->dev, off, se, 32)) return false;
    u16 fdate = 0, ftime = 0;
    encode_fat_datetime(&fdate, &ftime);
    wr16(se + 18, fdate);
    wr16(se + 20, (u16)(first_cluster >> 16));
    wr16(se + 22, ftime);
    wr16(se + 24, fdate);
    wr16(se + 26, (u16)(first_cluster & 0xFFFFU));
    wr32(se + 28, file_size);
    return blk_write_bytes(vol->dev, off, se, 32);
}

static void fat32_mark_entries_deleted(Fat32Vol *vol, u32 dir_cluster,
                                       u32 short_cluster, u32 short_off, u32 lfn_count) {
    u8 e5 = 0xE5U;
    (void)blk_write_bytes(vol->dev, cluster_byte_off(vol, short_cluster) + short_off, &e5, 1);
    if (lfn_count == 0) return;

    /* Walk backward within current cluster (and previous cluster if spanned) */
    u32 cur_c = short_cluster;
    i32 cur_o = (i32)short_off - 32;
    u32 left = lfn_count;
    while (left > 0) {
        if (cur_o < 0) {
            /* Find predecessor cluster of cur_c in dir_cluster chain */
            u32 scan = dir_cluster;
            u32 prev = 0;
            for (u32 hop = 0; hop < 256U && scan >= 2U && scan < vol->total_clusters + 2U; hop++) {
                if (scan == cur_c) break;
                prev = scan;
                scan = fat32_next_cluster(vol, scan);
            }
            if (prev < 2U) break;
            cur_c = prev;
            cur_o = (i32)vol->cluster_bytes - 32;
        }
        u8 ent[32];
        u64 off = cluster_byte_off(vol, cur_c) + (u32)cur_o;
        if (!blk_read_bytes(vol->dev, off, ent, 32)) break;
        if (ent[11] != 0x0FU) break;
        (void)blk_write_bytes(vol->dev, off, &e5, 1);
        cur_o -= 32;
        left--;
    }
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
}

static void fat32_load_fsinfo(Fat32Vol *vol) {
    vol->free_clusters = vol->total_clusters;
    vol->next_free_cluster = 2U;
    bool need_scan = true;
    if (vol->fsinfo_sector > 0 && vol->fsinfo_sector < vol->reserved_sectors) {
        u8 fsi[512];
        u64 off = vol->part_byte_off + (u64)vol->fsinfo_sector * (u64)vol->bytes_per_sector;
        if (blk_read_bytes(vol->dev, off, fsi, 512)) {
            if (le32(fsi + 0) == 0x41615252U &&
                le32(fsi + 484) == 0x61417272U &&
                le32(fsi + 508) == 0xAA550000U) {
                u32 fc = le32(fsi + 488);
                u32 nf = le32(fsi + 492);
                if (fc != 0xFFFFFFFFU && fc <= vol->total_clusters) {
                    vol->free_clusters = fc;
                    need_scan = false;
                }
                if (nf != 0xFFFFFFFFU && nf >= 2U && nf < vol->total_clusters + 2U) {
                    vol->next_free_cluster = nf;
                }
            }
        }
    }
    if (need_scan && vol->total_clusters <= 262144U) {
        u8 sec[512];
        u32 free_cnt = 0;
        u32 first_free = 2U;
        bool got_first = false;
        u32 max_c = vol->total_clusters + 2U;
        u32 c = 2U;
        while (c < max_c) {
            u64 off = vol->fat_byte_off + (u64)c * 4ULL;
            u32 chunk_bytes = sizeof(sec) - (u32)((c * 4U) % sizeof(sec));
            if (chunk_bytes > (max_c - c) * 4U) chunk_bytes = (max_c - c) * 4U;
            if (!blk_read_bytes(vol->dev, off, sec, chunk_bytes)) break;
            u32 entries = chunk_bytes / 4U;
            for (u32 i = 0; i < entries; i++) {
                if ((le32(sec + i * 4U) & 0x0FFFFFFFU) == 0) {
                    free_cnt++;
                    if (!got_first) { first_free = c + i; got_first = true; }
                }
            }
            c += entries;
        }
        vol->free_clusters = free_cnt;
        vol->next_free_cluster = first_free;
    }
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
    u32 fsinfo = le16(bpb + 48);
    u16 bk_boot_sec = le16(bpb + 50);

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
    kmutex_init(&out->lock);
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
    out->fsinfo_sector = fsinfo;
    out->bk_boot_sec = bk_boot_sec;
    out->fat_byte_off = part_byte_off + (u64)resv * (u64)bps;
    out->data_byte_off = part_byte_off + (u64)data_start_sec * (u64)bps;
    out->total_clusters = tot_clus;
    out->read_only = dev->read_only || !dev->write_fn;
    if (bpb_label[0] && !str_eq_ci(bpb_label, "NO NAME")) {
        strncpy(out->label, bpb_label, sizeof(out->label) - 1);
    } else {
        strncpy(out->label, "FAT32", sizeof(out->label) - 1);
    }
    fat32_read_root_label(out);
    fat32_load_fsinfo(out);
    return true;
}

bool fat32_try_mount_ex(BlkDevice *dev, u32 part_idx, u32 part_kind,
                        bool is_esp, bool is_olive_data, bool force_ro,
                        u64 part_byte_off, u64 part_size_bytes) {
    Fat32Vol *vol = (Fat32Vol *)kzalloc(sizeof(Fat32Vol));
    if (!vol) return false;
    if (!fat32_mount_ctx(dev, part_byte_off, part_size_bytes, vol)) {
        kfree(vol);
        return false;
    }
    bool ro = force_ro || dev->read_only || !dev->write_fn;
    vol->read_only = ro;
    if (blk_register_volume_ex(dev, part_idx, OLIVE_FS_FAT32, part_kind,
                               is_esp, is_olive_data, ro,
                               part_byte_off, part_size_bytes, vol->label, vol) < 0) {
        kfree(vol);
        return false;
    }
    return true;
}

bool fat32_try_mount(BlkDevice *dev, u32 part_idx, u64 part_byte_off, u64 part_size_bytes) {
    return fat32_try_mount_ex(dev, part_idx, OLIVE_PART_FAT32_DATA,
                              false, false, dev->read_only,
                              part_byte_off, part_size_bytes);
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

i64 fat32_list_dir(Fat32Vol *vol, const char *path, OliveDirEntry *out, u32 max_entries) {
    if (!vol || !out || max_entries == 0) return OLIVE_ERR_INVAL;
    kmutex_lock(&vol->lock);
    bool is_dir = false;
    u32 cluster = 0;
    if (!fat32_resolve(vol, path, &is_dir, &cluster, NULL)) {
        kmutex_unlock(&vol->lock);
        return OLIVE_ERR_NOTFOUND;
    }
    if (!is_dir) {
        kmutex_unlock(&vol->lock);
        return OLIVE_ERR_INVAL;
    }

    ListCtx lc = { out, max_entries, 0 };
    if (!fat32_walk_dir(vol, cluster, list_cb, &lc)) {
        kmutex_unlock(&vol->lock);
        return OLIVE_ERR_FAULT;
    }

    for (u32 i = 0; i < lc.count; i++) {
        for (u32 j = i + 1; j < lc.count; j++) {
            if (lc.out[j].is_dir && !lc.out[i].is_dir) {
                OliveDirEntry tmp = lc.out[i];
                lc.out[i] = lc.out[j];
                lc.out[j] = tmp;
            }
        }
    }
    kmutex_unlock(&vol->lock);
    return (i64)lc.count;
}

static i64 fat32_stat_locked(const Fat32Vol *vol, const char *path, OliveDirEntry *out) {
    bool is_dir = false;
    u32 clus = 0, sz = 0;
    Fat32WalkEntry ent;
    if (!fat32_resolve_ex(vol, path, &is_dir, &clus, &sz, &ent)) return OLIVE_ERR_NOTFOUND;
    memset(out, 0, sizeof(*out));
    if (ent.name[0]) strncpy(out->name, ent.name, sizeof(out->name) - 1);
    else { out->name[0] = '/'; out->name[1] = 0; }
    out->size = is_dir ? 0U : sz;
    out->is_dir = is_dir ? 1U : 0U;
    out->attr = ent.attr;
    return OLIVE_OK;
}

i64 fat32_stat(Fat32Vol *vol, const char *path, OliveDirEntry *out) {
    if (!vol || !path || !out) return OLIVE_ERR_INVAL;
    kmutex_lock(&vol->lock);
    i64 rc = fat32_stat_locked(vol, path, out);
    kmutex_unlock(&vol->lock);
    return rc;
}

static bool buf_contains_ascii_or_utf16le(const u8 *hay, usize hlen, const char *needle) {
    usize nlen = strlen(needle);
    if (nlen == 0 || hlen < nlen) return false;
    for (usize i = 0; i + nlen <= hlen; i++) {
        if (hay[i] == (u8)needle[0] && memcmp(hay + i, needle, nlen) == 0) return true;
    }
    usize ulen = nlen * 2U;
    if (hlen < ulen) return false;
    for (usize i = 0; i + ulen <= hlen; i++) {
        if (hay[i] != (u8)needle[0] || hay[i + 1] != 0) continue;
        bool ok = true;
        for (usize j = 1; j < nlen; j++) {
            if (hay[i + j * 2U] != (u8)needle[j] || hay[i + j * 2U + 1U] != 0) {
                ok = false;
                break;
            }
        }
        if (ok) return true;
    }
    return false;
}

static i64 fat32_read_file_locked(Fat32Vol *vol, const char *path, u32 offset, u8 *out, u32 max_len) {
    bool is_dir = false;
    u32 cluster = 0, file_sz = 0;
    if (!fat32_resolve(vol, path, &is_dir, &cluster, &file_sz)) return OLIVE_ERR_NOTFOUND;
    if (is_dir) return OLIVE_ERR_INVAL;
    if (offset >= file_sz) return 0;

    u32 to_read = file_sz - offset;
    if (to_read > max_len) to_read = max_len;

    u32 first_c = cluster & 0x0FFFFFFFU;
    u32 max_clus = vol->total_clusters + 2U;
    u32 start_cidx = offset / vol->cluster_bytes;
    u32 skip = offset % vol->cluster_bytes;
    u32 cur = first_c;
    u32 cidx = 0;

    /* Resume from sequential read cursor when valid (O(1) multi-chunk verify/reads) */
    if (first_c >= 2U &&
        vol->last_rd_first_clus == first_c &&
        vol->last_rd_clus >= 2U && vol->last_rd_clus < max_clus &&
        vol->last_rd_cidx <= start_cidx) {
        cidx = vol->last_rd_cidx;
        cur = vol->last_rd_clus;
    }

    u32 seek_hops = 0;
    while (cidx < start_cidx && cur >= 2U && cur < max_clus && seek_hops < vol->total_clusters) {
        cur = fat32_next_cluster_cached(vol, cur);
        cidx++;
        seek_hops++;
    }

    u32 done = 0;
    u32 cur_cidx = cidx;
    u32 read_hops = 0;
    while (done < to_read && cur >= 2U && cur < max_clus && read_hops < vol->total_clusters) {
        u32 run_start = cur;
        u32 chunk = vol->cluster_bytes - skip;
        u32 last_in_run = cur;
        u32 adv_cidx = cur_cidx;
        /* Coalesce consecutive contiguous clusters up to 64 KiB per blk_read_bytes call */
        if (skip == 0) {
            while (done + chunk < to_read && chunk + vol->cluster_bytes <= 65536U) {
                u32 nxt = fat32_next_cluster_cached(vol, last_in_run);
                if (nxt == last_in_run + 1U && nxt < max_clus) {
                    last_in_run = nxt;
                    chunk += vol->cluster_bytes;
                    adv_cidx++;
                    read_hops++;
                } else {
                    break;
                }
            }
        }
        if (chunk > to_read - done) chunk = to_read - done;
        if (!blk_read_bytes(vol->dev, cluster_byte_off(vol, run_start) + skip, out + done, chunk)) {
            return done > 0 ? (i64)done : OLIVE_ERR_FAULT;
        }
        done += chunk;
        skip = 0;
        if (done < to_read) {
            cur = fat32_next_cluster_cached(vol, last_in_run);
            cur_cidx = adv_cidx + 1U;
            read_hops++;
        } else {
            cur_cidx = adv_cidx;
            cur = last_in_run;
        }
    }

    if (first_c >= 2U && cur >= 2U && cur < max_clus) {
        vol->last_rd_first_clus = first_c;
        vol->last_rd_cidx = cur_cidx;
        vol->last_rd_clus = cur;
    }
    return (i64)done;
}

bool fat32_file_is_olive_bootx64(Fat32Vol *vol, const char *path) {
    if (!vol || !path) return false;
    kmutex_lock(&vol->lock);
    OliveDirEntry st;
    if (fat32_stat_locked(vol, path, &st) != OLIVE_OK || st.is_dir || st.size == 0) {
        kmutex_unlock(&vol->lock);
        return false;
    }

    const u32 max_scan = 131072U;
    const u32 chunk_sz = 4096U;
    const u32 overlap = 96U;
    u32 limit = st.size < max_scan ? st.size : max_scan;
    u8 *buf = (u8 *)kzalloc(chunk_sz + overlap);
    if (!buf) {
        kmutex_unlock(&vol->lock);
        return false;
    }

    static const char k_marker[] = "Olive Microkernel UEFI Bootloader";
    u32 off = 0;
    u32 carry = 0;
    bool found = false;
    while (off < limit) {
        u32 to_read = limit - off;
        if (to_read > chunk_sz) to_read = chunk_sz;
        i64 got = fat32_read_file_locked(vol, path, off, buf + carry, to_read);
        if (got <= 0) break;
        usize total = (usize)carry + (usize)got;
        if (buf_contains_ascii_or_utf16le(buf, total, k_marker)) {
            found = true;
            break;
        }
        off += (u32)got;
        if (total >= overlap) {
            memmove(buf, buf + total - overlap, overlap);
            carry = overlap;
        } else {
            carry = (u32)total;
        }
    }
    kfree(buf);
    kmutex_unlock(&vol->lock);
    return found;
}

i64 fat32_read_file(Fat32Vol *vol, const char *path, u32 offset, u8 *out, u32 max_len) {
    if (!vol || !path || !out || max_len == 0) return OLIVE_ERR_INVAL;
    kmutex_lock(&vol->lock);
    i64 rc = fat32_read_file_locked(vol, path, offset, out, max_len);
    kmutex_unlock(&vol->lock);
    return rc;
}

static i64 fat32_write_file_locked(Fat32Vol *vol, const char *path, u32 offset, const u8 *data, u32 len, u32 flags) {
    if (!vol || !path || (len > 0 && !data)) return OLIVE_ERR_INVAL;
    if (vol->read_only) return OLIVE_ERR_ACCESS;

    u32 end_pos = offset + len;
    if (end_pos < offset) return OLIVE_ERR_INVAL;

    vol->vol_dirty = true;

    char parent[128], base[64];
    if (!split_parent_base(path, parent, base)) return OLIVE_ERR_INVAL;

    bool parent_is_dir = false;
    u32 parent_clus = 0;
    if (!fat32_resolve(vol, parent, &parent_is_dir, &parent_clus, NULL) || !parent_is_dir) {
        return OLIVE_ERR_NOTFOUND;
    }

    FindCtx fc;
    memset(&fc, 0, sizeof(fc));
    fc.want = base;
    if (!fat32_walk_dir(vol, parent_clus, find_cb, &fc)) return OLIVE_ERR_FAULT;

    if (!fc.found && !(flags & OLIVE_WRITE_CREATE)) return OLIVE_ERR_NOTFOUND;
    if (fc.found && fc.ent.is_dir) return OLIVE_ERR_INVAL;

    /* Handle zero-length operations immediately */
    if (len == 0) {
        if (!fc.found) {
            Fat32WalkEntry ent;
            if (!fat32_create_entry(vol, parent_clus, base, 0x20U, 0U, 0U, &ent)) {
                (void)fat32_fat_flush(vol);
                (void)fat32_flush_fsinfo(vol);
                return OLIVE_ERR_FULL;
            }
            fat32_wr_cursor_reset(vol);
            if (!fat32_fat_flush(vol)) return OLIVE_ERR_FAULT;
            return 0;
        }
        if (flags & OLIVE_WRITE_TRUNC) {
            fat32_wr_cursor_reset(vol);
            if (fc.ent.first_cluster >= 2U) {
                fat32_free_chain(vol, fc.ent.first_cluster);
            }
            if (!fat32_update_short_entry(vol, fc.ent.entry_cluster, fc.ent.entry_off, 0U, 0U)) {
                (void)fat32_fat_flush(vol);
                (void)fat32_flush_fsinfo(vol);
                return OLIVE_ERR_FAULT;
            }
            if (!fat32_fat_flush(vol)) return OLIVE_ERR_FAULT;
        }
        return 0;
    }

    u32 max_c = vol->total_clusters + 2U;
    u64 needed_clus_u64 = ((u64)end_pos + (u64)vol->cluster_bytes - 1ULL) / (u64)vol->cluster_bytes;
    if (needed_clus_u64 > (u64)vol->total_clusters) {
        (void)fat32_fat_flush(vol);
        (void)fat32_flush_fsinfo(vol);
        return OLIVE_ERR_FULL;
    }
    u32 needed_clus = (u32)needed_clus_u64;
    u32 start_cidx = offset / vol->cluster_bytes;
    u32 in_off = offset % vol->cluster_bytes;

    /* Case A: New file — allocate all clusters, write data, THEN create dir entry. */
    if (!fc.found) {
        u32 new_first = 0;
        u32 prev = 0;
        u32 write_cur = 0;
        for (u32 cidx = 0; cidx < needed_clus; cidx++) {
            bool need_zero = (cidx < start_cidx) || (cidx == start_cidx && in_off > 0);
            u32 nc = fat32_alloc_cluster(vol, need_zero);
            if (nc == 0) {
                if (new_first >= 2U) fat32_free_chain(vol, new_first);
                fat32_wr_cursor_reset(vol);
                (void)fat32_fat_flush(vol);
                (void)fat32_flush_fsinfo(vol);
                return OLIVE_ERR_FULL;
            }
            if (new_first == 0) {
                new_first = nc;
            } else {
                if (!fat32_set_entry(vol, prev, nc)) {
                    fat32_free_chain(vol, nc);
                    fat32_free_chain(vol, new_first);
                    fat32_wr_cursor_reset(vol);
                    (void)fat32_fat_flush(vol);
                    (void)fat32_flush_fsinfo(vol);
                    return OLIVE_ERR_FAULT;
                }
            }
            if (cidx == start_cidx) write_cur = nc;
            prev = nc;
        }

        u32 done = 0;
        u32 cur = write_cur;
        u32 cur_cidx = start_cidx;
        u32 cur_off = in_off;
        while (done < len && cur >= 2U && cur < max_c) {
            u32 run_start = cur;
            u32 chunk = vol->cluster_bytes - cur_off;
            u32 last_in_run = cur;
            u32 adv_cidx = cur_cidx;
            if (cur_off == 0) {
                while (done + chunk < len && chunk + vol->cluster_bytes <= 65536U) {
                    u32 nxt = fat32_next_cluster_cached(vol, last_in_run);
                    if (nxt == last_in_run + 1U && nxt < max_c) {
                        last_in_run = nxt;
                        chunk += vol->cluster_bytes;
                        adv_cidx++;
                    } else {
                        break;
                    }
                }
            }
            if (chunk > len - done) chunk = len - done;
            if (!blk_write_bytes(vol->dev, cluster_byte_off(vol, run_start) + cur_off, data + done, chunk)) {
                fat32_free_chain(vol, new_first);
                fat32_wr_cursor_reset(vol);
                (void)fat32_fat_flush(vol);
                (void)fat32_flush_fsinfo(vol);
                return OLIVE_ERR_FAULT;
            }
            done += chunk;
            cur_off = 0;
            if (done < len) {
                cur = fat32_next_cluster_cached(vol, last_in_run);
                cur_cidx = adv_cidx + 1U;
            } else {
                cur_cidx = adv_cidx;
                cur = last_in_run;
            }
        }

        Fat32WalkEntry ent;
        if (!fat32_create_entry(vol, parent_clus, base, 0x20U, new_first, end_pos, &ent)) {
            fat32_free_chain(vol, new_first);
            fat32_wr_cursor_reset(vol);
            (void)fat32_fat_flush(vol);
            (void)fat32_flush_fsinfo(vol);
            return OLIVE_ERR_FULL;
        }
        if (!fat32_fat_flush(vol)) {
            fat32_mark_entries_deleted(vol, parent_clus, ent.entry_cluster, ent.entry_off, ent.lfn_count);
            fat32_free_chain(vol, new_first);
            fat32_wr_cursor_reset(vol);
            (void)fat32_fat_flush(vol);
            (void)fat32_flush_fsinfo(vol);
            return OLIVE_ERR_FAULT;
        }
        vol->last_wr_ent_clus = ent.entry_cluster;
        vol->last_wr_ent_off = ent.entry_off;
        vol->last_wr_cidx = cur_cidx;
        vol->last_wr_clus = cur;
        return (i64)done;
    }

    /* Case B: Existing file — allocate needed clusters BEFORE overwriting data or updating dir entry. */
    Fat32WalkEntry ent = fc.ent;
    bool is_trunc = (flags & OLIVE_WRITE_TRUNC) != 0;
    u32 orig_first = ent.first_cluster;
    u32 orig_size = ent.size;
    u32 file_first = orig_first;
    u32 orig_tail = 0;
    u32 alloc_head = 0;

    if (file_first < 2U) {
        u32 nc = fat32_alloc_cluster(vol, start_cidx > 0 || in_off > 0);
        if (nc == 0) {
            (void)fat32_fat_flush(vol);
            (void)fat32_flush_fsinfo(vol);
            return OLIVE_ERR_FULL;
        }
        file_first = nc;
        alloc_head = nc;
        fat32_wr_cursor_reset(vol);
    }

    u32 cur = file_first;
    u32 cidx = 0;
    if (is_trunc) {
        fat32_wr_cursor_reset(vol);
    } else if (vol->last_wr_ent_clus == ent.entry_cluster &&
               vol->last_wr_ent_off == ent.entry_off &&
               vol->last_wr_clus >= 2U && vol->last_wr_clus < max_c &&
               vol->last_wr_cidx <= start_cidx) {
        cidx = vol->last_wr_cidx;
        cur = vol->last_wr_clus;
    }

    u32 write_cur = 0;
    u32 last_needed_clus = cur;
    while (cidx < needed_clus) {
        if (cidx == start_cidx) write_cur = cur;
        if (cidx + 1U == needed_clus) last_needed_clus = cur;
        if (cidx + 1U < needed_clus) {
            u32 nxt = fat32_next_cluster_cached(vol, cur);
            if (nxt >= 0x0FFFFFF8U || nxt < 2U) {
                bool need_zero = (cidx + 1U < start_cidx) ||
                                 (cidx + 1U == start_cidx && in_off > 0);
                u32 nc = fat32_alloc_cluster(vol, need_zero);
                if (nc == 0) {
                    if (orig_tail >= 2U) (void)fat32_set_entry(vol, orig_tail, 0x0FFFFFFFU);
                    if (alloc_head >= 2U) fat32_free_chain(vol, alloc_head);
                    fat32_wr_cursor_reset(vol);
                    (void)fat32_fat_flush(vol);
                    (void)fat32_flush_fsinfo(vol);
                    return OLIVE_ERR_FULL;
                }
                if (alloc_head == 0) {
                    orig_tail = cur;
                    alloc_head = nc;
                }
                if (!fat32_set_entry(vol, cur, nc)) {
                    fat32_free_chain(vol, nc);
                    if (orig_tail >= 2U) (void)fat32_set_entry(vol, orig_tail, 0x0FFFFFFFU);
                    if (alloc_head >= 2U && alloc_head != nc) fat32_free_chain(vol, alloc_head);
                    fat32_wr_cursor_reset(vol);
                    (void)fat32_fat_flush(vol);
                    (void)fat32_flush_fsinfo(vol);
                    return OLIVE_ERR_FAULT;
                }
                nxt = nc;
            }
            cur = nxt;
        }
        cidx++;
    }

    if (write_cur < 2U || write_cur >= max_c) {
        if (orig_tail >= 2U) (void)fat32_set_entry(vol, orig_tail, 0x0FFFFFFFU);
        if (alloc_head >= 2U) fat32_free_chain(vol, alloc_head);
        fat32_wr_cursor_reset(vol);
        (void)fat32_fat_flush(vol);
        (void)fat32_flush_fsinfo(vol);
        return OLIVE_ERR_FAULT;
    }

    /* Zero gap bytes only after full allocation succeeded */
    if (is_trunc && offset > 0 && orig_first >= 2U) {
        if (!fat32_zero_file_range(vol, orig_first, 0U, offset)) {
            if (orig_tail >= 2U) (void)fat32_set_entry(vol, orig_tail, 0x0FFFFFFFU);
            if (alloc_head >= 2U) fat32_free_chain(vol, alloc_head);
            fat32_wr_cursor_reset(vol);
            (void)fat32_fat_flush(vol);
            (void)fat32_flush_fsinfo(vol);
            return OLIVE_ERR_FAULT;
        }
    } else if (!is_trunc && offset > orig_size && orig_first >= 2U) {
        if (!fat32_zero_file_range(vol, orig_first, orig_size, offset)) {
            if (orig_tail >= 2U) (void)fat32_set_entry(vol, orig_tail, 0x0FFFFFFFU);
            if (alloc_head >= 2U) fat32_free_chain(vol, alloc_head);
            fat32_wr_cursor_reset(vol);
            (void)fat32_fat_flush(vol);
            (void)fat32_flush_fsinfo(vol);
            return OLIVE_ERR_FAULT;
        }
    }

    u32 done = 0;
    cur = write_cur;
    u32 cur_cidx = start_cidx;
    u32 cur_off = in_off;
    while (done < len && cur >= 2U && cur < max_c) {
        u32 run_start = cur;
        u32 chunk = vol->cluster_bytes - cur_off;
        u32 last_in_run = cur;
        u32 adv_cidx = cur_cidx;
        if (cur_off == 0) {
            while (done + chunk < len && chunk + vol->cluster_bytes <= 65536U) {
                u32 nxt = fat32_next_cluster_cached(vol, last_in_run);
                if (nxt == last_in_run + 1U && nxt < max_c) {
                    last_in_run = nxt;
                    chunk += vol->cluster_bytes;
                    adv_cidx++;
                } else {
                    break;
                }
            }
        }
        if (chunk > len - done) chunk = len - done;
        if (!blk_write_bytes(vol->dev, cluster_byte_off(vol, run_start) + cur_off, data + done, chunk)) {
            if (done == 0) {
                if (orig_tail >= 2U) (void)fat32_set_entry(vol, orig_tail, 0x0FFFFFFFU);
                if (alloc_head >= 2U) fat32_free_chain(vol, alloc_head);
                fat32_wr_cursor_reset(vol);
                (void)fat32_fat_flush(vol);
                (void)fat32_flush_fsinfo(vol);
                return OLIVE_ERR_FAULT;
            }
            u32 part_end = offset + done;
            u32 part_size = is_trunc ? part_end : ((part_end > orig_size) ? part_end : orig_size);
            u32 keep_clus = (part_size + vol->cluster_bytes - 1U) / vol->cluster_bytes;
            if (keep_clus > 0) {
                u32 tc = file_first;
                for (u32 k = 1; k < keep_clus && tc >= 2U && tc < max_c; k++) {
                    u32 nxt = fat32_next_cluster_cached(vol, tc);
                    if (nxt >= 0x0FFFFFF8U || nxt < 2U) { tc = 0; break; }
                    tc = nxt;
                }
                if (tc >= 2U && tc < max_c) {
                    u32 excess = fat32_next_cluster_cached(vol, tc);
                    if (excess >= 2U && excess < max_c) {
                        (void)fat32_set_entry(vol, tc, 0x0FFFFFFFU);
                        fat32_free_chain(vol, excess);
                    }
                }
            }
            fat32_wr_cursor_reset(vol);
            (void)fat32_update_short_entry(vol, ent.entry_cluster, ent.entry_off, file_first, part_size);
            (void)fat32_fat_flush(vol);
            (void)fat32_flush_fsinfo(vol);
            return (i64)done;
        }
        done += chunk;
        cur_off = 0;
        if (done < len) {
            cur = fat32_next_cluster_cached(vol, last_in_run);
            cur_cidx = adv_cidx + 1U;
        } else {
            cur_cidx = adv_cidx;
            cur = last_in_run;
        }
    }

    /* Shrinking overwrite: free any excess clusters past the new end */
    if (is_trunc && last_needed_clus >= 2U && last_needed_clus < max_c) {
        u32 excess = fat32_next_cluster_cached(vol, last_needed_clus);
        if (excess >= 2U && excess < max_c) {
            (void)fat32_set_entry(vol, last_needed_clus, 0x0FFFFFFFU);
            fat32_free_chain(vol, excess);
        }
    }

    if (!fat32_fat_flush(vol)) {
        (void)fat32_flush_fsinfo(vol);
        return OLIVE_ERR_FAULT;
    }

    u32 new_size = is_trunc ? end_pos : ((end_pos > orig_size) ? end_pos : orig_size);
    if (!fat32_update_short_entry(vol, ent.entry_cluster, ent.entry_off, file_first, new_size)) {
        if (orig_tail >= 2U) (void)fat32_set_entry(vol, orig_tail, 0x0FFFFFFFU);
        if (alloc_head >= 2U) fat32_free_chain(vol, alloc_head);
        fat32_wr_cursor_reset(vol);
        (void)fat32_fat_flush(vol);
        (void)fat32_flush_fsinfo(vol);
        return OLIVE_ERR_FAULT;
    }

    vol->last_wr_ent_clus = ent.entry_cluster;
    vol->last_wr_ent_off = ent.entry_off;
    vol->last_wr_cidx = cur_cidx;
    vol->last_wr_clus = cur;
    return (i64)done;
}

i64 fat32_write_file(Fat32Vol *vol, const char *path, u32 offset, const u8 *data, u32 len, u32 flags) {
    if (!vol || !path || (len > 0 && !data)) return OLIVE_ERR_INVAL;
    kmutex_lock(&vol->lock);
    i64 rc = fat32_write_file_locked(vol, path, offset, data, len, flags);
    kmutex_unlock(&vol->lock);
    return rc;
}

static i64 fat32_mkdir_locked(Fat32Vol *vol, const char *path) {
    if (!vol || !path) return OLIVE_ERR_INVAL;
    if (vol->read_only) return OLIVE_ERR_ACCESS;
    vol->vol_dirty = true;

    char parent[128], base[64];
    if (!split_parent_base(path, parent, base)) return OLIVE_ERR_INVAL;

    bool parent_is_dir = false;
    u32 parent_clus = 0;
    if (!fat32_resolve(vol, parent, &parent_is_dir, &parent_clus, NULL) || !parent_is_dir) {
        return OLIVE_ERR_NOTFOUND;
    }

    FindCtx fc;
    memset(&fc, 0, sizeof(fc));
    fc.want = base;
    if (!fat32_walk_dir(vol, parent_clus, find_cb, &fc)) return OLIVE_ERR_FAULT;
    if (fc.found) return fc.ent.is_dir ? OLIVE_OK : OLIVE_ERR_BUSY;

    u32 dir_c = fat32_alloc_cluster(vol, true);
    if (dir_c == 0) {
        (void)fat32_fat_flush(vol);
        (void)fat32_flush_fsinfo(vol);
        return OLIVE_ERR_FULL;
    }

    u8 dots[64];
    memset(dots, 0, sizeof(dots));
    u16 fdate = 0, ftime = 0;
    encode_fat_datetime(&fdate, &ftime);
    /* "." */
    memcpy(dots, ".          ", 11);
    dots[11] = 0x10U;
    wr16(dots + 20, (u16)(dir_c >> 16));
    wr16(dots + 22, ftime);
    wr16(dots + 24, fdate);
    wr16(dots + 26, (u16)(dir_c & 0xFFFFU));
    /* ".." (0 for root directory per FAT32 spec) */
    u32 pp = (parent_clus == vol->root_cluster) ? 0U : parent_clus;
    memcpy(dots + 32, "..         ", 11);
    dots[32 + 11] = 0x10U;
    wr16(dots + 32 + 20, (u16)(pp >> 16));
    wr16(dots + 32 + 22, ftime);
    wr16(dots + 32 + 24, fdate);
    wr16(dots + 32 + 26, (u16)(pp & 0xFFFFU));

    if (!blk_write_bytes(vol->dev, cluster_byte_off(vol, dir_c), dots, sizeof(dots))) {
        fat32_free_chain(vol, dir_c);
        (void)fat32_fat_flush(vol);
        (void)fat32_flush_fsinfo(vol);
        return OLIVE_ERR_FAULT;
    }

    if (!fat32_create_entry(vol, parent_clus, base, 0x10U, dir_c, 0U, NULL)) {
        fat32_free_chain(vol, dir_c);
        (void)fat32_fat_flush(vol);
        (void)fat32_flush_fsinfo(vol);
        return OLIVE_ERR_FULL;
    }
    return fat32_fat_flush(vol) ? OLIVE_OK : OLIVE_ERR_FAULT;
}

i64 fat32_mkdir(Fat32Vol *vol, const char *path) {
    if (!vol || !path) return OLIVE_ERR_INVAL;
    kmutex_lock(&vol->lock);
    i64 rc = fat32_mkdir_locked(vol, path);
    kmutex_unlock(&vol->lock);
    return rc;
}

typedef struct {
    bool has_entry;
} NonEmptyCtx;

static bool non_empty_cb(const Fat32WalkEntry *ent, void *arg) {
    NonEmptyCtx *nc = (NonEmptyCtx *)arg;
    if ((ent->name[0] == '.' && ent->name[1] == 0) ||
        (ent->name[0] == '.' && ent->name[1] == '.' && ent->name[2] == 0)) {
        return true;
    }
    nc->has_entry = true;
    return false;
}

static i64 fat32_unlink_locked(Fat32Vol *vol, const char *path) {
    if (!vol || !path) return OLIVE_ERR_INVAL;
    if (vol->read_only) return OLIVE_ERR_ACCESS;
    vol->vol_dirty = true;

    char parent[128], base[64];
    if (!split_parent_base(path, parent, base)) return OLIVE_ERR_INVAL;

    bool parent_is_dir = false;
    u32 parent_clus = 0;
    if (!fat32_resolve(vol, parent, &parent_is_dir, &parent_clus, NULL) || !parent_is_dir) {
        return OLIVE_ERR_NOTFOUND;
    }

    FindCtx fc;
    memset(&fc, 0, sizeof(fc));
    fc.want = base;
    if (!fat32_walk_dir(vol, parent_clus, find_cb, &fc) || !fc.found) {
        return OLIVE_ERR_NOTFOUND;
    }
    if (fc.ent.is_dir && fc.ent.first_cluster >= 2U) {
        NonEmptyCtx nc = { false };
        if (!fat32_walk_dir(vol, fc.ent.first_cluster, non_empty_cb, &nc)) return OLIVE_ERR_FAULT;
        if (nc.has_entry) return OLIVE_ERR_BUSY;
    }

    fat32_wr_cursor_reset(vol);
    fat32_mark_entries_deleted(vol, parent_clus, fc.ent.entry_cluster, fc.ent.entry_off, fc.ent.lfn_count);
    if (fc.ent.first_cluster >= 2U) {
        fat32_free_chain(vol, fc.ent.first_cluster);
    }
    return fat32_fat_flush(vol) ? OLIVE_OK : OLIVE_ERR_FAULT;
}

i64 fat32_unlink(Fat32Vol *vol, const char *path) {
    if (!vol || !path) return OLIVE_ERR_INVAL;
    kmutex_lock(&vol->lock);
    i64 rc = fat32_unlink_locked(vol, path);
    kmutex_unlock(&vol->lock);
    return rc;
}

static i64 fat32_rename_locked(Fat32Vol *vol, const char *old_path, const char *new_path) {
    if (!vol || !old_path || !new_path) return OLIVE_ERR_INVAL;
    if (vol->read_only) return OLIVE_ERR_ACCESS;
    vol->vol_dirty = true;

    char op[128], ob[64], np[128], nb[64];
    if (!split_parent_base(old_path, op, ob) || !split_parent_base(new_path, np, nb)) {
        return OLIVE_ERR_INVAL;
    }
    if (str_eq_ci(old_path, new_path)) return OLIVE_OK;

    bool op_dir = false, np_dir = false;
    u32 op_clus = 0, np_clus = 0;
    if (!fat32_resolve(vol, op, &op_dir, &op_clus, NULL) || !op_dir) return OLIVE_ERR_NOTFOUND;
    if (!fat32_resolve(vol, np, &np_dir, &np_clus, NULL) || !np_dir) return OLIVE_ERR_NOTFOUND;

    FindCtx ofc;
    memset(&ofc, 0, sizeof(ofc));
    ofc.want = ob;
    if (!fat32_walk_dir(vol, op_clus, find_cb, &ofc) || !ofc.found) return OLIVE_ERR_NOTFOUND;

    fat32_wr_cursor_reset(vol);
    /* Remove destination if it already exists and is a file */
    FindCtx nfc;
    memset(&nfc, 0, sizeof(nfc));
    nfc.want = nb;
    bool has_dst = fat32_walk_dir(vol, np_clus, find_cb, &nfc) && nfc.found;
    if (has_dst) {
        if (op_clus == np_clus &&
            nfc.ent.entry_cluster == ofc.ent.entry_cluster &&
            nfc.ent.entry_off == ofc.ent.entry_off) {
            return OLIVE_OK;
        }
        if (nfc.ent.is_dir) return OLIVE_ERR_BUSY;
    }

    /* Prevent moving a directory into a subdirectory of itself */
    if (ofc.ent.is_dir && ofc.ent.first_cluster >= 2U && op_clus != np_clus) {
        u32 anc = np_clus;
        for (u32 hop = 0; hop < 128U && anc >= 2U && anc != vol->root_cluster; hop++) {
            if (anc == ofc.ent.first_cluster) return OLIVE_ERR_INVAL;
            u8 dd[32];
            u64 off = cluster_byte_off(vol, anc) + 32ULL;
            if (!blk_read_bytes(vol->dev, off, dd, 32)) break;
            u32 parent = (((u32)le16(dd + 20) << 16) | (u32)le16(dd + 26)) & 0x0FFFFFFFU;
            if (parent == 0U || parent == anc) break;
            anc = parent;
        }
    }

    if (!fat32_create_entry(vol, np_clus, nb, ofc.ent.attr, ofc.ent.first_cluster, ofc.ent.size, NULL)) {
        (void)fat32_fat_flush(vol);
        return OLIVE_ERR_FULL;
    }
    if (has_dst) {
        fat32_mark_entries_deleted(vol, np_clus, nfc.ent.entry_cluster, nfc.ent.entry_off, nfc.ent.lfn_count);
        if (nfc.ent.first_cluster >= 2U) fat32_free_chain(vol, nfc.ent.first_cluster);
    }
    fat32_mark_entries_deleted(vol, op_clus, ofc.ent.entry_cluster, ofc.ent.entry_off, ofc.ent.lfn_count);

    /* Update ".." if a directory moved across parents */
    if (ofc.ent.is_dir && ofc.ent.first_cluster >= 2U && op_clus != np_clus) {
        u32 pp = (np_clus == vol->root_cluster) ? 0U : np_clus;
        u8 dd[32];
        u64 off = cluster_byte_off(vol, ofc.ent.first_cluster) + 32ULL;
        if (blk_read_bytes(vol->dev, off, dd, 32)) {
            wr16(dd + 20, (u16)(pp >> 16));
            wr16(dd + 26, (u16)(pp & 0xFFFFU));
            (void)blk_write_bytes(vol->dev, off, dd, 32);
        }
    }
    return fat32_fat_flush(vol) ? OLIVE_OK : OLIVE_ERR_FAULT;
}

i64 fat32_rename(Fat32Vol *vol, const char *old_path, const char *new_path) {
    if (!vol || !old_path || !new_path) return OLIVE_ERR_INVAL;
    kmutex_lock(&vol->lock);
    i64 rc = fat32_rename_locked(vol, old_path, new_path);
    kmutex_unlock(&vol->lock);
    return rc;
}

i64 fat32_sync(Fat32Vol *vol) {
    if (!vol) return OLIVE_ERR_INVAL;
    kmutex_lock(&vol->lock);
    if (vol->read_only || (!vol->vol_dirty && !vol->fat_cache_dirty)) {
        kmutex_unlock(&vol->lock);
        return OLIVE_OK;
    }
    if (!fat32_fat_flush(vol)) {
        kmutex_unlock(&vol->lock);
        return OLIVE_ERR_FAULT;
    }
    bool fsi_ok = fat32_flush_fsinfo(vol);
    bool flush_ok = blk_flush(vol->dev);
    bool ok = fsi_ok && flush_ok;
    if (ok) vol->vol_dirty = false;
    kmutex_unlock(&vol->lock);
    return ok ? OLIVE_OK : OLIVE_ERR_FAULT;
}

i64 fat32_format_range(BlkDevice *dev, u64 part_byte_off, u64 part_size_bytes,
                       const char *label, bool write_olive_tag) {
    if (!dev || dev->read_only || !dev->write_fn) return OLIVE_ERR_ACCESS;
    if (part_size_bytes < 36ULL * 1024ULL * 1024ULL) return OLIVE_ERR_INVAL;

    /* 4Kn UFS compatibility rule: use 4096-byte FAT32 sectors on 4Kn drives >= 264 MiB */
    u32 bps = (dev->sector_size == 4096U && part_size_bytes >= 264ULL * 1024ULL * 1024ULL)
                  ? 4096U : 512U;
    u64 tot_sec64 = part_size_bytes / (u64)bps;
    if (tot_sec64 > 0xFFFFFFFFULL) return OLIVE_ERR_INVAL;
    u32 tot_sec = (u32)tot_sec64;

    u32 resv = (bps == 4096U) ? 8U : 32U;
    u32 nfats = 2U;
    u32 spc = 1U;
    u32 fat_sz = 1U;
    u32 clusters = 0U;

    /* Choose cluster size scaled to partition size so large drives format fast
     * (smaller partitions keep 4 KiB clusters for identical test image geometry). */
    static const u32 k_spc_512_sm[7] = { 8, 4, 2, 1, 16, 32, 64 };
    static const u32 k_spc_512_md[7] = { 16, 8, 4, 2, 1, 32, 64 };
    static const u32 k_spc_512_lg[7] = { 32, 16, 8, 4, 2, 1, 64 };
    static const u32 k_spc_512_xl[7] = { 64, 32, 16, 8, 4, 2, 1 };
    static const u32 k_spc_4k_sm[5]  = { 1, 2, 4, 8, 16 };
    static const u32 k_spc_4k_md[5]  = { 2, 1, 4, 8, 16 };
    static const u32 k_spc_4k_lg[5]  = { 4, 2, 1, 8, 16 };
    static const u32 k_spc_4k_xl[5]  = { 8, 4, 2, 1, 16 };
    const u32 *k_spc;
    if (bps == 4096U) {
        if (part_size_bytes >= 32ULL * 1024ULL * 1024ULL * 1024ULL)      k_spc = k_spc_4k_xl;
        else if (part_size_bytes >= 8ULL * 1024ULL * 1024ULL * 1024ULL)  k_spc = k_spc_4k_lg;
        else if (part_size_bytes >= 2ULL * 1024ULL * 1024ULL * 1024ULL)  k_spc = k_spc_4k_md;
        else                                                             k_spc = k_spc_4k_sm;
    } else {
        if (part_size_bytes >= 32ULL * 1024ULL * 1024ULL * 1024ULL)      k_spc = k_spc_512_xl;
        else if (part_size_bytes >= 8ULL * 1024ULL * 1024ULL * 1024ULL)  k_spc = k_spc_512_lg;
        else if (part_size_bytes >= 2ULL * 1024ULL * 1024ULL * 1024ULL)  k_spc = k_spc_512_md;
        else                                                             k_spc = k_spc_512_sm;
    }
    int spc_cnt = (bps == 4096U) ? 5 : 7;
    bool solved = false;
    for (int s = 0; s < spc_cnt; s++) {
        u32 cand_spc = k_spc[s];
        if ((u64)cand_spc * (u64)bps > 65536ULL) continue;
        u32 cand_fat = 1U;
        for (int it = 0; it < 32; it++) {
            if (resv + nfats * cand_fat >= tot_sec) { cand_fat = 0; break; }
            u32 data_sec = tot_sec - resv - nfats * cand_fat;
            u32 cand_clus = data_sec / cand_spc;
            u32 need_fat = (u32)((((u64)cand_clus + 2ULL) * 4ULL + (u64)bps - 1ULL) / (u64)bps);
            if (need_fat <= cand_fat) {
                clusters = cand_clus;
                fat_sz = cand_fat;
                spc = cand_spc;
                break;
            }
            cand_fat = need_fat;
        }
        if (cand_fat != 0 && clusters >= 65525U && clusters <= 0x0FFFFFF0U) {
            solved = true;
            break;
        }
    }
    if (!solved) return OLIVE_ERR_INVAL;

    char vol_lbl[12];
    memset(vol_lbl, ' ', 11);
    vol_lbl[11] = 0;
    const char *src_lbl = (label && label[0]) ? label : "OLIVE-DATA";
    for (int i = 0; i < 11 && src_lbl[i]; i++) vol_lbl[i] = upper_c(src_lbl[i]);

    u8 sec[512];
    memset(sec, 0, sizeof(sec));
    sec[0] = 0xEB; sec[1] = 0x58; sec[2] = 0x90;
    memcpy(sec + 3, "MSDOS5.0", 8);
    wr16(sec + 11, (u16)bps);
    sec[13] = (u8)spc;
    wr16(sec + 14, (u16)resv);
    sec[16] = (u8)nfats;
    wr16(sec + 17, 0);
    wr16(sec + 19, 0);
    sec[21] = 0xF8;
    wr16(sec + 22, 0);
    wr16(sec + 24, 63);
    wr16(sec + 26, 255);
    wr32(sec + 28, (u32)(part_byte_off / (u64)bps));
    wr32(sec + 32, tot_sec);
    wr32(sec + 36, fat_sz);
    wr16(sec + 40, 0);
    wr16(sec + 42, 0);
    wr32(sec + 44, 2U); /* root cluster */
    wr16(sec + 48, 1U); /* FSInfo sector */
    wr16(sec + 50, 6U); /* Backup boot sector */
    sec[64] = 0x80;
    sec[66] = 0x29;
    wr32(sec + 67, 0x0117E055U);
    memcpy(sec + 71, vol_lbl, 11);
    memcpy(sec + 82, "FAT32   ", 8);
    wr16(sec + 510, 0xAA55U);

    if (!blk_write_bytes(dev, part_byte_off, sec, 512)) return OLIVE_ERR_FAULT;
    if (!blk_write_bytes(dev, part_byte_off + 6ULL * (u64)bps, sec, 512)) return OLIVE_ERR_FAULT;

    /* Zero remainder of BPB / backup sector if bps == 4096 */
    if (bps > 512U) {
        u8 z[512];
        memset(z, 0, sizeof(z));
        for (u32 o = 512U; o < bps; o += 512U) {
            if (!blk_write_bytes(dev, part_byte_off + o, z, 512) ||
                !blk_write_bytes(dev, part_byte_off + 6ULL * bps + o, z, 512)) {
                return OLIVE_ERR_FAULT;
            }
        }
    }

    /* FSInfo at sector 1 & backup at sector 7 */
    u8 fsi[512];
    memset(fsi, 0, sizeof(fsi));
    wr32(fsi + 0, 0x41615252U);
    wr32(fsi + 484, 0x61417272U);
    wr32(fsi + 488, clusters - 1U);
    wr32(fsi + 492, 3U);
    wr32(fsi + 508, 0xAA550000U);
    if (!blk_write_bytes(dev, part_byte_off + (u64)bps, fsi, 512)) return OLIVE_ERR_FAULT;
    if (!blk_write_bytes(dev, part_byte_off + 7ULL * (u64)bps, fsi, 512)) return OLIVE_ERR_FAULT;

    /* Zero both FAT tables in 4 KiB chunks for speed */
    u8 *zblk = (u8 *)kzalloc(4096);
    if (!zblk) return OLIVE_ERR_NOMEM;
    u64 fat_base = part_byte_off + (u64)resv * (u64)bps;
    u64 fat_total_bytes = (u64)nfats * (u64)fat_sz * (u64)bps;
    for (u64 off = 0; off < fat_total_bytes; off += 4096ULL) {
        if ((off & 0x3FFFFULL) == 0 && sched_is_running()) sched_yield();
        u32 chunk = (fat_total_bytes - off > 4096ULL) ? 4096U : (u32)(fat_total_bytes - off);
        if (!blk_write_bytes(dev, fat_base + off, zblk, chunk)) {
            kfree(zblk);
            return OLIVE_ERR_FAULT;
        }
    }
    kfree(zblk);

    /* Reserved FAT entries [0..2] in every FAT copy */
    u8 init_fat[12];
    wr32(init_fat + 0, 0x0FFFFFF8U);
    wr32(init_fat + 4, 0x0FFFFFFFU);
    wr32(init_fat + 8, 0x0FFFFFFFU);
    for (u32 f = 0; f < nfats; f++) {
        u64 fo = fat_base + (u64)f * (u64)fat_sz * (u64)bps;
        if (!blk_write_bytes(dev, fo, init_fat, 12)) return OLIVE_ERR_FAULT;
    }

    /* Zero root directory cluster & write volume label entry */
    u64 data_base = fat_base + fat_total_bytes;
    u32 clus_bytes = bps * spc;
    u8 zroot[512];
    memset(zroot, 0, sizeof(zroot));
    for (u32 o = 0; o < clus_bytes; o += 512U) {
        if (!blk_write_bytes(dev, data_base + o, zroot, 512)) return OLIVE_ERR_FAULT;
    }
    u8 lbl_ent[32];
    memset(lbl_ent, 0, sizeof(lbl_ent));
    memcpy(lbl_ent, vol_lbl, 11);
    lbl_ent[11] = 0x08U;
    u16 fdate = 0, ftime = 0;
    encode_fat_datetime(&fdate, &ftime);
    wr16(lbl_ent + 22, ftime);
    wr16(lbl_ent + 24, fdate);
    if (!blk_write_bytes(dev, data_base, lbl_ent, 32)) return OLIVE_ERR_FAULT;

    if (write_olive_tag) {
        Fat32Vol *tmp = (Fat32Vol *)kzalloc(sizeof(Fat32Vol));
        if (tmp) {
            if (fat32_mount_ctx(dev, part_byte_off, part_size_bytes, tmp)) {
                const char *tag = "OLIVE-OS-DATA\n";
                (void)fat32_write_file(tmp, "/OLIVEOS.TAG", 0, (const u8 *)tag,
                                       (u32)strlen(tag), OLIVE_WRITE_CREATE | OLIVE_WRITE_TRUNC);
                (void)fat32_sync(tmp);
            }
            kfree(tmp);
        }
    }
    return blk_flush(dev) ? OLIVE_OK : OLIVE_ERR_FAULT;
}

/* ==================== Deterministic Self-Test ==================== */

typedef struct {
    u8 *img;
    u32 img_sz;
} TestImg;

static bool test_img_read(void *ctx, u64 lba, u32 count, void *buf) {
    TestImg *ti = (TestImg *)ctx;
    if (lba * 512ULL + (u64)count * 512ULL > ti->img_sz) return false;
    memcpy(buf, ti->img + lba * 512ULL, (usize)count * 512U);
    return true;
}

static bool test_img_write(void *ctx, u64 lba, u32 count, const void *buf) {
    TestImg *ti = (TestImg *)ctx;
    if (lba * 512ULL + (u64)count * 512ULL > ti->img_sz) return false;
    memcpy(ti->img + lba * 512ULL, buf, (usize)count * 512U);
    return true;
}

static bool test_img_flush(void *ctx) {
    (void)ctx;
    return true;
}

static bool verify_fat_and_fsinfo(const u8 *img, const Fat32Vol *vol, u32 expected_free) {
    u32 fat_bytes = vol->fat_sz_sectors * vol->bytes_per_sector;
    const u8 *fat0 = img + vol->fat_byte_off;
    if (vol->num_fats >= 2) {
        const u8 *fat1 = fat0 + fat_bytes;
        if (memcmp(fat0, fat1, fat_bytes) != 0) return false;
    }
    u32 actual_free = 0;
    for (u32 c = 2U; c < vol->total_clusters + 2U; c++) {
        if ((le32(fat0 + c * 4U) & 0x0FFFFFFFU) == 0U) actual_free++;
    }
    if (actual_free != expected_free || vol->free_clusters != expected_free) return false;
    u32 fsi_free0 = le32(img + (u64)vol->fsinfo_sector * vol->bytes_per_sector + 488U);
    if (fsi_free0 != expected_free) return false;
    if (vol->bk_boot_sec > 0U) {
        u32 fsi_free1 = le32(img + (u64)(vol->bk_boot_sec + 1U) * vol->bytes_per_sector + 488U);
        if (fsi_free1 != expected_free) return false;
    }
    return true;
}

static bool fat32_selftest_enospc(void) {
    /* 128 sectors @ 512B, resv=8, 2 FATs x 2 secs -> 116 data clusters (c=2..117, root=2 -> 115 free) */
    const u32 img_sz = 128U * 512U;
    u8 *img = (u8 *)kzalloc(img_sz);
    if (!img) return false;

    wr16(img + 11, 512);
    img[13] = 1;
    wr16(img + 14, 8);
    img[16] = 2;
    wr32(img + 32, 128);
    wr32(img + 36, 2);
    wr32(img + 44, 2);
    wr16(img + 48, 1);
    wr16(img + 50, 6);
    memcpy(img + 71, "ENOSPC     ", 11);
    wr16(img + 510, 0xAA55);
    memcpy(img + 6 * 512, img, 512);

    u8 fsi[512];
    memset(fsi, 0, sizeof(fsi));
    wr32(fsi + 0, 0x41615252U);
    wr32(fsi + 484, 0x61417272U);
    wr32(fsi + 488, 115U);
    wr32(fsi + 492, 3U);
    wr32(fsi + 508, 0xAA550000U);
    memcpy(img + 1 * 512, fsi, 512);
    memcpy(img + 7 * 512, fsi, 512);

    for (u32 f = 0; f < 2; f++) {
        u8 *fat = img + (8U + f * 2U) * 512U;
        wr32(fat + 0 * 4, 0x0FFFFFF8U);
        wr32(fat + 1 * 4, 0x0FFFFFFFU);
        wr32(fat + 2 * 4, 0x0FFFFFFFU);
    }

    TestImg ti = { img, img_sz };
    BlkDevice dev;
    memset(&dev, 0, sizeof(dev));
    dev.sector_size = 512;
    dev.sector_count = 128;
    dev.read_only = false;
    dev.ctx = &ti;
    dev.read_fn = test_img_read;
    dev.write_fn = test_img_write;
    dev.flush_fn = test_img_flush;

    Fat32Vol *v = (Fat32Vol *)kzalloc(sizeof(Fat32Vol));
    u8 *big = (u8 *)kzalloc(128U * 512U);
    u8 *rb = (u8 *)kzalloc(4096U);
    bool ok = false;
    if (!v || !big || !rb) goto out;
    if (!fat32_mount_ctx(&dev, 0, img_sz, v)) goto out;

    /* Fill 100 clusters -> 15 free */
    memset(big, 0x5A, 100U * 512U);
    if (fat32_write_file(v, "/FILL.BIN", 0, big, 100U * 512U, OLIVE_WRITE_CREATE | OLIVE_WRITE_TRUNC) != (i64)(100U * 512U)) goto out;
    /* 1-cluster FullDir + 14 zero-byte files -> 14 free */
    if (fat32_mkdir(v, "/FULLDIR") != OLIVE_OK) goto out;
    for (int i = 0; i < 14; i++) {
        char p[32] = "/FULLDIR/F00.TXT";
        p[10] = (char)('0' + (i / 10));
        p[11] = (char)('0' + (i % 10));
        if (fat32_write_file(v, p, 0, NULL, 0, OLIVE_WRITE_CREATE) != 0) goto out;
    }
    /* Existing 3-cluster A.BIN (11 free), 2-cluster B.BIN (9 free), 0-byte Z.BIN */
    memset(big, 0xA1, 1500);
    if (fat32_write_file(v, "/A.BIN", 0, big, 1500, OLIVE_WRITE_CREATE | OLIVE_WRITE_TRUNC) != 1500) goto out;
    memset(big, 0xB2, 1000);
    if (fat32_write_file(v, "/B.BIN", 0, big, 1000, OLIVE_WRITE_CREATE | OLIVE_WRITE_TRUNC) != 1000) goto out;
    if (fat32_write_file(v, "/Z.BIN", 0, NULL, 0, OLIVE_WRITE_CREATE) != 0) goto out;
    if (fat32_sync(v) != OLIVE_OK || !verify_fat_and_fsinfo(img, v, 9U)) goto out;

    OliveDirEntry st;
    /* 1. New file too big -> FULL, dir absent, 9 free */
    memset(big, 0xCC, 12U * 512U);
    if (fat32_write_file(v, "/BIG.BIN", 0, big, 12U * 512U, OLIVE_WRITE_CREATE | OLIVE_WRITE_TRUNC) != OLIVE_ERR_FULL) goto out;
    if (fat32_stat(v, "/BIG.BIN", &st) != OLIVE_ERR_NOTFOUND) goto out;
    if (!verify_fat_and_fsinfo(img, v, 9U)) goto out;

    /* 2. Append too big to A.BIN and Z.BIN -> FULL, sizes/data intact, 9 free */
    if (fat32_write_file(v, "/A.BIN", 1500, big, 12U * 512U, 0) != OLIVE_ERR_FULL) goto out;
    if (fat32_stat(v, "/A.BIN", &st) != OLIVE_OK || st.size != 1500U) goto out;
    if (fat32_read_file(v, "/A.BIN", 0, rb, 2000) != 1500) goto out;
    for (int i = 0; i < 1500; i++) if (rb[i] != 0xA1) goto out;
    if (fat32_write_file(v, "/Z.BIN", 0, big, 12U * 512U, 0) != OLIVE_ERR_FULL) goto out;
    if (fat32_stat(v, "/Z.BIN", &st) != OLIVE_OK || st.size != 0U) goto out;
    if (!verify_fat_and_fsinfo(img, v, 9U)) goto out;

    /* 3. Overwrite (TRUNC) too big -> FULL, B.BIN stays 1000B of 0xB2, 9 free */
    if (fat32_write_file(v, "/B.BIN", 0, big, 12U * 512U, OLIVE_WRITE_CREATE | OLIVE_WRITE_TRUNC) != OLIVE_ERR_FULL) goto out;
    if (fat32_stat(v, "/B.BIN", &st) != OLIVE_OK || st.size != 1000U) goto out;
    if (fat32_read_file(v, "/B.BIN", 0, rb, 2000) != 1000) goto out;
    for (int i = 0; i < 1000; i++) if (rb[i] != 0xB2) goto out;
    if (!verify_fat_and_fsinfo(img, v, 9U)) goto out;

    /* 4. Leave 1 free cluster; mkdir inside full FULLDIR needs 2 -> FULL, 1 free */
    if (fat32_write_file(v, "/PAD8.BIN", 0, big, 8U * 512U, OLIVE_WRITE_CREATE | OLIVE_WRITE_TRUNC) != (i64)(8U * 512U)) goto out;
    if (fat32_mkdir(v, "/FULLDIR/SUB") != OLIVE_ERR_FULL) goto out;
    if (fat32_stat(v, "/FULLDIR/SUB", &st) != OLIVE_ERR_NOTFOUND) goto out;
    if (!verify_fat_and_fsinfo(img, v, 1U)) goto out;

    /* 5. Consume last cluster -> 0 free; mkdir fails; shrinking B.BIN frees 1 cluster */
    if (fat32_write_file(v, "/LAST.BIN", 0, big, 512U, OLIVE_WRITE_CREATE | OLIVE_WRITE_TRUNC) != 512) goto out;
    if (fat32_mkdir(v, "/NODIR") != OLIVE_ERR_FULL) goto out;
    if (!verify_fat_and_fsinfo(img, v, 0U)) goto out;
    memset(big, 0xD3, 200);
    if (fat32_write_file(v, "/B.BIN", 0, big, 200, OLIVE_WRITE_CREATE | OLIVE_WRITE_TRUNC) != 200) goto out;
    if (fat32_read_file(v, "/B.BIN", 0, rb, 512) != 200) goto out;
    for (int i = 0; i < 200; i++) if (rb[i] != 0xD3) goto out;
    if (fat32_sync(v) != OLIVE_OK || !verify_fat_and_fsinfo(img, v, 1U)) goto out;

    ok = true;
out:
    kfree(rb);
    kfree(big);
    kfree(v);
    kfree(img);
    return ok;
}

bool fat32_selftest(void) {
    const u32 img_sz = 128U * 512U;
    u8 *img = (u8 *)kzalloc(img_sz);
    if (!img) return false;

    wr16(img + 11, 512);
    img[13] = 1;
    wr16(img + 14, 1);
    img[16] = 1;
    wr16(img + 17, 0);
    wr32(img + 32, 128);
    wr32(img + 36, 2);
    wr32(img + 44, 2);
    memcpy(img + 71, "OLIVETEST  ", 11);
    wr16(img + 510, 0xAA55);

    u8 *fat = img + 512;
    wr32(fat + 0 * 4, 0x0FFFFFF8U);
    wr32(fat + 1 * 4, 0x0FFFFFFFU);
    wr32(fat + 2 * 4, 0x0FFFFFFFU);
    wr32(fat + 3 * 4, 0x0FFFFFFFU);
    wr32(fat + 4 * 4, 0x0FFFFFFFU);
    wr32(fat + 5 * 4, 0x0FFFFFFFU);

    u8 *root = img + 3 * 512;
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
    lfn[13] = lfn_checksum(f1);

    u8 *sd = root + 64;
    memcpy(sd, "DOCS       ", 11);
    sd[11] = 0x10;
    wr16(sd + 26, 4);

    memcpy(img + 4 * 512, "Olive FAT32!", 12);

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
    dev.read_only = false;
    dev.ctx = &ti;
    dev.read_fn = test_img_read;
    dev.write_fn = test_img_write;
    dev.flush_fn = test_img_flush;

    Fat32Vol *vol_p = (Fat32Vol *)kzalloc(sizeof(Fat32Vol));
    if (!vol_p) { kfree(img); return false; }
    OliveDirEntry ents[8];
    u8 rbuf[32];
    bool ok = false;
    if (!fat32_mount_ctx(&dev, 0, img_sz, vol_p)) goto out;
    if (strcmp(vol_p->label, "OLIVETEST") != 0) goto out;
    i64 lc = fat32_list_dir(vol_p, "/", ents, 8);
    if (lc != 2 || ents[0].is_dir != 1 || strcmp(ents[0].name, "DOCS") != 0 ||
        strcmp(ents[1].name, "HelloLong.txt") != 0) goto out;
    if (fat32_read_file(vol_p, "/HelloLong.txt", 0, rbuf, sizeof(rbuf)) != 12 ||
        memcmp(rbuf, "Olive FAT32!", 12) != 0) goto out;
    if (fat32_read_file(vol_p, "/docs/info.txt", 0, rbuf, sizeof(rbuf)) != 6 ||
        memcmp(rbuf, "nested", 6) != 0) goto out;

    /* Test RW mutators: mkdir, multi-cluster LFN write, offset write, rename, unlink, free count */
    u32 free_before = vol_p->free_clusters;
    if (fat32_mkdir(vol_p, "/PersistentDir") != OLIVE_OK) goto out;

    u8 big[1100];
    for (u32 i = 0; i < sizeof(big); i++) big[i] = (u8)('A' + (i % 26));
    if (fat32_write_file(vol_p, "/PersistentDir/LongSavedFile.txt", 0, big, 600,
                         OLIVE_WRITE_CREATE | OLIVE_WRITE_TRUNC) != 600) goto out;
    if (fat32_write_file(vol_p, "/PersistentDir/LongSavedFile.txt", 600, big + 600, 500, 0) != 500) goto out;

    u8 rbig[1100];
    memset(rbig, 0, sizeof(rbig));
    if (fat32_read_file(vol_p, "/PersistentDir/LongSavedFile.txt", 0, rbig, sizeof(rbig)) != 1100) goto out;
    if (memcmp(big, rbig, 1100) != 0) goto out;

    /* Multi-chunk sequential read exercises read cursor & 4 KiB FAT cache */
    memset(rbig, 0, sizeof(rbig));
    for (u32 ro = 0; ro < 1100; ) {
        u32 chunk = (1100 - ro > 256) ? 256 : (1100 - ro);
        if (fat32_read_file(vol_p, "/PersistentDir/LongSavedFile.txt", ro, rbig + ro, chunk) != (i64)chunk) goto out;
        ro += chunk;
    }
    if (memcmp(big, rbig, 1100) != 0) goto out;

    if (fat32_rename(vol_p, "/PersistentDir/LongSavedFile.txt", "/PersistentDir/RENAMED.TXT") != OLIVE_OK) goto out;
    if (fat32_read_file(vol_p, "/PersistentDir/RENAMED.TXT", 500, rbuf, 16) != 16 ||
        memcmp(rbuf, big + 500, 16) != 0) goto out;

    /* Non-empty dir unlink must fail with BUSY */
    if (fat32_unlink(vol_p, "/PersistentDir") != OLIVE_ERR_BUSY) goto out;
    if (fat32_unlink(vol_p, "/PersistentDir/RENAMED.TXT") != OLIVE_OK) goto out;
    if (fat32_unlink(vol_p, "/PersistentDir") != OLIVE_OK) goto out;
    if (fat32_sync(vol_p) != OLIVE_OK) goto out;
    if (vol_p->free_clusters != free_before) goto out;
    ok = fat32_selftest_enospc();

out:
    kfree(vol_p);
    kfree(img);
    return ok;
}
