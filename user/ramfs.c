#include "olive.h"
#include <olive/ramfs.h>

typedef struct {
    bool used;
    char name[RAMFS_MAX_NAME];
    u32  size;
    u16  mode;
    u16  flags;
    u64  mtime_s;
    u8   data[RAMFS_MAX_FILE_SZ];
} RamFile;

static RamFile g_files[RAMFS_MAX_FILES];

static u64 now_sec(void) {
    return sys_get_time_ns() / 1000000000ULL;
}

static void zero_bytes(void *p, usize n) {
    volatile u8 *b = (volatile u8 *)p;
    while (n--) *b++ = 0;
}

static void copy_bytes(void *dst, const void *src, usize n) {
    u8 *d = (u8 *)dst;
    const u8 *s = (const u8 *)src;
    while (n--) *d++ = *s++;
}

static usize normalize_path(const u8 *src, usize src_len, char *out, usize out_cap) {
    usize i = 0;
    while (i < src_len && src[i] == '/') i++;
    usize n = 0;
    while (i < src_len && n + 1 < out_cap) {
        out[n++] = (char)src[i++];
    }
    out[n] = 0;
    return n;
}

static RamFile *find_file(const char *name) {
    while (*name == '/') name++;
    for (u32 i = 0; i < RAMFS_MAX_FILES; i++) {
        if (g_files[i].used && u_strcmp(g_files[i].name, name) == 0) {
            return &g_files[i];
        }
    }
    return NULL;
}

static RamFile *alloc_slot(const char *name, u16 mode, u16 flags) {
    for (u32 i = 0; i < RAMFS_MAX_FILES; i++) {
        if (g_files[i].used) continue;
        zero_bytes(&g_files[i], sizeof(g_files[i]));
        g_files[i].used = true;
        usize nlen = u_strlen(name);
        if (nlen >= RAMFS_MAX_NAME) nlen = RAMFS_MAX_NAME - 1;
        copy_bytes(g_files[i].name, name, nlen);
        g_files[i].name[nlen] = 0;
        g_files[i].mode = mode;
        g_files[i].flags = flags;
        g_files[i].mtime_s = now_sec();
        return &g_files[i];
    }
    return NULL;
}

static void seed_dir(const char *name, u16 mode) {
    if (find_file(name)) return;
    (void)alloc_slot(name, mode, RAMFS_FLAG_DIR);
}

static void seed_file_mode(const char *name, const char *content, u16 mode) {
    RamFile *f = find_file(name);
    if (!f) f = alloc_slot(name, mode, 0);
    if (!f) return;
    usize clen = u_strlen(content);
    if (clen > RAMFS_MAX_FILE_SZ) clen = RAMFS_MAX_FILE_SZ;
    copy_bytes(f->data, content, clen);
    f->size = (u32)clen;
    f->mode = mode;
    f->flags = 0;
    f->mtime_s = now_sec();
}

static void send_simple(u64 tag, const void *data, u32 len) {
    OliveMsg resp;
    zero_bytes(&resp, sizeof(resp));
    resp.tag = tag;
    if (len > OLIVE_MSG_MAX_DATA) len = OLIVE_MSG_MAX_DATA;
    resp.data_len = len;
    if (len > 0) copy_bytes(resp.data, data, len);
    for (u32 tries = 0; tries < 200000U; tries++) {
        i64 rc = sys_chan_send(INIT_CAP_RAMFS, &resp);
        if (rc != OLIVE_ERR_FULL) break;
        sys_yield();
    }
}

static void handle_list(void) {
    for (u32 i = 0; i < RAMFS_MAX_FILES; i++) {
        if (!g_files[i].used || (g_files[i].flags & RAMFS_FLAG_DIR)) continue;
        char line[OLIVE_MSG_MAX_DATA];
        usize p = 0;
        const char *hdr = "  ";
        while (*hdr && p < OLIVE_MSG_MAX_DATA) line[p++] = *hdr++;
        for (usize j = 0; g_files[i].name[j] && p < 34; j++) line[p++] = g_files[i].name[j];
        do { line[p++] = ' '; } while (p < 28 && p < OLIVE_MSG_MAX_DATA);
        u32 sz = g_files[i].size;
        char tmp[16];
        int t = 0;
        if (sz == 0) tmp[t++] = '0';
        else while (sz > 0) { tmp[t++] = (char)('0' + (sz % 10)); sz /= 10; }
        while (t > 0 && p + 3 < OLIVE_MSG_MAX_DATA) line[p++] = tmp[--t];
        const char *sfx = " B\n";
        while (*sfx && p < OLIVE_MSG_MAX_DATA) line[p++] = *sfx++;
        send_simple(RAMFS_TAG_RESP, line, (u32)p);
    }
    send_simple(RAMFS_TAG_DONE, NULL, 0);
}

static void handle_list_ex(void) {
    for (u32 i = 0; i < RAMFS_MAX_FILES; i++) {
        if (!g_files[i].used) continue;
        RamfsEntry ent;
        zero_bytes(&ent, sizeof(ent));
        usize nlen = u_strlen(g_files[i].name);
        if (nlen >= RAMFS_MAX_NAME) nlen = RAMFS_MAX_NAME - 1;
        copy_bytes(ent.name, g_files[i].name, nlen);
        ent.size = g_files[i].size;
        ent.mode = g_files[i].mode;
        ent.flags = g_files[i].flags;
        ent.mtime_s = g_files[i].mtime_s;
        send_simple(RAMFS_TAG_RESP, &ent, (u32)sizeof(ent));
    }
    send_simple(RAMFS_TAG_DONE, NULL, 0);
}

static void handle_read(const OliveMsg *req) {
    if (req->data_len == 0 || req->data_len >= RAMFS_MAX_NAME) {
        send_simple(RAMFS_TAG_ERR, "bad name", 8);
        return;
    }
    char name[RAMFS_MAX_NAME];
    usize nlen = normalize_path(req->data, req->data_len, name, sizeof(name));
    if (nlen == 0) {
        send_simple(RAMFS_TAG_ERR, "bad name", 8);
        return;
    }

    RamFile *f = find_file(name);
    if (!f) {
        send_simple(RAMFS_TAG_ERR, "not found", 9);
        return;
    }
    if (f->flags & RAMFS_FLAG_DIR) {
        send_simple(RAMFS_TAG_ERR, "is a dir", 8);
        return;
    }

    u32 off = 0;
    while (off < f->size) {
        u32 chunk = f->size - off;
        if (chunk > OLIVE_MSG_MAX_DATA) chunk = OLIVE_MSG_MAX_DATA;
        send_simple(RAMFS_TAG_RESP, f->data + off, chunk);
        off += chunk;
    }
    send_simple(RAMFS_TAG_DONE, NULL, 0);
}

static void handle_write(const OliveMsg *req) {
    /* Format: [u8 name_len][name bytes][content bytes...] (0-byte content allowed) */
    if (req->data_len < 1) {
        send_simple(RAMFS_TAG_ERR, "bad req", 7);
        return;
    }
    u8 nlen = req->data[0];
    if (nlen == 0 || nlen >= RAMFS_MAX_NAME || (u32)(1 + nlen) > req->data_len) {
        send_simple(RAMFS_TAG_ERR, "bad name", 8);
        return;
    }
    char name[RAMFS_MAX_NAME];
    if (normalize_path(req->data + 1, nlen, name, sizeof(name)) == 0) {
        send_simple(RAMFS_TAG_ERR, "bad name", 8);
        return;
    }

    u32 clen = req->data_len - (1 + nlen);
    const u8 *content = req->data + 1 + nlen;

    RamFile *f = find_file(name);
    if (f && (f->flags & RAMFS_FLAG_DIR)) {
        send_simple(RAMFS_TAG_ERR, "is a dir", 8);
        return;
    }
    if (!f) {
        f = alloc_slot(name, 0644, 0);
        if (!f) {
            send_simple(RAMFS_TAG_ERR, "fs full", 7);
            return;
        }
    }
    if (clen > RAMFS_MAX_FILE_SZ) {
        send_simple(RAMFS_TAG_ERR, "file too large", 14);
        return;
    }
    if (clen > 0) copy_bytes(f->data, content, clen);
    if (clen < f->size) zero_bytes(f->data + clen, f->size - clen);
    f->size = clen;
    f->mtime_s = now_sec();
    send_simple(RAMFS_TAG_DONE, NULL, 0);
}

static void handle_append(const OliveMsg *req) {
    if (req->data_len < 1) {
        send_simple(RAMFS_TAG_ERR, "bad req", 7);
        return;
    }
    u8 nlen = req->data[0];
    if (nlen == 0 || nlen >= RAMFS_MAX_NAME || (u32)(1 + nlen) > req->data_len) {
        send_simple(RAMFS_TAG_ERR, "bad name", 8);
        return;
    }
    char name[RAMFS_MAX_NAME];
    if (normalize_path(req->data + 1, nlen, name, sizeof(name)) == 0) {
        send_simple(RAMFS_TAG_ERR, "bad name", 8);
        return;
    }

    u32 clen = req->data_len - (1 + nlen);
    const u8 *content = req->data + 1 + nlen;

    RamFile *f = find_file(name);
    if (!f) {
        send_simple(RAMFS_TAG_ERR, "not found", 9);
        return;
    }
    if (f->flags & RAMFS_FLAG_DIR) {
        send_simple(RAMFS_TAG_ERR, "is a dir", 8);
        return;
    }
    u32 space = RAMFS_MAX_FILE_SZ - f->size;
    if (clen > space) {
        send_simple(RAMFS_TAG_ERR, "file too large", 14);
        return;
    }
    if (clen > 0) {
        copy_bytes(f->data + f->size, content, clen);
        f->size += clen;
    }
    f->mtime_s = now_sec();
    send_simple(RAMFS_TAG_DONE, NULL, 0);
}

static void handle_remove(const OliveMsg *req) {
    if (req->data_len == 0 || req->data_len >= RAMFS_MAX_NAME) {
        send_simple(RAMFS_TAG_ERR, "bad name", 8);
        return;
    }
    char name[RAMFS_MAX_NAME];
    usize nlen = normalize_path(req->data, req->data_len, name, sizeof(name));
    if (nlen == 0) {
        send_simple(RAMFS_TAG_ERR, "bad name", 8);
        return;
    }

    RamFile *f = find_file(name);
    if (!f) {
        send_simple(RAMFS_TAG_ERR, "not found", 9);
        return;
    }
    if (f->flags & RAMFS_FLAG_DIR) {
        for (u32 i = 0; i < RAMFS_MAX_FILES; i++) {
            if (!g_files[i].used || &g_files[i] == f) continue;
            const char *en = g_files[i].name;
            bool pref = true;
            for (usize k = 0; k < nlen; k++) {
                if (en[k] != name[k]) { pref = false; break; }
            }
            if (pref && en[nlen] == '/') {
                send_simple(RAMFS_TAG_ERR, "not empty", 9);
                return;
            }
        }
    }
    zero_bytes(f, sizeof(*f));
    send_simple(RAMFS_TAG_DONE, NULL, 0);
}

static void handle_mkdir(const OliveMsg *req) {
    if (req->data_len == 0 || req->data_len >= RAMFS_MAX_NAME) {
        send_simple(RAMFS_TAG_ERR, "bad name", 8);
        return;
    }
    char name[RAMFS_MAX_NAME];
    usize nlen = normalize_path(req->data, req->data_len, name, sizeof(name));
    if (nlen == 0) {
        send_simple(RAMFS_TAG_ERR, "bad name", 8);
        return;
    }

    RamFile *f = find_file(name);
    if (f) {
        send_simple(RAMFS_TAG_ERR, "exists", 6);
        return;
    }
    if (!alloc_slot(name, 0755, RAMFS_FLAG_DIR)) {
        send_simple(RAMFS_TAG_ERR, "fs full", 7);
        return;
    }
    send_simple(RAMFS_TAG_DONE, NULL, 0);
}

static void handle_chmod(const OliveMsg *req) {
    /* Format: [u16 mode LE][name bytes...] */
    if (req->data_len < 3) {
        send_simple(RAMFS_TAG_ERR, "bad req", 7);
        return;
    }
    u16 mode = (u16)((u16)req->data[0] | ((u16)req->data[1] << 8));
    usize nlen = req->data_len - 2;
    if (nlen >= RAMFS_MAX_NAME) {
        send_simple(RAMFS_TAG_ERR, "bad name", 8);
        return;
    }
    char name[RAMFS_MAX_NAME];
    if (normalize_path(req->data + 2, nlen, name, sizeof(name)) == 0) {
        send_simple(RAMFS_TAG_ERR, "bad name", 8);
        return;
    }

    RamFile *f = find_file(name);
    if (!f) {
        send_simple(RAMFS_TAG_ERR, "not found", 9);
        return;
    }
    f->mode = (u16)(mode & 07777U);
    f->mtime_s = now_sec();
    send_simple(RAMFS_TAG_DONE, NULL, 0);
}

static void handle_touch(const OliveMsg *req) {
    if (req->data_len == 0 || req->data_len >= RAMFS_MAX_NAME) {
        send_simple(RAMFS_TAG_ERR, "bad name", 8);
        return;
    }
    char name[RAMFS_MAX_NAME];
    usize nlen = normalize_path(req->data, req->data_len, name, sizeof(name));
    if (nlen == 0) {
        send_simple(RAMFS_TAG_ERR, "bad name", 8);
        return;
    }

    RamFile *f = find_file(name);
    if (f) {
        f->mtime_s = now_sec();
    } else if (!alloc_slot(name, 0644, 0)) {
        send_simple(RAMFS_TAG_ERR, "fs full", 7);
        return;
    }
    send_simple(RAMFS_TAG_DONE, NULL, 0);
}

int main(void) {
    zero_bytes(g_files, sizeof(g_files));
    seed_dir("etc", 0755);
    seed_dir("home", 0755);
    seed_dir("tmp", 0777);
    seed_file_mode("README.TXT",
                   "Olive RAM-only microkernel FS server (isolated Ring 3)\n", 0644);
    seed_file_mode("TARGET.TXT",
                   "Intel N150 (Twin Lake) - Pure UEFI - RAM-only microkernel with native WiFi\n", 0644);
    seed_file_mode("etc/hostname", "olive\n", 0644);
    seed_file_mode("etc/os-release",
                   "NAME=\"Olive OS\"\nID=olive\nARCH=x86_64\nBUILD=rolling\n", 0644);
    seed_file_mode("home/demo.sh",
                   "#!/bin/sh\n"
                   "# Olive OS POSIX shell demo script\n"
                   "sum=0\n"
                   "for n in 1 2 3 4 5; do\n"
                   "  sum=$((sum + n))\n"
                   "done\n"
                   "echo \"demo-script sum=$sum\"\n", 0755);
    seed_file_mode("home/hello.c",
                   "#include <stdio.h>\n\n"
                   "int fib(int n) {\n"
                   "    if (n <= 1) return n;\n"
                   "    return fib(n - 1) + fib(n - 2);\n"
                   "}\n\n"
                   "int main(void) {\n"
                   "    int sum = 0;\n"
                   "    for (int i = 1; i <= 10; i++) sum += i;\n"
                   "    printf(\"Hello from Olive C compiler!\\n\");\n"
                   "    printf(\"sum(1..10)=%d fib(10)=%d\\n\", sum, fib(10));\n"
                   "    return 0;\n"
                   "}\n", 0644);

    u_print("[RAMFS] Isolated Ring 3 RAMFS server online (write-only console + channel)\n");

    for (;;) {
        OliveMsg req;
        i64 rc = sys_chan_recv(INIT_CAP_RAMFS, &req);
        if (rc != OLIVE_OK) break;

        switch (req.tag) {
        case RAMFS_OP_LIST:    handle_list(); break;
        case RAMFS_OP_LIST_EX: handle_list_ex(); break;
        case RAMFS_OP_READ:    handle_read(&req); break;
        case RAMFS_OP_WRITE:   handle_write(&req); break;
        case RAMFS_OP_APPEND:  handle_append(&req); break;
        case RAMFS_OP_REMOVE:  handle_remove(&req); break;
        case RAMFS_OP_MKDIR:   handle_mkdir(&req); break;
        case RAMFS_OP_CHMOD:   handle_chmod(&req); break;
        case RAMFS_OP_TOUCH:   handle_touch(&req); break;
        default:
            send_simple(RAMFS_TAG_ERR, "bad op", 6);
            break;
        }
    }
    return 0;
}
