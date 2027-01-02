#include "netd.h"
#include "ssh.h"
#include "../olive.h"

static bool g_crypto_ok = false;

static void send_resp(u64 tag, const void *data, u32 len) {
    OliveMsg m;
    n_memset(&m, 0, sizeof(m));
    m.tag = tag;
    if (len > OLIVE_MSG_MAX_DATA) len = OLIVE_MSG_MAX_DATA;
    m.data_len = len;
    if (len > 0) n_memcpy(m.data, data, len);
    sys_chan_send(INIT_CAP_NETD, &m);
}

static void handle_status(void) {
    OliveNetInfo ni;
    sys_net_info(INIT_CAP_SYSINFO, &ni);
    n_memcpy(g_net.mac, ni.mac, 6);
    g_net.has_nic = ni.has_nic != 0;
    g_net.link_up = ni.link_up != 0;
    g_net.has_rtw89 = ni.has_rtw89 != 0;
    if (!ni.link_up && g_net.dhcp_ok) {
        g_net.dhcp_ok = false;
        g_net.ip = 0;
        g_net.mask = 0;
        g_net.gateway = 0;
        g_net.dns = 0;
        net_stack_flush_caches();
    }
    OliveNetStatus st;
    n_memset(&st, 0, sizeof(st));
    st.ip = g_net.ip;
    st.mask = g_net.mask;
    st.gateway = g_net.gateway;
    st.dns = g_net.dns;
    n_memcpy(st.mac, ni.mac, 6);
    st.link_up = ni.link_up;
    st.dhcp_ok = g_net.dhcp_ok ? 1 : 0;
    st.has_nic = ni.has_nic;
    st.has_rtw89 = ni.has_rtw89;
    st.tls_ready = g_crypto_ok ? 1 : 0;
    st.tx_packets = g_net.tx_pkts;
    st.rx_packets = g_net.rx_pkts;
    st.bytes_tx = g_net.bytes_tx;
    st.bytes_rx = g_net.bytes_rx;
    send_resp(NET_TAG_OK, &st, (u32)sizeof(st));
}

static void handle_dhcp(void) {
    OliveNetInfo ni;
    n_memset(&ni, 0, sizeof(ni));
    sys_net_info(INIT_CAP_SYSINFO, &ni);
    net_stack_init(&ni);
    if (!ni.has_nic || !ni.link_up) {
        send_resp(NET_TAG_ERR, "No network link", 15);
        return;
    }
    bool ok = net_dhcp_acquire();
    if (!ok) ok = net_dhcp_acquire();
    if (!ok) {
        send_resp(NET_TAG_ERR, "DHCP timed out", 14);
        return;
    }
    handle_status();
}

static void handle_ping(const OliveMsg *req) {
    char host[OLIVE_MSG_MAX_DATA + 1];
    u32 n = req->data_len < OLIVE_MSG_MAX_DATA ? req->data_len : OLIVE_MSG_MAX_DATA;
    n_memcpy(host, req->data, n);
    host[n] = 0;

    u32 ip = 0;
    if (!net_dns_resolve(host, &ip)) {
        send_resp(NET_TAG_ERR, "DNS lookup failed", 17);
        return;
    }
    u32 rtt = 0;
    if (!net_ping(ip, &rtt)) {
        send_resp(NET_TAG_ERR, "Ping timeout", 12);
        return;
    }
    u8 out[8];
    put_be32(out, ip);
    put_be32(out + 4, rtt);
    send_resp(NET_TAG_OK, out, 8);
}

static void handle_dns(const OliveMsg *req) {
    char host[OLIVE_MSG_MAX_DATA + 1];
    u32 n = req->data_len < OLIVE_MSG_MAX_DATA ? req->data_len : OLIVE_MSG_MAX_DATA;
    n_memcpy(host, req->data, n);
    host[n] = 0;

    u32 ip = 0;
    if (!net_dns_resolve(host, &ip)) {
        send_resp(NET_TAG_ERR, "DNS lookup failed", 17);
        return;
    }
    u8 out[4];
    put_be32(out, ip);
    send_resp(NET_TAG_OK, out, 4);
}

static void handle_fetch(const OliveMsg *req) {
    if (req->cap_count < 1 || req->caps[0] == 0) {
        send_resp(NET_TAG_ERR, "Missing shared VMO", 18);
        return;
    }
    u32 vmo = req->caps[0];
    OliveCapStat cst;
    n_memset(&cst, 0, sizeof(cst));
    if (sys_cap_stat(vmo, &cst) != OLIVE_OK || cst.type != CAP_VMO || cst.size_bytes < OLIVE_HTTP_VMO_SIZE) {
        sys_cap_close(vmo);
        send_resp(NET_TAG_ERR, "Invalid fetch VMO", 17);
        return;
    }
    usize map_sz = cst.size_bytes;
    u64 va = 0;
    if (sys_vmo_map(vmo, 0, VMO_PROT_READ | VMO_PROT_WRITE, &va) != OLIVE_OK || va == 0) {
        sys_cap_close(vmo);
        send_resp(NET_TAG_ERR, "VMO map failed", 14);
        return;
    }
    OliveHttpResp *resp = (OliveHttpResp *)va;
    resp->final_url[sizeof(resp->final_url) - 1] = 0;
    http_fetch_url(resp->final_url, resp);

    sys_vmo_unmap(va, map_sz);
    sys_cap_close(vmo);
    send_resp(NET_TAG_OK, NULL, 0);
}

static bool map_ssh_vmo(const OliveMsg *req, u32 *out_vmo, u64 *out_va, usize *out_sz) {
    if (req->cap_count < 1 || req->caps[0] == 0) {
        send_resp(NET_TAG_ERR, "Missing SSH VMO", 15);
        return false;
    }
    u32 vmo = req->caps[0];
    OliveCapStat cst;
    n_memset(&cst, 0, sizeof(cst));
    if (sys_cap_stat(vmo, &cst) != OLIVE_OK || cst.type != CAP_VMO || cst.size_bytes < OLIVE_SSH_VMO_SIZE) {
        sys_cap_close(vmo);
        send_resp(NET_TAG_ERR, "Invalid SSH VMO", 15);
        return false;
    }
    u64 va = 0;
    if (sys_vmo_map(vmo, 0, VMO_PROT_READ | VMO_PROT_WRITE, &va) != OLIVE_OK || va == 0) {
        sys_cap_close(vmo);
        send_resp(NET_TAG_ERR, "SSH VMO map failed", 18);
        return false;
    }
    *out_vmo = vmo;
    *out_va = va;
    *out_sz = cst.size_bytes;
    return true;
}

static void scrub_bytes(void *p, usize n) {
    volatile u8 *b = (volatile u8 *)p;
    while (n--) *b++ = 0;
}

static void handle_ssh_open(const OliveMsg *req) {
    u32 vmo = 0; u64 va = 0; usize sz = 0;
    if (!map_ssh_vmo(req, &vmo, &va, &sz)) return;
    OliveSshVmo *sv = (OliveSshVmo *)va;
    static OliveSshOpenReq s_req;
    static OliveSshOpenResp s_resp;
    n_memcpy(&s_req, &sv->open_req, sizeof(s_req));
    scrub_bytes(sv->open_req.password, sizeof(sv->open_req.password));
    scrub_bytes(sv->open_req.privkey_seed, sizeof(sv->open_req.privkey_seed));
    s_req.host[sizeof(s_req.host) - 1] = 0;
    s_req.user[sizeof(s_req.user) - 1] = 0;
    s_req.password[sizeof(s_req.password) - 1] = 0;
    s_req.exec_cmd[sizeof(s_req.exec_cmd) - 1] = 0;
    (void)ssh_mgr_open(&s_req, &s_resp);
    scrub_bytes(&s_req, sizeof(s_req));
    n_memcpy(&sv->open_resp, &s_resp, sizeof(s_resp));
    sys_vmo_unmap(va, sz);
    sys_cap_close(vmo);
    send_resp(NET_TAG_OK, NULL, 0);
}

static void handle_ssh_io(const OliveMsg *req) {
    u32 vmo = 0; u64 va = 0; usize sz = 0;
    if (!map_ssh_vmo(req, &vmo, &va, &sz)) return;
    OliveSshVmo *sv = (OliveSshVmo *)va;
    (void)ssh_mgr_io(&sv->io);
    scrub_bytes(sv->io.tx_data, sizeof(sv->io.tx_data));
    sys_vmo_unmap(va, sz);
    sys_cap_close(vmo);
    send_resp(NET_TAG_OK, NULL, 0);
}

static void handle_ssh_close(const OliveMsg *req) {
    u32 sid = 0;
    if (req->data_len >= 4) n_memcpy(&sid, req->data, 4);
    ssh_mgr_close(sid);
    send_resp(NET_TAG_OK, NULL, 0);
}

static void handle_ssh_keygen(const OliveMsg *req) {
    u32 vmo = 0; u64 va = 0; usize sz = 0;
    if (!map_ssh_vmo(req, &vmo, &va, &sz)) return;
    OliveSshVmo *sv = (OliveSshVmo *)va;
    ssh_keygen_ed25519(&sv->keygen, NULL);
    sys_vmo_unmap(va, sz);
    sys_cap_close(vmo);
    send_resp(NET_TAG_OK, NULL, 0);
}

int main(void) {
    g_crypto_ok = crypto_selftest();
    if (g_crypto_ok) {
        u_print("[NETD] Crypto self-tests PASS (SHA-256, X25519, AES-128-GCM, ChaCha20-Poly1305)\n");
    } else {
        u_print("[NETD] Crypto self-tests FAIL!\n");
    }
    if (ssh_selftest()) {
        u_print("[NETD] SSH-2.0 self-tests PASS (Curve25519, Ed25519, ChaCha20-Poly1305, AES-GCM, AES-CTR)\n");
    } else {
        u_print("[NETD] SSH-2.0 self-tests FAIL!\n");
    }

    OliveNetInfo ni;
    n_memset(&ni, 0, sizeof(ni));
    sys_net_info(INIT_CAP_SYSINFO, &ni);
    net_stack_init(&ni);

    if (ni.has_nic && ni.link_up) {
        if (net_dhcp_acquire()) {
            char ip_s[20], gw_s[20], dns_s[20], msg[128];
            net_fmt_ipv4(g_net.ip, ip_s, sizeof(ip_s));
            net_fmt_ipv4(g_net.gateway, gw_s, sizeof(gw_s));
            net_fmt_ipv4(g_net.dns, dns_s, sizeof(dns_s));
            usize p = 0;
            const char *parts[7] = {
                "[NETD] Ring 3 netd online (ip=", ip_s,
                " gw=", gw_s,
                " dns=", dns_s,
                ")\n"
            };
            for (int k = 0; k < 7; k++) {
                for (const char *s = parts[k]; *s && p + 1 < sizeof(msg); s++) msg[p++] = *s;
            }
            msg[p] = 0;
            u_print(msg);
        } else {
            u_print("[NETD] Ring 3 netd online (DHCP timed out)\n");
        }
    } else {
        u_print("[NETD] Ring 3 netd online (no wired link)\n");
    }

    for (;;) {
        OliveMsg req;
        i64 rc = sys_chan_recv(INIT_CAP_NETD, &req);
        if (rc != OLIVE_OK) break;

        u32 consumed = 0;
        switch (req.tag) {
        case NET_OP_STATUS: handle_status(); break;
        case NET_OP_PING:   handle_ping(&req); break;
        case NET_OP_DNS:    handle_dns(&req); break;
        case NET_OP_FETCH:
            if (req.cap_count >= 1 && req.caps[0] != 0) consumed = 1;
            handle_fetch(&req);
            break;
        case NET_OP_DHCP:   handle_dhcp(); break;
        case NET_OP_SSH_OPEN:
            if (req.cap_count >= 1 && req.caps[0] != 0) consumed = 1;
            handle_ssh_open(&req);
            break;
        case NET_OP_SSH_IO:
            if (req.cap_count >= 1 && req.caps[0] != 0) consumed = 1;
            handle_ssh_io(&req);
            break;
        case NET_OP_SSH_CLOSE:
            handle_ssh_close(&req);
            break;
        case NET_OP_SSH_KEYGEN:
            if (req.cap_count >= 1 && req.caps[0] != 0) consumed = 1;
            handle_ssh_keygen(&req);
            break;
        default:
            send_resp(NET_TAG_ERR, "unknown op", 10);
            break;
        }
        for (u32 ci = consumed; ci < req.cap_count && ci < OLIVE_MSG_MAX_CAPS; ci++) {
            if (req.caps[ci]) sys_cap_close(req.caps[ci]);
        }
    }
    return 0;
}
