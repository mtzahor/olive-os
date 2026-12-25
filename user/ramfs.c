#include "olive.h"
#include <olive/ramfs.h>

typedef struct {
    bool used;
    char name[RAMFS_MAX_NAME];
    u32 size;
    u8 data[RAMFS_MAX_FILE_SZ];
} RamFile;

static RamFile g_files[RAMFS_MAX_FILES];

static void zero_bytes(void *p, usize n) {
    u8 *b = (u8 *)p;
    while (n--) *b++ = 0;
}

static void copy_bytes(void *dst, const void *src, usize n) {
    u8 *d = (u8 *)dst;
    const u8 *s = (const u8 *)src;
    while (n--) *d++ = *s++;
}

static RamFile *find_file(const char *name) {
    for (u32 i = 0; i < RAMFS_MAX_FILES; i++) {
        if (g_files[i].used && u_strcmp(g_files[i].name, name) == 0) {
            return &g_files[i];
        }
    }
    return NULL;
}

static void seed_file(const char *name, const char *content) {
    for (u32 i = 0; i < RAMFS_MAX_FILES; i++) {
        if (g_files[i].used) continue;
        g_files[i].used = true;
        usize nlen = u_strlen(name);
        if (nlen >= RAMFS_MAX_NAME) nlen = RAMFS_MAX_NAME - 1;
        copy_bytes(g_files[i].name, name, nlen);
        g_files[i].name[nlen] = 0;
        usize clen = u_strlen(content);
        if (clen > RAMFS_MAX_FILE_SZ) clen = RAMFS_MAX_FILE_SZ;
        copy_bytes(g_files[i].data, content, clen);
        g_files[i].size = (u32)clen;
        return;
    }
}

static void send_simple(u64 tag, const void *data, u32 len) {
    OliveMsg resp;
    zero_bytes(&resp, sizeof(resp));
    resp.tag = tag;
    if (len > OLIVE_MSG_MAX_DATA) len = OLIVE_MSG_MAX_DATA;
    resp.data_len = len;
    if (len > 0) copy_bytes(resp.data, data, len);
    sys_chan_send(INIT_CAP_RAMFS, &resp);
}

static void handle_list(void) {
    for (u32 i = 0; i < RAMFS_MAX_FILES; i++) {
        if (!g_files[i].used) continue;
        char line[OLIVE_MSG_MAX_DATA];
        usize p = 0;
        const char *hdr = "  ";
        while (*hdr) line[p++] = *hdr++;
        for (usize j = 0; g_files[i].name[j] && p < 30; j++) line[p++] = g_files[i].name[j];
        while (p < 24) line[p++] = ' ';
        u32 sz = g_files[i].size;
        char tmp[16];
        int t = 0;
        if (sz == 0) tmp[t++] = '0';
        else while (sz > 0) { tmp[t++] = (char)('0' + (sz % 10)); sz /= 10; }
        while (t > 0 && p < 50) line[p++] = tmp[--t];
        const char *sfx = " B\n";
        while (*sfx && p < OLIVE_MSG_MAX_DATA) line[p++] = *sfx++;
        send_simple(RAMFS_TAG_RESP, line, (u32)p);
    }
    send_simple(RAMFS_TAG_DONE, NULL, 0);
}

static void handle_read(const OliveMsg *req) {
    char name[RAMFS_MAX_NAME];
    usize nlen = req->data_len < RAMFS_MAX_NAME - 1 ? req->data_len : RAMFS_MAX_NAME - 1;
    copy_bytes(name, req->data, nlen);
    name[nlen] = 0;

    RamFile *f = find_file(name);
    if (!f) {
        const char *msg = "not found";
        send_simple(RAMFS_TAG_ERR, msg, (u32)u_strlen(msg));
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
    /* Format: [u8 name_len][name bytes][content bytes...] */
    if (req->data_len < 2) {
        send_simple(RAMFS_TAG_ERR, "bad req", 7);
        return;
    }
    u8 nlen = req->data[0];
    if (nlen == 0 || nlen >= RAMFS_MAX_NAME || (u32)(1 + nlen) > req->data_len) {
        send_simple(RAMFS_TAG_ERR, "bad name", 8);
        return;
    }
    char name[RAMFS_MAX_NAME];
    copy_bytes(name, req->data + 1, nlen);
    name[nlen] = 0;

    u32 clen = req->data_len - (1 + nlen);
    const u8 *content = req->data + 1 + nlen;

    RamFile *f = find_file(name);
    if (!f) {
        for (u32 i = 0; i < RAMFS_MAX_FILES; i++) {
            if (!g_files[i].used) { f = &g_files[i]; break; }
        }
        if (!f) {
            send_simple(RAMFS_TAG_ERR, "fs full", 7);
            return;
        }
        f->used = true;
        copy_bytes(f->name, name, nlen + 1);
    }
    if (clen > RAMFS_MAX_FILE_SZ) clen = RAMFS_MAX_FILE_SZ;
    copy_bytes(f->data, content, clen);
    f->size = clen;
    send_simple(RAMFS_TAG_DONE, NULL, 0);
}

static void handle_append(const OliveMsg *req) {
    if (req->data_len < 2) {
        send_simple(RAMFS_TAG_ERR, "bad req", 7);
        return;
    }
    u8 nlen = req->data[0];
    if (nlen == 0 || nlen >= RAMFS_MAX_NAME || (u32)(1 + nlen) > req->data_len) {
        send_simple(RAMFS_TAG_ERR, "bad name", 8);
        return;
    }
    char name[RAMFS_MAX_NAME];
    copy_bytes(name, req->data + 1, nlen);
    name[nlen] = 0;

    u32 clen = req->data_len - (1 + nlen);
    const u8 *content = req->data + 1 + nlen;

    RamFile *f = find_file(name);
    if (!f) {
        send_simple(RAMFS_TAG_ERR, "not found", 9);
        return;
    }
    u32 space = RAMFS_MAX_FILE_SZ - f->size;
    if (clen > space) clen = space;
    if (clen > 0) {
        copy_bytes(f->data + f->size, content, clen);
        f->size += clen;
    }
    send_simple(RAMFS_TAG_DONE, NULL, 0);
}

static void handle_remove(const OliveMsg *req) {
    char name[RAMFS_MAX_NAME];
    usize nlen = req->data_len < RAMFS_MAX_NAME - 1 ? req->data_len : RAMFS_MAX_NAME - 1;
    copy_bytes(name, req->data, nlen);
    name[nlen] = 0;

    RamFile *f = find_file(name);
    if (!f) {
        send_simple(RAMFS_TAG_ERR, "not found", 9);
        return;
    }
    zero_bytes(f, sizeof(*f));
    send_simple(RAMFS_TAG_DONE, NULL, 0);
}

int main(void) {
    zero_bytes(g_files, sizeof(g_files));
    seed_file("README.TXT", "Olive RAM-only microkernel FS server (PID 2, isolated Ring 3)\n");
    seed_file("TARGET.TXT", "Intel N150 (Twin Lake) - Pure UEFI - RAM-only microkernel with native WiFi\n");

    u_print("[RAMFS] Isolated Ring 3 RAMFS server online (write-only console + channel)\n");

    for (;;) {
        OliveMsg req;
        i64 rc = sys_chan_recv(INIT_CAP_RAMFS, &req);
        if (rc != OLIVE_OK) break;

        switch (req.tag) {
        case RAMFS_OP_LIST:   handle_list(); break;
        case RAMFS_OP_READ:   handle_read(&req); break;
        case RAMFS_OP_WRITE:  handle_write(&req); break;
        case RAMFS_OP_APPEND: handle_append(&req); break;
        case RAMFS_OP_REMOVE: handle_remove(&req); break;
        default:
            send_simple(RAMFS_TAG_ERR, "bad op", 6);
            break;
        }
    }
    return 0;
}
