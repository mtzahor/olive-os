#include "rtw89_probe.h"
#include "rtw89.h"
#include "e1000.h"
#include "sched/sched.h"
#include "time/timer.h"
#include "console/kprintf.h"
#include "lib/string.h"

void net_hw_init(u64 rtw_fw_phys, u64 rtw_fw_size) {
    (void)e1000_init();
    rtw89_init(rtw_fw_phys, rtw_fw_size);
    rtw89_start_bg_thread();
    if (!e1000_present() && !rtw89_state()->found) {
        kprintf("[NET]  No active Ethernet NIC found\n");
    }
}

void net_hw_info(OliveNetInfo *out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));
    if (e1000_present()) {
        out->has_nic = 1;
        out->link_up = e1000_link_up() ? 1 : 0;
        e1000_get_mac(out->mac);
        out->nic_vid = e1000_vendor_id();
        out->nic_pid = e1000_device_id();
        out->tx_packets = e1000_tx_packets();
        out->rx_packets = e1000_rx_packets();
        strncpy(out->nic_name, e1000_name(), sizeof(out->nic_name) - 1);
    } else if (rtw89_state()->found) {
        const Rtw89State *rs = rtw89_state();
        out->has_nic = 1;
        out->link_up = rtw89_link_up() ? 1 : 0;
        memcpy(out->mac, rs->mac, 6);
        out->nic_vid = rs->vid;
        out->nic_pid = rs->pid;
        out->tx_packets = rs->tx_pkts;
        out->rx_packets = rs->rx_data_pkts;
        strncpy(out->nic_name, "Realtek RTL8851BE WiFi", sizeof(out->nic_name) - 1);
    } else {
        strncpy(out->nic_name, "No wired NIC", sizeof(out->nic_name) - 1);
    }
    rtw89_fill_net_info(out);
}

i64 net_hw_tx(const u8 *frame, usize len) {
    if (e1000_present()) return e1000_tx(frame, len);
    if (rtw89_link_up()) return rtw89_eth_tx(frame, len);
    return -1;
}

i64 net_hw_rx(u8 *out, usize max_len, u64 timeout_ms) {
    if (!e1000_present()) {
        if (!rtw89_link_up()) {
            if (timeout_ms > 0) sched_sleep_ms(timeout_ms > 50 ? 50 : timeout_ms);
            return 0;
        }
        i64 wn = rtw89_eth_rx(out, max_len);
        if (wn > 0 || timeout_ms == 0) return wn;
        if (timeout_ms > 200) timeout_ms = 200;
        u64 wdl = timer_now_ns() + timeout_ms * 1000000ULL;
        for (;;) {
            u64 now = timer_now_ns();
            if (now >= wdl) break;
            u64 rem = (wdl - now + 999999ULL) / 1000000ULL;
            if (rem > 2) rem = 2;
            if (rem == 0) rem = 1;
            sched_sleep_ms(rem);
            wn = rtw89_eth_rx(out, max_len);
            if (wn > 0) return wn;
        }
        return 0;
    }
    i64 n = e1000_rx(out, max_len);
    if (n > 0 || timeout_ms == 0) return n;
    if (timeout_ms > 200) timeout_ms = 200;

    u64 deadline = timer_now_ns() + timeout_ms * 1000000ULL;
    for (;;) {
        u64 now = timer_now_ns();
        if (now >= deadline) break;
        u64 rem = (deadline - now + 999999ULL) / 1000000ULL;
        if (rem > 10) rem = 10;
        if (rem == 0) rem = 1;
        sched_sleep_ms(rem);
        n = e1000_rx(out, max_len);
        if (n > 0) return n;
    }
    return 0;
}

static usize n_str(char *b, usize p, usize c, const char *s) {
    while (*s && p + 1 < c) b[p++] = *s++;
    return p;
}

static usize n_u64(char *b, usize p, usize c, u64 v) {
    char t[24]; int n = 0;
    if (v == 0) t[n++] = '0';
    else while (v > 0) { t[n++] = (char)('0' + (v % 10)); v /= 10; }
    while (n > 0 && p + 1 < c) b[p++] = t[--n];
    return p;
}

static usize n_hex(char *b, usize p, usize c, u64 v, int w) {
    static const char h[] = "0123456789abcdef";
    for (int i = w - 1; i >= 0 && p + 1 < c; i--) b[p++] = h[(v >> (i * 4)) & 0xF];
    return p;
}

u32 net_hw_status_text(char *buf, usize max_len) {
    if (!buf || max_len < 2) return 0;
    usize p = 0;
    if (e1000_present()) {
        u8 mac[6];
        e1000_get_mac(mac);
        p = n_str(buf, p, max_len, "Ethernet: ");
        p = n_str(buf, p, max_len, e1000_name());
        p = n_str(buf, p, max_len, e1000_link_up() ? "  [LINK UP]\n  MAC: " : "  [NO LINK]\n  MAC: ");
        for (int i = 0; i < 6; i++) {
            if (i) p = n_str(buf, p, max_len, ":");
            p = n_hex(buf, p, max_len, mac[i], 2);
        }
        p = n_str(buf, p, max_len, "  TX=");
        p = n_u64(buf, p, max_len, e1000_tx_packets());
        p = n_str(buf, p, max_len, "  RX=");
        p = n_u64(buf, p, max_len, e1000_rx_packets());
        p = n_str(buf, p, max_len, "\n");
    } else {
        p = n_str(buf, p, max_len, "Ethernet: no supported NIC\n");
    }
    p += rtw89_status_text(buf + p, max_len - p);
    buf[p] = 0;
    return (u32)p;
}
