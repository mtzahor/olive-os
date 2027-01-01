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

void http_resolve_redirect_url(bool is_https, const char *host, u16 port, const char *cur_path,
                               const char *loc, char *out_url, usize out_cap) {
    if (!out_url || out_cap == 0) return;
    out_url[0] = 0;
    if (!loc || !loc[0]) return;
    if (n_strcasecmp_n(loc, "http://", 7) == 0 || n_strcasecmp_n(loc, "https://", 8) == 0) {
        n_strcpy_lim(out_url, loc, out_cap);
        return;
    }
    if (loc[0] == '/' && loc[1] == '/') {
        usize lp = 0;
        const char *sch = is_https ? "https:" : "http:";
        while (*sch && lp < out_cap - 1) out_url[lp++] = *sch++;
        for (usize i = 0; loc[i] && lp < out_cap - 1; i++) out_url[lp++] = loc[i];
        out_url[lp] = 0;
        return;
    }
    usize lp = 0;
    const char *sch = is_https ? "https://" : "http://";
    while (*sch && lp < out_cap - 1) out_url[lp++] = *sch++;
    for (usize i = 0; host && host[i] && lp < out_cap - 1; i++) out_url[lp++] = host[i];
    u16 def_port = is_https ? 443 : 80;
    if (port != def_port && lp + 6 < out_cap) {
        out_url[lp++] = ':';
        char pb[8]; int pn = 0; u32 pv = port;
        if (pv == 0) pb[pn++] = '0';
        else while (pv > 0) { pb[pn++] = (char)('0' + (pv % 10U)); pv /= 10U; }
        while (pn > 0 && lp < out_cap - 1) out_url[lp++] = pb[--pn];
    }
    if (loc[0] == '/') {
        for (usize i = 0; loc[i] && lp < out_cap - 1; i++) out_url[lp++] = loc[i];
    } else {
        usize base_len = 0;
        if (cur_path && cur_path[0] == '/') {
            for (usize i = 0; cur_path[i] && cur_path[i] != '?' && cur_path[i] != '#'; i++) {
                if (cur_path[i] == '/') base_len = i + 1;
            }
        }
        if (base_len == 0) {
            if (lp < out_cap - 1) out_url[lp++] = '/';
        } else {
            for (usize i = 0; i < base_len && lp < out_cap - 1; i++) out_url[lp++] = cur_path[i];
        }
        for (usize i = 0; loc[i] && lp < out_cap - 1; i++) out_url[lp++] = loc[i];
    }
    out_url[lp] = 0;
}

static bool str_contains_ci(const char *hay, const char *needle) {
    usize nl = n_strlen(needle);
    if (nl == 0) return true;
    for (usize i = 0; hay[i]; i++) {
        if (n_strcasecmp_n(hay + i, needle, nl) == 0) return true;
    }
    return false;
}

void http_fetch_url(const char *start_url, OliveHttpResp *resp) {
    char cur_url[256];
    n_strcpy_lim(cur_url, start_url, sizeof(cur_url));
    u64 t0 = sys_get_time_ns();
    u64 total_dl = t0 + 12000000000ULL;

    for (int redir = 0; redir < 4; redir++) {
        resp->status_code = 0;
        resp->body_len = 0;
        resp->is_https = 0;
        resp->tls_cipher = 0;
        resp->tls_cert_cn[0] = 0;
        resp->content_type[0] = 0;
        resp->error_msg[0] = 0;
        n_strcpy_lim(resp->final_url, cur_url, sizeof(resp->final_url));

        if (sys_get_time_ns() >= total_dl) {
            n_strcpy_lim(resp->error_msg, "HTTP request timed out", sizeof(resp->error_msg));
            return;
        }

        bool is_https = false;
        char host[128], path[192];
        u16 port = 80;
        if (!http_parse_url(cur_url, &is_https, host, sizeof(host), &port, path, sizeof(path))) {
            n_strcpy_lim(resp->error_msg, "Invalid URL", sizeof(resp->error_msg));
            return;
        }
        resp->is_https = is_https ? 1 : 0;

        u32 ip = 0;
        if (sys_get_time_ns() >= total_dl) {
            n_strcpy_lim(resp->error_msg, "HTTP request timed out", sizeof(resp->error_msg));
            resp->rtt_ms = (u32)((sys_get_time_ns() - t0) / 1000000ULL);
            return;
        }
        if (!net_dns_resolve(host, &ip)) {
            n_strcpy_lim(resp->error_msg, "DNS resolution failed", sizeof(resp->error_msg));
            resp->rtt_ms = (u32)((sys_get_time_ns() - t0) / 1000000ULL);
            return;
        }
        resp->resolved_ip = ip;

        u64 tcp_now = sys_get_time_ns();
        if (tcp_now >= total_dl) {
            n_strcpy_lim(resp->error_msg, "HTTP request timed out", sizeof(resp->error_msg));
            resp->rtt_ms = (u32)((tcp_now - t0) / 1000000ULL);
            return;
        }
        u64 tcp_rem_ms = (total_dl - tcp_now) / 1000000ULL;
        u32 tcp_to = tcp_rem_ms < 3000ULL ? (tcp_rem_ms > 0 ? (u32)tcp_rem_ms : 1U) : 3000U;
        if (!tcp_connect(&g_tcp, ip, port, tcp_to)) {
            n_strcpy_lim(resp->error_msg, "TCP connection failed", sizeof(resp->error_msg));
            resp->rtt_ms = (u32)((sys_get_time_ns() - t0) / 1000000ULL);
            return;
        }

        if (is_https) {
            if (sys_get_time_ns() >= total_dl) {
                tcp_close(&g_tcp);
                n_strcpy_lim(resp->error_msg, "HTTP request timed out", sizeof(resp->error_msg));
                resp->rtt_ms = (u32)((sys_get_time_ns() - t0) / 1000000ULL);
                return;
            }
            if (!tls_connect(&g_tls, &g_tcp, host, resp->error_msg, sizeof(resp->error_msg))) {
                tcp_close(&g_tcp);
                resp->rtt_ms = (u32)((sys_get_time_ns() - t0) / 1000000ULL);
                return;
            }
            resp->tls_cipher = g_tls.cipher;
            n_strcpy_lim(resp->tls_cert_cn, g_tls.cert_cn, sizeof(resp->tls_cert_cn));
        }

        /* Build HTTP/1.1 GET request (include :port when non-default) */
        char req[512];
        usize rp = 0;
        const char *m = "GET ";
        while (*m) req[rp++] = *m++;
        for (usize i = 0; path[i] && rp < 300; i++) req[rp++] = path[i];
        const char *h1 = " HTTP/1.1\r\nHost: ";
        while (*h1) req[rp++] = *h1++;
        for (usize i = 0; host[i] && rp < 410; i++) req[rp++] = host[i];
        u16 def_port = is_https ? 443 : 80;
        if (port != def_port && rp + 6 < 420) {
            req[rp++] = ':';
            char pb[8]; int pn = 0; u32 pv = port;
            while (pv > 0) { pb[pn++] = (char)('0' + (pv % 10U)); pv /= 10U; }
            while (pn > 0) req[rp++] = pb[--pn];
        }
        const char *h2 = "\r\nUser-Agent: OliveBrowser\r\nAccept: text/html,text/plain,*/*\r\nAccept-Encoding: identity\r\nConnection: close\r\n\r\n";
        while (*h2 && rp + 1 < sizeof(req)) req[rp++] = *h2++;

        i64 sent = is_https ? tls_send(&g_tls, (const u8 *)req, rp)
                            : tcp_send(&g_tcp, (const u8 *)req, rp);
        if (sent <= 0) {
            if (is_https) tls_close(&g_tls);
            tcp_close(&g_tcp);
            n_strcpy_lim(resp->error_msg, "Failed to send HTTP request", sizeof(resp->error_msg));
            resp->rtt_ms = (u32)((sys_get_time_ns() - t0) / 1000000ULL);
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
        i64  last_n = 0;

        for (;;) {
            if (total >= sizeof(g_raw_http) - 1) break;
            u64 now = sys_get_time_ns();
            if (now >= total_dl) { last_n = -2; break; }
            u64 rem_ms = (total_dl - now) / 1000000ULL;
            u32 to_ms = have_hdrs ? 1000U : 3500U;
            if ((u64)to_ms > rem_ms) to_ms = rem_ms > 0 ? (u32)rem_ms : 1U;
            i64 n = is_https ? tls_recv(&g_tls, g_raw_http + total, sizeof(g_raw_http) - 1 - total, to_ms)
                             : tcp_recv(&g_tcp, g_raw_http + total, sizeof(g_raw_http) - 1 - total, to_ms);
            last_n = n;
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
                            str_contains_ci(te_s, "chunked")) {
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
            n_strcpy_lim(resp->error_msg,
                         last_n == -1 ? "TLS error reading response" : "Empty response from server",
                         sizeof(resp->error_msg));
            resp->rtt_ms = (u32)((sys_get_time_ns() - t0) / 1000000ULL);
            return;
        }
        if (!have_hdrs || hdr_end == 0) {
            n_strcpy_lim(resp->error_msg, "Malformed HTTP response", sizeof(resp->error_msg));
            resp->rtt_ms = (u32)((sys_get_time_ns() - t0) / 1000000ULL);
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
            http_resolve_redirect_url(is_https, host, port, path, loc, cur_url, sizeof(cur_url));
            continue;
        }

        const u8 *body_src = g_raw_http + hdr_end + 4;
        usize body_src_len = total - (hdr_end + 4);
        bool buf_full = (total >= sizeof(g_raw_http) - 1);
        if (is_https && last_n == -1 && !buf_full) {
            n_strcpy_lim(resp->error_msg, "TLS error or truncated stream", sizeof(resp->error_msg));
            resp->rtt_ms = (u32)((sys_get_time_ns() - t0) / 1000000ULL);
            return;
        }
        if (has_cl && body_src_len < content_len && !buf_full) {
            n_strcpy_lim(resp->error_msg, "Truncated HTTP response body", sizeof(resp->error_msg));
            resp->rtt_ms = (u32)((sys_get_time_ns() - t0) / 1000000ULL);
            return;
        }
        if (is_chunked && !http_chunked_is_complete(body_src, body_src_len) && !buf_full) {
            n_strcpy_lim(resp->error_msg, "Incomplete chunked HTTP response", sizeof(resp->error_msg));
            resp->rtt_ms = (u32)((sys_get_time_ns() - t0) / 1000000ULL);
            return;
        }
        if (!has_cl && !is_chunked && last_n < 0 && !buf_full) {
            n_strcpy_lim(resp->error_msg, "HTTP read timeout or stream error", sizeof(resp->error_msg));
            resp->rtt_ms = (u32)((sys_get_time_ns() - t0) / 1000000ULL);
            return;
        }

        u8 *body_dst = (u8 *)resp + OLIVE_HTTP_BODY_OFF;
        if (is_chunked) {
            usize dl = http_dechunk(body_src, body_src_len, body_dst, OLIVE_HTTP_MAX_BODY);
            body_dst[dl] = 0;
            resp->body_len = (u32)dl;
        } else {
            usize take = body_src_len;
            if (has_cl && take > content_len) take = content_len;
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
