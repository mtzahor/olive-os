#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <olive/types.h>
#include "posix_sh.h"
#include "vi_editor.h"
#include "man_pages.h"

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
static ViEditor   g_vi;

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
            usize n = g_fs[i].size < cap - 1 ? g_fs[i].size : cap - 1;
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
        if (g_fs[i].used && strcmp(g_fs[i].name, name) == 0) { slot = (i32)i; break; }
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
        if (!g_fs[i].used) {
            g_fs[i].used = true;
            strncpy(g_fs[i].name, name, RAMFS_MAX_NAME - 1);
            g_fs[i].flags = RAMFS_FLAG_DIR;
            g_fs[i].mode = 0755;
            return OLIVE_OK;
        }
    }
    return -1;
}

static void check_vi_invariants(const ViEditor *ed) {
    if (ed->line_count < 1 || ed->line_count > VI_MAX_LINES) abort();
    if (ed->cur_row < 0 || ed->cur_row >= ed->line_count) abort();
    if (ed->cur_col < 0 || ed->cur_col >= VI_MAX_LINE_LEN) abort();
    if (ed->yank_count < 0 || ed->yank_count > VI_YANK_MAX) abort();
    if (ed->undo_cnt < 0 || ed->undo_cnt > VI_UNDO_MAX) abort();
    for (i32 i = 0; i < ed->line_count; i++) {
        if (ed->lines[i][VI_MAX_LINE_LEN - 1] != 0) abort();
    }
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    if (size < 2 || size > 1024) return 0;

    memset(g_fs, 0, sizeof(g_fs));
    (void)mock_fs_mkdir(NULL, "tmp");
    (void)mock_fs_write(NULL, "tmp/doc.txt", "first line\nsecond line (olive)\nthird line\n", 42);

    PosixShOps ops;
    memset(&ops, 0, sizeof(ops));
    ops.fs_list = mock_fs_list;
    ops.fs_read = mock_fs_read;
    ops.fs_write = mock_fs_write;
    ops.fs_remove = mock_fs_rm;
    ops.fs_mkdir = mock_fs_mkdir;
    psh_init(&g_sh, &ops);

    PshBuf out, err;
    psh_buf_reset(&out);
    psh_buf_reset(&err);

    if (data[0] & 1) {
        /* Fuzz roff-lite renderer and man lookup */
        man_render_roff((const char *)(data + 1), size - 1, &out);
        if (out.len >= PSH_IO_CAP || out.data[out.len] != 0) abort();

        char topic[32];
        size_t tn = (size - 1) < 31 ? (size - 1) : 31;
        size_t p = 0;
        for (size_t i = 0; i < tn; i++) {
            uint8_t b = data[1 + i];
            if (b >= 0x20 && b < 0x7F && b != ' ') topic[p++] = (char)b;
        }
        topic[p] = 0;
        if (p > 0) {
            char *av1[2] = { (char *)"man", topic };
            char *av2[2] = { (char *)"apropos", topic };
            char *av3[2] = { (char *)"whatis", topic };
            psh_buf_reset(&out); psh_buf_reset(&err);
            (void)man_cmd_man(&g_sh, 2, av1, &out, &err);
            psh_buf_reset(&out); psh_buf_reset(&err);
            (void)man_cmd_apropos(&g_sh, 2, av2, &out, &err);
            psh_buf_reset(&out); psh_buf_reset(&err);
            (void)man_cmd_whatis(&g_sh, 2, av3, &out, &err);
        }
    } else {
        /* Fuzz interactive modal vi keystrokes + Ex commands */
        vi_init(&g_vi, &g_sh, false);
        (void)vi_open(&g_vi, "/tmp/doc.txt");
        for (size_t i = 1; i < size; i++) {
            uint8_t b = data[i];
            u32 key = b;
            u32 mods = 0;
            if (b == 0x01) key = OLIVE_KEY_UP;
            else if (b == 0x02) key = OLIVE_KEY_DOWN;
            else if (b == 0x03) key = OLIVE_KEY_LEFT;
            else if (b == 0x04) key = OLIVE_KEY_RIGHT;
            else if (b == 0x05) key = OLIVE_KEY_HOME;
            else if (b == 0x06) key = OLIVE_KEY_END;
            else if (b == 0x07) key = OLIVE_KEY_DELETE;
            else if (b == 0x08) key = OLIVE_KEY_ESC;
            else if (b == 0x0E) { key = 'f'; mods = OLIVE_MOD_CTRL; }
            else if (b == 0x0F) { key = 'b'; mods = OLIVE_MOD_CTRL; }
            else if (b == 0x10) { key = 'g'; mods = OLIVE_MOD_CTRL; }
            vi_handle_key(&g_vi, key, mods);
            check_vi_invariants(&g_vi);
            if (g_vi.quit_requested) break;
        }
    }
    return 0;
}
