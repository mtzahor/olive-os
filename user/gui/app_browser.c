#include "gui.h"
#include "../olive.h"
#include <olive/net.h>

/* ---- Shared netd IPC Client Helpers ---- */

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

/* ================= OLIVE BROWSER ================= */

#define MAX_TABS      5
#define MAX_HIST      12
#define MAX_LINKS     80
#define MAX_DOC_LINES 400

typedef enum {
    BLK_TEXT  = 0,
    BLK_H1    = 1,
    BLK_H2    = 2,
    BLK_H3    = 3,
    BLK_LI    = 4,
    BLK_CODE  = 5,
    BLK_QUOTE = 6,
    BLK_HR    = 7,
    BLK_LINK  = 8,
} BlockKind;

typedef struct {
    u8   kind;
    char text[124];
    i16  link_idx; /* >= 0 if clickable link */
} DocLine;

typedef struct {
    char href[192];
    Rect hit; /* screen-relative content rect when last drawn */
} LinkItem;

typedef struct {
    bool used;
    char url[256];
    char title[36];
    char hist[MAX_HIST][256];
    i32  hist_len;
    i32  hist_idx;
    bool is_internal;
    bool is_https;
    u32  tls_cipher;
    u32  resolved_ip;
    i32  status_code;
    u32  rtt_ms;
    u32  body_len;
    char cert_cn[64];
    char error_msg[96];
    i32  scroll_y;
    i32  total_h;
    DocLine  lines[MAX_DOC_LINES];
    u32      line_cnt;
    LinkItem links[MAX_LINKS];
    u32      link_cnt;
} BrowserTab;

static BrowserTab g_tabs[MAX_TABS];
static i32  g_active_tab = 0;
static bool g_url_focus = false;
static bool g_url_sel_all = false;
static char g_url_edit[256];
static usize g_url_len = 0;
static bool g_sec_popover = false;
static i32  g_hover_link = -1;

/* Async fetch worker state */
static u8   g_fetch_stack[32768] __attribute__((aligned(16)));
static u32  g_fetch_vmo = 0;
static u64  g_fetch_va = 0;
static char g_fetch_url[256];
static i32  g_fetch_tab = -1;
static volatile bool g_fetch_busy = false;
static volatile bool g_fetch_done = false;
static u32  g_anim_tick = 0;
static u64  g_last_anim_ns = 0;
static bool g_blink_on = true;
static u64  g_last_blink_ns = 0;

static char g_diag_net_buf[2048];

static bool str_pfx(const char *s, const char *p) {
    usize n = u_strlen(p);
    return u_strncmp(s, p, n) == 0;
}

static char lo(char c) { return (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c; }

static bool tag_eq(const char *s, const char *t) {
    while (*t) { if (lo(*s++) != *t++) return false; }
    return (*s == 0 || *s == ' ' || *s == '>' || *s == '/' || *s == '\t' || *s == '\n');
}

static void add_doc_line(BrowserTab *tab, u8 kind, const char *text, i16 link_idx) {
    if (tab->line_cnt >= MAX_DOC_LINES) return;
    DocLine *dl = &tab->lines[tab->line_cnt++];
    dl->kind = kind;
    dl->link_idx = link_idx;
    g_strcpy_lim(dl->text, text, sizeof(dl->text));
}

static void extract_title_from_url(const char *url, char *out, usize cap) {
    if (u_strcmp(url, "olive://home") == 0) { g_strcpy_lim(out, "Home", cap); return; }
    if (u_strcmp(url, "olive://network") == 0) { g_strcpy_lim(out, "Network", cap); return; }
    const char *p = url;
    if (str_pfx(p, "https://")) p += 8;
    else if (str_pfx(p, "http://")) p += 7;
    usize i = 0;
    while (*p && *p != '/' && *p != '?' && i + 1 < cap) out[i++] = *p++;
    out[i] = 0;
    if (i == 0) g_strcpy_lim(out, "Page", cap);
}

static void resolve_href(const char *base_url, const char *href, char *out, usize cap) {
    if (str_pfx(href, "http://") || str_pfx(href, "https://") || str_pfx(href, "olive://")) {
        g_strcpy_lim(out, href, cap);
        return;
    }
    const char *p = base_url;
    usize bp = 0;
    if (str_pfx(p, "https://")) { g_append(out, &bp, cap, "https://"); p += 8; }
    else if (str_pfx(p, "http://")) { g_append(out, &bp, cap, "http://"); p += 7; }
    while (*p && *p != '/' && bp + 1 < cap) out[bp++] = *p++;
    out[bp] = 0;
    if (href[0] == '/') {
        g_append(out, &bp, cap, href);
    } else {
        g_append(out, &bp, cap, "/");
        g_append(out, &bp, cap, href);
    }
}

static char map_unicode_ascii(u32 cp) {
    if (cp >= 0x20 && cp <= 0x7E) return (char)cp;
    if (cp == 0xA0) return ' ';
    if (cp == 0x2013 || cp == 0x2014 || cp == 0x2212) return '-';
    if (cp == 0x2018 || cp == 0x2019) return '\'';
    if (cp == 0x201C || cp == 0x201D) return '"';
    if (cp == 0x2022 || cp == 0x00B7) return '*';
    if (cp == 0x2026) return '.';
    if (cp == 0x00A9) return 'c';
    if (cp == 0x00AE) return 'R';
    return ' ';
}

static char decode_entity(const char *s, usize *adv) {
    if (u_strncmp(s, "&amp;", 5) == 0)   { *adv = 5; return '&'; }
    if (u_strncmp(s, "&lt;", 4) == 0)    { *adv = 4; return '<'; }
    if (u_strncmp(s, "&gt;", 4) == 0)    { *adv = 4; return '>'; }
    if (u_strncmp(s, "&quot;", 6) == 0)  { *adv = 6; return '"'; }
    if (u_strncmp(s, "&apos;", 6) == 0)  { *adv = 6; return '\''; }
    if (u_strncmp(s, "&nbsp;", 6) == 0)  { *adv = 6; return ' '; }
    if (u_strncmp(s, "&mdash;", 7) == 0) { *adv = 7; return '-'; }
    if (u_strncmp(s, "&ndash;", 7) == 0) { *adv = 7; return '-'; }
    if (u_strncmp(s, "&rsquo;", 7) == 0) { *adv = 7; return '\''; }
    if (u_strncmp(s, "&lsquo;", 7) == 0) { *adv = 7; return '\''; }
    if (u_strncmp(s, "&ldquo;", 7) == 0) { *adv = 7; return '"'; }
    if (u_strncmp(s, "&rdquo;", 7) == 0) { *adv = 7; return '"'; }
    if (u_strncmp(s, "&hellip;", 8) == 0){ *adv = 8; return '.'; }
    if (u_strncmp(s, "&bull;", 6) == 0)  { *adv = 6; return '*'; }
    if (u_strncmp(s, "&trade;", 7) == 0) { *adv = 7; return 'T'; }
    if (u_strncmp(s, "&reg;", 5) == 0)   { *adv = 5; return 'R'; }
    if (u_strncmp(s, "&copy;", 6) == 0)  { *adv = 6; return 'c'; }
    if (s[0] == '&' && s[1] == '#') {
        usize k = 2;
        u32 cp = 0;
        bool is_hex = false;
        if (s[k] == 'x' || s[k] == 'X') { is_hex = true; k++; }
        while (k < 10 && s[k] && s[k] != ';') {
            char c = s[k];
            if (is_hex) {
                if (c >= '0' && c <= '9') cp = (cp << 4) | (u32)(c - '0');
                else if (c >= 'a' && c <= 'f') cp = (cp << 4) | (u32)(c - 'a' + 10);
                else if (c >= 'A' && c <= 'F') cp = (cp << 4) | (u32)(c - 'A' + 10);
                else break;
            } else {
                if (c >= '0' && c <= '9') cp = cp * 10U + (u32)(c - '0');
                else break;
            }
            k++;
        }
        if (k < 10 && s[k] == ';' && cp > 0) {
            *adv = k + 1;
            return map_unicode_ascii(cp);
        }
    }
    *adv = 1;
    return '&';
}

static u8 skip_tag_id(const char *t) {
    if (tag_eq(t, "script"))   return 1;
    if (tag_eq(t, "style"))    return 2;
    if (tag_eq(t, "svg"))      return 3;
    if (tag_eq(t, "noscript")) return 4;
    return 0;
}

/* Lightweight HTML/text reader & layout engine */
static void parse_html_to_tab(BrowserTab *tab, const char *html, usize len) {
    tab->line_cnt = 0;
    tab->link_cnt = 0;
    tab->scroll_y = 0;

    char cur[124];
    usize cp = 0;
    u8 kind = BLK_TEXT;
    u8 skip_tag = 0;
    bool in_head = false;
    bool in_title = false;
    bool in_pre = false;
    i16  cur_link = -1;
    bool last_space = true;

    #define FLUSH_CUR() do { \
        while (cp > 0 && cur[cp - 1] == ' ') cp--; \
        cur[cp] = 0; \
        if (cp > 0) add_doc_line(tab, kind, cur, cur_link); \
        cp = 0; last_space = true; \
    } while (0)

    usize i = 0;
    while (i < len && tab->line_cnt < MAX_DOC_LINES) {
        if (html[i] == '<') {
            if (i + 4 <= len && u_strncmp(html + i, "<!--", 4) == 0) {
                i += 4;
                while (i + 2 < len && u_strncmp(html + i, "-->", 3) != 0) i++;
                i += (i + 2 < len) ? 3 : 0;
                continue;
            }
            usize ts = i + 1;
            bool closing = (ts < len && html[ts] == '/');
            if (closing) ts++;
            usize te = ts;
            char quote = 0;
            while (te < len) {
                char tc = html[te];
                if (quote) {
                    if (tc == quote) quote = 0;
                } else {
                    if (tc == '"' || tc == '\'') quote = tc;
                    else if (tc == '>') break;
                }
                te++;
            }
            if (te >= len) break;

            const char *t = html + ts;
            usize tl = te - ts;
            usize back = tl;
            while (back > 0 && (t[back - 1] == ' ' || t[back - 1] == '\t' || t[back - 1] == '\n' || t[back - 1] == '\r')) {
                back--;
            }
            bool self_close = (!closing && back > 0 && t[back - 1] == '/');

            u8 st = skip_tag_id(t);
            if (skip_tag != 0) {
                if (closing && st == skip_tag) skip_tag = 0;
                i = te + 1;
                continue;
            }
            if (st != 0) {
                if (!closing && !self_close) skip_tag = st;
                i = te + 1;
                continue;
            }

            if (tag_eq(t, "head")) {
                in_head = !closing && !self_close;
                cp = 0; last_space = true;
            } else if (tag_eq(t, "body")) {
                in_head = false;
                in_title = false;
                cp = 0; last_space = true;
            } else if (tag_eq(t, "title")) {
                if (closing) {
                    cur[cp] = 0;
                    if (cp > 0) g_strcpy_lim(tab->title, cur, sizeof(tab->title));
                    in_title = false;
                } else if (!self_close) {
                    in_title = true;
                }
                cp = 0; last_space = true;
            } else if (!in_head) {
                if (tag_eq(t, "h1"))      { FLUSH_CUR(); kind = closing ? BLK_TEXT : BLK_H1; }
                else if (tag_eq(t, "h2")) { FLUSH_CUR(); kind = closing ? BLK_TEXT : BLK_H2; }
                else if (tag_eq(t, "h3")) { FLUSH_CUR(); kind = closing ? BLK_TEXT : BLK_H3; }
                else if (tag_eq(t, "p") || tag_eq(t, "div") || tag_eq(t, "br") ||
                         tag_eq(t, "section") || tag_eq(t, "article") || tag_eq(t, "tr")) {
                    FLUSH_CUR(); kind = BLK_TEXT;
                } else if (tag_eq(t, "li")) {
                    FLUSH_CUR(); kind = closing ? BLK_TEXT : BLK_LI;
                } else if (tag_eq(t, "pre")) {
                    FLUSH_CUR(); in_pre = !closing; kind = closing ? BLK_TEXT : BLK_CODE;
                } else if (tag_eq(t, "blockquote")) {
                    FLUSH_CUR(); kind = closing ? BLK_TEXT : BLK_QUOTE;
                } else if (tag_eq(t, "hr")) {
                    FLUSH_CUR(); add_doc_line(tab, BLK_HR, "", -1);
                } else if (tag_eq(t, "a")) {
                    if (closing) {
                        FLUSH_CUR();
                        cur_link = -1;
                        kind = BLK_TEXT;
                    } else if (tab->link_cnt < MAX_LINKS) {
                        for (usize k = 0; k + 6 < tl; k++) {
                            if ((t[k] == 'h' || t[k] == 'H') &&
                                (t[k + 1] == 'r' || t[k + 1] == 'R') &&
                                (t[k + 2] == 'e' || t[k + 2] == 'E') &&
                                (t[k + 3] == 'f' || t[k + 3] == 'F') && t[k + 4] == '=') {
                                char q = t[k + 5];
                                usize hs = k + 6;
                                if (q != '"' && q != '\'') { q = ' '; hs = k + 5; }
                                char raw_h[192];
                                usize hp = 0;
                                while (hs < tl && t[hs] != q && t[hs] != '>' && hp + 1 < sizeof(raw_h)) {
                                    raw_h[hp++] = t[hs++];
                                }
                                raw_h[hp] = 0;
                                if (hp > 0) {
                                    FLUSH_CUR();
                                    LinkItem *li = &tab->links[tab->link_cnt];
                                    resolve_href(tab->url, raw_h, li->href, sizeof(li->href));
                                    li->hit = (Rect){ 0, 0, 0, 0 };
                                    cur_link = (i16)tab->link_cnt++;
                                    kind = BLK_LINK;
                                }
                                break;
                            }
                        }
                    }
                }
            }
            i = te + 1;
            continue;
        }
        if (skip_tag != 0 || (in_head && !in_title)) { i++; continue; }

        char c = html[i++];
        if (c == '&') {
            usize adv = 1;
            c = decode_entity(html + i - 1, &adv);
            i += adv - 1;
        }
        if (in_pre) {
            if (c == '\n') { FLUSH_CUR(); continue; }
            if (c == '\r') continue;
            if (c >= 0x20 && c <= 0x7E) {
                if (cp + 1 >= sizeof(cur)) FLUSH_CUR();
                cur[cp++] = c;
            }
            continue;
        }
        if (c == '\n' || c == '\r' || c == '\t' || c == ' ') {
            if (!last_space && cp > 0) {
                if (cp >= 92) FLUSH_CUR();
                else { cur[cp++] = ' '; last_space = true; }
            }
        } else if ((u8)c >= 0x20 && (u8)c <= 0x7E) {
            usize max_line = (kind == BLK_H1) ? 54 : ((kind == BLK_H2) ? 66 : 84);
            if (cp >= max_line) {
                usize back = cp;
                while (back > 20 && cur[back - 1] != ' ') back--;
                if (back > 20 && cur[back - 1] == ' ') {
                    cur[back - 1] = 0;
                    add_doc_line(tab, kind, cur, cur_link);
                    usize rem = cp - back;
                    for (usize j = 0; j < rem; j++) cur[j] = cur[back + j];
                    cp = rem;
                } else {
                    FLUSH_CUR();
                }
            }
            cur[cp++] = c;
            last_space = false;
        }
    }
    FLUSH_CUR();
    #undef FLUSH_CUR

    if (tab->line_cnt == 0) add_doc_line(tab, BLK_TEXT, "(empty page)", -1);
}

static void fetch_worker_entry(u64 arg) {
    (void)arg;
    netd_http_fetch_vmo(g_fetch_url, g_fetch_vmo, (OliveHttpResp *)g_fetch_va);
    g_fetch_done = true;
    sys_exit(0);
}

static void finish_async_fetch(void) {
    if (!g_fetch_done) return;
    g_fetch_done = false;
    g_fetch_busy = false;

    if (g_fetch_tab >= 0 && g_fetch_tab < MAX_TABS && g_fetch_va != 0) {
        BrowserTab *tab = &g_tabs[g_fetch_tab];
        OliveHttpResp *r = (OliveHttpResp *)g_fetch_va;
        tab->is_internal = false;
        tab->is_https = r->is_https != 0;
        tab->tls_cipher = r->tls_cipher;
        tab->resolved_ip = r->resolved_ip;
        tab->status_code = r->status_code;
        tab->rtt_ms = r->rtt_ms;
        tab->body_len = r->body_len;
        g_strcpy_lim(tab->cert_cn, r->tls_cert_cn, sizeof(tab->cert_cn));
        g_strcpy_lim(tab->error_msg, r->error_msg, sizeof(tab->error_msg));
        if (r->final_url[0]) g_strcpy_lim(tab->url, r->final_url, sizeof(tab->url));
        extract_title_from_url(tab->url, tab->title, sizeof(tab->title));

        if (r->error_msg[0]) {
            tab->line_cnt = 0;
            tab->link_cnt = 0;
            add_doc_line(tab, BLK_H1, "Unable to Load Page", -1);
            add_doc_line(tab, BLK_QUOTE, r->error_msg, -1);
            add_doc_line(tab, BLK_TEXT, "Verify Ethernet link, DHCP lease, or TLS 1.3 server availability.", -1);
        } else {
            const char *body = (const char *)(g_fetch_va + OLIVE_HTTP_BODY_OFF);
            parse_html_to_tab(tab, body, r->body_len);
        }
        if (g_fetch_tab == g_active_tab) {
            g_strcpy_lim(g_url_edit, tab->url, sizeof(g_url_edit));
            g_url_len = u_strlen(g_url_edit);
        }
    }
    netd_get_status(&g_net_status);
    wm_request_redraw();
}

static void push_history(BrowserTab *tab, const char *url) {
    if (tab->hist_idx >= 0 && u_strcmp(tab->hist[tab->hist_idx], url) == 0) return;
    if (tab->hist_idx + 1 < tab->hist_len) tab->hist_len = tab->hist_idx + 1;
    if (tab->hist_len >= MAX_HIST) {
        for (int i = 1; i < MAX_HIST; i++) g_strcpy_lim(tab->hist[i - 1], tab->hist[i], 256);
        tab->hist_len = MAX_HIST - 1;
    }
    g_strcpy_lim(tab->hist[tab->hist_len], url, 256);
    tab->hist_idx = tab->hist_len++;
}

static void load_url_in_tab(i32 tidx, const char *raw_url, bool record_hist) {
    if (tidx < 0 || tidx >= MAX_TABS) return;
    BrowserTab *tab = &g_tabs[tidx];
    char url[256];
    g_strcpy_lim(url, raw_url, sizeof(url));

    /* Auto-prepend https:// if user typed a bare domain */
    if (!str_pfx(url, "olive://") && !str_pfx(url, "http://") && !str_pfx(url, "https://")) {
        char tmp[256];
        usize tp = 0;
        g_append(tmp, &tp, sizeof(tmp), "https://");
        g_append(tmp, &tp, sizeof(tmp), url);
        g_strcpy_lim(url, tmp, sizeof(url));
    }

    g_strcpy_lim(tab->url, url, sizeof(tab->url));
    g_strcpy_lim(g_url_edit, url, sizeof(g_url_edit));
    g_url_len = u_strlen(g_url_edit);
    tab->scroll_y = 0;
    tab->error_msg[0] = 0;
    g_sec_popover = false;
    if (record_hist) push_history(tab, url);

    if (u_strcmp(url, "olive://home") == 0) {
        tab->is_internal = true; tab->is_https = false; tab->tls_cipher = 0;
        tab->status_code = 200; tab->line_cnt = 0; tab->link_cnt = 0;
        g_strcpy_lim(tab->title, "Home", sizeof(tab->title));
        netd_get_status(&g_net_status);
        wm_request_redraw();
        return;
    }
    if (u_strcmp(url, "olive://network") == 0) {
        tab->is_internal = true; tab->is_https = false; tab->tls_cipher = 0;
        tab->status_code = 200; tab->line_cnt = 0; tab->link_cnt = 0;
        g_strcpy_lim(tab->title, "Network", sizeof(tab->title));
        netd_get_status(&g_net_status);
        g_memset(g_diag_net_buf, 0, sizeof(g_diag_net_buf));
        sys_diag_text(INIT_CAP_SYSINFO, OLIVE_DIAG_NET, g_diag_net_buf, sizeof(g_diag_net_buf));
        wm_request_redraw();
        return;
    }

    if (!g_has_netd) {
        tab->is_internal = false; tab->is_https = false;
        g_strcpy_lim(tab->error_msg, "netd service is not running", sizeof(tab->error_msg));
        tab->line_cnt = 0;
        add_doc_line(tab, BLK_H1, "Network Service Unavailable", -1);
        add_doc_line(tab, BLK_QUOTE, "PID 4 netd channel capability was not granted.", -1);
        return;
    }
    if (g_fetch_busy) return;

    if (g_fetch_vmo == 0) {
        i64 v = sys_vmo_create(OLIVE_HTTP_VMO_SIZE);
        if (v <= 0) return;
        g_fetch_vmo = (u32)v;
        if (sys_vmo_map(g_fetch_vmo, 0, VMO_PROT_READ | VMO_PROT_WRITE, &g_fetch_va) != OLIVE_OK) {
            return;
        }
    }
    g_strcpy_lim(g_fetch_url, url, sizeof(g_fetch_url));
    g_fetch_tab = tidx;
    g_fetch_done = false;
    g_fetch_busy = true;
    tab->is_internal = false;
    tab->is_https = str_pfx(url, "https://");
    extract_title_from_url(url, tab->title, sizeof(tab->title));

    u32 thr_cap = 0;
    if (sys_thread_create(fetch_worker_entry,
                          (u64)(g_fetch_stack + sizeof(g_fetch_stack)),
                          0, &thr_cap) == OLIVE_OK) {
        sys_cap_close(thr_cap);
    } else {
        /* Fallback synchronous fetch if thread creation fails */
        fetch_worker_entry(0);
        finish_async_fetch();
    }
    wm_request_redraw();
}

void app_browser_navigate(const char *url) {
    load_url_in_tab(g_active_tab, url, true);
}

void app_browser_init(void) {
    g_memset(g_tabs, 0, sizeof(g_tabs));
    g_tabs[0].used = true;
    g_tabs[0].hist_idx = -1;
    g_active_tab = 0;
    load_url_in_tab(0, "olive://home", true);
}

static void browser_on_tick(Window *win, u64 now_ns) {
    (void)win;
    if (g_fetch_done) finish_async_fetch();
    if (g_fetch_busy && (now_ns - g_last_anim_ns) > 45000000ULL) {
        g_last_anim_ns = now_ns;
        g_anim_tick = (g_anim_tick + 1) % 64;
        wm_request_redraw();
    }
    if (g_url_focus && (now_ns - g_last_blink_ns) > 500000000ULL) {
        g_last_blink_ns = now_ns;
        g_blink_on = !g_blink_on;
        wm_request_redraw();
    }
}

/* Built-in olive://home renderer */
static void draw_home_page(BrowserTab *tab, i32 x, i32 y, i32 w, i32 h) {
    (void)tab; (void)h;
    i32 max_w = w > 720 ? 680 : w - 48;
    i32 lx = x + (w - max_w) / 2;
    i32 cy = y + 34;

    /* Hero emblem with soft multi-layer glow + headline */
    i32 hcx = lx + max_w / 2;
    i32 hcy = cy + 20;
    gfx_fill_circle(hcx, hcy, 54, ARGB(10, (g_th->accent >> 16) & 0xFF, (g_th->accent >> 8) & 0xFF, g_th->accent & 0xFF));
    gfx_fill_circle(hcx, hcy, 44, ARGB(18, (g_th->accent >> 16) & 0xFF, (g_th->accent >> 8) & 0xFF, g_th->accent & 0xFF));
    gfx_fill_circle(hcx, hcy, 36, g_th->accent_soft);
    gfx_stroke_circle(hcx, hcy, 36, ARGB(65, (g_th->accent >> 16) & 0xFF, (g_th->accent >> 8) & 0xFF, g_th->accent & 0xFF));
    gfx_draw_olive_logo_sz(hcx, hcy, 40, g_th->accent);
    i32 tw = gfx_text_w(&g_font_ui28, "Olive Browser");
    gfx_draw_text(&g_font_ui28, lx + (max_w - tw) / 2, cy + 66, "Olive Browser", g_th->text_primary);
    const char *sub = "Capability-isolated Ring 3 engine  |  TLS 1.3 (X25519 + AES-GCM / ChaCha20)";
    i32 sw = gfx_text_w(&g_font_ui12, sub);
    gfx_draw_text(&g_font_ui12, lx + (max_w - sw) / 2, cy + 104, sub, g_th->text_secondary);

    cy += 136;

    /* Network & RTL8851BE status card */
    ui_card(lx, cy, max_w, 86);

    gfx_fill_circle(lx + 22, cy + 24, 4, g_net_status.dhcp_ok ? g_th->ok : g_th->warn);
    gfx_draw_text(&g_font_ui15b, lx + 34, cy + 16,
                  g_net_status.dhcp_ok ? "Network Connected (e1000e)" : "Awaiting Network Link",
                  g_th->text_primary);

    char ip_line[96];
    usize ip_p = 0;
    if (g_net_status.dhcp_ok) {
        char ip_s[20], gw_s[20], dns_s[20];
        gui_fmt_ipv4(g_net_status.ip, ip_s, sizeof(ip_s));
        gui_fmt_ipv4(g_net_status.gateway, gw_s, sizeof(gw_s));
        gui_fmt_ipv4(g_net_status.dns, dns_s, sizeof(dns_s));
        g_append(ip_line, &ip_p, sizeof(ip_line), "IPv4 ");
        g_append(ip_line, &ip_p, sizeof(ip_line), ip_s);
        g_append(ip_line, &ip_p, sizeof(ip_line), "   GW ");
        g_append(ip_line, &ip_p, sizeof(ip_line), gw_s);
        g_append(ip_line, &ip_p, sizeof(ip_line), "   DNS ");
        g_append(ip_line, &ip_p, sizeof(ip_line), dns_s);
    } else {
        g_append(ip_line, &ip_p, sizeof(ip_line), "No active DHCP lease.");
    }
    gfx_draw_text(&g_font_mono13, lx + 20, cy + 42, ip_line, g_th->accent);
    gfx_draw_text(&g_font_ui12, lx + 20, cy + 62,
                  g_net_status.has_rtw89 ? "WiFi: RTL8851BE PCIe detected (awaiting rtw8851b_fw.bin)"
                                         : "WiFi: RTL8851BE probe ready for Intel N150 hardware",
                  g_th->text_muted);

    cy += 110;

    /* Quick-launch tiles */
    gfx_draw_text(&g_font_ui12, lx, cy, "QUICK ACCESS", g_th->text_muted);
    cy += 22;
    struct { const char *t; const char *u; } tiles[3] = {
        { "Network Diagnostics", "olive://network" },
        { "example.com (HTTPS)", "https://example.com" },
        { "CERN First Web Page", "http://info.cern.ch" },
    };
    i32 gap = 14;
    i32 tw_card = (max_w - gap * 2) / 3;
    for (int i = 0; i < 3; i++) {
        Rect tr = { lx + i * (tw_card + gap), cy, tw_card, 68 };
        ui_card(tr.x, tr.y, tr.w, tr.h);
        gfx_draw_text(&g_font_ui14, tr.x + 14, tr.y + 16, tiles[i].t, g_th->text_primary);
        gfx_draw_text_trunc(&g_font_ui12, tr.x + 14, tr.y + 38, tr.w - 28, tiles[i].u, g_th->accent);
    }
}

/* Built-in olive://network diagnostics page */
static void draw_network_page(BrowserTab *tab, i32 x, i32 y, i32 w, i32 h) {
    (void)tab; (void)h;
    i32 max_w = w > 760 ? 720 : w - 48;
    i32 lx = x + (w - max_w) / 2;
    i32 cy = y + 26;

    gfx_draw_text(&g_font_ui28, lx, cy, "Network & WiFi", g_th->text_primary);
    gfx_draw_text(&g_font_ui14, lx, cy + 36, "Isolated Ring 3 netd (PID 3) + kernel e1000e & RTL8851BE probe",
                  g_th->text_secondary);
    cy += 68;

    gfx_fill_rrect(lx, cy, max_w, 128, 12, g_th->card_bg);
    gfx_stroke_rrect(lx, cy, max_w, 128, 12, g_th->border_subtle);
    char line[96];
    char ip_s[20], mask_s[20], gw_s[20], dns_s[20];
    gui_fmt_ipv4(g_net_status.ip, ip_s, sizeof(ip_s));
    gui_fmt_ipv4(g_net_status.mask, mask_s, sizeof(mask_s));
    gui_fmt_ipv4(g_net_status.gateway, gw_s, sizeof(gw_s));
    gui_fmt_ipv4(g_net_status.dns, dns_s, sizeof(dns_s));

    usize p = 0;
    g_append(line, &p, sizeof(line), "IPv4 Address   : "); g_append(line, &p, sizeof(line), ip_s);
    gfx_draw_text(&g_font_mono13, lx + 18, cy + 16, line, g_th->accent);
    p = 0; g_append(line, &p, sizeof(line), "Subnet / GW    : "); g_append(line, &p, sizeof(line), mask_s);
    g_append(line, &p, sizeof(line), "  /  "); g_append(line, &p, sizeof(line), gw_s);
    gfx_draw_text(&g_font_mono13, lx + 18, cy + 38, line, g_th->text_primary);
    p = 0; g_append(line, &p, sizeof(line), "DNS Server     : "); g_append(line, &p, sizeof(line), dns_s);
    gfx_draw_text(&g_font_mono13, lx + 18, cy + 60, line, g_th->text_primary);
    p = 0; g_append(line, &p, sizeof(line), "TLS 1.3 Crypto : ");
    g_append(line, &p, sizeof(line), g_net_status.tls_ready ? "PASS (X25519, AES-128-GCM, ChaCha20-Poly1305)" : "OFFLINE");
    gfx_draw_text(&g_font_mono13, lx + 18, cy + 82, line, g_net_status.tls_ready ? g_th->ok : g_th->danger);
    p = 0; g_append(line, &p, sizeof(line), "Packets        : TX=");
    p += g_fmt_u64(line + p, sizeof(line) - p, g_net_status.tx_packets);
    g_append(line, &p, sizeof(line), "  RX=");
    p += g_fmt_u64(line + p, sizeof(line) - p, g_net_status.rx_packets);
    gfx_draw_text(&g_font_mono13, lx + 18, cy + 104, line, g_th->text_secondary);

    cy += 146;
    gfx_fill_rrect(lx, cy, max_w, 260, 12, g_th->term_bg);
    gfx_stroke_rrect(lx, cy, max_w, 260, 12, g_th->border_subtle);
    gfx_draw_text(&g_font_ui12, lx + 16, cy + 12, "KERNEL HARDWARE & RTL8851BE PROBE REPORT", g_th->text_muted);

    i32 ty = cy + 34;
    char dline[120];
    usize dp = 0;
    for (usize i = 0; g_diag_net_buf[i]; i++) {
        char c = g_diag_net_buf[i];
        if (c == '\n' || dp + 1 >= sizeof(dline)) {
            dline[dp] = 0;
            if (ty + 18 > cy + 252) break;
            u32 col = (str_pfx(dline, "Ethernet:") || str_pfx(dline, "WiFi:")) ? g_th->info : g_th->text_primary;
            gfx_draw_text_trunc(&g_font_mono13, lx + 16, ty, max_w - 32, dline, col);
            ty += 18; dp = 0;
        } else if (c != '\r') dline[dp++] = c;
    }
    if (dp > 0 && ty + 18 <= cy + 252) {
        dline[dp] = 0;
        gfx_draw_text_trunc(&g_font_mono13, lx + 16, ty, max_w - 32, dline, g_th->text_primary);
    }
}

static void draw_html_doc(BrowserTab *tab, i32 x, i32 y, i32 w, i32 h) {
    i32 max_w = w > 760 ? 700 : w - 48;
    i32 lx = x + (w - max_w) / 2;
    i32 cy = y + 22 - tab->scroll_y;

    for (u32 i = 0; i < tab->link_cnt; i++) tab->links[i].hit = (Rect){ 0, 0, 0, 0 };

    u8 prev_kind = BLK_TEXT;
    for (u32 i = 0; i < tab->line_cnt; i++) {
        DocLine *dl = &tab->lines[i];
        i32 lh = 22;
        if (dl->kind == BLK_CODE && prev_kind != BLK_CODE) cy += 8;
        if (dl->kind == BLK_QUOTE && prev_kind != BLK_QUOTE) cy += 8;
        if (dl->kind == BLK_LINK && prev_kind != BLK_LINK) cy += 8;
        if (dl->kind == BLK_H1) {
            cy += 8;
            if (cy + 36 > y && cy < y + h) {
                gfx_draw_text_trunc(&g_font_ui28, lx, cy, max_w, dl->text, g_th->text_primary);
            }
            cy += 42;
        } else if (dl->kind == BLK_H2) {
            cy += 6;
            if (cy + 26 > y && cy < y + h) {
                gfx_draw_text_trunc(&g_font_ui17, lx, cy, max_w, dl->text, g_th->accent);
            }
            cy += 28;
        } else if (dl->kind == BLK_H3) {
            if (cy + 22 > y && cy < y + h) {
                gfx_draw_text_trunc(&g_font_ui15b, lx, cy, max_w, dl->text, g_th->text_primary);
            }
            cy += 24;
        } else if (dl->kind == BLK_LI) {
            if (cy + 22 > y && cy < y + h) {
                gfx_fill_circle(lx + 10, cy + 9, 2, g_th->accent);
                gfx_draw_text_trunc(&g_font_ui14, lx + 20, cy, max_w - 20, dl->text, g_th->text_primary);
            }
            cy += 22;
        } else if (dl->kind == BLK_CODE) {
            bool first_c = (prev_kind != BLK_CODE);
            bool last_c = (i + 1 >= tab->line_cnt || tab->lines[i + 1].kind != BLK_CODE);
            i32 bh = 22 + (first_c ? 4 : 0) + (last_c ? 4 : 0);
            if (cy + bh > y && cy < y + h) {
                gfx_fill_rrect(lx, cy, max_w, bh, (first_c || last_c) ? 6 : 0, ARGB(115, 0, 0, 0));
                gfx_draw_text_trunc(&g_font_mono13, lx + 12, cy + (first_c ? 6 : 3),
                                    max_w - 24, dl->text, g_th->accent);
            }
            cy += bh + (last_c ? 6 : 0);
        } else if (dl->kind == BLK_QUOTE) {
            if (cy + 24 > y && cy < y + h) {
                gfx_fill_rrect(lx, cy, 3, 19, 1, g_th->accent);
                gfx_draw_text_trunc(&g_font_ui14, lx + 14, cy, max_w - 14, dl->text, g_th->text_secondary);
            }
            cy += 24;
        } else if (dl->kind == BLK_HR) {
            if (cy + 12 > y && cy < y + h) gfx_hline(lx, cy + 6, max_w, g_th->border_subtle);
            cy += 16;
        } else if (dl->kind == BLK_LINK) {
            bool hov = (dl->link_idx >= 0 && dl->link_idx == g_hover_link);
            i32 tw = gfx_text_w(&g_font_ui14, dl->text);
            if (cy + 22 > y && cy < y + h) {
                u32 col = hov ? g_th->accent_hover : g_th->info;
                gfx_draw_text_trunc(&g_font_ui14, lx, cy, max_w, dl->text, col);
                gfx_hline(lx, cy + 16, tw < max_w ? tw : max_w, col);
                if (dl->link_idx >= 0 && (u32)dl->link_idx < tab->link_cnt) {
                    tab->links[dl->link_idx].hit = (Rect){ lx, cy, tw < max_w ? tw : max_w, 20 };
                }
            }
            cy += lh;
        } else {
            if (cy + 22 > y && cy < y + h) {
                gfx_draw_text_trunc(&g_font_ui14, lx, cy, max_w, dl->text, g_th->text_primary);
            }
            cy += lh;
        }
        prev_kind = dl->kind;
    }
    tab->total_h = (cy + tab->scroll_y) - y + 32;
}

static void browser_draw(Window *win, i32 cx, i32 cy, i32 cw, i32 ch) {
    (void)win;
    BrowserTab *tab = &g_tabs[g_active_tab];

    /* 1. Tab Bar (34px) */
    gfx_fill_rect(cx, cy, cw, 34, g_th->card_bg);
    gfx_hline(cx, cy + 33, cw, g_th->border_subtle);
    i32 tx = cx + 10;
    for (int i = 0; i < MAX_TABS; i++) {
        if (!g_tabs[i].used) continue;
        bool act = (i == g_active_tab);
        i32 tw = 148;
        Rect tr = { tx, cy + 5, tw, 25 };
        if (act) {
            gfx_fill_rrect(tr.x, tr.y, tr.w, tr.h, 7, g_th->card_bg_alt);
            gfx_stroke_rrect(tr.x, tr.y, tr.w, tr.h, 7, ARGB(34, 255, 255, 255));
            gfx_hline(tr.x + 7, tr.y, tr.w - 14, ARGB(52, 255, 255, 255));
        }
        u32 dot = g_tabs[i].is_internal ? g_th->accent : (g_tabs[i].is_https ? g_th->ok : g_th->warn);
        gfx_fill_circle(tr.x + 12, tr.y + 12, 3, dot);
        gfx_draw_text_trunc(&g_font_ui12, tr.x + 22, tr.y + 6, tw - 44, g_tabs[i].title,
                            act ? g_th->text_primary : g_th->text_secondary);
        i32 xcx = tr.x + tw - 12, xcy = tr.y + 12;
        gfx_draw_line_aa(xcx - 3, xcy - 3, xcx + 3, xcy + 3, g_th->text_muted);
        gfx_draw_line_aa(xcx + 3, xcy - 3, xcx - 3, xcy + 3, g_th->text_muted);
        tx += tw + 6;
    }
    /* New tab + button */
    if (tx + 30 < cx + cw) {
        gfx_fill_rrect(tx, cy + 6, 24, 23, 6, ARGB(22, 255, 255, 255));
        gfx_draw_text_center(&g_font_ui14, (Rect){ tx, cy + 6, 24, 23 }, "+", g_th->text_secondary);
    }

    /* 2. Navigation Bar (44px) */
    i32 ny = cy + 34;
    gfx_fill_rect(cx, ny, cw, 44, g_th->win_title_active);
    gfx_hline(cx, ny + 43, cw, g_th->border_subtle);

    /* Back / Forward / Reload circular vector buttons */
    for (int i = 0; i < 3; i++) {
        i32 bcx = cx + 10 + i * 32 + 13;
        i32 bcy = ny + 22;
        gfx_fill_circle(bcx, bcy, 13, ARGB(18, 255, 255, 255));
        gfx_stroke_circle(bcx, bcy, 13, ARGB(26, 255, 255, 255));
        if (i == 0) {
            gfx_draw_chevron(bcx - 1, bcy, 8, 0, g_th->text_primary, 2);
        } else if (i == 1) {
            gfx_draw_chevron(bcx + 1, bcy, 8, 1, g_th->text_primary, 2);
        } else {
            gfx_draw_arc(bcx, bcy, 5, 2, 0.12f, 0.88f, g_th->text_primary);
            gfx_draw_line_aa(bcx + 2, bcy - 7, bcx + 6, bcy - 4, g_th->text_primary);
            gfx_draw_line_aa(bcx + 6, bcy - 4, bcx + 2, bcy - 2, g_th->text_primary);
        }
    }

    /* Rounded Omnibox with Security Lock + Shield Badge */
    i32 ox = cx + 114;
    i32 ow = cw - 128;
    Rect omni = { ox, ny + 7, ow, 30 };
    gfx_fill_rrect(omni.x, omni.y, omni.w, omni.h, 15, g_th->term_bg);
    gfx_stroke_rrect(omni.x, omni.y, omni.w, omni.h, 15,
                     g_url_focus ? ARGB(120, (g_th->accent >> 16) & 0xFF, (g_th->accent >> 8) & 0xFF, g_th->accent & 0xFF)
                                 : g_th->border_subtle);

    /* Security badge inside left of omnibox */
    const char *badge = tab->is_internal ? "OLIVE" : (tab->is_https ? "TLS 1.3" : "HTTP");
    u32 badge_col = tab->is_internal ? g_th->accent : (tab->is_https ? g_th->ok : g_th->warn);
    u32 badge_bg = tab->is_internal ? g_th->accent_soft
                   : (tab->is_https ? ARGB(42, 110, 214, 140) : ARGB(42, 240, 186, 78));
    bool show_lock = (tab->is_internal || tab->is_https);
    i32 lock_pad = show_lock ? 12 : 0;
    i32 bw = gfx_text_w(&g_font_ui12, badge) + 14 + lock_pad;
    gfx_fill_rrect(omni.x + 5, omni.y + 5, bw, 20, 10, badge_bg);
    if (show_lock) {
        i32 lkx = omni.x + 14;
        i32 lky = omni.y + 15;
        gfx_draw_arc(lkx, lky - 2, 3, 1, 0.75f, 0.25f, badge_col);
        gfx_fill_rrect(lkx - 4, lky - 1, 8, 6, 1, badge_col);
    }
    gfx_draw_text(&g_font_ui12, omni.x + 12 + lock_pad, omni.y + 8, badge, badge_col);

    const char *disp_url = g_url_focus ? g_url_edit : tab->url;
    i32 ux = omni.x + bw + 14;
    if (g_url_focus && g_url_sel_all && g_url_len > 0) {
        i32 sw = gfx_text_w(&g_font_ui14, disp_url);
        gfx_fill_rrect(ux - 3, omni.y + 5, sw + 6, 20, 4, g_th->accent_soft);
    }
    i32 end_x = gfx_draw_text(&g_font_ui14, ux, omni.y + 7, disp_url, g_th->text_primary);
    if (g_url_focus && !g_url_sel_all && g_blink_on) {
        gfx_fill_rrect(end_x + 1, omni.y + 7, 2, 16, 1, g_th->accent);
    }

    /* Animated loading bar */
    if (g_fetch_busy) {
        i32 bar_w = cw / 3;
        i32 bx = cx + ((i32)(g_anim_tick * (u32)(cw + bar_w)) / 64) - bar_w;
        gfx_fill_rect(bx, ny + 42, bar_w, 2, g_th->accent);
    }

    /* 3. Bookmarks Strip (28px) */
    i32 by = ny + 44;
    gfx_fill_rect(cx, by, cw, 28, g_th->card_bg);
    gfx_hline(cx, by + 27, cw, g_th->border_subtle);
    static const char *bm_lbl[4] = { "Home", "Network", "example.com", "info.cern.ch" };
    i32 bx = cx + 12;
    for (int i = 0; i < 4; i++) {
        i32 pw = gfx_text_w(&g_font_ui12, bm_lbl[i]) + 16;
        gfx_fill_rrect(bx, by + 4, pw, 20, 10, ARGB(20, 255, 255, 255));
        gfx_draw_text(&g_font_ui12, bx + 8, by + 7, bm_lbl[i], g_th->text_secondary);
        bx += pw + 8;
    }

    /* 4. Content Viewport (rounded cleanly by WM corner mask) */
    i32 vy = by + 28;
    i32 vh = ch - (vy - cy);
    gfx_fill_rect(cx, vy, cw, vh, g_th->term_bg);

    Rect prev = gfx_get_clip();
    gfx_set_clip(rect_intersect((Rect){ cx + 1, vy, cw - 2, vh - 1 }, prev));
    if (u_strcmp(tab->url, "olive://home") == 0) {
        draw_home_page(tab, cx, vy, cw, vh);
    } else if (u_strcmp(tab->url, "olive://network") == 0) {
        draw_network_page(tab, cx, vy, cw, vh);
    } else if (g_fetch_busy && g_fetch_tab == g_active_tab) {
        i32 max_w = cw > 640 ? 600 : cw - 48;
        i32 lx = cx + (cw - max_w) / 2;
        i32 ly = vy + 60;
        ui_card(lx, ly, max_w, 92);
        char lmsg[160];
        usize lp = 0;
        g_append(lmsg, &lp, sizeof(lmsg), "Loading ");
        g_append(lmsg, &lp, sizeof(lmsg), g_fetch_url);
        g_append(lmsg, &lp, sizeof(lmsg), "...");
        gfx_draw_text_trunc(&g_font_ui15b, lx + 20, ly + 22, max_w - 40, lmsg, g_th->text_primary);
        gfx_draw_text(&g_font_ui12, lx + 20, ly + 50,
                      tab->is_https ? "Resolving DNS and negotiating TLS 1.3 over WiFi..."
                                    : "Resolving DNS and fetching HTTP response...",
                      g_th->accent);
    } else {
        draw_html_doc(tab, cx, vy, cw, vh);
    }
    gfx_set_clip(prev);

    /* Delicate scrollbar */
    if (!tab->is_internal && tab->total_h > vh) {
        i32 max_sc = tab->total_h - vh;
        i32 th = (vh * vh) / tab->total_h;
        if (th < 28) th = 28;
        i32 ty = vy + 6 + ((vh - th - 14) * tab->scroll_y) / (max_sc > 0 ? max_sc : 1);
        gfx_fill_rrect(cx + cw - 8, ty, 4, th, 2, ARGB(95, 220, 232, 210));
    }

    /* 5. Security Inspector Popover */
    if (g_sec_popover) {
        Rect pr = { ox + 4, ny + 40, 320, 152 };
        gfx_draw_shadow(pr.x, pr.y, pr.w, pr.h, 12, 14, 130);
        gfx_draw_glass_panel(pr.x, pr.y, pr.w, pr.h, 12, g_th->win_title_active, g_th->border_light, g_th->border_light);
        gfx_fill_circle(pr.x + 18, pr.y + 20, 4, badge_col);
        gfx_draw_text(&g_font_ui15b, pr.x + 28, pr.y + 12,
                      tab->is_https ? "Connection Secured (TLS 1.3)"
                                    : (tab->is_internal ? "Olive Internal Page" : "Unencrypted HTTP"),
                      g_th->text_primary);
        gfx_hline(pr.x + 12, pr.y + 36, pr.w - 24, g_th->border_subtle);
        const char *cs = (tab->tls_cipher == 0x1301) ? "TLS_AES_128_GCM_SHA256"
                         : ((tab->tls_cipher == 0x1303) ? "TLS_CHACHA20_POLY1305_SHA256" : "None");
        gfx_draw_text(&g_font_ui12, pr.x + 14, pr.y + 46, "Cipher:", g_th->text_muted);
        gfx_draw_text(&g_font_mono13, pr.x + 74, pr.y + 45, cs, g_th->accent);
        gfx_draw_text(&g_font_ui12, pr.x + 14, pr.y + 68, "KEX:", g_th->text_muted);
        gfx_draw_text(&g_font_mono13, pr.x + 74, pr.y + 67, tab->is_https ? "X25519 (RFC 7748)" : "n/a", g_th->text_primary);
        gfx_draw_text(&g_font_ui12, pr.x + 14, pr.y + 90, "Cert CN:", g_th->text_muted);
        gfx_draw_text_trunc(&g_font_mono13, pr.x + 74, pr.y + 89, pr.w - 86,
                            tab->cert_cn[0] ? tab->cert_cn : "n/a", g_th->text_primary);
        char ip_s[20];
        gui_fmt_ipv4(tab->resolved_ip, ip_s, sizeof(ip_s));
        char meta[64];
        usize mp = 0;
        g_append(meta, &mp, sizeof(meta), "HTTP ");
        mp += g_fmt_i64(meta + mp, sizeof(meta) - mp, tab->status_code);
        g_append(meta, &mp, sizeof(meta), "  |  ");
        mp += g_fmt_u64(meta + mp, sizeof(meta) - mp, tab->rtt_ms);
        g_append(meta, &mp, sizeof(meta), "ms  |  ");
        g_append(meta, &mp, sizeof(meta), ip_s);
        gfx_draw_text(&g_font_mono13, pr.x + 14, pr.y + 116, meta, g_th->text_secondary);
    }
}

static void browser_on_key(Window *win, u32 key, u32 mods) {
    (void)win;
    if (key == 12 || ((mods & OLIVE_MOD_CTRL) && (key == 'l' || key == 'L'))) {
        g_url_focus = true;
        g_url_sel_all = true;
        g_strcpy_lim(g_url_edit, g_tabs[g_active_tab].url, sizeof(g_url_edit));
        g_url_len = u_strlen(g_url_edit);
        return;
    }
    if (key == OLIVE_KEY_ESC) {
        g_url_focus = false;
        g_url_sel_all = false;
        g_sec_popover = false;
        return;
    }
    if (g_url_focus) {
        if (key == OLIVE_KEY_ENTER || key == '\r') {
            g_url_edit[g_url_len] = 0;
            g_url_focus = false;
            g_url_sel_all = false;
            load_url_in_tab(g_active_tab, g_url_edit, true);
        } else if (key == OLIVE_KEY_BS || key == 127) {
            if (g_url_sel_all) { g_url_edit[0] = 0; g_url_len = 0; g_url_sel_all = false; }
            else if (g_url_len > 0) g_url_edit[--g_url_len] = 0;
        } else if (key >= 0x20 && key <= 0x7E && g_url_len + 1 < sizeof(g_url_edit)) {
            if (g_url_sel_all) { g_url_edit[0] = 0; g_url_len = 0; g_url_sel_all = false; }
            g_url_edit[g_url_len++] = (char)key;
            g_url_edit[g_url_len] = 0;
        }
        return;
    }
    BrowserTab *tab = &g_tabs[g_active_tab];
    if (key == OLIVE_KEY_PGDN || key == ' ') {
        tab->scroll_y += 180;
    } else if (key == OLIVE_KEY_PGUP) {
        tab->scroll_y -= 180;
        if (tab->scroll_y < 0) tab->scroll_y = 0;
    }
}

static void browser_on_mouse(Window *win, i32 lx, i32 ly, i32 dx, i32 dy,
                             u32 buttons, u32 evt_type, u32 btn_code, bool pressed) {
    (void)dx; (void)dy; (void)buttons; (void)btn_code;
    BrowserTab *tab = &g_tabs[g_active_tab];
    i32 cw = win->rect.w - 2;

    if (evt_type == OLIVE_EVT_MOUSE_MOVE) {
        i32 nhov = -1;
        for (u32 i = 0; i < tab->link_cnt; i++) {
            Rect hr = tab->links[i].hit;
            if (hr.w > 0 && pt_in_rect(win->rect.x + 1 + lx, win->rect.y + 34 + ly, hr)) {
                nhov = (i32)i; break;
            }
        }
        g_hover_link = nhov;
        return;
    }
    if (evt_type != OLIVE_EVT_MOUSE_BTN || !pressed) return;

    /* 1. Tab bar clicks */
    if (ly < 34) {
        i32 tx = 10;
        for (int i = 0; i < MAX_TABS; i++) {
            if (!g_tabs[i].used) continue;
            if (lx >= tx && lx < tx + 148) {
                if (lx >= tx + 128) {
                    /* Close tab if more than 1 open */
                    int open_cnt = 0;
                    for (int j = 0; j < MAX_TABS; j++) if (g_tabs[j].used) open_cnt++;
                    if (open_cnt > 1) {
                        g_tabs[i].used = false;
                        if (g_active_tab == i) {
                            for (int j = 0; j < MAX_TABS; j++) if (g_tabs[j].used) { g_active_tab = j; break; }
                        }
                    }
                } else {
                    g_active_tab = i;
                    g_strcpy_lim(g_url_edit, g_tabs[i].url, sizeof(g_url_edit));
                    g_url_len = u_strlen(g_url_edit);
                }
                return;
            }
            tx += 154;
        }
        if (lx >= tx && lx < tx + 26) {
            for (int i = 0; i < MAX_TABS; i++) {
                if (!g_tabs[i].used) {
                    g_memset(&g_tabs[i], 0, sizeof(g_tabs[i]));
                    g_tabs[i].used = true;
                    g_tabs[i].hist_idx = -1;
                    g_active_tab = i;
                    load_url_in_tab(i, "olive://home", true);
                    break;
                }
            }
        }
        return;
    }

    /* 2. Navigation bar */
    if (ly >= 34 && ly < 78) {
        if (lx >= 10 && lx < 36 && tab->hist_idx > 0) {
            tab->hist_idx--;
            load_url_in_tab(g_active_tab, tab->hist[tab->hist_idx], false);
            return;
        }
        if (lx >= 42 && lx < 68 && tab->hist_idx + 1 < tab->hist_len) {
            tab->hist_idx++;
            load_url_in_tab(g_active_tab, tab->hist[tab->hist_idx], false);
            return;
        }
        if (lx >= 74 && lx < 100) {
            load_url_in_tab(g_active_tab, tab->url, false);
            return;
        }
        if (lx >= 114 && lx < cw - 14) {
            if (lx < 192) {
                g_sec_popover = !g_sec_popover;
                g_url_focus = false;
            } else {
                g_url_focus = true;
                g_url_sel_all = true;
                g_sec_popover = false;
                g_strcpy_lim(g_url_edit, tab->url, sizeof(g_url_edit));
                g_url_len = u_strlen(g_url_edit);
            }
            return;
        }
        return;
    }

    /* 3. Bookmarks bar */
    if (ly >= 78 && ly < 106) {
        static const char *bm_lbl[4] = { "Home", "Network", "example.com", "info.cern.ch" };
        static const char *bm_url[4] = { "olive://home", "olive://network", "https://example.com", "http://info.cern.ch" };
        i32 bx = 12;
        for (int i = 0; i < 4; i++) {
            i32 pw = gfx_text_w(&g_font_ui12, bm_lbl[i]) + 16;
            if (lx >= bx && lx < bx + pw) {
                load_url_in_tab(g_active_tab, bm_url[i], true);
                return;
            }
            bx += pw + 8;
        }
        return;
    }

    g_url_focus = false;
    g_sec_popover = false;

    /* 4. Content clicks (quick tiles on home page or HTML links) */
    if (u_strcmp(tab->url, "olive://home") == 0) {
        i32 max_w = cw > 720 ? 680 : cw - 48;
        i32 lx0 = (cw - max_w) / 2;
        i32 ty = 106 + 34 + 130 + 110 + 22;
        if (ly >= ty && ly <= ty + 68) {
            static const char *t_urls[3] = { "olive://network", "https://example.com", "http://info.cern.ch" };
            i32 tw_card = (max_w - 28) / 3;
            for (int i = 0; i < 3; i++) {
                i32 tx0 = lx0 + i * (tw_card + 14);
                if (lx >= tx0 && lx < tx0 + tw_card) {
                    load_url_in_tab(g_active_tab, t_urls[i], true);
                    return;
                }
            }
        }
        return;
    }

    for (u32 i = 0; i < tab->link_cnt; i++) {
        Rect hr = tab->links[i].hit;
        if (hr.w > 0 && pt_in_rect(win->rect.x + 1 + lx, win->rect.y + 34 + ly, hr)) {
            load_url_in_tab(g_active_tab, tab->links[i].href, true);
            return;
        }
    }
}

static void browser_on_scroll(Window *win, i32 dy) {
    (void)win;
    BrowserTab *tab = &g_tabs[g_active_tab];
    tab->scroll_y -= dy * 36;
    if (tab->scroll_y < 0) tab->scroll_y = 0;
}

static const AppVTable g_browser_vt = {
    .draw = browser_draw,
    .on_key = browser_on_key,
    .on_mouse = browser_on_mouse,
    .on_scroll = browser_on_scroll,
    .on_tick = browser_on_tick,
};

const AppVTable *app_browser_vtable(void) { return &g_browser_vt; }
