#include "netd.h"
#include "../olive.h"

#define HTTP_REQ_BODY_CAP 16384U

static u8 g_raw_http[OLIVE_HTTP_VMO_SIZE];
static u8 g_dechunk_buf[OLIVE_HTTP_VMO_SIZE];
static u8 g_req_body[HTTP_REQ_BODY_CAP];

static TcpConn g_tcp;
static TlsConn g_tls;

/* ==================== RFC 1951 Inflate & RFC 1952 Gzip ==================== */

typedef struct {
    const u8 *src;
    usize     len;
    usize     pos;
    u64       bitbuf;
    u32       bitcnt;
} InfBits;

static void inf_fill(InfBits *b, u32 need) {
    while (b->bitcnt < need && b->pos < b->len) {
        b->bitbuf |= (u64)b->src[b->pos++] << b->bitcnt;
        b->bitcnt += 8U;
    }
}

static bool inf_read_bits(InfBits *b, u32 n, u32 *out) {
    if (n == 0) { *out = 0; return true; }
    inf_fill(b, n);
    if (b->bitcnt < n) return false;
    *out = (u32)(b->bitbuf & ((1ULL << n) - 1ULL));
    b->bitbuf >>= n;
    b->bitcnt -= n;
    return true;
}

static void inf_align_byte(InfBits *b) {
    u32 drop = b->bitcnt & 7U;
    b->bitbuf >>= drop;
    b->bitcnt -= drop;
}

#define INF_MAX_BITS 15U
#define INF_MAX_SYMS 320U

typedef struct {
    u16 count[INF_MAX_BITS + 1];
    u16 symbol[INF_MAX_SYMS];
    u32 max_sym;
} InfHuff;

static bool inf_huff_build(InfHuff *h, const u8 *lengths, u32 nsyms) {
    if (nsyms > INF_MAX_SYMS) return false;
    n_memset(h->count, 0, sizeof(h->count));
    h->max_sym = nsyms;
    for (u32 i = 0; i < nsyms; i++) {
        if (lengths[i] > INF_MAX_BITS) return false;
        h->count[lengths[i]]++;
    }
    if (h->count[0] == nsyms) return true;

    i32 left = 1;
    for (u32 len = 1; len <= INF_MAX_BITS; len++) {
        left <<= 1;
        left -= (i32)h->count[len];
        if (left < 0) return false; /* over-subscribed */
    }

    u16 offs[INF_MAX_BITS + 1];
    offs[1] = 0;
    for (u32 len = 1; len < INF_MAX_BITS; len++) {
        offs[len + 1] = (u16)(offs[len] + h->count[len]);
    }
    for (u32 sym = 0; sym < nsyms; sym++) {
        u8 l = lengths[sym];
        if (l != 0) {
            u16 idx = offs[l]++;
            if (idx >= INF_MAX_SYMS) return false;
            h->symbol[idx] = (u16)sym;
        }
    }
    return true;
}

static bool inf_huff_decode(InfBits *b, const InfHuff *h, u32 *out_sym) {
    u32 code = 0;
    u32 first = 0;
    u32 index = 0;
    for (u32 len = 1; len <= INF_MAX_BITS; len++) {
        u32 bit = 0;
        if (!inf_read_bits(b, 1, &bit)) return false;
        code |= bit;
        u32 cnt = h->count[len];
        if (code < first + cnt) {
            u32 idx = index + (code - first);
            if (idx >= INF_MAX_SYMS) return false;
            *out_sym = h->symbol[idx];
            return true;
        }
        index += cnt;
        first += cnt;
        first <<= 1;
        code <<= 1;
    }
    return false;
}

static const u16 k_len_base[29] = {
    3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31,
    35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258
};
static const u8 k_len_extra[29] = {
    0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2,
    3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0
};
static const u16 k_dist_base[30] = {
    1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193,
    257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577
};
static const u8 k_dist_extra[30] = {
    0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6,
    7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13
};
static const u8 k_cl_order[19] = {
    16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15
};

static u32 crc32_update(u32 crc, const u8 *data, usize len) {
    for (usize i = 0; i < len; i++) {
        crc ^= (u32)data[i];
        for (int b = 0; b < 8; b++) {
            u32 mask = (u32)(-(i32)(crc & 1U));
            crc = (crc >> 1) ^ (0xEDB88320U & mask);
        }
    }
    return crc;
}

static bool inf_decode_codes(InfBits *b, const InfHuff *lcode, const InfHuff *dcode,
                             u8 *dst, usize dst_cap, usize *out_pos) {
    usize dp = *out_pos;
    for (;;) {
        u32 sym = 0;
        if (!inf_huff_decode(b, lcode, &sym)) return false;
        if (sym < 256U) {
            if (dp >= dst_cap) return false; /* cap defeated zip bomb */
            dst[dp++] = (u8)sym;
        } else if (sym == 256U) {
            *out_pos = dp;
            return true;
        } else {
            u32 lidx = sym - 257U;
            if (lidx >= 29U) return false;
            u32 lex = 0;
            if (!inf_read_bits(b, k_len_extra[lidx], &lex)) return false;
            u32 mlen = (u32)k_len_base[lidx] + lex;

            u32 dsym = 0;
            if (!inf_huff_decode(b, dcode, &dsym) || dsym >= 30U) return false;
            u32 dex = 0;
            if (!inf_read_bits(b, k_dist_extra[dsym], &dex)) return false;
            u32 dist = (u32)k_dist_base[dsym] + dex;
            if (dist == 0 || dist > dp) return false;
            if (mlen > dst_cap - dp) return false;
            for (u32 k = 0; k < mlen; k++) {
                dst[dp] = dst[dp - dist];
                dp++;
            }
        }
    }
}

i64 http_inflate(const u8 *src, usize src_len, u8 *dst, usize dst_cap) {
    if (!src || !dst || src_len == 0) return -1;
    InfBits b;
    n_memset(&b, 0, sizeof(b));
    b.src = src;
    b.len = src_len;

    static InfHuff s_lit;
    static InfHuff s_dist;
    static InfHuff s_cl;
    u8 lens[INF_MAX_SYMS];

    usize dp = 0;
    u32 bfinal = 0;
    u32 blocks = 0;
    do {
        if (++blocks > 65536U) return -1;
        u32 btype = 0;
        if (!inf_read_bits(&b, 1, &bfinal)) return -1;
        if (!inf_read_bits(&b, 2, &btype)) return -1;

        if (btype == 0U) {
            /* Stored (uncompressed) block */
            inf_align_byte(&b);
            u32 blen = 0, bnlen = 0;
            if (!inf_read_bits(&b, 16, &blen)) return -1;
            if (!inf_read_bits(&b, 16, &bnlen)) return -1;
            if (((blen ^ bnlen) & 0xFFFFU) != 0xFFFFU) return -1;
            if (blen > dst_cap - dp) return -1;
            for (u32 k = 0; k < blen; k++) {
                u32 bv = 0;
                if (!inf_read_bits(&b, 8, &bv)) return -1;
                dst[dp++] = (u8)bv;
            }
        } else if (btype == 1U) {
            /* Fixed Huffman block */
            for (u32 i = 0; i <= 143U; i++) lens[i] = 8;
            for (u32 i = 144U; i <= 255U; i++) lens[i] = 9;
            for (u32 i = 256U; i <= 279U; i++) lens[i] = 7;
            for (u32 i = 280U; i <= 287U; i++) lens[i] = 8;
            if (!inf_huff_build(&s_lit, lens, 288U)) return -1;
            for (u32 i = 0; i < 32U; i++) lens[i] = 5;
            if (!inf_huff_build(&s_dist, lens, 32U)) return -1;
            if (!inf_decode_codes(&b, &s_lit, &s_dist, dst, dst_cap, &dp)) return -1;
        } else if (btype == 2U) {
            /* Dynamic Huffman block */
            u32 hlit = 0, hdist = 0, hclen = 0;
            if (!inf_read_bits(&b, 5, &hlit)) return -1;
            if (!inf_read_bits(&b, 5, &hdist)) return -1;
            if (!inf_read_bits(&b, 4, &hclen)) return -1;
            u32 nlen = hlit + 257U;
            u32 ndist = hdist + 1U;
            u32 ncode = hclen + 4U;
            if (nlen > 286U || ndist > 30U || ncode > 19U) return -1;

            n_memset(lens, 0, sizeof(lens));
            for (u32 i = 0; i < ncode; i++) {
                u32 v = 0;
                if (!inf_read_bits(&b, 3, &v)) return -1;
                lens[k_cl_order[i]] = (u8)v;
            }
            if (!inf_huff_build(&s_cl, lens, 19U)) return -1;

            u32 total = nlen + ndist;
            n_memset(lens, 0, sizeof(lens));
            u32 idx = 0;
            while (idx < total) {
                u32 sym = 0;
                if (!inf_huff_decode(&b, &s_cl, &sym)) return -1;
                if (sym < 16U) {
                    lens[idx++] = (u8)sym;
                } else {
                    u32 rep = 0;
                    u8 val = 0;
                    if (sym == 16U) {
                        if (idx == 0) return -1;
                        if (!inf_read_bits(&b, 2, &rep)) return -1;
                        rep += 3U;
                        val = lens[idx - 1];
                    } else if (sym == 17U) {
                        if (!inf_read_bits(&b, 3, &rep)) return -1;
                        rep += 3U;
                    } else {
                        if (!inf_read_bits(&b, 7, &rep)) return -1;
                        rep += 11U;
                    }
                    if (idx + rep > total) return -1;
                    for (u32 k = 0; k < rep; k++) lens[idx++] = val;
                }
            }
            if (!inf_huff_build(&s_lit, lens, nlen)) return -1;
            if (!inf_huff_build(&s_dist, lens + nlen, ndist)) return -1;
            if (!inf_decode_codes(&b, &s_lit, &s_dist, dst, dst_cap, &dp)) return -1;
        } else {
            return -1;
        }
    } while (!bfinal);
    return (i64)dp;
}

i64 http_gunzip(const u8 *src, usize src_len, u8 *dst, usize dst_cap) {
    if (!src || !dst || src_len < 18U) return -1;
    if (src[0] != 0x1FU || src[1] != 0x8BU || src[2] != 0x08U) return -1;
    u8 flg = src[3];
    usize p = 10U;
    if (flg & 0x04U) { /* FEXTRA */
        if (p + 2U > src_len) return -1;
        u32 xlen = (u32)src[p] | ((u32)src[p + 1] << 8);
        p += 2U;
        if (p + xlen > src_len) return -1;
        p += xlen;
    }
    if (flg & 0x08U) { /* FNAME */
        while (p < src_len && src[p] != 0) p++;
        if (p >= src_len) return -1;
        p++;
    }
    if (flg & 0x10U) { /* FCOMMENT */
        while (p < src_len && src[p] != 0) p++;
        if (p >= src_len) return -1;
        p++;
    }
    if (flg & 0x02U) { /* FHCRC */
        if (p + 2U > src_len) return -1;
        p += 2U;
    }
    if (p + 8U > src_len) return -1;
    usize comp_len = src_len - 8U - p;
    i64 out_len = http_inflate(src + p, comp_len, dst, dst_cap);
    if (out_len < 0) return -1;

    usize tr = src_len - 8U;
    u32 want_crc = (u32)src[tr] | ((u32)src[tr + 1] << 8) | ((u32)src[tr + 2] << 16) | ((u32)src[tr + 3] << 24);
    u32 want_sz  = (u32)src[tr + 4] | ((u32)src[tr + 5] << 8) | ((u32)src[tr + 6] << 16) | ((u32)src[tr + 7] << 24);
    u32 got_crc = ~crc32_update(0xFFFFFFFFU, dst, (usize)out_len);
    if (got_crc != want_crc) return -1;
    if ((u32)out_len != want_sz) return -1;
    return out_len;
}

static i64 http_inflate_zlib(const u8 *src, usize src_len, u8 *dst, usize dst_cap) {
    if (!src || !dst || src_len < 6U) return -1;
    if ((src[0] & 0x0FU) == 8U && (((u32)src[0] << 8 | src[1]) % 31U) == 0U && !(src[1] & 0x20U)) {
        return http_inflate(src + 2U, src_len - 6U, dst, dst_cap);
    }
    return http_inflate(src, src_len, dst, dst_cap);
}

/* ==================== URL, Header & Chunked Helpers ==================== */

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

usize http_collect_headers(const char *hdrs, usize hlen, const char *name, char *out, usize cap) {
    if (!hdrs || !name || !out || cap == 0) return 0;
    out[0] = 0;
    usize nl = n_strlen(name);
    usize p = 0;
    usize dp = 0;
    while (p < hlen && dp + 2 < cap) {
        usize line_end = p;
        while (line_end < hlen && hdrs[line_end] != '\n') line_end++;
        if (line_end - p > nl + 1 && n_strcasecmp_n(hdrs + p, name, nl) == 0 && hdrs[p + nl] == ':') {
            usize vp = p + nl + 1;
            while (vp < line_end && (hdrs[vp] == ' ' || hdrs[vp] == '\t')) vp++;
            usize ve = line_end;
            while (ve > vp && (hdrs[ve - 1] == '\r' || hdrs[ve - 1] == ' ')) ve--;
            usize cl = ve - vp;
            if (cl > 0) {
                if (dp > 0 && dp + 1 < cap) out[dp++] = '\n';
                if (dp + cl >= cap) cl = cap - 1 - dp;
                n_memcpy(out + dp, hdrs + vp, cl);
                dp += cl;
                out[dp] = 0;
            }
        }
        p = line_end + 1;
    }
    return dp;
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

static void req_append(char *buf, usize *pos, usize cap, const char *s) {
    usize p = *pos;
    while (*s && p + 1 < cap) buf[p++] = *s++;
    buf[p] = 0;
    *pos = p;
}

void http_fetch_url(const char *start_url, OliveHttpResp *resp) {
    char cur_url[256];
    char method[8];
    char cookie[512];
    char referer[256];
    char req_ct[64];
    char origin[128];
    char prev_host[128];

    n_strcpy_lim(cur_url, start_url, sizeof(cur_url));
    resp->req_method[sizeof(resp->req_method) - 1] = 0;
    resp->req_cookie[sizeof(resp->req_cookie) - 1] = 0;
    resp->req_referer[sizeof(resp->req_referer) - 1] = 0;
    resp->req_content_type[sizeof(resp->req_content_type) - 1] = 0;
    resp->req_origin[sizeof(resp->req_origin) - 1] = 0;

    if (resp->req_method[0]) n_strcpy_lim(method, resp->req_method, sizeof(method));
    else n_strcpy_lim(method, "GET", sizeof(method));
    n_strcpy_lim(cookie, resp->req_cookie, sizeof(cookie));
    n_strcpy_lim(referer, resp->req_referer, sizeof(referer));
    n_strcpy_lim(req_ct, resp->req_content_type, sizeof(req_ct));
    n_strcpy_lim(origin, resp->req_origin, sizeof(origin));
    prev_host[0] = 0;

    usize req_body_len = resp->req_body_len;
    if (req_body_len > HTTP_REQ_BODY_CAP) req_body_len = HTTP_REQ_BODY_CAP;
    if (req_body_len > OLIVE_HTTP_MAX_BODY) req_body_len = OLIVE_HTTP_MAX_BODY;
    if (req_body_len > 0) {
        n_memcpy(g_req_body, (const u8 *)resp + OLIVE_HTTP_BODY_OFF, req_body_len);
    }

    u64 t0 = sys_get_time_ns();
    u64 total_dl = t0 + 12000000000ULL;
    u32 accum_flags = 0;

    for (int redir = 0; redir < 8; redir++) {
        resp->status_code = 0;
        resp->body_len = 0;
        resp->raw_bytes = 0;
        resp->resp_flags = accum_flags;
        resp->is_https = 0;
        resp->tls_cipher = 0;
        resp->tls_cert_cn[0] = 0;
        resp->content_type[0] = 0;
        resp->error_msg[0] = 0;
        resp->resp_csp[0] = 0;
        resp->resp_hsts[0] = 0;
        resp->resp_xfo[0] = 0;
        resp->resp_referrer_policy[0] = 0;
        resp->resp_cors_origin[0] = 0;
        resp->resp_set_cookie[0] = 0;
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
        /* Strip cookies & POST body on cross-host redirects */
        if (prev_host[0] && n_strcasecmp_n(prev_host, host, sizeof(host)) != 0) {
            cookie[0] = 0;
            req_body_len = 0;
            origin[0] = 0;
        }
        n_strcpy_lim(prev_host, host, sizeof(prev_host));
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

        /* Build HTTP/1.1 request with modern browser headers */
        char req[2048];
        usize rp = 0;
        req[0] = 0;
        req_append(req, &rp, sizeof(req), method);
        req_append(req, &rp, sizeof(req), " ");
        req_append(req, &rp, sizeof(req), path);
        req_append(req, &rp, sizeof(req), " HTTP/1.1\r\nHost: ");
        req_append(req, &rp, sizeof(req), host);
        u16 def_port = is_https ? 443 : 80;
        if (port != def_port) {
            req_append(req, &rp, sizeof(req), ":");
            char pb[8]; int pn = 0; u32 pv = port;
            while (pv > 0) { pb[pn++] = (char)('0' + (pv % 10U)); pv /= 10U; }
            while (pn > 0 && rp + 1 < sizeof(req)) req[rp++] = pb[--pn];
            req[rp] = 0;
        }
        req_append(req, &rp, sizeof(req),
                   "\r\nUser-Agent: Mozilla/5.0 (X11; Olive x86_64) AppleWebKit/537.36 (KHTML, like Gecko) OliveBrowser Safari/537.36"
                   "\r\nAccept: text/html,application/xhtml+xml,application/xml;q=0.9,*/*;q=0.8"
                   "\r\nAccept-Language: en-US,en;q=0.9"
                   "\r\nAccept-Encoding: gzip, deflate, identity");
        if (cookie[0]) {
            req_append(req, &rp, sizeof(req), "\r\nCookie: ");
            req_append(req, &rp, sizeof(req), cookie);
        }
        if (referer[0]) {
            req_append(req, &rp, sizeof(req), "\r\nReferer: ");
            req_append(req, &rp, sizeof(req), referer);
        }
        if (origin[0]) {
            req_append(req, &rp, sizeof(req), "\r\nOrigin: ");
            req_append(req, &rp, sizeof(req), origin);
        }
        if (req_body_len > 0) {
            req_append(req, &rp, sizeof(req), "\r\nContent-Type: ");
            req_append(req, &rp, sizeof(req), req_ct[0] ? req_ct : "application/x-www-form-urlencoded");
            req_append(req, &rp, sizeof(req), "\r\nContent-Length: ");
            char lb[16]; int ln = 0; usize lv = req_body_len;
            while (lv > 0) { lb[ln++] = (char)('0' + (lv % 10U)); lv /= 10U; }
            while (ln > 0 && rp + 1 < sizeof(req)) req[rp++] = lb[--ln];
            req[rp] = 0;
        }
        req_append(req, &rp, sizeof(req), "\r\nConnection: close\r\n\r\n");

        i64 sent = is_https ? tls_send(&g_tls, (const u8 *)req, rp)
                            : tcp_send(&g_tcp, (const u8 *)req, rp);
        if (sent > 0 && req_body_len > 0) {
            i64 bsent = is_https ? tls_send(&g_tls, g_req_body, req_body_len)
                                 : tcp_send(&g_tcp, g_req_body, req_body_len);
            if (bsent <= 0) sent = bsent;
        }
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
                if ((st_code == 301 || st_code == 302 || st_code == 303 ||
                     st_code == 307 || st_code == 308) && has_loc) break;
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
        http_find_header_val(hdrs, hdr_end, "Content-Security-Policy", resp->resp_csp, sizeof(resp->resp_csp));
        http_find_header_val(hdrs, hdr_end, "Strict-Transport-Security", resp->resp_hsts, sizeof(resp->resp_hsts));
        http_find_header_val(hdrs, hdr_end, "X-Frame-Options", resp->resp_xfo, sizeof(resp->resp_xfo));
        http_find_header_val(hdrs, hdr_end, "Referrer-Policy", resp->resp_referrer_policy, sizeof(resp->resp_referrer_policy));
        http_find_header_val(hdrs, hdr_end, "Access-Control-Allow-Origin", resp->resp_cors_origin, sizeof(resp->resp_cors_origin));
        http_collect_headers(hdrs, hdr_end, "Set-Cookie", resp->resp_set_cookie, sizeof(resp->resp_set_cookie));

        char xcto[64];
        if (http_find_header_val(hdrs, hdr_end, "X-Content-Type-Options", xcto, sizeof(xcto)) &&
            str_contains_ci(xcto, "nosniff")) {
            resp->resp_flags |= OLIVE_HTTP_FLAG_NOSNIFF;
        }

        /* Follow 301/302/303/307/308 redirects */
        char loc[256];
        if ((resp->status_code == 301 || resp->status_code == 302 ||
             resp->status_code == 303 || resp->status_code == 307 ||
             resp->status_code == 308) &&
            http_find_header_val(hdrs, hdr_end, "Location", loc, sizeof(loc))) {
            accum_flags |= OLIVE_HTTP_FLAG_REDIRECTED;
            if (resp->status_code == 303) {
                n_strcpy_lim(method, "GET", sizeof(method));
                req_body_len = 0;
            }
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

        const u8 *wire_body = body_src;
        usize wire_len = body_src_len;
        if (is_chunked) {
            resp->resp_flags |= OLIVE_HTTP_FLAG_CHUNKED;
            wire_len = http_dechunk(body_src, body_src_len, g_dechunk_buf, sizeof(g_dechunk_buf));
            wire_body = g_dechunk_buf;
        } else if (has_cl && wire_len > content_len) {
            wire_len = content_len;
        }
        resp->raw_bytes = (u32)wire_len;

        char ce[64];
        bool is_gzip = false, is_deflate = false;
        if (http_find_header_val(hdrs, hdr_end, "Content-Encoding", ce, sizeof(ce))) {
            if (str_contains_ci(ce, "gzip")) is_gzip = true;
            else if (str_contains_ci(ce, "deflate")) is_deflate = true;
        }

        u8 *body_dst = (u8 *)resp + OLIVE_HTTP_BODY_OFF;
        if (is_gzip) {
            resp->resp_flags |= OLIVE_HTTP_FLAG_GZIP;
            i64 dl = http_gunzip(wire_body, wire_len, body_dst, OLIVE_HTTP_MAX_BODY);
            if (dl < 0) {
                n_strcpy_lim(resp->error_msg, "Invalid or oversized gzip body", sizeof(resp->error_msg));
                resp->rtt_ms = (u32)((sys_get_time_ns() - t0) / 1000000ULL);
                return;
            }
            body_dst[dl] = 0;
            resp->body_len = (u32)dl;
        } else if (is_deflate) {
            resp->resp_flags |= OLIVE_HTTP_FLAG_DEFLATE;
            i64 dl = http_inflate_zlib(wire_body, wire_len, body_dst, OLIVE_HTTP_MAX_BODY);
            if (dl < 0) {
                n_strcpy_lim(resp->error_msg, "Invalid or oversized deflate body", sizeof(resp->error_msg));
                resp->rtt_ms = (u32)((sys_get_time_ns() - t0) / 1000000ULL);
                return;
            }
            body_dst[dl] = 0;
            resp->body_len = (u32)dl;
        } else {
            usize take = wire_len;
            if (take > OLIVE_HTTP_MAX_BODY) take = OLIVE_HTTP_MAX_BODY;
            n_memcpy(body_dst, wire_body, take);
            body_dst[take] = 0;
            resp->body_len = (u32)take;
        }
        resp->rtt_ms = (u32)((sys_get_time_ns() - t0) / 1000000ULL);
        return;
    }
    n_strcpy_lim(resp->error_msg, "Too many redirects", sizeof(resp->error_msg));
}
