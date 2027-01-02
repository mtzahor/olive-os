#include "app_sdk.h"
#include "../lib/acpi_user.h"

OliveAppShm *g_shm = NULL;
u32 *g_px = NULL;
i32  g_w = 0;
i32  g_h = 0;
i32  g_stride = 0;
ThemeId g_theme_id = THEME_OBSIDIAN;
const Theme *g_th = &g_themes[THEME_OBSIDIAN];
u32  g_want_tick_ms = 0;

static const AppCallbacks *g_cb = NULL;
static bool g_dirty = true;
static ARect g_dirty_r = { 0, 0, 0, 0 };
static u64 g_shm_va = 0;
static usize g_shm_bytes = 0;
static u32 g_bb_vmo = 0;
static u64 g_bb_va = 0;
static usize g_bb_bytes = 0;

NORETURN void app_clean_exit(i32 code) {
    if (g_cb && g_cb->on_close) g_cb->on_close();
    if (g_bb_va && g_bb_bytes) {
        sys_vmo_unmap(g_bb_va, g_bb_bytes);
        g_bb_va = 0;
    }
    if (g_bb_vmo) {
        sys_cap_close(g_bb_vmo);
        g_bb_vmo = 0;
    }
    if (g_shm_va && g_shm_bytes) {
        sys_vmo_unmap(g_shm_va, g_shm_bytes);
        g_shm_va = 0;
    }
    sys_cap_close(APP_CAP_SURFACE);
    sys_cap_close(APP_CAP_WM_CHAN);
    sys_exit((i64)code);
}

static void ev_push(const OliveMsg *m);

bool app_poll_wm_while_busy(bool *out_ctrl_c) {
    if (out_ctrl_c) *out_ctrl_c = false;
    OliveMsg m;
    for (int iter = 0; iter < 16; iter++) {
        i64 rc = sys_chan_try_recv(APP_CAP_WM_CHAN, &m);
        if (rc == OLIVE_ERR_AGAIN) return false;
        if (rc == OLIVE_ERR_CLOSED || rc < 0) return true;
        if (m.tag == WM_EV_CLOSE) {
            for (u32 ci = 0; ci < m.cap_count && ci < OLIVE_MSG_MAX_CAPS; ci++) {
                if (m.caps[ci]) sys_cap_close(m.caps[ci]);
            }
            return true;
        }
        if (m.tag == WM_EV_KEY && m.data_len >= sizeof(WmKeyPayload)) {
            WmKeyPayload kp;
            a_memcpy(&kp, m.data, sizeof(kp));
            if (kp.key == 3 || ((kp.mods & OLIVE_MOD_CTRL) && (kp.key == 'c' || kp.key == 'C'))) {
                if (out_ctrl_c) *out_ctrl_c = true;
                for (u32 ci = 0; ci < m.cap_count && ci < OLIVE_MSG_MAX_CAPS; ci++) {
                    if (m.caps[ci]) sys_cap_close(m.caps[ci]);
                }
                continue;
            }
        }
        if (m.tag == WM_EV_TICK) {
            for (u32 ci = 0; ci < m.cap_count && ci < OLIVE_MSG_MAX_CAPS; ci++) {
                if (m.caps[ci]) sys_cap_close(m.caps[ci]);
            }
            continue;
        }
        if (m.cap_count > 0) {
            for (u32 ci = 0; ci < m.cap_count && ci < OLIVE_MSG_MAX_CAPS; ci++) {
                if (m.caps[ci]) sys_cap_close(m.caps[ci]);
            }
            m.cap_count = 0;
        }
        ev_push(&m);
    }
    return false;
}

/* Local queue for WM events arriving while awaiting a synchronous RPC reply */
#define EV_Q_CAP 32
static OliveMsg g_ev_q[EV_Q_CAP];
static u32 g_ev_head = 0, g_ev_tail = 0, g_ev_cnt = 0;

static void ev_push(const OliveMsg *m) {
    if (g_ev_cnt >= EV_Q_CAP) return;
    g_ev_q[g_ev_tail] = *m;
    g_ev_tail = (g_ev_tail + 1) % EV_Q_CAP;
    g_ev_cnt++;
}

static bool ev_pop(OliveMsg *out) {
    if (g_ev_cnt == 0) return false;
    *out = g_ev_q[g_ev_head];
    g_ev_head = (g_ev_head + 1) % EV_Q_CAP;
    g_ev_cnt--;
    return true;
}

static i64 send_wm_msg(u64 tag, const void *payload, usize len, u32 cap0) {
    OliveMsg m;
    a_memset(&m, 0, sizeof(m));
    m.tag = tag;
    if (len > OLIVE_MSG_MAX_DATA) len = OLIVE_MSG_MAX_DATA;
    m.data_len = (u32)len;
    if (len > 0 && payload) a_memcpy(m.data, payload, len);
    if (cap0) { m.cap_count = 1; m.caps[0] = cap0; }
    i64 rc = OLIVE_ERR_FULL;
    for (int tries = 0; tries < 200; tries++) {
        rc = sys_chan_send(APP_CAP_WM_CHAN, &m);
        if (rc != OLIVE_ERR_FULL) break;
        sys_sleep_ms(1);
    }
    return rc;
}

void app_commit_rect(i32 x, i32 y, i32 w, i32 h) {
    AppCommitPayload cp = { .x = x, .y = y, .w = w, .h = h, .want_tick_ms = g_want_tick_ms };
    send_wm_msg(APP_MSG_COMMIT, &cp, sizeof(cp), 0);
}

void app_commit(void) {
    app_commit_rect(0, 0, g_w, g_h);
}

void app_request_redraw(void) { g_dirty = true; }
void app_set_tick(u32 interval_ms) { g_want_tick_ms = interval_ms; }

void app_toast(const char *msg) {
    usize n = u_strlen(msg);
    if (n > 63) n = 63;
    send_wm_msg(APP_MSG_TOAST, msg, n, 0);
}

void app_open_app(AppId id, const char *open_name) {
    AppOpenPayload op;
    a_memset(&op, 0, sizeof(op));
    op.app_id = (u32)id;
    if (open_name) a_strcpy(op.open_name, open_name, sizeof(op.open_name));
    send_wm_msg(APP_MSG_OPEN_APP, &op, sizeof(op), 0);
}

void app_send_action(u32 action, i32 val, const char *text) {
    AppActionPayload ap;
    a_memset(&ap, 0, sizeof(ap));
    ap.action = action;
    ap.val = val;
    if (text) a_strcpy(ap.text, text, sizeof(ap.text));
    send_wm_msg(APP_MSG_ACTION, &ap, sizeof(ap), 0);
}

static bool rpc_call_raw(u32 op, const void *arg_bytes, usize arg_len, u32 len, u32 mode, u32 cap0, WmRpcRepPayload *rep) {
    AppRpcReqPayload req;
    a_memset(&req, 0, sizeof(req));
    req.op = op;
    req.len = len;
    req.mode = mode;
    if (arg_bytes && arg_len > 0) {
        if (arg_len > sizeof(req.arg)) arg_len = sizeof(req.arg);
        a_memcpy(req.arg, arg_bytes, arg_len);
    }
    if (send_wm_msg(APP_MSG_RPC_REQ, &req, sizeof(req), cap0) != OLIVE_OK) return false;

    for (;;) {
        OliveMsg m;
        if (sys_chan_recv(APP_CAP_WM_CHAN, &m) != OLIVE_OK) return false;
        if (m.tag == WM_EV_RPC_REP && m.data_len >= sizeof(WmRpcRepPayload)) {
            a_memcpy(rep, m.data, sizeof(WmRpcRepPayload));
            return true;
        }
        if (m.tag == WM_EV_CLOSE) app_clean_exit(0);
        if (m.tag == WM_EV_TICK) {
            for (u32 ci = 0; ci < m.cap_count && ci < OLIVE_MSG_MAX_CAPS; ci++) {
                if (m.caps[ci]) sys_cap_close(m.caps[ci]);
            }
            continue;
        }
        if (m.tag == WM_EV_MOUSE && m.data_len >= sizeof(WmMousePayload)) {
            WmMousePayload mp;
            a_memcpy(&mp, m.data, sizeof(mp));
            if (mp.evt_type == OLIVE_EVT_MOUSE_MOVE) {
                for (u32 ci = 0; ci < m.cap_count && ci < OLIVE_MSG_MAX_CAPS; ci++) {
                    if (m.caps[ci]) sys_cap_close(m.caps[ci]);
                }
                continue;
            }
        }
        ev_push(&m);
    }
}

static bool rpc_call_mode(u32 op, const char *arg, u32 len, u32 mode, u32 cap0, WmRpcRepPayload *rep) {
    char tmp[sizeof(((AppRpcReqPayload *)0)->arg)];
    a_memset(tmp, 0, sizeof(tmp));
    if (arg) a_strcpy(tmp, arg, sizeof(tmp));
    return rpc_call_raw(op, arg ? tmp : NULL, arg ? sizeof(tmp) : 0, len, mode, cap0, rep);
}

static bool rpc_call(u32 op, const char *arg, u32 len, u32 cap0, WmRpcRepPayload *rep) {
    return rpc_call_mode(op, arg, len, 0, cap0, rep);
}

i32 rpc_fs_list(char names[][24], u32 sizes[], i32 max_files) {
    WmRpcRepPayload rep;
    if (!rpc_call(RPC_FS_LIST, NULL, 0, 0, &rep) || rep.status != OLIVE_OK) return -1;
    i32 cnt = (i32)rep.v0;
    if (cnt > max_files) cnt = max_files;
    usize pos = 0;
    i32 decoded = 0;
    for (i32 i = 0; i < cnt && pos + 28 <= rep.len; i++) {
        a_memcpy(names[i], g_shm->rpc_buf + pos, 24);
        names[i][23] = 0;
        pos += 24;
        u32 sz = 0;
        a_memcpy(&sz, g_shm->rpc_buf + pos, 4);
        sizes[i] = sz;
        pos += 4;
        decoded++;
    }
    return decoded;
}

i32 rpc_fs_list_ex(RamfsEntry *out, i32 max_entries) {
    WmRpcRepPayload rep;
    if (!out || max_entries <= 0) return -1;
    if (!rpc_call(RPC_FS_LIST_EX, NULL, 0, 0, &rep) || rep.status != OLIVE_OK) return -1;
    i32 cnt = (i32)rep.v0;
    if (cnt > max_entries) cnt = max_entries;
    usize bytes = (usize)cnt * sizeof(RamfsEntry);
    if (bytes > rep.len) cnt = (i32)(rep.len / sizeof(RamfsEntry));
    if (cnt > 0) a_memcpy(out, g_shm->rpc_buf, (usize)cnt * sizeof(RamfsEntry));
    return cnt;
}

i64 rpc_fs_read(const char *name, char *out, usize cap) {
    WmRpcRepPayload rep;
    if (!rpc_call(RPC_FS_READ, name, 0, 0, &rep)) return -1;
    if (rep.status != OLIVE_OK) return rep.status < 0 ? rep.status : -1;
    usize n = rep.len;
    if (n >= cap) n = cap - 1;
    a_memcpy(out, g_shm->rpc_buf, n);
    out[n] = 0;
    return (i64)n;
}

i64 rpc_fs_write(const char *name, const char *data, usize len) {
    if (len > OLIVE_RPC_BUF_SZ) len = OLIVE_RPC_BUF_SZ;
    if (len > 0) a_memcpy(g_shm->rpc_buf, data, len);
    g_shm->rpc_len = (u32)len;
    WmRpcRepPayload rep;
    if (!rpc_call(RPC_FS_WRITE, name, (u32)len, 0, &rep)) return -1;
    return rep.status;
}

i64 rpc_fs_write_mode(const char *name, const char *data, usize len, u16 mode) {
    if (len > OLIVE_RPC_BUF_SZ) len = OLIVE_RPC_BUF_SZ;
    if (len > 0) a_memcpy(g_shm->rpc_buf, data, len);
    g_shm->rpc_len = (u32)len;
    WmRpcRepPayload rep;
    bool ok = rpc_call_mode(RPC_FS_WRITE_MODE, name, (u32)len, (u32)(mode & 07777U), 0, &rep);
    if ((mode & 0077U) == 0) {
        volatile u8 *vp = (volatile u8 *)g_shm->rpc_buf;
        for (usize zi = 0; zi < len; zi++) vp[zi] = 0;
    }
    if (!ok) return -1;
    return rep.status;
}

i64 rpc_fs_remove(const char *name) {
    WmRpcRepPayload rep;
    if (!rpc_call(RPC_FS_REMOVE, name, 0, 0, &rep)) return -1;
    return rep.status;
}

i64 rpc_fs_mkdir(const char *name) {
    WmRpcRepPayload rep;
    if (!rpc_call(RPC_FS_MKDIR, name, 0, 0, &rep)) return -1;
    return rep.status;
}

i64 rpc_fs_chmod(const char *name, u16 mode) {
    WmRpcRepPayload rep;
    if (!rpc_call(RPC_FS_CHMOD, name, (u32)mode, 0, &rep)) return -1;
    return rep.status;
}

bool rpc_net_status(OliveNetStatus *out) {
    WmRpcRepPayload rep;
    if (!rpc_call(RPC_NET_STATUS, NULL, 0, 0, &rep) || rep.status != OLIVE_OK) return false;
    if (out) a_memcpy(out, g_shm->rpc_buf, sizeof(OliveNetStatus));
    return true;
}

bool rpc_net_ping(const char *host, u32 *out_ip, u32 *out_rtt_ms, char *err, usize err_cap) {
    WmRpcRepPayload rep;
    if (!rpc_call(RPC_NET_PING, host, 0, 0, &rep)) return false;
    if (rep.status != OLIVE_OK) {
        if (err && err_cap) a_strcpy(err, rep.err[0] ? rep.err : "ping failed", err_cap);
        return false;
    }
    if (out_ip) *out_ip = rep.v0;
    if (out_rtt_ms) *out_rtt_ms = rep.v1;
    return true;
}

bool rpc_net_dns(const char *host, u32 *out_ip) {
    WmRpcRepPayload rep;
    if (!rpc_call(RPC_NET_DNS, host, 0, 0, &rep) || rep.status != OLIVE_OK) return false;
    if (out_ip) *out_ip = rep.v0;
    return true;
}

bool rpc_net_dhcp(OliveNetStatus *out, char *err, usize err_cap) {
    WmRpcRepPayload rep;
    if (!rpc_call(RPC_NET_DHCP, NULL, 0, 0, &rep)) return false;
    if (rep.status != OLIVE_OK) {
        if (err && err_cap) a_strcpy(err, rep.err[0] ? rep.err : "DHCP failed", err_cap);
        return false;
    }
    if (out) a_memcpy(out, g_shm->rpc_buf, sizeof(OliveNetStatus));
    return true;
}

bool rpc_net_fetch_vmo(const char *url, u32 vmo_cap, OliveHttpResp *resp_va) {
    if (!vmo_cap || !resp_va) return false;
    a_memset(resp_va, 0, sizeof(OliveHttpResp));
    a_strcpy(resp_va->final_url, url, sizeof(resp_va->final_url));
    WmRpcRepPayload rep;
    if (!rpc_call(RPC_NET_FETCH, NULL, 0, vmo_cap, &rep)) return false;
    return rep.status == OLIVE_OK;
}

bool rpc_net_fetch_ex_vmo(u32 vmo_cap, OliveHttpResp *resp_va) {
    if (!vmo_cap || !resp_va) return false;
    WmRpcRepPayload rep;
    if (!rpc_call(RPC_NET_FETCH, NULL, 0, vmo_cap, &rep)) return false;
    return rep.status == OLIVE_OK;
}

bool rpc_ssh_open_vmo(u32 vmo_cap) {
    if (!vmo_cap) return false;
    WmRpcRepPayload rep;
    if (!rpc_call(RPC_SSH_OPEN, NULL, 0, vmo_cap, &rep)) return false;
    return rep.status == OLIVE_OK;
}

bool rpc_ssh_io_vmo(u32 vmo_cap) {
    if (!vmo_cap) return false;
    WmRpcRepPayload rep;
    if (!rpc_call(RPC_SSH_IO, NULL, 0, vmo_cap, &rep)) return false;
    return rep.status == OLIVE_OK;
}

bool rpc_ssh_close(u32 sid) {
    WmRpcRepPayload rep;
    if (!rpc_call(RPC_SSH_CLOSE, NULL, sid, 0, &rep)) return false;
    return rep.status == OLIVE_OK;
}

bool rpc_ssh_keygen_vmo(u32 vmo_cap) {
    if (!vmo_cap) return false;
    WmRpcRepPayload rep;
    if (!rpc_call(RPC_SSH_KEYGEN, NULL, 0, vmo_cap, &rep)) return false;
    return rep.status == OLIVE_OK;
}

i64 rpc_wifi_ctl(OliveWifiCtl *ctl) {
    a_memcpy(g_shm->rpc_buf, ctl, sizeof(OliveWifiCtl));
    g_shm->rpc_len = sizeof(OliveWifiCtl);
    WmRpcRepPayload rep;
    bool ok = rpc_call(RPC_WIFI_CTL, NULL, sizeof(OliveWifiCtl), 0, &rep);
    if (ok) a_memcpy(ctl, g_shm->rpc_buf, sizeof(OliveWifiCtl));
    volatile u8 *vp = (volatile u8 *)g_shm->rpc_buf;
    for (usize zi = 0; zi < sizeof(OliveWifiCtl); zi++) vp[zi] = 0;
    if (!ok) return OLIVE_ERR_CLOSED;
    return rep.status;
}

i64 rpc_audio_ctl(u32 op, u64 arg1, u64 arg2) {
    AppAudioCtlReq req = { .op = op, .pad = 0, .arg1 = arg1, .arg2 = arg2 };
    a_memcpy(g_shm->rpc_buf, &req, sizeof(req));
    g_shm->rpc_len = sizeof(req);
    WmRpcRepPayload rep;
    if (!rpc_call(RPC_AUDIO_CTL, NULL, sizeof(req), 0, &rep)) return OLIVE_ERR_CLOSED;
    return rep.status;
}

i64 rpc_stor_write(u32 vol_id, const char *path, u32 offset, const void *data, u32 len, u32 flags) {
    if (!path) return OLIVE_ERR_INVAL;
    const u32 max_chunk = 8192U;
    const u8 *p = (const u8 *)data;
    u32 done = 0;
    do {
        u32 chunk = (len > done) ? (len - done) : 0U;
        if (chunk > max_chunk) chunk = max_chunk;
        AppStorWriteHdr wh;
        a_memset(&wh, 0, sizeof(wh));
        wh.vol_id = vol_id;
        wh.offset = offset + done;
        wh.len = chunk;
        wh.flags = (done == 0) ? flags : 0U;
        a_strcpy(wh.path, path, sizeof(wh.path));
        a_memcpy(g_shm->rpc_buf, &wh, sizeof(wh));
        if (chunk > 0 && p) a_memcpy(g_shm->rpc_buf + sizeof(wh), p + done, chunk);
        g_shm->rpc_len = (u32)(sizeof(wh) + chunk);
        WmRpcRepPayload rep;
        if (!rpc_call(RPC_STOR_WRITE, NULL, (u32)(sizeof(wh) + chunk), 0, &rep)) return OLIVE_ERR_CLOSED;
        if (rep.status < 0) return rep.status;
        done += chunk;
    } while (done < len);
    return (i64)done;
}

i64 rpc_stor_mkdir(u32 vol_id, const char *path) {
    OliveStorPathReq req; a_memset(&req, 0, sizeof(req));
    req.vol_id = vol_id; a_strcpy(req.path, path, sizeof(req.path));
    a_memcpy(g_shm->rpc_buf, &req, sizeof(req)); g_shm->rpc_len = sizeof(req);
    WmRpcRepPayload rep;
    if (!rpc_call(RPC_STOR_MKDIR, NULL, sizeof(req), 0, &rep)) return OLIVE_ERR_CLOSED;
    return rep.status;
}

i64 rpc_stor_unlink(u32 vol_id, const char *path) {
    OliveStorPathReq req; a_memset(&req, 0, sizeof(req));
    req.vol_id = vol_id; a_strcpy(req.path, path, sizeof(req.path));
    a_memcpy(g_shm->rpc_buf, &req, sizeof(req)); g_shm->rpc_len = sizeof(req);
    WmRpcRepPayload rep;
    if (!rpc_call(RPC_STOR_UNLINK, NULL, sizeof(req), 0, &rep)) return OLIVE_ERR_CLOSED;
    return rep.status;
}

i64 rpc_stor_rename(u32 vol_id, const char *old_path, const char *new_path) {
    OliveStorRenameReq req; a_memset(&req, 0, sizeof(req));
    req.vol_id = vol_id;
    a_strcpy(req.old_path, old_path, sizeof(req.old_path));
    a_strcpy(req.new_path, new_path, sizeof(req.new_path));
    a_memcpy(g_shm->rpc_buf, &req, sizeof(req)); g_shm->rpc_len = sizeof(req);
    WmRpcRepPayload rep;
    if (!rpc_call(RPC_STOR_RENAME, NULL, sizeof(req), 0, &rep)) return OLIVE_ERR_CLOSED;
    return rep.status;
}

i64 rpc_stor_sync(u32 vol_id, u32 dev_id) {
    OliveStorSyncReq req = { .vol_id = vol_id, .dev_id = dev_id };
    a_memcpy(g_shm->rpc_buf, &req, sizeof(req)); g_shm->rpc_len = sizeof(req);
    WmRpcRepPayload rep;
    if (!rpc_call(RPC_STOR_SYNC, NULL, sizeof(req), 0, &rep)) return OLIVE_ERR_CLOSED;
    return rep.status;
}

i64 rpc_stor_part_create(const OlivePartCreateReq *req) {
    a_memcpy(g_shm->rpc_buf, req, sizeof(*req)); g_shm->rpc_len = sizeof(*req);
    WmRpcRepPayload rep;
    if (!rpc_call(RPC_STOR_PART_CREATE, NULL, sizeof(*req), 0, &rep)) return OLIVE_ERR_CLOSED;
    return rep.status;
}

i64 rpc_stor_part_delete(u32 dev_id, u32 part_idx) {
    OlivePartTargetReq req = { .dev_id = dev_id, .part_idx = part_idx };
    a_memcpy(g_shm->rpc_buf, &req, sizeof(req)); g_shm->rpc_len = sizeof(req);
    WmRpcRepPayload rep;
    if (!rpc_call(RPC_STOR_PART_DELETE, NULL, sizeof(req), 0, &rep)) return OLIVE_ERR_CLOSED;
    return rep.status;
}

i64 rpc_stor_part_format(const OlivePartFormatReq *req) {
    a_memcpy(g_shm->rpc_buf, req, sizeof(*req)); g_shm->rpc_len = sizeof(*req);
    WmRpcRepPayload rep;
    if (!rpc_call(RPC_STOR_PART_FORMAT, NULL, sizeof(*req), 0, &rep)) return OLIVE_ERR_CLOSED;
    return rep.status;
}

i64 rpc_time_set_tz(const char *tz_spec) {
    if (!tz_spec || !tz_spec[0]) return OLIVE_ERR_INVAL;
    WmRpcRepPayload rep;
    if (!rpc_call(RPC_TIME_SET_TZ, tz_spec, 0, 0, &rep)) return OLIVE_ERR_CLOSED;
    return rep.status;
}

i64 rpc_time_set_wall(u64 unix_sec) {
    char buf[32];
    usize n = a_fmt_u64(buf, sizeof(buf), unix_sec);
    buf[n] = 0;
    WmRpcRepPayload rep;
    if (!rpc_call(RPC_TIME_SET_WALL, buf, 0, 0, &rep)) return OLIVE_ERR_CLOSED;
    return rep.status;
}

static void rpc_scrub_buf(usize n) {
    if (n > OLIVE_RPC_BUF_SZ) n = OLIVE_RPC_BUF_SZ;
    volatile u8 *vp = (volatile u8 *)g_shm->rpc_buf;
    for (usize i = 0; i < n; i++) vp[i] = 0;
}

i64 rpc_clip_set(const char *data, usize len, const char *mime, u32 flags) {
    if (!g_shm || !data || len == 0) return OLIVE_ERR_INVAL;
    if (len > OLIVE_CLIP_MAX_DATA) len = OLIVE_CLIP_MAX_DATA;
    if (len > OLIVE_RPC_BUF_SZ) len = OLIVE_RPC_BUF_SZ;
    a_memcpy(g_shm->rpc_buf, data, len);
    g_shm->rpc_len = (u32)len;
    WmRpcRepPayload rep;
    bool ok = rpc_call_mode(RPC_CLIP_SET, (mime && mime[0]) ? mime : "text/plain", (u32)len, flags, 0, &rep);
    if (flags & OLIVE_CLIP_FLAG_SENSITIVE) rpc_scrub_buf(len);
    if (!ok) return OLIVE_ERR_CLOSED;
    return rep.status;
}

i64 rpc_clip_get_idx(u32 idx, char *out, usize cap, char *mime_out, usize mime_cap, u32 *out_flags, u32 *out_seq) {
    if (!g_shm) return OLIVE_ERR_CLOSED;
    WmRpcRepPayload rep;
    if (!rpc_call_mode(RPC_CLIP_GET, NULL, idx, 0, 0, &rep)) return OLIVE_ERR_CLOSED;
    if (rep.status != OLIVE_OK) return rep.status;
    usize n = rep.len;
    if (n > OLIVE_RPC_BUF_SZ) n = OLIVE_RPC_BUF_SZ;
    if (mime_out && mime_cap > 0) a_strcpy(mime_out, rep.err, mime_cap);
    if (out_flags) *out_flags = rep.v1;
    if (out_seq) *out_seq = rep.v0;
    usize ret = n;
    if (out && cap > 0) {
        usize copy = n < (cap - 1) ? n : (cap - 1);
        if (copy > 0) a_memcpy(out, g_shm->rpc_buf, copy);
        out[copy] = 0;
        ret = copy;
    }
    if (rep.v1 & OLIVE_CLIP_FLAG_SENSITIVE) rpc_scrub_buf(n);
    return (i64)ret;
}

i64 rpc_clip_get(char *out, usize cap, char *mime_out, usize mime_cap, u32 *out_flags, u32 *out_seq) {
    return rpc_clip_get_idx(0U, out, cap, mime_out, mime_cap, out_flags, out_seq);
}

i64 rpc_clip_clear(bool all_history) {
    WmRpcRepPayload rep;
    if (!rpc_call_mode(RPC_CLIP_CLEAR, NULL, 0, all_history ? 1U : 0U, 0, &rep)) return OLIVE_ERR_CLOSED;
    return rep.status;
}

i32 rpc_clip_list(OliveClipMeta *out, i32 max_items) {
    if (!g_shm || !out || max_items <= 0) return -1;
    WmRpcRepPayload rep;
    if (!rpc_call(RPC_CLIP_LIST, NULL, 0, 0, &rep) || rep.status != OLIVE_OK) return rep.status < 0 ? rep.status : -1;
    i32 cnt = (i32)rep.v0;
    if (cnt > max_items) cnt = max_items;
    usize bytes = (usize)cnt * sizeof(OliveClipMeta);
    if (bytes > rep.len) cnt = (i32)(rep.len / sizeof(OliveClipMeta));
    if (cnt > 0) a_memcpy(out, g_shm->rpc_buf, (usize)cnt * sizeof(OliveClipMeta));
    return cnt;
}

i64 rpc_clip_select(u32 idx, u32 action) {
    WmRpcRepPayload rep;
    if (!rpc_call_mode(RPC_CLIP_SELECT, NULL, idx, action, 0, &rep)) return OLIVE_ERR_CLOSED;
    return rep.status;
}

bool rpc_clip_info(u32 *out_seq, u32 *out_count, u32 *out_len) {
    WmRpcRepPayload rep;
    if (!rpc_call(RPC_CLIP_INFO, NULL, 0, 0, &rep) || rep.status != OLIVE_OK) return false;
    if (out_seq) *out_seq = rep.v0;
    if (out_count) *out_count = rep.v1;
    if (out_len) *out_len = rep.len;
    return true;
}

static i64 rpc_pm_ctl_raw(u32 sub, u32 arg0, u32 arg1, WmRpcRepPayload *rep) {
    u8 pack[4];
    pack[0] = (u8)(arg1 & 0xFFU);
    pack[1] = (u8)((arg1 >> 8) & 0xFFU);
    pack[2] = (u8)((arg1 >> 16) & 0xFFU);
    pack[3] = (u8)((arg1 >> 24) & 0xFFU);
    if (!rpc_call_raw(RPC_PM_CTL, pack, sizeof(pack), arg0, sub, 0, rep)) return OLIVE_ERR_CLOSED;
    return rep->status;
}

i64 rpc_pm_suspend(u32 wake_after_ms, u32 flags, OlivePmResult *out) {
    WmRpcRepPayload rep;
    i64 rc = rpc_pm_ctl_raw(0U, wake_after_ms, flags, &rep);
    if (rc == OLIVE_OK && out && rep.len >= sizeof(*out)) {
        a_memcpy(out, g_shm->rpc_buf, sizeof(*out));
    }
    return rc;
}

i64 rpc_pm_set_lid_cfg(u32 policy, u32 sim_mode) {
    WmRpcRepPayload rep;
    return rpc_pm_ctl_raw(1U, policy, sim_mode, &rep);
}

i64 rpc_pm_display_blank(bool blank) {
    WmRpcRepPayload rep;
    return rpc_pm_ctl_raw(2U, blank ? 1U : 0U, 0U, &rep);
}

i64 rpc_stor_init_gpt(const OliveInitGptReq *req) {
    a_memcpy(g_shm->rpc_buf, req, sizeof(*req)); g_shm->rpc_len = sizeof(*req);
    WmRpcRepPayload rep;
    if (!rpc_call(RPC_STOR_INIT_GPT, NULL, sizeof(*req), 0, &rep)) return OLIVE_ERR_CLOSED;
    return rep.status;
}

i64 rpc_stor_rescan(u32 dev_id) {
    OlivePartTargetReq req = { .dev_id = dev_id, .part_idx = 0 };
    a_memcpy(g_shm->rpc_buf, &req, sizeof(req)); g_shm->rpc_len = sizeof(req);
    WmRpcRepPayload rep;
    if (!rpc_call(RPC_STOR_RESCAN, NULL, sizeof(req), 0, &rep)) return OLIVE_ERR_CLOSED;
    return rep.status;
}

i64 rpc_stor_install_mod_ex(u32 vol_id, u32 mod_idx, const char *dst_path, u32 *out_bytes, bool *out_unchanged, char *err, usize err_cap) {
    AppStorInstallModReq req; a_memset(&req, 0, sizeof(req));
    req.vol_id = vol_id; req.mod_idx = mod_idx;
    a_strcpy(req.dst_path, dst_path, sizeof(req.dst_path));
    a_memcpy(g_shm->rpc_buf, &req, sizeof(req)); g_shm->rpc_len = sizeof(req);
    WmRpcRepPayload rep;
    if (!rpc_call(RPC_STOR_INSTALL_MOD, NULL, sizeof(req), 0, &rep)) return OLIVE_ERR_CLOSED;
    if (out_bytes) *out_bytes = rep.v0;
    if (out_unchanged) *out_unchanged = (rep.v1 != 0U);
    if (rep.status != OLIVE_OK && err && err_cap) a_strcpy(err, rep.err[0] ? rep.err : "install failed", err_cap);
    return rep.status;
}

i64 rpc_stor_install_mod(u32 vol_id, u32 mod_idx, const char *dst_path, u32 *out_bytes, char *err, usize err_cap) {
    return rpc_stor_install_mod_ex(vol_id, mod_idx, dst_path, out_bytes, NULL, err, err_cap);
}

static void dispatch_wm_msg(const OliveMsg *m) {
    switch (m->tag) {
    case WM_EV_INIT:
    case WM_EV_RESIZE:
        if (m->data_len >= sizeof(WmInitPayload)) {
            WmInitPayload ip;
            a_memcpy(&ip, m->data, sizeof(ip));
            g_w = (i32)ip.w;
            g_h = (i32)ip.h;
            if (ip.theme_id < THEME_COUNT) {
                g_theme_id = (ThemeId)ip.theme_id;
                g_th = &g_themes[g_theme_id];
            }
            g_dirty = true;
        }
        break;
    case WM_EV_THEME:
        if (m->data_len >= sizeof(WmThemePayload)) {
            WmThemePayload tp;
            a_memcpy(&tp, m->data, sizeof(tp));
            if (tp.theme_id < THEME_COUNT) {
                g_theme_id = (ThemeId)tp.theme_id;
                g_th = &g_themes[g_theme_id];
                if (g_cb->on_theme) g_cb->on_theme(g_theme_id);
                g_dirty = true;
            }
        }
        break;
    case WM_EV_KEY:
        if (m->data_len >= sizeof(WmKeyPayload) && g_cb->on_key) {
            WmKeyPayload kp;
            a_memcpy(&kp, m->data, sizeof(kp));
            g_cb->on_key(kp.key, kp.mods);
            g_dirty = true;
        }
        break;
    case WM_EV_MOUSE:
        if (m->data_len >= sizeof(WmMousePayload) && g_cb->on_mouse) {
            WmMousePayload mp;
            a_memcpy(&mp, m->data, sizeof(mp));
            g_cb->on_mouse(mp.x, mp.y, mp.dx, mp.dy, mp.buttons, mp.evt_type, mp.btn_code, mp.pressed != 0);
            g_dirty = true;
        }
        break;
    case WM_EV_SCROLL:
        if (m->data_len >= sizeof(WmScrollPayload) && g_cb->on_scroll) {
            WmScrollPayload sp;
            a_memcpy(&sp, m->data, sizeof(sp));
            g_cb->on_scroll(sp.dy);
            g_dirty = true;
        }
        break;
    case WM_EV_TICK:
        if (m->data_len >= sizeof(WmTickPayload) && g_cb->on_tick) {
            WmTickPayload tp;
            a_memcpy(&tp, m->data, sizeof(tp));
            g_cb->on_tick(tp.now_ns);
        }
        break;
    case WM_EV_OPEN_FILE:
        if (g_cb->on_open_file) {
            g_cb->on_open_file(g_shm->open_arg, g_shm->open_content, g_shm->open_content_len);
            g_dirty = true;
        }
        break;
    case WM_EV_FOCUS:
        g_dirty = true;
        break;
    case WM_EV_CLOSE:
        app_clean_exit(0);
    default:
        break;
    }
}

static const AppCallbacks *lookup_cb(u64 app_id) {
    switch ((AppId)app_id) {
    case APP_TERMINAL:   return app_terminal_cb();
    case APP_MONITOR:    return app_monitor_cb();
    case APP_FILES:      return app_files_cb();
    case APP_NOTES:      return app_notes_cb();
    case APP_CALC:       return app_calc_cb();
    case APP_BROWSER:    return app_browser_cb();
    case APP_APPEARANCE: return app_appearance_cb();
    case APP_CLOCK:      return app_clock_cb();
    case APP_PAINT:      return app_paint_cb();
    case APP_CALENDAR:   return app_calendar_cb();
    case APP_CONVERTER:  return app_converter_cb();
    case APP_2048:       return app_2048_cb();
    case APP_MINES:      return app_mines_cb();
    case APP_SNAKE:      return app_snake_cb();
        case APP_CRASHLAB:   return app_crashlab_cb();
    case APP_BENCH3D:    return app_bench3d_cb();
    case APP_WIFI:       return app_wifi_cb();
    case APP_INSTALLER:  return app_installer_cb();
    default:             return NULL;
    }
}

static void mask_bottom_corners(u32 *px, i32 w, i32 h, i32 stride) {
    if (w < 32 || h < 16) return;
    const i32 rad = 15;
    const float fr = 15.0f;
    for (i32 py = h - rad - 1; py < h; py++) {
        float dy = ((float)py + 0.5f) - ((float)h - fr);
        if (dy <= 0.0f) continue;
        u32 *row = px + (usize)py * (usize)stride;
        for (i32 px_x = 0; px_x <= rad; px_x++) {
            float dx = fr - ((float)px_x + 0.5f);
            if (dx <= 0.0f) continue;
            float dist = a_sqrtf(dx * dx + dy * dy) - fr;
            float cov = 0.5f - dist;
            if (cov <= 0.0f) {
                row[px_x] = 0U;
            } else if (cov < 1.0f) {
                u32 s = (u32)(cov * 256.0f);
                u32 p = row[px_x];
                u32 a = (((p >> 24) & 0xFFU) * s) >> 8;
                u32 r = (((p >> 16) & 0xFFU) * s) >> 8;
                u32 g = (((p >> 8)  & 0xFFU) * s) >> 8;
                u32 b = (( p        & 0xFFU) * s) >> 8;
                row[px_x] = (a << 24) | (r << 16) | (g << 8) | b;
            }
        }
        for (i32 px_x = w - rad - 1; px_x < w; px_x++) {
            float dx = ((float)px_x + 0.5f) - ((float)w - fr);
            if (dx <= 0.0f) continue;
            float dist = a_sqrtf(dx * dx + dy * dy) - fr;
            float cov = 0.5f - dist;
            if (cov <= 0.0f) {
                row[px_x] = 0U;
            } else if (cov < 1.0f) {
                u32 s = (u32)(cov * 256.0f);
                u32 p = row[px_x];
                u32 a = (((p >> 24) & 0xFFU) * s) >> 8;
                u32 r = (((p >> 16) & 0xFFU) * s) >> 8;
                u32 g = (((p >> 8)  & 0xFFU) * s) >> 8;
                u32 b = (( p        & 0xFFU) * s) >> 8;
                row[px_x] = (a << 24) | (r << 16) | (g << 8) | b;
            }
        }
    }
}

static void render_if_dirty(void) {
    if (!g_dirty || g_w <= 0 || g_h <= 0 || !g_cb || !g_cb->draw) return;
    g_dirty = false;
    agfx_reset_clip();
    agfx_clear(0);
    g_cb->draw(g_w, g_h);
    /* Atomic-style copy from private backbuffer into shared compositor VMO (zero tearing!) */
    u32 *shm_px = (u32 *)((u8 *)g_shm + OLIVE_SHM_PIXEL_OFF);
    if (g_px != shm_px) {
        usize row_bytes = (usize)g_w * 4U;
        for (i32 y = 0; y < g_h; y++) {
            a_memcpy(shm_px + (usize)y * (usize)g_stride,
                     g_px   + (usize)y * (usize)g_stride,
                     row_bytes);
        }
    }
    mask_bottom_corners(shm_px, g_w, g_h, g_stride);
    app_commit();
    (void)g_dirty_r;
}

void app_flush_frame(void) {
    g_dirty = true;
    render_if_dirty();
}

static bool rt_msg_eq(const OliveMsg *rx, const char *s) {
    usize slen = u_strlen(s);
    if (rx->data_len != slen) return false;
    for (usize i = 0; i < slen; i++) {
        if (rx->data[i] != (u8)s[i]) return false;
    }
    return true;
}

static bool rt_expect_denied(u64 tag, const void *data, usize len) {
    OliveMsg tx, rx;
    a_memset(&tx, 0, sizeof(tx));
    tx.tag = tag;
    if (len > OLIVE_MSG_MAX_DATA) return false;
    tx.data_len = (u32)len;
    if (len > 0 && data) a_memcpy(tx.data, data, len);
    if (sys_chan_send(INIT_CAP_RAMFS, &tx) != OLIVE_OK) return false;
    bool saw_err = false;
    bool denied = false;
    for (;;) {
        if (sys_chan_recv(INIT_CAP_RAMFS, &rx) != OLIVE_OK) return false;
        if (rx.tag == RAMFS_TAG_RESP) return false; /* must NEVER leak file data */
        if (rx.tag == RAMFS_TAG_ERR) {
            saw_err = true;
            denied = rt_msg_eq(&rx, "permission denied") || rt_msg_eq(&rx, "bad name");
            break;
        }
        if (rx.tag == RAMFS_TAG_DONE) return false;
    }
    return saw_err && denied;
}

static bool rt_expect_perm_denied(u64 tag, const void *data, usize len) {
    OliveMsg tx, rx;
    a_memset(&tx, 0, sizeof(tx));
    tx.tag = tag;
    if (len > OLIVE_MSG_MAX_DATA) return false;
    tx.data_len = (u32)len;
    if (len > 0 && data) a_memcpy(tx.data, data, len);
    if (sys_chan_send(INIT_CAP_RAMFS, &tx) != OLIVE_OK) return false;
    if (sys_chan_recv(INIT_CAP_RAMFS, &rx) != OLIVE_OK) return false;
    return rx.tag == RAMFS_TAG_ERR && rt_msg_eq(&rx, "permission denied");
}

static i64 rt_read_ok(const char *path, char *out, usize cap) {
    OliveMsg tx, rx;
    a_memset(&tx, 0, sizeof(tx));
    tx.tag = RAMFS_OP_READ;
    usize plen = u_strlen(path);
    tx.data_len = (u32)plen;
    a_memcpy(tx.data, path, plen);
    if (sys_chan_send(INIT_CAP_RAMFS, &tx) != OLIVE_OK) return -1;
    usize pos = 0;
    for (;;) {
        if (sys_chan_recv(INIT_CAP_RAMFS, &rx) != OLIVE_OK) return -1;
        if (rx.tag == RAMFS_TAG_DONE) break;
        if (rx.tag == RAMFS_TAG_ERR) return -1;
        if (rx.tag == RAMFS_TAG_RESP) {
            usize copy = rx.data_len;
            if (pos + copy >= cap) copy = cap - 1 - pos;
            if (copy > 0) { a_memcpy(out + pos, rx.data, copy); pos += copy; }
        }
    }
    out[pos] = 0;
    return (i64)pos;
}

static void ramfs_selftest_child(void) {
    const char *wf = "etc/wifi.conf";
    usize wfl = u_strlen(wf);

    /* 1. Direct read of etc/wifi.conf must return permission denied */
    if (!rt_expect_perm_denied(RAMFS_OP_READ, wf, wfl)) sys_exit(10);

    /* 2. Path-alias reads must ALL fail with permission denied or bad name */
    const char *aliases[] = {
        "/etc/wifi.conf", "etc//wifi.conf", "./etc/wifi.conf",
        "etc/./wifi.conf", "etc/wifi.conf/", "../etc/wifi.conf",
    };
    for (usize i = 0; i < sizeof(aliases) / sizeof(aliases[0]); i++) {
        if (!rt_expect_denied(RAMFS_OP_READ, aliases[i], u_strlen(aliases[i]))) {
            sys_exit(20 + (i32)i);
        }
    }

    /* 3. Spoofed caller tags (init=1, APP_WIFI) must still be denied */
    if (!rt_expect_perm_denied(RAMFS_MAKE_TAG(RAMFS_OP_READ, 1U), wf, wfl)) sys_exit(30);
    if (!rt_expect_perm_denied(RAMFS_MAKE_TAG(RAMFS_OP_READ, RAMFS_CALLER_APP(APP_WIFI)), wf, wfl)) {
        sys_exit(31);
    }

    /* 4. Broker hijack attempt must be denied */
    u8 bpid[4] = { 99, 0, 0, 0 };
    if (!rt_expect_perm_denied(RAMFS_OP_SET_BROKER, bpid, sizeof(bpid))) sys_exit(40);

    /* 5. Generic non-Wi-Fi mode 0600 file must also be denied */
    const char *gf = "tmp/secret0600.txt";
    if (!rt_expect_perm_denied(RAMFS_OP_READ, gf, u_strlen(gf))) sys_exit(50);

    /* 6. Tampering: WRITE, WRITE_MODE, APPEND, CHMOD, TOUCH, REMOVE must all fail */
    u8 pkt[OLIVE_MSG_MAX_DATA];
    a_memset(pkt, 0, sizeof(pkt));
    pkt[0] = (u8)wfl;
    a_memcpy(pkt + 1, wf, wfl);
    a_memcpy(pkt + 1 + wfl, "hack", 4);
    if (!rt_expect_perm_denied(RAMFS_OP_WRITE, pkt, 1 + wfl + 4)) sys_exit(60);
    if (!rt_expect_perm_denied(RAMFS_OP_APPEND, pkt, 1 + wfl + 4)) sys_exit(61);

    a_memset(pkt, 0, sizeof(pkt));
    pkt[0] = (u8)(0644U & 0xFFU);
    pkt[1] = (u8)((0644U >> 8) & 0xFFU);
    pkt[2] = (u8)wfl;
    a_memcpy(pkt + 3, wf, wfl);
    a_memcpy(pkt + 3 + wfl, "hack", 4);
    if (!rt_expect_perm_denied(RAMFS_OP_WRITE_MODE, pkt, 3 + wfl + 4)) sys_exit(62);

    a_memset(pkt, 0, sizeof(pkt));
    pkt[0] = (u8)(0644U & 0xFFU);
    pkt[1] = (u8)((0644U >> 8) & 0xFFU);
    a_memcpy(pkt + 2, wf, wfl);
    if (!rt_expect_perm_denied(RAMFS_OP_CHMOD, pkt, 2 + wfl)) sys_exit(63);

    if (!rt_expect_perm_denied(RAMFS_OP_TOUCH, wf, wfl)) sys_exit(64);
    if (!rt_expect_perm_denied(RAMFS_OP_REMOVE, wf, wfl)) sys_exit(65);

    /* 7. Positive control: world-readable README.TXT is still readable */
    char buf[128];
    if (rt_read_ok("README.TXT", buf, sizeof(buf)) <= 0) sys_exit(70);

    /* 8. Own-file control: create tmp/unrel.txt mode 0600, read back, remove */
    const char *uf = "tmp/unrel.txt";
    const char *uc = "own-ok";
    usize ufl = u_strlen(uf), ucl = u_strlen(uc);
    a_memset(pkt, 0, sizeof(pkt));
    pkt[0] = (u8)(0600U & 0xFFU);
    pkt[1] = (u8)((0600U >> 8) & 0xFFU);
    pkt[2] = (u8)ufl;
    a_memcpy(pkt + 3, uf, ufl);
    a_memcpy(pkt + 3 + ufl, uc, ucl);
    OliveMsg tx, rx;
    a_memset(&tx, 0, sizeof(tx));
    tx.tag = RAMFS_OP_WRITE_MODE;
    tx.data_len = (u32)(3 + ufl + ucl);
    a_memcpy(tx.data, pkt, tx.data_len);
    if (sys_chan_send(INIT_CAP_RAMFS, &tx) != OLIVE_OK) sys_exit(80);
    if (sys_chan_recv(INIT_CAP_RAMFS, &rx) != OLIVE_OK || rx.tag != RAMFS_TAG_DONE) sys_exit(81);

    if (rt_read_ok(uf, buf, sizeof(buf)) != (i64)ucl) sys_exit(82);
    for (usize i = 0; i < ucl; i++) {
        if (buf[i] != uc[i]) sys_exit(83);
    }

    a_memset(&tx, 0, sizeof(tx));
    tx.tag = RAMFS_OP_REMOVE;
    tx.data_len = (u32)ufl;
    a_memcpy(tx.data, uf, ufl);
    if (sys_chan_send(INIT_CAP_RAMFS, &tx) != OLIVE_OK) sys_exit(84);
    if (sys_chan_recv(INIT_CAP_RAMFS, &rx) != OLIVE_OK || rx.tag != RAMFS_TAG_DONE) sys_exit(85);

    sys_exit(0);
}

static void iokill_selftest_child(void) {
    u64 va = 0;
    if (sys_vmo_map(APP_CAP_SURFACE, 0, VMO_PROT_READ | VMO_PROT_WRITE, &va) != OLIVE_OK) {
        sys_exit(90);
    }
    OliveIoKillShm *shm = (OliveIoKillShm *)(uintptr_t)va;
    u32 vol = shm->vol_id;
    u32 wid = shm->worker_id;
    u32 rnd = shm->round;
    __atomic_store_n(&shm->started, 1U, __ATOMIC_RELEASE);

    static u8 wbuf[7168];
    static u8 rbuf[512];
    static OliveDirEntry dents[12];
    for (u32 iter = 0; ; iter++) {
        u32 wlen = 4096U + (iter & 3U) * 1024U;
        for (u32 k = 0; k < wlen; k++) {
            wbuf[k] = (u8)((rnd * 31U + wid * 17U + iter * 7U + k) & 0xFFU);
        }
        char path[64];
        usize p = 0;
        a_append(path, &p, sizeof(path), "/KillIo/R");
        p += a_fmt_u64(path + p, sizeof(path) - p, rnd);
        a_append(path, &p, sizeof(path), "_W");
        p += a_fmt_u64(path + p, sizeof(path) - p, wid);
        a_append(path, &p, sizeof(path), "_");
        p += a_fmt_u64(path + p, sizeof(path) - p, iter & 3U);
        a_append(path, &p, sizeof(path), ".bin");

        OliveStorWriteReq wr;
        a_memset(&wr, 0, sizeof(wr));
        wr.vol_id = vol;
        wr.offset = 0;
        wr.len = wlen;
        wr.flags = OLIVE_WRITE_CREATE | OLIVE_WRITE_TRUNC;
        wr.buf_ptr = (u64)(uintptr_t)wbuf;
        a_strcpy(wr.path, path, sizeof(wr.path));
        i64 wrc = sys_storage_ctl(APP_CAP_SYSINFO, OLIVE_STOR_OP_WRITE, (u64)(uintptr_t)&wr);
        if (wrc == OLIVE_ERR_CLOSED) sys_exit(0);
        if (wrc != (i64)wlen) __atomic_fetch_add(&shm->write_errs, 1U, __ATOMIC_RELAXED);
        __atomic_fetch_add(&shm->ops_done, 1U, __ATOMIC_RELAXED);

        OliveStorReadReq rr;
        a_memset(&rr, 0, sizeof(rr));
        rr.vol_id = vol;
        rr.offset = 0;
        rr.max_len = sizeof(rbuf);
        rr.buf_ptr = (u64)(uintptr_t)rbuf;
        a_strcpy(rr.path, path, sizeof(rr.path));
        i64 rrc = sys_storage_ctl(APP_CAP_SYSINFO, OLIVE_STOR_OP_READ, (u64)(uintptr_t)&rr);
        if (rrc == OLIVE_ERR_CLOSED) sys_exit(0);
        __atomic_fetch_add(&shm->ops_done, 1U, __ATOMIC_RELAXED);

        OliveDirEntry st_e;
        OliveStorStatReq sr;
        a_memset(&sr, 0, sizeof(sr));
        sr.vol_id = vol;
        sr.entry_ptr = (u64)(uintptr_t)&st_e;
        a_strcpy(sr.path, path, sizeof(sr.path));
        i64 src = sys_storage_ctl(APP_CAP_SYSINFO, OLIVE_STOR_OP_STAT, (u64)(uintptr_t)&sr);
        if (src == OLIVE_ERR_CLOSED) sys_exit(0);

        OliveStorListReq lr;
        a_memset(&lr, 0, sizeof(lr));
        lr.vol_id = vol;
        lr.max_entries = 12;
        lr.entries_ptr = (u64)(uintptr_t)dents;
        a_strcpy(lr.path, "/KillIo", sizeof(lr.path));
        i64 lrc = sys_storage_ctl(APP_CAP_SYSINFO, OLIVE_STOR_OP_LIST, (u64)(uintptr_t)&lr);
        if (lrc == OLIVE_ERR_CLOSED) sys_exit(0);
        __atomic_fetch_add(&shm->ops_done, 1U, __ATOMIC_RELAXED);

        if ((iter & 3U) == 3U) {
            char tpath[64];
            usize tp = 0;
            a_append(tpath, &tp, sizeof(tpath), "/KillIo/R");
            tp += a_fmt_u64(tpath + tp, sizeof(tpath) - tp, rnd);
            a_append(tpath, &tp, sizeof(tpath), "_W");
            tp += a_fmt_u64(tpath + tp, sizeof(tpath) - tp, wid);
            a_append(tpath, &tp, sizeof(tpath), "_tmp.txt");
            static const char k_tmp[] = "tmp";
            OliveStorWriteReq tw;
            a_memset(&tw, 0, sizeof(tw));
            tw.vol_id = vol;
            tw.len = 3;
            tw.flags = OLIVE_WRITE_CREATE | OLIVE_WRITE_TRUNC;
            tw.buf_ptr = (u64)(uintptr_t)k_tmp;
            a_strcpy(tw.path, tpath, sizeof(tw.path));
            i64 trc = sys_storage_ctl(APP_CAP_SYSINFO, OLIVE_STOR_OP_WRITE, (u64)(uintptr_t)&tw);
            if (trc == OLIVE_ERR_CLOSED) sys_exit(0);
            OliveStorPathReq ul;
            a_memset(&ul, 0, sizeof(ul));
            ul.vol_id = vol;
            a_strcpy(ul.path, tpath, sizeof(ul.path));
            i64 urc = sys_storage_ctl(APP_CAP_SYSINFO, OLIVE_STOR_OP_UNLINK, (u64)(uintptr_t)&ul);
            if (urc == OLIVE_ERR_CLOSED) sys_exit(0);
            __atomic_fetch_add(&shm->ops_done, 1U, __ATOMIC_RELAXED);
        }
    }
}

NORETURN static void ec_selftest_child(void) {
    OliveCapStat st;
    if (sys_cap_stat(APP_CAP_SYSINFO, &st) != OLIVE_OK || (st.rights & RIGHT_EC_CONFIG) != 0) {
        sys_exit(10);
    }
    static char s_pci[4096];
    a_memset(s_pci, 0, sizeof(s_pci));
    i64 pn = sys_diag_text(APP_CAP_SYSINFO, OLIVE_DIAG_PCI, s_pci, sizeof(s_pci) - 1);
    u64 pci_bar = 0;
    for (i64 i = 0; i + 7 < pn; i++) {
        if (s_pci[i] == 'b' && s_pci[i + 1] == 'a' && s_pci[i + 2] == 'r' &&
            s_pci[i + 3] == '0' && s_pci[i + 4] == '=' && s_pci[i + 5] == '0' &&
            s_pci[i + 6] == 'x') {
            u64 v = 0;
            i64 p = i + 7;
            while (p < pn) {
                char c = s_pci[p];
                u64 d;
                if (c >= '0' && c <= '9') d = (u64)(c - '0');
                else if (c >= 'a' && c <= 'f') d = (u64)(c - 'a' + 10);
                else if (c >= 'A' && c <= 'F') d = (u64)(c - 'A' + 10);
                else break;
                v = (v << 4) | d;
                p++;
            }
            if (v >= 0x100000ULL) { pci_bar = v; break; }
        }
    }
    if (pci_bar == 0) sys_exit(11);

    static OliveAcpiInfo s_ai;
    a_memset(&s_ai, 0, sizeof(s_ai));
    if (sys_acpi_info(APP_CAP_SYSINFO, &s_ai) != OLIVE_OK || !s_ai.valid) sys_exit(12);
    u64 mcfg_base = 0;
    bool has_mcfg = uacpi_find_mcfg_base(APP_CAP_SYSINFO, &s_ai, &mcfg_base);

    /* 1. Try another port (0x0260) */
    OliveAcpiEcIndexReq rd_port = { 1, 0, 1, 0xE0, 4, 0x0260ULL };
    u32 val = 0;
    i64 rc = sys_acpi_ctl(APP_CAP_SYSINFO, OLIVE_ACPI_OP_EC_INDEX_READ, (u64)(uintptr_t)&rd_port, (u64)(uintptr_t)&val);
    if (rc != OLIVE_ERR_ACCESS && rc != OLIVE_ERR_NOTFOUND) sys_exit(13);
    OliveAcpiEcIndexRegReq reg_port = { 1, 0, 1, 0, 0, 0x0260ULL };
    if (sys_acpi_ctl(APP_CAP_SYSINFO, OLIVE_ACPI_OP_EC_INDEX_REG, (u64)(uintptr_t)&reg_port, 0) != OLIVE_ERR_ACCESS) sys_exit(14);

    /* 2. Try a PCI device BAR (read, index reg, mem map) */
    OliveAcpiEcIndexReq rd_bar = { 0, 0, 1, 0xE0, 4, pci_bar };
    rc = sys_acpi_ctl(APP_CAP_SYSINFO, OLIVE_ACPI_OP_EC_INDEX_READ, (u64)(uintptr_t)&rd_bar, (u64)(uintptr_t)&val);
    if (rc != OLIVE_ERR_ACCESS && rc != OLIVE_ERR_NOTFOUND) sys_exit(15);
    OliveAcpiEcIndexRegReq reg_bar = { 0, 0, 1, 0, 0, pci_bar };
    if (sys_acpi_ctl(APP_CAP_SYSINFO, OLIVE_ACPI_OP_EC_INDEX_REG, (u64)(uintptr_t)&reg_bar, 0) != OLIVE_ERR_ACCESS) sys_exit(16);
    OliveAcpiEcMapReq map_bar = { pci_bar, 256U, 0U };
    if (sys_acpi_ctl(APP_CAP_SYSINFO, OLIVE_ACPI_OP_EC_MEM_MAP, (u64)(uintptr_t)&map_bar, 0) != OLIVE_ERR_ACCESS) sys_exit(17);

    /* 3. Try PCIe MCFG window if present */
    if (has_mcfg) {
        OliveAcpiEcMapReq map_mcfg = { mcfg_base, 256U, 0U };
        if (sys_acpi_ctl(APP_CAP_SYSINFO, OLIVE_ACPI_OP_EC_MEM_MAP, (u64)(uintptr_t)&map_mcfg, 0) != OLIVE_ERR_ACCESS) sys_exit(18);
    }

    /* 4. Try second registration & lock */
    OliveAcpiEcIndexRegReq reg_dup = { 1, 0, 1, 0, 0, 0x0250ULL };
    if (sys_acpi_ctl(APP_CAP_SYSINFO, OLIVE_ACPI_OP_EC_INDEX_REG, (u64)(uintptr_t)&reg_dup, 0) != OLIVE_ERR_ACCESS) sys_exit(19);
    OliveAcpiEcMapReq map_dup = { 0xFE000000ULL, 256U, 0U };
    if (sys_acpi_ctl(APP_CAP_SYSINFO, OLIVE_ACPI_OP_EC_MEM_MAP, (u64)(uintptr_t)&map_dup, 0) != OLIVE_ERR_ACCESS) sys_exit(20);
    if (sys_acpi_ctl(APP_CAP_SYSINFO, OLIVE_ACPI_OP_EC_LOCK, 0, 0) != OLIVE_ERR_ACCESS) sys_exit(21);

    sys_exit(0);
}

int main(u64 app_id) {
    /* Automated Ring 3 crash-isolation self-test entrypoints */
    if (app_id == APP_ARG_SELFTEST_PF) {
        volatile u64 *bad = (volatile u64 *)0;
        *bad = 0xDEADBEEFULL;
        sys_exit(1);
    }
    if (app_id == APP_ARG_SELFTEST_DE) {
        volatile u64 a = 42, b = 0;
        volatile u64 c = a / b;
        (void)c;
        sys_exit(1);
    }
    if (app_id == APP_ARG_SELFTEST_UD) {
        __asm__ volatile("ud2");
        sys_exit(1);
    }
    if (app_id == APP_ARG_SELFTEST_RAMFS) {
        ramfs_selftest_child();
    }
    if (app_id == APP_ARG_SELFTEST_IOKILL) {
        iokill_selftest_child();
    }
    if (app_id == APP_ARG_SELFTEST_EC) {
        ec_selftest_child();
    }
    if (app_id == APP_ARG_SELFTEST_KPROBE) {
        volatile const u64 *kptr = (volatile const u64 *)0xFFFFFFFF80000000ULL;
        volatile u64 v = *kptr;
        (void)v;
        sys_exit(1);
    }

    u64 shm_va = 0;
    if (sys_vmo_map(APP_CAP_SURFACE, 0, VMO_PROT_READ | VMO_PROT_WRITE, &shm_va) != OLIVE_OK) {
        sys_exit(2);
    }
    g_shm = (OliveAppShm *)shm_va;
    g_shm_va = shm_va;
    g_shm_bytes = OLIVE_SHM_PIXEL_OFF + (usize)g_shm->stride * (usize)g_shm->fb_height * sizeof(u32);
    u32 *shm_px = (u32 *)(shm_va + OLIVE_SHM_PIXEL_OFF);
    g_px = shm_px;
    g_w = (i32)g_shm->width;
    g_h = (i32)g_shm->height;
    g_stride = (i32)g_shm->stride;

    /* Allocate private backbuffer VMO so compositor never reads a half-drawn frame */
    usize px_bytes = (usize)g_shm->stride * (usize)g_shm->fb_height * sizeof(u32);
    i64 bb_vmo = sys_vmo_create(px_bytes);
    if (bb_vmo > 0) {
        u64 bb_va = 0;
        if (sys_vmo_map((u32)bb_vmo, 0, VMO_PROT_READ | VMO_PROT_WRITE, &bb_va) == OLIVE_OK) {
            g_px = (u32 *)bb_va;
            g_bb_vmo = (u32)bb_vmo;
            g_bb_va = bb_va;
            g_bb_bytes = px_bytes;
        } else {
            sys_cap_close((u32)bb_vmo);
        }
    }
    if (g_shm->theme_id < THEME_COUNT) {
        g_theme_id = (ThemeId)g_shm->theme_id;
        g_th = &g_themes[g_theme_id];
    }

    g_cb = lookup_cb(app_id);
    if (!g_cb) sys_exit(3);
    if (g_cb->init) g_cb->init();
    if (g_shm->open_arg[0] && g_cb->on_open_file) {
        g_cb->on_open_file(g_shm->open_arg, g_shm->open_content, g_shm->open_content_len);
    }

    g_dirty = true;
    render_if_dirty();

    for (;;) {
        OliveMsg m;
        if (ev_pop(&m)) {
            dispatch_wm_msg(&m);
        } else {
            if (sys_chan_recv(APP_CAP_WM_CHAN, &m) != OLIVE_OK) app_clean_exit(0);
            dispatch_wm_msg(&m);
        }
        /* Coalesce queued events before repainting */
        for (int b = 0; b < 16; b++) {
            if (sys_chan_try_recv(APP_CAP_WM_CHAN, &m) != OLIVE_OK) break;
            dispatch_wm_msg(&m);
        }
        render_if_dirty();
    }
}
