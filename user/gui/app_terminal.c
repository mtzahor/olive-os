#include "gui.h"
#include "../olive.h"
#include <olive/ramfs.h>

#define TERM_MAX_LINES 220
#define TERM_MAX_COLS  120
#define HIST_MAX       16

typedef struct {
    char text[TERM_MAX_COLS];
    u8   color; /* 0=primary, 1=accent, 2=muted, 3=info, 4=warn, 5=danger */
} TermLine;

static TermLine g_lines[TERM_MAX_LINES];
static u32 g_line_count = 0;
static i32 g_scroll = 0; /* 0 = pinned to bottom */

static char g_input[160];
static usize g_in_len = 0;
static usize g_in_cur = 0;

static char g_hist[HIST_MAX][160];
static i32  g_hist_cnt = 0;
static i32  g_hist_pos = -1;

static bool g_blink_on = true;
static u64  g_last_blink = 0;
static u8   g_cur_col_tag = 0;
static bool g_in_prompt_line = false;
static bool g_mirror_serial = true;

static void push_line(const char *s, u8 color) {
    if (g_line_count >= TERM_MAX_LINES) {
        for (u32 i = 1; i < TERM_MAX_LINES; i++) g_lines[i - 1] = g_lines[i];
        g_line_count = TERM_MAX_LINES - 1;
    }
    TermLine *ln = &g_lines[g_line_count++];
    g_strcpy_lim(ln->text, s, TERM_MAX_COLS);
    ln->color = color;
}

static void term_println_c(const char *s, u8 color) {
    /* Split on '\n' so diagnostic dumps wrap nicely into lines */
    char cur[TERM_MAX_COLS];
    usize p = 0;
    for (usize i = 0; s[i]; i++) {
        if (s[i] == '\n' || p + 1 >= TERM_MAX_COLS) {
            cur[p] = 0;
            push_line(cur, color);
            p = 0;
            if (s[i] != '\n') cur[p++] = s[i];
        } else if (s[i] != '\r') {
            cur[p++] = s[i];
        }
    }
    if (p > 0) {
        cur[p] = 0;
        push_line(cur, color);
    }
    if (g_mirror_serial) {
        u_print(s);
        usize sl = u_strlen(s);
        if (sl == 0 || s[sl - 1] != '\n') u_print("\n");
    }
    g_scroll = 0;
    g_in_prompt_line = false;
    (void)g_cur_col_tag;
}

void app_terminal_print(const char *s) {
    term_println_c(s, 0);
    u_print(s);
    wm_request_redraw();
}

static void print_diag(u32 kind, const char *hdr) {
    char buf[2048];
    g_memset(buf, 0, sizeof(buf));
    i64 n = sys_diag_text(INIT_CAP_SYSINFO, kind, buf, sizeof(buf));
    if (hdr) term_println_c(hdr, 1);
    if (n > 0) term_println_c(buf, 0);
    else term_println_c("  (unavailable)", 2);
}

static const char *skip_ws(const char *s) {
    while (*s == ' ' || *s == '\t') s++;
    return s;
}

static bool starts_with(const char *s, const char *pfx) {
    usize n = u_strlen(pfx);
    return u_strncmp(s, pfx, n) == 0 && (s[n] == 0 || s[n] == ' ');
}

static void cmd_ls(void) {
    if (!g_has_ramfs) { term_println_c("  ramfs unavailable", 4); return; }
    char names[RAMFS_MAX_FILES][24];
    u32 sizes[RAMFS_MAX_FILES];
    i64 cnt = ramfs_list_names(names, sizes, RAMFS_MAX_FILES);
    if (cnt <= 0) { term_println_c("  (empty)", 2); return; }
    for (i64 i = 0; i < cnt; i++) {
        char line[64];
        usize p = 0;
        g_append(line, &p, sizeof(line), "  ");
        g_append(line, &p, sizeof(line), names[i]);
        while (p < 26) line[p++] = ' ';
        p += g_fmt_u64(line + p, sizeof(line) - p, sizes[i]);
        g_append(line, &p, sizeof(line), " B");
        term_println_c(line, 0);
    }
}

static void cmd_cat(const char *name) {
    if (!*name) { term_println_c("  usage: cat <file>", 4); return; }
    char buf[RAMFS_MAX_FILE_SZ + 1];
    i64 n = ramfs_read_file(name, buf, sizeof(buf));
    if (n < 0) { term_println_c("  file not found", 5); return; }
    term_println_c(buf, 0);
}

static void cmd_write(const char *args) {
    const char *sp = args;
    while (*sp && *sp != ' ') sp++;
    if (!*args || !*sp) { term_println_c("  usage: write <file> <text>", 4); return; }
    char name[24];
    usize nlen = (usize)(sp - args);
    if (nlen >= sizeof(name)) nlen = sizeof(name) - 1;
    g_memcpy(name, args, nlen);
    name[nlen] = 0;
    const char *body = skip_ws(sp);
    if (ramfs_write_file(name, body, u_strlen(body)) == OLIVE_OK) {
        term_println_c("  saved to ramfs", 1);
        app_files_refresh();
    } else {
        term_println_c("  write failed", 5);
    }
}

static void cmd_rm(const char *name) {
    if (!*name) { term_println_c("  usage: rm <file>", 4); return; }
    if (ramfs_remove_file(name) == OLIVE_OK) {
        term_println_c("  removed", 1);
        app_files_refresh();
    } else {
        term_println_c("  file not found", 5);
    }
}

static u32 g_curl_vmo = 0;
static u64 g_curl_va = 0;

static void cmd_net(void) {
    char buf[2048];
    g_memset(buf, 0, sizeof(buf));
    if (sys_diag_text(INIT_CAP_SYSINFO, OLIVE_DIAG_NET, buf, sizeof(buf)) > 0) {
        term_println_c(buf, 0);
    }
    if (netd_get_status(&g_net_status)) {
        char ip_s[20], gw_s[20], dns_s[20];
        gui_fmt_ipv4(g_net_status.ip, ip_s, sizeof(ip_s));
        gui_fmt_ipv4(g_net_status.gateway, gw_s, sizeof(gw_s));
        gui_fmt_ipv4(g_net_status.dns, dns_s, sizeof(dns_s));
        char line[96];
        usize p = 0;
        g_append(line, &p, sizeof(line), "  IPv4="); g_append(line, &p, sizeof(line), ip_s);
        g_append(line, &p, sizeof(line), "  GW="); g_append(line, &p, sizeof(line), gw_s);
        g_append(line, &p, sizeof(line), "  DNS="); g_append(line, &p, sizeof(line), dns_s);
        g_append(line, &p, sizeof(line), g_net_status.tls_ready ? "  TLS1.3=OK" : "  TLS1.3=NO");
        term_println_c(line, 1);
    }
}

static const char *parse_wifi_token(const char *s, char *out, usize cap) {
    s = skip_ws(s);
    if (!*s) { out[0] = 0; return s; }
    usize p = 0;
    if (*s == '"') {
        s++;
        while (*s && *s != '"') {
            if (p + 1 < cap) out[p++] = *s;
            s++;
        }
        if (*s == '"') s++;
    } else {
        while (*s && *s != ' ' && *s != '\t') {
            if (p + 1 < cap) out[p++] = *s;
            s++;
        }
    }
    out[p] = 0;
    return s;
}

static void redact_wifi_cmd(const char *cmd, char *out, usize cap) {
    if (u_strncmp(cmd, "wifi connect ", 13) == 0) {
        char ssid[33], pass[65];
        const char *rest = parse_wifi_token(cmd + 13, ssid, sizeof(ssid));
        rest = parse_wifi_token(rest, pass, sizeof(pass));
        (void)rest;
        usize p = 0;
        g_append(out, &p, cap, "wifi connect ");
        g_append(out, &p, cap, ssid);
        if (pass[0]) g_append(out, &p, cap, " ***");
        return;
    }
    g_strcpy_lim(out, cmd, cap);
}

static void cmd_wifi(const char *arg) {
    const char *sub = skip_ws(arg);
    if (u_strcmp(sub, "scan") == 0) {
        term_println_c("  Scanning 2.4 GHz channels 1-13...", 3);
        wm_render();
        char buf[2048];
        g_memset(buf, 0, sizeof(buf));
        if (sys_diag_text(INIT_CAP_SYSINFO, OLIVE_DIAG_WIFI_SCAN, buf, sizeof(buf)) > 0) {
            term_println_c(buf, 0);
        } else {
            term_println_c("  wifi scan unavailable", 5);
        }
        return;
    }
    if (u_strcmp(sub, "disconnect") == 0) {
        OliveWifiCtl ctl;
        g_memset(&ctl, 0, sizeof(ctl));
        ctl.op = OLIVE_WIFI_OP_DISCONNECT;
        (void)sys_wifi_ctl(INIT_CAP_SYSINFO, &ctl);
        netd_get_status(&g_net_status);
        term_println_c(ctl.status[0] ? ctl.status : "  Disconnected", 3);
        return;
    }
    if (starts_with(sub, "connect")) {
        OliveWifiCtl ctl;
        g_memset(&ctl, 0, sizeof(ctl));
        ctl.op = OLIVE_WIFI_OP_CONNECT;
        const char *rest = parse_wifi_token(sub + 7, ctl.ssid, sizeof(ctl.ssid));
        (void)parse_wifi_token(rest, ctl.pass, sizeof(ctl.pass));
        if (!ctl.ssid[0]) {
            term_println_c("  usage: wifi connect <ssid> [password]", 4);
            return;
        }
        char line[128];
        usize p = 0;
        g_append(line, &p, sizeof(line), "  Connecting to '");
        g_append(line, &p, sizeof(line), ctl.ssid);
        g_append(line, &p, sizeof(line), "'...");
        term_println_c(line, 3);
        wm_render();

        i64 rc = sys_wifi_ctl(INIT_CAP_SYSINFO, &ctl);
        if (rc != OLIVE_OK) {
            p = 0;
            g_append(line, &p, sizeof(line), "  WiFi failed: ");
            g_append(line, &p, sizeof(line), ctl.status[0] ? ctl.status : "unknown error");
            term_println_c(line, 5);
            return;
        }
        p = 0;
        g_append(line, &p, sizeof(line), "  ");
        g_append(line, &p, sizeof(line), ctl.status[0] ? ctl.status : "Connected");
        term_println_c(line, 1);

        term_println_c("  Acquiring IPv4 via DHCP...", 3);
        wm_render();
        char derr[64];
        g_memset(derr, 0, sizeof(derr));
        if (netd_dhcp_acquire(&g_net_status, derr, sizeof(derr))) {
            char ip_s[20], gw_s[20], dns_s[20];
            gui_fmt_ipv4(g_net_status.ip, ip_s, sizeof(ip_s));
            gui_fmt_ipv4(g_net_status.gateway, gw_s, sizeof(gw_s));
            gui_fmt_ipv4(g_net_status.dns, dns_s, sizeof(dns_s));
            p = 0;
            g_append(line, &p, sizeof(line), "  DHCP OK: IPv4="); g_append(line, &p, sizeof(line), ip_s);
            g_append(line, &p, sizeof(line), "  GW="); g_append(line, &p, sizeof(line), gw_s);
            g_append(line, &p, sizeof(line), "  DNS="); g_append(line, &p, sizeof(line), dns_s);
            term_println_c(line, 1);
        } else {
            p = 0;
            g_append(line, &p, sizeof(line), "  DHCP failed: ");
            g_append(line, &p, sizeof(line), derr[0] ? derr : "timeout");
            term_println_c(line, 4);
        }
        return;
    }
    cmd_net();
}

static void cmd_ping(const char *host) {
    if (!*host) { term_println_c("  usage: ping <host|ip>", 4); return; }
    u32 ip = 0, rtt = 0;
    char err[64];
    if (netd_ping_host(host, &ip, &rtt, err, sizeof(err))) {
        char ip_s[20], line[80];
        gui_fmt_ipv4(ip, ip_s, sizeof(ip_s));
        usize p = 0;
        g_append(line, &p, sizeof(line), "  reply from ");
        g_append(line, &p, sizeof(line), ip_s);
        g_append(line, &p, sizeof(line), "  time=");
        p += g_fmt_u64(line + p, sizeof(line) - p, rtt);
        g_append(line, &p, sizeof(line), "ms");
        term_println_c(line, 1);
    } else {
        term_println_c(err[0] ? err : "  ping failed", 5);
    }
}

static void cmd_nslookup(const char *host) {
    if (!*host) { term_println_c("  usage: nslookup <host>", 4); return; }
    u32 ip = 0;
    if (netd_dns_lookup(host, &ip)) {
        char ip_s[20], line[80];
        gui_fmt_ipv4(ip, ip_s, sizeof(ip_s));
        usize p = 0;
        g_append(line, &p, sizeof(line), "  ");
        g_append(line, &p, sizeof(line), host);
        g_append(line, &p, sizeof(line), " -> ");
        g_append(line, &p, sizeof(line), ip_s);
        term_println_c(line, 1);
    } else {
        term_println_c("  DNS lookup failed", 5);
    }
}

static void cmd_curl(const char *url) {
    if (!*url) { term_println_c("  usage: curl <http|https://url>", 4); return; }
    if (g_curl_vmo == 0) {
        i64 v = sys_vmo_create(OLIVE_HTTP_VMO_SIZE);
        if (v <= 0) { term_println_c("  VMO alloc failed", 5); return; }
        g_curl_vmo = (u32)v;
        if (sys_vmo_map(g_curl_vmo, 0, VMO_PROT_READ | VMO_PROT_WRITE, &g_curl_va) != OLIVE_OK) {
            term_println_c("  VMO map failed", 5);
            return;
        }
    }
    OliveHttpResp *r = (OliveHttpResp *)g_curl_va;
    if (!netd_http_fetch_vmo(url, g_curl_vmo, r) || r->error_msg[0]) {
        term_println_c(r->error_msg[0] ? r->error_msg : "  fetch failed", 5);
        return;
    }
    char hdr[128];
    usize p = 0;
    g_append(hdr, &p, sizeof(hdr), "  HTTP ");
    p += g_fmt_i64(hdr + p, sizeof(hdr) - p, r->status_code);
    g_append(hdr, &p, sizeof(hdr), "  bytes=");
    p += g_fmt_u64(hdr + p, sizeof(hdr) - p, r->body_len);
    g_append(hdr, &p, sizeof(hdr), "  rtt=");
    p += g_fmt_u64(hdr + p, sizeof(hdr) - p, r->rtt_ms);
    g_append(hdr, &p, sizeof(hdr), "ms");
    if (r->is_https) {
        g_append(hdr, &p, sizeof(hdr), r->tls_cipher == 0x1301 ? "  TLS1.3/AES-128-GCM" : "  TLS1.3/ChaCha20");
    }
    term_println_c(hdr, 1);
    const char *body = (const char *)(g_curl_va + OLIVE_HTTP_BODY_OFF);
    char snip[240];
    usize sl = r->body_len < sizeof(snip) - 1 ? r->body_len : sizeof(snip) - 1;
    g_memcpy(snip, body, sl);
    snip[sl] = 0;
    term_println_c(snip, 0);
}

static void cmd_ipcbench(void) {
    u32 ca = 0, cb = 0;
    if (sys_chan_create(&ca, &cb) != OLIVE_OK) { term_println_c("  chan_create failed", 5); return; }
    OliveMsg tx, rx;
    g_memset(&tx, 0, sizeof(tx));
    tx.tag = 0x55;
    tx.data_len = 8;
    const u32 iters = 200;
    u64 t0 = sys_get_time_ns();
    for (u32 i = 0; i < iters; i++) {
        sys_chan_send(ca, &tx);
        sys_chan_recv(cb, &rx);
        sys_chan_send(cb, &rx);
        sys_chan_recv(ca, &tx);
    }
    u64 dt_ns = sys_get_time_ns() - t0;
    sys_cap_close(ca);
    sys_cap_close(cb);
    char line[80];
    usize p = 0;
    g_append(line, &p, sizeof(line), "  200 round-trips: ");
    p += g_fmt_u64(line + p, sizeof(line) - p, dt_ns / (iters * 1000ULL));
    g_append(line, &p, sizeof(line), " us/rt");
    term_println_c(line, 1);
}

static void cmd_fputest(void) {
    volatile double a = 3.14159265358979;
    volatile double b = 2.71828182845904;
    double c = a * b + 1.0;
    i64 check = (i64)(c * 1000.0);
    if (check == 9539) term_println_c("  SSE2/FPU PASS (pi*e+1 = 9.5397)", 1);
    else term_println_c("  SSE2/FPU FAIL", 5);
}

static void exec_cmd(const char *raw) {
    const char *cmd = skip_ws(raw);
    char shown[TERM_MAX_COLS];
    redact_wifi_cmd(cmd, shown, sizeof(shown));
    char echo[TERM_MAX_COLS];
    usize ep = 0;
    g_append(echo, &ep, sizeof(echo), "olive> ");
    g_append(echo, &ep, sizeof(echo), shown);
    push_line(echo, 1);
    u_print("olive> ");
    u_print(shown);
    u_print("\n");

    if (!*cmd) return;
    if (g_hist_cnt == 0 || u_strcmp(g_hist[g_hist_cnt - 1], shown) != 0) {
        if (g_hist_cnt >= HIST_MAX) {
            for (int i = 1; i < HIST_MAX; i++) g_strcpy_lim(g_hist[i - 1], g_hist[i], 160);
            g_hist_cnt = HIST_MAX - 1;
        }
        g_strcpy_lim(g_hist[g_hist_cnt++], shown, 160);
    }
    g_hist_pos = -1;

    if (u_strcmp(cmd, "help") == 0) {
        term_println_c("Core commands:", 1);
        term_println_c("  help  uname  sysinfo  uptime  mem  cpus  ps  caps", 0);
        term_println_c("Hardware & diagnostics:", 1);
        term_println_c("  lspci  lsusb  input  klog  ipcbench  fputest", 0);
        term_println_c("RAM filesystem (IPC to PID 2):", 1);
        term_println_c("  ls  cat <f>  write <f> <txt>  rm <f>", 0);
        term_println_c("Desktop & power:", 1);
        term_println_c("  open <browser|files|notes|calc|monitor|appearance>  theme <0-3>", 0);
        term_println_c("  wallpaper [list|N]  bootsplash  fps  clear", 0);
        term_println_c("Network & TLS 1.3:", 1);
        term_println_c("  net  wifi [scan|connect <ssid> [pass]|disconnect]", 0);
        term_println_c("  ping <host>  nslookup <host>  curl <url>  reboot  shutdown", 0);
        u_print("[SH] help displayed\n");
    } else if (u_strcmp(cmd, "clear") == 0) {
        g_line_count = 0;
        g_scroll = 0;
    } else if (u_strcmp(cmd, "uname") == 0) {
        term_println_c("Olive OS (rolling) x86_64 UEFI Capability Microkernel (RAM-only)", 3);
    } else if (u_strcmp(cmd, "sysinfo") == 0) {
        sys_sysinfo(INIT_CAP_SYSINFO, &g_sysinfo);
        char b[120];
        usize p = 0;
        g_append(b, &p, sizeof(b), "  CPU: ");
        g_append(b, &p, sizeof(b), g_sysinfo.cpu_brand[0] ? g_sysinfo.cpu_brand : g_sysinfo.cpu_vendor);
        term_println_c(b, 0);
        p = 0; b[0] = 0;
        g_append(b, &p, sizeof(b), "  Cores: ");
        p += g_fmt_u64(b + p, sizeof(b) - p, g_sysinfo.cpu_count);
        g_append(b, &p, sizeof(b), "  Display: ");
        p += g_fmt_u64(b + p, sizeof(b) - p, g_sysinfo.fb_width);
        g_append(b, &p, sizeof(b), "x");
        p += g_fmt_u64(b + p, sizeof(b) - p, g_sysinfo.fb_height);
        g_append(b, &p, sizeof(b), "  RAM: ");
        p += g_fmt_u64(b + p, sizeof(b) - p, g_sysinfo.total_mem_bytes / (1024 * 1024));
        g_append(b, &p, sizeof(b), " MiB");
        term_println_c(b, 0);
    } else if (u_strcmp(cmd, "uptime") == 0) {
        u64 s = (sys_get_time_ns() - g_boot_ns) / 1000000000ULL;
        char b[64];
        usize p = 0;
        g_append(b, &p, sizeof(b), "  up ");
        p += g_fmt_u64(b + p, sizeof(b) - p, s);
        g_append(b, &p, sizeof(b), " seconds");
        term_println_c(b, 0);
    } else if (u_strcmp(cmd, "mem") == 0) {
        sys_sysinfo(INIT_CAP_SYSINFO, &g_sysinfo);
        char b[80];
        usize p = 0;
        u64 tot = g_sysinfo.total_mem_bytes / (1024 * 1024);
        u64 fre = g_sysinfo.free_mem_bytes / (1024 * 1024);
        g_append(b, &p, sizeof(b), "  used ");
        p += g_fmt_u64(b + p, sizeof(b) - p, tot - fre);
        g_append(b, &p, sizeof(b), " MiB  /  free ");
        p += g_fmt_u64(b + p, sizeof(b) - p, fre);
        g_append(b, &p, sizeof(b), " MiB  /  total ");
        p += g_fmt_u64(b + p, sizeof(b) - p, tot);
        g_append(b, &p, sizeof(b), " MiB");
        term_println_c(b, 0);
    } else if (u_strcmp(cmd, "cpus") == 0) {
        print_diag(OLIVE_DIAG_CPUS, "CPU Cores:");
    } else if (u_strcmp(cmd, "lspci") == 0) {
        print_diag(OLIVE_DIAG_PCI, "PCIe Devices:");
    } else if (u_strcmp(cmd, "lsusb") == 0 || u_strcmp(cmd, "usb") == 0) {
        print_diag(OLIVE_DIAG_USB, "USB xHCI:");
    } else if (u_strcmp(cmd, "input") == 0) {
        print_diag(OLIVE_DIAG_INPUT, "Input & Touchpad:");
    } else if (u_strcmp(cmd, "ps") == 0) {
        print_diag(OLIVE_DIAG_PROCS, "Threads:");
    } else if (u_strcmp(cmd, "caps") == 0) {
        print_diag(OLIVE_DIAG_CAPS, "Capabilities (desktop):");
    } else if (u_strcmp(cmd, "klog") == 0) {
        g_mirror_serial = false;
        print_diag(OLIVE_DIAG_KLOG, "Kernel Log:");
        g_mirror_serial = true;
    } else if (starts_with(cmd, "echo")) {
        term_println_c(skip_ws(cmd + 4), 0);
    } else if (u_strcmp(cmd, "ls") == 0) {
        cmd_ls();
    } else if (starts_with(cmd, "cat")) {
        cmd_cat(skip_ws(cmd + 3));
    } else if (starts_with(cmd, "write")) {
        cmd_write(skip_ws(cmd + 5));
    } else if (starts_with(cmd, "rm")) {
        cmd_rm(skip_ws(cmd + 2));
    } else if (u_strcmp(cmd, "ipcbench") == 0) {
        cmd_ipcbench();
    } else if (u_strcmp(cmd, "fputest") == 0) {
        cmd_fputest();
    } else if (u_strcmp(cmd, "net") == 0 || u_strcmp(cmd, "ifconfig") == 0) {
        cmd_net();
    } else if (starts_with(cmd, "wifi")) {
        cmd_wifi(cmd + 4);
    } else if (starts_with(cmd, "ping")) {
        cmd_ping(skip_ws(cmd + 4));
    } else if (starts_with(cmd, "nslookup")) {
        cmd_nslookup(skip_ws(cmd + 8));
    } else if (starts_with(cmd, "curl")) {
        cmd_curl(skip_ws(cmd + 4));
    } else if (starts_with(cmd, "open")) {
        const char *what = skip_ws(cmd + 4);
        if (u_strcmp(what, "files") == 0) wm_open_app(APP_FILES);
        else if (u_strcmp(what, "notes") == 0) wm_open_app(APP_NOTES);
        else if (u_strcmp(what, "calc") == 0) wm_open_app(APP_CALC);
        else if (u_strcmp(what, "monitor") == 0) wm_open_app(APP_MONITOR);
        else if (u_strcmp(what, "browser") == 0) wm_open_app(APP_BROWSER);
        else if (u_strcmp(what, "appearance") == 0) wm_open_app(APP_APPEARANCE);
        else term_println_c("  usage: open <browser|files|notes|calc|monitor|appearance>", 4);
    } else if (starts_with(cmd, "theme")) {
        const char *arg = skip_ws(cmd + 5);
        if (arg[0] == '0') wm_set_theme(THEME_OBSIDIAN);
        else if (arg[0] == '1') wm_set_theme(THEME_SLATE);
        else if (arg[0] == '2') wm_set_theme(THEME_AMBER);
        else if (arg[0] == '3') wm_set_theme(THEME_IVORY);
        else term_println_c("  0=Olive Grove  1=Midnight Aurora  2=Desert Dusk  3=Ivory Terrace", 3);
    } else if (starts_with(cmd, "wallpaper")) {
        const char *arg = skip_ws(cmd + 9);
        if (!*arg || u_strcmp(arg, "list") == 0) {
            int n = wp_count();
            for (int i = 0; i < n; i++) {
                const OliveWpEntry *e = wp_meta(i);
                if (!e) continue;
                char line[80];
                usize lp = 0;
                g_append(line, &lp, sizeof(line), i == wm_get_wallpaper() ? " * " : "   ");
                lp += g_fmt_u64(line + lp, sizeof(line) - lp, (u64)i);
                g_append(line, &lp, sizeof(line), "  ");
                g_append(line, &lp, sizeof(line), e->name);
                term_println_c(line, i == wm_get_wallpaper() ? 1 : 0);
            }
        } else {
            int idx = arg[0] - '0';
            if (idx >= 0 && idx < wp_count()) wm_set_wallpaper(idx);
            else term_println_c("  usage: wallpaper [list|0..N]", 4);
        }
    } else if (u_strcmp(cmd, "bootsplash") == 0) {
        wm_play_bootsplash();
    } else if (u_strcmp(cmd, "fps") == 0) {
        WmPerfStats ps;
        wm_get_perf_stats(&ps);
        char line[96];
        usize lp = 0;
        g_append(line, &lp, sizeof(line), "  Display: ");
        lp += g_fmt_u64(line + lp, sizeof(line) - lp, ps.fps);
        g_append(line, &lp, sizeof(line), " fps  frame=");
        lp += g_fmt_u64(line + lp, sizeof(line) - lp, ps.frame_time_us / 1000U);
        g_append(line, &lp, sizeof(line), "ms  dirty=");
        lp += g_fmt_u64(line + lp, sizeof(line) - lp, ps.dirty_pct);
        g_append(line, &lp, sizeof(line), "%  cur=");
        lp += g_fmt_u64(line + lp, sizeof(line) - lp, ps.cursor_frames);
        g_append(line, &lp, sizeof(line), "  part=");
        lp += g_fmt_u64(line + lp, sizeof(line) - lp, ps.partial_frames);
        g_append(line, &lp, sizeof(line), "  full=");
        g_fmt_u64(line + lp, sizeof(line) - lp, ps.full_frames);
        term_println_c(line, 3);
    } else if (u_strcmp(cmd, "reboot") == 0) {
        term_println_c("Rebooting...", 4);
        wm_render();
        sys_reboot(INIT_CAP_SYSINFO);
    } else if (u_strcmp(cmd, "shutdown") == 0) {
        term_println_c("Shutting down...", 4);
        wm_render();
        sys_poweroff(INIT_CAP_SYSINFO);
    } else {
        term_println_c("  unknown command (type 'help')", 5);
    }
    (void)g_in_prompt_line;
}

void app_terminal_init(void) {
    g_line_count = 0;
    g_scroll = 0;
    g_in_len = g_in_cur = 0;
    g_input[0] = 0;
    push_line("Olive Desktop Terminal  //  Capability-Isolated Shell", 1);
    push_line("Ring 3 RAM-only microkernel  |  x86_64 UEFI  |  IPC -> ramfs (PID 2)", 2);
    push_line("Type 'help' for commands, or press Alt+7 for Wallpapers & Themes.", 3);
    push_line("", 0);
}

static u32 tag_to_color(u8 tag) {
    switch (tag) {
    case 1:  return g_th->accent;
    case 2:  return g_th->text_muted;
    case 3:  return g_th->info;
    case 4:  return g_th->warn;
    case 5:  return g_th->danger;
    default: return g_th->text_primary;
    }
}

static void term_draw(Window *win, i32 cx, i32 cy, i32 cw, i32 ch) {
    (void)win;
    i32 foot_h = 24;
    i32 body_h = ch - foot_h;
    gfx_fill_rect(cx, cy, cw, body_h, g_th->term_bg);
    gfx_fill_rect(cx, cy + body_h, cw, foot_h, g_th->card_bg);
    gfx_hline(cx, cy + body_h, cw, g_th->border_subtle);

    /* Subtle footer strip */
    gfx_fill_circle(cx + 14, cy + body_h + foot_h / 2, 3, g_has_ramfs ? g_th->ok : g_th->warn);
    gfx_draw_text(&g_font_ui12, cx + 24, cy + body_h + (foot_h - g_font_ui12.line_height) / 2,
                  g_has_ramfs ? "ramfs connected (PID 2)" : "ramfs offline", g_th->text_muted);
    const char *hint = "Up/Down history  |  Scroll wheel  |  Alt+Tab";
    i32 hw = gfx_text_w(&g_font_ui12, hint);
    gfx_draw_text(&g_font_ui12, cx + cw - hw - 14,
                  cy + body_h + (foot_h - g_font_ui12.line_height) / 2, hint, g_th->text_muted);

    i32 pad_x = 18;
    i32 pad_y = 14;
    i32 lh = g_font_mono13.line_height + 4;
    i32 usable_h = body_h - pad_y * 2;
    i32 vis = usable_h / lh;
    if (vis < 2) return;

    i32 total_rows = (i32)g_line_count + 1; /* +1 for live prompt line */
    i32 max_scroll = total_rows > vis ? total_rows - vis : 0;
    if (g_scroll > max_scroll) g_scroll = max_scroll;
    if (g_scroll < 0) g_scroll = 0;

    i32 start = total_rows - vis - g_scroll;
    if (start < 0) start = 0;

    i32 y = cy + pad_y;
    for (i32 row = 0; row < vis && (start + row) < total_rows; row++) {
        i32 idx = start + row;
        if (idx < (i32)g_line_count) {
            TermLine *ln = &g_lines[idx];
            if (ln->text[0] == 'o' && u_strncmp(ln->text, "olive> ", 7) == 0) {
                i32 px = gfx_draw_textn(&g_font_mono13, cx + pad_x, y, "olive> ", 7, g_th->accent);
                gfx_draw_text(&g_font_mono13, px, y, ln->text + 7, g_th->text_primary);
            } else {
                gfx_draw_text(&g_font_mono13, cx + pad_x, y, ln->text, tag_to_color(ln->color));
            }
        } else {
            /* Active prompt line with solid block cursor */
            i32 px = gfx_draw_text(&g_font_mono13, cx + pad_x, y, "olive> ", g_th->accent);
            gfx_draw_textn(&g_font_mono13, px, y, g_input, g_in_len, g_th->text_primary);
            if (g_blink_on) {
                i32 cur_x = px + gfx_text_wn(&g_font_mono13, g_input, g_in_cur);
                i32 char_w = gfx_text_w(&g_font_mono13, "M");
                if (char_w < 7) char_w = 8;
                u32 acc = ARGB(190, (g_th->accent >> 16) & 0xFF, (g_th->accent >> 8) & 0xFF, g_th->accent & 0xFF);
                gfx_fill_rect(cur_x, y, char_w, lh - 4, acc);
                if (g_in_cur < g_in_len) {
                    char ch_buf[2] = { g_input[g_in_cur], 0 };
                    gfx_draw_text(&g_font_mono13, cur_x, y, ch_buf, g_th->accent_text);
                }
            }
        }
        y += lh;
    }

    /* Delicate rounded scrollbar when content overflows */
    if (max_scroll > 0) {
        i32 track_h = body_h - 16;
        i32 thumb_h = (track_h * vis) / total_rows;
        if (thumb_h < 24) thumb_h = 24;
        i32 thumb_y = cy + 8 + ((track_h - thumb_h) * (max_scroll - g_scroll)) / max_scroll;
        gfx_fill_rrect(cx + cw - 9, thumb_y, 5, thumb_h, 3, g_th->border_light);
    }
}

static void term_on_key(Window *win, u32 key, u32 mods) {
    (void)win;
    g_blink_on = true;
    g_last_blink = sys_get_time_ns();

    if (key == 12 || ((mods & OLIVE_MOD_CTRL) && (key == 'l' || key == 'L'))) {
        g_line_count = 0; g_scroll = 0; return;
    }
    if (key == OLIVE_KEY_ENTER || key == '\r') {
        g_input[g_in_len] = 0;
        exec_cmd(g_input);
        g_in_len = g_in_cur = 0;
        g_input[0] = 0;
        return;
    }
    if (key == OLIVE_KEY_BS || key == 127) {
        if (g_in_cur > 0) {
            for (usize i = g_in_cur - 1; i < g_in_len; i++) g_input[i] = g_input[i + 1];
            g_in_cur--;
            g_in_len--;
        }
        return;
    }
    if (key == OLIVE_KEY_DELETE) {
        if (g_in_cur < g_in_len) {
            for (usize i = g_in_cur; i < g_in_len; i++) g_input[i] = g_input[i + 1];
            g_in_len--;
        }
        return;
    }
    if (key == OLIVE_KEY_LEFT)  { if (g_in_cur > 0) g_in_cur--; return; }
    if (key == OLIVE_KEY_RIGHT) { if (g_in_cur < g_in_len) g_in_cur++; return; }
    if (key == OLIVE_KEY_HOME)  { g_in_cur = 0; return; }
    if (key == OLIVE_KEY_END)   { g_in_cur = g_in_len; return; }
    if (key == OLIVE_KEY_PGUP)  { g_scroll += 8; return; }
    if (key == OLIVE_KEY_PGDN)  { g_scroll -= 8; if (g_scroll < 0) g_scroll = 0; return; }
    if (key == OLIVE_KEY_UP && g_hist_cnt > 0) {
        if (g_hist_pos < 0) g_hist_pos = g_hist_cnt - 1;
        else if (g_hist_pos > 0) g_hist_pos--;
        g_strcpy_lim(g_input, g_hist[g_hist_pos], sizeof(g_input));
        g_in_len = g_in_cur = u_strlen(g_input);
        return;
    }
    if (key == OLIVE_KEY_DOWN && g_hist_cnt > 0) {
        if (g_hist_pos < 0) return;
        g_hist_pos++;
        if (g_hist_pos >= g_hist_cnt) {
            g_hist_pos = -1;
            g_in_len = g_in_cur = 0;
            g_input[0] = 0;
        } else {
            g_strcpy_lim(g_input, g_hist[g_hist_pos], sizeof(g_input));
            g_in_len = g_in_cur = u_strlen(g_input);
        }
        return;
    }
    if (key >= 0x20 && key <= 0x7E && g_in_len + 1 < sizeof(g_input)) {
        for (usize i = g_in_len; i > g_in_cur; i--) g_input[i] = g_input[i - 1];
        g_input[g_in_cur++] = (char)key;
        g_in_len++;
        g_input[g_in_len] = 0;
        g_scroll = 0;
    }
}

static void term_on_scroll(Window *win, i32 dy) {
    (void)win;
    g_scroll += (dy > 0) ? 3 : -3;
    if (g_scroll < 0) g_scroll = 0;
}

static void term_on_tick(Window *win, u64 now_ns) {
    if (now_ns - g_last_blink > 520000000ULL) {
        g_last_blink = now_ns;
        g_blink_on = !g_blink_on;
        if (win) wm_request_redraw_rect(win->rect);
        else wm_request_redraw();
    }
}

static const AppVTable g_term_vt = {
    .draw = term_draw,
    .on_key = term_on_key,
    .on_mouse = NULL,
    .on_scroll = term_on_scroll,
    .on_tick = term_on_tick,
};

const AppVTable *app_terminal_vtable(void) { return &g_term_vt; }
