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

#define RAMFS_TAG_RESP     0x8000U
#define RAMFS_TAG_DONE     0x8001U
#define RAMFS_TAG_ERR      0x80FFU

#define RAMFS_MAX_NAME     20
#define RAMFS_MAX_FILES    16
#define RAMFS_MAX_FILE_SZ  4096
