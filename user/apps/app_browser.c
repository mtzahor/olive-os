#include "app_sdk.h"

/* Out-of-process Olive Browser: runs in its own isolated Ring 3 process,
 * brokering HTTP/TLS 1.3 fetches to netd through a shared VMO capability. */

#define MAX_LINES 220
#define MAX_LINKS 32

typedef struct {
    u8   kind; /* 0=text, 1=h1, 2=h2, 3=link, 4=muted, 5=badge */
    char text[112];
    i16  link_idx;
} BLine;

typedef struct {
    char href[192];
    ARect hit;
} BLink;

static char g_url[256] = "olive://home";
static char g_edit[256] = "olive://home";
static usize g_edit_len = 12;
static bool g_url_focus = false;
static bool g_is_https = false;
static i32  g_status = 0;
static u32  g_rtt = 0;
static char g_err[80];
static i32  g_scroll = 0;
static i32  g_content_h = 0;
static BLine g_lines[MAX_LINES];
static u32 g_line_cnt = 0;
static BLink g_links[MAX_LINKS];
static u32 g_link_cnt = 0;

static u32 g_fetch_vmo = 0;
static u64 g_fetch_va = 0;
static bool g_wifi_busy = false;
static char g_wifi_msg[80];

static void add_ln(u8 kind, const char *s, i16 li) {
    if (g_line_cnt >= MAX_LINES) return;
    g_lines[g_line_cnt].kind = kind;
    g_lines[g_line_cnt].link_idx = li;
    a_strcpy(g_lines[g_line_cnt].text, s, sizeof(g_lines[g_line_cnt].text));
    g_line_cnt++;
}

static i16 add_lk(const char *href) {
    if (g_link_cnt >= MAX_LINKS) return -1;
    a_strcpy(g_links[g_link_cnt].href, href, sizeof(g_links[g_link_cnt].href));
    g_links[g_link_cnt].hit = (ARect){ 0, 0, 0, 0 };
    return (i16)(g_link_cnt++);
}

static void load_home(void) {
    a_strcpy(g_url, "olive://home", sizeof(g_url));
    a_strcpy(g_edit, "olive://home", sizeof(g_edit));
    g_edit_len = u_strlen(g_edit);
    g_line_cnt = g_link_cnt = 0;
    g_is_https = true; g_status = 200; g_rtt = 0; g_err[0] = 0; g_scroll = 0;

    add_ln(1, "Olive Browser", -1);
    add_ln(4, "Isolated Ring 3 web client  -  TLS 1.3 (X25519 + AES-128-GCM / ChaCha20)", -1);
    add_ln(0, "", -1);
    add_ln(2, "Quick Links", -1);
    add_ln(3, "olive://network  -  Network & WiFi Control Center", add_lk("olive://network"));
    add_ln(3, "http://neverssl.com/  -  Plain HTTP Connectivity Test", add_lk("http://neverssl.com/"));
    add_ln(3, "https://example.com/  -  TLS 1.3 Secure Fetch Test", add_lk("https://example.com/"));
    add_ln(3, "http://info.cern.ch/  -  The First Web Page", add_lk("http://info.cern.ch/"));
    add_ln(0, "", -1);
    add_ln(2, "Process Isolation", -1);
    add_ln(0, "This browser runs in its own CR3 address space separated from the", -1);
    add_ln(0, "compositor, kernel, ramfs, and netd. Crashes never take down Olive OS.", -1);
}

static void load_network(void) {
    a_strcpy(g_url, "olive://network", sizeof(g_url));
    a_strcpy(g_edit, "olive://network", sizeof(g_edit));
    g_edit_len = u_strlen(g_edit);
    g_line_cnt = g_link_cnt = 0;
    g_is_https = true; g_status = 200; g_rtt = 0; g_err[0] = 0; g_scroll = 0;

    add_ln(1, "Network & WiFi Status", -1);
    OliveNetStatus ns;
    if (rpc_net_status(&ns)) {
        char ip[20], gw[20], dns[20], buf[96];
        a_fmt_ipv4(ns.ip, ip, sizeof(ip));
        a_fmt_ipv4(ns.gateway, gw, sizeof(gw));
        a_fmt_ipv4(ns.dns, dns, sizeof(dns));
        usize p = 0;
        a_append(buf, &p, sizeof(buf), "IPv4: "); a_append(buf, &p, sizeof(buf), ip);
        a_append(buf, &p, sizeof(buf), "   Gateway: "); a_append(buf, &p, sizeof(buf), gw);
        a_append(buf, &p, sizeof(buf), "   DNS: "); a_append(buf, &p, sizeof(buf), dns);
        add_ln(0, buf, -1);
        add_ln(5, ns.tls_ready ? "TLS 1.3 Stack: READY" : "TLS 1.3 Stack: OFFLINE", -1);
    } else {
        add_ln(4, "netd IPC unavailable or no link yet.", -1);
    }
    if (g_wifi_msg[0]) add_ln(4, g_wifi_msg, -1);
    add_ln(0, "", -1);
    if (g_shm->has_sysinfo) {
        add_ln(2, "Hardware Adapter", -1);
        char db[1024]; a_memset(db, 0, sizeof(db));
        if (sys_diag_text(APP_CAP_SYSINFO, OLIVE_DIAG_NET, db, sizeof(db)) > 0) {
            const char *s = db;
            while (*s && g_line_cnt < MAX_LINES) {
                const char *nl = s;
                while (*nl && *nl != '\n') nl++;
                char l[112]; usize n = (usize)(nl - s); if (n > 111) n = 111;
                a_memcpy(l, s, n); l[n] = 0;
                add_ln(0, l, -1);
                s = (*nl == '\n') ? nl + 1 : nl;
            }
        }
    }
    add_ln(0, "", -1);
    add_ln(3, "<- Back to olive://home", add_lk("olive://home"));
    (void)g_wifi_busy;
}

static void parse_html_simple(const char *html, usize len) {
    g_line_cnt = g_link_cnt = 0;
    char cur[112]; usize cp = 0;
    bool in_tag = false, in_skip = false;
    char tagname[16]; usize tn = 0;
    for (usize i = 0; i < len && g_line_cnt < MAX_LINES; i++) {
        char c = html[i];
        if (c == '<') {
            in_tag = true; tn = 0;
            if (cp > 0 && !in_skip) {
                if (i + 1 < len && (html[i + 1] == 'p' || html[i + 1] == 'h' || html[i + 1] == '/' || html[i + 1] == 'b')) {
                    cur[cp] = 0; add_ln(0, cur, -1); cp = 0;
                }
            }
            continue;
        }
        if (in_tag) {
            if (c == '>') {
                tagname[tn] = 0;
                if (u_strncmp(tagname, "script", 6) == 0 || u_strncmp(tagname, "style", 5) == 0) in_skip = true;
                else if (u_strncmp(tagname, "/script", 7) == 0 || u_strncmp(tagname, "/style", 6) == 0) in_skip = false;
                in_tag = false;
            } else if (tn + 1 < sizeof(tagname) && c != ' ') {
                tagname[tn++] = (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c;
            }
            continue;
        }
        if (in_skip) continue;
        if (c == '\r' || c == '\n' || c == '\t') c = ' ';
        if (c == ' ' && (cp == 0 || cur[cp - 1] == ' ')) continue;
        cur[cp++] = c;
        if (cp >= 108) { cur[cp] = 0; add_ln(0, cur, -1); cp = 0; }
    }
    if (cp > 0) { cur[cp] = 0; add_ln(0, cur, -1); }
    if (g_line_cnt == 0) add_ln(4, "(empty response body)", -1);
}

static void navigate(const char *url) {
    if (!url || !url[0] || u_strcmp(url, "olive://home") == 0) { load_home(); return; }
    if (u_strcmp(url, "olive://network") == 0) { load_network(); return; }

    a_strcpy(g_url, url, sizeof(g_url));
    a_strcpy(g_edit, url, sizeof(g_edit));
    g_edit_len = u_strlen(g_edit);
    g_line_cnt = g_link_cnt = 0;
    g_scroll = 0;
    g_err[0] = 0;

    if (g_fetch_vmo == 0) {
        i64 v = sys_vmo_create(OLIVE_HTTP_VMO_SIZE);
        if (v <= 0) { a_strcpy(g_err, "VMO alloc failed", sizeof(g_err)); add_ln(4, g_err, -1); return; }
        g_fetch_vmo = (u32)v;
        if (sys_vmo_map(g_fetch_vmo, 0, VMO_PROT_READ | VMO_PROT_WRITE, &g_fetch_va) != OLIVE_OK) {
            sys_cap_close(g_fetch_vmo);
            g_fetch_vmo = 0;
            g_fetch_va = 0;
            a_strcpy(g_err, "VMO map failed", sizeof(g_err)); add_ln(4, g_err, -1); return;
        }
    }

    OliveHttpResp *resp = (OliveHttpResp *)g_fetch_va;
    g_is_https = (u_strncmp(url, "https://", 8) == 0);
    g_status = 0;
    g_rtt = 0;
    add_ln(1, "Loading...", -1);
    add_ln(4, url, -1);
    app_flush_frame();
    g_line_cnt = g_link_cnt = 0;

    if (!rpc_net_fetch_vmo(url, g_fetch_vmo, resp) || resp->error_msg[0]) {
        a_strcpy(g_err, resp->error_msg[0] ? resp->error_msg : "Network fetch failed", sizeof(g_err));
        g_is_https = false; g_status = 0;
        add_ln(1, "Unable to Load Page", -1);
        add_ln(4, g_err, -1);
        add_ln(0, "", -1);
        add_ln(3, "<- Back to olive://home", add_lk("olive://home"));
        return;
    }

    g_is_https = resp->is_https != 0;
    g_status = resp->status_code;
    g_rtt = resp->rtt_ms;
    parse_html_simple((const char *)(g_fetch_va + OLIVE_HTTP_BODY_OFF), resp->body_len);
}

static void br_init(void) {
    load_home();
    app_set_tick(0);
}

static void br_open_arg(const char *name, const char *content, u32 len) {
    (void)content; (void)len;
    if (name && name[0]) navigate(name);
}

static void br_draw(i32 w, i32 h) {
    /* Toolbar */
    agfx_fill_rect(0, 0, w, 46, g_th->card_bg_alt);
    agfx_hline(0, 45, w, g_th->border_subtle);

    aui_button((ARect){ 12, 9, 54, 28 }, "Home", false, false);
    aui_button((ARect){ 72, 9, 44, 28 }, "Net", false, false);

    /* Address bar */
    ARect ab = { 126, 8, w - 204, 30 };
    agfx_fill_rrect(ab.x, ab.y, ab.w, ab.h, 10, g_th->term_bg);
    agfx_stroke_rrect(ab.x, ab.y, ab.w, ab.h, 10, g_url_focus ? g_th->accent : g_th->border_subtle);
    agfx_fill_circle(ab.x + 14, ab.y + 15, 4, g_is_https ? g_th->ok : g_th->warn);
    agfx_draw_text_trunc(&g_font_mono13, ab.x + 26, ab.y + 7, ab.w - 36, g_edit, g_th->text_primary);

    aui_button((ARect){ w - 70, 9, 58, 28 }, "Go", true, false);

    /* Document viewport */
    agfx_set_clip((ARect){ 0, 48, w, h - 72 });
    i32 y = 60 - g_scroll;
    for (u32 i = 0; i < g_line_cnt; i++) {
        BLine *bl = &g_lines[i];
        if (bl->kind == 1) {
            agfx_draw_text(&g_font_ui28, 28, y, bl->text, g_th->text_primary);
            y += 38;
        } else if (bl->kind == 2) {
            agfx_draw_text(&g_font_ui15b, 28, y, bl->text, g_th->accent);
            y += 24;
        } else if (bl->kind == 3 && bl->link_idx >= 0) {
            i32 tw = agfx_text_w(&g_font_ui14, bl->text);
            g_links[bl->link_idx].hit = (ARect){ 28, y, tw + 12, 22 };
            agfx_draw_text(&g_font_ui14, 28, y, bl->text, g_th->info);
            agfx_hline(28, y + 18, tw, g_th->info);
            y += 24;
        } else if (bl->kind == 4) {
            agfx_draw_text_trunc(&g_font_ui14, 28, y, w - 56, bl->text, g_th->text_muted);
            y += 20;
        } else if (bl->kind == 5) {
            agfx_fill_rrect(28, y, 220, 24, 8, g_th->accent_soft);
            agfx_draw_text(&g_font_ui12, 40, y + 5, bl->text, g_th->ok);
            y += 30;
        } else {
            if (bl->text[0]) agfx_draw_text_trunc(&g_font_ui14, 28, y, w - 56, bl->text, g_th->text_primary);
            y += 20;
        }
    }
    agfx_reset_clip();
    g_content_h = y + g_scroll - 60;

    /* Footer */
    agfx_fill_rect(0, h - 24, w, 24, g_th->card_bg_alt);
    agfx_hline(0, h - 24, w, g_th->border_subtle);
    char foot[96]; usize fp = 0;
    a_append(foot, &fp, sizeof(foot), g_is_https ? "TLS 1.3  -  " : "HTTP  -  ");
    a_append(foot, &fp, sizeof(foot), "HTTP "); fp += a_fmt_i64(foot + fp, sizeof(foot) - fp, g_status);
    a_append(foot, &fp, sizeof(foot), "  -  rtt "); fp += a_fmt_u64(foot + fp, sizeof(foot) - fp, g_rtt);
    a_append(foot, &fp, sizeof(foot), "ms  -  isolated PID "); fp += a_fmt_u64(foot + fp, sizeof(foot) - fp, g_shm->app_pid);
    agfx_draw_text(&g_font_ui12, 14, h - 18, foot, g_th->text_muted);
}

static void br_mouse(i32 x, i32 y, i32 dx, i32 dy, u32 buttons, u32 evt_type, u32 btn_code, bool pressed) {
    (void)dx; (void)dy; (void)buttons; (void)btn_code;
    if (evt_type != OLIVE_EVT_MOUSE_BTN || !pressed) return;
    g_url_focus = false;
    if (apt_in(x, y, (ARect){ 12, 9, 54, 28 })) { load_home(); return; }
    if (apt_in(x, y, (ARect){ 72, 9, 44, 28 })) { load_network(); return; }
    if (apt_in(x, y, (ARect){ 126, 8, g_w - 204, 30 })) { g_url_focus = true; return; }
    if (apt_in(x, y, (ARect){ g_w - 70, 9, 58, 28 })) { navigate(g_edit); return; }
    for (u32 i = 0; i < g_link_cnt; i++) {
        if (apt_in(x, y, g_links[i].hit)) { navigate(g_links[i].href); return; }
    }
}

static void br_key(u32 key, u32 mods) {
    (void)mods;
    if (!g_url_focus) return;
    if (key == '\n' || key == '\r') { g_url_focus = false; navigate(g_edit); }
    else if (key == '\b' || key == 127) { if (g_edit_len > 0) g_edit[--g_edit_len] = 0; }
    else if (key >= 0x20 && key < 0x7F && g_edit_len + 1 < sizeof(g_edit)) {
        g_edit[g_edit_len++] = (char)key; g_edit[g_edit_len] = 0;
    }
}

static void br_scroll(i32 dy) {
    g_scroll -= dy * 28;
    if (g_scroll < 0) g_scroll = 0;
    i32 view_h = g_h - 72;
    i32 max_s = (view_h > 0 && g_content_h > view_h) ? (g_content_h - view_h) : 0;
    if (g_scroll > max_s) g_scroll = max_s;
}

static const AppCallbacks g_cb = {
    .init = br_init,
    .draw = br_draw,
    .on_mouse = br_mouse,
    .on_key = br_key,
    .on_scroll = br_scroll,
    .on_open_file = br_open_arg,
};
const AppCallbacks *app_browser_cb(void) { return &g_cb; }
