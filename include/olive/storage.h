#pragma once

#include <olive/types.h>

#define OLIVE_BLK_MAX_DEVS   8
#define OLIVE_BLK_MAX_VOLS   8

#define OLIVE_BLK_TYPE_NVME  1U
#define OLIVE_BLK_TYPE_USB   2U
#define OLIVE_BLK_TYPE_UFS   3U

#define OLIVE_FS_FAT32       1U

/* SYS_STORAGE_CTL operations */
#define OLIVE_STOR_OP_LIST   1U  /* arg1 = OliveStorListReq* -> count or err */
#define OLIVE_STOR_OP_READ   2U  /* arg1 = OliveStorReadReq* -> bytes read or err */

typedef struct {
    u32 dev_id;
    u32 type;
    u32 sector_size;
    u32 read_only;
    u64 sector_count;
    u64 size_mb;
    u64 reads_ok;
    u64 bytes_read;
    char name[16];
    char model[48];
} OliveDiskInfo;

typedef struct {
    u32 vol_id;
    u32 dev_id;
    u32 part_idx;
    u32 fs_type;
    u32 read_only;
    u32 pad;
    u64 start_lba;
    u64 sector_count;
    u64 size_mb;
    char label[16];
    char dev_name[16];
} OliveVolInfo;

typedef struct {
    u32 disk_count;
    u32 vol_count;
    u32 ufs_present;
    u32 ufs_ver;
    u32 ufs_hcs;
    u32 ufs_hce;
    u16 ufs_vid;
    u16 ufs_did;
    OliveDiskInfo disks[OLIVE_BLK_MAX_DEVS];
    OliveVolInfo  vols[OLIVE_BLK_MAX_VOLS];
} OliveStorageInfo;

typedef struct {
    char name[64];
    u32  size;
    u8   is_dir;
    u8   attr;
    u8   pad0;
    u8   pad1;
} OliveDirEntry;

typedef struct {
    u32 vol_id;
    u32 max_entries;
    u64 entries_ptr;
    char path[128];
} OliveStorListReq;

typedef struct {
    u32 vol_id;
    u32 offset;
    u32 max_len;
    u32 pad;
    u64 buf_ptr;
    char path[128];
} OliveStorReadReq;
