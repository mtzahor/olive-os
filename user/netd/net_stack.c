#include "netd.h"
#include "../olive.h"

NetState g_net;

typedef struct {
    bool valid;
    u32  ip;
    u8   mac[6];
    u64  last_used_ns;
} ArpEntry;

static ArpEntry g_arp[8];
static u16 g_ip_id = 1;
static u16 g_ephem_port = 49152;

/* Single active ICMP/UDP/TCP wait mailboxes */
static bool g_icmp_wait = false;
static u16  g_icmp_id = 0;
static u16  g_icmp_seq = 0;
static bool g_icmp_got = false;

static bool g_udp_wait = false;
static u16  g_udp_dport = 0;
static u32  g_udp_src_ip = 0;
static u16  g_udp_sport = 0;
static u8   g_udp_buf[1500];
static u32  g_udp_len = 0;
static bool g_udp_got = false;

#define NET_MAX_TCPS 4
static TcpConn *g_tcps[NET_MAX_TCPS];
static bool g_in_arp_lookup = false;

static u16 ip_checksum(const u8 *data, usize len) {
    u32 sum = 0;
    for (usize i = 0; i + 1 < len; i += 2) {
        sum += ((u32)data[i] << 8) | data[i + 1];
    }
    if (len & 1) sum += (u32)data[len - 1] << 8;
    while (sum >> 16) sum = (sum & 0xFFFFU) + (sum >> 16);
    return (u16)(~sum);
}

static u16 tcp_udp_checksum(u32 src_ip, u32 dst_ip, u8 proto, const u8 *seg, usize len) {
    u32 sum = 0;
    sum += (src_ip >> 16) & 0xFFFFU;
    sum += src_ip & 0xFFFFU;
    sum += (dst_ip >> 16) & 0xFFFFU;
    sum += dst_ip & 0xFFFFU;
    sum += proto;
    sum += (u32)len;
    for (usize i = 0; i + 1 < len; i += 2) sum += ((u32)seg[i] << 8) | seg[i + 1];
    if (len & 1) sum += (u32)seg[len - 1] << 8;
    while (sum >> 16) sum = (sum & 0xFFFFU) + (sum >> 16);
    return (u16)(~sum);
}

void net_fmt_ipv4(u32 ip, char *buf, usize cap) {
    if (!cap) return;
    usize p = 0;
    for (int i = 0; i < 4; i++) {
        u32 oct = (ip >> (24 - i * 8)) & 0xFFU;
        char t[8]; int n = 0;
        if (oct == 0) t[n++] = '0';
        else while (oct > 0) { t[n++] = (char)('0' + (oct % 10)); oct /= 10; }
        while (n > 0 && p + 1 < cap) buf[p++] = t[--n];
        if (i < 3 && p + 1 < cap) buf[p++] = '.';
    }
    buf[p] = 0;
}

bool net_parse_ipv4(const char *s, u32 *out_ip) {
    u32 ip = 0;
    for (int i = 0; i < 4; i++) {
        if (*s < '0' || *s > '9') return false;
        u32 oct = 0;
        while (*s >= '0' && *s <= '9') { oct = oct * 10 + (u32)(*s - '0'); s++; if (oct > 255) return false; }
        ip = (ip << 8) | oct;
        if (i < 3) { if (*s != '.') return false; s++; }
    }
    if (*s != 0) return false;
    *out_ip = ip;
    return true;
}

typedef struct {
    bool valid;
    char host[128];
    u32  ip;
    u64  expire_ns;
} DnsCacheEntry;

static DnsCacheEntry g_dns_cache[8];
static u32 g_dns_cache_next = 0;

void net_stack_flush_caches(void) {
    n_memset(g_arp, 0, sizeof(g_arp));
    n_memset(g_dns_cache, 0, sizeof(g_dns_cache));
    g_dns_cache_next = 0;
}

void net_stack_init(const OliveNetInfo *ni) {
    n_memset(&g_net, 0, sizeof(g_net));
    net_stack_flush_caches();
    if (ni) {
        n_memcpy(g_net.mac, ni->mac, 6);
        g_net.has_nic = ni->has_nic != 0;
        g_net.link_up = ni->link_up != 0;
        g_net.has_rtw89 = ni->has_rtw89 != 0;
    }
}

static void eth_send(const u8 dst_mac[6], u16 ethertype, const u8 *payload, usize len) {
    if (!g_net.has_nic || len > 1500) return;
    u8 frame[1518];
    n_memcpy(frame, dst_mac, 6);
    n_memcpy(frame + 6, g_net.mac, 6);
    put_be16(frame + 12, ethertype);
    n_memcpy(frame + 14, payload, len);
    usize flen = 14 + len;
    if (flen < 60) { n_memset(frame + flen, 0, 60 - flen); flen = 60; }
    if (sys_net_tx(INIT_CAP_SYSINFO, frame, flen) > 0) {
        g_net.tx_pkts++;
        g_net.bytes_tx += flen;
    }
}

static void arp_put(u32 ip, const u8 mac[6]) {
    if (ip == 0) return;
    u64 now = sys_get_time_ns();
    int slot = -1;
    int oldest = -1;
    u64 oldest_ns = ~0ULL;
    for (int i = 0; i < 8; i++) {
        if (g_arp[i].valid && g_arp[i].ip == ip) { slot = i; break; }
        if (!g_arp[i].valid && slot < 0) slot = i;
        if (g_arp[i].valid && g_arp[i].ip != g_net.gateway && g_arp[i].last_used_ns < oldest_ns) {
            oldest_ns = g_arp[i].last_used_ns;
            oldest = i;
        }
    }
    if (slot < 0) slot = (oldest >= 0) ? oldest : 0;
    g_arp[slot].valid = true;
    g_arp[slot].ip = ip;
    g_arp[slot].last_used_ns = now;
    n_memcpy(g_arp[slot].mac, mac, 6);
}

static bool arp_lookup(u32 ip, u8 out_mac[6]) {
    if (!g_net.has_nic || !g_net.link_up || g_net.ip == 0) return false;
    u32 target = ((ip & g_net.mask) == (g_net.ip & g_net.mask) || g_net.gateway == 0) ? ip : g_net.gateway;
    for (int i = 0; i < 8; i++) {
        if (g_arp[i].valid && g_arp[i].ip == target) {
            g_arp[i].last_used_ns = sys_get_time_ns();
            n_memcpy(out_mac, g_arp[i].mac, 6);
            return true;
        }
    }
    /* Send ARP request */
    u8 bcast[6] = { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF };
    u8 pkt[28];
    put_be16(pkt + 0, 1);      /* HTYPE=Ethernet */
    put_be16(pkt + 2, 0x0800); /* PTYPE=IPv4 */
    pkt[4] = 6; pkt[5] = 4;
    put_be16(pkt + 6, 1);      /* OPER=request */
    n_memcpy(pkt + 8, g_net.mac, 6);
    put_be32(pkt + 14, g_net.ip);
    n_memset(pkt + 18, 0, 6);
    put_be32(pkt + 24, target);
    for (int tries = 0; tries < 4; tries++) {
        eth_send(bcast, 0x0806, pkt, 28);
        u64 dl = sys_get_time_ns() + 250000000ULL;
        while (sys_get_time_ns() < dl) {
            g_in_arp_lookup = true;
            net_poll_once(15);
            g_in_arp_lookup = false;
            for (int i = 0; i < 8; i++) {
                if (g_arp[i].valid && g_arp[i].ip == target) {
                    n_memcpy(out_mac, g_arp[i].mac, 6);
                    return true;
                }
            }
        }
    }
    return false;
}

static bool ipv4_send(u32 dst_ip, u8 proto, const u8 *payload, usize len, const u8 *force_mac) {
    u8 dst_mac[6];
    if (force_mac) n_memcpy(dst_mac, force_mac, 6);
    else if (!arp_lookup(dst_ip, dst_mac)) return false;

    u8 pkt[1500];
    if (20 + len > sizeof(pkt)) return false;
    pkt[0] = 0x45; pkt[1] = 0;
    put_be16(pkt + 2, (u16)(20 + len));
    put_be16(pkt + 4, g_ip_id++);
    put_be16(pkt + 6, 0x4000); /* DF */
    pkt[8] = 64;
    pkt[9] = proto;
    put_be16(pkt + 10, 0);
    put_be32(pkt + 12, g_net.ip);
    put_be32(pkt + 16, dst_ip);
    put_be16(pkt + 10, ip_checksum(pkt, 20));
    n_memcpy(pkt + 20, payload, len);
    eth_send(dst_mac, 0x0800, pkt, 20 + len);
    return true;
}

static bool udp_send(u32 dst_ip, u16 src_port, u16 dst_port, const u8 *data, usize len, bool broadcast) {
    u8 pkt[1480];
    if (8 + len > sizeof(pkt)) return false;
    put_be16(pkt + 0, src_port);
    put_be16(pkt + 2, dst_port);
    put_be16(pkt + 4, (u16)(8 + len));
    put_be16(pkt + 6, 0);
    if (len > 0) n_memcpy(pkt + 8, data, len);
    if (!broadcast) {
        u16 cs = tcp_udp_checksum(g_net.ip, dst_ip, 17, pkt, 8 + len);
        put_be16(pkt + 6, cs ? cs : 0xFFFF);
    }
    u8 bcast[6] = { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF };
    return ipv4_send(dst_ip, 17, pkt, 8 + len, broadcast ? bcast : NULL);
}

static void tcp_emit_seq(TcpConn *c, u8 flags, u32 seq, const u8 *data, usize len) {
    u8 seg[1460];
    if (20 + len > sizeof(seg)) return;
    put_be16(seg + 0, c->local_port);
    put_be16(seg + 2, c->remote_port);
    put_be32(seg + 4, seq);
    put_be32(seg + 8, c->rcv_nxt);
    seg[12] = 0x50; /* data offset = 5 (20 bytes) */
    seg[13] = flags;
    u32 free_win = (u32)(sizeof(c->rx_buf) - c->rx_count);
    if (free_win > 65535U) free_win = 65535U;
    put_be16(seg + 14, (u16)free_win);
    put_be16(seg + 16, 0);
    put_be16(seg + 18, 0);
    if (len > 0) n_memcpy(seg + 20, data, len);
    put_be16(seg + 16, tcp_udp_checksum(c->local_ip, c->remote_ip, 6, seg, 20 + len));
    ipv4_send(c->remote_ip, 6, seg, 20 + len, NULL);
}

static void tcp_emit(TcpConn *c, u8 flags, const u8 *data, usize len) {
    tcp_emit_seq(c, flags, c->snd_nxt, data, len);
}

static void tcp_rx_append(TcpConn *c, const u8 *data, usize len) {
    usize room = sizeof(c->rx_buf) - c->rx_count;
    usize take = len < room ? len : room;
    for (usize i = 0; i < take; i++) {
        c->rx_buf[c->rx_tail] = data[i];
        c->rx_tail = (c->rx_tail + 1U) % sizeof(c->rx_buf);
    }
    c->rx_count += (u32)take;
    c->rcv_nxt += (u32)take;
}

static void tcp_ooo_drain(TcpConn *c) {
    bool progressed = true;
    while (progressed) {
        progressed = false;
        for (int i = 0; i < 8; i++) {
            if (!c->ooo[i].used) continue;
            i32 diff = (i32)(c->ooo[i].seq - c->rcv_nxt);
            if (diff <= 0) {
                u32 skip = (u32)(-diff);
                if (skip < c->ooo[i].len) {
                    usize avail = (usize)(c->ooo[i].len - skip);
                    usize room = sizeof(c->rx_buf) - c->rx_count;
                    if (avail > room) break; /* wait for app to drain rx_buf */
                    tcp_rx_append(c, c->ooo[i].data + skip, avail);
                    c->ack_pending++;
                }
                c->ooo[i].used = false;
                progressed = true;
            }
        }
    }
}

static void tcp_maybe_retransmit(TcpConn *c) {
    if (!c->open || c->tx_unacked_len == 0 || c->snd_una == c->snd_nxt) return;
    u64 now = sys_get_time_ns();
    if (now - c->last_tx_ns < 550000000ULL) return;
    usize off = 0;
    while (off < c->tx_unacked_len) {
        usize chunk = c->tx_unacked_len - off;
        if (chunk > 1360) chunk = 1360;
        tcp_emit_seq(c, 0x18 /* PSH|ACK */, c->tx_unacked_seq + (u32)off,
                     c->tx_unacked + off, chunk);
        off += chunk;
    }
    c->last_tx_ns = now;
}

static void tcp_handle_rx(u32 src_ip, const u8 *seg, usize len) {
    if (len < 20) return;
    u16 sport = be16(seg + 0), dport = be16(seg + 2);
    TcpConn *c = NULL;
    for (int i = 0; i < NET_MAX_TCPS; i++) {
        TcpConn *cand = g_tcps[i];
        if (cand && src_ip == cand->remote_ip &&
            sport == cand->remote_port && dport == cand->local_port) {
            c = cand;
            break;
        }
    }
    if (!c) return;

    u32 seq = be32(seg + 4);
    u32 ack = be32(seg + 8);
    u8  hdr_len = (u8)((seg[12] >> 4) * 4);
    if (hdr_len < 20 || hdr_len > len) return;
    u8  flags = seg[13];
    const u8 *pl = seg + hdr_len;
    usize plen = len - hdr_len;

    if (flags & 0x04) { c->rst = true; c->open = false; return; } /* RST */

    /* SYN+ACK during connect */
    if (!c->open && (flags & 0x12) == 0x12) {
        if (ack != c->snd_nxt + 1U) return;
        c->rcv_nxt = seq + 1;
        c->snd_nxt++; /* consume SYN */
        c->snd_una = c->snd_nxt;
        c->open = true;
        tcp_emit(c, 0x10 /* ACK */, NULL, 0);
        return;
    }

    if (c->open && (flags & 0x10)) {
        if ((i32)(ack - c->snd_una) > 0 && (i32)(ack - c->snd_nxt) <= 0) {
            u32 acked = ack - c->snd_una;
            if (acked >= c->tx_unacked_len) {
                c->tx_unacked_len = 0;
                c->tx_unacked_seq = ack;
            } else {
                u32 rem = c->tx_unacked_len - acked;
                for (u32 mi = 0; mi < rem; mi++) c->tx_unacked[mi] = c->tx_unacked[mi + acked];
                c->tx_unacked_len = rem;
                c->tx_unacked_seq = ack;
            }
            c->snd_una = ack;
            c->last_tx_ns = sys_get_time_ns();
        }
    }

    if (c->open && plen > 0) {
        i32 diff = (i32)(seq - c->rcv_nxt);
        if (diff <= 0) {
            u32 skip = (u32)(-diff);
            if (skip < plen) {
                tcp_rx_append(c, pl + skip, plen - skip);
                tcp_ooo_drain(c);
                c->ack_pending++;
                if (c->ack_pending >= 2) {
                    tcp_emit(c, 0x10 /* ACK */, NULL, 0);
                    c->ack_pending = 0;
                }
            } else {
                tcp_emit(c, 0x10 /* ACK */, NULL, 0); /* dup/keepalive ack */
            }
        } else if ((u32)diff < sizeof(c->rx_buf) && plen <= 1500) {
            bool exists = false;
            int free_slot = -1;
            for (int i = 0; i < 8; i++) {
                if (c->ooo[i].used && c->ooo[i].seq == seq) { exists = true; break; }
                if (!c->ooo[i].used && free_slot < 0) free_slot = i;
            }
            if (!exists && free_slot >= 0) {
                c->ooo[free_slot].used = true;
                c->ooo[free_slot].seq = seq;
                c->ooo[free_slot].len = (u16)plen;
                n_memcpy(c->ooo[free_slot].data, pl, plen);
            }
            tcp_emit(c, 0x10 /* ACK */, NULL, 0); /* immediate dup-ACK for fast retransmit */
            c->ack_pending = 0;
        } else {
            tcp_emit(c, 0x10 /* ACK */, NULL, 0);
            c->ack_pending = 0;
        }
    }

    if (c->open && (flags & 0x01) && (seq + (u32)plen == c->rcv_nxt)) { /* in-order FIN */
        c->rcv_nxt++;
        c->peer_fin = true;
        tcp_emit(c, 0x10 /* ACK */, NULL, 0);
        c->ack_pending = 0;
    }
}

static void net_process_frame(const u8 *frame, usize n) {
    if (n < 14) return;
    g_net.rx_pkts++;
    g_net.bytes_rx += (u64)n;

    u16 etype = be16(frame + 12);
    const u8 *pl = frame + 14;
    usize plen = n - 14;

    if (etype == 0x0806 && plen >= 28) {
        u16 op = be16(pl + 6);
        u32 sip = be32(pl + 14);
        u32 tip = be32(pl + 24);
        arp_put(sip, pl + 8);
        if (op == 1 && g_net.ip != 0 && tip == g_net.ip) {
            u8 rep[28];
            put_be16(rep + 0, 1); put_be16(rep + 2, 0x0800);
            rep[4] = 6; rep[5] = 4; put_be16(rep + 6, 2);
            n_memcpy(rep + 8, g_net.mac, 6);
            put_be32(rep + 14, g_net.ip);
            n_memcpy(rep + 18, pl + 8, 6);
            put_be32(rep + 24, sip);
            eth_send(pl + 8, 0x0806, rep, 28);
        }
        return;
    }

    if (etype == 0x0800 && plen >= 20) {
        if ((pl[0] >> 4) != 4) return;
        u8 ihl = (u8)((pl[0] & 0x0F) * 4);
        if (ihl < 20 || ihl > plen) return;
        u16 total = be16(pl + 2);
        if (total > plen) total = (u16)plen;
        if (total < ihl) return;
        u8 proto = pl[9];
        u32 sip = be32(pl + 12);
        const u8 *l4 = pl + ihl;
        usize l4_len = (usize)(total - ihl);

        if (proto == 1 && l4_len >= 8) { /* ICMP */
            if (l4[0] == 0 && g_icmp_wait && be16(l4 + 4) == g_icmp_id && be16(l4 + 6) == g_icmp_seq) {
                g_icmp_got = true;
            } else if (l4[0] == 8 && g_net.ip != 0 && !g_in_arp_lookup) {
                u8 rep[1480];
                if (l4_len <= sizeof(rep)) {
                    n_memcpy(rep, l4, l4_len);
                    rep[0] = 0; put_be16(rep + 2, 0);
                    put_be16(rep + 2, ip_checksum(rep, l4_len));
                    ipv4_send(sip, 1, rep, l4_len, NULL);
                }
            }
        } else if (proto == 17 && l4_len >= 8) { /* UDP */
            u16 sport = be16(l4 + 0);
            u16 dport = be16(l4 + 2);
            u16 ulen = be16(l4 + 4);
            if (ulen >= 8 && ulen <= l4_len && g_udp_wait && dport == g_udp_dport) {
                usize copy = (usize)(ulen - 8);
                if (copy > sizeof(g_udp_buf)) copy = sizeof(g_udp_buf);
                n_memcpy(g_udp_buf, l4 + 8, copy);
                g_udp_src_ip = sip;
                g_udp_sport = sport;
                g_udp_len = (u32)copy;
                g_udp_got = true;
            }
        } else if (proto == 6 && !g_in_arp_lookup) { /* TCP */
            tcp_handle_rx(sip, l4, l4_len);
        }
    }
}

void net_poll_once(u64 timeout_ms) {
    if (!g_net.has_nic) { if (timeout_ms) sys_sleep_ms(timeout_ms > 20 ? 20 : timeout_ms); return; }
    u8 frame[1600];
    i64 n = sys_net_rx(INIT_CAP_SYSINFO, frame, sizeof(frame), timeout_ms);
    if (n >= 14) {
        net_process_frame(frame, (usize)n);
        for (int burst = 0; burst < 31 && !g_udp_got && !g_icmp_got; burst++) {
            i64 nb = sys_net_rx(INIT_CAP_SYSINFO, frame, sizeof(frame), 0);
            if (nb < 14) break;
            net_process_frame(frame, (usize)nb);
        }
    }
    if (!g_in_arp_lookup) {
        for (int i = 0; i < NET_MAX_TCPS; i++) {
            TcpConn *c = g_tcps[i];
            if (c && c->open && c->ack_pending > 0) {
                c->ack_pending = 0;
                tcp_emit(c, 0x10 /* ACK */, NULL, 0);
            }
        }
    }
}

/* ---- DHCP Client ---- */
static void dhcp_build(u8 *b, u32 xid, u8 msg_type, u16 flags, u32 req_ip, u32 srv_ip, usize *out_len) {
    n_memset(b, 0, 300);
    b[0] = 1; b[1] = 1; b[2] = 6; b[3] = 0;
    put_be32(b + 4, xid);
    put_be16(b + 10, flags);
    n_memcpy(b + 28, g_net.mac, 6);
    b[236] = 99; b[237] = 130; b[238] = 83; b[239] = 99;
    usize p = 240;
    b[p++] = 53; b[p++] = 1; b[p++] = msg_type;
    if (req_ip) { b[p++] = 50; b[p++] = 4; put_be32(b + p, req_ip); p += 4; }
    if (srv_ip) { b[p++] = 54; b[p++] = 4; put_be32(b + p, srv_ip); p += 4; }
    b[p++] = 55; b[p++] = 3; b[p++] = 1; b[p++] = 3; b[p++] = 6; /* mask, router, DNS */
    b[p++] = 255;
    *out_len = p;
}

static bool dhcp_parse(const u8 *b, usize len, u32 xid, u8 want_type,
                       u32 *out_yi, u32 *out_mask, u32 *out_gw, u32 *out_dns, u32 *out_srv,
                       u8 *out_mtype) {
    if (out_mtype) *out_mtype = 0;
    if (len < 244 || b[0] != 2 || be32(b + 4) != xid) return false;
    if (b[236] != 99 || b[237] != 130 || b[238] != 83 || b[239] != 99) return false;
    u32 yi = be32(b + 16), mask = 0, gw = 0, dns = 0, srv = 0;
    u8 mtype = 0;
    usize p = 240;
    while (p < len && b[p] != 255) {
        u8 opt = b[p++];
        if (opt == 0) continue;
        if (p >= len) break;
        u8 ol = b[p++];
        if (p + ol > len) break;
        if (opt == 53 && ol >= 1) mtype = b[p];
        else if (opt == 1 && ol >= 4) mask = be32(b + p);
        else if (opt == 3 && ol >= 4) gw = be32(b + p);
        else if (opt == 6 && ol >= 4) dns = be32(b + p);
        else if (opt == 54 && ol >= 4) srv = be32(b + p);
        p += ol;
    }
    if (out_mtype) *out_mtype = mtype;
    if (mtype != want_type) return false;
    if (out_yi) *out_yi = yi;
    if (out_mask) *out_mask = mask;
    if (out_gw) *out_gw = gw;
    if (out_dns) *out_dns = dns;
    if (out_srv) *out_srv = srv;
    return true;
}

bool net_dhcp_acquire(void) {
    if (!g_net.has_nic) return false;
    u32 xid = 0x0117E001U;
    u8 xbuf[4] = {0};
    if (sys_entropy(xbuf, 4) == 4) {
        u32 rx = be32(xbuf);
        if (rx != 0) xid = rx;
    }
    u8 pkt[320];
    usize plen = 0;

    g_udp_wait = true; g_udp_dport = 68; g_udp_got = false;
    for (int attempt = 0; attempt < 3; attempt++) {
        u16 flags = (attempt == 1) ? 0x8000U : 0x0000U;
        dhcp_build(pkt, xid, 1 /* DISCOVER */, flags, 0, 0, &plen);
        udp_send(0xFFFFFFFFU, 68, 67, pkt, plen, true);
        u64 dl = sys_get_time_ns() + 1200000000ULL;
        u32 yi = 0, mask = 0, gw = 0, dns = 0, srv = 0;
        while (sys_get_time_ns() < dl) {
            net_poll_once(20);
            if (g_udp_got) {
                g_udp_got = false;
                u8 mt = 0;
                if (dhcp_parse(g_udp_buf, g_udp_len, xid, 2 /* OFFER */, &yi, &mask, &gw, &dns, &srv, &mt)) {
                    dhcp_build(pkt, xid, 3 /* REQUEST */, flags, yi, srv, &plen);
                    udp_send(0xFFFFFFFFU, 68, 67, pkt, plen, true);
                    u64 dl2 = sys_get_time_ns() + 1200000000ULL;
                    while (sys_get_time_ns() < dl2) {
                        net_poll_once(20);
                        if (g_udp_got) {
                            g_udp_got = false;
                            u8 mt2 = 0;
                            if (dhcp_parse(g_udp_buf, g_udp_len, xid, 5 /* ACK */, &yi, &mask, &gw, &dns, &srv, &mt2)) {
                                g_net.ip = yi;
                                g_net.mask = mask ? mask : 0xFFFFFF00U;
                                g_net.gateway = gw;
                                g_net.dns = dns ? dns : gw;
                                g_net.dhcp_ok = true;
                                g_udp_wait = false;
                                return true;
                            }
                            if (mt2 == 6 /* NAK */) break;
                        }
                    }
                }
            }
        }
    }
    g_udp_wait = false;
    return false;
}

/* ---- ICMP Ping ---- */
bool net_ping(u32 dst_ip, u32 *out_rtt_ms) {
    if (!g_net.has_nic || !g_net.ip) return false;
    u8 req[40];
    n_memset(req, 0, sizeof(req));
    req[0] = 8; req[1] = 0;
    u16 id = 0x0117, seq = (u16)(g_ip_id & 0xFFFFU);
    put_be16(req + 4, id);
    put_be16(req + 6, seq);
    for (int i = 8; i < 40; i++) req[i] = (u8)('A' + (i % 26));
    put_be16(req + 2, ip_checksum(req, sizeof(req)));

    g_icmp_wait = true; g_icmp_id = id; g_icmp_seq = seq; g_icmp_got = false;
    u64 t0 = sys_get_time_ns();
    if (!ipv4_send(dst_ip, 1, req, sizeof(req), NULL)) { g_icmp_wait = false; return false; }

    u64 dl = t0 + 1500000000ULL;
    while (sys_get_time_ns() < dl) {
        net_poll_once(10);
        if (g_icmp_got) {
            if (out_rtt_ms) *out_rtt_ms = (u32)((sys_get_time_ns() - t0) / 1000000ULL);
            g_icmp_wait = false;
            return true;
        }
    }
    g_icmp_wait = false;
    return false;
}

/* ---- DNS Resolver (UDP:53 A-record) ---- */
static usize dns_skip_name(const u8 *b, usize len, usize off) {
    for (int guard = 0; guard < 64 && off < len; guard++) {
        u8 l = b[off];
        if (l == 0) return off + 1;
        if ((l & 0xC0) == 0xC0) return (off + 2 <= len) ? off + 2 : len;
        if (off + 1 + l > len) return len;
        off += 1 + l;
    }
    return len;
}

bool net_dns_resolve(const char *host, u32 *out_ip) {
    if (net_parse_ipv4(host, out_ip)) return true;
    if (!g_net.has_nic || !g_net.dns) return false;

    u64 now = sys_get_time_ns();
    usize hlen = n_strlen(host);
    for (int i = 0; i < 8; i++) {
        if (g_dns_cache[i].valid && now < g_dns_cache[i].expire_ns &&
            n_strlen(g_dns_cache[i].host) == hlen &&
            n_strcasecmp_n(g_dns_cache[i].host, host, hlen) == 0) {
            *out_ip = g_dns_cache[i].ip;
            return true;
        }
    }

    u32 servers[4] = { g_net.dns, g_net.dns, 0x01010101U, 0x08080808U };
    u64 dns_dl = now + 3200000000ULL;
    for (int round = 0; round < 4; round++) {
        u64 rnow = sys_get_time_ns();
        if (rnow >= dns_dl) break;
        u32 srv = servers[round];
        if (round >= 2 && (g_net.gateway == 0 || srv == g_net.dns)) continue;

        u8 q[256];
        n_memset(q, 0, sizeof(q));
        u8 trnd[2] = {0};
        u16 tid = (u16)(0x5500U + ((g_ip_id++ * 31U) & 0x0FFFU));
        if (sys_entropy(trnd, 2) == 2) tid = be16(trnd);
        put_be16(q + 0, tid);
        put_be16(q + 2, 0x0100); /* RD=1 */
        put_be16(q + 4, 1);      /* QDCOUNT=1 */
        usize p = 12;
        const char *s = host;
        bool name_ok = true;
        while (*s) {
            const char *dot = s;
            while (*dot && *dot != '.') dot++;
            usize ll = (usize)(dot - s);
            if (ll == 0) {
                if (*dot == '.' && dot[1] == 0) break; /* allow trailing root dot */
                name_ok = false; break;
            }
            if (ll > 63 || p + 1 + ll + 5 > sizeof(q)) { name_ok = false; break; }
            q[p++] = (u8)ll;
            n_memcpy(q + p, s, ll); p += ll;
            s = *dot ? dot + 1 : dot;
        }
        if (!name_ok || p == 12) continue;
        q[p++] = 0;
        put_be16(q + p, 1); p += 2; /* A */
        put_be16(q + p, 1); p += 2; /* IN */

        u16 sport = g_ephem_port++;
        if (g_ephem_port > 62000) g_ephem_port = 49152;
        g_udp_wait = true; g_udp_dport = sport; g_udp_got = false;
        if (!udp_send(srv, sport, 53, q, p, false)) { g_udp_wait = false; continue; }

        u64 dl = sys_get_time_ns() + 650000000ULL;
        if (dl > dns_dl) dl = dns_dl;
        while (sys_get_time_ns() < dl) {
            net_poll_once(15);
            if (g_udp_got) {
                g_udp_got = false;
                if (g_udp_src_ip != srv || g_udp_sport != 53U) continue;
                if (g_udp_len >= 12 && be16(g_udp_buf) == tid) {
                    u16 flags = be16(g_udp_buf + 2);
                    if ((flags & 0x8000U) == 0) continue; /* not a response */
                    if ((flags & 0x0200U) != 0) break;    /* truncated (TC=1), try next server */
                    u8 rcode = (u8)(flags & 0x0FU);
                    u16 qd = be16(g_udp_buf + 4);
                    u16 an = be16(g_udp_buf + 6);
                    if (rcode != 0 || an == 0) break; /* immediately try next server */
                    usize off = 12;
                    for (u16 i = 0; i < qd && off + 4 <= g_udp_len; i++) {
                        off = dns_skip_name(g_udp_buf, g_udp_len, off) + 4;
                    }
                    for (u16 i = 0; i < an && off + 10 <= g_udp_len; i++) {
                        off = dns_skip_name(g_udp_buf, g_udp_len, off);
                        if (off + 10 > g_udp_len) break;
                        u16 rtype = be16(g_udp_buf + off);
                        u16 rclass = be16(g_udp_buf + off + 2);
                        u32 ttl_s = be32(g_udp_buf + off + 4);
                        u16 rdlen = be16(g_udp_buf + off + 8);
                        off += 10;
                        if (rtype == 1 && rclass == 1 && rdlen == 4 && off + 4 <= g_udp_len) {
                            u32 resolved = be32(g_udp_buf + off);
                            if (ttl_s < 30U) ttl_s = 30U;
                            if (ttl_s > 3600U) ttl_s = 3600U;
                            *out_ip = resolved;
                            DnsCacheEntry *ce = &g_dns_cache[g_dns_cache_next++ & 7U];
                            ce->valid = true;
                            n_strcpy_lim(ce->host, host, sizeof(ce->host));
                            ce->ip = resolved;
                            ce->expire_ns = sys_get_time_ns() + (u64)ttl_s * 1000000000ULL;
                            g_udp_wait = false;
                            return true;
                        }
                        off += rdlen;
                    }
                    break;
                }
            }
        }
        g_udp_wait = false;
    }
    return false;
}

/* ---- TCP Client ---- */
bool tcp_connect(TcpConn *c, u32 dst_ip, u16 dst_port, u32 timeout_ms) {
    n_memset(c, 0, sizeof(*c));
    c->local_ip = g_net.ip;
    c->remote_ip = dst_ip;
    c->local_port = g_ephem_port++;
    if (g_ephem_port > 62000) g_ephem_port = 49152;
    c->remote_port = dst_port;

    int slot = -1;
    for (int i = 0; i < NET_MAX_TCPS; i++) {
        if (!g_tcps[i]) { slot = i; break; }
    }
    if (slot < 0) return false;

    u8 rnd[4];
    sys_entropy(rnd, 4);
    c->snd_nxt = le32(rnd);
    c->snd_una = c->snd_nxt;
    g_tcps[slot] = c;

    u64 dl = sys_get_time_ns() + (u64)timeout_ms * 1000000ULL;
    u64 last_syn = 0;
    while (sys_get_time_ns() < dl) {
        u64 now = sys_get_time_ns();
        if (now - last_syn > 800000000ULL) {
            tcp_emit(c, 0x02 /* SYN */, NULL, 0);
            last_syn = now;
        }
        net_poll_once(10);
        if (c->open) return true;
        if (c->rst) break;
    }
    g_tcps[slot] = NULL;
    return false;
}

i64 tcp_send(TcpConn *c, const u8 *data, usize len) {
    if (!c->open) return -1;
    usize sent = 0;
    while (sent < len && c->open) {
        usize chunk = len - sent;
        if (chunk > 1360) chunk = 1360;
        u64 wdl = sys_get_time_ns() + 4000000000ULL;
        while (c->open && c->tx_unacked_len + chunk > sizeof(c->tx_unacked)) {
            if (sys_get_time_ns() >= wdl) return (sent > 0) ? (i64)sent : -1;
            tcp_maybe_retransmit(c);
            net_poll_once(10);
        }
        if (!c->open) break;
        if (c->tx_unacked_len == 0) c->tx_unacked_seq = c->snd_una;
        n_memcpy(c->tx_unacked + c->tx_unacked_len, data + sent, chunk);
        c->tx_unacked_len += (u32)chunk;
        tcp_emit(c, 0x18 /* PSH|ACK */, data + sent, chunk);
        c->snd_nxt += (u32)chunk;
        c->last_tx_ns = sys_get_time_ns();
        sent += chunk;
        net_poll_once(2);
    }
    return (i64)sent;
}

i64 tcp_recv(TcpConn *c, u8 *out, usize max_len, u32 timeout_ms) {
    u64 dl = sys_get_time_ns() + (u64)timeout_ms * 1000000ULL;
    while (c->rx_count == 0) {
        if (c->rst && !c->peer_fin) return -1;
        if (!c->open || c->peer_fin) return 0;
        if (sys_get_time_ns() >= dl) return -2; /* timeout */
        tcp_maybe_retransmit(c);
        net_poll_once(10);
    }
    bool was_full = (c->rx_count >= sizeof(c->rx_buf) - 1460);
    usize n = 0;
    while (n < max_len && c->rx_count > 0) {
        out[n++] = c->rx_buf[c->rx_head];
        c->rx_head = (c->rx_head + 1) % sizeof(c->rx_buf);
        c->rx_count--;
    }
    tcp_ooo_drain(c);
    if (was_full && c->open && c->rx_count < sizeof(c->rx_buf) - 1460) {
        tcp_emit(c, 0x10 /* ACK window update */, NULL, 0);
    }
    return (i64)n;
}

void tcp_close(TcpConn *c) {
    if (c->open && !c->rst) {
        tcp_emit(c, 0x11 /* FIN|ACK */, NULL, 0);
        c->snd_nxt++;
        net_poll_once(20);
    }
    c->open = false;
    for (int i = 0; i < NET_MAX_TCPS; i++) {
        if (g_tcps[i] == c) g_tcps[i] = NULL;
    }
}
