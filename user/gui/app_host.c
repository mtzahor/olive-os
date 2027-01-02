#include "gui.h"
#include "../olive.h"
#include <olive/ramfs.h>
#include <olive/net.h>
#include <olive/install_probe.h>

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

static bool msg_data_eq(const OliveMsg *rx, const char *s) {
    usize slen = u_strlen(s);
    if (rx->data_len != slen) return false;
    for (usize i = 0; i < slen; i++) {
        if (rx->data[i] != (u8)s[i]) return false;
    }
    return true;
}

static i64 ramfs_err_code(const OliveMsg *rx) {
    if (msg_data_eq(rx, "permission denied")) return OLIVE_ERR_ACCESS;
    if (msg_data_eq(rx, "not found")) return OLIVE_ERR_NOTFOUND;
    if (msg_data_eq(rx, "is a dir") || msg_data_eq(rx, "not empty") ||
        msg_data_eq(rx, "exists") || msg_data_eq(rx, "bad name") ||
        msg_data_eq(rx, "bad req")) {
        return OLIVE_ERR_INVAL;
    }
    return -1;
}

static i64 ramfs_send_op(u32 caller, u32 op, const void *data, usize len) {
    OliveMsg msg;
    g_memset(&msg, 0, sizeof(msg));
    msg.tag = RAMFS_MAKE_TAG(op, caller);
    if (len > OLIVE_MSG_MAX_DATA) len = OLIVE_MSG_MAX_DATA;
    msg.data_len = (u32)len;
    if (len > 0) g_memcpy(msg.data, data, len);
    return sys_chan_send(INIT_CAP_RAMFS, &msg);
}

i64 ramfs_list_ex(u32 caller, RamfsEntry *out, i32 max_entries) {
    if (!g_has_ramfs || !out || max_entries <= 0) return 0;
    if (ramfs_send_op(caller, RAMFS_OP_LIST_EX, NULL, 0) != OLIVE_OK) return -1;
    i32 cnt = 0;
    for (;;) {
        OliveMsg rx;
        if (sys_chan_recv(INIT_CAP_RAMFS, &rx) != OLIVE_OK) return -1;
        if (rx.tag == RAMFS_TAG_DONE) break;
        if (rx.tag == RAMFS_TAG_ERR) return ramfs_err_code(&rx);
        if (rx.tag == RAMFS_TAG_RESP && rx.data_len >= sizeof(RamfsEntry) && cnt < max_entries) {
            g_memcpy(&out[cnt], rx.data, sizeof(RamfsEntry));
            out[cnt].name[RAMFS_MAX_NAME - 1] = 0;
            cnt++;
        }
    }
    return cnt;
}

i64 ramfs_list_names(u32 caller, char names[][24], u32 sizes[], i32 max_files) {
    if (!g_has_ramfs || max_files <= 0) return 0;
    static RamfsEntry s_ents[RAMFS_MAX_FILES];
    i64 total = ramfs_list_ex(caller, s_ents, RAMFS_MAX_FILES);
    if (total < 0) return total;
    i32 cnt = 0;
    for (i64 i = 0; i < total && cnt < max_files; i++) {
        if (s_ents[i].flags & RAMFS_FLAG_DIR) continue;
        g_strcpy_lim(names[cnt], s_ents[i].name, 24);
        sizes[cnt] = s_ents[i].size;
        cnt++;
    }
    return cnt;
}

i64 ramfs_read_file(u32 caller, const char *name, char *out, usize cap) {
    if (!g_has_ramfs || cap < 2) return -1;
    if (ramfs_send_op(caller, RAMFS_OP_READ, name, u_strlen(name)) != OLIVE_OK) return -1;
    usize pos = 0;
    for (;;) {
        OliveMsg rx;
        if (sys_chan_recv(INIT_CAP_RAMFS, &rx) != OLIVE_OK) return -1;
        if (rx.tag == RAMFS_TAG_DONE) break;
        if (rx.tag == RAMFS_TAG_ERR) return ramfs_err_code(&rx);
        if (rx.tag == RAMFS_TAG_RESP) {
            usize copy = rx.data_len;
            if (pos + copy >= cap) copy = cap - 1 - pos;
            if (copy > 0) { g_memcpy(out + pos, rx.data, copy); pos += copy; }
        }
    }
    out[pos] = 0;
    return (i64)pos;
}

i64 ramfs_write_file(u32 caller, const char *name, const char *data, usize len) {
    if (!g_has_ramfs) return -1;
    usize nlen = u_strlen(name);
    if (nlen == 0 || nlen >= RAMFS_MAX_NAME) return -1;
    usize max_chunk = OLIVE_MSG_MAX_DATA - 1 - nlen;
    usize first = len < max_chunk ? len : max_chunk;

    u8 pkt[OLIVE_MSG_MAX_DATA];
    pkt[0] = (u8)nlen;
    g_memcpy(pkt + 1, name, nlen);
    if (first > 0) g_memcpy(pkt + 1 + nlen, data, first);
    if (ramfs_send_op(caller, RAMFS_OP_WRITE, pkt, 1 + nlen + first) != OLIVE_OK) return -1;
    OliveMsg rx;
    if (sys_chan_recv(INIT_CAP_RAMFS, &rx) != OLIVE_OK) return -1;
    if (rx.tag != RAMFS_TAG_DONE) return ramfs_err_code(&rx);

    usize off = first;
    while (off < len) {
        usize chunk = len - off;
        if (chunk > max_chunk) chunk = max_chunk;
        pkt[0] = (u8)nlen;
        g_memcpy(pkt + 1, name, nlen);
        g_memcpy(pkt + 1 + nlen, data + off, chunk);
        if (ramfs_send_op(caller, RAMFS_OP_APPEND, pkt, 1 + nlen + chunk) != OLIVE_OK) return -1;
        if (sys_chan_recv(INIT_CAP_RAMFS, &rx) != OLIVE_OK) return -1;
        if (rx.tag != RAMFS_TAG_DONE) return ramfs_err_code(&rx);
        off += chunk;
    }
    return OLIVE_OK;
}

i64 ramfs_write_file_mode(u32 caller, const char *name, const char *data, usize len, u16 mode) {
    if (!g_has_ramfs) return -1;
    usize nlen = u_strlen(name);
    if (nlen == 0 || nlen >= RAMFS_MAX_NAME || nlen + 3 >= OLIVE_MSG_MAX_DATA) return -1;
    usize max_first = OLIVE_MSG_MAX_DATA - 3 - nlen;
    usize first = len < max_first ? len : max_first;
    bool need_chmod = (len > first) && ((mode & 0200U) == 0U);
    u16 init_mode = need_chmod ? (u16)(mode | 0200U) : mode;

    u8 pkt[OLIVE_MSG_MAX_DATA];
    pkt[0] = (u8)(init_mode & 0xFFU);
    pkt[1] = (u8)((init_mode >> 8) & 0xFFU);
    pkt[2] = (u8)nlen;
    g_memcpy(pkt + 3, name, nlen);
    if (first > 0) g_memcpy(pkt + 3 + nlen, data, first);
    if (ramfs_send_op(caller, RAMFS_OP_WRITE_MODE, pkt, 3 + nlen + first) != OLIVE_OK) return -1;
    OliveMsg rx;
    i64 src = sys_chan_recv(INIT_CAP_RAMFS, &rx);
    volatile u8 *vp = (volatile u8 *)pkt;
    for (usize zi = 0; zi < sizeof(pkt); zi++) vp[zi] = 0;
    if (src != OLIVE_OK) return -1;
    if (rx.tag != RAMFS_TAG_DONE) return ramfs_err_code(&rx);

    usize max_chunk = OLIVE_MSG_MAX_DATA - 1 - nlen;
    usize off = first;
    while (off < len) {
        usize chunk = len - off;
        if (chunk > max_chunk) chunk = max_chunk;
        pkt[0] = (u8)nlen;
        g_memcpy(pkt + 1, name, nlen);
        g_memcpy(pkt + 1 + nlen, data + off, chunk);
        if (ramfs_send_op(caller, RAMFS_OP_APPEND, pkt, 1 + nlen + chunk) != OLIVE_OK) {
            for (usize zi = 0; zi < sizeof(pkt); zi++) vp[zi] = 0;
            return -1;
        }
        src = sys_chan_recv(INIT_CAP_RAMFS, &rx);
        for (usize zi = 0; zi < sizeof(pkt); zi++) vp[zi] = 0;
        if (src != OLIVE_OK) return -1;
        if (rx.tag != RAMFS_TAG_DONE) return ramfs_err_code(&rx);
        off += chunk;
    }
    if (need_chmod) {
        pkt[0] = (u8)(mode & 0xFFU);
        pkt[1] = (u8)((mode >> 8) & 0xFFU);
        pkt[2] = (u8)nlen;
        g_memcpy(pkt + 3, name, nlen);
        if (ramfs_send_op(caller, RAMFS_OP_CHMOD, pkt, 3 + nlen) != OLIVE_OK) return -1;
        src = sys_chan_recv(INIT_CAP_RAMFS, &rx);
        for (usize zi = 0; zi < sizeof(pkt); zi++) vp[zi] = 0;
        if (src != OLIVE_OK) return -1;
        if (rx.tag != RAMFS_TAG_DONE) return ramfs_err_code(&rx);
    }
    return OLIVE_OK;
}

i64 ramfs_remove_file(u32 caller, const char *name) {
    if (!g_has_ramfs) return -1;
    if (ramfs_send_op(caller, RAMFS_OP_REMOVE, name, u_strlen(name)) != OLIVE_OK) return -1;
    OliveMsg rx;
    if (sys_chan_recv(INIT_CAP_RAMFS, &rx) != OLIVE_OK) return -1;
    if (rx.tag != RAMFS_TAG_DONE) return ramfs_err_code(&rx);
    return OLIVE_OK;
}

i64 ramfs_mkdir(u32 caller, const char *name) {
    if (!g_has_ramfs) return -1;
    usize nlen = u_strlen(name);
    if (nlen == 0 || nlen >= RAMFS_MAX_NAME) return -1;
    if (ramfs_send_op(caller, RAMFS_OP_MKDIR, name, nlen) != OLIVE_OK) return -1;
    OliveMsg rx;
    if (sys_chan_recv(INIT_CAP_RAMFS, &rx) != OLIVE_OK) return -1;
    if (rx.tag != RAMFS_TAG_DONE) return ramfs_err_code(&rx);
    return OLIVE_OK;
}

i64 ramfs_chmod(u32 caller, const char *name, u16 mode) {
    if (!g_has_ramfs) return -1;
    usize nlen = u_strlen(name);
    if (nlen == 0 || nlen >= RAMFS_MAX_NAME || nlen + 2 > OLIVE_MSG_MAX_DATA) return -1;
    u8 pkt[OLIVE_MSG_MAX_DATA];
    pkt[0] = (u8)(mode & 0xFFU);
    pkt[1] = (u8)((mode >> 8) & 0xFFU);
    g_memcpy(pkt + 2, name, nlen);
    if (ramfs_send_op(caller, RAMFS_OP_CHMOD, pkt, 2 + nlen) != OLIVE_OK) return -1;
    OliveMsg rx;
    if (sys_chan_recv(INIT_CAP_RAMFS, &rx) != OLIVE_OK) return -1;
    if (rx.tag != RAMFS_TAG_DONE) return ramfs_err_code(&rx);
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
    u32  gen;
    u32  pid;
    u32  proc_cap;
    u32  thr_cap;
    u32  wm_chan;
    u32  surf_vmo;
    u32  gpu_surf_id;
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
static void host_send_msg_reliable(AppId id, u64 tag, const void *payload, usize len);

/* ---- Background RPC Worker Threads (Keep compositor loop non-blocking) ---- */
#define ASYNC_REQ_CAP 4U
#define ASYNC_REP_CAP 8U

_Static_assert(sizeof(OliveWifiCtl) <= 256U, "OliveWifiCtl must fit in AsyncRpcRep.out_buf");
_Static_assert(sizeof(OliveNetStatus) <= 256U, "OliveNetStatus must fit in AsyncRpcRep.out_buf");

typedef struct {
    AppId app_id;
    u32   gen;
    u32   op;
    u32   len;
    u32   cap0;
    char  arg[128];
    u8    buf[OLIVE_RPC_BUF_SZ];
} AsyncRpcReq;

typedef struct {
    AppId          app_id;
    u32            gen;
    u32            op;
    WmRpcRepPayload rep;
    u32            out_len;
    bool           scrub_buf;
    bool           has_net_status;
    OliveNetStatus net_status;
    u8             out_buf[256];
} AsyncRpcRep;

typedef struct {
    volatile u32 lock;
    u32 head, tail, count;
    AsyncRpcReq q[ASYNC_REQ_CAP];
} AsyncReqRing;

typedef struct {
    volatile u32 lock;
    u32 head, tail, count;
    AsyncRpcRep q[ASYNC_REP_CAP];
} AsyncRepRing;

static void u_lock(volatile u32 *l) {
    while (__atomic_exchange_n(l, 1U, __ATOMIC_ACQUIRE) != 0U) {
        sys_yield();
    }
}

static void u_unlock(volatile u32 *l) {
    __atomic_store_n(l, 0U, __ATOMIC_RELEASE);
}

static void u_scrub(void *p, usize n) {
    volatile u8 *vp = (volatile u8 *)p;
    for (usize i = 0; i < n; i++) vp[i] = 0;
}

static AsyncReqRing g_net_req_q;
static AsyncRepRing g_net_rep_q;
static u32 g_net_notify = 0;
static volatile u32 g_net_refresh_req = 0;
static bool g_net_worker_ok = false;
static u8 g_net_worker_stack[32768] __attribute__((aligned(16)));

static AsyncReqRing g_stor_req_q;
static AsyncRepRing g_stor_rep_q;
static u32 g_stor_notify = 0;
static volatile u32 g_stor_in_flight = 0;
static bool g_stor_worker_ok = false;
static u8 g_stor_worker_stack[32768] __attribute__((aligned(16)));
static u8 s_stor_vbuf[262144];

static bool buf_eq_fast(const u8 *a, const u8 *b, u32 len) {
    u32 i = 0;
    while (i + 8U <= len) {
        u64 va = 0, vb = 0;
        g_memcpy(&va, a + i, 8);
        g_memcpy(&vb, b + i, 8);
        if (va != vb) return false;
        i += 8U;
    }
    while (i < len) {
        if (a[i] != b[i]) return false;
        i++;
    }
    return true;
}

static bool async_req_push(AsyncReqRing *r, const AsyncRpcReq *item) {
    u_lock(&r->lock);
    if (r->count >= ASYNC_REQ_CAP) {
        u_unlock(&r->lock);
        return false;
    }
    g_memcpy(&r->q[r->tail], item, sizeof(*item));
    r->tail = (r->tail + 1U) % ASYNC_REQ_CAP;
    r->count++;
    u_unlock(&r->lock);
    return true;
}

static bool async_req_pop(AsyncReqRing *r, AsyncRpcReq *out, bool scrub_slot) {
    u_lock(&r->lock);
    if (r->count == 0) {
        u_unlock(&r->lock);
        return false;
    }
    g_memcpy(out, &r->q[r->head], sizeof(*out));
    if (scrub_slot) u_scrub(r->q[r->head].buf, sizeof(r->q[r->head].buf));
    r->head = (r->head + 1U) % ASYNC_REQ_CAP;
    r->count--;
    u_unlock(&r->lock);
    return true;
}

static void async_rep_push(AsyncRepRing *r, const AsyncRpcRep *item) {
    for (u32 tries = 0; tries < 500U; tries++) {
        u_lock(&r->lock);
        if (r->count < ASYNC_REP_CAP) {
            g_memcpy(&r->q[r->tail], item, sizeof(*item));
            r->tail = (r->tail + 1U) % ASYNC_REP_CAP;
            r->count++;
            u_unlock(&r->lock);
            return;
        }
        u_unlock(&r->lock);
        sys_sleep_ms(2);
    }
}

static bool async_rep_pop(AsyncRepRing *r, AsyncRpcRep *out) {
    u_lock(&r->lock);
    if (r->count == 0) {
        u_unlock(&r->lock);
        return false;
    }
    g_memcpy(out, &r->q[r->head], sizeof(*out));
    if (r->q[r->head].scrub_buf) u_scrub(r->q[r->head].out_buf, sizeof(r->q[r->head].out_buf));
    r->head = (r->head + 1U) % ASYNC_REP_CAP;
    r->count--;
    u_unlock(&r->lock);
    return true;
}

static void net_rpc_worker_entry(u64 arg) {
    (void)arg;
    static AsyncRpcReq req;
    static AsyncRpcRep res;
    for (;;) {
        bool did_work = false;
        while (async_req_pop(&g_net_req_q, &req, true)) {
            did_work = true;
            g_memset(&res, 0, sizeof(res));
            res.app_id = req.app_id;
            res.gen = req.gen;
            res.op = req.op;
            res.rep.status = OLIVE_ERR_AGAIN;

            switch (req.op) {
            case RPC_NET_STATUS:
                if (g_has_netd && netd_get_status(&res.net_status)) {
                    g_memcpy(res.out_buf, &res.net_status, sizeof(OliveNetStatus));
                    res.out_len = sizeof(OliveNetStatus);
                    res.has_net_status = true;
                    res.rep.status = OLIVE_OK;
                    res.rep.len = sizeof(OliveNetStatus);
                } else {
                    res.rep.status = OLIVE_ERR_AGAIN;
                }
                break;

            case RPC_NET_PING: {
                u32 ip = 0, rtt = 0;
                if (g_has_netd && netd_ping_host(req.arg, &ip, &rtt, res.rep.err, sizeof(res.rep.err))) {
                    res.rep.status = OLIVE_OK;
                    res.rep.v0 = ip;
                    res.rep.v1 = rtt;
                } else {
                    res.rep.status = OLIVE_ERR_AGAIN;
                }
                break;
            }

            case RPC_NET_DNS: {
                u32 ip = 0;
                if (g_has_netd && netd_dns_lookup(req.arg, &ip)) {
                    res.rep.status = OLIVE_OK;
                    res.rep.v0 = ip;
                } else {
                    res.rep.status = OLIVE_ERR_NOTFOUND;
                    g_strcpy_lim(res.rep.err, "DNS failed", sizeof(res.rep.err));
                }
                break;
            }

            case RPC_NET_DHCP:
                if (g_has_netd && netd_dhcp_acquire(&res.net_status, res.rep.err, sizeof(res.rep.err))) {
                    g_memcpy(res.out_buf, &res.net_status, sizeof(OliveNetStatus));
                    res.out_len = sizeof(OliveNetStatus);
                    res.has_net_status = true;
                    res.rep.status = OLIVE_OK;
                    res.rep.len = sizeof(OliveNetStatus);
                } else {
                    res.rep.status = OLIVE_ERR_AGAIN;
                }
                break;

            case RPC_NET_FETCH: {
                u32 vmo_cap = req.cap0;
                OliveMsg tx, rx;
                g_memset(&tx, 0, sizeof(tx));
                tx.tag = NET_OP_FETCH;
                tx.cap_count = 1;
                tx.caps[0] = vmo_cap;
                if (g_has_netd &&
                    sys_chan_send(INIT_CAP_NETD, &tx) == OLIVE_OK &&
                    sys_chan_recv(INIT_CAP_NETD, &rx) == OLIVE_OK &&
                    rx.tag == NET_TAG_OK) {
                    res.rep.status = OLIVE_OK;
                } else {
                    res.rep.status = OLIVE_ERR_AGAIN;
                    g_strcpy_lim(res.rep.err, "fetch failed", sizeof(res.rep.err));
                }
                if (vmo_cap) sys_cap_close(vmo_cap);
                break;
            }

            case RPC_WIFI_CTL: {
                OliveWifiCtl ctl;
                g_memcpy(&ctl, req.buf, sizeof(ctl));
                u_scrub(req.buf, sizeof(ctl));
                i64 rc = sys_wifi_ctl(INIT_CAP_SYSINFO, &ctl);
                u_scrub(ctl.pass, sizeof(ctl.pass));
                g_memcpy(res.out_buf, &ctl, sizeof(ctl));
                res.out_len = sizeof(ctl);
                res.scrub_buf = true;
                if (g_has_netd && netd_get_status(&res.net_status)) {
                    res.has_net_status = true;
                }
                res.rep.status = (i32)rc;
                res.rep.len = sizeof(ctl);
                break;
            }

            case RPC_SSH_OPEN:
            case RPC_SSH_IO:
            case RPC_SSH_KEYGEN: {
                u32 vmo_cap = req.cap0;
                OliveMsg tx, rx;
                g_memset(&tx, 0, sizeof(tx));
                tx.tag = (req.op == RPC_SSH_OPEN) ? NET_OP_SSH_OPEN
                       : (req.op == RPC_SSH_IO)   ? NET_OP_SSH_IO
                                                  : NET_OP_SSH_KEYGEN;
                tx.cap_count = 1;
                tx.caps[0] = vmo_cap;
                if (g_has_netd &&
                    sys_chan_send(INIT_CAP_NETD, &tx) == OLIVE_OK &&
                    sys_chan_recv(INIT_CAP_NETD, &rx) == OLIVE_OK &&
                    rx.tag == NET_TAG_OK) {
                    res.rep.status = OLIVE_OK;
                } else {
                    res.rep.status = OLIVE_ERR_AGAIN;
                    g_strcpy_lim(res.rep.err, "ssh netd error", sizeof(res.rep.err));
                }
                if (vmo_cap) sys_cap_close(vmo_cap);
                break;
            }

            case RPC_SSH_CLOSE: {
                OliveMsg tx, rx;
                g_memset(&tx, 0, sizeof(tx));
                tx.tag = NET_OP_SSH_CLOSE;
                tx.data_len = 4;
                g_memcpy(tx.data, &req.len, 4);
                if (g_has_netd &&
                    sys_chan_send(INIT_CAP_NETD, &tx) == OLIVE_OK &&
                    sys_chan_recv(INIT_CAP_NETD, &rx) == OLIVE_OK &&
                    rx.tag == NET_TAG_OK) {
                    res.rep.status = OLIVE_OK;
                } else {
                    res.rep.status = OLIVE_ERR_AGAIN;
                }
                break;
            }

            default:
                res.rep.status = OLIVE_ERR_INVAL;
                break;
            }
            async_rep_push(&g_net_rep_q, &res);
        }

        if (__atomic_exchange_n(&g_net_refresh_req, 0U, __ATOMIC_ACQ_REL) != 0U) {
            did_work = true;
            if (g_has_netd) {
                g_memset(&res, 0, sizeof(res));
                res.app_id = APP_COUNT;
                if (netd_get_status(&res.net_status)) {
                    res.has_net_status = true;
                    async_rep_push(&g_net_rep_q, &res);
                }
            }
        }

        if (!did_work) {
            u64 bits = 0;
            if (sys_notify_wait(g_net_notify, &bits) != OLIVE_OK) {
                sys_exit(0);
            }
        }
    }
}

static void stor_rpc_worker_entry(u64 arg) {
    (void)arg;
    static AsyncRpcReq req;
    static AsyncRpcRep res;
    for (;;) {
        bool did_work = false;
        while (async_req_pop(&g_stor_req_q, &req, false)) {
            did_work = true;
            g_memset(&res, 0, sizeof(res));
            res.app_id = req.app_id;
            res.gen = req.gen;
            res.op = req.op;
            res.rep.status = OLIVE_ERR_INVAL;

            switch (req.op) {
            case RPC_STOR_WRITE: {
                AppStorWriteHdr wh;
                g_memcpy(&wh, req.buf, sizeof(wh));
                wh.path[sizeof(wh.path) - 1] = 0;
                if (wh.len > OLIVE_RPC_BUF_SZ - sizeof(wh)) {
                    res.rep.status = OLIVE_ERR_INVAL;
                    break;
                }
                OliveStorWriteReq sreq;
                g_memset(&sreq, 0, sizeof(sreq));
                sreq.vol_id = wh.vol_id;
                sreq.offset = wh.offset;
                sreq.len = wh.len;
                sreq.flags = wh.flags;
                sreq.buf_ptr = (u64)(req.buf + sizeof(wh));
                g_strcpy_lim(sreq.path, wh.path, sizeof(sreq.path));
                res.rep.status = (i32)sys_storage_ctl(INIT_CAP_SYSINFO, OLIVE_STOR_OP_WRITE, (u64)&sreq);
                break;
            }

            case RPC_STOR_MKDIR:
            case RPC_STOR_UNLINK: {
                OliveStorPathReq preq;
                g_memcpy(&preq, req.buf, sizeof(preq));
                preq.path[sizeof(preq.path) - 1] = 0;
                u32 sop = (req.op == RPC_STOR_MKDIR) ? OLIVE_STOR_OP_MKDIR : OLIVE_STOR_OP_UNLINK;
                res.rep.status = (i32)sys_storage_ctl(INIT_CAP_SYSINFO, sop, (u64)&preq);
                break;
            }

            case RPC_STOR_RENAME: {
                OliveStorRenameReq rreq;
                g_memcpy(&rreq, req.buf, sizeof(rreq));
                rreq.old_path[sizeof(rreq.old_path) - 1] = 0;
                rreq.new_path[sizeof(rreq.new_path) - 1] = 0;
                res.rep.status = (i32)sys_storage_ctl(INIT_CAP_SYSINFO, OLIVE_STOR_OP_RENAME, (u64)&rreq);
                break;
            }

            case RPC_STOR_SYNC: {
                OliveStorSyncReq sy;
                g_memcpy(&sy, req.buf, sizeof(sy));
                res.rep.status = (i32)sys_storage_ctl(INIT_CAP_SYSINFO, OLIVE_STOR_OP_SYNC, (u64)&sy);
                break;
            }

            case RPC_STOR_PART_CREATE: {
                OlivePartCreateReq pc;
                g_memcpy(&pc, req.buf, sizeof(pc));
                res.rep.status = (i32)sys_storage_ctl(INIT_CAP_SYSINFO, OLIVE_STOR_OP_PART_CREATE, (u64)&pc);
                break;
            }

            case RPC_STOR_PART_DELETE: {
                OlivePartTargetReq pt;
                g_memcpy(&pt, req.buf, sizeof(pt));
                res.rep.status = (i32)sys_storage_ctl(INIT_CAP_SYSINFO, OLIVE_STOR_OP_PART_DELETE, (u64)&pt);
                break;
            }

            case RPC_STOR_PART_FORMAT: {
                OlivePartFormatReq pf;
                g_memcpy(&pf, req.buf, sizeof(pf));
                res.rep.status = (i32)sys_storage_ctl(INIT_CAP_SYSINFO, OLIVE_STOR_OP_PART_FORMAT, (u64)&pf);
                break;
            }

            case RPC_STOR_INIT_GPT: {
                OliveInitGptReq ig;
                g_memcpy(&ig, req.buf, sizeof(ig));
                res.rep.status = (i32)sys_storage_ctl(INIT_CAP_SYSINFO, OLIVE_STOR_OP_INIT_GPT, (u64)&ig);
                break;
            }

            case RPC_STOR_RESCAN: {
                OlivePartTargetReq pt;
                g_memcpy(&pt, req.buf, sizeof(pt));
                res.rep.status = (i32)sys_storage_ctl(INIT_CAP_SYSINFO, OLIVE_STOR_OP_RESCAN, (u64)&pt);
                break;
            }

            case RPC_STOR_INSTALL_MOD: {
                AppStorInstallModReq im;
                g_memcpy(&im, req.buf, sizeof(im));
                im.dst_path[sizeof(im.dst_path) - 1] = 0;

                u64 msize = 0;
                if (sys_boot_mod_info(INIT_CAP_SYSINFO, im.mod_idx, &msize) != OLIVE_OK || msize == 0) {
                    res.rep.status = OLIVE_ERR_NOTFOUND;
                    g_strcpy_lim(res.rep.err, "module missing", sizeof(res.rep.err));
                    break;
                }
                usize vmo_sz = ((usize)msize + 4095U) & ~(usize)4095U;
                i64 vcap = sys_vmo_create(vmo_sz);
                if (vcap <= 0) { res.rep.status = OLIVE_ERR_NOMEM; break; }
                u64 va = 0;
                if (sys_vmo_map((u32)vcap, 0, VMO_PROT_READ | VMO_PROT_WRITE, &va) != OLIVE_OK || !va) {
                    sys_cap_close((u32)vcap);
                    res.rep.status = OLIVE_ERR_NOMEM;
                    break;
                }
                i64 rlen = sys_boot_mod_read(INIT_CAP_SYSINFO, im.mod_idx, (void *)(usize)va, (usize)msize);
                if (rlen != (i64)msize) {
                    sys_vmo_unmap(va, vmo_sz);
                    sys_cap_close((u32)vcap);
                    res.rep.status = OLIVE_ERR_FAULT;
                    g_strcpy_lim(res.rep.err, "mod read failed", sizeof(res.rep.err));
                    break;
                }

                const u32 chunk_max = 262144U;
                const u8 *src = (const u8 *)(usize)va;
                bool already_ok = false;

                /* Fast path: if existing file matches byte-for-byte, skip rewriting */
                {
                    OliveDirEntry st;
                    g_memset(&st, 0, sizeof(st));
                    OliveStorStatReq sr;
                    g_memset(&sr, 0, sizeof(sr));
                    sr.vol_id = im.vol_id;
                    sr.entry_ptr = (u64)&st;
                    g_strcpy_lim(sr.path, im.dst_path, sizeof(sr.path));
                    if (sys_storage_ctl(INIT_CAP_SYSINFO, OLIVE_STOR_OP_STAT, (u64)&sr) == OLIVE_OK &&
                        !st.is_dir && st.size == (u32)msize) {
                        u32 poff = 0;
                        bool match = true;
                        while (poff < (u32)msize) {
                            u32 chunk = (u32)msize - poff;
                            if (chunk > chunk_max) chunk = chunk_max;
                            OliveStorReadReq rr;
                            g_memset(&rr, 0, sizeof(rr));
                            rr.vol_id = im.vol_id;
                            rr.offset = poff;
                            rr.max_len = chunk;
                            rr.buf_ptr = (u64)s_stor_vbuf;
                            g_strcpy_lim(rr.path, im.dst_path, sizeof(rr.path));
                            i64 rgot = sys_storage_ctl(INIT_CAP_SYSINFO, OLIVE_STOR_OP_READ, (u64)&rr);
                            if (rgot != (i64)chunk || !buf_eq_fast(s_stor_vbuf, src + poff, chunk)) {
                                match = false;
                                break;
                            }
                            poff += chunk;
                        }
                        already_ok = match;
                    }
                }

                i64 err = OLIVE_OK;
                if (!already_ok) {
                    u32 off = 0;
                    while (off < (u32)msize) {
                        u32 chunk = (u32)msize - off;
                        if (chunk > chunk_max) chunk = chunk_max;
                        OliveStorWriteReq wr;
                        g_memset(&wr, 0, sizeof(wr));
                        wr.vol_id = im.vol_id;
                        wr.offset = off;
                        wr.len = chunk;
                        wr.flags = (off == 0) ? (OLIVE_WRITE_CREATE | OLIVE_WRITE_TRUNC) : 0U;
                        wr.buf_ptr = va + off;
                        g_strcpy_lim(wr.path, im.dst_path, sizeof(wr.path));
                        i64 wgot = sys_storage_ctl(INIT_CAP_SYSINFO, OLIVE_STOR_OP_WRITE, (u64)&wr);
                        if (wgot != (i64)chunk) {
                            err = (wgot < 0) ? wgot : OLIVE_ERR_FAULT;
                            g_strcpy_lim(res.rep.err, "write failed", sizeof(res.rep.err));
                            break;
                        }
                        off += chunk;
                    }

                    if (err == OLIVE_OK) {
                        u32 voff = 0;
                        while (voff < (u32)msize) {
                            u32 chunk = (u32)msize - voff;
                            if (chunk > chunk_max) chunk = chunk_max;
                            OliveStorReadReq rr;
                            g_memset(&rr, 0, sizeof(rr));
                            rr.vol_id = im.vol_id;
                            rr.offset = voff;
                            rr.max_len = chunk;
                            rr.buf_ptr = (u64)s_stor_vbuf;
                            g_strcpy_lim(rr.path, im.dst_path, sizeof(rr.path));
                            i64 rgot = sys_storage_ctl(INIT_CAP_SYSINFO, OLIVE_STOR_OP_READ, (u64)&rr);
                            if (rgot != (i64)chunk) {
                                err = OLIVE_ERR_FAULT;
                                g_strcpy_lim(res.rep.err, "verify read failed", sizeof(res.rep.err));
                                break;
                            }
                            if (!buf_eq_fast(s_stor_vbuf, src + voff, chunk)) {
                                err = OLIVE_ERR_FAULT;
                                g_strcpy_lim(res.rep.err, "verify mismatch", sizeof(res.rep.err));
                                break;
                            }
                            voff += chunk;
                        }
                    }
                }

                sys_vmo_unmap(va, vmo_sz);
                sys_cap_close((u32)vcap);
                res.rep.status = (err == OLIVE_OK) ? OLIVE_OK : (i32)err;
                res.rep.v0 = (u32)msize;
                res.rep.v1 = already_ok ? 1U : 0U;
                break;
            }

            default:
                res.rep.status = OLIVE_ERR_INVAL;
                break;
            }
            async_rep_push(&g_stor_rep_q, &res);
            __atomic_sub_fetch(&g_stor_in_flight, 1U, __ATOMIC_RELEASE);
        }

        if (!did_work) {
            u64 bits = 0;
            if (sys_notify_wait(g_stor_notify, &bits) != OLIVE_OK) {
                sys_exit(0);
            }
        }
    }
}

static void host_drain_rep_ring(AsyncRepRing *r) {
    static AsyncRpcRep res;
    while (async_rep_pop(r, &res)) {
        if (res.has_net_status) {
            g_net_status = res.net_status;
        }
        if (res.app_id < APP_COUNT) {
            HostedApp *a = &g_apps[res.app_id];
            if (a->running && a->gen == res.gen && a->shm) {
                if (res.out_len > 0 && res.out_len <= sizeof(res.out_buf)) {
                    g_memcpy(a->shm->rpc_buf, res.out_buf, res.out_len);
                    a->shm->rpc_len = res.out_len;
                }
                if (res.has_net_status) {
                    a->shm->net_status = res.net_status;
                }
                host_send_msg_reliable(res.app_id, WM_EV_RPC_REP, &res.rep, sizeof(res.rep));
            }
        }
        if (res.scrub_buf) {
            u_scrub(res.out_buf, sizeof(res.out_buf));
        }
    }
}

static void host_drain_async_replies(void) {
    host_drain_rep_ring(&g_net_rep_q);
    host_drain_rep_ring(&g_stor_rep_q);
}

void host_request_net_status_refresh(void) {
    if (!g_has_netd || !g_net_worker_ok) return;
    __atomic_store_n(&g_net_refresh_req, 1U, __ATOMIC_RELEASE);
    (void)sys_notify_signal(g_net_notify, 1ULL);
}

void host_wait_stor_idle(u32 timeout_ms) {
    if (!g_stor_worker_ok) return;
    u64 start = sys_get_time_ns();
    u64 limit = (u64)timeout_ms * 1000000ULL;
    while (sys_get_time_ns() - start < limit) {
        host_drain_rep_ring(&g_stor_rep_q);
        u_lock(&g_stor_req_q.lock);
        u32 qcnt = g_stor_req_q.count;
        u_unlock(&g_stor_req_q.lock);
        if (qcnt == 0 && __atomic_load_n(&g_stor_in_flight, __ATOMIC_ACQUIRE) == 0U) {
            break;
        }
        sys_watchdog_pet(INIT_CAP_SYSINFO, 0);
        sys_sleep_ms(10);
    }
}

static bool host_enqueue_async(AsyncReqRing *rq, u32 notify_cap, bool is_stor,
                               AppId id, u32 gen, u32 op, u32 len, u32 cap0,
                               const char *arg, const u8 *buf, usize copy_len,
                               bool scrub_src) {
    static AsyncRpcReq req;
    g_memset(&req, 0, sizeof(req));
    req.app_id = id;
    req.gen = gen;
    req.op = op;
    req.len = len;
    req.cap0 = cap0;
    if (arg) g_strcpy_lim(req.arg, arg, sizeof(req.arg));
    if (copy_len > OLIVE_RPC_BUF_SZ) copy_len = OLIVE_RPC_BUF_SZ;
    if (buf && copy_len > 0) g_memcpy(req.buf, buf, copy_len);
    if (scrub_src && buf && copy_len > 0) u_scrub((void *)buf, copy_len);
    if (is_stor) __atomic_add_fetch(&g_stor_in_flight, 1U, __ATOMIC_ACQ_REL);
    bool ok = async_req_push(rq, &req);
    if (scrub_src && copy_len > 0) u_scrub(req.buf, copy_len);
    if (!ok) {
        if (is_stor) __atomic_sub_fetch(&g_stor_in_flight, 1U, __ATOMIC_RELEASE);
        return false;
    }
    (void)sys_notify_signal(notify_cap, 1ULL);
    return true;
}

bool host_init(void) {
    g_memset(g_apps, 0, sizeof(g_apps));
    g_memset(&g_net_req_q, 0, sizeof(g_net_req_q));
    g_memset(&g_net_rep_q, 0, sizeof(g_net_rep_q));
    g_memset(&g_stor_req_q, 0, sizeof(g_stor_req_q));
    g_memset(&g_stor_rep_q, 0, sizeof(g_stor_rep_q));
    g_net_refresh_req = 0;
    g_stor_in_flight = 0;
    g_net_worker_ok = false;
    g_stor_worker_ok = false;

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

    i64 nnet = sys_notify_create();
    if (nnet > 0) {
        u32 tcap = 0;
        g_net_notify = (u32)nnet;
        if (sys_thread_create(net_rpc_worker_entry,
                              (u64)(uintptr_t)(g_net_worker_stack + sizeof(g_net_worker_stack)),
                              0, &tcap) == OLIVE_OK) {
            if (tcap) sys_cap_close(tcap);
            g_net_worker_ok = true;
        }
    }
    i64 nstor = sys_notify_create();
    if (nstor > 0) {
        u32 tcap = 0;
        g_stor_notify = (u32)nstor;
        if (sys_thread_create(stor_rpc_worker_entry,
                              (u64)(uintptr_t)(g_stor_worker_stack + sizeof(g_stor_worker_stack)),
                              0, &tcap) == OLIVE_OK) {
            if (tcap) sys_cap_close(tcap);
            g_stor_worker_ok = true;
        }
    }
    if (g_has_netd && g_net_worker_ok) {
        host_request_net_status_refresh();
    }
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
    a->shm->night_light_pct = wm_get_night_light();
    a->shm->live_blur_on = gfx_live_blur_enabled() ? 1U : 0U;
    a->shm->hw_plane2_on = wm_hw_plane2_enabled() ? 1U : 0U;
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
    if (a->gpu_surf_id >= OLIVE_GPU_SURF_USER_BASE) {
        (void)sys_gpu_ctl(INIT_CAP_SYSINFO, OLIVE_GPU_OP_SURF_UNREG, a->gpu_surf_id, 0);
        a->gpu_surf_id = 0;
    }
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
    a->gen++;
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
    a->gen++;
    a->pid = (u32)pid;
    a->proc_cap = proc_cap;
    a->thr_cap = thr_cap;
    a->wm_chan = wm_ch;
    a->surf_vmo = (u32)svmo;
    a->gpu_surf_id = 0;
    if ((g_gpu_info.flags & (OLIVE_GPU_FLAG_HW_BLIT | OLIVE_GPU_FLAG_HW_PLANE2)) != 0U &&
        ((stride * 4U) & 63U) == 0U) {
        OliveGpuSurfReg reg;
        g_memset(&reg, 0, sizeof(reg));
        reg.vmo_cap = (u32)svmo;
        reg.byte_offset = OLIVE_SHM_PIXEL_OFF;
        reg.width = stride;
        reg.height = max_h;
        reg.pitch_bytes = stride * 4U;
        reg.flags = OLIVE_GPU_SURF_FLAG_SCANOUT;
        if (sys_gpu_ctl(INIT_CAP_SYSINFO, OLIVE_GPU_OP_SURF_REG, (u64)&reg, 0) == OLIVE_OK) {
            a->gpu_surf_id = reg.out_surf_id;
        }
    }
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

u32 host_get_gpu_surf(AppId id) {
    return (id < APP_COUNT && g_apps[id].running) ? g_apps[id].gpu_surf_id : 0U;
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
            u32 caller = RAMFS_CALLER_APP(id);
            char names[RAMFS_MAX_FILES][24];
            u32 sizes[RAMFS_MAX_FILES];
            i64 cnt = ramfs_list_names(caller, names, sizes, RAMFS_MAX_FILES);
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
        {
            u32 caller = RAMFS_CALLER_APP(id);
            i64 n = ramfs_read_file(caller, req.arg, (char *)a->shm->rpc_buf, OLIVE_RPC_BUF_SZ - 1);
            if (n < 0) {
                rep.status = (i32)n;
                g_strcpy_lim(rep.err, n == OLIVE_ERR_ACCESS ? "permission denied" : "file not found", sizeof(rep.err));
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
        {
            u32 caller = RAMFS_CALLER_APP(id);
            usize wlen = req.len;
            if (wlen > OLIVE_RPC_BUF_SZ) wlen = OLIVE_RPC_BUF_SZ;
            i64 rc = ramfs_write_file(caller, req.arg, (const char *)a->shm->rpc_buf, wlen);
            if (id == APP_WIFI) {
                volatile u8 *vp = (volatile u8 *)a->shm->rpc_buf;
                for (usize zi = 0; zi < wlen; zi++) vp[zi] = 0;
            }
            rep.status = (i32)rc;
            if (rc != OLIVE_OK) {
                g_strcpy_lim(rep.err, rc == OLIVE_ERR_ACCESS ? "permission denied" : "write failed", sizeof(rep.err));
            }
        }
        break;

    case RPC_FS_WRITE_MODE:
        if (!meta->needs_fs || !g_has_ramfs) break;
        {
            u32 caller = RAMFS_CALLER_APP(id);
            u16 mode = (u16)(req.mode & 07777U);
            usize wlen = req.len;
            if (wlen > OLIVE_RPC_BUF_SZ) wlen = OLIVE_RPC_BUF_SZ;
            i64 rc = ramfs_write_file_mode(caller, req.arg, (const char *)a->shm->rpc_buf, wlen, mode);
            if ((mode & 0077U) == 0 || id == APP_WIFI) {
                volatile u8 *vp = (volatile u8 *)a->shm->rpc_buf;
                for (usize zi = 0; zi < wlen; zi++) vp[zi] = 0;
            }
            rep.status = (i32)rc;
            if (rc != OLIVE_OK) {
                g_strcpy_lim(rep.err, rc == OLIVE_ERR_ACCESS ? "permission denied" : "write failed", sizeof(rep.err));
            }
        }
        break;

    case RPC_FS_REMOVE:
        if (!meta->needs_fs || !g_has_ramfs) break;
        {
            u32 caller = RAMFS_CALLER_APP(id);
            i64 rc = ramfs_remove_file(caller, req.arg);
            rep.status = (i32)rc;
            if (rc != OLIVE_OK) {
                g_strcpy_lim(rep.err, rc == OLIVE_ERR_ACCESS ? "permission denied" : "remove failed", sizeof(rep.err));
            }
        }
        break;

    case RPC_FS_LIST_EX:
        if (!meta->needs_fs || !g_has_ramfs) break;
        {
            u32 caller = RAMFS_CALLER_APP(id);
            static RamfsEntry s_ents[RAMFS_MAX_FILES];
            i64 cnt = ramfs_list_ex(caller, s_ents, RAMFS_MAX_FILES);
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
            u32 caller = RAMFS_CALLER_APP(id);
            i64 rc = ramfs_mkdir(caller, req.arg);
            rep.status = (i32)rc;
            if (rc != OLIVE_OK) g_strcpy_lim(rep.err, "mkdir failed", sizeof(rep.err));
        }
        break;

    case RPC_FS_CHMOD:
        if (!meta->needs_fs || !g_has_ramfs) break;
        {
            u32 caller = RAMFS_CALLER_APP(id);
            i64 rc = ramfs_chmod(caller, req.arg, (u16)(req.len & 07777U));
            rep.status = (i32)rc;
            if (rc != OLIVE_OK) {
                g_strcpy_lim(rep.err, rc == OLIVE_ERR_ACCESS ? "permission denied" : "chmod failed", sizeof(rep.err));
            }
        }
        break;

    case RPC_NET_STATUS:
    case RPC_NET_PING:
    case RPC_NET_DNS:
    case RPC_NET_DHCP:
        if (!meta->needs_net || !g_has_netd) break;
        if (g_net_worker_ok &&
            host_enqueue_async(&g_net_req_q, g_net_notify, false,
                               id, a->gen, req.op, req.len, 0, req.arg, NULL, 0, false)) {
            return;
        }
        rep.status = OLIVE_ERR_BUSY;
        g_strcpy_lim(rep.err, "net worker busy", sizeof(rep.err));
        break;

    case RPC_NET_FETCH:
    case RPC_SSH_OPEN:
    case RPC_SSH_IO:
    case RPC_SSH_KEYGEN:
        if (!meta->needs_net || !g_has_netd || msg->cap_count < 1 || msg->caps[0] == 0) {
            if (msg->cap_count >= 1 && msg->caps[0]) sys_cap_close(msg->caps[0]);
            rep.status = OLIVE_ERR_INVAL;
            break;
        }
        if (g_net_worker_ok &&
            host_enqueue_async(&g_net_req_q, g_net_notify, false,
                               id, a->gen, req.op, req.len, msg->caps[0],
                               NULL, NULL, 0, false)) {
            return;
        }
        sys_cap_close(msg->caps[0]);
        rep.status = OLIVE_ERR_BUSY;
        g_strcpy_lim(rep.err, "net worker busy", sizeof(rep.err));
        break;

    case RPC_SSH_CLOSE:
        if (!meta->needs_net || !g_has_netd) break;
        if (g_net_worker_ok &&
            host_enqueue_async(&g_net_req_q, g_net_notify, false,
                               id, a->gen, RPC_SSH_CLOSE, req.len, 0,
                               NULL, NULL, 0, false)) {
            return;
        }
        rep.status = OLIVE_ERR_BUSY;
        g_strcpy_lim(rep.err, "net worker busy", sizeof(rep.err));
        break;

    case RPC_WIFI_CTL:
        if (!meta->needs_sysinfo && !meta->needs_net) break;
        if (g_net_worker_ok &&
            host_enqueue_async(&g_net_req_q, g_net_notify, false,
                               id, a->gen, RPC_WIFI_CTL, sizeof(OliveWifiCtl), 0,
                               NULL, a->shm->rpc_buf, sizeof(OliveWifiCtl), true)) {
            return;
        }
        u_scrub(a->shm->rpc_buf, sizeof(OliveWifiCtl));
        rep.status = OLIVE_ERR_BUSY;
        g_strcpy_lim(rep.err, "net worker busy", sizeof(rep.err));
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

    case RPC_STOR_WRITE:
        if (!meta->needs_fs) break;
        {
            AppStorWriteHdr wh;
            g_memcpy(&wh, a->shm->rpc_buf, sizeof(wh));
            if (wh.len > OLIVE_RPC_BUF_SZ - sizeof(wh)) {
                rep.status = OLIVE_ERR_INVAL;
                break;
            }
            usize total_sz = sizeof(wh) + (usize)wh.len;
            if (g_stor_worker_ok &&
                host_enqueue_async(&g_stor_req_q, g_stor_notify, true,
                                   id, a->gen, RPC_STOR_WRITE, (u32)total_sz, 0,
                                   NULL, a->shm->rpc_buf, total_sz, false)) {
                return;
            }
            rep.status = OLIVE_ERR_BUSY;
            g_strcpy_lim(rep.err, "storage worker busy", sizeof(rep.err));
        }
        break;

    case RPC_STOR_MKDIR:
    case RPC_STOR_UNLINK:
        if (!meta->needs_fs) break;
        if (g_stor_worker_ok &&
            host_enqueue_async(&g_stor_req_q, g_stor_notify, true,
                               id, a->gen, req.op, sizeof(OliveStorPathReq), 0,
                               NULL, a->shm->rpc_buf, sizeof(OliveStorPathReq), false)) {
            return;
        }
        rep.status = OLIVE_ERR_BUSY;
        g_strcpy_lim(rep.err, "storage worker busy", sizeof(rep.err));
        break;

    case RPC_STOR_RENAME:
        if (!meta->needs_fs) break;
        if (g_stor_worker_ok &&
            host_enqueue_async(&g_stor_req_q, g_stor_notify, true,
                               id, a->gen, RPC_STOR_RENAME, sizeof(OliveStorRenameReq), 0,
                               NULL, a->shm->rpc_buf, sizeof(OliveStorRenameReq), false)) {
            return;
        }
        rep.status = OLIVE_ERR_BUSY;
        g_strcpy_lim(rep.err, "storage worker busy", sizeof(rep.err));
        break;

    case RPC_STOR_SYNC:
        if (!meta->needs_fs) break;
        if (g_stor_worker_ok &&
            host_enqueue_async(&g_stor_req_q, g_stor_notify, true,
                               id, a->gen, RPC_STOR_SYNC, sizeof(OliveStorSyncReq), 0,
                               NULL, a->shm->rpc_buf, sizeof(OliveStorSyncReq), false)) {
            return;
        }
        rep.status = OLIVE_ERR_BUSY;
        g_strcpy_lim(rep.err, "storage worker busy", sizeof(rep.err));
        break;

    case RPC_STOR_PART_CREATE:
        if (id != APP_INSTALLER) { rep.status = OLIVE_ERR_ACCESS; break; }
        if (g_stor_worker_ok &&
            host_enqueue_async(&g_stor_req_q, g_stor_notify, true,
                               id, a->gen, RPC_STOR_PART_CREATE, sizeof(OlivePartCreateReq), 0,
                               NULL, a->shm->rpc_buf, sizeof(OlivePartCreateReq), false)) {
            return;
        }
        rep.status = OLIVE_ERR_BUSY;
        g_strcpy_lim(rep.err, "storage worker busy", sizeof(rep.err));
        break;

    case RPC_STOR_PART_DELETE:
        if (id != APP_INSTALLER) { rep.status = OLIVE_ERR_ACCESS; break; }
        if (g_stor_worker_ok &&
            host_enqueue_async(&g_stor_req_q, g_stor_notify, true,
                               id, a->gen, RPC_STOR_PART_DELETE, sizeof(OlivePartTargetReq), 0,
                               NULL, a->shm->rpc_buf, sizeof(OlivePartTargetReq), false)) {
            return;
        }
        rep.status = OLIVE_ERR_BUSY;
        g_strcpy_lim(rep.err, "storage worker busy", sizeof(rep.err));
        break;

    case RPC_STOR_PART_FORMAT:
        if (id != APP_INSTALLER) { rep.status = OLIVE_ERR_ACCESS; break; }
        if (g_stor_worker_ok &&
            host_enqueue_async(&g_stor_req_q, g_stor_notify, true,
                               id, a->gen, RPC_STOR_PART_FORMAT, sizeof(OlivePartFormatReq), 0,
                               NULL, a->shm->rpc_buf, sizeof(OlivePartFormatReq), false)) {
            return;
        }
        rep.status = OLIVE_ERR_BUSY;
        g_strcpy_lim(rep.err, "storage worker busy", sizeof(rep.err));
        break;

    case RPC_STOR_INIT_GPT:
        if (id != APP_INSTALLER) { rep.status = OLIVE_ERR_ACCESS; break; }
        if (g_stor_worker_ok &&
            host_enqueue_async(&g_stor_req_q, g_stor_notify, true,
                               id, a->gen, RPC_STOR_INIT_GPT, sizeof(OliveInitGptReq), 0,
                               NULL, a->shm->rpc_buf, sizeof(OliveInitGptReq), false)) {
            return;
        }
        rep.status = OLIVE_ERR_BUSY;
        g_strcpy_lim(rep.err, "storage worker busy", sizeof(rep.err));
        break;

    case RPC_STOR_RESCAN:
        if (id != APP_INSTALLER) { rep.status = OLIVE_ERR_ACCESS; break; }
        if (g_stor_worker_ok &&
            host_enqueue_async(&g_stor_req_q, g_stor_notify, true,
                               id, a->gen, RPC_STOR_RESCAN, sizeof(OlivePartTargetReq), 0,
                               NULL, a->shm->rpc_buf, sizeof(OlivePartTargetReq), false)) {
            return;
        }
        rep.status = OLIVE_ERR_BUSY;
        g_strcpy_lim(rep.err, "storage worker busy", sizeof(rep.err));
        break;

    case RPC_STOR_INSTALL_MOD:
        if (id != APP_INSTALLER) { rep.status = OLIVE_ERR_ACCESS; break; }
        if (g_stor_worker_ok &&
            host_enqueue_async(&g_stor_req_q, g_stor_notify, true,
                               id, a->gen, RPC_STOR_INSTALL_MOD, sizeof(AppStorInstallModReq), 0,
                               NULL, a->shm->rpc_buf, sizeof(AppStorInstallModReq), false)) {
            return;
        }
        rep.status = OLIVE_ERR_BUSY;
        g_strcpy_lim(rep.err, "storage worker busy", sizeof(rep.err));
        break;

    case RPC_TIME_SET_TZ:
        if (id != APP_CLOCK && id != APP_TERMINAL && !wm_app_meta(id)->needs_sysinfo) {
            rep.status = OLIVE_ERR_ACCESS;
            break;
        }
        req.arg[sizeof(req.arg) - 1] = 0;
        rep.status = wm_set_timezone(req.arg);
        if (rep.status != OLIVE_OK) {
            g_strcpy_lim(rep.err, "invalid timezone", sizeof(rep.err));
        }
        break;

    case RPC_TIME_SET_WALL: {
        if (id != APP_CLOCK && id != APP_TERMINAL && !wm_app_meta(id)->needs_sysinfo) {
            rep.status = OLIVE_ERR_ACCESS;
            break;
        }
        req.arg[sizeof(req.arg) - 1] = 0;
        u64 ep = 0;
        bool ok = true;
        if (!req.arg[0]) ok = false;
        for (usize k = 0; req.arg[k]; k++) {
            if (req.arg[k] < '0' || req.arg[k] > '9') { ok = false; break; }
            ep = ep * 10ULL + (u64)(req.arg[k] - '0');
        }
        if (!ok) {
            rep.status = OLIVE_ERR_INVAL;
            g_strcpy_lim(rep.err, "invalid epoch", sizeof(rep.err));
        } else {
            rep.status = wm_set_wall_time(ep);
            if (rep.status != OLIVE_OK) {
                g_strcpy_lim(rep.err, "clock out of range", sizeof(rep.err));
            }
        }
        break;
    }

    case RPC_CLIP_SET: {
        if (id != wm_focused_app()) {
            rep.status = OLIVE_ERR_ACCESS;
            g_strcpy_lim(rep.err, "clipboard denied: unfocused", sizeof(rep.err));
            if (req.mode & OLIVE_CLIP_FLAG_SENSITIVE) {
                clip_scrub_mem(a->shm->rpc_buf, req.len <= OLIVE_RPC_BUF_SZ ? req.len : OLIVE_RPC_BUF_SZ);
            }
            break;
        }
        if (req.len == 0 || req.len > OLIVE_CLIP_MAX_DATA || req.len > OLIVE_RPC_BUF_SZ) {
            rep.status = OLIVE_ERR_INVAL;
            g_strcpy_lim(rep.err, "invalid clipboard size", sizeof(rep.err));
            break;
        }
        req.arg[sizeof(req.arg) - 1] = 0;
        u32 seq = 0;
        rep.status = (i32)wm_clip_set((const char *)a->shm->rpc_buf, req.len,
                                      req.arg, req.mode, (u32)id, &seq);
        if (req.mode & OLIVE_CLIP_FLAG_SENSITIVE) {
            clip_scrub_mem(a->shm->rpc_buf, req.len);
        }
        if (rep.status == OLIVE_OK) {
            rep.v0 = seq;
            rep.len = req.len;
            wm_request_redraw();
        }
        break;
    }

    case RPC_CLIP_GET: {
        if (id != wm_focused_app()) {
            rep.status = OLIVE_ERR_ACCESS;
            g_strcpy_lim(rep.err, "clipboard denied: unfocused", sizeof(rep.err));
            break;
        }
        char mime[OLIVE_CLIP_MIME_MAX];
        u32 flags = 0, seq = 0;
        i64 got = wm_clip_get(req.len, (char *)a->shm->rpc_buf, OLIVE_RPC_BUF_SZ,
                              mime, sizeof(mime), &flags, &seq);
        if (got < 0) {
            rep.status = (i32)got;
            g_strcpy_lim(rep.err, "clipboard empty", sizeof(rep.err));
        } else {
            rep.status = OLIVE_OK;
            rep.len = (u32)got;
            rep.v0 = seq;
            rep.v1 = flags;
            g_strcpy_lim(rep.err, mime, sizeof(rep.err));
        }
        break;
    }

    case RPC_CLIP_CLEAR:
        if (id != wm_focused_app()) {
            rep.status = OLIVE_ERR_ACCESS;
            g_strcpy_lim(rep.err, "clipboard denied: unfocused", sizeof(rep.err));
            break;
        }
        wm_clip_clear(req.mode != 0U);
        rep.status = OLIVE_OK;
        wm_request_redraw();
        break;

    case RPC_CLIP_LIST: {
        if (id != wm_focused_app()) {
            rep.status = OLIVE_ERR_ACCESS;
            g_strcpy_lim(rep.err, "clipboard denied: unfocused", sizeof(rep.err));
            break;
        }
        u32 max_fit = (u32)(OLIVE_RPC_BUF_SZ / sizeof(OliveClipMeta));
        if (max_fit > OLIVE_CLIP_HIST_MAX) max_fit = OLIVE_CLIP_HIST_MAX;
        u32 cnt = wm_clip_list((OliveClipMeta *)a->shm->rpc_buf, max_fit);
        rep.status = OLIVE_OK;
        rep.v0 = cnt;
        rep.len = cnt * (u32)sizeof(OliveClipMeta);
        break;
    }

    case RPC_CLIP_SELECT:
        if (id != wm_focused_app()) {
            rep.status = OLIVE_ERR_ACCESS;
            g_strcpy_lim(rep.err, "clipboard denied: unfocused", sizeof(rep.err));
            break;
        }
        rep.status = (i32)wm_clip_select(req.len, req.mode);
        wm_request_redraw();
        break;

    case RPC_CLIP_INFO: {
        u32 seq = 0, cnt = 0, alen = 0;
        wm_clip_info(&seq, &cnt, &alen);
        rep.status = OLIVE_OK;
        rep.v0 = seq;
        rep.v1 = cnt;
        rep.len = alen;
        break;
    }

    case RPC_PM_CTL: {
        if (!meta->needs_sysinfo) {
            rep.status = OLIVE_ERR_ACCESS;
            break;
        }
        u32 arg1 = (u32)(u8)req.arg[0] |
                   ((u32)(u8)req.arg[1] << 8) |
                   ((u32)(u8)req.arg[2] << 16) |
                   ((u32)(u8)req.arg[3] << 24);
        if (req.mode == 0U) { /* suspend */
            OlivePmResult res;
            g_memset(&res, 0, sizeof(res));
            rep.status = (i32)wm_suspend(req.len, arg1, &res);
            if (rep.status == OLIVE_OK) {
                g_memcpy(a->shm->rpc_buf, &res, sizeof(res));
                rep.len = (u32)sizeof(res);
                rep.v0 = res.wake_reason;
            }
        } else if (req.mode == 1U) { /* set lid cfg */
            rep.status = (i32)wm_set_lid_cfg(req.len, arg1);
        } else if (req.mode == 2U) { /* display blank */
            wm_set_display_blank(req.len != 0U);
            rep.status = OLIVE_OK;
        } else {
            rep.status = OLIVE_ERR_INVAL;
        }
        break;
    }

    default:
        rep.status = OLIVE_ERR_INVAL;
        break;
    }

    host_send_msg_reliable(id, WM_EV_RPC_REP, &rep, sizeof(rep));
}

/* ---- Disposable-Image Storage Self-Tests (QEMU only, never real hardware) ---- */

static bool stor_has_qemu_str(const char *s) {
    if (!s) return false;
    for (usize i = 0; s[i]; i++) {
        if (s[i] == 'Q' && s[i + 1] == 'E' && s[i + 2] == 'M' && s[i + 3] == 'U') return true;
    }
    return false;
}

static bool is_disposable_qemu_disk(u32 dev_id, const char *sentinel_path,
                                    const char *sentinel_body, u32 *out_esp_vol,
                                    const char *prefix) {
    static OliveSysInfo s_sys;
    static OliveStorageInfo s_si;
    g_memset(&s_sys, 0, sizeof(s_sys));
    if (sys_sysinfo(INIT_CAP_SYSINFO, &s_sys) != OLIVE_OK) {
        u_print(prefix); u_print(" REFUSED: sysinfo unavailable\n");
        return false;
    }
    bool is_qemu_cpu = ((s_sys.features & OLIVE_FEAT_HYPERVISOR) != 0) ||
                       stor_has_qemu_str(s_sys.cpu_brand);
    if (!is_qemu_cpu) {
        u_print(prefix); u_print(" REFUSED: real hardware detected (QEMU disposable test only)\n");
        return false;
    }
    g_memset(&s_si, 0, sizeof(s_si));
    if (sys_storage_info(INIT_CAP_SYSINFO, &s_si) != OLIVE_OK || dev_id >= s_si.disk_count) {
        u_print(prefix); u_print(" REFUSED: target disk not found\n");
        return false;
    }
    const OliveDiskInfo *di = &s_si.disks[dev_id];
    if (di->read_only || di->size_mb > 512U || !stor_has_qemu_str(di->model)) {
        u_print(prefix); u_print(" REFUSED: target is not a writable <=512 MiB QEMU disk\n");
        return false;
    }
    if (!sentinel_path || !sentinel_body) {
        if (out_esp_vol) *out_esp_vol = 0xFFFFFFFFU;
        return true;
    }
    u32 esp_vol = 0xFFFFFFFFU;
    for (u32 v = 0; v < s_si.vol_count; v++) {
        if (s_si.vols[v].dev_id == dev_id && s_si.vols[v].is_esp) { esp_vol = v; break; }
    }
    if (esp_vol == 0xFFFFFFFFU) {
        u_print(prefix); u_print(" REFUSED: sentinel ESP volume not found\n");
        return false;
    }
    char sbuf[64];
    g_memset(sbuf, 0, sizeof(sbuf));
    OliveStorReadReq srr;
    g_memset(&srr, 0, sizeof(srr));
    srr.vol_id = esp_vol;
    srr.max_len = sizeof(sbuf) - 1;
    srr.buf_ptr = (u64)sbuf;
    g_strcpy_lim(srr.path, sentinel_path, sizeof(srr.path));
    usize want_len = u_strlen(sentinel_body);
    i64 got = sys_storage_ctl(INIT_CAP_SYSINFO, OLIVE_STOR_OP_READ, (u64)&srr);
    if (got != (i64)want_len) {
        u_print(prefix); u_print(" REFUSED: missing disposable sentinel ");
        u_print(sentinel_path); u_print("\n");
        return false;
    }
    for (usize i = 0; i < want_len; i++) {
        if (sbuf[i] != sentinel_body[i]) {
            u_print(prefix); u_print(" REFUSED: disposable sentinel content mismatch\n");
            return false;
        }
    }
    if (out_esp_vol) *out_esp_vol = esp_vol;
    return true;
}

static u32 g_mt_vol = 0;
static u32 g_mt_dev = 0;
static u8  g_mt_stacks[4][16384] __attribute__((aligned(16)));

static void mt_fmt_path(char *out, usize cap, const char *p0, u32 a, const char *p1, u32 b, const char *p2) {
    usize p = 0; out[0] = 0;
    g_append(out, &p, cap, p0);
    p += g_fmt_u64(out + p, cap - p, a);
    if (p1) g_append(out, &p, cap, p1);
    if (p1 && p2) {
        p += g_fmt_u64(out + p, cap - p, b);
        g_append(out, &p, cap, p2);
    }
}

static void mt_worker_entry(u64 w_arg) {
    u32 w = (u32)w_arg;
    u32 vol = g_mt_vol;
    u32 dev = g_mt_dev;
    i64 errs = 0;

    char dir[32];
    mt_fmt_path(dir, sizeof(dir), "/MT_W", w, NULL, 0, NULL);
    OliveStorPathReq mk; g_memset(&mk, 0, sizeof(mk)); mk.vol_id = vol;
    g_strcpy_lim(mk.path, dir, sizeof(mk.path));
    if (sys_storage_ctl(INIT_CAP_SYSINFO, OLIVE_STOR_OP_MKDIR, (u64)&mk) != OLIVE_OK) errs++;

    g_strcpy_lim(mk.path, "/MT_SHARED", sizeof(mk.path));
    if (sys_storage_ctl(INIT_CAP_SYSINFO, OLIVE_STOR_OP_MKDIR, (u64)&mk) != OLIVE_OK) errs++;

    u8 wbuf[1024];
    u8 rbuf[1024];
    for (u32 i = 0; i < 5; i++) {
        char fp[64];
        usize pp = 0; fp[0] = 0;
        g_append(fp, &pp, sizeof(fp), "/MT_W"); pp += g_fmt_u64(fp + pp, sizeof(fp) - pp, w);
        g_append(fp, &pp, sizeof(fp), "/Data_"); pp += g_fmt_u64(fp + pp, sizeof(fp) - pp, w);
        g_append(fp, &pp, sizeof(fp), "_"); pp += g_fmt_u64(fp + pp, sizeof(fp) - pp, i);
        g_append(fp, &pp, sizeof(fp), ".bin");

        u32 total = 3072U + 512U * i;
        u32 off = 0;
        while (off < total) {
            u32 chunk = total - off;
            if (chunk > sizeof(wbuf)) chunk = sizeof(wbuf);
            for (u32 k = 0; k < chunk; k++) {
                wbuf[k] = (u8)((w * 53U + i * 17U + (off + k) * 7U) & 0xFFU);
            }
            OliveStorWriteReq wr; g_memset(&wr, 0, sizeof(wr));
            wr.vol_id = vol; wr.offset = off; wr.len = chunk;
            wr.flags = (off == 0) ? (OLIVE_WRITE_CREATE | OLIVE_WRITE_TRUNC) : 0U;
            wr.buf_ptr = (u64)wbuf;
            g_strcpy_lim(wr.path, fp, sizeof(wr.path));
            if (sys_storage_ctl(INIT_CAP_SYSINFO, OLIVE_STOR_OP_WRITE, (u64)&wr) != (i64)chunk) {
                errs++;
                break;
            }
            off += chunk;
        }
        /* Immediate readback check while sibling threads write concurrently */
        OliveStorReadReq rr; g_memset(&rr, 0, sizeof(rr));
        rr.vol_id = vol; rr.offset = 0; rr.max_len = sizeof(rbuf); rr.buf_ptr = (u64)rbuf;
        g_strcpy_lim(rr.path, fp, sizeof(rr.path));
        if (sys_storage_ctl(INIT_CAP_SYSINFO, OLIVE_STOR_OP_READ, (u64)&rr) != (i64)sizeof(rbuf)) {
            errs++;
        } else {
            for (u32 k = 0; k < sizeof(rbuf); k++) {
                if (rbuf[k] != (u8)((w * 53U + i * 17U + k * 7U) & 0xFFU)) { errs++; break; }
            }
        }
        /* Create -> rename -> unlink churn in worker dir */
        char tp[64], mp[64];
        usize tpp = 0, mpp = 0;
        g_append(tp, &tpp, sizeof(tp), dir); g_append(tp, &tpp, sizeof(tp), "/Tmp_");
        tpp += g_fmt_u64(tp + tpp, sizeof(tp) - tpp, i); g_append(tp, &tpp, sizeof(tp), ".txt");
        g_append(mp, &mpp, sizeof(mp), dir); g_append(mp, &mpp, sizeof(mp), "/Mov_");
        mpp += g_fmt_u64(mp + mpp, sizeof(mp) - mpp, i); g_append(mp, &mpp, sizeof(mp), ".txt");
        const char *tv = "churn";
        OliveStorWriteReq tw; g_memset(&tw, 0, sizeof(tw));
        tw.vol_id = vol; tw.len = 5; tw.flags = OLIVE_WRITE_CREATE | OLIVE_WRITE_TRUNC; tw.buf_ptr = (u64)tv;
        g_strcpy_lim(tw.path, tp, sizeof(tw.path));
        if (sys_storage_ctl(INIT_CAP_SYSINFO, OLIVE_STOR_OP_WRITE, (u64)&tw) != 5) errs++;
        OliveStorRenameReq rn; g_memset(&rn, 0, sizeof(rn)); rn.vol_id = vol;
        g_strcpy_lim(rn.old_path, tp, sizeof(rn.old_path));
        g_strcpy_lim(rn.new_path, mp, sizeof(rn.new_path));
        if (sys_storage_ctl(INIT_CAP_SYSINFO, OLIVE_STOR_OP_RENAME, (u64)&rn) != OLIVE_OK) errs++;
        OliveStorPathReq ul; g_memset(&ul, 0, sizeof(ul)); ul.vol_id = vol;
        g_strcpy_lim(ul.path, mp, sizeof(ul.path));
        if (sys_storage_ctl(INIT_CAP_SYSINFO, OLIVE_STOR_OP_UNLINK, (u64)&ul) != OLIVE_OK) errs++;

        /* Concurrent metadata reads */
        OliveDirEntry st_e;
        OliveStorStatReq sr; g_memset(&sr, 0, sizeof(sr));
        sr.vol_id = vol; sr.entry_ptr = (u64)&st_e;
        g_strcpy_lim(sr.path, fp, sizeof(sr.path));
        if (sys_storage_ctl(INIT_CAP_SYSINFO, OLIVE_STOR_OP_STAT, (u64)&sr) != OLIVE_OK || st_e.size != total) errs++;

        OliveDirEntry dents[12];
        OliveStorListReq lr; g_memset(&lr, 0, sizeof(lr));
        lr.vol_id = vol; lr.max_entries = 12; lr.entries_ptr = (u64)dents;
        g_strcpy_lim(lr.path, dir, sizeof(lr.path));
        if (sys_storage_ctl(INIT_CAP_SYSINFO, OLIVE_STOR_OP_LIST, (u64)&lr) < 1) errs++;

        OliveDiskLayout lay;
        OliveStorLayoutReq dr = { .dev_id = dev, .pad = 0, .layout_ptr = (u64)&lay };
        if (sys_storage_ctl(INIT_CAP_SYSINFO, OLIVE_STOR_OP_DISK_LAYOUT, (u64)&dr) != OLIVE_OK) errs++;
        OliveStorageInfo si;
        if (sys_storage_info(INIT_CAP_SYSINFO, &si) != OLIVE_OK) errs++;
    }

    for (u32 i = 0; i < 2; i++) {
        char sp[64], body[32];
        usize spp = 0, bp = 0;
        g_append(sp, &spp, sizeof(sp), "/MT_SHARED/W"); spp += g_fmt_u64(sp + spp, sizeof(sp) - spp, w);
        g_append(sp, &spp, sizeof(sp), "_"); spp += g_fmt_u64(sp + spp, sizeof(sp) - spp, i);
        g_append(sp, &spp, sizeof(sp), ".txt");
        g_append(body, &bp, sizeof(body), "MT_OK_"); bp += g_fmt_u64(body + bp, sizeof(body) - bp, w);
        g_append(body, &bp, sizeof(body), "_"); bp += g_fmt_u64(body + bp, sizeof(body) - bp, i);
        g_append(body, &bp, sizeof(body), "\n");
        OliveStorWriteReq sw; g_memset(&sw, 0, sizeof(sw));
        sw.vol_id = vol; sw.len = (u32)bp; sw.flags = OLIVE_WRITE_CREATE | OLIVE_WRITE_TRUNC; sw.buf_ptr = (u64)body;
        g_strcpy_lim(sw.path, sp, sizeof(sw.path));
        if (sys_storage_ctl(INIT_CAP_SYSINFO, OLIVE_STOR_OP_WRITE, (u64)&sw) != (i64)bp) errs++;
    }

    sys_exit(errs);
}

static void run_stortest_disposable(u32 dev_id) {
    u32 esp_vol = 0xFFFFFFFFU;
    if (!is_disposable_qemu_disk(dev_id, "/OLIVE_DISPOSABLE_TEST_DISK.TAG",
                                 "OLIVE_QEMU_DISPOSABLE_TEST_IMAGE\n", &esp_vol, "[STORTEST]")) {
        return;
    }

    static OliveDiskLayout s_lay;
    static OliveStorageInfo s_si;
    OliveStorLayoutReq lr = { .dev_id = dev_id, .pad = 0, .layout_ptr = (u64)&s_lay };
    if (sys_storage_ctl(INIT_CAP_SYSINFO, OLIVE_STOR_OP_DISK_LAYOUT, (u64)&lr) != OLIVE_OK ||
        !s_lay.gpt_valid || !s_lay.has_linux || !s_lay.has_esp || s_lay.read_only) {
        u_print("[STORTEST] FAIL: invalid target disk layout\n");
        return;
    }

    i64 new_p = 0;
    if (s_lay.gap_count > 0) {
        OlivePartCreateReq pc; g_memset(&pc, 0, sizeof(pc));
        pc.dev_id = dev_id; pc.format_fat32 = 1;
        pc.start_lba = s_lay.gaps[0].first_lba; pc.size_mb = 64;
        g_strcpy_lim(pc.name, "Olive OS Data", sizeof(pc.name));
        g_strcpy_lim(pc.label, "OLIVE-DATA", sizeof(pc.label));
        sys_watchdog_pet(INIT_CAP_SYSINFO, 0);
        new_p = sys_storage_ctl(INIT_CAP_SYSINFO, OLIVE_STOR_OP_PART_CREATE, (u64)&pc);
    }
    (void)sys_storage_info(INIT_CAP_SYSINFO, &s_si);
    u32 data_vol = 0xFFFFFFFFU;
    for (u32 v = 0; v < s_si.vol_count; v++) {
        if (s_si.vols[v].dev_id == dev_id && s_si.vols[v].is_olive_data) data_vol = v;
    }
    if (new_p <= 0 || data_vol == 0xFFFFFFFFU) {
        u_print("[STORTEST] FAIL: could not create OLIVE-DATA partition in free gap\n");
        return;
    }

    /* 4-core concurrent-write FAT32 stress test */
    g_mt_vol = data_vol;
    g_mt_dev = dev_id;
    u32 tcaps[4] = { 0, 0, 0, 0 };
    bool spawned = true;
    for (u32 w = 0; w < 4; w++) {
        if (sys_thread_create(mt_worker_entry,
                              (u64)(uintptr_t)(g_mt_stacks[w] + sizeof(g_mt_stacks[w])),
                              w, &tcaps[w]) != OLIVE_OK) {
            spawned = false;
        }
    }
    bool mt_ok = spawned;
    for (u32 w = 0; w < 4; w++) {
        if (tcaps[w]) {
            sys_watchdog_pet(INIT_CAP_SYSINFO, 0);
            i64 rc = sys_thread_join(tcaps[w]);
            sys_cap_close(tcaps[w]);
            if (rc != 0) mt_ok = false;
        }
    }
    if (!mt_ok) {
        u_print("[STORTEST] FAIL: 4-core concurrent FAT32 write errors\n");
        return;
    }

    OliveStorPathReq mk = { .vol_id = data_vol, .pad = 0 };
    g_strcpy_lim(mk.path, "/OliveNotes", sizeof(mk.path));
    (void)sys_storage_ctl(INIT_CAP_SYSINFO, OLIVE_STOR_OP_MKDIR, (u64)&mk);
    const char *pmsg = "PERSISTENT_OLIVE_DATA_OK\n";
    OliveStorWriteReq wr; g_memset(&wr, 0, sizeof(wr));
    wr.vol_id = data_vol; wr.len = (u32)u_strlen(pmsg);
    wr.flags = OLIVE_WRITE_CREATE | OLIVE_WRITE_TRUNC; wr.buf_ptr = (u64)pmsg;
    g_strcpy_lim(wr.path, "/OliveNotes/PersistCheck.txt", sizeof(wr.path));
    bool wok = (sys_storage_ctl(INIT_CAP_SYSINFO, OLIVE_STOR_OP_WRITE, (u64)&wr) == (i64)u_strlen(pmsg));
    OliveStorSyncReq sy0 = { .vol_id = data_vol, .dev_id = dev_id };
    if (sys_storage_ctl(INIT_CAP_SYSINFO, OLIVE_STOR_OP_SYNC, (u64)&sy0) != OLIVE_OK) wok = false;

    /* Install /EFI/OLIVE/ boot modules & systemd-boot entry on disposable ESP */
    bool iok = false;
    if (wok) {
        OliveStorPathReq emk; g_memset(&emk, 0, sizeof(emk)); emk.vol_id = esp_vol;
        g_strcpy_lim(emk.path, "/EFI/OLIVE", sizeof(emk.path));
        (void)sys_storage_ctl(INIT_CAP_SYSINFO, OLIVE_STOR_OP_MKDIR, (u64)&emk);
        static const struct { u32 idx; const char *path; } k_mods[] = {
            { OLIVE_MOD_BOOTX64,    "/EFI/OLIVE/BOOTX64.EFI" },
            { OLIVE_MOD_KERNEL,     "/EFI/OLIVE/KERNEL.ELF" },
            { OLIVE_MOD_INIT,       "/EFI/OLIVE/INIT.ELF" },
            { OLIVE_MOD_SHELL,      "/EFI/OLIVE/SHELL.ELF" },
            { OLIVE_MOD_RAMFS,      "/EFI/OLIVE/RAMFS.ELF" },
            { OLIVE_MOD_DESKTOP,    "/EFI/OLIVE/DESKTOP.ELF" },
            { OLIVE_MOD_APPS,       "/EFI/OLIVE/APPS.ELF" },
            { OLIVE_MOD_NETD,       "/EFI/OLIVE/NETD.ELF" },
            { OLIVE_MOD_RTW_FW,     "/EFI/OLIVE/RTW8851B.BIN" },
            { OLIVE_MOD_WALLPAPERS, "/EFI/OLIVE/WALLPAPR.PAK" },
            { OLIVE_MOD_BUILDID,    "/EFI/OLIVE/BUILDID.TXT" },
        };
        iok = true;
        u32 written_mods = 0;
        for (usize mi = 0; mi < sizeof(k_mods) / sizeof(k_mods[0]); mi++) {
            u64 msz = 0;
            if (sys_boot_mod_info(INIT_CAP_SYSINFO, k_mods[mi].idx, &msz) != OLIVE_OK || msz == 0) continue;
            usize vsz = ((usize)msz + 4095U) & ~(usize)4095U;
            i64 vc = sys_vmo_create(vsz);
            u64 va = 0;
            if (vc <= 0 || sys_vmo_map((u32)vc, 0, VMO_PROT_READ | VMO_PROT_WRITE, &va) != OLIVE_OK) {
                if (vc > 0) sys_cap_close((u32)vc);
                iok = false; break;
            }
            if (sys_boot_mod_read(INIT_CAP_SYSINFO, k_mods[mi].idx, (void *)(usize)va, (usize)msz) != (i64)msz) {
                iok = false;
            } else {
                u32 off = 0;
                while (off < (u32)msz) {
                    u32 chunk = (u32)msz - off;
                    if (chunk > 32768U) chunk = 32768U;
                    OliveStorWriteReq mwr; g_memset(&mwr, 0, sizeof(mwr));
                    mwr.vol_id = esp_vol; mwr.offset = off; mwr.len = chunk;
                    mwr.flags = (off == 0) ? (OLIVE_WRITE_CREATE | OLIVE_WRITE_TRUNC) : 0U;
                    mwr.buf_ptr = va + off;
                    g_strcpy_lim(mwr.path, k_mods[mi].path, sizeof(mwr.path));
                    sys_watchdog_pet(INIT_CAP_SYSINFO, 0);
                    if (sys_storage_ctl(INIT_CAP_SYSINFO, OLIVE_STOR_OP_WRITE, (u64)&mwr) != (i64)chunk) {
                        iok = false; break;
                    }
                    off += chunk;
                }
                if (iok) written_mods++;
            }
            sys_vmo_unmap(va, vsz);
            sys_cap_close((u32)vc);
            if (!iok) break;
        }
        if (iok && written_mods < 8U) iok = false;
        if (iok) {
            u8 eh[64]; g_memset(eh, 0, sizeof(eh));
            OliveStorReadReq rr; g_memset(&rr, 0, sizeof(rr));
            rr.vol_id = esp_vol; rr.max_len = 64; rr.buf_ptr = (u64)eh;
            g_strcpy_lim(rr.path, "/EFI/OLIVE/KERNEL.ELF", sizeof(rr.path));
            if (sys_storage_ctl(INIT_CAP_SYSINFO, OLIVE_STOR_OP_READ, (u64)&rr) != 64 ||
                eh[0] != 0x7F || eh[1] != 'E' || eh[2] != 'L' || eh[3] != 'F') {
                iok = false;
            }
        }
        g_strcpy_lim(emk.path, "/loader", sizeof(emk.path));
        (void)sys_storage_ctl(INIT_CAP_SYSINFO, OLIVE_STOR_OP_MKDIR, (u64)&emk);
        g_strcpy_lim(emk.path, "/loader/entries", sizeof(emk.path));
        (void)sys_storage_ctl(INIT_CAP_SYSINFO, OLIVE_STOR_OP_MKDIR, (u64)&emk);
        const char *conf = "title Olive OS\nefi /EFI/OLIVE/BOOTX64.EFI\n";
        OliveStorWriteReq cw; g_memset(&cw, 0, sizeof(cw));
        cw.vol_id = esp_vol; cw.len = (u32)u_strlen(conf);
        cw.flags = OLIVE_WRITE_CREATE | OLIVE_WRITE_TRUNC; cw.buf_ptr = (u64)conf;
        g_strcpy_lim(cw.path, "/loader/entries/olive-os.conf", sizeof(cw.path));
        if (iok && sys_storage_ctl(INIT_CAP_SYSINFO, OLIVE_STOR_OP_WRITE, (u64)&cw) < 0) iok = false;
        OliveStorSyncReq sy = { .vol_id = 0xFFFFFFFFU, .dev_id = dev_id };
        (void)sys_storage_ctl(INIT_CAP_SYSINFO, OLIVE_STOR_OP_SYNC, (u64)&sy);
    }
    if (wok && iok) {
        u_print("[STORTEST] PASS: disposable QEMU disk, 4-core concurrent FAT32 RW, and dual-boot ESP install ok\n");
    } else {
        u_print("[STORTEST] FAIL: storage/install verification failed\n");
    }
}

static void run_stortest_flush_poweroff_disposable(u32 dev_id) {
    u32 esp_vol = 0xFFFFFFFFU;
    if (!is_disposable_qemu_disk(dev_id, "/OLIVE_DISPOSABLE_TEST_DISK.TAG",
                                 "OLIVE_QEMU_DISPOSABLE_TEST_IMAGE\n", &esp_vol, "[STORTEST-FLUSH]")) {
        return;
    }

    static OliveStorageInfo s_si;
    g_memset(&s_si, 0, sizeof(s_si));
    if (sys_storage_info(INIT_CAP_SYSINFO, &s_si) != OLIVE_OK) {
        u_print("[STORTEST-FLUSH] FAIL: storage info failed\n");
        return;
    }
    u32 data_vol = 0xFFFFFFFFU;
    for (u32 v = 0; v < s_si.vol_count; v++) {
        if (s_si.vols[v].dev_id == dev_id && !s_si.vols[v].read_only && s_si.vols[v].is_olive_data) {
            data_vol = v;
            break;
        }
    }
    if (data_vol == 0xFFFFFFFFU) {
        u_print("[STORTEST-FLUSH] FAIL: no writable OLIVE-DATA volume found\n");
        return;
    }

    OliveStorPathReq mk;
    g_memset(&mk, 0, sizeof(mk));
    mk.vol_id = data_vol;
    g_strcpy_lim(mk.path, "/FlushTest", sizeof(mk.path));
    if (sys_storage_ctl(INIT_CAP_SYSINFO, OLIVE_STOR_OP_MKDIR, (u64)&mk) != OLIVE_OK) {
        u_print("[STORTEST-FLUSH] FAIL: mkdir /FlushTest failed\n");
        return;
    }

    /* Write 20 KiB multi-cluster file + marker WITHOUT calling OLIVE_STOR_OP_SYNC */
    static u8 s_buf[20480];
    for (u32 i = 0; i < (u32)sizeof(s_buf); i++) {
        s_buf[i] = (u8)((i * 37U + 11U) & 0xFFU);
    }
    OliveStorWriteReq wr;
    g_memset(&wr, 0, sizeof(wr));
    wr.vol_id = data_vol;
    wr.offset = 0;
    wr.len = (u32)sizeof(s_buf);
    wr.flags = OLIVE_WRITE_CREATE | OLIVE_WRITE_TRUNC;
    wr.buf_ptr = (u64)s_buf;
    g_strcpy_lim(wr.path, "/FlushTest/ImmediatePoweroff.bin", sizeof(wr.path));
    if (sys_storage_ctl(INIT_CAP_SYSINFO, OLIVE_STOR_OP_WRITE, (u64)&wr) != (i64)sizeof(s_buf)) {
        u_print("[STORTEST-FLUSH] FAIL: write ImmediatePoweroff.bin failed\n");
        return;
    }

    static const char k_marker[] = "POWEROFF_FLUSH_PERSIST_OK\n";
    g_memset(&wr, 0, sizeof(wr));
    wr.vol_id = data_vol;
    wr.offset = 0;
    wr.len = (u32)(sizeof(k_marker) - 1U);
    wr.flags = OLIVE_WRITE_CREATE | OLIVE_WRITE_TRUNC;
    wr.buf_ptr = (u64)k_marker;
    g_strcpy_lim(wr.path, "/FlushTest/Marker.txt", sizeof(wr.path));
    if (sys_storage_ctl(INIT_CAP_SYSINFO, OLIVE_STOR_OP_WRITE, (u64)&wr) != (i64)(sizeof(k_marker) - 1U)) {
        u_print("[STORTEST-FLUSH] FAIL: write Marker.txt failed\n");
        return;
    }

    u_print("[STORTEST-FLUSH] WROTE_UNSYNCED_POWEROFF_NOW\n");
    sys_poweroff(INIT_CAP_SYSINFO);
}

static u8 g_rescan_stack[16384] __attribute__((aligned(16)));
static volatile u32 g_rescan_dev = 0;

static void killio_rescan_thread_entry(u64 arg) {
    (void)arg;
    OlivePartTargetReq rq = { .dev_id = g_rescan_dev, .part_idx = 0 };
    i64 rc = sys_storage_ctl(INIT_CAP_SYSINFO, OLIVE_STOR_OP_RESCAN, (u64)(uintptr_t)&rq);
    sys_exit(rc);
}

static u32 find_olive_data_vol(u32 dev_id) {
    OliveStorageInfo si;
    g_memset(&si, 0, sizeof(si));
    if (sys_storage_info(INIT_CAP_SYSINFO, &si) != OLIVE_OK) return 0xFFFFFFFFU;
    for (u32 v = 0; v < si.vol_count; v++) {
        if (si.vols[v].dev_id == dev_id && si.vols[v].is_olive_data && !si.vols[v].read_only) {
            return v;
        }
    }
    return 0xFFFFFFFFU;
}

static void run_stortest_killio_disposable(u32 dev_id) {
    u32 esp_vol = 0xFFFFFFFFU;
    if (!is_disposable_qemu_disk(dev_id, "/OLIVE_DISPOSABLE_TEST_DISK.TAG",
                                 "OLIVE_QEMU_DISPOSABLE_TEST_IMAGE\n", &esp_vol, "[STORTEST-KILLIO]")) {
        return;
    }

    u32 data_vol = find_olive_data_vol(dev_id);
    if (data_vol == 0xFFFFFFFFU) {
        u_print("[STORTEST-KILLIO] FAIL: no writable OLIVE-DATA volume found\n");
        return;
    }

    u64 apps_sz = 0;
    if (sys_boot_mod_info(INIT_CAP_SYSINFO, OLIVE_MOD_APPS, &apps_sz) != OLIVE_OK || apps_sz == 0) {
        u_print("[STORTEST-KILLIO] FAIL: missing OLIVE_MOD_APPS\n");
        return;
    }
    usize apps_vsz = ((usize)apps_sz + 4095U) & ~(usize)4095U;
    i64 apps_vmo = sys_vmo_create(apps_vsz);
    u64 apps_va = 0;
    if (apps_vmo <= 0 || sys_vmo_map((u32)apps_vmo, 0, VMO_PROT_READ | VMO_PROT_WRITE, &apps_va) != OLIVE_OK) {
        if (apps_vmo > 0) sys_cap_close((u32)apps_vmo);
        u_print("[STORTEST-KILLIO] FAIL: failed to allocate apps VMO\n");
        return;
    }
    if (sys_boot_mod_read(INIT_CAP_SYSINFO, OLIVE_MOD_APPS, (void *)(uintptr_t)apps_va, (usize)apps_sz) != (i64)apps_sz) {
        sys_vmo_unmap(apps_va, apps_vsz);
        sys_cap_close((u32)apps_vmo);
        u_print("[STORTEST-KILLIO] FAIL: failed to read apps ELF\n");
        return;
    }

    OliveStorPathReq mk;
    g_memset(&mk, 0, sizeof(mk));
    mk.vol_id = data_vol;
    g_strcpy_lim(mk.path, "/KillIo", sizeof(mk.path));
    (void)sys_storage_ctl(INIT_CAP_SYSINFO, OLIVE_STOR_OP_MKDIR, (u64)(uintptr_t)&mk);

    u32 total_killed = 0;
    u64 total_ops = 0;
    bool ok = true;

    for (u32 r = 0; r < 4 && ok; r++) {
        u32 p_caps[4] = { 0, 0, 0, 0 };
        u32 t_caps[4] = { 0, 0, 0, 0 };
        u32 s_vmos[4] = { 0, 0, 0, 0 };
        u64 s_vas[4]  = { 0, 0, 0, 0 };
        OliveIoKillShm *shms[4] = { NULL, NULL, NULL, NULL };

        for (u32 w = 0; w < 4; w++) {
            i64 sv = sys_vmo_create(4096);
            u64 sva = 0;
            if (sv <= 0 || sys_vmo_map((u32)sv, 0, VMO_PROT_READ | VMO_PROT_WRITE, &sva) != OLIVE_OK) {
                if (sv > 0) sys_cap_close((u32)sv);
                ok = false;
                break;
            }
            s_vmos[w] = (u32)sv;
            s_vas[w] = sva;
            shms[w] = (OliveIoKillShm *)(uintptr_t)sva;
            g_memset(shms[w], 0, 4096);
            shms[w]->vol_id = data_vol;
            shms[w]->dev_id = dev_id;
            shms[w]->worker_id = w;
            shms[w]->round = r;

            char pname[24];
            usize pp = 0;
            g_append(pname, &pp, sizeof(pname), "iokill-");
            pp += g_fmt_u64(pname + pp, sizeof(pname) - pp, w);
            u64 entry = 0;
            if (sys_proc_create(pname, &p_caps[w]) <= 1 ||
                sys_proc_load_elf(p_caps[w], (const void *)(uintptr_t)apps_va, (usize)apps_sz, &entry) != OLIVE_OK ||
                sys_proc_grant_cap(p_caps[w], INIT_CAP_CONSOLE, APP_CAP_CONSOLE, RIGHT_WRITE) != OLIVE_OK ||
                sys_proc_grant_cap(p_caps[w], INIT_CAP_SYSINFO, APP_CAP_SYSINFO, RIGHT_READ | RIGHT_WRITE) != OLIVE_OK ||
                sys_proc_grant_cap(p_caps[w], s_vmos[w], APP_CAP_SURFACE, RIGHT_READ | RIGHT_WRITE | RIGHT_MAP) != OLIVE_OK ||
                sys_proc_start(p_caps[w], entry, APP_ARG_SELFTEST_IOKILL, &t_caps[w]) != OLIVE_OK) {
                ok = false;
                break;
            }
        }

        if (ok) {
            u64 t0 = sys_get_time_ns();
            for (;;) {
                sys_watchdog_pet(INIT_CAP_SYSINFO, 0);
                bool ready = true;
                for (u32 w = 0; w < 4; w++) {
                    if (!__atomic_load_n(&shms[w]->started, __ATOMIC_ACQUIRE) ||
                        __atomic_load_n(&shms[w]->ops_done, __ATOMIC_RELAXED) < 2U) {
                        ready = false;
                        break;
                    }
                }
                if (ready) break;
                if (sys_get_time_ns() - t0 > 10000000000ULL) {
                    u_print("[STORTEST-KILLIO] FAIL: timed out waiting for workers to start I/O\n");
                    ok = false;
                    break;
                }
                sys_sleep_ms(5);
            }
        }

        u32 rescan_thr = 0;
        if (ok) {
            if (r < 3) {
                sys_sleep_ms((u64)(r + 1U) * 8ULL);
                for (u32 w = 0; w < 4; w++) {
                    (void)sys_proc_kill(p_caps[w], -9);
                }
            } else {
                /* Round 3: kill half while starting a concurrent rescan, then kill the rest */
                (void)sys_proc_kill(p_caps[0], -9);
                (void)sys_proc_kill(p_caps[1], -9);
                g_rescan_dev = dev_id;
                if (sys_thread_create(killio_rescan_thread_entry,
                                      (u64)(uintptr_t)(g_rescan_stack + sizeof(g_rescan_stack)),
                                      0, &rescan_thr) != OLIVE_OK) {
                    u_print("[STORTEST-KILLIO] FAIL: could not spawn concurrent rescan thread\n");
                    ok = false;
                }
                sys_sleep_ms(10);
                (void)sys_proc_kill(p_caps[2], -9);
                (void)sys_proc_kill(p_caps[3], -9);
            }
        } else {
            for (u32 w = 0; w < 4; w++) {
                if (p_caps[w]) (void)sys_proc_kill(p_caps[w], -9);
            }
        }

        /* Ensure every killed process fully exits and releases kernel locks/volume refs */
        u64 wait_start = sys_get_time_ns();
        for (;;) {
            sys_watchdog_pet(INIT_CAP_SYSINFO, 0);
            bool any_alive = false;
            for (u32 w = 0; w < 4; w++) {
                if (!p_caps[w]) continue;
                OliveProcStatus pst;
                g_memset(&pst, 0, sizeof(pst));
                if (sys_proc_status(p_caps[w], &pst) == OLIVE_OK && pst.alive) {
                    any_alive = true;
                    break;
                }
            }
            if (!any_alive) break;
            if (sys_get_time_ns() - wait_start > 5000000000ULL) {
                u_print("[STORTEST-KILLIO] FAIL: killed worker hung in kernel\n");
                ok = false;
                break;
            }
            sys_sleep_ms(5);
        }

        if (ok && r < 3) {
            OlivePartTargetReq rq = { .dev_id = dev_id, .part_idx = 0 };
            sys_watchdog_pet(INIT_CAP_SYSINFO, 0);
            if (sys_storage_ctl(INIT_CAP_SYSINFO, OLIVE_STOR_OP_RESCAN, (u64)(uintptr_t)&rq) <= 0) {
                u_print("[STORTEST-KILLIO] FAIL: rescan failed after killing workers\n");
                ok = false;
            }
        } else if (rescan_thr) {
            sys_watchdog_pet(INIT_CAP_SYSINFO, 0);
            i64 rrc = sys_thread_join(rescan_thr);
            sys_cap_close(rescan_thr);
            if (rrc <= 0) {
                u_print("[STORTEST-KILLIO] FAIL: concurrent rescan failed\n");
                ok = false;
            }
        }

        for (u32 w = 0; w < 4; w++) {
            if (shms[w]) {
                total_ops += __atomic_load_n(&shms[w]->ops_done, __ATOMIC_RELAXED);
            }
            if (p_caps[w]) total_killed++;
            if (t_caps[w]) sys_cap_close(t_caps[w]);
            if (p_caps[w]) sys_cap_close(p_caps[w]);
            if (s_vas[w]) sys_vmo_unmap(s_vas[w], 4096);
            if (s_vmos[w]) sys_cap_close(s_vmos[w]);
        }

        if (ok) {
            data_vol = find_olive_data_vol(dev_id);
            if (data_vol == 0xFFFFFFFFU) {
                u_print("[STORTEST-KILLIO] FAIL: OLIVE-DATA volume missing after rescan\n");
                ok = false;
                break;
            }
            static const char k_chk[] = "ROUND_OK\n";
            OliveStorWriteReq cw;
            g_memset(&cw, 0, sizeof(cw));
            cw.vol_id = data_vol;
            cw.len = (u32)(sizeof(k_chk) - 1U);
            cw.flags = OLIVE_WRITE_CREATE | OLIVE_WRITE_TRUNC;
            cw.buf_ptr = (u64)(uintptr_t)k_chk;
            g_strcpy_lim(cw.path, "/KillIo/RoundCheck.txt", sizeof(cw.path));
            u8 rb[32];
            g_memset(rb, 0, sizeof(rb));
            OliveStorReadReq cr;
            g_memset(&cr, 0, sizeof(cr));
            cr.vol_id = data_vol;
            cr.max_len = sizeof(rb);
            cr.buf_ptr = (u64)(uintptr_t)rb;
            g_strcpy_lim(cr.path, "/KillIo/RoundCheck.txt", sizeof(cr.path));
            if (sys_storage_ctl(INIT_CAP_SYSINFO, OLIVE_STOR_OP_WRITE, (u64)(uintptr_t)&cw) != (i64)(sizeof(k_chk) - 1U) ||
                sys_storage_ctl(INIT_CAP_SYSINFO, OLIVE_STOR_OP_READ, (u64)(uintptr_t)&cr) != (i64)(sizeof(k_chk) - 1U)) {
                u_print("[STORTEST-KILLIO] FAIL: post-rescan round read/write failed\n");
                ok = false;
            }
        }
    }

    sys_vmo_unmap(apps_va, apps_vsz);
    sys_cap_close((u32)apps_vmo);

    if (!ok) return;

    static const char k_post[] = "KILLIO_RESCAN_OK\n";
    OliveStorWriteReq pw;
    g_memset(&pw, 0, sizeof(pw));
    pw.vol_id = data_vol;
    pw.len = (u32)(sizeof(k_post) - 1U);
    pw.flags = OLIVE_WRITE_CREATE | OLIVE_WRITE_TRUNC;
    pw.buf_ptr = (u64)(uintptr_t)k_post;
    g_strcpy_lim(pw.path, "/KillIo/PostRescan.txt", sizeof(pw.path));
    OliveStorSyncReq sy = { .vol_id = data_vol, .dev_id = dev_id };
    u8 prb[32];
    g_memset(prb, 0, sizeof(prb));
    OliveStorReadReq pr;
    g_memset(&pr, 0, sizeof(pr));
    pr.vol_id = data_vol;
    pr.max_len = sizeof(prb);
    pr.buf_ptr = (u64)(uintptr_t)prb;
    g_strcpy_lim(pr.path, "/KillIo/PostRescan.txt", sizeof(pr.path));
    i64 pw_rc = sys_storage_ctl(INIT_CAP_SYSINFO, OLIVE_STOR_OP_WRITE, (u64)(uintptr_t)&pw);
    i64 sy_rc = sys_storage_ctl(INIT_CAP_SYSINFO, OLIVE_STOR_OP_SYNC, (u64)(uintptr_t)&sy);
    i64 pr_rc = sys_storage_ctl(INIT_CAP_SYSINFO, OLIVE_STOR_OP_READ, (u64)(uintptr_t)&pr);
    if (pw_rc != (i64)(sizeof(k_post) - 1U) || sy_rc != OLIVE_OK || pr_rc != (i64)(sizeof(k_post) - 1U)) {
        char emsg[160];
        usize ep = 0;
        g_append(emsg, &ep, sizeof(emsg), "[STORTEST-KILLIO] FAIL: PostRescan.txt w=");
        if (pw_rc < 0) { g_append(emsg, &ep, sizeof(emsg), "-"); ep += g_fmt_u64(emsg + ep, sizeof(emsg) - ep, (u64)(-pw_rc)); }
        else ep += g_fmt_u64(emsg + ep, sizeof(emsg) - ep, (u64)pw_rc);
        g_append(emsg, &ep, sizeof(emsg), " sync=");
        if (sy_rc < 0) { g_append(emsg, &ep, sizeof(emsg), "-"); ep += g_fmt_u64(emsg + ep, sizeof(emsg) - ep, (u64)(-sy_rc)); }
        else ep += g_fmt_u64(emsg + ep, sizeof(emsg) - ep, (u64)sy_rc);
        g_append(emsg, &ep, sizeof(emsg), " r=");
        if (pr_rc < 0) { g_append(emsg, &ep, sizeof(emsg), "-"); ep += g_fmt_u64(emsg + ep, sizeof(emsg) - ep, (u64)(-pr_rc)); }
        else ep += g_fmt_u64(emsg + ep, sizeof(emsg) - ep, (u64)pr_rc);
        g_append(emsg, &ep, sizeof(emsg), " want=");
        ep += g_fmt_u64(emsg + ep, sizeof(emsg) - ep, (u64)(sizeof(k_post) - 1U));
        g_append(emsg, &ep, sizeof(emsg), "\n");
        u_print(emsg);
        return;
    }

    char msg[128];
    usize mp = 0;
    g_append(msg, &mp, sizeof(msg), "[STORTEST-KILLIO] PASS: ");
    mp += g_fmt_u64(msg + mp, sizeof(msg) - mp, total_killed);
    g_append(msg, &mp, sizeof(msg), " processes killed during concurrent file I/O + 4 rescans ok (total_ops=");
    mp += g_fmt_u64(msg + mp, sizeof(msg) - mp, total_ops);
    g_append(msg, &mp, sizeof(msg), ")\n");
    u_print(msg);
}

static i64 fill_wr(u32 vol_id, const char *path, u32 off, const void *buf, u32 len, u32 flags) {
    OliveStorWriteReq wr;
    g_memset(&wr, 0, sizeof(wr));
    wr.vol_id = vol_id;
    wr.offset = off;
    wr.len = len;
    wr.flags = flags;
    wr.buf_ptr = (u64)(uintptr_t)buf;
    g_strcpy_lim(wr.path, path, sizeof(wr.path));
    return sys_storage_ctl(INIT_CAP_SYSINFO, OLIVE_STOR_OP_WRITE, (u64)(uintptr_t)&wr);
}

static i64 fill_rd(u32 vol_id, const char *path, u32 off, void *buf, u32 max_len) {
    OliveStorReadReq rr;
    g_memset(&rr, 0, sizeof(rr));
    rr.vol_id = vol_id;
    rr.offset = off;
    rr.max_len = max_len;
    rr.buf_ptr = (u64)(uintptr_t)buf;
    g_strcpy_lim(rr.path, path, sizeof(rr.path));
    return sys_storage_ctl(INIT_CAP_SYSINFO, OLIVE_STOR_OP_READ, (u64)(uintptr_t)&rr);
}

static i64 fill_mk(u32 vol_id, const char *path) {
    OliveStorPathReq pr;
    g_memset(&pr, 0, sizeof(pr));
    pr.vol_id = vol_id;
    g_strcpy_lim(pr.path, path, sizeof(pr.path));
    return sys_storage_ctl(INIT_CAP_SYSINFO, OLIVE_STOR_OP_MKDIR, (u64)(uintptr_t)&pr);
}

static i64 fill_ul(u32 vol_id, const char *path) {
    OliveStorPathReq pr;
    g_memset(&pr, 0, sizeof(pr));
    pr.vol_id = vol_id;
    g_strcpy_lim(pr.path, path, sizeof(pr.path));
    return sys_storage_ctl(INIT_CAP_SYSINFO, OLIVE_STOR_OP_UNLINK, (u64)(uintptr_t)&pr);
}

static i64 fill_st(u32 vol_id, const char *path, OliveDirEntry *out) {
    OliveStorStatReq sr;
    g_memset(&sr, 0, sizeof(sr));
    sr.vol_id = vol_id;
    sr.entry_ptr = (u64)(uintptr_t)out;
    g_strcpy_lim(sr.path, path, sizeof(sr.path));
    return sys_storage_ctl(INIT_CAP_SYSINFO, OLIVE_STOR_OP_STAT, (u64)(uintptr_t)&sr);
}

static bool fill_check_bytes(u32 vol_id, const char *path, u32 want_len, u8 pat) {
    static u8 s_chk[4096];
    OliveDirEntry st;
    g_memset(&st, 0, sizeof(st));
    if (fill_st(vol_id, path, &st) != OLIVE_OK || st.is_dir || st.size != want_len) return false;
    if (want_len == 0) return true;
    i64 got = fill_rd(vol_id, path, 0, s_chk, sizeof(s_chk));
    if (got != (i64)want_len) return false;
    for (u32 i = 0; i < want_len; i++) {
        if (s_chk[i] != pat) return false;
    }
    return true;
}

static void run_stortest_filldisk_disposable(u32 dev_id, bool phase2) {
    const char *pfx = phase2 ? "[STORTEST-FILLDISK2]" : "[STORTEST-FILLDISK]";
    u32 esp_vol = 0xFFFFFFFFU;
    if (!is_disposable_qemu_disk(dev_id, "/OLIVE_DISPOSABLE_TEST_DISK.TAG",
                                 "OLIVE_QEMU_DISPOSABLE_TEST_IMAGE\n", &esp_vol, pfx)) {
        return;
    }
    u32 data_vol = find_olive_data_vol(dev_id);
    if (data_vol == 0xFFFFFFFFU) {
        u_print(pfx); u_print(" FAIL: no writable OLIVE-DATA volume found\n");
        return;
    }

    static u8 s_buf[10240];
    OliveDirEntry st;

    if (!phase2) {
        /* Starts with 20 free clusters @ 512 B/cluster */
        if (fill_mk(data_vol, "/FillDir") != OLIVE_OK) {
            u_print("[STORTEST-FILLDISK] FAIL: mkdir /FillDir\n"); return;
        }
        g_memset(s_buf, 0xA1, 1500);
        if (fill_wr(data_vol, "/FillDir/AppendTarget.bin", 0, s_buf, 1500, OLIVE_WRITE_CREATE | OLIVE_WRITE_TRUNC) != 1500) {
            u_print("[STORTEST-FILLDISK] FAIL: create AppendTarget.bin\n"); return;
        }
        g_memset(s_buf, 0xB2, 2000);
        if (fill_wr(data_vol, "/FillDir/OverwriteTarget.bin", 0, s_buf, 2000, OLIVE_WRITE_CREATE | OLIVE_WRITE_TRUNC) != 2000) {
            u_print("[STORTEST-FILLDISK] FAIL: create OverwriteTarget.bin\n"); return;
        }
        if (fill_wr(data_vol, "/FillDir/EmptyTarget.bin", 0, NULL, 0, OLIVE_WRITE_CREATE) != 0) {
            u_print("[STORTEST-FILLDISK] FAIL: create EmptyTarget.bin\n"); return;
        }
        if (fill_mk(data_vol, "/FillDir/FullSubDir") != OLIVE_OK) {
            u_print("[STORTEST-FILLDISK] FAIL: mkdir /FillDir/FullSubDir\n"); return;
        }
        for (int i = 1; i <= 14; i++) {
            char p[40];
            g_strcpy_lim(p, "/FillDir/FullSubDir/D00.TXT", sizeof(p));
            p[21] = (char)('0' + (i / 10));
            p[22] = (char)('0' + (i % 10));
            if (fill_wr(data_vol, p, 0, NULL, 0, OLIVE_WRITE_CREATE) != 0) {
                u_print("[STORTEST-FILLDISK] FAIL: populate FullSubDir\n"); return;
            }
        }
        /* Now 11 free clusters remain */

        /* 2. New file ENOSPC (partial alloc rollback) */
        g_memset(s_buf, 0xEE, 8192);
        if (fill_wr(data_vol, "/FillDir/TooBigNewFile.bin", 0, s_buf, 8192, OLIVE_WRITE_CREATE | OLIVE_WRITE_TRUNC) != OLIVE_ERR_FULL ||
            fill_st(data_vol, "/FillDir/TooBigNewFile.bin", &st) != OLIVE_ERR_NOTFOUND) {
            u_print("[STORTEST-FILLDISK] FAIL: new file ENOSPC rollback\n"); return;
        }
        g_memset(s_buf, 0x55, 3072);
        if (fill_wr(data_vol, "/FillDir/RECL.BIN", 0, s_buf, 3072, OLIVE_WRITE_CREATE | OLIVE_WRITE_TRUNC) != 3072 ||
            fill_ul(data_vol, "/FillDir/RECL.BIN") != OLIVE_OK) {
            u_print("[STORTEST-FILLDISK] FAIL: reclaim after new-file ENOSPC\n"); return;
        }

        /* 3. Append & extend ENOSPC */
        g_memset(s_buf, 0x77, 8192);
        if (fill_wr(data_vol, "/FillDir/AppendTarget.bin", 1500, s_buf, 7680, 0) != OLIVE_ERR_FULL ||
            !fill_check_bytes(data_vol, "/FillDir/AppendTarget.bin", 1500, 0xA1)) {
            u_print("[STORTEST-FILLDISK] FAIL: append ENOSPC rollback\n"); return;
        }
        if (fill_wr(data_vol, "/FillDir/EmptyTarget.bin", 0, s_buf, 7680, 0) != OLIVE_ERR_FULL ||
            !fill_check_bytes(data_vol, "/FillDir/EmptyTarget.bin", 0, 0)) {
            u_print("[STORTEST-FILLDISK] FAIL: empty append ENOSPC rollback\n"); return;
        }
        if (fill_wr(data_vol, "/FillDir/AppendTarget.bin", 500, s_buf, 8192, 0) != OLIVE_ERR_FULL ||
            !fill_check_bytes(data_vol, "/FillDir/AppendTarget.bin", 1500, 0xA1)) {
            u_print("[STORTEST-FILLDISK] FAIL: extending overwrite ENOSPC rollback\n"); return;
        }
        if (fill_wr(data_vol, "/FillDir/CHK10.BIN", 0, s_buf, 5120, OLIVE_WRITE_CREATE | OLIVE_WRITE_TRUNC) != 5120 ||
            fill_ul(data_vol, "/FillDir/CHK10.BIN") != OLIVE_OK) {
            u_print("[STORTEST-FILLDISK] FAIL: reclaim after append ENOSPC\n"); return;
        }

        /* 4. Overwrite (TRUNC) ENOSPC */
        g_memset(s_buf, 0x99, 10240);
        if (fill_wr(data_vol, "/FillDir/OverwriteTarget.bin", 0, s_buf, 10240, OLIVE_WRITE_CREATE | OLIVE_WRITE_TRUNC) != OLIVE_ERR_FULL ||
            !fill_check_bytes(data_vol, "/FillDir/OverwriteTarget.bin", 2000, 0xB2)) {
            u_print("[STORTEST-FILLDISK] FAIL: overwrite ENOSPC rollback\n"); return;
        }

        /* 5. Parent dir growth ENOSPC (1 free cluster left) */
        g_memset(s_buf, 0x33, 5120);
        if (fill_wr(data_vol, "/FillDir/FILL10.BIN", 0, s_buf, 5120, OLIVE_WRITE_CREATE | OLIVE_WRITE_TRUNC) != 5120) {
            u_print("[STORTEST-FILLDISK] FAIL: FILL10.BIN\n"); return;
        }
        if (fill_mk(data_vol, "/FillDir/FullSubDir/NeedsTwoClusters") != OLIVE_ERR_FULL ||
            fill_st(data_vol, "/FillDir/FullSubDir/NeedsTwoClusters", &st) != OLIVE_ERR_NOTFOUND) {
            u_print("[STORTEST-FILLDISK] FAIL: mkdir parent-grow ENOSPC\n"); return;
        }
        if (fill_wr(data_vol, "/FillDir/FullSubDir/NeedGrow.bin", 0, s_buf, 512, OLIVE_WRITE_CREATE | OLIVE_WRITE_TRUNC) != OLIVE_ERR_FULL ||
            fill_st(data_vol, "/FillDir/FullSubDir/NeedGrow.bin", &st) != OLIVE_ERR_NOTFOUND) {
            u_print("[STORTEST-FILLDISK] FAIL: file parent-grow ENOSPC\n"); return;
        }
        if (fill_wr(data_vol, "/FillDir/LAST.BIN", 0, s_buf, 512, OLIVE_WRITE_CREATE | OLIVE_WRITE_TRUNC) != 512) {
            u_print("[STORTEST-FILLDISK] FAIL: LAST.BIN\n"); return;
        }

        /* 6. At 0 free clusters */
        if (fill_wr(data_vol, "/FillDir/NoSpaceFile.bin", 0, s_buf, 512, OLIVE_WRITE_CREATE | OLIVE_WRITE_TRUNC) != OLIVE_ERR_FULL ||
            fill_st(data_vol, "/FillDir/NoSpaceFile.bin", &st) != OLIVE_ERR_NOTFOUND) {
            u_print("[STORTEST-FILLDISK] FAIL: NoSpaceFile.bin\n"); return;
        }
        if (fill_wr(data_vol, "/FillDir/AppendTarget.bin", 1500, s_buf, 512, 0) != OLIVE_ERR_FULL ||
            !fill_check_bytes(data_vol, "/FillDir/AppendTarget.bin", 1500, 0xA1)) {
            u_print("[STORTEST-FILLDISK] FAIL: 0-free append\n"); return;
        }
        if (fill_wr(data_vol, "/FillDir/OverwriteTarget.bin", 0, s_buf, 2560, OLIVE_WRITE_CREATE | OLIVE_WRITE_TRUNC) != OLIVE_ERR_FULL ||
            !fill_check_bytes(data_vol, "/FillDir/OverwriteTarget.bin", 2000, 0xB2)) {
            u_print("[STORTEST-FILLDISK] FAIL: 0-free overwrite grow\n"); return;
        }
        if (fill_mk(data_vol, "/FillDir/NoSpaceDir") != OLIVE_ERR_FULL ||
            fill_st(data_vol, "/FillDir/NoSpaceDir", &st) != OLIVE_ERR_NOTFOUND) {
            u_print("[STORTEST-FILLDISK] FAIL: 0-free mkdir\n"); return;
        }

        /* Shrinking overwrite at 0 free frees 2 clusters */
        g_memset(s_buf, 0xC3, 1000);
        if (fill_wr(data_vol, "/FillDir/OverwriteTarget.bin", 0, s_buf, 1000, OLIVE_WRITE_CREATE | OLIVE_WRITE_TRUNC) != 1000 ||
            !fill_check_bytes(data_vol, "/FillDir/OverwriteTarget.bin", 1000, 0xC3)) {
            u_print("[STORTEST-FILLDISK] FAIL: shrinking overwrite at 0 free\n"); return;
        }
        if (fill_mk(data_vol, "/FillDir/AFTER") != OLIVE_OK) {
            u_print("[STORTEST-FILLDISK] FAIL: mkdir AFTER\n"); return;
        }
        g_memset(s_buf, 0xD4, 512);
        if (fill_wr(data_vol, "/FillDir/AFTER/OK.TXT", 0, s_buf, 512, OLIVE_WRITE_CREATE | OLIVE_WRITE_TRUNC) != 512) {
            u_print("[STORTEST-FILLDISK] FAIL: write AFTER/OK.TXT\n"); return;
        }
        if (fill_mk(data_vol, "/FillDir/AFTER/FullAgain") != OLIVE_ERR_FULL ||
            fill_st(data_vol, "/FillDir/AFTER/FullAgain", &st) != OLIVE_ERR_NOTFOUND) {
            u_print("[STORTEST-FILLDISK] FAIL: FullAgain mkdir\n"); return;
        }

        OliveStorSyncReq sy = { .vol_id = data_vol, .dev_id = dev_id };
        if (sys_storage_ctl(INIT_CAP_SYSINFO, OLIVE_STOR_OP_SYNC, (u64)(uintptr_t)&sy) != OLIVE_OK) {
            u_print("[STORTEST-FILLDISK] FAIL: sync\n"); return;
        }
        u_print("[STORTEST-FILLDISK] PASS: all ENOSPC rollbacks and 0-free checks ok\n");
    } else {
        /* Phase 2: free 10 clusters, exercise ENOSPC rollbacks again, verify 10 free on disk */
        if (fill_ul(data_vol, "/FillDir/FILL10.BIN") != OLIVE_OK) {
            u_print("[STORTEST-FILLDISK2] FAIL: unlink FILL10.BIN\n"); return;
        }
        g_memset(s_buf, 0x66, 8192);
        if (fill_wr(data_vol, "/FillDir/PartialNew2.bin", 0, s_buf, 8192, OLIVE_WRITE_CREATE | OLIVE_WRITE_TRUNC) != OLIVE_ERR_FULL ||
            fill_st(data_vol, "/FillDir/PartialNew2.bin", &st) != OLIVE_ERR_NOTFOUND) {
            u_print("[STORTEST-FILLDISK2] FAIL: PartialNew2.bin\n"); return;
        }
        if (fill_wr(data_vol, "/FillDir/AppendTarget.bin", 1500, s_buf, 7680, 0) != OLIVE_ERR_FULL ||
            !fill_check_bytes(data_vol, "/FillDir/AppendTarget.bin", 1500, 0xA1)) {
            u_print("[STORTEST-FILLDISK2] FAIL: AppendTarget2\n"); return;
        }
        if (fill_wr(data_vol, "/FillDir/OverwriteTarget.bin", 0, s_buf, 7680, OLIVE_WRITE_CREATE | OLIVE_WRITE_TRUNC) != OLIVE_ERR_FULL ||
            !fill_check_bytes(data_vol, "/FillDir/OverwriteTarget.bin", 1000, 0xC3)) {
            u_print("[STORTEST-FILLDISK2] FAIL: OverwriteTarget2\n"); return;
        }
        if (fill_wr(data_vol, "/FillDir/FILL9.BIN", 0, s_buf, 4608, OLIVE_WRITE_CREATE | OLIVE_WRITE_TRUNC) != 4608 ||
            fill_mk(data_vol, "/FillDir/FullSubDir/FailDir2") != OLIVE_ERR_FULL ||
            fill_st(data_vol, "/FillDir/FullSubDir/FailDir2", &st) != OLIVE_ERR_NOTFOUND ||
            fill_ul(data_vol, "/FillDir/FILL9.BIN") != OLIVE_OK) {
            u_print("[STORTEST-FILLDISK2] FAIL: FailDir2 parent-grow rollback\n"); return;
        }
        OliveStorSyncReq sy = { .vol_id = data_vol, .dev_id = dev_id };
        if (sys_storage_ctl(INIT_CAP_SYSINFO, OLIVE_STOR_OP_SYNC, (u64)(uintptr_t)&sy) != OLIVE_OK) {
            u_print("[STORTEST-FILLDISK2] FAIL: sync\n"); return;
        }
        u_print("[STORTEST-FILLDISK2] PASS: post-reboot ENOSPC rollbacks left 10 free clusters\n");
    }
}

static void run_stortest_repair_upgrade_disposable(u32 dev_id, bool is_upgrade) {
    const char *pfx = is_upgrade ? "[STORTEST-UPGRADE]" : "[STORTEST-REPAIR]";
    u32 esp_vol = 0xFFFFFFFFU;
    if (!is_disposable_qemu_disk(dev_id, "/OLIVE_DISPOSABLE_TEST_DISK.TAG",
                                 "OLIVE_QEMU_DISPOSABLE_TEST_IMAGE\n", &esp_vol, pfx)) {
        return;
    }

    static OliveStorageInfo s_si;
    g_memset(&s_si, 0, sizeof(s_si));
    if (sys_storage_info(INIT_CAP_SYSINFO, &s_si) != OLIVE_OK) {
        u_print(pfx); u_print(" FAIL: storage info failed\n");
        return;
    }
    u32 data_vol = 0xFFFFFFFFU;
    for (u32 v = 0; v < s_si.vol_count; v++) {
        if (s_si.vols[v].dev_id == dev_id && s_si.vols[v].is_olive_data) {
            data_vol = v;
            break;
        }
    }

    static OliveInstallProbe s_probe;
    olive_probe_existing_install(INIT_CAP_SYSINFO, esp_vol, data_vol, &s_probe);
    if (is_upgrade) {
        if (s_probe.state != OLIVE_INST_UPGRADE ||
            !ipr_memeq(s_probe.installed_commit, "000000000000", 12)) {
            u_print("[STORTEST-UPGRADE] FAIL: expected older image (000000000000), got state/summary: ");
            u_print(s_probe.summary);
            u_print("\n");
            return;
        }
    } else {
        if (s_probe.state != OLIVE_INST_CORRUPT) {
            u_print("[STORTEST-REPAIR] FAIL: expected corrupt install, got state/summary: ");
            u_print(s_probe.summary);
            u_print("\n");
            return;
        }
    }

    /* Ensure /EFI and /EFI/OLIVE directories */
    OliveStorPathReq emk; g_memset(&emk, 0, sizeof(emk)); emk.vol_id = esp_vol;
    g_strcpy_lim(emk.path, "/EFI", sizeof(emk.path));
    (void)sys_storage_ctl(INIT_CAP_SYSINFO, OLIVE_STOR_OP_MKDIR, (u64)&emk);
    g_strcpy_lim(emk.path, "/EFI/OLIVE", sizeof(emk.path));
    (void)sys_storage_ctl(INIT_CAP_SYSINFO, OLIVE_STOR_OP_MKDIR, (u64)&emk);

    if (!is_upgrade) {
        /* Exact repair sequence: unlink stale/corrupt Olive files before rewriting */
        for (u32 i = 0; i < OLIVE_PROBE_MOD_CNT; i++) {
            OliveStorPathReq un; g_memset(&un, 0, sizeof(un));
            un.vol_id = esp_vol;
            g_strcpy_lim(un.path, k_olive_probe_mods[i].dst_path, sizeof(un.path));
            (void)sys_storage_ctl(INIT_CAP_SYSINFO, OLIVE_STOR_OP_UNLINK, (u64)&un);
        }
        OliveStorPathReq un2; g_memset(&un2, 0, sizeof(un2));
        un2.vol_id = esp_vol;
        g_strcpy_lim(un2.path, "/EFI/OLIVE/GRUB_40.TXT", sizeof(un2.path));
        (void)sys_storage_ctl(INIT_CAP_SYSINFO, OLIVE_STOR_OP_UNLINK, (u64)&un2);
        g_strcpy_lim(un2.path, "/loader/entries/olive-os.conf", sizeof(un2.path));
        (void)sys_storage_ctl(INIT_CAP_SYSINFO, OLIVE_STOR_OP_UNLINK, (u64)&un2);
    }

    bool ok = true;
    static u8 s_vbuf[32768];
    for (u32 mi = 0; mi < OLIVE_PROBE_MOD_CNT; mi++) {
        const OliveProbeMod *m = &k_olive_probe_mods[mi];
        u64 msz = 0;
        if (sys_boot_mod_info(INIT_CAP_SYSINFO, m->mod_idx, &msz) != OLIVE_OK || msz == 0) {
            if (m->required) { ok = false; break; }
            continue;
        }
        usize vsz = ((usize)msz + 4095U) & ~(usize)4095U;
        i64 vc = sys_vmo_create(vsz);
        u64 va = 0;
        if (vc <= 0 || sys_vmo_map((u32)vc, 0, VMO_PROT_READ | VMO_PROT_WRITE, &va) != OLIVE_OK) {
            if (vc > 0) sys_cap_close((u32)vc);
            ok = false; break;
        }
        if (sys_boot_mod_read(INIT_CAP_SYSINFO, m->mod_idx, (void *)(usize)va, (usize)msz) != (i64)msz) {
            ok = false;
        } else {
            u32 off = 0;
            while (off < (u32)msz) {
                u32 chunk = (u32)msz - off;
                if (chunk > 32768U) chunk = 32768U;
                OliveStorWriteReq mwr; g_memset(&mwr, 0, sizeof(mwr));
                mwr.vol_id = esp_vol; mwr.offset = off; mwr.len = chunk;
                mwr.flags = (off == 0) ? (OLIVE_WRITE_CREATE | OLIVE_WRITE_TRUNC) : 0U;
                mwr.buf_ptr = va + off;
                g_strcpy_lim(mwr.path, m->dst_path, sizeof(mwr.path));
                sys_watchdog_pet(INIT_CAP_SYSINFO, 0);
                if (sys_storage_ctl(INIT_CAP_SYSINFO, OLIVE_STOR_OP_WRITE, (u64)&mwr) != (i64)chunk) {
                    ok = false; break;
                }
                off += chunk;
            }
            /* Read-back verification */
            if (ok) {
                const u8 *src = (const u8 *)(usize)va;
                u32 voff = 0;
                while (voff < (u32)msz) {
                    u32 chunk = (u32)msz - voff;
                    if (chunk > 32768U) chunk = 32768U;
                    OliveStorReadReq rr; g_memset(&rr, 0, sizeof(rr));
                    rr.vol_id = esp_vol; rr.offset = voff; rr.max_len = chunk;
                    rr.buf_ptr = (u64)s_vbuf;
                    g_strcpy_lim(rr.path, m->dst_path, sizeof(rr.path));
                    sys_watchdog_pet(INIT_CAP_SYSINFO, 0);
                    if (sys_storage_ctl(INIT_CAP_SYSINFO, OLIVE_STOR_OP_READ, (u64)&rr) != (i64)chunk ||
                        !ipr_memeq(s_vbuf, src + voff, chunk)) {
                        ok = false; break;
                    }
                    voff += chunk;
                }
            }
        }
        sys_vmo_unmap(va, vsz);
        sys_cap_close((u32)vc);
        if (!ok) break;
    }

    if (ok) {
        g_strcpy_lim(emk.path, "/loader", sizeof(emk.path));
        (void)sys_storage_ctl(INIT_CAP_SYSINFO, OLIVE_STOR_OP_MKDIR, (u64)&emk);
        g_strcpy_lim(emk.path, "/loader/entries", sizeof(emk.path));
        (void)sys_storage_ctl(INIT_CAP_SYSINFO, OLIVE_STOR_OP_MKDIR, (u64)&emk);
        const char *conf = "title   Olive OS\nefi     /EFI/OLIVE/BOOTX64.EFI\n";
        OliveStorWriteReq cw; g_memset(&cw, 0, sizeof(cw));
        cw.vol_id = esp_vol; cw.len = (u32)u_strlen(conf);
        cw.flags = OLIVE_WRITE_CREATE | OLIVE_WRITE_TRUNC; cw.buf_ptr = (u64)conf;
        g_strcpy_lim(cw.path, "/loader/entries/olive-os.conf", sizeof(cw.path));
        if (sys_storage_ctl(INIT_CAP_SYSINFO, OLIVE_STOR_OP_WRITE, (u64)&cw) < 0) ok = false;

        const char *guide = "# Olive OS GRUB 40_custom entry\n";
        OliveStorWriteReq gw; g_memset(&gw, 0, sizeof(gw));
        gw.vol_id = esp_vol; gw.len = (u32)u_strlen(guide);
        gw.flags = OLIVE_WRITE_CREATE | OLIVE_WRITE_TRUNC; gw.buf_ptr = (u64)guide;
        g_strcpy_lim(gw.path, "/EFI/OLIVE/GRUB_40.TXT", sizeof(gw.path));
        if (sys_storage_ctl(INIT_CAP_SYSINFO, OLIVE_STOR_OP_WRITE, (u64)&gw) < 0) ok = false;
    }

    if (ok && data_vol != 0xFFFFFFFFU) {
        OliveDirEntry tst; ipr_zero(&tst, sizeof(tst));
        if (!ipr_stat(INIT_CAP_SYSINFO, data_vol, "/OLIVEOS.TAG", &tst) || tst.is_dir || tst.size == 0) {
            const char *tag = "OLIVE_OS_DATA_PARTITION\n";
            OliveStorWriteReq tw; g_memset(&tw, 0, sizeof(tw));
            tw.vol_id = data_vol; tw.len = (u32)u_strlen(tag);
            tw.flags = OLIVE_WRITE_CREATE | OLIVE_WRITE_TRUNC; tw.buf_ptr = (u64)tag;
            g_strcpy_lim(tw.path, "/OLIVEOS.TAG", sizeof(tw.path));
            if (sys_storage_ctl(INIT_CAP_SYSINFO, OLIVE_STOR_OP_WRITE, (u64)&tw) < 0) ok = false;
        }
    }

    if (ok) {
        OliveStorSyncReq sy = { .vol_id = 0xFFFFFFFFU, .dev_id = dev_id };
        if (sys_storage_ctl(INIT_CAP_SYSINFO, OLIVE_STOR_OP_SYNC, (u64)&sy) != OLIVE_OK) ok = false;
    }

    if (ok) {
        olive_probe_existing_install(INIT_CAP_SYSINFO, esp_vol, data_vol, &s_probe);
        if (s_probe.state != OLIVE_INST_CURRENT || s_probe.missing_core != 0 ||
            s_probe.corrupt_cnt != 0 || s_probe.buildid_matches != 1U) {
            ok = false;
            u_print(pfx); u_print(" FAIL: post-op probe not current: ");
            u_print(s_probe.summary); u_print("\n");
            return;
        }
        if (is_upgrade && u_strcmp(s_probe.installed_commit, s_probe.running_commit) != 0) {
            u_print("[STORTEST-UPGRADE] FAIL: commit mismatch after upgrade\n");
            return;
        }
    }

    if (ok) {
        u_print(pfx); u_print(" PASS\n");
    } else {
        u_print(pfx); u_print(" FAIL: write/verify/sync failed\n");
    }
}

static void run_storguard_disposable(u32 dev_id, bool expect_corrupt) {
    u32 esp_vol = 0xFFFFFFFFU;
    if (expect_corrupt) {
        if (!is_disposable_qemu_disk(dev_id, NULL, NULL, NULL, "[STORGUARD]")) return;
        static OliveDiskLayout s_lay;
        OliveStorLayoutReq lr = { .dev_id = dev_id, .pad = 0, .layout_ptr = (u64)&s_lay };
        if (sys_storage_ctl(INIT_CAP_SYSINFO, OLIVE_STOR_OP_DISK_LAYOUT, (u64)&lr) != OLIVE_OK ||
            !s_lay.has_gpt || s_lay.gpt_valid) {
            u_print("[STORGUARD] REFUSED: disk GPT is not corrupted\n");
            return;
        }
        OlivePartCreateReq pc; g_memset(&pc, 0, sizeof(pc));
        pc.dev_id = dev_id; pc.start_lba = 264192ULL; pc.size_mb = 64; pc.format_fat32 = 1;
        OlivePartTargetReq pt = { .dev_id = dev_id, .part_idx = 1 };
        OlivePartFormatReq pf; g_memset(&pf, 0, sizeof(pf)); pf.dev_id = dev_id; pf.part_idx = 1;
        if (sys_storage_ctl(INIT_CAP_SYSINFO, OLIVE_STOR_OP_PART_CREATE, (u64)&pc) == OLIVE_ERR_INVAL &&
            sys_storage_ctl(INIT_CAP_SYSINFO, OLIVE_STOR_OP_PART_DELETE, (u64)&pt) == OLIVE_ERR_INVAL &&
            sys_storage_ctl(INIT_CAP_SYSINFO, OLIVE_STOR_OP_PART_FORMAT, (u64)&pf) == OLIVE_ERR_INVAL) {
            u_print("[STORGUARD] PASS: corrupted GPT entry-array CRC rejected\n");
        } else {
            u_print("[STORGUARD] FAIL: corrupted GPT mutation was not rejected with INVAL\n");
        }
        return;
    }

    if (!is_disposable_qemu_disk(dev_id, "/OLIVE_GUARD_DISPOSABLE_IMAGE.TAG",
                                 "OLIVE_QEMU_GUARD_TEST_ONLY\n", &esp_vol, "[STORGUARD]")) {
        return;
    }
    static OliveDiskLayout s_lay;
    OliveStorLayoutReq lr = { .dev_id = dev_id, .pad = 0, .layout_ptr = (u64)&s_lay };
    if (sys_storage_ctl(INIT_CAP_SYSINFO, OLIVE_STOR_OP_DISK_LAYOUT, (u64)&lr) != OLIVE_OK ||
        !s_lay.gpt_valid || !s_lay.has_linux || !s_lay.has_esp) {
        u_print("[STORGUARD] FAIL: invalid disposable guard disk layout\n");
        return;
    }
    u32 linux_idx = 0, esp_idx = s_lay.esp_part_idx;
    for (u32 i = 0; i < s_lay.part_count; i++) {
        if (s_lay.parts[i].kind == OLIVE_PART_LINUX_FS) linux_idx = s_lay.parts[i].part_idx;
    }
    OlivePartTargetReq td = { .dev_id = dev_id, .part_idx = linux_idx };
    OlivePartFormatReq tf; g_memset(&tf, 0, sizeof(tf)); tf.dev_id = dev_id; tf.part_idx = linux_idx;
    OlivePartTargetReq te = { .dev_id = dev_id, .part_idx = esp_idx };
    OlivePartFormatReq tef; g_memset(&tef, 0, sizeof(tef)); tef.dev_id = dev_id; tef.part_idx = esp_idx;
    OliveInitGptReq ti; g_memset(&ti, 0, sizeof(ti)); ti.dev_id = dev_id;
    const char *bad = "CLOBBER";
    OliveStorWriteReq bw1, bw2;
    g_memset(&bw1, 0, sizeof(bw1)); bw1.vol_id = esp_vol; bw1.len = 7;
    bw1.flags = OLIVE_WRITE_CREATE | OLIVE_WRITE_TRUNC; bw1.buf_ptr = (u64)bad;
    g_strcpy_lim(bw1.path, "/EFI/ubuntu/grubx64.efi", sizeof(bw1.path));
    g_memset(&bw2, 0, sizeof(bw2)); bw2.vol_id = esp_vol; bw2.len = 7;
    bw2.flags = OLIVE_WRITE_CREATE | OLIVE_WRITE_TRUNC; bw2.buf_ptr = (u64)bad;
    g_strcpy_lim(bw2.path, "/EFI/BOOT/BOOTX64.EFI", sizeof(bw2.path));
    if (sys_storage_ctl(INIT_CAP_SYSINFO, OLIVE_STOR_OP_PART_DELETE, (u64)&td) == OLIVE_ERR_ACCESS &&
        sys_storage_ctl(INIT_CAP_SYSINFO, OLIVE_STOR_OP_PART_FORMAT, (u64)&tf) == OLIVE_ERR_ACCESS &&
        sys_storage_ctl(INIT_CAP_SYSINFO, OLIVE_STOR_OP_PART_DELETE, (u64)&te) == OLIVE_ERR_ACCESS &&
        sys_storage_ctl(INIT_CAP_SYSINFO, OLIVE_STOR_OP_PART_FORMAT, (u64)&tef) == OLIVE_ERR_ACCESS &&
        sys_storage_ctl(INIT_CAP_SYSINFO, OLIVE_STOR_OP_INIT_GPT, (u64)&ti) == OLIVE_ERR_ACCESS &&
        sys_storage_ctl(INIT_CAP_SYSINFO, OLIVE_STOR_OP_WRITE, (u64)&bw1) == OLIVE_ERR_ACCESS &&
        sys_storage_ctl(INIT_CAP_SYSINFO, OLIVE_STOR_OP_WRITE, (u64)&bw2) == OLIVE_ERR_ACCESS) {
        u_print("[STORGUARD] PASS: disposable guard checks refused safely\n");
    } else {
        u_print("[STORGUARD] FAIL: guard breach detected\n");
    }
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
    case ACT_SUSPEND:
        if (meta->needs_sysinfo) {
            (void)wm_suspend(act->val > 0 ? (u32)act->val : 0U, 0U, NULL);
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
    case ACT_STOR_TEST:
        if (meta->needs_sysinfo) {
            u32 dev_id = (u32)(act->val & 0xFF);
            u32 mode = (u32)(act->val & 0xF00);
            if (mode == 0x100) run_stortest_repair_upgrade_disposable(dev_id, false);
            else if (mode == 0x200) run_stortest_repair_upgrade_disposable(dev_id, true);
            else if (mode == 0x300) run_stortest_flush_poweroff_disposable(dev_id);
            else if (mode == 0x400) run_stortest_killio_disposable(dev_id);
            else if (mode == 0x500) run_stortest_filldisk_disposable(dev_id, false);
            else if (mode == 0x600) run_stortest_filldisk_disposable(dev_id, true);
            else run_stortest_disposable(dev_id);
        }
        break;
    case ACT_STOR_GUARD_TEST:
        if (meta->needs_sysinfo) {
            run_storguard_disposable((u32)(act->val & 0xFF), (act->val & 0x100) != 0);
        }
        break;
    case ACT_KILL_APP:
        if (meta->needs_sysinfo && act->val >= 0 && act->val < APP_COUNT) {
            wm_close_app((AppId)act->val);
        }
        break;
    case ACT_RESTART_APP:
        if ((meta->needs_sysinfo || act->val == (i32)id) && act->val >= 0 && act->val < APP_COUNT) {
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
        if (meta->needs_sysinfo) {
            wm_set_brightness((u32)act->val);
        }
        break;
    case ACT_SET_NIGHT_LIGHT:
        wm_set_night_light((u32)(act->val < 0 ? 0 : act->val));
        break;
    case ACT_SET_GPU_OPT:
        wm_set_gpu_opt((u32)act->val);
        break;
    case ACT_SET_TIMEZONE:
        if (id == APP_CLOCK || meta->needs_sysinfo) {
            (void)wm_set_timezone(act->text);
        }
        break;
    case ACT_SET_WALL_TIME:
        if (id == APP_CLOCK || meta->needs_sysinfo) {
            u64 ep = 0;
            bool ok = (act->text[0] != 0);
            for (usize k = 0; act->text[k]; k++) {
                if (act->text[k] < '0' || act->text[k] > '9') { ok = false; break; }
                ep = ep * 10ULL + (u64)(act->text[k] - '0');
            }
            if (ok) (void)wm_set_wall_time(ep);
        }
        break;
    default:
        break;
    }
}

void host_poll_all(u64 now_ns) {
    host_drain_async_replies();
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
                    if ((rq.op == RPC_NET_FETCH || rq.op == RPC_SSH_OPEN ||
                         rq.op == RPC_SSH_IO || rq.op == RPC_SSH_KEYGEN) &&
                        msg.cap_count >= 1 && msg.caps[0]) {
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
    host_drain_async_replies();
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
