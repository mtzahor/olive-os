#include "app_sdk.h"

/* Isolated Ring 3 Wi-Fi Selector & Connection Manager (APP_WIFI).
 * - Saves profiles strictly in RAMFS (/etc/wifi.conf, mode 0600).
 * - NEVER logs or prints Wi-Fi passwords to console, klog, or toast messages. */

#define WIFI_CONF_PATH     "etc/wifi.conf"
#define WIFI_MAX_APS       32
#define WIFI_MAX_PROFILES  16

#define WIFI_TAB_NEARBY    0
#define WIFI_TAB_SAVED     1
#define WIFI_TAB_MANUAL    2

#define SEC_OPEN           0
#define SEC_WEP            1
#define SEC_WPA            2
#define SEC_WPA2           3
#define SEC_WPA3           4
#define SEC_WPA2_WPA3      5

typedef struct {
    char ssid[33];
    i32  rssi_dbm;
    u8   channel;
    u8   sec;
    u8   hidden;
    u8   pad;
    char sec_str[10];
} WifiScanAp;

typedef struct {
    char ssid[33];
    char pass[65];
    u8   sec;
    u8   auto_connect;
} WifiSavedProfile;

static WifiScanAp       g_aps[WIFI_MAX_APS];
static int              g_ap_count = 0;
static WifiSavedProfile g_profs[WIFI_MAX_PROFILES];
static int              g_prof_count = 0;

static OliveWifiCtl     g_wstat;
static OliveNetStatus   g_nstat;

static int  g_tab = WIFI_TAB_NEARBY;
static int  g_sel_ap = -1;
static int  g_sel_prof = -1;
static int  g_hover_row = -1;
static int  g_scroll = 0;
static int  g_hover_btn = 0;

/* Inspector / manual input buffers */
static char g_in_ssid[33];
static usize g_in_ssid_len = 0;
static char g_in_pass[65];
static usize g_in_pass_len = 0;
static u8   g_manual_sec = SEC_WPA2;
static int  g_focus_field = 1; /* 0=ssid (manual), 1=pass */
static bool g_show_pass = false;
static bool g_remember = true;

static char g_msg[96];
static u8   g_msg_kind = 0; /* 0=info, 1=ok, 2=warn, 3=err */
static bool g_did_auto_scan = false;
static bool g_busy = false;
static u64  g_last_poll_ns = 0;
static u64  g_last_row_click_ns = 0;
static int  g_last_row_click_idx = -1;
static int  g_last_row_click_tab = -1;

/* Last layout rects for mouse hit-testing */
static ARect r_btn_scan, r_btn_dhcp, r_btn_disconn;
static ARect r_tab[3];
static ARect r_list_area;
static ARect r_field_ssid, r_field_pass, r_btn_eye, r_chk_remember;
static ARect r_btn_sec_wpa2, r_btn_sec_open;
static ARect r_btn_connect, r_btn_save, r_btn_forget, r_btn_browser;

static void scrub_buf(char *p, usize n) {
    volatile char *vp = (volatile char *)p;
    for (usize i = 0; i < n; i++) vp[i] = 0;
}

static bool str_eq(const char *a, const char *b) {
    while (*a && *a == *b) { a++; b++; }
    return *a == 0 && *b == 0;
}

static bool starts_with(const char *s, const char *pfx) {
    while (*pfx) { if (*s++ != *pfx++) return false; }
    return true;
}

static const char *sec_label(u8 sec) {
    switch (sec) {
    case SEC_WEP:       return "WEP";
    case SEC_WPA:       return "WPA";
    case SEC_WPA2:      return "WPA2";
    case SEC_WPA3:      return "WPA3";
    case SEC_WPA2_WPA3: return "WPA2/3";
    default:            return "OPEN";
    }
}

static u8 parse_sec_label(const char *s) {
    if (starts_with(s, "WPA2/3")) return SEC_WPA2_WPA3;
    if (starts_with(s, "WPA3"))   return SEC_WPA3;
    if (starts_with(s, "WPA2"))   return SEC_WPA2;
    if (starts_with(s, "WPA"))    return SEC_WPA;
    if (starts_with(s, "WEP"))    return SEC_WEP;
    return SEC_OPEN;
}

static int find_profile(const char *ssid) {
    if (!ssid || !ssid[0]) return -1;
    for (int i = 0; i < g_prof_count; i++) {
        if (str_eq(g_profs[i].ssid, ssid)) return i;
    }
    return -1;
}

static int hex_val(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static usize esc_field(const char *src, char *dst, usize cap) {
    static const char hx[] = "0123456789ABCDEF";
    usize p = 0;
    for (usize i = 0; src && src[i]; i++) {
        u8 c = (u8)src[i];
        if (c == '%' || c == '\t' || c == '\n' || c == '\r') {
            if (p + 3 >= cap) break;
            dst[p++] = '%';
            dst[p++] = hx[(c >> 4) & 0xFU];
            dst[p++] = hx[c & 0xFU];
        } else {
            if (p + 1 >= cap) break;
            dst[p++] = (char)c;
        }
    }
    if (cap) dst[p] = 0;
    return p;
}

static usize unesc_field(const char *src, usize slen, char *dst, usize cap) {
    usize p = 0;
    for (usize i = 0; i < slen && p + 1 < cap; i++) {
        if (src[i] == '%' && i + 2 < slen) {
            int hi = hex_val(src[i + 1]);
            int lo = hex_val(src[i + 2]);
            if (hi >= 0 && lo >= 0) {
                dst[p++] = (char)((hi << 4) | lo);
                i += 2;
                continue;
            }
        }
        dst[p++] = src[i];
    }
    if (cap) dst[p] = 0;
    return p;
}

static void set_msg(u8 kind, const char *txt) {
    g_msg_kind = kind;
    a_strcpy(g_msg, txt ? txt : "", sizeof(g_msg));
}

static void load_profiles(void) {
    char raw[4096];
    a_memset(raw, 0, sizeof(raw));
    g_prof_count = 0;
    if (!g_shm->has_ramfs) return;
    i64 n = rpc_fs_read(WIFI_CONF_PATH, raw, sizeof(raw) - 1);
    scrub_buf((char *)g_shm->rpc_buf, n > 0 ? (usize)n + 1U : 256U);
    if (n <= 0) return;

    usize i = 0;
    while (i < (usize)n && g_prof_count < WIFI_MAX_PROFILES) {
        usize ls = i;
        while (i < (usize)n && raw[i] != '\n' && raw[i] != '\r') i++;
        usize le = i;
        while (i < (usize)n && (raw[i] == '\n' || raw[i] == '\r')) i++;
        if (le == ls || raw[ls] == '#') continue;

        /* Format: <sec>\t<auto>\t<escaped_ssid>\t<escaped_pass> */
        usize t1 = ls; while (t1 < le && raw[t1] != '\t') t1++;
        if (t1 >= le) continue;
        usize t2 = t1 + 1; while (t2 < le && raw[t2] != '\t') t2++;
        if (t2 >= le) continue;
        usize t3 = t2 + 1; while (t3 < le && raw[t3] != '\t') t3++;
        if (t3 > le) continue;

        WifiSavedProfile *pr = &g_profs[g_prof_count];
        a_memset(pr, 0, sizeof(*pr));
        u8 sec = (u8)((raw[ls] >= '0' && raw[ls] <= '9') ? (raw[ls] - '0') : SEC_WPA2);
        pr->sec = sec <= SEC_WPA2_WPA3 ? sec : SEC_WPA2;
        pr->auto_connect = (raw[t1 + 1] == '1') ? 1U : 0U;
        (void)unesc_field(raw + t2 + 1, t3 - (t2 + 1), pr->ssid, sizeof(pr->ssid));
        if (t3 < le) {
            (void)unesc_field(raw + t3 + 1, le - (t3 + 1), pr->pass, sizeof(pr->pass));
        }
        if (pr->ssid[0]) g_prof_count++;
    }
    scrub_buf(raw, sizeof(raw));
}

static bool save_profiles(void) {
    if (!g_shm->has_ramfs) {
        set_msg(2, "RAMFS unavailable - cannot save profile");
        return false;
    }
    char buf[4096];
    usize p = 0;
    a_append(buf, &p, sizeof(buf), "# Olive OS Wi-Fi profiles (RAMFS only, mode 0600)\n");
    for (int i = 0; i < g_prof_count; i++) {
        const WifiSavedProfile *pr = &g_profs[i];
        char essid[128], epass[256];
        esc_field(pr->ssid, essid, sizeof(essid));
        esc_field(pr->pass, epass, sizeof(epass));
        if (p + u_strlen(essid) + u_strlen(epass) + 8 >= sizeof(buf)) break;
        buf[p++] = (char)('0' + (pr->sec <= 9 ? pr->sec : SEC_WPA2));
        buf[p++] = '\t';
        buf[p++] = pr->auto_connect ? '1' : '0';
        buf[p++] = '\t';
        a_append(buf, &p, sizeof(buf), essid);
        buf[p++] = '\t';
        a_append(buf, &p, sizeof(buf), epass);
        buf[p++] = '\n';
        buf[p] = 0;
        scrub_buf(epass, sizeof(epass));
    }
    (void)rpc_fs_mkdir("etc");
    i64 wrc = rpc_fs_write_mode(WIFI_CONF_PATH, buf, p, 0600);
    scrub_buf(buf, sizeof(buf));
    scrub_buf((char *)g_shm->rpc_buf, p < OLIVE_RPC_BUF_SZ ? p : OLIVE_RPC_BUF_SZ);
    if (wrc != OLIVE_OK) {
        set_msg(3, "Failed to save /etc/wifi.conf");
        return false;
    }
    return true;
}

static bool upsert_profile(const char *ssid, const char *pass, u8 sec) {
    if (!ssid || !ssid[0]) return false;
    int idx = find_profile(ssid);
    if (idx < 0) {
        if (g_prof_count >= WIFI_MAX_PROFILES) {
            set_msg(2, "Saved profile limit reached");
            return false;
        }
        idx = g_prof_count++;
    }
    WifiSavedProfile *pr = &g_profs[idx];
    a_memset(pr, 0, sizeof(*pr));
    a_strcpy(pr->ssid, ssid, sizeof(pr->ssid));
    if (pass && sec != SEC_OPEN) a_strcpy(pr->pass, pass, sizeof(pr->pass));
    pr->sec = sec;
    pr->auto_connect = 1;
    return save_profiles();
}

static void delete_profile_at(int idx) {
    scrub_buf(g_profs[idx].pass, sizeof(g_profs[idx].pass));
    for (int i = idx; i + 1 < g_prof_count; i++) {
        a_memcpy(&g_profs[i], &g_profs[i + 1], sizeof(WifiSavedProfile));
    }
    g_prof_count--;
    a_memset(&g_profs[g_prof_count], 0, sizeof(WifiSavedProfile));
}

static bool delete_profile(const char *ssid) {
    int idx = find_profile(ssid);
    if (idx < 0) return false;
    delete_profile_at(idx);
    if (g_sel_prof >= g_prof_count) g_sel_prof = g_prof_count - 1;
    return save_profiles();
}

static void refresh_status(void) {
    if (g_shm->has_sysinfo) {
        OliveWifiCtl st;
        a_memset(&st, 0, sizeof(st));
        st.op = OLIVE_WIFI_OP_STATUS;
        if (sys_wifi_ctl(APP_CAP_SYSINFO, &st) == OLIVE_OK) {
            a_memcpy(&g_wstat, &st, sizeof(g_wstat));
        }
    }
    if (g_shm->has_netd) {
        (void)rpc_net_status(&g_nstat);
    }
}

/* Parse lines of the form: "  CH 6  -54dBm  WPA2   aa:bb:cc:dd:ee:ff  MySSID" */
static void parse_ap_lines(const char *text) {
    if (!text) return;
    usize i = 0;
    while (text[i]) {
        usize ls = i;
        while (text[i] && text[i] != '\n' && text[i] != '\r') i++;
        usize le = i;
        while (text[i] == '\n' || text[i] == '\r') i++;

        char line[160];
        usize llen = le - ls;
        if (llen >= sizeof(line)) llen = sizeof(line) - 1;
        a_memcpy(line, text + ls, llen);
        line[llen] = 0;

        usize p = 0;
        while (line[p] == ' ') p++;
        if (line[p] != 'C' || line[p + 1] != 'H') continue;
        p += 2;
        while (line[p] == ' ') p++;
        u32 ch = 0;
        while (line[p] >= '0' && line[p] <= '9') { ch = ch * 10U + (u32)(line[p] - '0'); p++; }
        if (ch == 0 || ch > 165) continue;

        while (line[p] == ' ') p++;
        i32 sign = 1;
        if (line[p] == '-') { sign = -1; p++; }
        i32 rssi = 0;
        while (line[p] >= '0' && line[p] <= '9') { rssi = rssi * 10 + (line[p] - '0'); p++; }
        rssi *= sign;
        while (line[p] && line[p] != ' ') p++; /* skip dBm */
        while (line[p] == ' ') p++;

        char sec_s[10]; usize sp = 0;
        while (line[p] && line[p] != ' ' && sp + 1 < sizeof(sec_s)) sec_s[sp++] = line[p++];
        sec_s[sp] = 0;
        while (line[p] == ' ') p++;

        /* Skip BSSID (aa:bb:cc:dd:ee:ff) */
        while (line[p] && line[p] != ' ') p++;
        while (line[p] == ' ') p++;
        if (!line[p]) continue;

        bool hidden = str_eq(line + p, "<hidden>");
        if (hidden) continue;

        int existing = -1;
        for (int k = 0; k < g_ap_count; k++) {
            if (str_eq(g_aps[k].ssid, line + p)) { existing = k; break; }
        }
        if (existing >= 0) {
            if (rssi > g_aps[existing].rssi_dbm) {
                g_aps[existing].rssi_dbm = rssi;
                g_aps[existing].channel = (u8)ch;
                g_aps[existing].sec = parse_sec_label(sec_s);
                a_strcpy(g_aps[existing].sec_str, sec_s, sizeof(g_aps[existing].sec_str));
            }
        } else if (g_ap_count < WIFI_MAX_APS) {
            WifiScanAp *ap = &g_aps[g_ap_count++];
            a_memset(ap, 0, sizeof(*ap));
            a_strcpy(ap->ssid, line + p, sizeof(ap->ssid));
            ap->rssi_dbm = rssi;
            ap->channel = (u8)ch;
            ap->sec = parse_sec_label(sec_s);
            a_strcpy(ap->sec_str, sec_s[0] ? sec_s : sec_label(ap->sec), sizeof(ap->sec_str));
        }
    }

    /* Sort descending by RSSI */
    for (int a = 0; a < g_ap_count; a++) {
        for (int b = a + 1; b < g_ap_count; b++) {
            if (g_aps[b].rssi_dbm > g_aps[a].rssi_dbm) {
                WifiScanAp tmp;
                a_memcpy(&tmp, &g_aps[a], sizeof(tmp));
                a_memcpy(&g_aps[a], &g_aps[b], sizeof(tmp));
                a_memcpy(&g_aps[b], &tmp, sizeof(tmp));
            }
        }
    }
}

static void load_cached_aps(void) {
    if (!g_shm->has_sysinfo) return;
    char buf[2048];
    a_memset(buf, 0, sizeof(buf));
    if (sys_diag_text(APP_CAP_SYSINFO, OLIVE_DIAG_NET, buf, sizeof(buf) - 1) > 0) {
        g_ap_count = 0;
        parse_ap_lines(buf);
    }
}

static void select_ssid_for_inspector(const char *ssid, u8 sec) {
    a_strcpy(g_in_ssid, ssid ? ssid : "", sizeof(g_in_ssid));
    g_in_ssid_len = u_strlen(g_in_ssid);
    scrub_buf(g_in_pass, sizeof(g_in_pass));
    g_in_pass_len = 0;
    g_manual_sec = sec;

    int pi = find_profile(ssid);
    if (pi >= 0) {
        a_strcpy(g_in_pass, g_profs[pi].pass, sizeof(g_in_pass));
        g_in_pass_len = u_strlen(g_in_pass);
        g_remember = true;
    }
    g_focus_field = (sec == SEC_OPEN) ? 0 : 1;
}

static void paint_now(void) {
    if (g_w > 0 && g_h > 0 && app_wifi_cb()->draw) {
        agfx_reset_clip();
        agfx_clear(0);
        app_wifi_cb()->draw(g_w, g_h);
        u32 *shm_px = (u32 *)((u8 *)g_shm + OLIVE_SHM_PIXEL_OFF);
        if (g_px != shm_px) {
            usize row_bytes = (usize)g_w * 4U;
            for (i32 y = 0; y < g_h; y++) {
                a_memcpy(shm_px + (usize)y * (usize)g_stride, g_px + (usize)y * (usize)g_stride, row_bytes);
            }
        }
        app_commit();
    }
}

static void do_scan(void) {
    if (g_busy) return;
    if (!g_shm->has_sysinfo || !g_wstat.hw_ready) {
        set_msg(2, g_wstat.hw_found ? "Wi-Fi hardware not ready yet" : "No Wi-Fi adapter detected (Ethernet / QEMU mode)");
        app_request_redraw();
        return;
    }
    g_busy = true;
    set_msg(0, "Scanning 2.4 GHz channels 1-13...");
    paint_now();

    char buf[2048];
    a_memset(buf, 0, sizeof(buf));
    i64 n = sys_diag_text(APP_CAP_SYSINFO, OLIVE_DIAG_WIFI_SCAN, buf, sizeof(buf) - 1);
    g_busy = false;
    if (n > 0) {
        g_ap_count = 0;
        parse_ap_lines(buf);
        if (g_ap_count > 0 && g_sel_ap < 0) {
            g_sel_ap = 0;
            select_ssid_for_inspector(g_aps[0].ssid, g_aps[0].sec);
        }
        char m[48]; usize mp = 0;
        a_append(m, &mp, sizeof(m), "Found ");
        mp += a_fmt_u64(m + mp, sizeof(m) - mp, (u64)g_ap_count);
        a_append(m, &mp, sizeof(m), " nearby network(s)");
        set_msg(g_ap_count > 0 ? 1 : 2, m);
    } else {
        set_msg(3, "Wi-Fi scan failed");
    }
    refresh_status();
    app_request_redraw();
}

static void current_target(char out_ssid[33], u8 *out_sec) {
    out_ssid[0] = 0;
    *out_sec = g_manual_sec;
    if (g_tab == WIFI_TAB_NEARBY && g_sel_ap >= 0 && g_sel_ap < g_ap_count) {
        a_strcpy(out_ssid, g_aps[g_sel_ap].ssid, 33);
        *out_sec = g_aps[g_sel_ap].sec;
    } else if (g_tab == WIFI_TAB_SAVED && g_sel_prof >= 0 && g_sel_prof < g_prof_count) {
        a_strcpy(out_ssid, g_profs[g_sel_prof].ssid, 33);
        *out_sec = g_profs[g_sel_prof].sec;
    } else if (g_in_ssid[0]) {
        a_strcpy(out_ssid, g_in_ssid, 33);
        *out_sec = g_manual_sec;
    }
}

static void do_save_only(void) {
    char ssid[33]; u8 sec = SEC_WPA2;
    current_target(ssid, &sec);
    if (!ssid[0]) { set_msg(2, "Select or enter a network name first"); app_request_redraw(); return; }
    if (sec != SEC_OPEN && (g_in_pass_len < 8 || g_in_pass_len > 63)) {
        set_msg(2, "WPA2 password must be 8-63 characters");
        app_request_redraw();
        return;
    }
    if (upsert_profile(ssid, g_in_pass, sec)) {
        set_msg(1, "Saved profile to /etc/wifi.conf (0600)");
        app_toast("Wi-Fi profile saved");
    }
    app_request_redraw();
}

static void do_forget(const char *ssid) {
    if (!ssid || !ssid[0]) return;
    if (delete_profile(ssid)) {
        scrub_buf(g_in_pass, sizeof(g_in_pass));
        g_in_pass_len = 0;
        set_msg(0, "Forgot saved network profile");
        app_toast("Wi-Fi profile removed");
    }
    app_request_redraw();
}

static void do_dhcp(void) {
    if (g_busy || !g_shm->has_netd) return;
    g_busy = true;
    set_msg(0, "Acquiring DHCP lease...");
    paint_now();
    OliveNetStatus ns; char derr[64]; a_memset(derr, 0, sizeof(derr));
    bool ok = rpc_net_dhcp(&ns, derr, sizeof(derr));
    g_busy = false;
    if (ok) {
        a_memcpy(&g_nstat, &ns, sizeof(g_nstat));
        char ip_s[20], m[64]; usize mp = 0;
        a_fmt_ipv4(ns.ip, ip_s, sizeof(ip_s));
        a_append(m, &mp, sizeof(m), "DHCP lease ready: ");
        a_append(m, &mp, sizeof(m), ip_s);
        set_msg(1, m);
    } else {
        set_msg(3, derr[0] ? derr : "DHCP failed");
    }
    app_request_redraw();
}

static void do_disconnect(void) {
    if (g_busy) return;
    OliveWifiCtl ctl;
    a_memset(&ctl, 0, sizeof(ctl));
    ctl.op = OLIVE_WIFI_OP_DISCONNECT;
    (void)rpc_wifi_ctl(&ctl);
    refresh_status();
    set_msg(0, ctl.status[0] ? ctl.status : "Disconnected");
    app_toast("Wi-Fi disconnected");
    app_request_redraw();
}

static void do_connect(void) {
    if (g_busy) return;
    char ssid[33]; u8 sec = SEC_WPA2;
    current_target(ssid, &sec);
    if (!ssid[0]) { set_msg(2, "Select or enter a network name"); app_request_redraw(); return; }
    if (sec == SEC_WPA3) {
        set_msg(2, "WPA3-SAE only is not supported yet (use WPA2 or WPA2/3)");
        app_request_redraw();
        return;
    }
    if (sec != SEC_OPEN && (g_in_pass_len < 8 || g_in_pass_len > 63)) {
        set_msg(2, "WPA2 password must be 8-63 characters");
        app_request_redraw();
        return;
    }

    if (g_remember) {
        (void)upsert_profile(ssid, g_in_pass, sec);
    }
    if (!g_wstat.hw_ready) {
        set_msg(2, g_remember ? "Profile saved (no Wi-Fi hardware to connect)" : "No Wi-Fi hardware ready");
        app_request_redraw();
        return;
    }

    g_busy = true;
    set_msg(0, "Connecting & completing WPA2 handshake...");
    paint_now();

    OliveWifiCtl ctl;
    a_memset(&ctl, 0, sizeof(ctl));
    ctl.op = OLIVE_WIFI_OP_CONNECT;
    a_strcpy(ctl.ssid, ssid, sizeof(ctl.ssid));
    if (sec != SEC_OPEN) a_strcpy(ctl.pass, g_in_pass, sizeof(ctl.pass));
    i64 rc = rpc_wifi_ctl(&ctl);
    scrub_buf(ctl.pass, sizeof(ctl.pass));
    g_busy = false;

    if (rc != OLIVE_OK) {
        set_msg(3, ctl.status[0] ? ctl.status : "Connection failed");
        refresh_status();
        app_request_redraw();
        return;
    }

    set_msg(0, "Connected! Requesting DHCP lease...");
    paint_now();
    refresh_status();
    if (g_shm->has_netd) {
        OliveNetStatus ns; char derr[64]; a_memset(derr, 0, sizeof(derr));
        if (rpc_net_dhcp(&ns, derr, sizeof(derr))) {
            a_memcpy(&g_nstat, &ns, sizeof(g_nstat));
            char ip_s[20], m[64]; usize mp = 0;
            a_fmt_ipv4(ns.ip, ip_s, sizeof(ip_s));
            a_append(m, &mp, sizeof(m), "Online on ");
            a_append(m, &mp, sizeof(m), ssid);
            a_append(m, &mp, sizeof(m), "  ");
            a_append(m, &mp, sizeof(m), ip_s);
            set_msg(1, m);
            app_toast("Wi-Fi connected");
        } else {
            set_msg(2, derr[0] ? derr : "Associated, but DHCP failed");
        }
    } else {
        set_msg(1, "Wi-Fi associated");
    }
    app_request_redraw();
}

static int rssi_bars(i32 rssi) {
    if (rssi >= -55) return 4;
    if (rssi >= -67) return 3;
    if (rssi >= -78) return 2;
    if (rssi >= -90) return 1;
    return 1;
}

static void draw_signal_bars(i32 x, i32 y, i32 bars, u32 active_col) {
    for (int i = 0; i < 4; i++) {
        i32 bh = 5 + i * 3;
        u32 col = (i < bars) ? active_col : g_th->track_bg;
        agfx_fill_rrect(x + i * 5, y + 14 - bh, 3, bh, 1, col);
    }
}

static void draw_arc_seg(i32 cx, i32 cy, float rad, float half_deg, u32 col, i32 thick) {
    const float DEG2RAD = 3.14159265f / 180.0f;
    const int steps = 12;
    i32 px0 = 0, py0 = 0;
    for (int i = 0; i <= steps; i++) {
        float ang = (-half_deg + (2.0f * half_deg * (float)i) / (float)steps) * DEG2RAD;
        i32 px = cx + (i32)(rad * a_sinf(ang));
        i32 py = cy - (i32)(rad * a_cosf(ang));
        if (i > 0) agfx_draw_line(px0, py0, px, py, col, thick);
        px0 = px;
        py0 = py;
    }
}

static void draw_wifi_glyph(i32 cx, i32 cy, u32 col) {
    i32 by = cy + 9;
    draw_arc_seg(cx, by, 14.0f, 46.0f, col, 2);
    draw_arc_seg(cx, by, 9.0f, 46.0f, col, 2);
    draw_arc_seg(cx, by, 4.5f, 44.0f, col, 2);
    agfx_fill_circle(cx, by - 1, 2, col);
}

static void draw_pill(i32 x, i32 y, const char *txt, u32 bg, u32 fg, i32 *out_w) {
    i32 pw = agfx_text_w(&g_font_ui12, txt) + 12;
    agfx_fill_rrect(x, y, pw, 18, 6, bg);
    agfx_draw_text_center(&g_font_ui12, (ARect){ x, y, pw, 18 }, txt, fg);
    if (out_w) *out_w = pw;
}

static void draw_input_box(ARect r, const char *text, bool masked, bool focused, const char *placeholder) {
    agfx_fill_rrect(r.x, r.y, r.w, r.h, 8, g_th->term_bg);
    agfx_stroke_rrect(r.x, r.y, r.w, r.h, 8, focused ? g_th->accent : g_th->border_subtle);
    i32 ty = r.y + (r.h - g_font_ui14.line_height) / 2;
    if (!text || !text[0]) {
        agfx_draw_text_trunc(&g_font_ui14, r.x + 10, ty, r.w - 20, placeholder, g_th->text_muted);
        if (focused) agfx_fill_rect(r.x + 10, r.y + 8, 2, r.h - 16, g_th->accent);
        return;
    }
    if (masked) {
        usize n = u_strlen(text);
        i32 dx = r.x + 12;
        i32 cy = r.y + r.h / 2;
        i32 max_dots = (r.w - 24) / 9;
        if ((i32)n > max_dots) n = (usize)(max_dots > 0 ? max_dots : 0);
        for (usize i = 0; i < n; i++) {
            agfx_fill_circle(dx + (i32)i * 9, cy, 3, g_th->text_primary);
        }
        if (focused) {
            i32 cx = dx + (i32)n * 9 + 2;
            if (cx < r.x + r.w - 6) agfx_fill_rect(cx, r.y + 8, 2, r.h - 16, g_th->accent);
        }
    } else {
        agfx_draw_text_trunc(&g_font_ui14, r.x + 10, ty, r.w - 20, text, g_th->text_primary);
        if (focused) {
            i32 tw = agfx_text_w(&g_font_ui14, text);
            i32 cx = r.x + 12 + tw;
            if (cx < r.x + r.w - 6) agfx_fill_rect(cx, r.y + 8, 2, r.h - 16, g_th->accent);
        }
    }
}

static void wifi_init(void) {
    a_memset(&g_wstat, 0, sizeof(g_wstat));
    a_memset(&g_nstat, 0, sizeof(g_nstat));
    a_memset(g_aps, 0, sizeof(g_aps));
    a_memset(g_profs, 0, sizeof(g_profs));
    g_ap_count = 0;
    g_prof_count = 0;
    g_tab = WIFI_TAB_NEARBY;
    g_sel_ap = -1;
    g_sel_prof = -1;
    g_scroll = 0;
    g_remember = true;
    g_show_pass = false;
    g_did_auto_scan = false;

    load_profiles();
    if (g_shm && u_strcmp(g_shm->open_arg, "selftest") == 0 && g_shm->has_sysinfo) {
        OliveSysInfo si;
        a_memset(&si, 0, sizeof(si));
        if (sys_sysinfo(APP_CAP_SYSINFO, &si) == OLIVE_OK &&
            (si.features & OLIVE_FEAT_HYPERVISOR) != 0U) {
            if (upsert_profile("OliveQemuTestNet", "QEMU_WIFI_SECRET_9913", SEC_WPA2)) {
                for (int i = 0; i < WIFI_MAX_PROFILES; i++) {
                    scrub_buf(g_profs[i].pass, sizeof(g_profs[i].pass));
                }
                a_memset(g_profs, 0, sizeof(g_profs));
                g_prof_count = 0;
                load_profiles();
                int pi = find_profile("OliveQemuTestNet");
                if (pi >= 0 && str_eq(g_profs[pi].pass, "QEMU_WIFI_SECRET_9913")) {
                    u_print("[WIFI] Selftest saved /etc/wifi.conf (mode 0600, owner readback OK)\n");
                } else {
                    u_print("[WIFI] Selftest FAIL: owner readback mismatch\n");
                }
            } else {
                u_print("[WIFI] Selftest FAIL: save_profiles failed\n");
            }
        }
    }
    refresh_status();
    load_cached_aps();

    if (g_ap_count > 0) {
        g_sel_ap = 0;
        select_ssid_for_inspector(g_aps[0].ssid, g_aps[0].sec);
    } else if (g_prof_count > 0) {
        g_sel_prof = 0;
    }

    if (g_wstat.connected && g_wstat.ssid[0]) {
        set_msg(1, "Connected to Wi-Fi network");
    } else if (g_wstat.hw_ready) {
        set_msg(0, "Select a network or click Scan to refresh");
    } else if (g_nstat.dhcp_ok) {
        set_msg(1, "Ethernet active - saved Wi-Fi profiles ready");
    } else {
        set_msg(0, "No Wi-Fi adapter detected - manage saved profiles below");
    }
    g_last_poll_ns = sys_get_time_ns();
    app_set_tick(250);
}

static void wifi_draw(i32 w, i32 h) {
    agfx_fill_rect(0, 0, w, h, g_th->win_glass);

    i32 pad = 16;
    i32 hdr_h = 68;
    aui_card(pad, pad, w - pad * 2, hdr_h);

    u32 badge_col = g_wstat.connected ? g_th->ok
                  : (g_wstat.state == OLIVE_WIFI_STATE_RECONNECTING ? g_th->warn
                  : (g_wstat.hw_ready ? g_th->accent
                  : (g_nstat.dhcp_ok ? g_th->info : g_th->text_muted)));
    draw_wifi_glyph(pad + 28, pad + 32, badge_col);

    char title[64]; usize tp = 0;
    if (g_wstat.connected && g_wstat.ssid[0]) {
        a_append(title, &tp, sizeof(title), "Connected to ");
        a_append(title, &tp, sizeof(title), g_wstat.ssid);
    } else if (g_wstat.state == OLIVE_WIFI_STATE_RECONNECTING && g_wstat.ssid[0]) {
        a_append(title, &tp, sizeof(title), "Reconnecting to ");
        a_append(title, &tp, sizeof(title), g_wstat.ssid);
        a_append(title, &tp, sizeof(title), "...");
    } else if (g_wstat.hw_ready) {
        a_append(title, &tp, sizeof(title), "Wi-Fi Ready (RTL8851BE)");
    } else if (g_wstat.hw_found) {
        a_append(title, &tp, sizeof(title), "Wi-Fi Initializing");
    } else {
        a_append(title, &tp, sizeof(title), "Ethernet Only (No Wi-Fi Adapter)");
    }
    agfx_draw_text_trunc(&g_font_ui15b, pad + 56, pad + 14, w - 360, title, g_th->text_primary);

    char sub[84]; usize sp = 0;
    if (g_nstat.dhcp_ok && g_nstat.ip) {
        char ip_s[20]; a_fmt_ipv4(g_nstat.ip, ip_s, sizeof(ip_s));
        a_append(sub, &sp, sizeof(sub), "IPv4 ");
        a_append(sub, &sp, sizeof(sub), ip_s);
        a_append(sub, &sp, sizeof(sub), g_nstat.tls_ready ? "   TLS 1.3 ready" : "");
    } else {
        a_append(sub, &sp, sizeof(sub), g_wstat.status[0] ? g_wstat.status : "No active DHCP lease");
    }
    agfx_draw_text_trunc(&g_font_ui12, pad + 56, pad + 38, w - 360, sub, g_th->text_secondary);

    /* Header action buttons */
    i32 bx = w - pad - 12 - 74;
    r_btn_scan = (ARect){ bx, pad + 18, 74, 32 };
    aui_button(r_btn_scan, g_busy ? "..." : "Scan", g_wstat.hw_ready != 0, g_hover_btn == 1);
    r_btn_dhcp = (ARect){ 0, 0, 0, 0 };
    r_btn_disconn = (ARect){ 0, 0, 0, 0 };
    if (g_wstat.connected || g_wstat.state == OLIVE_WIFI_STATE_RECONNECTING) {
        bx -= 94;
        r_btn_disconn = (ARect){ bx, pad + 18, 86, 32 };
        aui_button(r_btn_disconn, "Disconnect", false, g_hover_btn == 2);
        if (g_wstat.connected) {
            bx -= 72;
            r_btn_dhcp = (ARect){ bx, pad + 18, 64, 32 };
            aui_button(r_btn_dhcp, "DHCP", false, g_hover_btn == 3);
        }
    }

    /* Main 2-column layout */
    i32 body_y = pad + hdr_h + 12;
    i32 body_h = h - body_y - pad;
    i32 left_w = ((w - pad * 3) * 56) / 100;
    if (left_w < 300) left_w = 300;
    i32 right_x = pad + left_w + pad;
    i32 right_w = w - right_x - pad;

    aui_card(pad, body_y, left_w, body_h);
    aui_card(right_x, body_y, right_w, body_h);

    /* Tabs */
    char t0[24], t1[24];
    usize p0 = 0, p1 = 0;
    a_append(t0, &p0, sizeof(t0), "Nearby ("); p0 += a_fmt_u64(t0 + p0, sizeof(t0) - p0, (u64)g_ap_count); a_append(t0, &p0, sizeof(t0), ")");
    a_append(t1, &p1, sizeof(t1), "Saved (");  p1 += a_fmt_u64(t1 + p1, sizeof(t1) - p1, (u64)g_prof_count); a_append(t1, &p1, sizeof(t1), ")");
    const char *tlabs[3] = { t0, t1, "Join Other" };
    i32 tw = (left_w - 24 - 12) / 3;
    for (int t = 0; t < 3; t++) {
        r_tab[t] = (ARect){ pad + 12 + t * (tw + 6), body_y + 12, tw, 28 };
        bool act = (g_tab == t);
        agfx_fill_rrect(r_tab[t].x, r_tab[t].y, r_tab[t].w, r_tab[t].h, 7,
                        act ? g_th->accent_soft : g_th->pill_bg);
        if (act) agfx_stroke_rrect(r_tab[t].x, r_tab[t].y, r_tab[t].w, r_tab[t].h, 7, g_th->accent);
        agfx_draw_text_center(&g_font_ui12, r_tab[t], tlabs[t], act ? g_th->accent : g_th->text_secondary);
    }

    r_list_area = (ARect){ pad + 10, body_y + 50, left_w - 20, body_h - 60 };
    r_btn_sec_wpa2 = (ARect){ 0, 0, 0, 0 };
    r_btn_sec_open = (ARect){ 0, 0, 0, 0 };
    r_field_ssid = (ARect){ 0, 0, 0, 0 };

    if (g_tab == WIFI_TAB_NEARBY) {
        agfx_set_clip(r_list_area);
        if (g_ap_count == 0) {
            agfx_draw_text_center(&g_font_ui14,
                                  (ARect){ r_list_area.x, r_list_area.y + 40, r_list_area.w, 26 },
                                  g_wstat.hw_ready ? "No networks scanned yet" : "No Wi-Fi networks available",
                                  g_th->text_secondary);
            agfx_draw_text_center(&g_font_ui12,
                                  (ARect){ r_list_area.x, r_list_area.y + 68, r_list_area.w, 22 },
                                  g_wstat.hw_ready ? "Click Scan to search 2.4 GHz channels" : "Use Saved or Join Other to store profiles",
                                  g_th->text_muted);
        } else {
            i32 row_h = 52;
            for (int i = 0; i < g_ap_count; i++) {
                i32 ry = r_list_area.y + i * row_h - g_scroll;
                if (ry + row_h < r_list_area.y || ry > r_list_area.y + r_list_area.h) continue;
                const WifiScanAp *ap = &g_aps[i];
                bool sel = (i == g_sel_ap);
                bool conn = g_wstat.connected && str_eq(g_wstat.ssid, ap->ssid);
                bool saved = find_profile(ap->ssid) >= 0;
                ARect rr = { r_list_area.x, ry + 2, r_list_area.w, row_h - 4 };
                if (sel) {
                    agfx_fill_rrect(rr.x, rr.y, rr.w, rr.h, 9, g_th->accent_soft);
                    agfx_stroke_rrect(rr.x, rr.y, rr.w, rr.h, 9, g_th->accent);
                } else if (g_hover_row == i) {
                    agfx_fill_rrect(rr.x, rr.y, rr.w, rr.h, 9, g_th->surface_hover);
                }
                draw_signal_bars(rr.x + 12, rr.y + 17, rssi_bars(ap->rssi_dbm), conn ? g_th->ok : g_th->accent);
                agfx_draw_text_trunc(&g_font_ui14, rr.x + 40, rr.y + 7, rr.w - 150, ap->ssid, g_th->text_primary);
                char meta[44]; usize mp = 0;
                a_append(meta, &mp, sizeof(meta), "CH ");
                mp += a_fmt_u64(meta + mp, sizeof(meta) - mp, ap->channel);
                a_append(meta, &mp, sizeof(meta), "  ");
                mp += a_fmt_i64(meta + mp, sizeof(meta) - mp, ap->rssi_dbm);
                a_append(meta, &mp, sizeof(meta), " dBm");
                agfx_draw_text(&g_font_ui12, rr.x + 40, rr.y + 27, meta, g_th->text_muted);

                i32 rx = rr.x + rr.w - 8, pw = 0;
                i32 spw = agfx_text_w(&g_font_ui12, ap->sec_str) + 12;
                rx -= spw;
                draw_pill(rx, rr.y + 15, ap->sec_str, g_th->pill_bg, g_th->text_secondary, &pw);
                if (conn) {
                    i32 cw = agfx_text_w(&g_font_ui12, "Connected") + 12;
                    rx -= cw + 6;
                    draw_pill(rx, rr.y + 15, "Connected", ARGB(42, 96, 214, 130), g_th->ok, &pw);
                } else if (saved) {
                    i32 cw = agfx_text_w(&g_font_ui12, "Saved") + 12;
                    rx -= cw + 6;
                    draw_pill(rx, rr.y + 15, "Saved", g_th->accent_soft, g_th->accent, &pw);
                }
            }
        }
        agfx_reset_clip();
    } else if (g_tab == WIFI_TAB_SAVED) {
        agfx_set_clip(r_list_area);
        if (g_prof_count == 0) {
            agfx_draw_text_center(&g_font_ui14,
                                  (ARect){ r_list_area.x, r_list_area.y + 40, r_list_area.w, 26 },
                                  "No saved Wi-Fi networks yet", g_th->text_secondary);
            agfx_draw_text_center(&g_font_ui12,
                                  (ARect){ r_list_area.x, r_list_area.y + 68, r_list_area.w, 22 },
                                  "Stored privately in /etc/wifi.conf (mode 0600)", g_th->text_muted);
        } else {
            i32 row_h = 52;
            for (int i = 0; i < g_prof_count; i++) {
                i32 ry = r_list_area.y + i * row_h - g_scroll;
                if (ry + row_h < r_list_area.y || ry > r_list_area.y + r_list_area.h) continue;
                const WifiSavedProfile *pr = &g_profs[i];
                bool sel = (i == g_sel_prof);
                bool conn = g_wstat.connected && str_eq(g_wstat.ssid, pr->ssid);
                ARect rr = { r_list_area.x, ry + 2, r_list_area.w, row_h - 4 };
                if (sel) {
                    agfx_fill_rrect(rr.x, rr.y, rr.w, rr.h, 9, g_th->accent_soft);
                    agfx_stroke_rrect(rr.x, rr.y, rr.w, rr.h, 9, g_th->accent);
                } else if (g_hover_row == i) {
                    agfx_fill_rrect(rr.x, rr.y, rr.w, rr.h, 9, g_th->surface_hover);
                }
                agfx_fill_circle(rr.x + 18, rr.y + 24, 5, conn ? g_th->ok : g_th->accent);
                agfx_draw_text_trunc(&g_font_ui14, rr.x + 34, rr.y + 7, rr.w - 130, pr->ssid, g_th->text_primary);
                agfx_draw_text(&g_font_ui12, rr.x + 34, rr.y + 27,
                               pr->sec == SEC_OPEN ? "Open network" : "Password saved (0600)", g_th->text_muted);
                i32 pw = 0;
                const char *sl = sec_label(pr->sec);
                i32 sw = agfx_text_w(&g_font_ui12, sl) + 12;
                draw_pill(rr.x + rr.w - sw - 8, rr.y + 15, sl, g_th->pill_bg, g_th->text_secondary, &pw);
            }
        }
        agfx_reset_clip();
    } else {
        /* Join Other / Hidden SSID */
        i32 mx = r_list_area.x + 8;
        i32 my = r_list_area.y + 8;
        i32 mw = r_list_area.w - 16;
        agfx_draw_text(&g_font_ui12, mx, my, "NETWORK NAME (SSID)", g_th->text_muted);
        r_field_ssid = (ARect){ mx, my + 20, mw, 36 };
        draw_input_box(r_field_ssid, g_in_ssid, false, g_focus_field == 0, "Enter hidden or manual SSID...");

        my += 72;
        agfx_draw_text(&g_font_ui12, mx, my, "SECURITY", g_th->text_muted);
        r_btn_sec_wpa2 = (ARect){ mx, my + 20, 108, 30 };
        r_btn_sec_open = (ARect){ mx + 116, my + 20, 96, 30 };
        agfx_fill_rrect(r_btn_sec_wpa2.x, r_btn_sec_wpa2.y, r_btn_sec_wpa2.w, r_btn_sec_wpa2.h, 7,
                        g_manual_sec != SEC_OPEN ? g_th->accent_soft : g_th->pill_bg);
        if (g_manual_sec != SEC_OPEN) agfx_stroke_rrect(r_btn_sec_wpa2.x, r_btn_sec_wpa2.y, r_btn_sec_wpa2.w, r_btn_sec_wpa2.h, 7, g_th->accent);
        agfx_draw_text_center(&g_font_ui12, r_btn_sec_wpa2, "WPA2-PSK", g_manual_sec != SEC_OPEN ? g_th->accent : g_th->text_secondary);

        agfx_fill_rrect(r_btn_sec_open.x, r_btn_sec_open.y, r_btn_sec_open.w, r_btn_sec_open.h, 7,
                        g_manual_sec == SEC_OPEN ? g_th->accent_soft : g_th->pill_bg);
        if (g_manual_sec == SEC_OPEN) agfx_stroke_rrect(r_btn_sec_open.x, r_btn_sec_open.y, r_btn_sec_open.w, r_btn_sec_open.h, 7, g_th->accent);
        agfx_draw_text_center(&g_font_ui12, r_btn_sec_open, "Open", g_manual_sec == SEC_OPEN ? g_th->accent : g_th->text_secondary);

        my += 68;
        agfx_draw_text(&g_font_ui12, mx, my, "Enter the password in the panel on the right, then click Save or Connect.", g_th->text_muted);
        agfx_draw_text(&g_font_ui12, mx, my + 20, "Press Tab to switch between SSID and password fields.", g_th->text_muted);
    }

    /* Right Column: Connection Inspector */
    i32 ix = right_x + 16;
    i32 iw = right_w - 32;
    i32 iy = body_y + 16;

    char sel_ssid[33]; u8 sel_sec = g_manual_sec;
    current_target(sel_ssid, &sel_sec);
    bool is_saved = (sel_ssid[0] && find_profile(sel_ssid) >= 0);

    agfx_draw_text(&g_font_ui12, ix, iy, "SELECTED NETWORK", g_th->text_muted);
    iy += 20;
    agfx_draw_text_trunc(&g_font_ui15b, ix, iy, iw, sel_ssid[0] ? sel_ssid : "None selected", g_th->text_primary);
    iy += 24;
    if (sel_ssid[0]) {
        char info[48]; usize ip = 0;
        a_append(info, &ip, sizeof(info), sec_label(sel_sec));
        if (is_saved) a_append(info, &ip, sizeof(info), "  -  Saved");
        agfx_draw_text(&g_font_ui12, ix, iy, info, g_th->text_secondary);
    } else {
        agfx_draw_text(&g_font_ui12, ix, iy, "Pick a network or switch to Join Other", g_th->text_muted);
    }
    iy += 28;

    /* Password field */
    r_field_pass = (ARect){ 0, 0, 0, 0 };
    r_btn_eye = (ARect){ 0, 0, 0, 0 };
    if (sel_sec == SEC_WPA3) {
        agfx_fill_rrect(ix, iy, iw, 44, 8, ARGB(38, 242, 188, 78));
        agfx_stroke_rrect(ix, iy, iw, 44, 8, g_th->warn);
        agfx_draw_text_center(&g_font_ui12, (ARect){ ix, iy, iw, 44 }, "WPA3-SAE only not supported", g_th->warn);
        iy += 54;
    } else if (sel_sec != SEC_OPEN) {
        char plbl[40]; usize pp = 0;
        a_append(plbl, &pp, sizeof(plbl), "PASSWORD  (");
        pp += a_fmt_u64(plbl + pp, sizeof(plbl) - pp, g_in_pass_len);
        a_append(plbl, &pp, sizeof(plbl), "/63)");
        agfx_draw_text(&g_font_ui12, ix, iy, plbl, g_th->text_muted);
        iy += 19;
        r_field_pass = (ARect){ ix, iy, iw - 58, 36 };
        r_btn_eye = (ARect){ ix + iw - 52, iy, 52, 36 };
        draw_input_box(r_field_pass, g_in_pass, !g_show_pass, g_focus_field == 1, "WPA2 passphrase...");
        aui_button(r_btn_eye, g_show_pass ? "Hide" : "Show", false, g_hover_btn == 4);
        iy += 48;
    } else {
        agfx_draw_text(&g_font_ui12, ix, iy, "Open network - no password required.", g_th->text_muted);
        iy += 30;
    }

    /* Remember checkbox */
    r_chk_remember = (ARect){ ix, iy, iw, 24 };
    ARect box = { ix, iy + 3, 18, 18 };
    agfx_fill_rrect(box.x, box.y, box.w, box.h, 5, g_remember ? g_th->accent : g_th->term_bg);
    agfx_stroke_rrect(box.x, box.y, box.w, box.h, 5, g_remember ? g_th->accent : g_th->border_subtle);
    if (g_remember) {
        agfx_draw_line(box.x + 4, box.y + 9, box.x + 8, box.y + 13, g_th->accent_text, 2);
        agfx_draw_line(box.x + 8, box.y + 13, box.x + 14, box.y + 5, g_th->accent_text, 2);
    }
    agfx_draw_text(&g_font_ui12, ix + 26, iy + 5, "Remember password (/etc/wifi.conf)", g_th->text_secondary);
    iy += 34;

    /* Primary action row */
    i32 bw2 = (iw - 8) / 2;
    r_btn_connect = (ARect){ ix, iy, bw2, 34 };
    r_btn_save    = (ARect){ ix + bw2 + 8, iy, bw2, 34 };
    aui_button(r_btn_connect, g_busy ? "Working..." : "Connect", true, g_hover_btn == 5);
    aui_button(r_btn_save, "Save", false, g_hover_btn == 6);
    iy += 44;

    r_btn_forget = (ARect){ 0, 0, 0, 0 };
    r_btn_browser = (ARect){ 0, 0, 0, 0 };
    if (is_saved) {
        r_btn_forget = (ARect){ ix, iy, g_nstat.dhcp_ok ? bw2 : iw, 30 };
        agfx_fill_rrect(r_btn_forget.x, r_btn_forget.y, r_btn_forget.w, r_btn_forget.h, 8,
                        g_hover_btn == 7 ? ARGB(210, 214, 72, 66) : ARGB(36, 239, 98, 92));
        agfx_draw_text_center(&g_font_ui12, r_btn_forget, "Forget Network",
                              g_hover_btn == 7 ? RGB(255, 255, 255) : g_th->danger);
        if (g_nstat.dhcp_ok) {
            r_btn_browser = (ARect){ ix + bw2 + 8, iy, bw2, 30 };
            aui_button(r_btn_browser, "Open Browser", false, g_hover_btn == 8);
        }
        iy += 38;
    } else if (g_nstat.dhcp_ok) {
        r_btn_browser = (ARect){ ix, iy, iw, 30 };
        aui_button(r_btn_browser, "Open Browser", false, g_hover_btn == 8);
        iy += 38;
    }

    /* Status message banner */
    if (g_msg[0] && iy + 40 < body_y + body_h - 46) {
        u32 bg = g_th->term_bg, fg = g_th->text_secondary, bd = g_th->border_subtle;
        if (g_msg_kind == 1) { bg = ARGB(34, 96, 214, 130); fg = g_th->ok; bd = g_th->ok; }
        else if (g_msg_kind == 2) { bg = ARGB(34, 242, 188, 78); fg = g_th->warn; bd = g_th->warn; }
        else if (g_msg_kind == 3) { bg = ARGB(34, 239, 98, 92); fg = g_th->danger; bd = g_th->danger; }
        agfx_fill_rrect(ix, iy, iw, 36, 8, bg);
        agfx_stroke_rrect(ix, iy, iw, 36, 8, bd);
        agfx_draw_text_trunc(&g_font_ui12, ix + 10, iy + 11, iw - 20, g_msg, fg);
    }

    /* Footer note */
    i32 fy = body_y + body_h - 40;
    agfx_hline(ix, fy - 6, iw, g_th->border_subtle);
    char foot[64]; usize fp = 0;
    if (g_nstat.dhcp_ok && g_nstat.gateway) {
        char gs[20], ds[20];
        a_fmt_ipv4(g_nstat.gateway, gs, sizeof(gs));
        a_fmt_ipv4(g_nstat.dns, ds, sizeof(ds));
        a_append(foot, &fp, sizeof(foot), "GW "); a_append(foot, &fp, sizeof(foot), gs);
        a_append(foot, &fp, sizeof(foot), "  DNS "); a_append(foot, &fp, sizeof(foot), ds);
    } else {
        a_append(foot, &fp, sizeof(foot), "RAM-only storage - secrets never logged");
    }
    agfx_draw_text_trunc(&g_font_ui12, ix, fy + 2, iw, foot, g_th->text_muted);
}

static void wifi_key(u32 key, u32 mods) {
    if ((mods & OLIVE_MOD_CTRL) && (key == 'r' || key == 'R')) {
        do_scan();
        return;
    }
    if ((mods & OLIVE_MOD_CTRL) && (key == 'c' || key == 'C')) {
        if (g_tab == WIFI_TAB_MANUAL && g_focus_field == 0) {
            if (g_in_ssid_len > 0 && rpc_clip_set(g_in_ssid, g_in_ssid_len, "text/plain", 0U) == OLIVE_OK) {
                app_toast("Copied SSID");
            }
        } else {
            app_toast("Cannot copy password");
        }
        return;
    }
    if ((mods & OLIVE_MOD_CTRL) && (key == 'v' || key == 'V')) {
        char *buf = (g_tab == WIFI_TAB_MANUAL && g_focus_field == 0) ? g_in_ssid : g_in_pass;
        usize *len = (g_tab == WIFI_TAB_MANUAL && g_focus_field == 0) ? &g_in_ssid_len : &g_in_pass_len;
        usize cap = (g_tab == WIFI_TAB_MANUAL && g_focus_field == 0) ? sizeof(g_in_ssid) : sizeof(g_in_pass);
        char pbuf[128];
        u32 flags = 0U, seq = 0U;
        i64 n = rpc_clip_get(pbuf, sizeof(pbuf), NULL, 0, &flags, &seq);
        if (n > 0) {
            for (i64 i = 0; i < n && *len + 1 < cap; i++) {
                char ch = pbuf[i];
                if (ch >= 0x20 && ch < 0x7F) {
                    buf[(*len)++] = ch;
                    buf[*len] = 0;
                }
            }
            clip_scrub_mem(pbuf, sizeof(pbuf));
        }
        return;
    }
    if (key == OLIVE_KEY_UP && g_tab != WIFI_TAB_MANUAL) {
        if (g_tab == WIFI_TAB_NEARBY && g_ap_count > 0) {
            if (g_sel_ap > 0) g_sel_ap--;
            else g_sel_ap = 0;
            select_ssid_for_inspector(g_aps[g_sel_ap].ssid, g_aps[g_sel_ap].sec);
        } else if (g_tab == WIFI_TAB_SAVED && g_prof_count > 0) {
            if (g_sel_prof > 0) g_sel_prof--;
            else g_sel_prof = 0;
            select_ssid_for_inspector(g_profs[g_sel_prof].ssid, g_profs[g_sel_prof].sec);
        }
        return;
    }
    if (key == OLIVE_KEY_DOWN && g_tab != WIFI_TAB_MANUAL) {
        if (g_tab == WIFI_TAB_NEARBY && g_ap_count > 0) {
            if (g_sel_ap + 1 < g_ap_count) g_sel_ap++;
            else g_sel_ap = g_ap_count - 1;
            select_ssid_for_inspector(g_aps[g_sel_ap].ssid, g_aps[g_sel_ap].sec);
        } else if (g_tab == WIFI_TAB_SAVED && g_prof_count > 0) {
            if (g_sel_prof + 1 < g_prof_count) g_sel_prof++;
            else g_sel_prof = g_prof_count - 1;
            select_ssid_for_inspector(g_profs[g_sel_prof].ssid, g_profs[g_sel_prof].sec);
        }
        return;
    }
    if (key == '\t') {
        if (g_tab == WIFI_TAB_MANUAL) g_focus_field = (g_focus_field == 0) ? 1 : 0;
        else g_focus_field = 1;
        return;
    }
    if (key == '\n' || key == '\r') {
        do_connect();
        return;
    }
    char *buf = (g_tab == WIFI_TAB_MANUAL && g_focus_field == 0) ? g_in_ssid : g_in_pass;
    usize *len = (g_tab == WIFI_TAB_MANUAL && g_focus_field == 0) ? &g_in_ssid_len : &g_in_pass_len;
    usize cap = (g_tab == WIFI_TAB_MANUAL && g_focus_field == 0) ? sizeof(g_in_ssid) : sizeof(g_in_pass);

    if (key == '\b' || key == 127) {
        if (*len > 0) { (*len)--; buf[*len] = 0; }
        return;
    }
    if (key >= 0x20 && key < 0x7F && *len + 1 < cap) {
        buf[(*len)++] = (char)key;
        buf[*len] = 0;
    }
}

static void wifi_mouse(i32 x, i32 y, i32 dx, i32 dy, u32 buttons, u32 evt_type, u32 btn_code, bool pressed) {
    (void)dx; (void)dy; (void)buttons; (void)btn_code;
    if (evt_type == OLIVE_EVT_MOUSE_MOVE) {
        g_hover_btn = 0;
        if (apt_in(x, y, r_btn_scan)) g_hover_btn = 1;
        else if (apt_in(x, y, r_btn_disconn)) g_hover_btn = 2;
        else if (apt_in(x, y, r_btn_dhcp)) g_hover_btn = 3;
        else if (apt_in(x, y, r_btn_eye)) g_hover_btn = 4;
        else if (apt_in(x, y, r_btn_connect)) g_hover_btn = 5;
        else if (apt_in(x, y, r_btn_save)) g_hover_btn = 6;
        else if (apt_in(x, y, r_btn_forget)) g_hover_btn = 7;
        else if (apt_in(x, y, r_btn_browser)) g_hover_btn = 8;

        g_hover_row = -1;
        if ((g_tab == WIFI_TAB_NEARBY || g_tab == WIFI_TAB_SAVED) && apt_in(x, y, r_list_area)) {
            g_hover_row = (y - r_list_area.y + g_scroll) / 52;
        }
        return;
    }
    if (evt_type != OLIVE_EVT_MOUSE_BTN || !pressed) return;

    if (apt_in(x, y, r_btn_scan)) { do_scan(); return; }
    if (apt_in(x, y, r_btn_disconn)) { do_disconnect(); return; }
    if (apt_in(x, y, r_btn_dhcp)) { do_dhcp(); return; }
    if (apt_in(x, y, r_btn_eye)) { g_show_pass = !g_show_pass; return; }
    if (apt_in(x, y, r_chk_remember)) { g_remember = !g_remember; return; }
    if (apt_in(x, y, r_btn_connect)) { do_connect(); return; }
    if (apt_in(x, y, r_btn_save)) { do_save_only(); return; }
    if (apt_in(x, y, r_btn_forget)) {
        char ssid[33]; u8 sec = 0;
        current_target(ssid, &sec);
        do_forget(ssid);
        return;
    }
    if (apt_in(x, y, r_btn_browser)) { app_open_app(APP_BROWSER, NULL); return; }
    if (apt_in(x, y, r_field_ssid)) { g_focus_field = 0; return; }
    if (apt_in(x, y, r_field_pass)) { g_focus_field = 1; return; }
    if (apt_in(x, y, r_btn_sec_wpa2)) { g_manual_sec = SEC_WPA2; return; }
    if (apt_in(x, y, r_btn_sec_open)) { g_manual_sec = SEC_OPEN; return; }

    for (int t = 0; t < 3; t++) {
        if (apt_in(x, y, r_tab[t])) {
            g_tab = t;
            g_scroll = 0;
            if (t == WIFI_TAB_MANUAL) {
                g_focus_field = 0;
            } else if (t == WIFI_TAB_SAVED && g_sel_prof >= 0 && g_sel_prof < g_prof_count) {
                select_ssid_for_inspector(g_profs[g_sel_prof].ssid, g_profs[g_sel_prof].sec);
            } else if (t == WIFI_TAB_NEARBY && g_sel_ap >= 0 && g_sel_ap < g_ap_count) {
                select_ssid_for_inspector(g_aps[g_sel_ap].ssid, g_aps[g_sel_ap].sec);
            }
            return;
        }
    }

    if (apt_in(x, y, r_list_area)) {
        int idx = (y - r_list_area.y + g_scroll) / 52;
        u64 now = sys_get_time_ns();
        bool dbl = (g_last_row_click_tab == g_tab && g_last_row_click_idx == idx &&
                    (now - g_last_row_click_ns) < 400000000ULL);
        g_last_row_click_tab = g_tab;
        g_last_row_click_idx = idx;
        g_last_row_click_ns = now;

        if (g_tab == WIFI_TAB_NEARBY && idx >= 0 && idx < g_ap_count) {
            g_sel_ap = idx;
            select_ssid_for_inspector(g_aps[idx].ssid, g_aps[idx].sec);
            if (dbl && (g_aps[idx].sec == SEC_OPEN || find_profile(g_aps[idx].ssid) >= 0)) {
                do_connect();
            }
        } else if (g_tab == WIFI_TAB_SAVED && idx >= 0 && idx < g_prof_count) {
            g_sel_prof = idx;
            select_ssid_for_inspector(g_profs[idx].ssid, g_profs[idx].sec);
            if (dbl) {
                do_connect();
            }
        }
    }
}

static void wifi_scroll(i32 dy) {
    g_scroll -= dy * 26;
    if (g_scroll < 0) g_scroll = 0;
    int max_rows = (g_tab == WIFI_TAB_NEARBY) ? g_ap_count : g_prof_count;
    i32 max_s = max_rows * 52 - r_list_area.h;
    if (max_s < 0) max_s = 0;
    if (g_scroll > max_s) g_scroll = max_s;
}

static void wifi_tick(u64 now_ns) {
    if (!g_did_auto_scan) {
        g_did_auto_scan = true;
        if (g_wstat.hw_ready && g_ap_count == 0) {
            do_scan();
            return;
        }
    }
    if (now_ns - g_last_poll_ns >= 3000000000ULL) {
        g_last_poll_ns = now_ns;
        refresh_status();
        app_request_redraw();
    }
}

static void wifi_close(void) {
    scrub_buf(g_in_pass, sizeof(g_in_pass));
    for (int i = 0; i < WIFI_MAX_PROFILES; i++) {
        scrub_buf(g_profs[i].pass, sizeof(g_profs[i].pass));
    }
}

static const AppCallbacks g_wifi_cb = {
    .init = wifi_init,
    .draw = wifi_draw,
    .on_key = wifi_key,
    .on_mouse = wifi_mouse,
    .on_scroll = wifi_scroll,
    .on_tick = wifi_tick,
    .on_open_file = NULL,
    .on_theme = NULL,
    .on_close = wifi_close,
};

const AppCallbacks *app_wifi_cb(void) { return &g_wifi_cb; }
