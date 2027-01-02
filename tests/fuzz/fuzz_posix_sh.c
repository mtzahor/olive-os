#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <olive/types.h>
#include "posix_sh.h"

/* In-memory mock RAMFS so fuzzing exercises real POSIX VFS operations safely */
typedef struct {
    bool used;
    char name[RAMFS_MAX_NAME];
    u32  size;
    u16  mode;
    u16  flags;
    u64  mtime_s;
    u8   data[1024];
} MockFile;

static MockFile   g_fs[RAMFS_MAX_FILES];
static PosixShell g_sh;

static i32 mock_fs_list(void *ctx, RamfsEntry *out, i32 max_e) {
    (void)ctx;
    i32 cnt = 0;
    for (u32 i = 0; i < RAMFS_MAX_FILES && cnt < max_e; i++) {
        if (!g_fs[i].used) continue;
        memset(&out[cnt], 0, sizeof(RamfsEntry));
        memcpy(out[cnt].name, g_fs[i].name, RAMFS_MAX_NAME);
        out[cnt].name[RAMFS_MAX_NAME - 1] = 0;
        out[cnt].size = g_fs[i].size;
        out[cnt].mode = g_fs[i].mode;
        out[cnt].flags = g_fs[i].flags;
        out[cnt].mtime_s = g_fs[i].mtime_s;
        cnt++;
    }
    return cnt;
}

static i64 mock_fs_read(void *ctx, const char *name, char *out, usize cap) {
    (void)ctx;
    if (!name || !out || cap == 0) return -1;
    for (u32 i = 0; i < RAMFS_MAX_FILES; i++) {
        if (g_fs[i].used && strcmp(g_fs[i].name, name) == 0) {
            if (g_fs[i].flags & RAMFS_FLAG_DIR) return -1;
            usize n = g_fs[i].size;
            if (n >= cap) n = cap - 1;
            memcpy(out, g_fs[i].data, n);
            out[n] = 0;
            return (i64)n;
        }
    }
    return -1;
}

static i64 mock_fs_write(void *ctx, const char *name, const char *data, usize len) {
    (void)ctx;
    if (!name || !name[0] || strlen(name) >= RAMFS_MAX_NAME) return -1;
    i32 slot = -1;
    for (u32 i = 0; i < RAMFS_MAX_FILES; i++) {
        if (g_fs[i].used && strcmp(g_fs[i].name, name) == 0) {
            if (g_fs[i].flags & RAMFS_FLAG_DIR) return -1;
            slot = (i32)i;
            break;
        }
        if (!g_fs[i].used && slot < 0) slot = (i32)i;
    }
    if (slot < 0) return -1;
    g_fs[slot].used = true;
    strncpy(g_fs[slot].name, name, RAMFS_MAX_NAME - 1);
    g_fs[slot].name[RAMFS_MAX_NAME - 1] = 0;
    if (len > sizeof(g_fs[slot].data)) len = sizeof(g_fs[slot].data);
    if (len > 0 && data) memcpy(g_fs[slot].data, data, len);
    g_fs[slot].size = (u32)len;
    g_fs[slot].mode = 0644;
    g_fs[slot].flags = 0;
    return OLIVE_OK;
}

static i64 mock_fs_rm(void *ctx, const char *name) {
    (void)ctx;
    for (u32 i = 0; i < RAMFS_MAX_FILES; i++) {
        if (g_fs[i].used && strcmp(g_fs[i].name, name) == 0) {
            memset(&g_fs[i], 0, sizeof(g_fs[i]));
            return OLIVE_OK;
        }
    }
    return -1;
}

static i64 mock_fs_mkdir(void *ctx, const char *name) {
    (void)ctx;
    if (!name || !name[0] || strlen(name) >= RAMFS_MAX_NAME) return -1;
    for (u32 i = 0; i < RAMFS_MAX_FILES; i++) {
        if (g_fs[i].used && strcmp(g_fs[i].name, name) == 0) return -1;
    }
    for (u32 i = 0; i < RAMFS_MAX_FILES; i++) {
        if (!g_fs[i].used) {
            g_fs[i].used = true;
            strncpy(g_fs[i].name, name, RAMFS_MAX_NAME - 1);
            g_fs[i].name[RAMFS_MAX_NAME - 1] = 0;
            g_fs[i].size = 0;
            g_fs[i].mode = 0755;
            g_fs[i].flags = RAMFS_FLAG_DIR;
            return OLIVE_OK;
        }
    }
    return -1;
}

static i64 mock_fs_chmod(void *ctx, const char *name, u16 mode) {
    (void)ctx;
    for (u32 i = 0; i < RAMFS_MAX_FILES; i++) {
        if (g_fs[i].used && strcmp(g_fs[i].name, name) == 0) {
            g_fs[i].mode = (u16)(mode & 07777U);
            return OLIVE_OK;
        }
    }
    return -1;
}

static bool mock_sysinfo(void *ctx, OliveSysInfo *out) {
    (void)ctx;
    memset(out, 0, sizeof(*out));
    out->cpu_count = 4;
    out->total_mem_bytes = 512ULL * 1024ULL * 1024ULL;
    out->free_mem_bytes = 384ULL * 1024ULL * 1024ULL;
    return true;
}

static u64 mock_time(void *ctx) { (void)ctx; return 123456789000ULL; }
static void mock_noop_sleep(void *ctx, u64 ms) { (void)ctx; (void)ms; }
static void mock_noop_pwr(void *ctx, u32 act) { (void)ctx; (void)act; }
static void mock_noop_write(void *ctx, const char *d, usize n, bool e) { (void)ctx; (void)d; (void)n; (void)e; }
static u32 mock_pid(void *ctx) { (void)ctx; return 42; }

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    if (size == 0 || size > 1024) return 0;

    memset(g_fs, 0, sizeof(g_fs));
    (void)mock_fs_mkdir(NULL, "etc");
    (void)mock_fs_mkdir(NULL, "home");
    (void)mock_fs_mkdir(NULL, "tmp");
    (void)mock_fs_write(NULL, "etc/hostname", "olive\n", 6);
    (void)mock_fs_write(NULL, "a.txt", "alpha\nbeta\ngamma\n", 17);

    PosixShOps ops;
    memset(&ops, 0, sizeof(ops));
    ops.write_out = mock_noop_write;
    ops.fs_list = mock_fs_list;
    ops.fs_read = mock_fs_read;
    ops.fs_write = mock_fs_write;
    ops.fs_remove = mock_fs_rm;
    ops.fs_mkdir = mock_fs_mkdir;
    ops.fs_chmod = mock_fs_chmod;
    ops.get_sysinfo = mock_sysinfo;
    ops.get_time_ns = mock_time;
    ops.sleep_ms = mock_noop_sleep;
    ops.power_action = mock_noop_pwr;
    ops.get_pid = mock_pid;
    psh_init(&g_sh, &ops);

    char script[1025];
    size_t n = 0;
    for (size_t i = 0; i < size && n < sizeof(script) - 1; i++) {
        uint8_t b = data[i];
        if (b == 0) continue;
        script[n++] = (char)b;
    }
    script[n] = 0;

    (void)psh_exec(&g_sh, script);
    if (g_sh.top_out.len >= PSH_IO_CAP || g_sh.top_err.len >= PSH_IO_CAP) abort();
    if (g_sh.top_out.data[g_sh.top_out.len] != 0) abort();
    if (g_sh.top_err.data[g_sh.top_err.len] != 0) abort();

    static PshCompleteResult s_comp;
    static PshBuf s_list;
    char cbuf[1025];
    size_t clen = n;
    size_t ccur = n;
    memcpy(cbuf, script, n + 1);
    psh_complete(&g_sh, cbuf, ccur, &s_comp);
    if (s_comp.count > PSH_COMP_MAX || s_comp.replace_start > s_comp.replace_end || s_comp.replace_end > ccur) abort();
    (void)psh_complete_apply(&s_comp, cbuf, sizeof(cbuf), &clen, &ccur);
    if (clen >= sizeof(cbuf) || cbuf[clen] != 0 || ccur > clen) abort();
    psh_complete_format_list(&s_comp, 76, &s_list);
    if (s_list.len >= PSH_IO_CAP || s_list.data[s_list.len] != 0) abort();

    clen = n;
    ccur = n / 2;
    memcpy(cbuf, script, n + 1);
    psh_complete(&g_sh, cbuf, ccur, &s_comp);
    if (s_comp.count > PSH_COMP_MAX || s_comp.replace_start > s_comp.replace_end || s_comp.replace_end > ccur) abort();
    (void)psh_complete_apply(&s_comp, cbuf, sizeof(cbuf), &clen, &ccur);
    if (clen >= sizeof(cbuf) || cbuf[clen] != 0 || ccur > clen) abort();
    return 0;
}
