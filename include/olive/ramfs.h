#pragma once

#include <olive/types.h>

/* Well-known handle slot for the Ring 3 RAMFS service channel */
#define INIT_CAP_RAMFS 3

/* Channel message tags (client <-> ramfs server) */
#define RAMFS_OP_LIST      1
#define RAMFS_OP_READ      2
#define RAMFS_OP_WRITE     3
#define RAMFS_OP_REMOVE    4
#define RAMFS_OP_APPEND    5
#define RAMFS_OP_LIST_EX   6
#define RAMFS_OP_MKDIR      7
#define RAMFS_OP_CHMOD      8
#define RAMFS_OP_TOUCH      9
#define RAMFS_OP_WRITE_MODE 10
#define RAMFS_OP_SET_BROKER 11

#define RAMFS_MAKE_TAG(op, caller) (((u64)(u32)(caller) << 32) | (u64)(u32)(op))
#define RAMFS_TAG_OP(tag)          ((u32)((tag) & 0xFFFFFFFFULL))
#define RAMFS_TAG_CALLER(tag)      ((u32)((tag) >> 32))

#define RAMFS_CALLER_APP_BASE      0x10000U
#define RAMFS_CALLER_APP_LIMIT     0x20000U
#define RAMFS_CALLER_APP(app_id)   (RAMFS_CALLER_APP_BASE + (u32)(app_id))

#define RAMFS_TAG_RESP     0x8000U
#define RAMFS_TAG_DONE     0x8001U
#define RAMFS_TAG_ERR      0x80FFU

#define RAMFS_FLAG_DIR     (1U << 0)

#define RAMFS_MAX_NAME     48
#define RAMFS_MAX_FILES    64
#define RAMFS_MAX_FILE_SZ  8192

typedef struct {
    char name[RAMFS_MAX_NAME];
    u32  size;
    u16  mode;
    u16  flags;
    u64  mtime_s;
} RamfsEntry;

_Static_assert(sizeof(RamfsEntry) == 64, "RamfsEntry must be 64 bytes");
