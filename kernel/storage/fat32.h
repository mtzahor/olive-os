#pragma once

#include "blk.h"

typedef struct {
    BlkDevice *dev;
    u64 part_byte_off;
    u64 part_size_bytes;
    u32 bytes_per_sector;
    u32 sectors_per_cluster;
    u32 cluster_bytes;
    u32 reserved_sectors;
    u32 num_fats;
    u32 fat_sz_sectors;
    u32 root_cluster;
    u64 fat_byte_off;
    u64 data_byte_off;
    u32 total_clusters;
    char label[16];
} Fat32Vol;

bool fat32_mount_ctx(BlkDevice *dev, u64 part_byte_off, u64 part_size_bytes, Fat32Vol *out);
bool fat32_try_mount(BlkDevice *dev, u32 part_idx, u64 part_byte_off, u64 part_size_bytes);
i64  fat32_list_dir(const Fat32Vol *vol, const char *path, OliveDirEntry *out, u32 max_entries);
i64  fat32_read_file(const Fat32Vol *vol, const char *path, u32 offset, u8 *out, u32 max_len);
bool fat32_selftest(void);
