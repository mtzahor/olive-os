#pragma once

#include <olive/types.h>
#include <olive/storage.h>
#include "sync/mutex.h"

typedef bool (*BlkReadFn)(void *ctx, u64 lba, u32 count, void *buf);
typedef bool (*BlkWriteFn)(void *ctx, u64 lba, u32 count, const void *buf);
typedef bool (*BlkFlushFn)(void *ctx);

typedef struct {
    u32 dev_id;
    u32 type;
    u32 sector_size;
    bool read_only;
    u64 sector_count;
    u64 reads_ok;
    u64 bytes_read;
    u64 writes_ok;
    u64 bytes_written;
    u32 has_gpt;
    u32 has_linux;
    u32 has_esp;
    u32 esp_part_idx;
    bool rescanning;
    KernelMutex gpt_lock;
    char name[16];
    char model[48];
    void *ctx;
    BlkReadFn read_fn;
    BlkWriteFn write_fn;
    BlkFlushFn flush_fn;
} BlkDevice;

void blk_init(void);
void blk_set_ufs_ctrl_info(u16 vid, u16 did, u32 ver, u32 hcs, u32 hce);
i32  blk_register_device(u32 type, const char *name, const char *model,
                         u32 sector_size, u64 sector_count,
                         void *ctx, BlkReadFn read_fn);
i32  blk_register_device_rw(u32 type, const char *name, const char *model,
                            u32 sector_size, u64 sector_count,
                            void *ctx, BlkReadFn read_fn,
                            BlkWriteFn write_fn, BlkFlushFn flush_fn,
                            bool read_only);
BlkDevice *blk_get_device(u32 dev_id);
bool blk_read_sectors(BlkDevice *dev, u64 lba, u32 count, void *buf);
bool blk_read_bytes(BlkDevice *dev, u64 byte_off, void *buf, usize len);
bool blk_write_sectors(BlkDevice *dev, u64 lba, u32 count, const void *buf);
bool blk_write_bytes(BlkDevice *dev, u64 byte_off, const void *buf, usize len);
bool blk_flush(BlkDevice *dev);

i32  blk_register_volume(BlkDevice *dev, u32 part_idx, u32 fs_type,
                         u64 start_byte, u64 size_bytes, const char *label,
                         void *fs_ctx);
i32  blk_register_volume_ex(BlkDevice *dev, u32 part_idx, u32 fs_type,
                            u32 part_kind, bool is_esp, bool is_olive_data,
                            bool read_only, u64 start_byte, u64 size_bytes,
                            const char *label, void *fs_ctx);
i32  blk_rescan_device(u32 dev_id);
void blk_get_info(OliveStorageInfo *out);
i64  blk_disk_layout(u32 dev_id, OliveDiskLayout *out);

i64  blk_list_dir(u32 vol_id, const char *path, OliveDirEntry *out, u32 max_entries);
i64  blk_stat_path(u32 vol_id, const char *path, OliveDirEntry *out);
i64  blk_read_file(u32 vol_id, const char *path, u32 offset, u8 *out, u32 max_len);
i64  blk_write_file(u32 vol_id, const char *path, u32 offset, const u8 *data, u32 len, u32 flags);
i64  blk_mkdir(u32 vol_id, const char *path);
i64  blk_unlink(u32 vol_id, const char *path);
i64  blk_rename(u32 vol_id, const char *old_path, const char *new_path);
i64  blk_sync(u32 vol_id, u32 dev_id);
bool blk_sync_all_for_shutdown(const char *reason);

i64  blk_part_create(const OlivePartCreateReq *req);
i64  blk_part_delete(u32 dev_id, u32 part_idx);
i64  blk_part_format(const OlivePartFormatReq *req);
i64  blk_init_blank_gpt(const OliveInitGptReq *req);

u32  blk_status_text(char *buf, usize max_len);
bool blk_selftest(void);
