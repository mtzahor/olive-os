#include "netd.h"
#include "../olive.h"

static u8 g_raw_http[OLIVE_HTTP_VMO_SIZE];
static TcpConn g_tcp;
static TlsConn g_tls;

bool http_parse_url(const char *url, bool *is_https, char *host, usize hcap,
                    u16 *port, char *path, usize pcap) {
    if (!url || !is_https || !host || hcap < 2 || !port || !path || pcap < 2) return false;
    *is_https = false;
    *port = 80;
    const char *p = url;
    if (n_strcasecmp_n(p, "https://", 8) == 0) {
        *is_https = true; *port = 443; p += 8;
    } else if (n_strcasecmp_n(p, "http://", 7) == 0) {
        *is_https = false; *port = 80; p += 7;
    }
    usize hi = 0;
    while (*p && *p != '/' && *p != ':' && *p != '?' && *p != '#') {
        if (hi + 1 >= hcap) return false;
        host[hi++] = *p++;
    }
    host[hi] = 0;
    if (hi == 0) return false;
    if (*p == ':') {
        p++;
        u32 prt = 0;
        while (*p >= '0' && *p <= '9') {
            if (prt < 65536U) prt = prt * 10U + (u32)(*p - '0');
            p++;
        }
        if (prt > 0 && prt <= 65535) *port = (u16)prt;
    }
    usize pi = 0;
    if (*p == 0 || *p == '#') {
        path[pi++] = '/';
    } else {
        if (*p == '?' && pi + 1 < pcap) path[pi++] = '/';
        while (*p && *p != '#' && pi + 1 < pcap) path[pi++] = *p++;
    }
    path[pi] = 0;
    return true;
}

static i32 parse_i32(const char *s) {
    u32 v = 0;
    while (*s >= '0' && *s <= '9') {
        u32 d = (u32)(*s - '0');
        if (v > (0x7FFFFFFFU - d) / 10U) return 0x7FFFFFFF;
        v = v * 10U + d;
        s++;
    }
    return (i32)v;
}

static bool parse_hex_n(const u8 *s, usize avail, usize *out_val) {
    usize v = 0;
    usize i = 0;
    bool any = false;
    while (i < avail) {
        u8 c = s[i];
        usize digit;
        if (c >= '0' && c <= '9') digit = (usize)(c - '0');
        else if (c >= 'a' && c <= 'f') digit = (usize)(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') digit = (usize)(c - 'A' + 10);
        else break;
        if (v > ((~(usize)0) >> 4)) return false;
        v = (v << 4) | digit;
        any = true;
        i++;
    }
    if (!any) return false;
    *out_val = v;
    return true;
}

usize http_dechunk(const u8 *src, usize len, u8 *dst, usize cap) {
    if (!src || !dst || cap == 0) return 0;
    usize sp = 0, dp = 0;
    while (sp < len) {
        usize line_end = sp;
        while (line_end < len && src[line_end] != '\n') line_end++;
        usize chunk = 0;
        if (!parse_hex_n(src + sp, line_end - sp, &chunk)) break;
        sp = (line_end < len) ? (line_end + 1) : len;
        if (chunk == 0) break;
        usize avail = len - sp;
        if (chunk > avail) chunk = avail;
        usize take = chunk;
        if (take > cap - dp) take = cap - dp;
        if (take > 0) n_memcpy(dst + dp, src + sp, take);
        dp += take;
        sp += chunk;
        while (sp < len && (src[sp] == '\r' || src[sp] == '\n')) sp++;
    }
    return dp;
}

bool http_chunked_is_complete(const u8 *src, usize len) {
    if (!src) return false;
    usize sp = 0;
    while (sp < len) {
        usize line_end = sp;
        while (line_end < len && src[line_end] != '\n') line_end++;
        if (line_end >= len) return false;
        usize chunk = 0;
        if (!parse_hex_n(src + sp, line_end - sp, &chunk)) return false;
        sp = line_end + 1;
        if (chunk == 0) return true;
        usize avail = len - sp;
        if (avail < 2 || chunk > avail - 2) return false;
        sp += chunk;
        while (sp < len && (src[sp] == '\r' || src[sp] == '\n')) sp++;
    }
    return false;
}

bool http_find_header_val(const char *hdrs, usize hlen, const char *name, char *out, usize cap) {
    if (!hdrs || !name || !out || cap == 0) return false;
    usize nl = n_strlen(name);
    usize p = 0;
    while (p < hlen) {
        usize line_end = p;
        while (line_end < hlen && hdrs[line_end] != '\n') line_end++;
        if (line_end - p > nl + 1 && n_strcasecmp_n(hdrs + p, name, nl) == 0 && hdrs[p + nl] == ':') {
            usize vp = p + nl + 1;
            while (vp < line_end && (hdrs[vp] == ' ' || hdrs[vp] == '\t')) vp++;
            usize ve = line_end;
            while (ve > vp && (hdrs[ve - 1] == '\r' || hdrs[ve - 1] == ' ')) ve--;
            usize cl = ve - vp;
            if (cl >= cap) cl = cap - 1;
            n_memcpy(out, hdrs + vp, cl);
            out[cl] = 0;
            return true;
        }
        p = line_end + 1;
    }
    return false;
}

void http_fetch_url(const char *start_url, OliveHttpResp *resp) {
    char cur_url[256];
    n_strcpy_lim(cur_url, start_url, sizeof(cur_url));
    u64 t0 = sys_get_time_ns();

    for (int redir = 0; redir < 4; redir++) {
        resp->status_code = 0;
        resp->body_len = 0;
        resp->is_https = 0;
        resp->tls_cipher = 0;
        resp->tls_cert_cn[0] = 0;
        resp->content_type[0] = 0;
        resp->error_msg[0] = 0;
        n_strcpy_lim(resp->final_url, cur_url, sizeof(resp->final_url));

        bool is_https = false;
        char host[128], path[192];
        u16 port = 80;
        if (!http_parse_url(cur_url, &is_https, host, sizeof(host), &port, path, sizeof(path))) {
            n_strcpy_lim(resp->error_msg, "Invalid URL", sizeof(resp->error_msg));
            return;
        }
        resp->is_https = is_https ? 1 : 0;

        u32 ip = 0;
        if (!net_dns_resolve(host, &ip)) {
            n_strcpy_lim(resp->error_msg, "DNS resolution failed", sizeof(resp->error_msg));
            return;
        }
        resp->resolved_ip = ip;

        if (!tcp_connect(&g_tcp, ip, port, 4000)) {
            n_strcpy_lim(resp->error_msg, "TCP connection failed", sizeof(resp->error_msg));
            return;
        }

        if (is_https) {
            if (!tls_connect(&g_tls, &g_tcp, host, resp->error_msg, sizeof(resp->error_msg))) {
                tcp_close(&g_tcp);
                return;
            }
            resp->tls_cipher = g_tls.cipher;
            n_strcpy_lim(resp->tls_cert_cn, g_tls.cert_cn, sizeof(resp->tls_cert_cn));
        }

        /* Build HTTP/1.1 GET request */
        char req[512];
        usize rp = 0;
        const char *m = "GET ";
        while (*m) req[rp++] = *m++;
        for (usize i = 0; path[i] && rp < 300; i++) req[rp++] = path[i];
        const char *h1 = " HTTP/1.1\r\nHost: ";
        while (*h1) req[rp++] = *h1++;
        for (usize i = 0; host[i] && rp < 420; i++) req[rp++] = host[i];
        const char *h2 = "\r\nUser-Agent: OliveBrowser\r\nAccept: text/html,text/plain,*/*\r\nAccept-Encoding: identity\r\nConnection: close\r\n\r\n";
        while (*h2 && rp + 1 < sizeof(req)) req[rp++] = *h2++;

        i64 sent = is_https ? tls_send(&g_tls, (const u8 *)req, rp)
                            : tcp_send(&g_tcp, (const u8 *)req, rp);
        if (sent <= 0) {
            if (is_https) tls_close(&g_tls);
            tcp_close(&g_tcp);
            n_strcpy_lim(resp->error_msg, "Failed to send HTTP request", sizeof(resp->error_msg));
            return;
        }

        usize total = 0;
        usize hdr_end = 0;
        bool have_hdrs = false;
        bool has_cl = false;
        usize content_len = 0;
        bool is_chunked = false;
        bool has_loc = false;
        i32  st_code = 0;

        for (;;) {
            if (total >= sizeof(g_raw_http) - 1) break;
            u32 to_ms = have_hdrs ? 1000U : 3500U;
            i64 n = is_https ? tls_recv(&g_tls, g_raw_http + total, sizeof(g_raw_http) - 1 - total, to_ms)
                             : tcp_recv(&g_tcp, g_raw_http + total, sizeof(g_raw_http) - 1 - total, to_ms);
            if (n > 0) total += (usize)n;
            else break;

            if (!have_hdrs) {
                for (usize i = 0; i + 3 < total; i++) {
                    if (g_raw_http[i] == '\r' && g_raw_http[i + 1] == '\n' &&
                        g_raw_http[i + 2] == '\r' && g_raw_http[i + 3] == '\n') {
                        hdr_end = i;
                        have_hdrs = true;
                        const char *hdrs = (const char *)g_raw_http;
                        const char *sp = hdrs;
                        while (sp < hdrs + hdr_end && *sp != ' ') sp++;
                        if (sp < hdrs + hdr_end) st_code = parse_i32(sp + 1);
                        char cl_s[32], te_s[32], loc_s[256];
                        if (http_find_header_val(hdrs, hdr_end, "Content-Length", cl_s, sizeof(cl_s))) {
                            i32 clv = parse_i32(cl_s);
                            if (clv >= 0) { has_cl = true; content_len = (usize)clv; }
                        }
                        if (http_find_header_val(hdrs, hdr_end, "Transfer-Encoding", te_s, sizeof(te_s)) &&
                            n_strcasecmp_n(te_s, "chunked", 7) == 0) {
                            is_chunked = true;
                        }
                        if (http_find_header_val(hdrs, hdr_end, "Location", loc_s, sizeof(loc_s))) {
                            has_loc = true;
                        }
                        break;
                    }
                }
            }
            if (have_hdrs) {
                if ((st_code == 301 || st_code == 302 || st_code == 307 || st_code == 308) && has_loc) break;
                if (has_cl && total >= hdr_end + 4 + content_len) break;
                if (is_chunked && http_chunked_is_complete(g_raw_http + hdr_end + 4, total - (hdr_end + 4))) break;
            }
        }
        g_raw_http[total] = 0;

        if (is_https) tls_close(&g_tls);
        tcp_close(&g_tcp);

        if (total == 0) {
            n_strcpy_lim(resp->error_msg, "Empty response from server", sizeof(resp->error_msg));
            return;
        }
        if (!have_hdrs || hdr_end == 0) {
            n_strcpy_lim(resp->error_msg, "Malformed HTTP response", sizeof(resp->error_msg));
            return;
        }
        const char *hdrs = (const char *)g_raw_http;
        resp->status_code = st_code;

        http_find_header_val(hdrs, hdr_end, "Content-Type", resp->content_type, sizeof(resp->content_type));

        /* Follow 301/302/307/308 redirects */
        char loc[256];
        if ((resp->status_code == 301 || resp->status_code == 302 ||
             resp->status_code == 307 || resp->status_code == 308) &&
            http_find_header_val(hdrs, hdr_end, "Location", loc, sizeof(loc))) {
            if (n_strcasecmp_n(loc, "http://", 7) == 0 || n_strcasecmp_n(loc, "https://", 8) == 0) {
                n_strcpy_lim(cur_url, loc, sizeof(cur_url));
            } else if (loc[0] == '/' && loc[1] == '/') {
                usize lp = 0;
                const char *sch = is_https ? "https:" : "http:";
                while (*sch && lp < sizeof(cur_url) - 1) cur_url[lp++] = *sch++;
                for (usize i = 0; loc[i] && lp < sizeof(cur_url) - 1; i++) cur_url[lp++] = loc[i];
                cur_url[lp] = 0;
            } else {
                usize lp = 0;
                const char *sch = is_https ? "https://" : "http://";
                while (*sch && lp < sizeof(cur_url) - 1) cur_url[lp++] = *sch++;
                for (usize i = 0; host[i] && lp < sizeof(cur_url) - 1; i++) cur_url[lp++] = host[i];
                u16 def_port = is_https ? 443 : 80;
                if (port != def_port && lp + 6 < sizeof(cur_url)) {
                    cur_url[lp++] = ':';
                    char pb[8]; int pn = 0; u32 pv = port;
                    if (pv == 0) pb[pn++] = '0';
                    else while (pv > 0) { pb[pn++] = (char)('0' + (pv % 10U)); pv /= 10U; }
                    while (pn > 0 && lp < sizeof(cur_url) - 1) cur_url[lp++] = pb[--pn];
                }
                if (loc[0] != '/' && lp < sizeof(cur_url) - 1) cur_url[lp++] = '/';
                for (usize i = 0; loc[i] && lp < sizeof(cur_url) - 1; i++) cur_url[lp++] = loc[i];
                cur_url[lp] = 0;
            }
            continue;
        }

        const u8 *body_src = g_raw_http + hdr_end + 4;
        usize body_src_len = total - (hdr_end + 4);
        u8 *body_dst = (u8 *)resp + OLIVE_HTTP_BODY_OFF;

        char te[32];
        if (http_find_header_val(hdrs, hdr_end, "Transfer-Encoding", te, sizeof(te)) &&
            n_strcasecmp_n(te, "chunked", 7) == 0) {
            usize dl = http_dechunk(body_src, body_src_len, body_dst, OLIVE_HTTP_MAX_BODY);
            body_dst[dl] = 0;
            resp->body_len = (u32)dl;
        } else {
            usize take = body_src_len;
            if (take > OLIVE_HTTP_MAX_BODY) take = OLIVE_HTTP_MAX_BODY;
            n_memcpy(body_dst, body_src, take);
            body_dst[take] = 0;
            resp->body_len = (u32)take;
        }
        resp->rtt_ms = (u32)((sys_get_time_ns() - t0) / 1000000ULL);
        return;
    }
    n_strcpy_lim(resp->error_msg, "Too many redirects", sizeof(resp->error_msg));
}
