#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <olive/types.h>
#include "posix_sh.h"

/* Host ASan/UBSan test suite for Olive OS POSIX shell Tab autocomplete. */

typedef struct {
    bool used;
    char name[RAMFS_MAX_NAME];
    u32  size;
    u16  mode;
    u16  flags;
} MockFile;

static MockFile          g_fs[RAMFS_MAX_FILES];
static PosixShell        g_sh;
static PshCompleteResult g_res;
static PshBuf            g_list;

static i32 mock_fs_list(void *ctx, RamfsEntry *out, i32 max_e) {
    (void)ctx;
    i32 cnt = 0;
    for (u32 i = 0; i < RAMFS_MAX_FILES && cnt < max_e; i++) {
        if (!g_fs[i].used) continue;
        memset(&out[cnt], 0, sizeof(RamfsEntry));
        strncpy(out[cnt].name, g_fs[i].name, RAMFS_MAX_NAME - 1);
        out[cnt].size = g_fs[i].size;
        out[cnt].mode = g_fs[i].mode;
        out[cnt].flags = g_fs[i].flags;
        cnt++;
    }
    return cnt;
}

static i64 mock_fs_mkdir(void *ctx, const char *name) {
    (void)ctx;
    for (u32 i = 0; i < RAMFS_MAX_FILES; i++) {
        if (!g_fs[i].used) {
            g_fs[i].used = true;
            strncpy(g_fs[i].name, name, RAMFS_MAX_NAME - 1);
            g_fs[i].mode = 0755;
            g_fs[i].flags = RAMFS_FLAG_DIR;
            return OLIVE_OK;
        }
    }
    return -1;
}

static i64 mock_fs_write(void *ctx, const char *name, const char *data, usize len) {
    (void)ctx; (void)data;
    for (u32 i = 0; i < RAMFS_MAX_FILES; i++) {
        if (!g_fs[i].used) {
            g_fs[i].used = true;
            strncpy(g_fs[i].name, name, RAMFS_MAX_NAME - 1);
            g_fs[i].size = (u32)len;
            g_fs[i].mode = 0644;
            g_fs[i].flags = 0;
            return OLIVE_OK;
        }
    }
    return -1;
}

static i32 mock_stor_info(void *ctx, OliveStorageInfo *out) {
    (void)ctx;
    memset(out, 0, sizeof(*out));
    out->vol_count = 1;
    out->vols[0].vol_id = 0;
    out->vols[0].read_only = 1;
    return 1;
}

static i32 mock_stor_list(void *ctx, u32 vol_id, const char *path, OliveDirEntry *out, i32 max_e) {
    (void)ctx;
    if (vol_id != 0) return -1;
    i32 cnt = 0;
    if (strcmp(path, "/") == 0) {
        if (cnt < max_e) {
            memset(&out[cnt], 0, sizeof(OliveDirEntry));
            strcpy(out[cnt].name, "EFI");
            out[cnt].is_dir = 1;
            cnt++;
        }
        if (cnt < max_e) {
            memset(&out[cnt], 0, sizeof(OliveDirEntry));
            strcpy(out[cnt].name, "README.TXT");
            out[cnt].size = 128;
            cnt++;
        }
    } else if (psh_strcasecmp(path, "/EFI") == 0) {
        if (cnt < max_e) {
            memset(&out[cnt], 0, sizeof(OliveDirEntry));
            strcpy(out[cnt].name, "OLIVE");
            out[cnt].is_dir = 1;
            cnt++;
        }
    } else if (psh_strcasecmp(path, "/EFI/OLIVE") == 0) {
        if (cnt < max_e) {
            memset(&out[cnt], 0, sizeof(OliveDirEntry));
            strcpy(out[cnt].name, "KERNEL.ELF");
            out[cnt].size = 1024;
            cnt++;
        }
    }
    return cnt;
}

static const char *const k_test_native_cmds[] = {
    "gpu", "gpubench", "acpi", "wifi", "open", "kill", "echo", NULL
};

static bool test_native_complete(void *ctx, const char *cmd, int arg_idx,
                                 const char *prev_arg, const char *prefix,
                                 void (*add_item)(void *add_ctx, const char *text, bool is_dir, bool add_space),
                                 void *add_ctx) {
    (void)ctx; (void)prev_arg;
    size_t plen = strlen(prefix);
    if (strcmp(cmd, "open") == 0 && arg_idx == 1) {
        static const char *const apps[] = { "browser", "calc", "terminal", NULL };
        for (int i = 0; apps[i]; i++) {
            if (plen == 0 || strncmp(apps[i], prefix, plen) == 0) add_item(add_ctx, apps[i], false, true);
        }
        return true;
    }
    if (strcmp(cmd, "acpi") == 0 && arg_idx == 1) {
        static const char *const subs[] = { "battery", "batdebug", "info", "tables", NULL };
        for (int i = 0; subs[i]; i++) {
            if (plen == 0 || strncmp(subs[i], prefix, plen) == 0) add_item(add_ctx, subs[i], false, true);
        }
        return true;
    }
    if (strcmp(cmd, "wifi") == 0 && arg_idx == 1) {
        static const char *const subs[] = { "scan", "connect", "disconnect", "status", NULL };
        for (int i = 0; subs[i]; i++) {
            if (plen == 0 || strncmp(subs[i], prefix, plen) == 0) add_item(add_ctx, subs[i], false, true);
        }
        return true;
    }
    return false;
}

static void setup_shell(void) {
    memset(g_fs, 0, sizeof(g_fs));
    (void)mock_fs_mkdir(NULL, "home");
    (void)mock_fs_mkdir(NULL, "tmp");
    (void)mock_fs_mkdir(NULL, "etc");
    (void)mock_fs_mkdir(NULL, "etc/man");
    (void)mock_fs_write(NULL, "home/demo.sh", "echo ok\n", 8);
    (void)mock_fs_write(NULL, "home/.hidden", "secret\n", 7);
    (void)mock_fs_write(NULL, "tmp/hello", "elf\n", 4);
    (void)mock_fs_write(NULL, "etc/man/custompage", ".TH\n", 4);

    PosixShOps ops;
    memset(&ops, 0, sizeof(ops));
    ops.fs_list = mock_fs_list;
    ops.fs_write = mock_fs_write;
    ops.fs_mkdir = mock_fs_mkdir;
    ops.stor_info = mock_stor_info;
    ops.stor_list = mock_stor_list;
    ops.native_cmds = k_test_native_cmds;
    ops.native_complete = test_native_complete;
    psh_init(&g_sh, &ops);
    (void)psh_func_set(&g_sh, "myfn", "echo hi");
    (void)psh_alias_set(&g_sh, "ll", "ls -la");
}

static PshCompAction run_tab(char *buf, size_t cap, size_t *cursor_inout) {
    size_t len = strlen(buf);
    size_t cur = cursor_inout ? *cursor_inout : len;
    psh_complete(&g_sh, buf, cur, &g_res);
    PshCompAction act = psh_complete_apply(&g_res, buf, cap, &len, &cur);
    if (cursor_inout) *cursor_inout = cur;
    return act;
}

static void expect_tab(const char *initial, PshCompAction want_act, const char *want_buf) {
    char buf[256];
    memset(buf, 0, sizeof(buf));
    strncpy(buf, initial, sizeof(buf) - 1);
    PshCompAction act = run_tab(buf, sizeof(buf), NULL);
    if (act != want_act || strcmp(buf, want_buf) != 0) {
        fprintf(stderr, "FAIL: input=\"%s\" -> act=%d buf=\"%s\" (want act=%d buf=\"%s\", total=%u count=%u common=\"%s\")\n",
                initial, (int)act, buf, (int)want_act, want_buf, g_res.total, g_res.count, g_res.common);
        exit(1);
    }
}

int main(void) {
    setup_shell();

    /* 1. Command completion: unique, LCP, multi-match, keywords, aliases, funcs, native, dedup */
    expect_tab("ech", PSH_COMP_UNIQUE, "echo ");
    assert(g_res.total == 1); /* echo deduplicated across builtins & native_cmds */
    expect_tab("gp", PSH_COMP_EXTENDED, "gpu");
    expect_tab("gpu", PSH_COMP_LIST, "gpu");
    assert(g_res.count == 2 && strcmp(g_res.items[0].text, "gpu") == 0 && strcmp(g_res.items[1].text, "gpubench") == 0);
    expect_tab("gpub", PSH_COMP_UNIQUE, "gpubench ");
    expect_tab("whi", PSH_COMP_LIST, "whi"); /* while + which already at LCP */
    expect_tab("whil", PSH_COMP_UNIQUE, "while ");
    expect_tab("myf", PSH_COMP_UNIQUE, "myfn ");
    expect_tab("tes", PSH_COMP_UNIQUE, "test ");
    expect_tab("ll", PSH_COMP_UNIQUE, "ll ");

    /* Empty line lists commands */
    expect_tab("", PSH_COMP_LIST, "");
    assert(g_res.count > 10);

    /* Compound command positions */
    expect_tab("ls | gr", PSH_COMP_UNIQUE, "ls | grep ");
    expect_tab("true && ec", PSH_COMP_UNIQUE, "true && echo ");
    expect_tab("pwd; gpub", PSH_COMP_UNIQUE, "pwd; gpubench ");
    expect_tab("if [ -f /a ]; then ec", PSH_COMP_UNIQUE, "if [ -f /a ]; then echo ");
    expect_tab("TZ=Asia/Tokyo da", PSH_COMP_UNIQUE, "TZ=Asia/Tokyo date ");
    expect_tab("which gr", PSH_COMP_UNIQUE, "which grep ");
    expect_tab("time gpub", PSH_COMP_UNIQUE, "time gpubench ");

    /* 2. VFS paths, relative cwd, ~, hidden files, cd dirs-only, redirections, exec paths */
    expect_tab("cat /ho", PSH_COMP_UNIQUE, "cat /home/");
    expect_tab("cat /home/de", PSH_COMP_UNIQUE, "cat /home/demo.sh ");
    expect_tab("cat ~", PSH_COMP_UNIQUE, "cat ~/");
    expect_tab("cat ~/de", PSH_COMP_UNIQUE, "cat ~/demo.sh ");
    expect_tab("cat /home/", PSH_COMP_UNIQUE, "cat /home/demo.sh "); /* .hidden skipped */
    expect_tab("cat /home/.", PSH_COMP_UNIQUE, "cat /home/.hidden "); /* .hidden shown */
    expect_tab("cd /ho", PSH_COMP_UNIQUE, "cd /home/");
    expect_tab("cd /home/de", PSH_COMP_NONE, "cd /home/de"); /* file excluded by dirs_only */
    expect_tab("rmdir /home/de", PSH_COMP_NONE, "rmdir /home/de");
    expect_tab("echo hi > /tm", PSH_COMP_UNIQUE, "echo hi > /tmp/");
    expect_tab("echo hi >/tm", PSH_COMP_UNIQUE, "echo hi >/tmp/");
    expect_tab("/tmp/hel", PSH_COMP_UNIQUE, "/tmp/hello ");

    /* Relative cwd */
    strcpy(g_sh.cwd, "/home");
    expect_tab("cat de", PSH_COMP_UNIQUE, "cat demo.sh ");
    strcpy(g_sh.cwd, "/");

    /* 3. Mounted FAT32 /mnt/ paths (case-insensitive) */
    expect_tab("ls /mn", PSH_COMP_UNIQUE, "ls /mnt/");
    expect_tab("ls /mnt/v", PSH_COMP_UNIQUE, "ls /mnt/vol0/");
    expect_tab("ls /mnt/vol0/efi/ol", PSH_COMP_UNIQUE, "ls /mnt/vol0/efi/OLIVE/");
    expect_tab("cat /mnt/vol0/efi/olive/ker", PSH_COMP_UNIQUE, "cat /mnt/vol0/efi/olive/KERNEL.ELF ");

    /* 4. Variables ($VAR / ${VAR}, unset, export) */
    expect_tab("echo $HO", PSH_COMP_LIST, "echo $HO"); /* HOME + HOSTNAME already at LCP */
    assert(g_res.count == 2);
    expect_tab("echo $HOM", PSH_COMP_UNIQUE, "echo $HOME ");
    expect_tab("echo ${HOM", PSH_COMP_UNIQUE, "echo ${HOME}");
    expect_tab("unset HOM", PSH_COMP_UNIQUE, "unset HOME ");
    expect_tab("export US", PSH_COMP_UNIQUE, "export USER ");

    /* 5. Builtin & host subcommand specializations */
    expect_tab("timedatectl se", PSH_COMP_EXTENDED, "timedatectl set-time");
    expect_tab("timedatectl set-timezone asia/j", PSH_COMP_UNIQUE, "timedatectl set-timezone Asia/Jerusalem ");
    expect_tab("TZ=Asia/Je", PSH_COMP_UNIQUE, "TZ=Asia/Jerusalem ");
    expect_tab("man gr", PSH_COMP_UNIQUE, "man grep ");
    expect_tab("man 1 aw", PSH_COMP_UNIQUE, "man 1 awk ");
    expect_tab("man customp", PSH_COMP_UNIQUE, "man custompage ");
    expect_tab("unalias l", PSH_COMP_LIST, "unalias l");
    expect_tab("unalias ll", PSH_COMP_UNIQUE, "unalias ll ");
    expect_tab("open br", PSH_COMP_UNIQUE, "open browser ");
    expect_tab("acpi ba", PSH_COMP_EXTENDED, "acpi bat");
    expect_tab("acpi batt", PSH_COMP_UNIQUE, "acpi battery ");
    expect_tab("wifi sc", PSH_COMP_UNIQUE, "wifi scan ");

    /* 6. Security: never autocomplete in wifi connect password slot */
    expect_tab("wifi connect MyNet ", PSH_COMP_NONE, "wifi connect MyNet ");
    expect_tab("wifi connect MyNet s", PSH_COMP_NONE, "wifi connect MyNet s");

    /* 7. Mid-line cursor splicing without double spaces */
    {
        char buf[64] = "ech hello";
        size_t cur = 3;
        PshCompAction act = run_tab(buf, sizeof(buf), &cur);
        assert(act == PSH_COMP_UNIQUE);
        assert(strcmp(buf, "echo hello") == 0);
        assert(cur == 4);
    }

    /* 8. Edge cases: no matches, near-full buffer, multi-column formatting */
    expect_tab("zzzznonexistent", PSH_COMP_NONE, "zzzznonexistent");
    {
        char tiny[8] = "gpub";
        size_t cur = 4;
        PshCompAction act = run_tab(tiny, sizeof(tiny), &cur);
        assert(act == PSH_COMP_UNIQUE);
        assert(strlen(tiny) < sizeof(tiny));
        assert(tiny[sizeof(tiny) - 1] == 0);
    }
    {
        char line[32] = "gpu";
        (void)run_tab(line, sizeof(line), NULL);
        psh_complete_format_list(&g_res, 40, &g_list);
        assert(strstr(g_list.data, "gpu") != NULL);
        assert(strstr(g_list.data, "gpubench") != NULL);
    }
    {
        char line[32] = "cat /";
        (void)run_tab(line, sizeof(line), NULL);
        psh_complete_format_list(&g_res, 60, &g_list);
        assert(strstr(g_list.data, "home/") != NULL);
        assert(strstr(g_list.data, "mnt/") != NULL);
    }

    printf("[SHELL-TEST] All POSIX shell autocomplete tests PASSED\n");
    return 0;
}
