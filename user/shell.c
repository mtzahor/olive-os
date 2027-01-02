#include "olive.h"
#include "lib/acpi_user.h"
#include "lib/posix_sh.h"
#include "lib/vi_editor.h"
#include <olive/ramfs.h>

static char g_diag[4096];
static u8 g_bench_stack[16384] __attribute__((aligned(16)));
static u32 g_bench_ep = 0;
static const u32 BENCH_ITERS = 500;
static PosixShell g_sh;
static ViEditor g_vi;
static PshBuf *g_hook_out = NULL;
static PshBuf *g_hook_err = NULL;

static void sh_zero(void *p, usize n) {
    u8 *b = (u8 *)p;
    while (n--) *b++ = 0;
}

static void sh_copy(void *dst, const void *src, usize n) {
    u8 *d = (u8 *)dst;
    const u8 *s = (const u8 *)src;
    while (n--) *d++ = *s++;
}

static void serial_write_chunked(const char *s, usize len) {
    usize off = 0;
    while (off < len) {
        usize ch = len - off;
        if (ch > 1024U) ch = 1024U;
        sys_debug_write(INIT_CAP_CONSOLE, s + off, ch);
        off += ch;
    }
}

static void sout(const char *s) {
    if (!s) return;
    if (g_hook_out) psh_buf_puts(g_hook_out, s);
    else serial_write_chunked(s, u_strlen(s));
}

static void sout_u64(u64 v) {
    char buf[24];
    psh_fmt_u64(buf, sizeof(buf), v);
    sout(buf);
}

static void bench_server(u64 arg) {
    (void)arg;
    for (u32 i = 0; i < BENCH_ITERS; i++) {
        OliveIpcMsg req;
        if (sys_ep_recv(g_bench_ep, &req) != OLIVE_OK) break;
        req.tag++;
        if (sys_ep_reply(g_bench_ep, &req) != OLIVE_OK) break;
    }
    sys_exit(0);
}

static void print_diag(u32 kind) {
    i64 n = sys_diag_text(INIT_CAP_SYSINFO, kind, g_diag, sizeof(g_diag) - 1);
    if (n < 0) { sout("error: diag failed\n"); return; }
    g_diag[n] = 0;
    sout(g_diag);
}

static void cmd_sysinfo(void) {
    OliveSysInfo si;
    if (sys_sysinfo(INIT_CAP_SYSINFO, &si) != OLIVE_OK) { sout("error: sysinfo failed\n"); return; }
    sout("  Vendor:  "); sout(si.cpu_vendor); sout("\n");
    sout("  CPU:     "); sout(si.cpu_brand[0] ? si.cpu_brand : "unknown"); sout("\n");
    sout("  Cores:   "); sout_u64(si.cpu_count); sout(" online\n");
    sout("  Memory:  "); sout_u64(si.free_mem_bytes / (1024 * 1024));
    sout(" MiB free / "); sout_u64(si.total_mem_bytes / (1024 * 1024)); sout(" MiB total\n");
    sout("  TSC:     "); sout_u64(si.tsc_freq_hz / 1000000ULL); sout(" MHz\n");
    sout("  Display: "); sout_u64(si.fb_width); sout("x"); sout_u64(si.fb_height); sout("\n");
    sout("  Feats:   ");
    if (si.features & OLIVE_FEAT_X2APIC)  sout("x2APIC ");
    if (si.features & OLIVE_FEAT_HPET)    sout("HPET ");
    if (si.features & OLIVE_FEAT_INV_TSC) sout("InvTSC ");
    if (si.features & OLIVE_FEAT_SMEP)    sout("SMEP ");
    if (si.features & OLIVE_FEAT_SMAP)    sout("SMAP ");
    if (si.features & OLIVE_FEAT_AVX2)    sout("AVX2 ");
    sout("\n");
}

static void cmd_ipcbench(void) {
    i64 ec = sys_ep_create();
    if (ec <= 0) { sout("error: ep_create failed\n"); return; }
    g_bench_ep = (u32)ec;
    u32 srv = 0;
    if (sys_thread_create(bench_server, (u64)(g_bench_stack + sizeof(g_bench_stack)), 0, &srv) != OLIVE_OK) {
        sys_cap_close(g_bench_ep);
        sout("error: thread_create failed\n");
        return;
    }
    u64 t0 = sys_get_time_ns();
    for (u32 i = 0; i < BENCH_ITERS; i++) {
        OliveIpcMsg req = { .tag = i, .words = { i, 0x1234, 0, 0 } };
        OliveIpcMsg resp; sh_zero(&resp, sizeof(resp));
        if (sys_ep_call(g_bench_ep, &req, &resp) != OLIVE_OK || resp.tag != i + 1) {
            sout("error: ipcbench mismatch\n");
            break;
        }
    }
    u64 elapsed_ns = sys_get_time_ns() - t0;
    sys_thread_join(srv);
    sys_cap_close(srv);
    sys_cap_close(g_bench_ep);
    u64 avg_us = (elapsed_ns / BENCH_ITERS) / 1000ULL;
    sout("  Endpoint IPC: "); sout_u64(BENCH_ITERS);
    sout(" round-trips in "); sout_u64(elapsed_ns / 1000000ULL);
    sout(" ms (avg "); sout_u64(avg_us); sout(" us/rt)\n");
}

static void cmd_fputest(void) {
    u64 in_lo = 0x1122334455667788ULL, in_hi = 0x99AABBCCDDEEFF00ULL;
    u64 out_lo = 0, out_hi = 0;
    __asm__ volatile("movq %0, %%xmm0\n\tmovq %1, %%xmm1\n\tpunpcklqdq %%xmm1, %%xmm0\n\t"
                     :: "r"(in_lo), "r"(in_hi) : "xmm0", "xmm1");
    sys_sleep_ms(30);
    __asm__ volatile("movq %%xmm0, %0\n\tpsrldq $8, %%xmm0\n\tmovq %%xmm0, %1\n\t"
                     : "=r"(out_lo), "=r"(out_hi) :: "xmm0");
    sout((out_lo == in_lo && out_hi == in_hi) ? "  SSE2 FXSAVE64 test: PASS\n" : "  SSE2 FXSAVE64 test: FAIL\n");
}

/* ---- Direct RAMFS IPC callbacks for POSIX shell ---- */

static i32 rfs_list(void *ctx, RamfsEntry *out, i32 max_e) {
    (void)ctx;
    OliveMsg req; sh_zero(&req, sizeof(req));
    req.tag = RAMFS_OP_LIST_EX;
    if (sys_chan_send(INIT_CAP_RAMFS, &req) != OLIVE_OK) return -1;
    i32 cnt = 0;
    for (;;) {
        OliveMsg rx;
        if (sys_chan_recv(INIT_CAP_RAMFS, &rx) != OLIVE_OK) return -1;
        if (rx.tag == RAMFS_TAG_DONE) break;
        if (rx.tag == RAMFS_TAG_ERR) return -1;
        if (rx.tag == RAMFS_TAG_RESP && rx.data_len >= sizeof(RamfsEntry) && cnt < max_e) {
            sh_copy(&out[cnt], rx.data, sizeof(RamfsEntry));
            out[cnt].name[RAMFS_MAX_NAME - 1] = 0;
            cnt++;
        }
    }
    return cnt;
}

static i64 rfs_read(void *ctx, const char *name, char *out, usize cap) {
    (void)ctx;
    if (cap < 1) return -1;
    OliveMsg req; sh_zero(&req, sizeof(req));
    req.tag = RAMFS_OP_READ;
    usize n = u_strlen(name);
    if (n > OLIVE_MSG_MAX_DATA) n = OLIVE_MSG_MAX_DATA;
    req.data_len = (u32)n;
    sh_copy(req.data, name, n);
    if (sys_chan_send(INIT_CAP_RAMFS, &req) != OLIVE_OK) return -1;
    usize pos = 0;
    for (;;) {
        OliveMsg rx;
        if (sys_chan_recv(INIT_CAP_RAMFS, &rx) != OLIVE_OK) return -1;
        if (rx.tag == RAMFS_TAG_DONE) break;
        if (rx.tag == RAMFS_TAG_ERR) return -1;
        if (rx.tag == RAMFS_TAG_RESP) {
            usize c = rx.data_len;
            if (pos + c >= cap) c = cap - 1 - pos;
            if (c > 0) { sh_copy(out + pos, rx.data, c); pos += c; }
        }
    }
    out[pos] = 0;
    return (i64)pos;
}

static i64 rfs_write(void *ctx, const char *name, const char *data, usize len) {
    (void)ctx;
    usize nlen = u_strlen(name);
    if (nlen == 0 || nlen >= RAMFS_MAX_NAME) return -1;
    usize max_c = OLIVE_MSG_MAX_DATA - 1 - nlen;
    usize first = len < max_c ? len : max_c;
    OliveMsg req; sh_zero(&req, sizeof(req));
    req.tag = RAMFS_OP_WRITE;
    req.data[0] = (u8)nlen;
    sh_copy(req.data + 1, name, nlen);
    if (first > 0) sh_copy(req.data + 1 + nlen, data, first);
    req.data_len = (u32)(1 + nlen + first);
    if (sys_chan_send(INIT_CAP_RAMFS, &req) != OLIVE_OK) return -1;
    OliveMsg rx;
    if (sys_chan_recv(INIT_CAP_RAMFS, &rx) != OLIVE_OK || rx.tag != RAMFS_TAG_DONE) return -1;
    usize off = first;
    while (off < len) {
        usize ch = len - off;
        if (ch > max_c) ch = max_c;
        sh_zero(&req, sizeof(req));
        req.tag = RAMFS_OP_APPEND;
        req.data[0] = (u8)nlen;
        sh_copy(req.data + 1, name, nlen);
        sh_copy(req.data + 1 + nlen, data + off, ch);
        req.data_len = (u32)(1 + nlen + ch);
        if (sys_chan_send(INIT_CAP_RAMFS, &req) != OLIVE_OK) return -1;
        if (sys_chan_recv(INIT_CAP_RAMFS, &rx) != OLIVE_OK || rx.tag != RAMFS_TAG_DONE) return -1;
        off += ch;
    }
    return OLIVE_OK;
}

static i64 rfs_rm(void *ctx, const char *name) {
    (void)ctx;
    OliveMsg req; sh_zero(&req, sizeof(req));
    req.tag = RAMFS_OP_REMOVE;
    usize n = u_strlen(name);
    if (n > OLIVE_MSG_MAX_DATA) n = OLIVE_MSG_MAX_DATA;
    req.data_len = (u32)n;
    sh_copy(req.data, name, n);
    if (sys_chan_send(INIT_CAP_RAMFS, &req) != OLIVE_OK) return -1;
    OliveMsg rx;
    if (sys_chan_recv(INIT_CAP_RAMFS, &rx) != OLIVE_OK || rx.tag != RAMFS_TAG_DONE) return -1;
    return OLIVE_OK;
}

static i64 rfs_mkdir(void *ctx, const char *name) {
    (void)ctx;
    OliveMsg req; sh_zero(&req, sizeof(req));
    req.tag = RAMFS_OP_MKDIR;
    usize n = u_strlen(name);
    if (n == 0 || n >= RAMFS_MAX_NAME || n > OLIVE_MSG_MAX_DATA) return -1;
    req.data_len = (u32)n;
    sh_copy(req.data, name, n);
    if (sys_chan_send(INIT_CAP_RAMFS, &req) != OLIVE_OK) return -1;
    OliveMsg rx;
    if (sys_chan_recv(INIT_CAP_RAMFS, &rx) != OLIVE_OK || rx.tag != RAMFS_TAG_DONE) return -1;
    return OLIVE_OK;
}

static i64 rfs_chmod(void *ctx, const char *name, u16 mode) {
    (void)ctx;
    OliveMsg req; sh_zero(&req, sizeof(req));
    req.tag = RAMFS_OP_CHMOD;
    usize n = u_strlen(name);
    if (n == 0 || n >= RAMFS_MAX_NAME || n + 2 > OLIVE_MSG_MAX_DATA) return -1;
    req.data[0] = (u8)(mode & 0xFFU);
    req.data[1] = (u8)((mode >> 8) & 0xFFU);
    sh_copy(req.data + 2, name, n);
    req.data_len = (u32)(2 + n);
    if (sys_chan_send(INIT_CAP_RAMFS, &req) != OLIVE_OK) return -1;
    OliveMsg rx;
    if (sys_chan_recv(INIT_CAP_RAMFS, &rx) != OLIVE_OK || rx.tag != RAMFS_TAG_DONE) return -1;
    return OLIVE_OK;
}

static void sh_write_out(void *ctx, const char *data, usize len, bool is_err) {
    (void)ctx; (void)is_err;
    if (data && len > 0) serial_write_chunked(data, len);
}
static void sh_clear(void *ctx) { (void)ctx; sys_console_clear(INIT_CAP_CONSOLE); }
static i32  sh_stor_info(void *ctx, OliveStorageInfo *out) {
    (void)ctx;
    return sys_storage_info(INIT_CAP_SYSINFO, out) == OLIVE_OK ? (i32)out->vol_count : -1;
}
static i32  sh_stor_list(void *ctx, u32 vol, const char *path, OliveDirEntry *out, i32 max_e) {
    (void)ctx;
    OliveStorListReq req; sh_zero(&req, sizeof(req));
    req.vol_id = vol; req.max_entries = (u32)max_e; req.entries_ptr = (u64)out;
    psh_copy_lim(req.path, path, sizeof(req.path));
    return (i32)sys_storage_ctl(INIT_CAP_SYSINFO, OLIVE_STOR_OP_LIST, (u64)&req);
}
static i64  sh_stor_read(void *ctx, u32 vol, const char *path, u64 off, void *buf, usize max_l) {
    (void)ctx;
    OliveStorReadReq req; sh_zero(&req, sizeof(req));
    req.vol_id = vol; req.offset = (u32)off; req.max_len = (u32)max_l; req.buf_ptr = (u64)buf;
    psh_copy_lim(req.path, path, sizeof(req.path));
    return sys_storage_ctl(INIT_CAP_SYSINFO, OLIVE_STOR_OP_READ, (u64)&req);
}
static i64  sh_stor_write(void *ctx, u32 vol, const char *path, u64 off, const void *buf, usize len, u32 flags) {
    (void)ctx;
    const u8 *p = (const u8 *)buf;
    usize done = 0;
    do {
        u32 chunk = (len > done) ? (u32)(len - done) : 0U;
        if (chunk > 32768U) chunk = 32768U;
        OliveStorWriteReq req; sh_zero(&req, sizeof(req));
        req.vol_id = vol; req.offset = (u32)(off + done); req.len = chunk;
        req.flags = (done == 0) ? flags : 0U; req.buf_ptr = (u64)(p + done);
        psh_copy_lim(req.path, path, sizeof(req.path));
        i64 rc = sys_storage_ctl(INIT_CAP_SYSINFO, OLIVE_STOR_OP_WRITE, (u64)&req);
        if (rc < 0) return rc;
        done += chunk;
    } while (done < len);
    return (i64)done;
}
static i64  sh_stor_mkdir(void *ctx, u32 vol, const char *path) {
    (void)ctx;
    OliveStorPathReq req; sh_zero(&req, sizeof(req));
    req.vol_id = vol; psh_copy_lim(req.path, path, sizeof(req.path));
    return sys_storage_ctl(INIT_CAP_SYSINFO, OLIVE_STOR_OP_MKDIR, (u64)&req);
}
static i64  sh_stor_unlink(void *ctx, u32 vol, const char *path) {
    (void)ctx;
    OliveStorPathReq req; sh_zero(&req, sizeof(req));
    req.vol_id = vol; psh_copy_lim(req.path, path, sizeof(req.path));
    return sys_storage_ctl(INIT_CAP_SYSINFO, OLIVE_STOR_OP_UNLINK, (u64)&req);
}
static i64  sh_stor_rename(void *ctx, u32 vol, const char *op, const char *np) {
    (void)ctx;
    OliveStorRenameReq req; sh_zero(&req, sizeof(req));
    req.vol_id = vol; psh_copy_lim(req.old_path, op, sizeof(req.old_path));
    psh_copy_lim(req.new_path, np, sizeof(req.new_path));
    return sys_storage_ctl(INIT_CAP_SYSINFO, OLIVE_STOR_OP_RENAME, (u64)&req);
}
static i64  sh_stor_sync(void *ctx, u32 vol, u32 dev) {
    (void)ctx;
    OliveStorSyncReq req = { .vol_id = vol, .dev_id = dev };
    return sys_storage_ctl(INIT_CAP_SYSINFO, OLIVE_STOR_OP_SYNC, (u64)&req);
}
static bool sh_sysinfo(void *ctx, OliveSysInfo *out) { (void)ctx; return sys_sysinfo(INIT_CAP_SYSINFO, out) == OLIVE_OK; }
static i64  sh_diag(void *ctx, u32 kind, char *buf, usize cap) { (void)ctx; return sys_diag_text(INIT_CAP_SYSINFO, kind, buf, cap); }
static u64  sh_time(void *ctx) { (void)ctx; return sys_get_time_ns(); }
static bool sh_time_info(void *ctx, OliveTimeInfo *out) { (void)ctx; return sys_get_time_info(out) == OLIVE_OK; }
static i64  sh_set_tz(void *ctx, const char *tz) { (void)ctx; return sys_set_timezone(INIT_CAP_SYSINFO, tz); }
static i64  sh_set_wall(void *ctx, u64 sec) { (void)ctx; return sys_set_wall_time(INIT_CAP_SYSINFO, sec); }
static void sh_sleep(void *ctx, u64 ms) { (void)ctx; sys_sleep_ms(ms); }
static u32  sh_pid(void *ctx) { (void)ctx; return (u32)sys_thread_id(); }
static void serial_vi_render(const ViEditor *ed) {
    const i32 rows = 20;
    u_print("\x1b[H\x1b[2J");
    for (i32 r = 0; r < rows; r++) {
        i32 li = ed->top_row + r;
        if (li >= ed->line_count) {
            u_print("~\r\n");
            continue;
        }
        if (ed->show_numbers) {
            char nb[12]; psh_fmt_i64(nb, sizeof(nb), li + 1);
            usize nl = psh_strlen(nb);
            for (usize k = nl; k < 3; k++) u_print(" ");
            u_print(nb); u_print(" ");
        }
        u_print(ed->lines[li]);
        u_print("\r\n");
    }
    u_print("\x1b[7m ");
    u_print(vi_mode_name(ed->mode));
    u_print(" | ");
    u_print(ed->filepath[0] ? ed->filepath : "[No Name]");
    if (ed->dirty) u_print(" [+]");
    if (ed->readonly) u_print(" [RO]");
    u_print("  Ln "); u_print_u64((u64)(ed->cur_row + 1));
    u_print(" Col "); u_print_u64((u64)(ed->cur_col + 1));
    u_print(" \x1b[0m\r\n");
    if (ed->mode == VI_MODE_COMMAND || ed->mode == VI_MODE_SEARCH) {
        char pfx[2] = { ed->mode == VI_MODE_COMMAND ? ':' : (ed->search_back ? '?' : '/'), 0 };
        u_print(pfx);
        u_print(ed->cmd_buf);
    } else if (ed->status_msg[0]) {
        u_print(ed->status_msg);
    }
    /* Move cursor */
    i32 sr = (ed->cur_row - ed->top_row) + 1;
    i32 sc = (ed->show_numbers ? 5 : 1) + ed->cur_col;
    if (ed->mode == VI_MODE_COMMAND || ed->mode == VI_MODE_SEARCH) {
        sr = rows + 2;
        sc = 2 + (i32)ed->cmd_len;
    }
    u_print("\x1b["); u_print_u64((u64)sr); u_print(";"); u_print_u64((u64)sc); u_print("H");
}

static u32 g_child_proc = 0;
static u32 g_child_thr = 0;
static u32 g_child_chan = 0;

static void shell_reap_active_child(void) {
    if (g_child_proc) {
        sys_proc_kill(g_child_proc, -15);
    }
    if (g_child_thr) {
        sys_thread_join(g_child_thr);
        sys_cap_close(g_child_thr);
        g_child_thr = 0;
    }
    if (g_child_proc) {
        sys_cap_close(g_child_proc);
        g_child_proc = 0;
    }
    if (g_child_chan) {
        sys_cap_close(g_child_chan);
        g_child_chan = 0;
    }
}

static i32 shell_exec_elf(void *ctx, const char *name, const u8 *elf, usize elf_len,
                          PshBuf *out, PshBuf *err) {
    (void)ctx;
    u32 parent_ch = 0, child_ch = 0;
    if (sys_chan_create(&parent_ch, &child_ch) != OLIVE_OK) return 1;
    u32 proc_cap = 0;
    char pname[32]; sh_zero(pname, sizeof(pname));
    psh_copy_lim(pname, name ? name : "a.out", sizeof(pname));
    i64 pid = sys_proc_create(pname, &proc_cap);
    if (pid <= 1 || proc_cap == 0) {
        sys_cap_close(parent_ch); sys_cap_close(child_ch);
        psh_buf_puts(err, "exec: proc_create failed\n");
        return 1;
    }
    u64 entry = 0;
    if (sys_proc_load_elf(proc_cap, elf, elf_len, &entry) != OLIVE_OK) {
        sys_cap_close(proc_cap); sys_cap_close(parent_ch); sys_cap_close(child_ch);
        psh_buf_puts(err, "exec: ELF load failed\n");
        return 1;
    }
    if (sys_proc_grant_cap(proc_cap, child_ch, 1, RIGHT_SEND) != OLIVE_OK) {
        sys_cap_close(proc_cap); sys_cap_close(parent_ch); sys_cap_close(child_ch);
        psh_buf_puts(err, "exec: grant_cap failed\n");
        return 1;
    }
    sys_cap_close(child_ch);
    u32 thr_cap = 0;
    if (sys_proc_start(proc_cap, entry, 0, &thr_cap) != OLIVE_OK) {
        sys_cap_close(proc_cap); sys_cap_close(parent_ch);
        return 1;
    }
    g_child_proc = proc_cap;
    g_child_thr = thr_cap;
    g_child_chan = parent_ch;

    u64 t0 = sys_get_time_ns();
    for (;;) {
        OliveMsg m;
        i64 rc = sys_chan_try_recv(parent_ch, &m);
        if (rc == OLIVE_OK) {
            if (m.tag == 1 && m.data_len > 0) {
                usize dl = m.data_len <= OLIVE_MSG_MAX_DATA ? m.data_len : OLIVE_MSG_MAX_DATA;
                psh_buf_putn(out, (const char *)m.data, dl);
            }
            for (u32 ci = 0; ci < m.cap_count && ci < OLIVE_MSG_MAX_CAPS; ci++) {
                if (m.caps[ci]) sys_cap_close(m.caps[ci]);
            }
            continue;
        }
        if (rc == OLIVE_ERR_CLOSED) break;
        if (sys_get_time_ns() - t0 > 5000000000ULL) {
            sys_proc_kill(proc_cap, -15);
            psh_buf_puts(err, "[TIMEOUT] process killed after 5s\n");
            break;
        }
        sys_sleep_ms(2);
    }
    OliveProcStatus pst; sh_zero(&pst, sizeof(pst));
    bool still_alive = false;
    for (u32 ms = 0; ms < 200; ms += 4) {
        if (sys_proc_status(proc_cap, &pst) == OLIVE_OK && !pst.alive) {
            still_alive = false;
            break;
        }
        still_alive = true;
        sys_sleep_ms(4);
    }
    if (still_alive) {
        sys_proc_kill(proc_cap, -15);
    }
    i64 exit_code = sys_thread_join(thr_cap);
    sh_zero(&pst, sizeof(pst));
    i64 src = sys_proc_status(proc_cap, &pst);
    sys_cap_close(thr_cap);
    sys_cap_close(proc_cap);
    sys_cap_close(parent_ch);
    g_child_proc = 0;
    g_child_thr = 0;
    g_child_chan = 0;
    if (src == OLIVE_OK && pst.crashed) {
        psh_buf_puts(err, "[FAULT] crashed (vec=");
        psh_buf_put_u64(err, pst.fault_vec);
        psh_buf_puts(err, ")\n");
        return (i32)(128 + pst.fault_vec);
    }
    return (i32)exit_code;
}

static i32 shell_launch_vi(void *ctx, const char *path, bool readonly) {
    (void)ctx;
    vi_init(&g_vi, &g_sh, readonly);
    g_vi.view_rows = 20;
    (void)vi_open(&g_vi, path ? path : "");
    int esc = 0;
    while (!g_vi.quit_requested) {
        vi_ensure_visible(&g_vi, 20);
        serial_vi_render(&g_vi);
        char ch = 0;
        if (sys_console_read(INIT_CAP_CONSOLE, &ch, 1) <= 0) continue;
        if (esc == 1) {
            if (ch == '[') { esc = 2; continue; }
            esc = 0;
            if (ch == 27) { vi_handle_key(&g_vi, OLIVE_KEY_ESC, 0); continue; }
            vi_handle_key(&g_vi, OLIVE_KEY_ESC, 0);
        } else if (esc == 2) {
            esc = 0;
            if (ch == 'A') vi_handle_key(&g_vi, OLIVE_KEY_UP, 0);
            else if (ch == 'B') vi_handle_key(&g_vi, OLIVE_KEY_DOWN, 0);
            else if (ch == 'C') vi_handle_key(&g_vi, OLIVE_KEY_RIGHT, 0);
            else if (ch == 'D') vi_handle_key(&g_vi, OLIVE_KEY_LEFT, 0);
            else if (ch == 'H') vi_handle_key(&g_vi, OLIVE_KEY_HOME, 0);
            else if (ch == 'F') vi_handle_key(&g_vi, OLIVE_KEY_END, 0);
            continue;
        }
        if (ch == 27) { esc = 1; continue; }
        u32 mods = 0;
        u32 key = (u8)ch;
        if ((u8)ch >= 1 && (u8)ch <= 26 && ch != '\n' && ch != '\r' && ch != '\t' && ch != '\b') {
            mods = OLIVE_MOD_CTRL;
            key = (u32)('a' + ((u8)ch - 1));
        }
        vi_handle_key(&g_vi, key, mods);
    }
    u_print("\x1b[H\x1b[2J");
    return 0;
}

static void sh_power(void *ctx, u32 act) {
    (void)ctx;
    shell_reap_active_child();
    if (act == PSH_PWR_REBOOT) u_print("[SHELL] Rebooting...\n");
    else if (act == PSH_PWR_POWEROFF) u_print("[SHELL] Shutting down...\n");
    else return;
    sys_cap_close(INIT_CAP_RAMFS);
    if (act == PSH_PWR_REBOOT) sys_reboot(INIT_CAP_SYSINFO);
    else sys_poweroff(INIT_CAP_SYSINFO);
}

static void shell_batdebug_emit(void *ctx, const char *line) {
    (void)ctx;
    sout(line);
    sout("\n");
}

static i32 shell_native_hook(void *ctx, const char *raw_cmd, int argc, char **argv,
                             const PshBuf *in, PshBuf *out, PshBuf *err) {
    (void)ctx; (void)raw_cmd; (void)in;
    if (argc <= 0 || !argv[0]) return -1;
    const char *c = argv[0];
    bool handled = true;
    PshBuf *po = g_hook_out, *pe = g_hook_err;
    g_hook_out = out; g_hook_err = err;

    if (u_strcmp(c, "help") == 0) {
        sout("  Olive: help sysinfo mem cpus lspci usb acpi caps ps klog bootlog savelog write ipcbench fputest reboot shutdown\n");
        sout("  Net:   ssh ssh-keygen   (when netd channel is available)\n");
        sout("  Docs:  man [sec] <topic>  apropos <kw>  whatis <topic>  vi/view/ex [file]  cc/occ <file.c>\n");
        sout("  POSIX: sh ls cd pwd mkdir rmdir touch cp mv rm cat grep sed awk cut tr sort uniq wc head tail\n");
        sout("         find tree df du stat chmod echo printf test [ expr env export alias unalias history base64\n");
        sout("  Tips:  Tab autocomplete  Up/Down history\n");
    } else if (u_strcmp(c, "acpi") == 0) {
        static UAcpiState s_ac;
        if (uacpi_query(INIT_CAP_SYSINFO, &s_ac)) {
            if (argc >= 2 && u_strcmp(argv[1], "batdebug") == 0) {
                uacpi_batdebug(INIT_CAP_SYSINFO, &s_ac, shell_batdebug_emit, NULL);
            } else if (argc >= 2 && u_strcmp(argv[1], "liddebug") == 0) {
                uacpi_liddebug(INIT_CAP_SYSINFO, &s_ac, shell_batdebug_emit, NULL);
            } else if (argc >= 2 && u_strcmp(argv[1], "lid") == 0) {
                OlivePmInfo pm;
                if (uacpi_pm_get_info(INIT_CAP_SYSINFO, &pm)) {
                    sout("Lid Switch: state="); sout(uacpi_lid_state_name(pm.lid_state));
                    sout("  policy="); sout(uacpi_lid_policy_name(pm.lid_policy));
                    sout("  PNP0C0D="); sout(s_ac.aml.has_lid ? "yes\n" : "no\n");
                } else sout("  PM unavailable\n");
            } else if (argc >= 2 && u_strcmp(argv[1], "battery") == 0) {
                UAcpiBattery bat;
                uacpi_read_battery(INIT_CAP_SYSINFO, &s_ac, &bat);
                uacpi_fmt_battery(&s_ac, &bat, g_diag, sizeof(g_diag) - 1);
                sout(g_diag);
            } else if (argc >= 2 && u_strcmp(argv[1], "tables") == 0) {
                uacpi_fmt_tables(&s_ac.info, g_diag, sizeof(g_diag) - 1);
                sout(g_diag);
            } else if (argc >= 2 && u_strcmp(argv[1], "devices") == 0) {
                uacpi_fmt_devices(&s_ac.aml, g_diag, sizeof(g_diag) - 1);
                sout(g_diag);
            } else {
                uacpi_fmt_summary(&s_ac, g_diag, sizeof(g_diag) - 1);
                sout(g_diag);
            }
        } else {
            sout("  ACPI unavailable\n");
        }
    } else if (u_strcmp(c, "pm") == 0) {
        static UAcpiState s_ac;
        OlivePmInfo pm;
        (void)uacpi_query(INIT_CAP_SYSINFO, &s_ac);
        if (uacpi_pm_get_info(INIT_CAP_SYSINFO, &pm)) {
            uacpi_fmt_pm(&pm, &s_ac, g_diag, sizeof(g_diag) - 1);
            sout(g_diag);
        } else {
            sout("  PM unavailable\n");
        }
    } else if (u_strcmp(c, "suspend") == 0) {
        u32 wake_ms = 0U;
        bool arg_ok = true;
        if (argc >= 2) {
            u64 val = 0ULL;
            if (!argv[1][0]) arg_ok = false;
            for (usize i = 0; arg_ok && argv[1][i]; i++) {
                char ch = argv[1][i];
                if (ch < '0' || ch > '9') { arg_ok = false; break; }
                val = val * 10ULL + (u64)(ch - '0');
                if (val > 86400000ULL) { arg_ok = false; break; }
            }
            if (arg_ok) wake_ms = (u32)val;
        }
        if (!arg_ok) {
            sout("  usage: suspend [wake_ms]\n");
        } else {
            OlivePmSuspendReq req;
            OlivePmResult res;
            sh_zero(&req, sizeof(req));
            sh_zero(&res, sizeof(res));
            req.mode = OLIVE_PM_MODE_S2IDLE;
            req.wake_after_ms = wake_ms;
            req.wake_mask = OLIVE_WAKE_DEFAULT;
            i64 rc = sys_acpi_ctl(INIT_CAP_SYSINFO, OLIVE_ACPI_OP_PM_SUSPEND,
                                  (u64)(uintptr_t)&req, (u64)(uintptr_t)&res);
            if (rc == OLIVE_OK) {
                sout("Resumed from s2idle: wake=");
                sout(uacpi_wake_reason_name(res.wake_reason));
                sout(" slept="); sout_u64(res.slept_ms);
                sout("ms aps="); sout_u64(res.aps_parked);
                sout("/"); sout_u64(res.aps_total);
                sout(" rtc="); sout(res.rtc_resynced ? "resynced\n" : "kept\n");
            } else {
                sout("  suspend: unavailable or busy\n");
            }
        }
    } else if (u_strcmp(c, "sysinfo") == 0) cmd_sysinfo();
    else if (u_strcmp(c, "mem") == 0) {
        OliveSysInfo si;
        if (sys_sysinfo(INIT_CAP_SYSINFO, &si) == OLIVE_OK) {
            sout("  RAM free="); sout_u64(si.free_mem_bytes / (1024 * 1024));
            sout(" MiB / total="); sout_u64(si.total_mem_bytes / (1024 * 1024)); sout(" MiB\n");
        }
    } else if (u_strcmp(c, "cpus") == 0) print_diag(OLIVE_DIAG_CPUS);
    else if (u_strcmp(c, "lspci") == 0) print_diag(OLIVE_DIAG_PCI);
    else if (u_strcmp(c, "usb") == 0) print_diag(OLIVE_DIAG_USB);
    else if (u_strcmp(c, "caps") == 0) print_diag(OLIVE_DIAG_CAPS);
    else if (u_strcmp(c, "ps") == 0) print_diag(OLIVE_DIAG_PROCS);
    else if (u_strcmp(c, "klog") == 0) print_diag(OLIVE_DIAG_KLOG);
    else if (u_strcmp(c, "ramprobe") == 0 || u_strcmp(c, "bootlog") == 0) print_diag(OLIVE_DIAG_BOOTLOG);
    else if (u_strcmp(c, "lsblk") == 0) print_diag(OLIVE_DIAG_STORAGE);
    else if (u_strcmp(c, "sync") == 0) {
        i64 rc = sh_stor_sync(NULL, 0xFFFFFFFFU, 0xFFFFFFFFU);
        sout(rc == OLIVE_OK ? "  synced all volumes\n" : "  sync error\n");
    } else if (u_strcmp(c, "partls") == 0) {
        u32 dev_id = 0;
        if (argc >= 2 && argv[1][0] >= '0' && argv[1][0] <= '9') dev_id = (u32)(argv[1][0] - '0');
        static OliveDiskLayout s_lay;
        OliveStorLayoutReq lr = { .dev_id = dev_id, .pad = 0, .layout_ptr = (u64)&s_lay };
        if (sys_storage_ctl(INIT_CAP_SYSINFO, OLIVE_STOR_OP_DISK_LAYOUT, (u64)&lr) != OLIVE_OK) {
            sout("  partls: disk not found\n");
        } else {
            sout("  dev="); sout_u64(s_lay.dev_id);
            sout(" size="); sout_u64(s_lay.size_mb); sout(" MiB");
            sout(" sec="); sout_u64(s_lay.sector_size);
            sout(" gpt_lba="); sout_u64(s_lay.gpt_lba_size);
            sout(s_lay.read_only ? " RO" : " RW");
            if (s_lay.has_linux) sout(" [LINUX PROTECTED]");
            if (s_lay.has_esp) { sout(" esp=p"); sout_u64(s_lay.esp_part_idx); }
            sout("\n");
            if (s_lay.esp_bootloaders[0]) {
                sout("  ESP bootloaders: "); sout(s_lay.esp_bootloaders); sout("\n");
            }
            for (u32 i = 0; i < s_lay.part_count; i++) {
                const OlivePartEntry *pe = &s_lay.parts[i];
                sout("    p"); sout_u64(pe->part_idx);
                sout("  "); sout_u64(pe->size_mb); sout(" MiB  ");
                sout(pe->fs_hint);
                sout(pe->is_protected ? " [LOCKED]" : " [OLIVE]");
                if (pe->mounted_vol != 0xFFFFFFFFU) { sout(" vol"); sout_u64(pe->mounted_vol); }
                if (pe->name[0]) { sout(" \""); sout(pe->name); sout("\""); }
                sout("\n");
            }
            for (u32 i = 0; i < s_lay.gap_count; i++) {
                sout("    FREE  "); sout_u64(s_lay.gaps[i].size_mb);
                sout(" MiB  lba="); sout_u64(s_lay.gaps[i].first_lba);
                sout(".."); sout_u64(s_lay.gaps[i].last_lba); sout("\n");
            }
        }
    } else if (u_strcmp(c, "stortest") == 0 || u_strcmp(c, "storguardtest") == 0) {
        bool is_guard = (u_strcmp(c, "storguardtest") == 0);
        bool expect_corrupt = (is_guard && argc >= 3 && u_strcmp(argv[2], "corrupt") == 0);
        u32 dev_id = (argc >= 2 && argv[1][0] >= '0' && argv[1][0] <= '9') ? (u32)(argv[1][0] - '0') : 0U;
        const char *pfx = is_guard ? "[STORGUARD]" : "[STORTEST]";
        static OliveSysInfo s_sys;
        static OliveStorageInfo s_si;
        static OliveDiskLayout s_lay;
        sh_zero(&s_sys, sizeof(s_sys));
        bool ok_cpu = false;
        if (sys_sysinfo(INIT_CAP_SYSINFO, &s_sys) == OLIVE_OK) {
            ok_cpu = ((s_sys.features & OLIVE_FEAT_HYPERVISOR) != 0);
            for (usize i = 0; !ok_cpu && s_sys.cpu_brand[i]; i++) {
                if (s_sys.cpu_brand[i] == 'Q' && s_sys.cpu_brand[i + 1] == 'E' &&
                    s_sys.cpu_brand[i + 2] == 'M' && s_sys.cpu_brand[i + 3] == 'U') ok_cpu = true;
            }
        }
        sh_zero(&s_si, sizeof(s_si));
        bool ok_d = false;
        if (ok_cpu && sys_storage_info(INIT_CAP_SYSINFO, &s_si) == OLIVE_OK && dev_id < s_si.disk_count) {
            const OliveDiskInfo *di = &s_si.disks[dev_id];
            bool qm = false;
            for (usize i = 0; di->model[i]; i++) {
                if (di->model[i] == 'Q' && di->model[i + 1] == 'E' &&
                    di->model[i + 2] == 'M' && di->model[i + 3] == 'U') { qm = true; break; }
            }
            ok_d = (!di->read_only && di->size_mb <= 512U && qm);
        }
        if (!ok_cpu || !ok_d) {
            sout(pfx); sout(" REFUSED: not a disposable <=512 MiB QEMU disk\n");
        } else if (expect_corrupt) {
            OliveStorLayoutReq lr = { .dev_id = dev_id, .pad = 0, .layout_ptr = (u64)&s_lay };
            if (sys_storage_ctl(INIT_CAP_SYSINFO, OLIVE_STOR_OP_DISK_LAYOUT, (u64)&lr) != OLIVE_OK ||
                !s_lay.has_gpt || s_lay.gpt_valid) {
                sout("[STORGUARD] REFUSED: disk GPT is not corrupted\n");
            } else {
                OlivePartCreateReq pc; sh_zero(&pc, sizeof(pc));
                pc.dev_id = dev_id; pc.start_lba = 264192ULL; pc.size_mb = 64; pc.format_fat32 = 1;
                OlivePartTargetReq pt = { .dev_id = dev_id, .part_idx = 1 };
                OlivePartFormatReq pf; sh_zero(&pf, sizeof(pf)); pf.dev_id = dev_id; pf.part_idx = 1;
                if (sys_storage_ctl(INIT_CAP_SYSINFO, OLIVE_STOR_OP_PART_CREATE, (u64)&pc) == OLIVE_ERR_INVAL &&
                    sys_storage_ctl(INIT_CAP_SYSINFO, OLIVE_STOR_OP_PART_DELETE, (u64)&pt) == OLIVE_ERR_INVAL &&
                    sys_storage_ctl(INIT_CAP_SYSINFO, OLIVE_STOR_OP_PART_FORMAT, (u64)&pf) == OLIVE_ERR_INVAL) {
                    sout("[STORGUARD] PASS: corrupted GPT entry-array CRC rejected\n");
                } else {
                    sout("[STORGUARD] FAIL: corrupted GPT mutation not rejected\n");
                }
            }
        } else {
            u32 esp_vol = 0xFFFFFFFFU;
            for (u32 v = 0; v < s_si.vol_count; v++) {
                if (s_si.vols[v].dev_id == dev_id && s_si.vols[v].is_esp) { esp_vol = v; break; }
            }
            const char *spath = is_guard ? "/OLIVE_GUARD_DISPOSABLE_IMAGE.TAG" : "/OLIVE_DISPOSABLE_TEST_DISK.TAG";
            const char *sbody = is_guard ? "OLIVE_QEMU_GUARD_TEST_ONLY\n" : "OLIVE_QEMU_DISPOSABLE_TEST_IMAGE\n";
            char sbuf[64]; sh_zero(sbuf, sizeof(sbuf));
            usize slen = u_strlen(sbody);
            bool sent_ok = (esp_vol != 0xFFFFFFFFU) &&
                           (sh_stor_read(NULL, esp_vol, spath, 0, sbuf, sizeof(sbuf) - 1) == (i64)slen);
            for (usize i = 0; sent_ok && i < slen; i++) {
                if (sbuf[i] != sbody[i]) sent_ok = false;
            }
            if (!sent_ok) {
                sout(pfx); sout(" REFUSED: missing disposable sentinel "); sout(spath); sout("\n");
            } else if (is_guard) {
                OliveStorLayoutReq lr = { .dev_id = dev_id, .pad = 0, .layout_ptr = (u64)&s_lay };
                if (sys_storage_ctl(INIT_CAP_SYSINFO, OLIVE_STOR_OP_DISK_LAYOUT, (u64)&lr) != OLIVE_OK ||
                    !s_lay.gpt_valid || !s_lay.has_linux || !s_lay.has_esp) {
                    sout("[STORGUARD] FAIL: invalid disposable guard disk layout\n");
                } else {
                    u32 linux_idx = 0, esp_idx = s_lay.esp_part_idx;
                    for (u32 i = 0; i < s_lay.part_count; i++) {
                        if (s_lay.parts[i].kind == OLIVE_PART_LINUX_FS) linux_idx = s_lay.parts[i].part_idx;
                    }
                    OlivePartTargetReq td = { .dev_id = dev_id, .part_idx = linux_idx };
                    OlivePartFormatReq tf; sh_zero(&tf, sizeof(tf)); tf.dev_id = dev_id; tf.part_idx = linux_idx;
                    OlivePartTargetReq te = { .dev_id = dev_id, .part_idx = esp_idx };
                    OlivePartFormatReq tef; sh_zero(&tef, sizeof(tef)); tef.dev_id = dev_id; tef.part_idx = esp_idx;
                    OliveInitGptReq ti; sh_zero(&ti, sizeof(ti)); ti.dev_id = dev_id;
                    const char *bad = "CLOBBER";
                    OliveStorWriteReq bw1, bw2;
                    sh_zero(&bw1, sizeof(bw1)); bw1.vol_id = esp_vol; bw1.len = 7;
                    bw1.flags = OLIVE_WRITE_CREATE | OLIVE_WRITE_TRUNC; bw1.buf_ptr = (u64)bad;
                    psh_copy_lim(bw1.path, "/EFI/ubuntu/grubx64.efi", sizeof(bw1.path));
                    sh_zero(&bw2, sizeof(bw2)); bw2.vol_id = esp_vol; bw2.len = 7;
                    bw2.flags = OLIVE_WRITE_CREATE | OLIVE_WRITE_TRUNC; bw2.buf_ptr = (u64)bad;
                    psh_copy_lim(bw2.path, "/EFI/BOOT/BOOTX64.EFI", sizeof(bw2.path));
                    if (sys_storage_ctl(INIT_CAP_SYSINFO, OLIVE_STOR_OP_PART_DELETE, (u64)&td) == OLIVE_ERR_ACCESS &&
                        sys_storage_ctl(INIT_CAP_SYSINFO, OLIVE_STOR_OP_PART_FORMAT, (u64)&tf) == OLIVE_ERR_ACCESS &&
                        sys_storage_ctl(INIT_CAP_SYSINFO, OLIVE_STOR_OP_PART_DELETE, (u64)&te) == OLIVE_ERR_ACCESS &&
                        sys_storage_ctl(INIT_CAP_SYSINFO, OLIVE_STOR_OP_PART_FORMAT, (u64)&tef) == OLIVE_ERR_ACCESS &&
                        sys_storage_ctl(INIT_CAP_SYSINFO, OLIVE_STOR_OP_INIT_GPT, (u64)&ti) == OLIVE_ERR_ACCESS &&
                        sys_storage_ctl(INIT_CAP_SYSINFO, OLIVE_STOR_OP_WRITE, (u64)&bw1) == OLIVE_ERR_ACCESS &&
                        sys_storage_ctl(INIT_CAP_SYSINFO, OLIVE_STOR_OP_WRITE, (u64)&bw2) == OLIVE_ERR_ACCESS) {
                        sout("[STORGUARD] PASS: disposable guard checks refused safely\n");
                    } else {
                        sout("[STORGUARD] FAIL: guard breach detected\n");
                    }
                }
            } else {
                OliveStorLayoutReq lr = { .dev_id = dev_id, .pad = 0, .layout_ptr = (u64)&s_lay };
                if (sys_storage_ctl(INIT_CAP_SYSINFO, OLIVE_STOR_OP_DISK_LAYOUT, (u64)&lr) != OLIVE_OK ||
                    !s_lay.gpt_valid || !s_lay.has_linux || !s_lay.has_esp || s_lay.read_only) {
                    sout("[STORTEST] FAIL: invalid target disk layout\n");
                } else {
                    i64 new_p = 0;
                    if (s_lay.gap_count > 0) {
                        OlivePartCreateReq pc; sh_zero(&pc, sizeof(pc));
                        pc.dev_id = dev_id; pc.format_fat32 = 1;
                        pc.start_lba = s_lay.gaps[0].first_lba; pc.size_mb = 64;
                        psh_copy_lim(pc.name, "Olive OS Data", sizeof(pc.name));
                        psh_copy_lim(pc.label, "OLIVE-DATA", sizeof(pc.label));
                        new_p = sys_storage_ctl(INIT_CAP_SYSINFO, OLIVE_STOR_OP_PART_CREATE, (u64)&pc);
                    }
                    (void)sys_storage_info(INIT_CAP_SYSINFO, &s_si);
                    u32 data_vol = 0xFFFFFFFFU;
                    for (u32 v = 0; v < s_si.vol_count; v++) {
                        if (s_si.vols[v].dev_id == dev_id && s_si.vols[v].is_olive_data) data_vol = v;
                    }
                    bool wok = false;
                    if (new_p > 0 && data_vol != 0xFFFFFFFFU) {
                        (void)sh_stor_mkdir(NULL, data_vol, "/OliveNotes");
                        const char *pmsg = "PERSISTENT_OLIVE_DATA_OK\n";
                        i64 w1 = sh_stor_write(NULL, data_vol, "/OliveNotes/PersistCheck.txt", 0, pmsg, u_strlen(pmsg),
                                               OLIVE_WRITE_CREATE | OLIVE_WRITE_TRUNC);
                        i64 sy = sh_stor_sync(NULL, data_vol, dev_id);
                        wok = (w1 == (i64)u_strlen(pmsg) && sy == OLIVE_OK);
                    }
                    if (wok) sout("[STORTEST] PASS: disposable QEMU disk test ok\n");
                    else sout("[STORTEST] FAIL: disposable QEMU disk write failed\n");
                }
            }
        }
    }
    else if (u_strcmp(c, "savelog") == 0) {
        sout("Saving boot log via warm reset...\n");
        shell_reap_active_child();
        sys_cap_close(INIT_CAP_RAMFS);
        sys_reboot_mode(INIT_CAP_SYSINFO, OLIVE_REBOOT_SAVELOG);
    } else if (u_strcmp(c, "testpanic") == 0) {
        shell_reap_active_child();
        sys_cap_close(INIT_CAP_RAMFS);
        sys_reboot_mode(INIT_CAP_SYSINFO, OLIVE_REBOOT_TEST_PANIC);
    } else if (u_strcmp(c, "testcorrupt") == 0) {
        shell_reap_active_child();
        sys_cap_close(INIT_CAP_RAMFS);
        sys_reboot_mode(INIT_CAP_SYSINFO, OLIVE_REBOOT_TEST_CORRUPT);
    } else if (u_strcmp(c, "testpartial") == 0) {
        shell_reap_active_child();
        sys_cap_close(INIT_CAP_RAMFS);
        sys_reboot_mode(INIT_CAP_SYSINFO, OLIVE_REBOOT_TEST_PARTIAL);
    }
    else if (u_strcmp(c, "write") == 0) {
        if (argc < 3) { sout("  usage: write <file> <text>\n"); }
        else {
            char body[256]; body[0] = 0;
            for (int i = 2; i < argc; i++) {
                if (i > 2) psh_cat_lim(body, " ", sizeof(body));
                psh_cat_lim(body, argv[i], sizeof(body));
            }
            psh_cat_lim(body, "\n", sizeof(body));
            if (rfs_write(NULL, argv[1], body, u_strlen(body)) == OLIVE_OK) sout("  saved\n");
            else sout("  write failed\n");
        }
    } else if (u_strcmp(c, "ipcbench") == 0) cmd_ipcbench();
    else if (u_strcmp(c, "fputest") == 0) cmd_fputest();
    else if (u_strcmp(c, "ecsectest") == 0) {
        OliveCapStat st;
        sh_zero(&st, sizeof(st));
        bool ok = (sys_cap_stat(INIT_CAP_SYSINFO, &st) == OLIVE_OK &&
                   (st.rights & RIGHT_EC_CONFIG) == 0);
        i64 pn = sys_diag_text(INIT_CAP_SYSINFO, OLIVE_DIAG_PCI, g_diag, sizeof(g_diag) - 1);
        u64 pci_bar = 0;
        for (i64 i = 0; i + 7 < pn; i++) {
            if (g_diag[i] == 'b' && g_diag[i + 1] == 'a' && g_diag[i + 2] == 'r' &&
                g_diag[i + 3] == '0' && g_diag[i + 4] == '=' && g_diag[i + 5] == '0' &&
                g_diag[i + 6] == 'x') {
                u64 v = 0;
                i64 p = i + 7;
                while (p < pn) {
                    char ch = g_diag[p];
                    u64 d;
                    if (ch >= '0' && ch <= '9') d = (u64)(ch - '0');
                    else if (ch >= 'a' && ch <= 'f') d = (u64)(ch - 'a' + 10);
                    else if (ch >= 'A' && ch <= 'F') d = (u64)(ch - 'A' + 10);
                    else break;
                    v = (v << 4) | d;
                    p++;
                }
                if (v >= 0x100000ULL) { pci_bar = v; break; }
            }
        }
        static OliveAcpiInfo s_ai;
        sh_zero(&s_ai, sizeof(s_ai));
        u64 mcfg_base = 0;
        bool has_mcfg = (sys_acpi_info(INIT_CAP_SYSINFO, &s_ai) == OLIVE_OK && s_ai.valid &&
                         uacpi_find_mcfg_base(INIT_CAP_SYSINFO, &s_ai, &mcfg_base));
        u32 val = 0;
        OliveAcpiEcIndexReq rd_port = { 1, 0, 1, 0xE0, 4, 0x0260ULL };
        i64 rc = sys_acpi_ctl(INIT_CAP_SYSINFO, OLIVE_ACPI_OP_EC_INDEX_READ, (u64)(uintptr_t)&rd_port, (u64)(uintptr_t)&val);
        ok = ok && (rc == OLIVE_ERR_ACCESS || rc == OLIVE_ERR_NOTFOUND);
        OliveAcpiEcIndexRegReq reg_port = { 1, 0, 1, 0, 0, 0x0260ULL };
        ok = ok && (sys_acpi_ctl(INIT_CAP_SYSINFO, OLIVE_ACPI_OP_EC_INDEX_REG, (u64)(uintptr_t)&reg_port, 0) == OLIVE_ERR_ACCESS);
        if (pci_bar != 0) {
            OliveAcpiEcIndexReq rd_bar = { 0, 0, 1, 0xE0, 4, pci_bar };
            rc = sys_acpi_ctl(INIT_CAP_SYSINFO, OLIVE_ACPI_OP_EC_INDEX_READ, (u64)(uintptr_t)&rd_bar, (u64)(uintptr_t)&val);
            ok = ok && (rc == OLIVE_ERR_ACCESS || rc == OLIVE_ERR_NOTFOUND);
            OliveAcpiEcIndexRegReq reg_bar = { 0, 0, 1, 0, 0, pci_bar };
            ok = ok && (sys_acpi_ctl(INIT_CAP_SYSINFO, OLIVE_ACPI_OP_EC_INDEX_REG, (u64)(uintptr_t)&reg_bar, 0) == OLIVE_ERR_ACCESS);
            OliveAcpiEcMapReq map_bar = { pci_bar, 256U, 0U };
            ok = ok && (sys_acpi_ctl(INIT_CAP_SYSINFO, OLIVE_ACPI_OP_EC_MEM_MAP, (u64)(uintptr_t)&map_bar, 0) == OLIVE_ERR_ACCESS);
        } else {
            ok = false;
        }
        if (has_mcfg) {
            OliveAcpiEcMapReq map_mcfg = { mcfg_base, 256U, 0U };
            ok = ok && (sys_acpi_ctl(INIT_CAP_SYSINFO, OLIVE_ACPI_OP_EC_MEM_MAP, (u64)(uintptr_t)&map_mcfg, 0) == OLIVE_ERR_ACCESS);
        }
        OliveAcpiEcIndexRegReq reg_dup = { 1, 0, 1, 0, 0, 0x0250ULL };
        OliveAcpiEcMapReq map_dup = { 0xFE000000ULL, 256U, 0U };
        ok = ok && (sys_acpi_ctl(INIT_CAP_SYSINFO, OLIVE_ACPI_OP_EC_INDEX_REG, (u64)(uintptr_t)&reg_dup, 0) == OLIVE_ERR_ACCESS);
        ok = ok && (sys_acpi_ctl(INIT_CAP_SYSINFO, OLIVE_ACPI_OP_EC_MEM_MAP, (u64)(uintptr_t)&map_dup, 0) == OLIVE_ERR_ACCESS);
        ok = ok && (sys_acpi_ctl(INIT_CAP_SYSINFO, OLIVE_ACPI_OP_EC_LOCK, 0, 0) == OLIVE_ERR_ACCESS);
        sout(ok ? "[ECSECTEST] PASS: shell refused another port, PCI device BAR, PCIe MCFG, and second registration\n"
                : "[ECSECTEST] FAIL: shell EC boundary check failed\n");
    } else if (u_strcmp(c, "ssh-keygen") == 0) {
        i64 vmo = sys_vmo_create(OLIVE_SSH_VMO_SIZE);
        u64 va = 0;
        if (vmo > 0 && sys_vmo_map((u32)vmo, 0, VMO_PROT_READ | VMO_PROT_WRITE, &va) == OLIVE_OK) {
            OliveMsg tx, rx;
            sh_zero(&tx, sizeof(tx));
            tx.tag = NET_OP_SSH_KEYGEN; tx.cap_count = 1; tx.caps[0] = (u32)vmo;
            if (sys_chan_send(INIT_CAP_NETD, &tx) == OLIVE_OK &&
                sys_chan_recv(INIT_CAP_NETD, &rx) == OLIVE_OK && rx.tag == NET_TAG_OK) {
                OliveSshKeygenResp *kr = &((OliveSshVmo *)va)->keygen;
                sout("  Generated Ed25519 key: "); sout(kr->fingerprint); sout("\n");
                sout("  "); sout(kr->openssh_pub); sout("\n");
                volatile u8 *vp = (volatile u8 *)kr->seed;
                for (usize zi = 0; zi < 32; zi++) vp[zi] = 0;
            } else {
                sout("ssh-keygen: netd unavailable\n");
            }
            sys_vmo_unmap(va, OLIVE_SSH_VMO_SIZE);
            sys_cap_close((u32)vmo);
        } else {
            if (vmo > 0) sys_cap_close((u32)vmo);
            sout("ssh-keygen: VMO alloc failed\n");
        }
    } else if (u_strcmp(c, "ssh") == 0) {
        if (argc < 2) {
            sout("  usage: ssh [-p port] [-l user] [user@]host [command...]\n");
        } else {
            sout("  ssh: use Olive Desktop Terminal for interactive SSH sessions\n");
        }
    }
    else handled = false;

    g_hook_out = po; g_hook_err = pe;
    return handled ? 0 : -1;
}

static const char *const k_shell_native_cmds[] = {
    "help", "acpi", "pm", "suspend", "sysinfo", "mem", "cpus", "lspci", "usb", "caps", "ps",
    "klog", "ramprobe", "bootlog", "lsblk", "sync", "partls", "stortest",
    "storguardtest", "savelog", "write", "ipcbench", "fputest", "ecsectest",
    "ssh", "ssh-keygen",
    NULL
};

static bool shell_native_complete(void *ctx, const char *cmd, int arg_idx,
                                  const char *prev_arg, const char *prefix,
                                  void (*add_item)(void *add_ctx, const char *text, bool is_dir, bool add_space),
                                  void *add_ctx) {
    (void)ctx; (void)prev_arg;
    usize plen = u_strlen(prefix);
    if (u_strcmp(cmd, "acpi") == 0 && arg_idx == 1) {
        static const char *const k_acpi[] = { "info", "tables", "devices", "battery", "batdebug", "lid", "liddebug", NULL };
        for (int i = 0; k_acpi[i]; i++) {
            if (plen == 0 || psh_strncmp(k_acpi[i], prefix, plen) == 0) {
                add_item(add_ctx, k_acpi[i], false, true);
            }
        }
        return true;
    }
    if (u_strcmp(cmd, "storguardtest") == 0 && arg_idx == 2) {
        if (plen == 0 || psh_strncmp("corrupt", prefix, plen) == 0) {
            add_item(add_ctx, "corrupt", false, true);
        }
        return true;
    }
    return false;
}

static void replace_line(char *line, usize *len, const char *replacement) {
    while (*len > 0) { (*len)--; u_print("\b \b"); }
    usize i = 0;
    for (; replacement[i] && i + 1 < 512; i++) line[i] = replacement[i];
    line[i] = 0;
    *len = i;
    u_print(line);
}

static OliveClipStore g_sh_clip;

static i64 sh_clip_set(void *ctx, const char *data, usize len, const char *mime, u32 flags) {
    (void)ctx;
    return clip_set(&g_sh_clip, data, len, mime, flags, OLIVE_CLIP_SRC_SYSTEM, sys_get_time_ns(), NULL);
}
static i64 sh_clip_get(void *ctx, u32 idx, char *out, usize cap, char *mime_out, usize mime_cap, u32 *out_flags, u32 *out_seq) {
    (void)ctx;
    return clip_get(&g_sh_clip, idx, out, cap, mime_out, mime_cap, out_flags, out_seq, sys_get_time_ns());
}
static i64 sh_clip_clear(void *ctx, bool all_history) {
    (void)ctx;
    clip_clear(&g_sh_clip, all_history);
    return OLIVE_OK;
}
static i32 sh_clip_list(void *ctx, OliveClipMeta *out, i32 max_items) {
    (void)ctx;
    if (!out || max_items <= 0) return 0;
    return (i32)clip_list(&g_sh_clip, out, (u32)max_items, sys_get_time_ns());
}
static i64 sh_clip_select(void *ctx, u32 idx, u32 action) {
    (void)ctx;
    return clip_select(&g_sh_clip, idx, action, sys_get_time_ns());
}
static bool sh_clip_info(void *ctx, u32 *out_seq, u32 *out_count, u32 *out_len) {
    (void)ctx;
    clip_info(&g_sh_clip, sys_get_time_ns(), out_seq, out_count, out_len);
    return true;
}

int main(void) {
    clip_init(&g_sh_clip);
    {
        static UAcpiState s_boot_ac;
        if (uacpi_query(INIT_CAP_SYSINFO, &s_boot_ac)) {
            (void)uacpi_sync_lid_map_to_kernel(INIT_CAP_SYSINFO, &s_boot_ac);
        }
    }
    PosixShOps ops;
    sh_zero(&ops, sizeof(ops));
    ops.clip_set = sh_clip_set;
    ops.clip_get = sh_clip_get;
    ops.clip_clear = sh_clip_clear;
    ops.clip_list = sh_clip_list;
    ops.clip_select = sh_clip_select;
    ops.clip_info = sh_clip_info;
    ops.write_out = sh_write_out;
    ops.clear_screen = sh_clear;
    ops.fs_list = rfs_list;
    ops.fs_read = rfs_read;
    ops.fs_write = rfs_write;
    ops.fs_remove = rfs_rm;
    ops.fs_mkdir = rfs_mkdir;
    ops.fs_chmod = rfs_chmod;
    ops.stor_info = sh_stor_info;
    ops.stor_list = sh_stor_list;
    ops.stor_read = sh_stor_read;
    ops.stor_write = sh_stor_write;
    ops.stor_mkdir = sh_stor_mkdir;
    ops.stor_unlink = sh_stor_unlink;
    ops.stor_rename = sh_stor_rename;
    ops.stor_sync = sh_stor_sync;
    ops.get_sysinfo = sh_sysinfo;
    ops.get_diag = sh_diag;
    ops.get_time_ns = sh_time;
    ops.get_time_info = sh_time_info;
    ops.set_timezone = sh_set_tz;
    ops.set_wall_time = sh_set_wall;
    ops.sleep_ms = sh_sleep;
    ops.get_pid = sh_pid;
    ops.power_action = sh_power;
    ops.launch_vi = shell_launch_vi;
    ops.exec_elf = shell_exec_elf;
    ops.native_hook = shell_native_hook;
    ops.native_cmds = k_shell_native_cmds;
    ops.native_complete = shell_native_complete;
    psh_init(&g_sh, &ops);

    u_print("\n[SHELL] Olive Ring 3 POSIX shell online (type 'help' for commands)\n");

    char line[512];
    char prompt[48];
    for (;;) {
        psh_prompt(&g_sh, prompt, sizeof(prompt));
        u_print(prompt);
        usize len = 0;
        u32 hist_pos = psh_hist_count(&g_sh);
        int esc_state = 0;

        for (;;) {
            char ch = 0;
            i64 n = sys_console_read(INIT_CAP_CONSOLE, &ch, 1);
            if (n <= 0) continue;

            if (esc_state == 1) { esc_state = (ch == '[') ? 2 : 0; continue; }
            if (esc_state == 2) {
                esc_state = 0;
                u32 hc = psh_hist_count(&g_sh);
                if (ch == 'A' && hist_pos > 0) {
                    hist_pos--;
                    replace_line(line, &len, psh_hist_get(&g_sh, hist_pos));
                } else if (ch == 'B') {
                    if (hist_pos + 1 < hc) {
                        hist_pos++;
                        replace_line(line, &len, psh_hist_get(&g_sh, hist_pos));
                    } else {
                        hist_pos = hc;
                        replace_line(line, &len, "");
                    }
                }
                continue;
            }
            if (ch == 27) { esc_state = 1; continue; }
            if (ch == '\t') {
                static PshCompleteResult s_comp;
                static PshBuf s_list;
                line[len] = 0;
                usize old_len = len;
                usize cur = len;
                psh_complete(&g_sh, line, cur, &s_comp);
                PshCompAction act = psh_complete_apply(&s_comp, line, sizeof(line), &len, &cur);
                if (act == PSH_COMP_UNIQUE || act == PSH_COMP_EXTENDED) {
                    while (old_len > 0) { old_len--; u_print("\b \b"); }
                    u_print(line);
                } else if (act == PSH_COMP_LIST) {
                    u_print("\n");
                    psh_complete_format_list(&s_comp, 76, &s_list);
                    u_print(s_list.data);
                    u_print(prompt);
                    u_print(line);
                }
                continue;
            }
            if (ch == '\n' || ch == '\r') { u_print("\n"); line[len] = 0; break; }
            if (ch == '\b' || ch == 127) {
                if (len > 0) { len--; u_print("\b \b"); }
                continue;
            }
            if (ch >= 0x20 && ch <= 0x7E && len + 1 < sizeof(line)) {
                line[len++] = ch;
                char echo[2] = { ch, 0 };
                u_print(echo);
            }
        }
        psh_hist_push(&g_sh, line);
        (void)psh_exec(&g_sh, line);
    }
}
