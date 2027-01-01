#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <olive/types.h>
#include <olive/time_tz.h>
#include "fat32.h"
#include "mm/heap.h"

void *kmalloc(usize size) { return malloc(size ? size : 1); }
void *kzalloc(usize size) { return calloc(1, size ? size : 1); }
void  kfree(void *ptr)    { free(ptr); }

u64 timer_wall_unix_sec(void) { return 1767000000ULL; }
void timer_get_time_info(OliveTimeInfo *out) {
    if (!out) return;
    olive_tz_zero(out, sizeof(*out));
    olive_tz_resolve("UTC", out);
    out->unix_sec = 1767000000ULL;
    out->wall_valid = 1U;
}

typedef struct {
    const u8 *data;
    usize size;
} MemDisk;

static bool mem_read(void *ctx, u64 lba, u32 count, void *buf) {
    MemDisk *md = (MemDisk *)ctx;
    if (count > 256) return false;
    u64 off = lba * 512ULL;
    u64 len = (u64)count * 512ULL;
    if (off > md->size || len > md->size - off) return false;
    memcpy(buf, md->data + off, (usize)len);
    return true;
}

bool blk_read_bytes(BlkDevice *dev, u64 byte_off, void *buf, usize len) {
    MemDisk *md = (MemDisk *)dev->ctx;
    if (byte_off > md->size || len > md->size - byte_off) return false;
    memcpy(buf, md->data + byte_off, len);
    return true;
}

bool blk_write_bytes(BlkDevice *dev, u64 byte_off, const void *buf, usize len) {
    (void)dev; (void)byte_off; (void)buf; (void)len;
    return false;
}

bool blk_flush(BlkDevice *dev) {
    (void)dev;
    return true;
}

i32 blk_register_volume_ex(BlkDevice *dev, u32 part_idx, u32 fs_type,
                           u32 part_kind, bool is_esp, bool is_olive_data,
                           bool read_only, u64 start_byte, u64 size_bytes,
                           const char *label, void *fs_ctx) {
    (void)dev; (void)part_idx; (void)fs_type; (void)part_kind;
    (void)is_esp; (void)is_olive_data; (void)read_only;
    (void)start_byte; (void)size_bytes; (void)label; (void)fs_ctx;
    return 0;
}

i32 blk_register_volume(BlkDevice *dev, u32 part_idx, u32 fs_type,
                        u64 start_byte, u64 size_bytes, const char *label,
                        void *fs_ctx) {
    return blk_register_volume_ex(dev, part_idx, fs_type, 0, false, false, true,
                                  start_byte, size_bytes, label, fs_ctx);
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    if (size < 512) return 0;
    MemDisk md = { .data = data, .size = size };
    BlkDevice dev;
    memset(&dev, 0, sizeof(dev));
    dev.sector_size = 512;
    dev.sector_count = size / 512;
    dev.read_only = true;
    dev.ctx = &md;
    dev.read_fn = mem_read;

    Fat32Vol vol;
    memset(&vol, 0, sizeof(vol));
    if (!fat32_mount_ctx(&dev, 0, size, &vol)) return 0;

    OliveDirEntry ents[16];
    i64 n = fat32_list_dir(&vol, "/", ents, 16);
    if (n > 0) {
        u8 buf[512];
        for (i64 i = 0; i < n && i < 4; i++) {
            char path[128];
            path[0] = '/';
            size_t nl = strlen(ents[i].name);
            if (nl > sizeof(path) - 2) nl = sizeof(path) - 2;
            memcpy(path + 1, ents[i].name, nl);
            path[1 + nl] = 0;
            if (ents[i].is_dir) {
                OliveDirEntry sub[8];
                (void)fat32_list_dir(&vol, path, sub, 8);
            } else {
                (void)fat32_read_file(&vol, path, 0, buf, sizeof(buf));
            }
        }
    }
    return 0;
}
