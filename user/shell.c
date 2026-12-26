#include "olive.h"
#include "lib/acpi_user.h"
#include <olive/ramfs.h>

static char g_diag[4096];
static u8 g_bench_stack[16384] __attribute__((aligned(16)));
static u32 g_bench_ep = 0;
static const u32 BENCH_ITERS = 500;

#define HIST_MAX 12
static char g_hist[HIST_MAX][128];
static u32 g_hist_count = 0;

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
    if (n < 0) {
        u_print("error: diag failed\n");
        return;
    }
    g_diag[n] = 0;
    u_print(g_diag);
}

static void cmd_sysinfo(void) {
    OliveSysInfo si;
    if (sys_sysinfo(INIT_CAP_SYSINFO, &si) != OLIVE_OK) {
        u_print("error: sysinfo failed\n");
        return;
    }
    u_print("  Vendor:  "); u_print(si.cpu_vendor); u_print("\n");
    u_print("  CPU:     "); u_print(si.cpu_brand[0] ? si.cpu_brand : "unknown"); u_print("\n");
    u_print("  Cores:   "); u_print_u64(si.cpu_count); u_print(" online\n");
    u_print("  Memory:  "); u_print_u64(si.free_mem_bytes / (1024 * 1024));
    u_print(" MiB free / "); u_print_u64(si.total_mem_bytes / (1024 * 1024)); u_print(" MiB total\n");
    u_print("  TSC:     "); u_print_u64(si.tsc_freq_hz / 1000000ULL); u_print(" MHz\n");
    u_print("  Display: "); u_print_u64(si.fb_width); u_print("x"); u_print_u64(si.fb_height); u_print("\n");
    u_print("  Feats:   ");
    if (si.features & OLIVE_FEAT_X2APIC)       u_print("x2APIC ");
    if (si.features & OLIVE_FEAT_HPET)         u_print("HPET ");
    if (si.features & OLIVE_FEAT_INV_TSC)      u_print("InvTSC ");
    if (si.features & OLIVE_FEAT_SMEP)         u_print("SMEP ");
    if (si.features & OLIVE_FEAT_SMAP)         u_print("SMAP ");
    if (si.features & OLIVE_FEAT_AVX2)         u_print("AVX2 ");
    u_print("\n");
}

static void cmd_ipcbench(void) {
    i64 ec = sys_ep_create();
    if (ec <= 0) {
        u_print("error: ep_create failed\n");
        return;
    }
    g_bench_ep = (u32)ec;
    u32 srv = 0;
    if (sys_thread_create(bench_server, (u64)(g_bench_stack + sizeof(g_bench_stack)),
                          0, &srv) != OLIVE_OK) {
        sys_cap_close(g_bench_ep);
        u_print("error: thread_create failed\n");
        return;
    }

    u64 t0 = sys_get_time_ns();
    for (u32 i = 0; i < BENCH_ITERS; i++) {
        OliveIpcMsg req = { .tag = i, .words = { i, 0x1234, 0, 0 } };
        OliveIpcMsg resp = { 0 };
        if (sys_ep_call(g_bench_ep, &req, &resp) != OLIVE_OK || resp.tag != i + 1) {
            u_print("error: ipcbench mismatch\n");
            break;
        }
    }
    u64 elapsed_ns = sys_get_time_ns() - t0;
    sys_thread_join(srv);
    sys_cap_close(srv);
    sys_cap_close(g_bench_ep);

    u64 avg_us = (elapsed_ns / BENCH_ITERS) / 1000ULL;
    u_print("  Endpoint IPC: "); u_print_u64(BENCH_ITERS);
    u_print(" round-trips in "); u_print_u64(elapsed_ns / 1000000ULL);
    u_print(" ms (avg "); u_print_u64(avg_us); u_print(" us/rt)\n");
}

static void cmd_fputest(void) {
    u64 in_lo = 0x1122334455667788ULL;
    u64 in_hi = 0x99AABBCCDDEEFF00ULL;
    u64 out_lo = 0, out_hi = 0;
    __asm__ volatile(
        "movq %0, %%xmm0\n\t"
        "movq %1, %%xmm1\n\t"
        "punpcklqdq %%xmm1, %%xmm0\n\t"
        :
        : "r"(in_lo), "r"(in_hi)
        : "xmm0", "xmm1"
    );
    sys_sleep_ms(30);
    __asm__ volatile(
        "movq %%xmm0, %0\n\t"
        "psrldq $8, %%xmm0\n\t"
        "movq %%xmm0, %1\n\t"
        : "=r"(out_lo), "=r"(out_hi)
        :
        : "xmm0"
    );
    if (out_lo == in_lo && out_hi == in_hi) {
        u_print("  SSE2 FXSAVE64 test: PASS\n");
    } else {
        u_print("  SSE2 FXSAVE64 test: FAIL\n");
    }
}

static void ramfs_drain_print(void) {
    for (;;) {
        OliveMsg resp;
        if (sys_chan_recv(INIT_CAP_RAMFS, &resp) != OLIVE_OK) {
            u_print("  ramfs error: channel closed\n");
            return;
        }
        if (resp.tag == RAMFS_TAG_DONE) return;
        if (resp.tag == RAMFS_TAG_ERR) {
            u_print("  ramfs error: ");
            if (resp.data_len > 0) sys_debug_write(INIT_CAP_CONSOLE, (const char *)resp.data, resp.data_len);
            u_print("\n");
            return;
        }
        if (resp.data_len > 0) {
            sys_debug_write(INIT_CAP_CONSOLE, (const char *)resp.data, resp.data_len);
        }
    }
}

static void cmd_ls(void) {
    OliveMsg req = { 0 };
    req.tag = RAMFS_OP_LIST;
    if (sys_chan_send(INIT_CAP_RAMFS, &req) != OLIVE_OK) {
        u_print("  ramfs unavailable\n");
        return;
    }
    ramfs_drain_print();
}

static void cmd_cat(const char *name) {
    while (*name == ' ') name++;
    if (!*name) { u_print("  usage: cat <file>\n"); return; }
    OliveMsg req = { 0 };
    req.tag = RAMFS_OP_READ;
    usize n = u_strlen(name);
    if (n > OLIVE_MSG_MAX_DATA) n = OLIVE_MSG_MAX_DATA;
    req.data_len = (u32)n;
    for (usize i = 0; i < n; i++) req.data[i] = (u8)name[i];
    if (sys_chan_send(INIT_CAP_RAMFS, &req) != OLIVE_OK) return;
    ramfs_drain_print();
}

static void cmd_write(const char *args) {
    while (*args == ' ') args++;
    const char *sp = args;
    while (*sp && *sp != ' ') sp++;
    usize nlen = (usize)(sp - args);
    while (*sp == ' ') sp++;
    if (nlen == 0 || nlen >= RAMFS_MAX_NAME || !*sp) {
        u_print("  usage: write <file> <text>\n");
        return;
    }
    OliveMsg req = { 0 };
    req.tag = RAMFS_OP_WRITE;
    req.data[0] = (u8)nlen;
    for (usize i = 0; i < nlen; i++) req.data[1 + i] = (u8)args[i];
    u32 pos = 1 + (u32)nlen;
    usize clen = u_strlen(sp);
    for (usize i = 0; i < clen && pos + 1 < OLIVE_MSG_MAX_DATA; i++) {
        req.data[pos++] = (u8)sp[i];
    }
    if (pos < OLIVE_MSG_MAX_DATA) req.data[pos++] = '\n';
    req.data_len = pos;
    if (sys_chan_send(INIT_CAP_RAMFS, &req) != OLIVE_OK) return;
    ramfs_drain_print();
}

static void cmd_rm(const char *name) {
    while (*name == ' ') name++;
    if (!*name) { u_print("  usage: rm <file>\n"); return; }
    OliveMsg req = { 0 };
    req.tag = RAMFS_OP_REMOVE;
    usize n = u_strlen(name);
    if (n > OLIVE_MSG_MAX_DATA) n = OLIVE_MSG_MAX_DATA;
    req.data_len = (u32)n;
    for (usize i = 0; i < n; i++) req.data[i] = (u8)name[i];
    if (sys_chan_send(INIT_CAP_RAMFS, &req) != OLIVE_OK) return;
    ramfs_drain_print();
}

static void hist_push(const char *line) {
    if (!*line) return;
    if (g_hist_count > 0 && u_strcmp(g_hist[(g_hist_count - 1) % HIST_MAX], line) == 0) return;
    char *dst = g_hist[g_hist_count % HIST_MAX];
    usize i = 0;
    for (; line[i] && i + 1 < 128; i++) dst[i] = line[i];
    dst[i] = 0;
    g_hist_count++;
}

static void replace_line(char *line, usize *len, const char *replacement) {
    while (*len > 0) {
        (*len)--;
        u_print("\b \b");
    }
    usize i = 0;
    for (; replacement[i] && i + 1 < 128; i++) line[i] = replacement[i];
    line[i] = 0;
    *len = i;
    u_print(line);
}

static void run_command(const char *line) {
    while (*line == ' ') line++;
    if (*line == 0) return;

    if (u_strcmp(line, "help") == 0) {
        u_print("  Commands: help sysinfo mem cpus lspci usb acpi caps ps klog ls cat write rm ipcbench fputest history uptime echo clear reboot shutdown\n");
    } else if (u_strcmp(line, "acpi") == 0) {
        static UAcpiState s_ac;
        if (uacpi_query(INIT_CAP_SYSINFO, &s_ac)) {
            uacpi_fmt_summary(&s_ac, g_diag, sizeof(g_diag) - 1);
            u_print(g_diag);
        } else {
            u_print("  ACPI unavailable\n");
        }
    } else if (u_strcmp(line, "sysinfo") == 0) {
        cmd_sysinfo();
    } else if (u_strcmp(line, "mem") == 0) {
        OliveSysInfo si;
        if (sys_sysinfo(INIT_CAP_SYSINFO, &si) == OLIVE_OK) {
            u_print("  RAM free="); u_print_u64(si.free_mem_bytes / (1024 * 1024));
            u_print(" MiB / total="); u_print_u64(si.total_mem_bytes / (1024 * 1024));
            u_print(" MiB\n");
        }
    } else if (u_strcmp(line, "cpus") == 0) {
        print_diag(OLIVE_DIAG_CPUS);
    } else if (u_strcmp(line, "lspci") == 0) {
        print_diag(OLIVE_DIAG_PCI);
    } else if (u_strcmp(line, "usb") == 0) {
        print_diag(OLIVE_DIAG_USB);
    } else if (u_strcmp(line, "caps") == 0) {
        print_diag(OLIVE_DIAG_CAPS);
    } else if (u_strcmp(line, "ps") == 0) {
        print_diag(OLIVE_DIAG_PROCS);
    } else if (u_strcmp(line, "klog") == 0) {
        print_diag(OLIVE_DIAG_KLOG);
    } else if (u_strcmp(line, "ls") == 0) {
        cmd_ls();
    } else if (u_strncmp(line, "cat ", 4) == 0) {
        cmd_cat(line + 4);
    } else if (u_strncmp(line, "write ", 6) == 0) {
        cmd_write(line + 6);
    } else if (u_strncmp(line, "rm ", 3) == 0) {
        cmd_rm(line + 3);
    } else if (u_strcmp(line, "ipcbench") == 0) {
        cmd_ipcbench();
    } else if (u_strcmp(line, "fputest") == 0) {
        cmd_fputest();
    } else if (u_strcmp(line, "history") == 0) {
        u32 n = g_hist_count < HIST_MAX ? g_hist_count : HIST_MAX;
        u32 start = g_hist_count > HIST_MAX ? g_hist_count - HIST_MAX : 0;
        for (u32 i = 0; i < n; i++) {
            u_print("  "); u_print_u64(i + 1); u_print("  ");
            u_print(g_hist[(start + i) % HIST_MAX]); u_print("\n");
        }
    } else if (u_strcmp(line, "uptime") == 0) {
        u64 s = sys_get_time_ns() / 1000000000ULL;
        u_print("  uptime: "); u_print_u64(s); u_print(" s\n");
    } else if (u_strncmp(line, "echo ", 5) == 0) {
        u_print(line + 5); u_print("\n");
    } else if (u_strcmp(line, "clear") == 0) {
        sys_console_clear(INIT_CAP_CONSOLE);
    } else if (u_strcmp(line, "reboot") == 0) {
        u_print("Rebooting...\n");
        sys_reboot(INIT_CAP_SYSINFO);
    } else if (u_strcmp(line, "shutdown") == 0) {
        u_print("Shutting down...\n");
        sys_poweroff(INIT_CAP_SYSINFO);
    } else {
        u_print("  unknown command: "); u_print(line); u_print(" (try 'help')\n");
    }
}

int main(void) {
    u_print("\n[SHELL] Olive Ring 3 shell online (type 'help' for commands)\n");

    char line[128];
    for (;;) {
        u_print("olive> ");
        usize len = 0;
        i32 hist_pos = (i32)g_hist_count;
        int esc_state = 0;

        for (;;) {
            char ch = 0;
            i64 n = sys_console_read(INIT_CAP_CONSOLE, &ch, 1);
            if (n <= 0) continue;

            if (esc_state == 1) { esc_state = (ch == '[') ? 2 : 0; continue; }
            if (esc_state == 2) {
                esc_state = 0;
                u32 oldest = g_hist_count > HIST_MAX ? g_hist_count - HIST_MAX : 0;
                if (ch == 'A' && hist_pos > (i32)oldest) {
                    hist_pos--;
                    replace_line(line, &len, g_hist[(u32)hist_pos % HIST_MAX]);
                } else if (ch == 'B') {
                    if (hist_pos < (i32)g_hist_count - 1) {
                        hist_pos++;
                        replace_line(line, &len, g_hist[(u32)hist_pos % HIST_MAX]);
                    } else {
                        hist_pos = (i32)g_hist_count;
                        replace_line(line, &len, "");
                    }
                }
                continue;
            }
            if (ch == 27) { esc_state = 1; continue; }

            if (ch == '\n' || ch == '\r') {
                u_print("\n");
                line[len] = 0;
                break;
            }
            if (ch == '\b') {
                if (len > 0) {
                    len--;
                    u_print("\b \b");
                }
                continue;
            }
            if (ch >= 0x20 && ch <= 0x7E && len + 1 < sizeof(line)) {
                line[len++] = ch;
                char echo[2] = { ch, 0 };
                u_print(echo);
            }
        }
        hist_push(line);
        run_command(line);
    }
}
