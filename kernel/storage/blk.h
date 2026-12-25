#pragma once

#include <olive/types.h>
#include <olive/storage.h>

typedef bool (*BlkReadFn)(void *ctx, u64 lba, u32 count, void *buf);

typedef struct {
    u32 dev_id;
    u32 type;
    u32 sector_size;
    u64 sector_count;
    u64 reads_ok;
    u64 bytes_read;
    char name[16];
    char model[48];
    void *ctx;
    BlkReadFn read_fn;
} BlkDevice;

void blk_init(void);
void blk_set_ufs_ctrl_info(u16 vid, u16 did, u32 ver, u32 hcs, u32 hce);
i32  blk_register_device(u32 type, const char *name, const char *model,
                         u32 sector_size, u64 sector_count,
                         void *ctx, BlkReadFn read_fn);
bool blk_read_sectors(BlkDevice *dev, u64 lba, u32 count, void *buf);
bool blk_read_bytes(BlkDevice *dev, u64 byte_off, void *buf, usize len);
i32  blk_register_volume(BlkDevice *dev, u32 part_idx, u32 fs_type,
                         u64 start_byte, u64 size_bytes, const char *label,
                         void *fs_ctx);
void blk_get_info(OliveStorageInfo *out);
i64  blk_list_dir(u32 vol_id, const char *path, OliveDirEntry *out, u32 max_entries);
i64  blk_read_file(u32 vol_id, const char *path, u32 offset, u8 *out, u32 max_len);
u32  blk_status_text(char *buf, usize max_len);
bool blk_selftest(void);
