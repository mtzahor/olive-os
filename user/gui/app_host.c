#include "gui.h"
#include "../olive.h"
#include <olive/ramfs.h>
#include <olive/net.h>

/* ---- Shared RAMFS & Netd IPC Helpers (Compositor is sole broker) ---- */

void gui_fmt_ipv4(u32 ip, char *buf, usize cap) {
    if (!cap) return;
    usize p = 0;
    for (int i = 0; i < 4; i++) {
        u32 oct = (ip >> (24 - i * 8)) & 0xFFU;
        p += g_fmt_u64(buf + p, cap - p, oct);
        if (i < 3 && p + 1 < cap) buf[p++] = '.';
    }
    buf[p] = 0;
}

static u32 be32_u(const u8 *p) {
    return ((u32)p[0] << 24) | ((u32)p[1] << 16) | ((u32)p[2] << 8) | p[3];
}

static i64 ramfs_send_op(u64 tag, const void *data, usize len) {
    OliveMsg msg;
    g_memset(&msg, 0, sizeof(msg));
    msg.tag = tag;
    if (len > OLIVE_MSG_MAX_DATA) len = OLIVE_MSG_MAX_DATA;
    msg.data_len = (u32)len;
    if (len > 0) g_memcpy(msg.data, data, len);
    return sys_chan_send(INIT_CAP_RAMFS, &msg);
}

i64 ramfs_list_ex(RamfsEntry *out, i32 max_entries) {
    if (!g_has_ramfs || !out || max_entries <= 0) return 0;
    if (ramfs_send_op(RAMFS_OP_LIST_EX, NULL, 0) != OLIVE_OK) return -1;
    i32 cnt = 0;
    for (;;) {
        OliveMsg rx;
        if (sys_chan_recv(INIT_CAP_RAMFS, &rx) != OLIVE_OK) return -1;
        if (rx.tag == RAMFS_TAG_DONE) break;
        if (rx.tag == RAMFS_TAG_ERR) return -1;
        if (rx.tag == RAMFS_TAG_RESP && rx.data_len >= sizeof(RamfsEntry) && cnt < max_entries) {
            g_memcpy(&out[cnt], rx.data, sizeof(RamfsEntry));
            out[cnt].name[RAMFS_MAX_NAME - 1] = 0;
            cnt++;
        }
    }
    return cnt;
}

i64 ramfs_list_names(char names[][24], u32 sizes[], i32 max_files) {
    if (!g_has_ramfs || max_files <= 0) return 0;
    static RamfsEntry s_ents[RAMFS_MAX_FILES];
    i64 total = ramfs_list_ex(s_ents, RAMFS_MAX_FILES);
    if (total < 0) return -1;
    i32 cnt = 0;
    for (i64 i = 0; i < total && cnt < max_files; i++) {
        if (s_ents[i].flags & RAMFS_FLAG_DIR) continue;
        g_strcpy_lim(names[cnt], s_ents[i].name, 24);
        sizes[cnt] = s_ents[i].size;
        cnt++;
    }
    return cnt;
}

i64 ramfs_read_file(const char *name, char *out, usize cap) {
    if (!g_has_ramfs || cap < 2) return -1;
    if (ramfs_send_op(RAMFS_OP_READ, name, u_strlen(name)) != OLIVE_OK) return -1;
    usize pos = 0;
    for (;;) {
        OliveMsg rx;
        if (sys_chan_recv(INIT_CAP_RAMFS, &rx) != OLIVE_OK) return -1;
        if (rx.tag == RAMFS_TAG_DONE) break;
        if (rx.tag == RAMFS_TAG_ERR) return -1;
        if (rx.tag == RAMFS_TAG_RESP) {
            usize copy = rx.data_len;
            if (pos + copy >= cap) copy = cap - 1 - pos;
            if (copy > 0) { g_memcpy(out + pos, rx.data, copy); pos += copy; }
        }
    }
    out[pos] = 0;
    return (i64)pos;
}

i64 ramfs_write_file(const char *name, const char *data, usize len) {
    if (!g_has_ramfs) return -1;
    usize nlen = u_strlen(name);
    if (nlen == 0 || nlen >= RAMFS_MAX_NAME) return -1;
    usize max_chunk = OLIVE_MSG_MAX_DATA - 1 - nlen;
    usize first = len < max_chunk ? len : max_chunk;

    u8 pkt[OLIVE_MSG_MAX_DATA];
    pkt[0] = (u8)nlen;
    g_memcpy(pkt + 1, name, nlen);
    if (first > 0) g_memcpy(pkt + 1 + nlen, data, first);
    if (ramfs_send_op(RAMFS_OP_WRITE, pkt, 1 + nlen + first) != OLIVE_OK) return -1;
    OliveMsg rx;
    if (sys_chan_recv(INIT_CAP_RAMFS, &rx) != OLIVE_OK || rx.tag != RAMFS_TAG_DONE) return -1;

    usize off = first;
    while (off < len) {
        usize chunk = len - off;
        if (chunk > max_chunk) chunk = max_chunk;
        pkt[0] = (u8)nlen;
        g_memcpy(pkt + 1, name, nlen);
        g_memcpy(pkt + 1 + nlen, data + off, chunk);
        if (ramfs_send_op(RAMFS_OP_APPEND, pkt, 1 + nlen + chunk) != OLIVE_OK) return -1;
        if (sys_chan_recv(INIT_CAP_RAMFS, &rx) != OLIVE_OK || rx.tag != RAMFS_TAG_DONE) return -1;
        off += chunk;
    }
    return OLIVE_OK;
}

i64 ramfs_remove_file(const char *name) {
    if (!g_has_ramfs) return -1;
    if (ramfs_send_op(RAMFS_OP_REMOVE, name, u_strlen(name)) != OLIVE_OK) return -1;
    OliveMsg rx;
    if (sys_chan_recv(INIT_CAP_RAMFS, &rx) != OLIVE_OK || rx.tag != RAMFS_TAG_DONE) return -1;
    return OLIVE_OK;
}

i64 ramfs_mkdir(const char *name) {
    if (!g_has_ramfs) return -1;
    usize nlen = u_strlen(name);
    if (nlen == 0 || nlen >= RAMFS_MAX_NAME) return -1;
    if (ramfs_send_op(RAMFS_OP_MKDIR, name, nlen) != OLIVE_OK) return -1;
    OliveMsg rx;
    if (sys_chan_recv(INIT_CAP_RAMFS, &rx) != OLIVE_OK || rx.tag != RAMFS_TAG_DONE) return -1;
    return OLIVE_OK;
}

i64 ramfs_chmod(const char *name, u16 mode) {
    if (!g_has_ramfs) return -1;
    usize nlen = u_strlen(name);
    if (nlen == 0 || nlen >= RAMFS_MAX_NAME || nlen + 2 > OLIVE_MSG_MAX_DATA) return -1;
    u8 pkt[OLIVE_MSG_MAX_DATA];
    pkt[0] = (u8)(mode & 0xFFU);
    pkt[1] = (u8)((mode >> 8) & 0xFFU);
    g_memcpy(pkt + 2, name, nlen);
    if (ramfs_send_op(RAMFS_OP_CHMOD, pkt, 2 + nlen) != OLIVE_OK) return -1;
    OliveMsg rx;
    if (sys_chan_recv(INIT_CAP_RAMFS, &rx) != OLIVE_OK || rx.tag != RAMFS_TAG_DONE) return -1;
    return OLIVE_OK;
}

bool netd_get_status(OliveNetStatus *out) {
    if (!g_has_netd || !out) return false;
    OliveMsg tx, rx;
    g_memset(&tx, 0, sizeof(tx));
    tx.tag = NET_OP_STATUS;
    if (sys_chan_send(INIT_CAP_NETD, &tx) != OLIVE_OK) return false;
    if (sys_chan_recv(INIT_CAP_NETD, &rx) != OLIVE_OK || rx.tag != NET_TAG_OK) return false;
    if (rx.data_len < sizeof(OliveNetStatus)) return false;
    g_memcpy(out, rx.data, sizeof(OliveNetStatus));
    return true;
}

bool netd_dhcp_acquire(OliveNetStatus *out, char *err, usize err_cap) {
    if (!g_has_netd) {
        if (err && err_cap) g_strcpy_lim(err, "netd offline", err_cap);
        return false;
    }
    OliveMsg tx, rx;
    g_memset(&tx, 0, sizeof(tx));
    tx.tag = NET_OP_DHCP;
    if (sys_chan_send(INIT_CAP_NETD, &tx) != OLIVE_OK) {
        if (err && err_cap) g_strcpy_lim(err, "IPC send failed", err_cap);
        return false;
    }
    if (sys_chan_recv(INIT_CAP_NETD, &rx) != OLIVE_OK) {
        if (err && err_cap) g_strcpy_lim(err, "IPC recv failed", err_cap);
        return false;
    }
    if (rx.tag != NET_TAG_OK || rx.data_len < sizeof(OliveNetStatus)) {
        if (err && err_cap) {
            usize el = rx.data_len < err_cap - 1 ? rx.data_len : err_cap - 1;
            g_memcpy(err, rx.data, el);
            err[el] = 0;
        }
        return false;
    }
    if (out) g_memcpy(out, rx.data, sizeof(OliveNetStatus));
    return true;
}

bool netd_ping_host(const char *host, u32 *out_ip, u32 *out_rtt_ms, char *err, usize err_cap) {
    if (!g_has_netd) { g_strcpy_lim(err, "netd offline", err_cap); return false; }
    OliveMsg tx, rx;
    g_memset(&tx, 0, sizeof(tx));
    tx.tag = NET_OP_PING;
    usize hl = u_strlen(host);
    if (hl > OLIVE_MSG_MAX_DATA) hl = OLIVE_MSG_MAX_DATA;
    tx.data_len = (u32)hl;
    g_memcpy(tx.data, host, hl);
    if (sys_chan_send(INIT_CAP_NETD, &tx) != OLIVE_OK) return false;
    if (sys_chan_recv(INIT_CAP_NETD, &rx) != OLIVE_OK) return false;
    if (rx.tag != NET_TAG_OK || rx.data_len < 8) {
        if (err && err_cap) {
            usize el = rx.data_len < err_cap - 1 ? rx.data_len : err_cap - 1;
            g_memcpy(err, rx.data, el);
            err[el] = 0;
        }
        return false;
    }
    if (out_ip) *out_ip = be32_u(rx.data);
    if (out_rtt_ms) *out_rtt_ms = be32_u(rx.data + 4);
    return true;
}

bool netd_dns_lookup(const char *host, u32 *out_ip) {
    if (!g_has_netd) return false;
    OliveMsg tx, rx;
    g_memset(&tx, 0, sizeof(tx));
    tx.tag = NET_OP_DNS;
    usize hl = u_strlen(host);
    if (hl > OLIVE_MSG_MAX_DATA) hl = OLIVE_MSG_MAX_DATA;
    tx.data_len = (u32)hl;
    g_memcpy(tx.data, host, hl);
    if (sys_chan_send(INIT_CAP_NETD, &tx) != OLIVE_OK) return false;
    if (sys_chan_recv(INIT_CAP_NETD, &rx) != OLIVE_OK || rx.tag != NET_TAG_OK || rx.data_len < 4) return false;
    if (out_ip) *out_ip = be32_u(rx.data);
    return true;
}

bool netd_http_fetch_vmo(const char *url, u32 vmo_cap, OliveHttpResp *resp_va) {
    if (!g_has_netd || !vmo_cap || !resp_va) return false;
    g_memset(resp_va, 0, sizeof(OliveHttpResp));
    g_strcpy_lim(resp_va->final_url, url, sizeof(resp_va->final_url));
    OliveMsg tx, rx;
    g_memset(&tx, 0, sizeof(tx));
    tx.tag = NET_OP_FETCH;
    tx.cap_count = 1;
    tx.caps[0] = vmo_cap;
    if (sys_chan_send(INIT_CAP_NETD, &tx) != OLIVE_OK) return false;
    if (sys_chan_recv(INIT_CAP_NETD, &rx) != OLIVE_OK) return false;
    return rx.tag == NET_TAG_OK;
}

/* ---- Fault Name Helper ---- */

const char *wm_fault_name(u32 vec) {
    switch (vec) {
    case 0:  return "Divide Error (#DE)";
    case 1:  return "Debug (#DB)";
    case 3:  return "Breakpoint (#BP)";
    case 4:  return "Overflow (#OF)";
    case 5:  return "Bound Range (#BR)";
    case 6:  return "Invalid Opcode (#UD)";
    case 7:  return "FPU Unavailable (#NM)";
    case 8:  return "Double Fault (#DF)";
    case 10: return "Invalid TSS (#TS)";
    case 11: return "Segment Not Present (#NP)";
    case 12: return "Stack Fault (#SS)";
    case 13: return "General Protection (#GP)";
    case 14: return "Page Fault (#PF)";
    case 16: return "x87 FPU Error (#MF)";
    case 17: return "Alignment Check (#AC)";
    case 19: return "SIMD Exception (#XM)";
    default: return "CPU Exception";
    }
}

/* ---- Out-of-Process Multi-Call App Supervisor ---- */

typedef struct {
    bool running;
    bool has_committed;
    bool closing;
    u32  pid;
    u32  proc_cap;
    u32  thr_cap;
    u32  wm_chan;
    u32  surf_vmo;
    u64  surf_va;
    usize surf_bytes;
    u32  surf_stride;
    u32  surf_max_h;
    u32  cur_w;
    u32  cur_h;
    OliveAppShm *shm;
    u32 *pixels;
    u32  want_tick_ms;
    u64  last_tick_ns;
    u64  last_move_ns;
} HostedApp;

static HostedApp g_apps[APP_COUNT];
static u8 *g_apps_elf = NULL;
static usize g_apps_elf_sz = 0;

bool host_init(void) {
    g_memset(g_apps, 0, sizeof(g_apps));
    u64 sz = 0;
    if (sys_boot_mod_info(INIT_CAP_SYSINFO, OLIVE_MOD_APPS, &sz) != OLIVE_OK || sz == 0) {
        u_print("[DESKTOP] WARNING: OLIVE_MOD_APPS not found\n");
        return false;
    }
    i64 vmo = sys_vmo_create((usize)sz);
    if (vmo <= 0) return false;
    u64 va = 0;
    if (sys_vmo_map((u32)vmo, 0, VMO_PROT_READ | VMO_PROT_WRITE, &va) != OLIVE_OK) {
        sys_cap_close((u32)vmo);
        return false;
    }
    if (sys_boot_mod_read(INIT_CAP_SYSINFO, OLIVE_MOD_APPS, (void *)va, (usize)sz) != (i64)sz) {
        sys_vmo_unmap(va, (usize)sz);
        sys_cap_close((u32)vmo);
        return false;
    }
    g_apps_elf = (u8 *)va;
    g_apps_elf_sz = (usize)sz;
    return true;
}

static void host_send_msg(AppId id, u64 tag, const void *payload, usize len) {
    if (id >= APP_COUNT || !g_apps[id].running) return;
    OliveMsg m;
    g_memset(&m, 0, sizeof(m));
    m.tag = tag;
    if (len > OLIVE_MSG_MAX_DATA) len = OLIVE_MSG_MAX_DATA;
    m.data_len = (u32)len;
    if (len > 0 && payload) g_memcpy(m.data, payload, len);
    (void)sys_chan_send(g_apps[id].wm_chan, &m);
}

static void host_send_msg_reliable(AppId id, u64 tag, const void *payload, usize len) {
    if (id >= APP_COUNT || !g_apps[id].running) return;
    OliveMsg m;
    g_memset(&m, 0, sizeof(m));
    m.tag = tag;
    if (len > OLIVE_MSG_MAX_DATA) len = OLIVE_MSG_MAX_DATA;
    m.data_len = (u32)len;
    if (len > 0 && payload) g_memcpy(m.data, payload, len);
    for (u32 tries = 0; tries < 400U; tries++) {
        i64 rc = sys_chan_send(g_apps[id].wm_chan, &m);
        if (rc != OLIVE_ERR_FULL) break;
        sys_watchdog_pet(INIT_CAP_SYSINFO, 0);
        sys_sleep_ms(2);
    }
}

static bool is_wifi_secret_path(const char *path) {
    if (!path) return false;
    while (*path == '/') path++;
    const char *sec = "etc/wifi.conf";
    usize i = 0;
    while (sec[i] && path[i] == sec[i]) i++;
    return sec[i] == 0 && path[i] == 0;
}

static void host_sync_shm_telemetry(HostedApp *a, AppId id) {
    if (!a->shm) return;
    WmPerfStats ps;
    wm_get_perf_stats(&ps);
    a->shm->wm_fps = ps.fps;
    a->shm->wm_frame_us = ps.frame_time_us;
    a->shm->wm_dirty_pct = ps.dirty_pct;
    a->shm->wm_full_frames = ps.full_frames;
    a->shm->wm_cursor_frames = ps.cursor_frames;
    a->shm->wm_partial_frames = ps.partial_frames;
    a->shm->evt_moves = 0;
    a->shm->evt_clicks = 0;
    wm_get_event_counts(&a->shm->evt_moves, &a->shm->evt_clicks);
    a->shm->net_status = g_net_status;
    a->shm->theme_id = (u32)g_theme_id;
    a->shm->cur_wp = (u32)wm_get_wallpaper();
    a->shm->focused = (wm_focused_app() == id) ? 1U : 0U;
    wm_sync_app_summaries(a->shm->apps);
}

void host_broadcast_summaries(void) {
    for (int i = 0; i < APP_COUNT; i++) {
        if (g_apps[i].running && g_apps[i].shm) {
            wm_sync_app_summaries(g_apps[i].shm->apps);
        }
    }
}

static void host_cleanup_slot(HostedApp *a) {
    if (a->wm_chan) { sys_cap_close(a->wm_chan); a->wm_chan = 0; }
    if (a->thr_cap) { sys_cap_close(a->thr_cap); a->thr_cap = 0; }
    if (a->proc_cap) { sys_cap_close(a->proc_cap); a->proc_cap = 0; }
    if (a->surf_va) { sys_vmo_unmap(a->surf_va, a->surf_bytes); a->surf_va = 0; }
    if (a->surf_vmo) { sys_cap_close(a->surf_vmo); a->surf_vmo = 0; }
    a->shm = NULL;
    a->pixels = NULL;
    a->surf_bytes = 0;
    a->running = false;
    a->has_committed = false;
    a->closing = false;
    a->pid = 0;
    a->want_tick_ms = 0;
}

bool host_spawn(AppId id, i32 cw, i32 ch, const char *open_arg) {
    if (id >= APP_COUNT || !g_apps_elf || g_apps_elf_sz == 0) return false;
    HostedApp *a = &g_apps[id];
    if (a->running) return true;

    const OliveAppMeta *meta = wm_app_meta(id);
    if (!meta) return false;

    if (cw < 100) cw = meta->def_w;
    if (ch < 80) ch = meta->def_h - 38;

    u32 stride = g_fb_w > 0 ? g_fb_w : 1280U;
    u32 max_h = g_fb_h > 0 ? g_fb_h : 800U;
    if (stride > 2560U) stride = 2560U;
    if (max_h > 1600U) max_h = 1600U;
    if ((u32)cw > stride) cw = (i32)stride;
    if ((u32)ch > max_h) ch = (i32)max_h;

    usize surf_bytes = OLIVE_SHM_PIXEL_OFF + (usize)stride * (usize)max_h * sizeof(u32);
    i64 svmo = sys_vmo_create(surf_bytes);
    if (svmo <= 0) {
        wm_show_toast("Out of memory launching app");
        return false;
    }
    u64 sva = 0;
    if (sys_vmo_map((u32)svmo, 0, VMO_PROT_READ | VMO_PROT_WRITE, &sva) != OLIVE_OK) {
        sys_cap_close((u32)svmo);
        return false;
    }

    char pname[32];
    usize pp = 0;
    g_append(pname, &pp, sizeof(pname), "app-");
    g_append(pname, &pp, sizeof(pname), meta->slug);

    u32 proc_cap = 0;
    i64 pid = sys_proc_create(pname, &proc_cap);
    if (pid <= 1 || proc_cap == 0) {
        sys_vmo_unmap(sva, surf_bytes);
        sys_cap_close((u32)svmo);
        return false;
    }

    u64 entry = 0;
    if (sys_proc_load_elf(proc_cap, g_apps_elf, g_apps_elf_sz, &entry) != OLIVE_OK) {
        sys_cap_close(proc_cap);
        sys_vmo_unmap(sva, surf_bytes);
        sys_cap_close((u32)svmo);
        return false;
    }

    u32 wm_ch = 0, app_ch = 0;
    if (sys_chan_create(&wm_ch, &app_ch) != OLIVE_OK) {
        sys_cap_close(proc_cap);
        sys_vmo_unmap(sva, surf_bytes);
        sys_cap_close((u32)svmo);
        return false;
    }

    /* Least-privilege capability grants:
     * - Everyone gets write-only debug console, own WM channel, own surface VMO.
     * - ONLY privileged system apps get read-only SYSINFO. */
    sys_proc_grant_cap(proc_cap, INIT_CAP_CONSOLE, APP_CAP_CONSOLE, RIGHT_WRITE);
    if (meta->needs_sysinfo) {
        sys_proc_grant_cap(proc_cap, INIT_CAP_SYSINFO, APP_CAP_SYSINFO,
                           RIGHT_READ | RIGHT_DUPLICATE);
    }
    sys_proc_grant_cap(proc_cap, app_ch, APP_CAP_WM_CHAN, RIGHT_SEND | RIGHT_RECV);
    sys_proc_grant_cap(proc_cap, (u32)svmo, APP_CAP_SURFACE,
                       RIGHT_READ | RIGHT_WRITE | RIGHT_MAP);
    sys_cap_close(app_ch);

    OliveAppShm *shm = (OliveAppShm *)sva;
    g_memset(shm, 0, OLIVE_SHM_PIXEL_OFF);
    shm->fb_width = stride;
    shm->fb_height = max_h;
    shm->width = (u32)cw;
    shm->height = (u32)ch;
    shm->stride = stride;
    shm->theme_id = (u32)g_theme_id;
    shm->cur_wp = (u32)wm_get_wallpaper();
    shm->focused = (wm_focused_app() == id) ? 1U : 0U;
    shm->app_pid = (u32)pid;
    shm->app_id = (u32)id;
    shm->has_ramfs = g_has_ramfs ? 1U : 0U;
    shm->has_netd = g_has_netd ? 1U : 0U;
    shm->has_sysinfo = meta->needs_sysinfo ? 1U : 0U;
    shm->boot_ns = g_boot_ns;
    shm->net_status = g_net_status;
    if (open_arg && open_arg[0]) {
        g_strcpy_lim(shm->open_arg, open_arg, sizeof(shm->open_arg));
    }

    u32 thr_cap = 0;
    if (sys_proc_start(proc_cap, entry, (u64)id, &thr_cap) != OLIVE_OK) {
        sys_cap_close(wm_ch);
        sys_cap_close(proc_cap);
        sys_vmo_unmap(sva, surf_bytes);
        sys_cap_close((u32)svmo);
        return false;
    }

    a->running = true;
    a->has_committed = false;
    a->closing = false;
    a->pid = (u32)pid;
    a->proc_cap = proc_cap;
    a->thr_cap = thr_cap;
    a->wm_chan = wm_ch;
    a->surf_vmo = (u32)svmo;
    a->surf_va = sva;
    a->surf_bytes = surf_bytes;
    a->surf_stride = stride;
    a->surf_max_h = max_h;
    a->cur_w = (u32)cw;
    a->cur_h = (u32)ch;
    a->shm = shm;
    a->pixels = (u32 *)(sva + OLIVE_SHM_PIXEL_OFF);
    a->want_tick_ms = 0;
    a->last_tick_ns = sys_get_time_ns();
    host_sync_shm_telemetry(a, id);

    WmInitPayload ip = {
        .w = (u32)cw, .h = (u32)ch,
        .theme_id = (u32)g_theme_id,
        .cur_wp = (u32)wm_get_wallpaper(),
    };
    host_send_msg(id, WM_EV_INIT, &ip, sizeof(ip));
    host_broadcast_summaries();
    return true;
}

static bool host_drain_chan_discard(u32 ch) {
    bool closed = false;
    OliveMsg m;
    for (int iter = 0; iter < 64; iter++) {
        i64 rc = sys_chan_try_recv(ch, &m);
        if (rc == OLIVE_ERR_AGAIN) break;
        if (rc == OLIVE_ERR_CLOSED || rc < 0) {
            closed = true;
            break;
        }
        for (u32 ci = 0; ci < m.cap_count && ci < OLIVE_MSG_MAX_CAPS; ci++) {
            if (m.caps[ci]) sys_cap_close(m.caps[ci]);
        }
    }
    return closed;
}

void host_close(AppId id) {
    if (id >= APP_COUNT || !g_apps[id].running) return;
    HostedApp *a = &g_apps[id];
    a->closing = true;
    host_send_msg_reliable(id, WM_EV_CLOSE, NULL, 0);

    bool exited = false;
    for (u32 ms = 0; ms < 150; ms += 4) {
        if (host_drain_chan_discard(a->wm_chan)) {
            exited = true;
            break;
        }
        OliveProcStatus pst;
        g_memset(&pst, 0, sizeof(pst));
        if (sys_proc_status(a->proc_cap, &pst) == OLIVE_OK && !pst.alive) {
            exited = true;
            break;
        }
        sys_sleep_ms(4);
    }
    if (!exited) {
        sys_proc_kill(a->proc_cap, 0);
    }
    sys_thread_join(a->thr_cap);
    host_cleanup_slot(a);
    host_broadcast_summaries();
}

u32 host_shutdown_all(void) {
    bool any = false;
    /* Phase 1: send WM_EV_CLOSE to all running apps in parallel */
    for (int i = 0; i < APP_COUNT; i++) {
        if (!g_apps[i].running) continue;
        g_apps[i].closing = true;
        host_send_msg((AppId)i, WM_EV_CLOSE, NULL, 0);
        any = true;
    }
    if (!any) return 0;

    u32 reaped = 0;
    /* Phase 2: parallel grace wait (up to 250ms) */
    for (u32 ms = 0; ms < 250; ms += 4) {
        bool still_running = false;
        for (int i = 0; i < APP_COUNT; i++) {
            HostedApp *a = &g_apps[i];
            if (!a->running) continue;
            bool ch_closed = host_drain_chan_discard(a->wm_chan);
            OliveProcStatus pst;
            g_memset(&pst, 0, sizeof(pst));
            i64 src = sys_proc_status(a->proc_cap, &pst);
            if (ch_closed || (src == OLIVE_OK && !pst.alive)) {
                if (src == OLIVE_OK && pst.alive) {
                    sys_proc_kill(a->proc_cap, 0);
                }
                sys_thread_join(a->thr_cap);
                host_cleanup_slot(a);
                reaped++;
            } else {
                still_running = true;
            }
        }
        if (!still_running) return reaped;
        sys_sleep_ms(4);
    }

    /* Phase 3: force-reap any stragglers */
    for (int i = 0; i < APP_COUNT; i++) {
        HostedApp *a = &g_apps[i];
        if (!a->running) continue;
        sys_proc_kill(a->proc_cap, -15);
        sys_thread_join(a->thr_cap);
        host_cleanup_slot(a);
        reaped++;
    }
    return reaped;
}

void host_kill(AppId id, i64 code) {
    if (id >= APP_COUNT || !g_apps[id].running) return;
    HostedApp *a = &g_apps[id];
    a->closing = (code == 0);
    sys_proc_kill(a->proc_cap, code);
    sys_thread_join(a->thr_cap);
    if (code != 0) {
        OliveProcStatus pst;
        g_memset(&pst, 0, sizeof(pst));
        pst.pid = a->pid;
        pst.exit_code = code;
        host_cleanup_slot(a);
        wm_on_app_crashed(id, &pst);
    } else {
        host_cleanup_slot(a);
    }
    host_broadcast_summaries();
}

bool host_is_running(AppId id) {
    return (id < APP_COUNT) && g_apps[id].running;
}

u32 host_get_pid(AppId id) {
    return (id < APP_COUNT && g_apps[id].running) ? g_apps[id].pid : 0;
}

const u32 *host_get_pixels(AppId id, u32 *out_w, u32 *out_h, u32 *out_stride) {
    if (id >= APP_COUNT || !g_apps[id].running || !g_apps[id].shm || !g_apps[id].has_committed) {
        return NULL;
    }
    if (out_w) *out_w = g_apps[id].cur_w;
    if (out_h) *out_h = g_apps[id].cur_h;
    if (out_stride) *out_stride = g_apps[id].surf_stride;
    return g_apps[id].pixels;
}

void host_send_key(AppId id, u32 key, u32 mods) {
    WmKeyPayload p = { .key = key, .mods = mods };
    host_send_msg(id, WM_EV_KEY, &p, sizeof(p));
}

void host_send_mouse(AppId id, i32 lx, i32 ly, i32 dx, i32 dy, u32 buttons,
                     u32 evt_type, u32 btn_code, bool pressed) {
    if (id >= APP_COUNT || !g_apps[id].running) return;
    if (evt_type == OLIVE_EVT_MOUSE_MOVE) {
        u64 now = sys_get_time_ns();
        if (now - g_apps[id].last_move_ns < 8000000ULL) return;
        g_apps[id].last_move_ns = now;
    }
    WmMousePayload p = {
        .x = lx, .y = ly, .dx = dx, .dy = dy,
        .buttons = buttons, .evt_type = evt_type,
        .btn_code = btn_code, .pressed = pressed ? 1U : 0U,
    };
    host_send_msg(id, WM_EV_MOUSE, &p, sizeof(p));
}

void host_send_scroll(AppId id, i32 dy) {
    WmScrollPayload p = { .dy = dy, .pad = 0 };
    host_send_msg(id, WM_EV_SCROLL, &p, sizeof(p));
}

void host_send_resize(AppId id, i32 cw, i32 ch) {
    if (id >= APP_COUNT || !g_apps[id].running || !g_apps[id].shm) return;
    if (cw < 100) cw = 100;
    if (ch < 60) ch = 60;
    if ((u32)cw > g_apps[id].surf_stride) cw = (i32)g_apps[id].surf_stride;
    if ((u32)ch > g_apps[id].surf_max_h) ch = (i32)g_apps[id].surf_max_h;
    g_apps[id].cur_w = (u32)cw;
    g_apps[id].cur_h = (u32)ch;
    g_apps[id].shm->width = (u32)cw;
    g_apps[id].shm->height = (u32)ch;
    WmInitPayload p = { .w = (u32)cw, .h = (u32)ch, .theme_id = (u32)g_theme_id, .cur_wp = (u32)wm_get_wallpaper() };
    host_send_msg_reliable(id, WM_EV_RESIZE, &p, sizeof(p));
}

void host_send_theme_all(ThemeId tid, int wp) {
    WmThemePayload p = { .theme_id = (u32)tid, .cur_wp = (u32)wp };
    for (int i = 0; i < APP_COUNT; i++) {
        if (g_apps[i].running && g_apps[i].shm) {
            g_apps[i].shm->theme_id = (u32)tid;
            g_apps[i].shm->cur_wp = (u32)wp;
            host_send_msg((AppId)i, WM_EV_THEME, &p, sizeof(p));
        }
    }
}

void host_send_focus(AppId id, bool focused) {
    if (id >= APP_COUNT || !g_apps[id].running || !g_apps[id].shm) return;
    g_apps[id].shm->focused = focused ? 1U : 0U;
    WmFocusPayload p = { .focused = focused ? 1U : 0U };
    host_send_msg(id, WM_EV_FOCUS, &p, sizeof(p));
}

void host_send_open_file(AppId id, const char *name, const char *content, usize len) {
    if (id >= APP_COUNT || !g_apps[id].running || !g_apps[id].shm) return;
    OliveAppShm *shm = g_apps[id].shm;
    g_strcpy_lim(shm->open_arg, name ? name : "", sizeof(shm->open_arg));
    if (len >= sizeof(shm->open_content)) len = sizeof(shm->open_content) - 1;
    if (content && len > 0) g_memcpy(shm->open_content, content, len);
    shm->open_content[len] = 0;
    shm->open_content_len = (u32)len;
    host_send_msg_reliable(id, WM_EV_OPEN_FILE, shm->open_arg, u_strlen(shm->open_arg));
}

static void handle_rpc_req(AppId id, HostedApp *a, const OliveMsg *msg) {
    if (msg->data_len < sizeof(AppRpcReqPayload)) return;
    AppRpcReqPayload req;
    g_memcpy(&req, msg->data, sizeof(req));
    req.arg[sizeof(req.arg) - 1] = 0;

    const OliveAppMeta *meta = wm_app_meta(id);
    WmRpcRepPayload rep;
    g_memset(&rep, 0, sizeof(rep));
    rep.status = OLIVE_ERR_ACCESS;

    switch (req.op) {
    case RPC_FS_LIST:
        if (!meta->needs_fs || !g_has_ramfs) break;
        {
            char names[RAMFS_MAX_FILES][24];
            u32 sizes[RAMFS_MAX_FILES];
            i64 cnt = ramfs_list_names(names, sizes, RAMFS_MAX_FILES);
            if (cnt < 0) { rep.status = (i32)cnt; break; }
            /* Pack into shm->rpc_buf as NUL-separated records? Better: simple struct array */
            usize pos = 0;
            u32 packed = 0;
            for (i64 i = 0; i < cnt && pos + 28 < OLIVE_RPC_BUF_SZ; i++) {
                g_memcpy(a->shm->rpc_buf + pos, names[i], 24);
                pos += 24;
                u32 sz = sizes[i];
                g_memcpy(a->shm->rpc_buf + pos, &sz, 4);
                pos += 4;
                packed++;
            }
            a->shm->rpc_len = (u32)pos;
            rep.status = OLIVE_OK;
            rep.v0 = packed;
            rep.len = (u32)pos;
        }
        break;

    case RPC_FS_READ:
        if (!meta->needs_fs || !g_has_ramfs) break;
        if (is_wifi_secret_path(req.arg) && id != APP_WIFI) {
            rep.status = OLIVE_ERR_ACCESS;
            g_strcpy_lim(rep.err, "restricted", sizeof(rep.err));
            break;
        }
        {
            i64 n = ramfs_read_file(req.arg, (char *)a->shm->rpc_buf, OLIVE_RPC_BUF_SZ - 1);
            if (n < 0) {
                rep.status = OLIVE_ERR_NOTFOUND;
                g_strcpy_lim(rep.err, "file not found", sizeof(rep.err));
            } else {
                a->shm->rpc_buf[n] = 0;
                a->shm->rpc_len = (u32)n;
                rep.status = OLIVE_OK;
                rep.len = (u32)n;
            }
        }
        break;

    case RPC_FS_WRITE:
        if (!meta->needs_fs || !g_has_ramfs) break;
        if (is_wifi_secret_path(req.arg) && id != APP_WIFI) {
            rep.status = OLIVE_ERR_ACCESS;
            g_strcpy_lim(rep.err, "restricted", sizeof(rep.err));
            break;
        }
        {
            usize wlen = req.len;
            if (wlen > OLIVE_RPC_BUF_SZ) wlen = OLIVE_RPC_BUF_SZ;
            i64 rc = ramfs_write_file(req.arg, (const char *)a->shm->rpc_buf, wlen);
            if (is_wifi_secret_path(req.arg)) {
                volatile u8 *vp = (volatile u8 *)a->shm->rpc_buf;
                for (usize zi = 0; zi < wlen; zi++) vp[zi] = 0;
            }
            rep.status = (i32)rc;
            if (rc != OLIVE_OK) g_strcpy_lim(rep.err, "write failed", sizeof(rep.err));
        }
        break;

    case RPC_FS_REMOVE:
        if (!meta->needs_fs || !g_has_ramfs) break;
        if (is_wifi_secret_path(req.arg) && id != APP_WIFI) {
            rep.status = OLIVE_ERR_ACCESS;
            g_strcpy_lim(rep.err, "restricted", sizeof(rep.err));
            break;
        }
        {
            i64 rc = ramfs_remove_file(req.arg);
            rep.status = (i32)rc;
            if (rc != OLIVE_OK) g_strcpy_lim(rep.err, "remove failed", sizeof(rep.err));
        }
        break;

    case RPC_FS_LIST_EX:
        if (!meta->needs_fs || !g_has_ramfs) break;
        {
            static RamfsEntry s_ents[RAMFS_MAX_FILES];
            i64 cnt = ramfs_list_ex(s_ents, RAMFS_MAX_FILES);
            if (cnt < 0) { rep.status = (i32)cnt; break; }
            usize bytes = (usize)cnt * sizeof(RamfsEntry);
            if (bytes > OLIVE_RPC_BUF_SZ) {
                cnt = (i64)(OLIVE_RPC_BUF_SZ / sizeof(RamfsEntry));
                bytes = (usize)cnt * sizeof(RamfsEntry);
            }
            if (bytes > 0) g_memcpy(a->shm->rpc_buf, s_ents, bytes);
            a->shm->rpc_len = (u32)bytes;
            rep.status = OLIVE_OK;
            rep.v0 = (u32)cnt;
            rep.len = (u32)bytes;
        }
        break;

    case RPC_FS_MKDIR:
        if (!meta->needs_fs || !g_has_ramfs) break;
        {
            i64 rc = ramfs_mkdir(req.arg);
            rep.status = (i32)rc;
            if (rc != OLIVE_OK) g_strcpy_lim(rep.err, "mkdir failed", sizeof(rep.err));
        }
        break;

    case RPC_FS_CHMOD:
        if (!meta->needs_fs || !g_has_ramfs) break;
        if (is_wifi_secret_path(req.arg) && id != APP_WIFI) {
            rep.status = OLIVE_ERR_ACCESS;
            g_strcpy_lim(rep.err, "restricted", sizeof(rep.err));
            break;
        }
        {
            i64 rc = ramfs_chmod(req.arg, (u16)(req.len & 07777U));
            rep.status = (i32)rc;
            if (rc != OLIVE_OK) g_strcpy_lim(rep.err, "chmod failed", sizeof(rep.err));
        }
        break;

    case RPC_NET_STATUS:
        if (!meta->needs_net || !g_has_netd) break;
        if (netd_get_status(&g_net_status)) {
            g_memcpy(a->shm->rpc_buf, &g_net_status, sizeof(OliveNetStatus));
            a->shm->net_status = g_net_status;
            a->shm->rpc_len = sizeof(OliveNetStatus);
            rep.status = OLIVE_OK;
            rep.len = sizeof(OliveNetStatus);
        } else {
            rep.status = OLIVE_ERR_AGAIN;
        }
        break;

    case RPC_NET_PING:
        if (!meta->needs_net || !g_has_netd) break;
        sys_watchdog_pet(INIT_CAP_SYSINFO, 0);
        {
            u32 ip = 0, rtt = 0;
            if (netd_ping_host(req.arg, &ip, &rtt, rep.err, sizeof(rep.err))) {
                rep.status = OLIVE_OK;
                rep.v0 = ip;
                rep.v1 = rtt;
            } else {
                rep.status = OLIVE_ERR_AGAIN;
            }
        }
        sys_watchdog_pet(INIT_CAP_SYSINFO, 0);
        break;

    case RPC_NET_DNS:
        if (!meta->needs_net || !g_has_netd) break;
        sys_watchdog_pet(INIT_CAP_SYSINFO, 0);
        {
            u32 ip = 0;
            if (netd_dns_lookup(req.arg, &ip)) {
                rep.status = OLIVE_OK;
                rep.v0 = ip;
            } else {
                rep.status = OLIVE_ERR_NOTFOUND;
                g_strcpy_lim(rep.err, "DNS failed", sizeof(rep.err));
            }
        }
        sys_watchdog_pet(INIT_CAP_SYSINFO, 0);
        break;

    case RPC_NET_DHCP:
        if (!meta->needs_net || !g_has_netd) break;
        sys_watchdog_pet(INIT_CAP_SYSINFO, 0);
        if (netd_dhcp_acquire(&g_net_status, rep.err, sizeof(rep.err))) {
            g_memcpy(a->shm->rpc_buf, &g_net_status, sizeof(OliveNetStatus));
            a->shm->net_status = g_net_status;
            a->shm->rpc_len = sizeof(OliveNetStatus);
            rep.status = OLIVE_OK;
            rep.len = sizeof(OliveNetStatus);
        } else {
            rep.status = OLIVE_ERR_AGAIN;
        }
        sys_watchdog_pet(INIT_CAP_SYSINFO, 0);
        break;

    case RPC_NET_FETCH:
        if (!meta->needs_net || !g_has_netd || msg->cap_count < 1 || msg->caps[0] == 0) {
            if (msg->cap_count >= 1 && msg->caps[0]) sys_cap_close(msg->caps[0]);
            rep.status = OLIVE_ERR_INVAL;
            break;
        }
        sys_watchdog_pet(INIT_CAP_SYSINFO, 0);
        {
            u32 vmo_cap = msg->caps[0];
            OliveMsg tx, rx;
            g_memset(&tx, 0, sizeof(tx));
            tx.tag = NET_OP_FETCH;
            tx.cap_count = 1;
            tx.caps[0] = vmo_cap;
            if (sys_chan_send(INIT_CAP_NETD, &tx) == OLIVE_OK &&
                sys_chan_recv(INIT_CAP_NETD, &rx) == OLIVE_OK &&
                rx.tag == NET_TAG_OK) {
                rep.status = OLIVE_OK;
            } else {
                rep.status = OLIVE_ERR_AGAIN;
                g_strcpy_lim(rep.err, "fetch failed", sizeof(rep.err));
            }
            sys_cap_close(vmo_cap);
        }
        sys_watchdog_pet(INIT_CAP_SYSINFO, 0);
        break;

    case RPC_WIFI_CTL:
        if (!meta->needs_sysinfo && !meta->needs_net) break;
        {
            OliveWifiCtl ctl;
            g_memcpy(&ctl, a->shm->rpc_buf, sizeof(ctl));
            sys_watchdog_pet(INIT_CAP_SYSINFO, 0);
            i64 rc = sys_wifi_ctl(INIT_CAP_SYSINFO, &ctl);
            sys_watchdog_pet(INIT_CAP_SYSINFO, 0);
            g_memset(ctl.pass, 0, sizeof(ctl.pass));
            g_memcpy(a->shm->rpc_buf, &ctl, sizeof(ctl));
            a->shm->rpc_len = sizeof(ctl);
            if (g_has_netd) netd_get_status(&g_net_status);
            a->shm->net_status = g_net_status;
            rep.status = (i32)rc;
            rep.len = sizeof(ctl);
        }
        break;

    case RPC_AUDIO_CTL:
        if (!meta->needs_sysinfo) break;
        {
            AppAudioCtlReq areq;
            g_memcpy(&areq, a->shm->rpc_buf, sizeof(areq));
            if (areq.op == OLIVE_AUDIO_OP_WRITE_PCM) {
                rep.status = OLIVE_ERR_INVAL;
                break;
            }
            rep.status = (i32)sys_audio_ctl(INIT_CAP_SYSINFO, areq.op, areq.arg1, areq.arg2);
        }
        break;

    default:
        rep.status = OLIVE_ERR_INVAL;
        break;
    }

    host_send_msg_reliable(id, WM_EV_RPC_REP, &rep, sizeof(rep));
}

static void handle_app_action(AppId id, const AppActionPayload *act) {
    const OliveAppMeta *meta = wm_app_meta(id);
    switch (act->action) {
    case ACT_SET_THEME:
        if (act->val >= 0 && act->val < THEME_COUNT) wm_set_theme((ThemeId)act->val);
        break;
    case ACT_SET_WALLPAPER:
        wm_set_wallpaper(act->val);
        break;
    case ACT_REPLAY_SPLASH:
        wm_play_bootsplash();
        break;
    case ACT_REBOOT:
        if (meta->needs_sysinfo) {
            wm_shutdown(true);
        }
        break;
    case ACT_POWEROFF:
        if (meta->needs_sysinfo) {
            wm_shutdown(false);
        }
        break;
    case ACT_SAVELOG:
        if (meta->needs_sysinfo) {
            wm_shutdown_mode(true, OLIVE_REBOOT_SAVELOG);
        }
        break;
    case ACT_BOOTLOG_TEST:
        if (meta->needs_sysinfo) {
            u64 mode = (u64)(u32)act->val;
            if (mode == OLIVE_REBOOT_TEST_DESKTOP_FREEZE) {
                u_print("[DESKTOP] Test freeze requested — stalling desktop loop only (kernel stays alive)\n");
                sys_watchdog_pet(INIT_CAP_SYSINFO, 5000ULL);
                for (;;) {
                    sys_sleep_ms(500);
                }
            }
            if (mode == OLIVE_REBOOT_TEST_PANIC ||
                mode == OLIVE_REBOOT_TEST_CORRUPT ||
                mode == OLIVE_REBOOT_TEST_PARTIAL) {
                wm_shutdown_mode(true, mode);
            }
        }
        break;
    case ACT_KILL_APP:
        if (meta->needs_sysinfo && act->val >= 0 && act->val < APP_COUNT) {
            wm_close_app((AppId)act->val);
        }
        break;
    case ACT_RESTART_APP:
        if (act->val >= 0 && act->val < APP_COUNT) {
            wm_restart_app((AppId)act->val);
        }
        break;
    case ACT_SET_MONITOR_TAB:
        wm_open_app(APP_MONITOR);
        break;
    case ACT_SET_SUBTITLE:
        wm_set_subtitle(id, act->text);
        break;
    case ACT_SET_BRIGHTNESS:
        wm_set_brightness((u32)act->val);
        break;
    default:
        break;
    }
}

void host_poll_all(u64 now_ns) {
    for (int i = 0; i < APP_COUNT; i++) {
        HostedApp *a = &g_apps[i];
        if (!a->running) continue;

        /* Drain up to 16 queued IPC messages per app per loop */
        for (int iter = 0; iter < 16 && a->running; iter++) {
            OliveMsg msg;
            i64 rc = sys_chan_try_recv(a->wm_chan, &msg);
            if (rc == OLIVE_ERR_AGAIN) {
                OliveProcStatus pst;
                g_memset(&pst, 0, sizeof(pst));
                if (sys_proc_status(a->proc_cap, &pst) == OLIVE_OK && !pst.alive) {
                    i64 code = sys_thread_join(a->thr_cap);
                    sys_proc_status(a->proc_cap, &pst);
                    if (pst.exit_code == 0) pst.exit_code = code;
                    bool was_closing = a->closing;
                    host_cleanup_slot(a);
                    if (!was_closing && (pst.crashed || pst.exit_code < 0)) {
                        wm_on_app_crashed((AppId)i, &pst);
                    } else if (!was_closing) {
                        wm_close_app((AppId)i);
                    }
                    host_broadcast_summaries();
                }
                break;
            }
            if (rc == OLIVE_ERR_CLOSED || rc < 0) {
                OliveProcStatus pst;
                g_memset(&pst, 0, sizeof(pst));
                sys_proc_status(a->proc_cap, &pst);
                if (pst.alive) {
                    sys_proc_kill(a->proc_cap, -1);
                }
                i64 code = sys_thread_join(a->thr_cap);
                sys_proc_status(a->proc_cap, &pst);
                if (pst.exit_code == 0) pst.exit_code = code;
                bool was_closing = a->closing;
                host_cleanup_slot(a);
                if (!was_closing && (pst.crashed || pst.exit_code < 0)) {
                    wm_on_app_crashed((AppId)i, &pst);
                } else if (!was_closing) {
                    wm_close_app((AppId)i);
                }
                host_broadcast_summaries();
                break;
            }

            u32 consumed_caps = 0;
            switch (msg.tag) {
            case APP_MSG_COMMIT:
                if (msg.data_len >= sizeof(AppCommitPayload)) {
                    AppCommitPayload cp;
                    g_memcpy(&cp, msg.data, sizeof(cp));
                    a->has_committed = true;
                    a->want_tick_ms = cp.want_tick_ms;
                    Rect wr = wm_get_window_rect((AppId)i);
                    Rect dr = { wr.x + 1 + cp.x, wr.y + 38 + cp.y, cp.w, cp.h };
                    if (cp.w <= 0 || cp.h <= 0) dr = wr;
                    wm_request_redraw_rect(dr);
                }
                break;
            case APP_MSG_TOAST:
                if (msg.data_len > 0) {
                    char tbuf[64];
                    usize n = msg.data_len < 63 ? msg.data_len : 63;
                    g_memcpy(tbuf, msg.data, n);
                    tbuf[n] = 0;
                    wm_show_toast(tbuf);
                }
                break;
            case APP_MSG_OPEN_APP:
                if (msg.data_len >= sizeof(AppOpenPayload)) {
                    AppOpenPayload op;
                    g_memcpy(&op, msg.data, sizeof(op));
                    op.open_name[sizeof(op.open_name) - 1] = 0;
                    if (op.app_id < APP_COUNT) {
                        wm_open_app_with_arg((AppId)op.app_id, op.open_name);
                    }
                }
                break;
            case APP_MSG_ACTION:
                if (msg.data_len >= sizeof(AppActionPayload)) {
                    AppActionPayload act;
                    g_memcpy(&act, msg.data, sizeof(act));
                    act.text[sizeof(act.text) - 1] = 0;
                    handle_app_action((AppId)i, &act);
                }
                break;
            case APP_MSG_RPC_REQ:
                if (msg.data_len >= sizeof(AppRpcReqPayload)) {
                    AppRpcReqPayload rq;
                    g_memcpy(&rq, msg.data, sizeof(rq));
                    if (rq.op == RPC_NET_FETCH && msg.cap_count >= 1 && msg.caps[0]) {
                        consumed_caps = 1;
                    }
                }
                handle_rpc_req((AppId)i, a, &msg);
                break;
            default:
                break;
            }
            for (u32 ci = consumed_caps; ci < msg.cap_count && ci < OLIVE_MSG_MAX_CAPS; ci++) {
                if (msg.caps[ci]) sys_cap_close(msg.caps[ci]);
            }
        }

        /* Deliver periodic tick if requested by this app */
        if (a->running && a->want_tick_ms > 0 && wm_is_window_open((AppId)i)) {
            u64 interval_ns = (u64)a->want_tick_ms * 1000000ULL;
            if (now_ns - a->last_tick_ns >= interval_ns) {
                a->last_tick_ns = now_ns;
                host_sync_shm_telemetry(a, (AppId)i);
                WmTickPayload tp = { .now_ns = now_ns };
                host_send_msg((AppId)i, WM_EV_TICK, &tp, sizeof(tp));
            }
        }
    }
}

bool host_wait_ready(AppId id, u32 timeout_ms) {
    u64 start = sys_get_time_ns();
    u64 limit = (u64)timeout_ms * 1000000ULL;
    while (sys_get_time_ns() - start < limit) {
        u64 now = sys_get_time_ns();
        host_poll_all(now);
        if (id < APP_COUNT && g_apps[id].has_committed) return true;
        if (id < APP_COUNT && !g_apps[id].running) return false;
        sys_sleep_ms(4);
    }
    return false;
}
