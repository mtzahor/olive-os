#pragma once

#include "blk.h"
#include "sync/mutex.h"

#define FAT32_CACHE_BYTES 4096U

typedef struct {
    BlkDevice *dev;
    KernelMutex lock;
    u64 part_byte_off;
    u64 part_size_bytes;
    u32 bytes_per_sector;
    u32 sectors_per_cluster;
    u32 cluster_bytes;
    u32 reserved_sectors;
    u32 num_fats;
    u32 fat_sz_sectors;
    u32 root_cluster;
    u32 fsinfo_sector;
    u16 bk_boot_sec;
    u32 free_clusters;
    u32 next_free_cluster;
    u64 fat_byte_off;
    u64 data_byte_off;
    u32 total_clusters;
    bool read_only;
    bool vol_dirty;
    bool fat_cache_valid;
    bool fat_cache_dirty;
    u32  fat_cache_sec;
    u8   fat_cache[FAT32_CACHE_BYTES];
    u32  last_wr_ent_clus;
    u32  last_wr_ent_off;
    u32  last_wr_cidx;
    u32  last_wr_clus;
    u32  last_rd_first_clus;
    u32  last_rd_cidx;
    u32  last_rd_clus;
    char label[16];
} Fat32Vol;

bool fat32_mount_ctx(BlkDevice *dev, u64 part_byte_off, u64 part_size_bytes, Fat32Vol *out);
bool fat32_try_mount(BlkDevice *dev, u32 part_idx, u64 part_byte_off, u64 part_size_bytes);
bool fat32_try_mount_ex(BlkDevice *dev, u32 part_idx, u32 part_kind,
                        bool is_esp, bool is_olive_data, bool force_ro,
                        u64 part_byte_off, u64 part_size_bytes);

i64  fat32_list_dir(Fat32Vol *vol, const char *path, OliveDirEntry *out, u32 max_entries);
i64  fat32_stat(Fat32Vol *vol, const char *path, OliveDirEntry *out);
bool fat32_file_is_olive_bootx64(Fat32Vol *vol, const char *path);
i64  fat32_read_file(Fat32Vol *vol, const char *path, u32 offset, u8 *out, u32 max_len);
i64  fat32_write_file(Fat32Vol *vol, const char *path, u32 offset, const u8 *data, u32 len, u32 flags);
i64  fat32_mkdir(Fat32Vol *vol, const char *path);
i64  fat32_unlink(Fat32Vol *vol, const char *path);
i64  fat32_rename(Fat32Vol *vol, const char *old_path, const char *new_path);
i64  fat32_sync(Fat32Vol *vol);

i64  fat32_format_range(BlkDevice *dev, u64 part_byte_off, u64 part_size_bytes,
                        const char *label, bool write_olive_tag);
bool fat32_selftest(void);
