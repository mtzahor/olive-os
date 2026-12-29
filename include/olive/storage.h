#pragma once

#include <olive/types.h>

#define OLIVE_BLK_MAX_DEVS   8
#define OLIVE_BLK_MAX_VOLS   8
#define OLIVE_BLK_MAX_PARTS  16
#define OLIVE_BLK_MAX_GAPS   8

#define OLIVE_BLK_TYPE_NVME  1U
#define OLIVE_BLK_TYPE_USB   2U
#define OLIVE_BLK_TYPE_UFS   3U

#define OLIVE_FS_FAT32       1U

/* Partition classification kinds (everything except OLIVE_PART_OLIVE_DATA is protected) */
#define OLIVE_PART_EMPTY       0U
#define OLIVE_PART_ESP         1U
#define OLIVE_PART_LINUX_FS    2U
#define OLIVE_PART_LINUX_SWAP  3U
#define OLIVE_PART_LINUX_LVM   4U
#define OLIVE_PART_LUKS        5U
#define OLIVE_PART_WINDOWS     6U
#define OLIVE_PART_OLIVE_DATA  7U
#define OLIVE_PART_FAT32_DATA  8U
#define OLIVE_PART_UNKNOWN     9U

/* Write flags for OLIVE_STOR_OP_WRITE */
#define OLIVE_WRITE_CREATE   (1U << 0)
#define OLIVE_WRITE_TRUNC    (1U << 1)

/* SYS_STORAGE_CTL operations — Read-only (CAP_SYSINFO + RIGHT_READ) */
#define OLIVE_STOR_OP_LIST        1U  /* arg1 = OliveStorListReq* -> count or err */
#define OLIVE_STOR_OP_READ        2U  /* arg1 = OliveStorReadReq* -> bytes read or err */
#define OLIVE_STOR_OP_DISK_LAYOUT 3U  /* arg1 = OliveStorLayoutReq* -> 0 or err */
#define OLIVE_STOR_OP_STAT        4U  /* arg1 = OliveStorStatReq* -> 0 or err */

/* SYS_STORAGE_CTL operations — Mutating (STRICTLY CAP_SYSINFO + RIGHT_WRITE) */
#define OLIVE_STOR_OP_WRITE       10U /* arg1 = OliveStorWriteReq* -> bytes written or err */
#define OLIVE_STOR_OP_MKDIR       11U /* arg1 = OliveStorPathReq* -> 0 or err */
#define OLIVE_STOR_OP_UNLINK      12U /* arg1 = OliveStorPathReq* -> 0 or err */
#define OLIVE_STOR_OP_RENAME      13U /* arg1 = OliveStorRenameReq* -> 0 or err */
#define OLIVE_STOR_OP_SYNC        14U /* arg1 = OliveStorSyncReq* -> 0 or err */

#define OLIVE_STOR_OP_PART_CREATE 20U /* arg1 = OlivePartCreateReq* -> new part_idx or err */
#define OLIVE_STOR_OP_PART_DELETE 21U /* arg1 = OlivePartTargetReq* -> 0 or err */
#define OLIVE_STOR_OP_PART_FORMAT 22U /* arg1 = OlivePartFormatReq* -> 0 or err */
#define OLIVE_STOR_OP_INIT_GPT    23U /* arg1 = OliveInitGptReq* -> 0 or err */
#define OLIVE_STOR_OP_RESCAN      24U /* arg1 = OlivePartTargetReq* (dev_id only) -> vol_count */

typedef struct {
    u32 dev_id;
    u32 type;
    u32 sector_size;
    u32 read_only;
    u64 sector_count;
    u64 size_mb;
    u64 reads_ok;
    u64 bytes_read;
    u64 writes_ok;
    u64 bytes_written;
    u32 has_gpt;
    u32 has_linux;
    u32 has_esp;
    u32 esp_part_idx;
    char name[16];
    char model[48];
} OliveDiskInfo;

typedef struct {
    u32 vol_id;
    u32 dev_id;
    u32 part_idx;
    u32 fs_type;
    u32 read_only;
    u32 part_kind;
    u32 is_esp;
    u32 is_olive_data;
    u32 free_mb;
    u32 total_clusters;
    u32 free_clusters;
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
    u32  part_idx;      /* 1-based GPT partition number */
    u32  kind;          /* OLIVE_PART_* */
    u32  is_protected;  /* 1 for everything except OLIVE_PART_OLIVE_DATA */
    u32  mounted_vol;   /* 0xFFFFFFFF if not mounted */
    u64  first_lba;     /* in gpt_lba_size units */
    u64  last_lba;      /* inclusive */
    u64  size_mb;
    u8   type_guid[16];
    char name[36];
    char fs_hint[20];
} OlivePartEntry;

typedef struct {
    u64 first_lba;      /* 1 MiB aligned in gpt_lba_size units */
    u64 last_lba;       /* inclusive */
    u64 size_mb;
} OliveFreeGap;

typedef struct {
    u32  dev_id;
    u32  sector_size;
    u32  gpt_lba_size;
    u32  read_only;
    u64  sector_count;
    u64  size_mb;
    u32  has_gpt;
    u32  has_mbr;
    u32  gpt_valid;
    u32  is_blank;
    u32  has_linux;
    u32  has_esp;
    u32  esp_part_idx;
    u32  esp_has_systemd_boot;
    u32  esp_has_linux_boot;
    u32  esp_bootx64_is_non_olive;
    u32  part_count;
    u32  gap_count;
    u64  first_usable_lba;
    u64  last_usable_lba;
    char esp_bootloaders[96];
    OlivePartEntry parts[OLIVE_BLK_MAX_PARTS];
    OliveFreeGap   gaps[OLIVE_BLK_MAX_GAPS];
} OliveDiskLayout;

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

typedef struct {
    u32 dev_id;
    u32 pad;
    u64 layout_ptr;
} OliveStorLayoutReq;

typedef struct {
    u32 vol_id;
    u32 pad;
    u64 entry_ptr;
    char path[128];
} OliveStorStatReq;

typedef struct {
    u32 vol_id;
    u32 offset;
    u32 len;
    u32 flags;          /* OLIVE_WRITE_* */
    u64 buf_ptr;
    char path[128];
} OliveStorWriteReq;

typedef struct {
    u32 vol_id;
    u32 pad;
    char path[128];
} OliveStorPathReq;

typedef struct {
    u32 vol_id;
    u32 pad;
    char old_path[128];
    char new_path[128];
} OliveStorRenameReq;

typedef struct {
    u32 vol_id;         /* 0xFFFFFFFF = sync all volumes */
    u32 dev_id;         /* used when vol_id == 0xFFFFFFFF */
} OliveStorSyncReq;

typedef struct {
    u32 dev_id;
    u32 format_fat32;
    u64 start_lba;      /* in gpt_lba_size units */
    u64 size_mb;        /* 0 = fill gap from start_lba */
    char name[36];      /* GPT name (will be tagged Olive OS) */
    char label[12];     /* FAT32 label */
} OlivePartCreateReq;

typedef struct {
    u32 dev_id;
    u32 part_idx;       /* 1-based GPT index */
} OlivePartTargetReq;

typedef struct {
    u32 dev_id;
    u32 part_idx;       /* 1-based GPT index */
    char label[12];
} OlivePartFormatReq;

typedef struct {
    u32 dev_id;
    u32 esp_size_mb;    /* 0 = default 64 MiB */
    u32 data_size_mb;   /* 0 = remaining disk space */
    char data_label[12];
} OliveInitGptReq;
