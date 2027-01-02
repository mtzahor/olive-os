#include "web_sec.h"
#include "web_engine.h"

/* Freestanding pure-integer browser security engine.
 * Zero libc, zero float/double, zero struct assignment > 16B. */

static void sec_cat(char *dst, usize cap, const char *s) {
    if (!dst || cap == 0 || !s) return;
    usize p = web_strlen(dst);
    usize i = 0;
    while (s[i] && p + 1 < cap) dst[p++] = s[i++];
    dst[p] = 0;
}

static bool sec_str_contains_ci(const char *hay, const char *needle) {
    if (!hay || !needle) return false;
    usize nl = web_strlen(needle);
    if (nl == 0) return true;
    usize hl = web_strlen(hay);
    if (nl > hl) return false;
    for (usize i = 0; i + nl <= hl; i++) {
        if (web_slice_eq_ci(hay + i, nl, needle)) return true;
    }
    return false;
}

static bool sec_host_matches_suffix(const char *host, const char *suffix) {
    if (!host || !suffix || !host[0] || !suffix[0]) return false;
    while (*suffix == '.') suffix++;
    usize hl = web_strlen(host);
    usize sl = web_strlen(suffix);
    if (hl == sl) return web_slice_eq_ci(host, hl, suffix);
    if (hl > sl && host[hl - sl - 1] == '.') {
        return web_slice_eq_ci(host + (hl - sl), sl, suffix);
    }
    return false;
}

static void sec_fmt_u16(char *out, usize cap, u16 v) {
    char tmp[8];
    int n = 0;
    if (v == 0) tmp[n++] = '0';
    else while (v > 0 && n < 7) { tmp[n++] = (char)('0' + (v % 10U)); v = (u16)(v / 10U); }
    usize p = 0;
    while (n > 0 && p + 1 < cap) out[p++] = tmp[--n];
    if (cap > 0) out[p] = 0;
}

static const char *const k_hsts_preload[] = {
    "github.com",
    "google.com",
    "www.google.com",
    "wikipedia.org",
    "en.wikipedia.org",
    "mozilla.org",
    "developer.mozilla.org",
    "cloudflare.com",
    "duckduckgo.com",
    "stackoverflow.com",
    "reddit.com",
    "youtube.com",
    "x.com",
    "apple.com",
    "microsoft.com",
    "amazon.com",
    NULL
};

static const char *const k_tracker_domains[] = {
    "doubleclick.net",
    "googlesyndication.com",
    "google-analytics.com",
    "googletagmanager.com",
    "googleadservices.com",
    "adservice.google.com",
    "connect.facebook.net",
    "analytics.tiktok.com",
    "ads.twitter.com",
    "analytics.twitter.com",
    "bat.bing.com",
    "scorecardresearch.com",
    "quantserve.com",
    "outbrain.com",
    "taboola.com",
    "hotjar.com",
    "mixpanel.com",
    "segment.io",
    "amplitude.com",
    "criteo.com",
    "adnxs.com",
    "pubmatic.com",
    "rubiconproject.com",
    "openx.net",
    "clarity.ms",
    "sentry.io",
    "newrelic.com",
    "nr-data.net",
    "bugsnag.com",
    "fullstory.com",
    NULL
};

/* ==================== Lifecycle ==================== */

void web_sec_init(WebSecurity *sec) {
    if (!sec) return;
    web_zero(sec, sizeof(*sec));
    sec->https_only = false;
    sec->js_enabled = true;
    sec->tracker_shield = true;
    sec->strict_csp = false;

    for (u32 i = 0; k_hsts_preload[i] && sec->hsts_cnt < WEB_SEC_MAX_HSTS; i++) {
        WebHstsEntry *e = &sec->hsts[sec->hsts_cnt++];
        web_strcpy(e->host, k_hsts_preload[i], sizeof(e->host));
        e->include_subdomains = 1;
        e->valid = 1;
    }
}

void web_sec_reset_page(WebSecurity *sec, const char *page_url) {
    if (!sec) return;
    sec->blocked_trackers = 0;
    sec->blocked_mixed = 0;
    sec->blocked_csp = 0;
    web_csp_reset(&sec->active_csp);
    sec->current_xfo[0] = 0;
    sec->current_ref_policy[0] = 0;
    sec->current_nosniff = false;
    sec->current_tls_cipher = 0;
    sec->current_cert_cn[0] = 0;
    (void)web_sec_parse_origin(page_url, &sec->current_origin);
}

void web_sec_clear_site_data(WebSecurity *sec) {
    if (!sec) return;
    web_zero(sec->cookies, sizeof(sec->cookies));
    sec->cookie_cnt = 0;
    web_zero(sec->storage, sizeof(sec->storage));
    sec->storage_cnt = 0;
    web_sec_console_add(sec, WEB_CON_INFO, "Cleared cookies and web storage.");
}

/* ==================== Origin & SOP ==================== */

bool web_sec_parse_origin(const char *url, WebOrigin *out) {
    if (!out) return false;
    web_zero(out, sizeof(*out));
    if (!url || !url[0]) return false;

    /* Find scheme:// */
    usize s_end = 0;
    for (usize i = 0; url[i] && i < 11; i++) {
        if (url[i] == ':' && url[i + 1] == '/' && url[i + 2] == '/') {
            s_end = i;
            break;
        }
        if (url[i] == '/' || url[i] == '?' || url[i] == '#') return false;
    }
    if (s_end == 0) return false;
    for (usize i = 0; i < s_end; i++) out->scheme[i] = web_lower(url[i]);
    out->scheme[s_end] = 0;

    if (web_streq_ci(out->scheme, "https")) out->port = 443;
    else if (web_streq_ci(out->scheme, "http")) out->port = 80;
    else out->port = 0;

    const char *p = url + s_end + 3;
    /* Reject embedded userinfo? skip up to '@' inside authority if present */
    usize hi = 0;
    while (*p && *p != '/' && *p != '?' && *p != '#' && *p != ':') {
        if (hi + 1 < sizeof(out->host)) out->host[hi++] = web_lower(*p);
        p++;
    }
    out->host[hi] = 0;
    if (*p == ':') {
        p++;
        u32 prt = 0;
        while (web_isdigit(*p)) {
            if (prt < 65536U) prt = prt * 10U + (u32)(*p - '0');
            p++;
        }
        if (prt > 0 && prt <= 65535U) out->port = (u16)prt;
    }
    out->valid = (out->scheme[0] != 0 && (out->host[0] != 0 || web_streq_ci(out->scheme, "file") || web_streq_ci(out->scheme, "olive")));
    return out->valid != 0;
}

bool web_sec_same_origin(const WebOrigin *a, const WebOrigin *b) {
    if (!a || !b || !a->valid || !b->valid) return false;
    if (!web_streq_ci(a->scheme, b->scheme)) return false;
    if (!web_streq_ci(a->host, b->host)) return false;
    return a->port == b->port;
}

void web_sec_origin_str(const WebOrigin *o, char *out, usize cap) {
    if (!out || cap == 0) return;
    out[0] = 0;
    if (!o || !o->valid) { web_strcpy(out, "null", cap); return; }
    web_strcpy(out, o->scheme, cap);
    sec_cat(out, cap, "://");
    sec_cat(out, cap, o->host);
    bool def_p = (web_streq_ci(o->scheme, "https") && o->port == 443) ||
                 (web_streq_ci(o->scheme, "http") && o->port == 80) ||
                 (o->port == 0);
    if (!def_p) {
        char pb[8];
        sec_fmt_u16(pb, sizeof(pb), o->port);
        sec_cat(out, cap, ":");
        sec_cat(out, cap, pb);
    }
}

/* ==================== Content Security Policy (CSP) ==================== */

void web_csp_reset(WebCsp *csp) {
    if (!csp) return;
    web_zero(csp, sizeof(*csp));
}

static i32 csp_dir_id(const char *s, usize len) {
    if (web_slice_eq_ci(s, len, "default-src")) return WEB_CSP_DEFAULT;
    if (web_slice_eq_ci(s, len, "script-src")) return WEB_CSP_SCRIPT;
    if (web_slice_eq_ci(s, len, "style-src")) return WEB_CSP_STYLE;
    if (web_slice_eq_ci(s, len, "img-src")) return WEB_CSP_IMG;
    if (web_slice_eq_ci(s, len, "connect-src")) return WEB_CSP_CONNECT;
    if (web_slice_eq_ci(s, len, "base-uri")) return WEB_CSP_BASE_URI;
    if (web_slice_eq_ci(s, len, "frame-ancestors")) return WEB_CSP_FRAME_ANC;
    return -1;
}

void web_csp_parse(WebCsp *csp, const char *header) {
    if (!csp || !header || !header[0]) return;
    usize len = web_strlen(header);
    usize i = 0;
    while (i < len) {
        while (i < len && (web_isspace(header[i]) || header[i] == ';')) i++;
        if (i >= len) break;
        usize ds = i;
        while (i < len && !web_isspace(header[i]) && header[i] != ';') i++;
        usize dlen = i - ds;
        if (dlen == 0) continue;

        if (web_slice_eq_ci(header + ds, dlen, "upgrade-insecure-requests")) {
            csp->upgrade_insecure = 1;
            csp->has_policy = 1;
            continue;
        }
        i32 did = csp_dir_id(header + ds, dlen);
        if (did < 0) {
            while (i < len && header[i] != ';') i++;
            continue;
        }
        WebCspDir parsed;
        web_zero(&parsed, sizeof(parsed));
        parsed.present = 1;
        while (i < len && header[i] != ';') {
            while (i < len && web_isspace(header[i])) i++;
            if (i >= len || header[i] == ';') break;
            usize ts = i;
            while (i < len && !web_isspace(header[i]) && header[i] != ';') i++;
            usize tl = i - ts;
            const char *tok = header + ts;
            if (web_slice_eq_ci(tok, tl, "'none'")) parsed.allow_none = 1;
            else if (web_slice_eq_ci(tok, tl, "'self'")) parsed.allow_self = 1;
            else if (web_slice_eq_ci(tok, tl, "'unsafe-inline'")) parsed.allow_unsafe_inline = 1;
            else if (web_slice_eq_ci(tok, tl, "'unsafe-eval'")) parsed.allow_unsafe_eval = 1;
            else if (tl == 1 && tok[0] == '*') parsed.allow_wildcard = 1;
            else if (web_slice_eq_ci(tok, tl, "https:")) parsed.allow_https = 1;
            else if (web_slice_eq_ci(tok, tl, "http:")) parsed.allow_http = 1;
            else if (web_slice_eq_ci(tok, tl, "data:")) parsed.allow_data = 1;
            else if (parsed.src_cnt < WEB_SEC_MAX_CSP_SRCS) {
                usize cp = tl < 63U ? tl : 63U;
                web_memcpy(parsed.srcs[parsed.src_cnt], tok, cp);
                parsed.srcs[parsed.src_cnt][cp] = 0;
                parsed.src_cnt++;
            }
        }
        /* First header defining directive wins (strict intersection simplification) */
        if (!csp->dirs[did].present) {
            web_memcpy(&csp->dirs[did], &parsed, sizeof(parsed));
        } else {
            /* Intersect common allow flags so additional CSP only tightens */
            WebCspDir *cur = &csp->dirs[did];
            cur->allow_none = (u8)(cur->allow_none || parsed.allow_none);
            cur->allow_self = (u8)(cur->allow_self && parsed.allow_self);
            cur->allow_unsafe_inline = (u8)(cur->allow_unsafe_inline && parsed.allow_unsafe_inline);
            cur->allow_unsafe_eval = (u8)(cur->allow_unsafe_eval && parsed.allow_unsafe_eval);
            cur->allow_wildcard = (u8)(cur->allow_wildcard && parsed.allow_wildcard);
            cur->allow_https = (u8)(cur->allow_https && parsed.allow_https);
            cur->allow_http = (u8)(cur->allow_http && parsed.allow_http);
            cur->allow_data = (u8)(cur->allow_data && parsed.allow_data);
        }
        csp->has_policy = 1;
    }
}

static bool csp_src_matches_url(const char *pat, const char *url, const WebOrigin *uo) {
    if (!pat || !pat[0] || !url || !uo) return false;
    /* Pattern may have scheme://host or just host or *.host */
    const char *ph = pat;
    for (usize i = 0; pat[i]; i++) {
        if (pat[i] == ':' && pat[i + 1] == '/' && pat[i + 2] == '/') {
            if (!web_slice_eq_ci(pat, i, uo->scheme)) return false;
            ph = pat + i + 3;
            break;
        }
    }
    char phost[64];
    usize pi = 0;
    while (ph[pi] && ph[pi] != '/' && ph[pi] != ':' && pi + 1 < sizeof(phost)) {
        phost[pi] = web_lower(ph[pi]);
        pi++;
    }
    phost[pi] = 0;
    if (phost[0] == '*' && phost[1] == '.') {
        return sec_host_matches_suffix(uo->host, phost + 2);
    }
    return web_streq_ci(uo->host, phost);
}

bool web_csp_allow(WebSecurity *sec, u8 dir, const char *url, bool is_inline, bool is_eval) {
    if (!sec) return true;
    const WebCsp *csp = &sec->active_csp;
    if (!csp->has_policy) {
        if (sec->strict_csp && (is_inline || is_eval)) {
            sec->blocked_csp++;
            web_sec_console_add(sec, WEB_CON_CSP, is_eval ? "CSP (strict): blocked eval()" : "CSP (strict): blocked inline script/style");
            return false;
        }
        return true;
    }
    const WebCspDir *d = NULL;
    if (dir < WEB_CSP_COUNT && csp->dirs[dir].present) d = &csp->dirs[dir];
    else if (csp->dirs[WEB_CSP_DEFAULT].present) d = &csp->dirs[WEB_CSP_DEFAULT];
    if (!d) return true;

    bool ok = false;
    if (d->allow_none) {
        ok = false;
    } else if (is_eval) {
        ok = d->allow_unsafe_eval != 0;
    } else if (is_inline) {
        ok = d->allow_unsafe_inline != 0;
    } else if (url && url[0]) {
        if (d->allow_wildcard) {
            ok = true;
        } else if (web_slice_eq_ci(url, 5, "data:")) {
            ok = d->allow_data != 0;
        } else {
            WebOrigin uo;
            if (web_sec_parse_origin(url, &uo)) {
                if (d->allow_self && web_sec_same_origin(&sec->current_origin, &uo)) ok = true;
                else if (d->allow_https && web_streq_ci(uo.scheme, "https")) ok = true;
                else if (d->allow_http && web_streq_ci(uo.scheme, "http")) ok = true;
                else {
                    for (u8 i = 0; i < d->src_cnt; i++) {
                        if (csp_src_matches_url(d->srcs[i], url, &uo)) { ok = true; break; }
                    }
                }
            } else {
                ok = d->allow_self != 0;
            }
        }
    } else {
        ok = !d->allow_none;
    }

    if (!ok) {
        sec->blocked_csp++;
        sec->active_csp.violation_cnt++;
        char msg[256];
        msg[0] = 0;
        sec_cat(msg, sizeof(msg), "CSP blocked ");
        if (dir == WEB_CSP_SCRIPT) sec_cat(msg, sizeof(msg), "script-src: ");
        else if (dir == WEB_CSP_STYLE) sec_cat(msg, sizeof(msg), "style-src: ");
        else if (dir == WEB_CSP_IMG) sec_cat(msg, sizeof(msg), "img-src: ");
        else if (dir == WEB_CSP_CONNECT) sec_cat(msg, sizeof(msg), "connect-src: ");
        else sec_cat(msg, sizeof(msg), "default-src: ");
        if (is_eval) sec_cat(msg, sizeof(msg), "'unsafe-eval'");
        else if (is_inline) sec_cat(msg, sizeof(msg), "'unsafe-inline'");
        else sec_cat(msg, sizeof(msg), url ? url : "(empty)");
        web_sec_console_add(sec, WEB_CON_CSP, msg);
    }
    return ok;
}

/* ==================== HSTS, HTTPS-Only, Mixed-Content, CORS, Referrer ==================== */

void web_sec_hsts_record(WebSecurity *sec, const char *host, const char *header) {
    if (!sec || !host || !host[0] || !header || !header[0]) return;
    if (!sec_str_contains_ci(header, "max-age=")) return;
    if (sec_str_contains_ci(header, "max-age=0")) {
        for (u32 i = 0; i < sec->hsts_cnt; i++) {
            if (sec->hsts[i].valid && web_streq_ci(sec->hsts[i].host, host)) {
                sec->hsts[i].valid = 0;
            }
        }
        return;
    }
    bool sub = sec_str_contains_ci(header, "includeSubDomains");
    for (u32 i = 0; i < sec->hsts_cnt; i++) {
        if (sec->hsts[i].valid && web_streq_ci(sec->hsts[i].host, host)) {
            sec->hsts[i].include_subdomains = sub ? 1 : 0;
            return;
        }
    }
    u32 slot = sec->hsts_cnt < WEB_SEC_MAX_HSTS ? sec->hsts_cnt++ : 0;
    WebHstsEntry *e = &sec->hsts[slot];
    web_strcpy(e->host, host, sizeof(e->host));
    e->include_subdomains = sub ? 1 : 0;
    e->valid = 1;
}

bool web_sec_hsts_matches(const WebSecurity *sec, const char *host) {
    if (!sec || !host || !host[0]) return false;
    for (u32 i = 0; i < sec->hsts_cnt; i++) {
        const WebHstsEntry *e = &sec->hsts[i];
        if (!e->valid) continue;
        if (web_streq_ci(e->host, host)) return true;
        if (e->include_subdomains && sec_host_matches_suffix(host, e->host)) return true;
    }
    return false;
}

bool web_sec_upgrade_url(WebSecurity *sec, const char *in_url, char *out_url, usize cap) {
    if (!in_url || !out_url || cap == 0) return false;
    web_strcpy(out_url, in_url, cap);
    if (!sec) return false;
    if (!web_slice_eq_ci(in_url, 7, "http://")) return false;

    WebOrigin o;
    if (!web_sec_parse_origin(in_url, &o)) return false;
    bool local = web_streq_ci(o.host, "localhost") || web_streq_ci(o.host, "127.0.0.1");
    bool should = (sec->https_only && !local) ||
                  sec->active_csp.upgrade_insecure ||
                  web_sec_hsts_matches(sec, o.host);
    if (!should) return false;

    usize rest_len = web_strlen(in_url + 7);
    if (8 + rest_len + 1 > cap) return false;
    web_memcpy(out_url, "https://", 8);
    web_memcpy(out_url + 8, in_url + 7, rest_len + 1);
    return true;
}

bool web_sec_check_mixed_content(WebSecurity *sec, const char *sub_url, bool active) {
    if (!sec || !sub_url || !sub_url[0]) return true;
    if (!web_streq_ci(sec->current_origin.scheme, "https")) return true;
    if (web_slice_eq_ci(sub_url, 7, "http://")) {
        if (active) {
            sec->blocked_mixed++;
            char msg[256];
            msg[0] = 0;
            sec_cat(msg, sizeof(msg), "Blocked active mixed content: ");
            sec_cat(msg, sizeof(msg), sub_url);
            web_sec_console_add(sec, WEB_CON_WARN, msg);
            return false;
        }
    }
    return true;
}

bool web_sec_url_safe_nav(const char *url) {
    if (!url) return false;
    while (web_isspace(*url)) url++;
    if (!url[0]) return true;
    if (web_slice_eq_ci(url, 11, "javascript:")) return false;
    if (web_slice_eq_ci(url, 9, "vbscript:")) return false;
    if (web_slice_eq_ci(url, 14, "data:text/html")) return false;
    return true;
}

bool web_sec_check_cors(const WebSecurity *sec, const char *req_url, const char *acao_hdr) {
    if (!sec || !req_url) return false;
    WebOrigin ro;
    if (!web_sec_parse_origin(req_url, &ro)) return true; /* relative or local */
    if (web_sec_same_origin(&sec->current_origin, &ro)) return true;
    if (!acao_hdr || !acao_hdr[0]) return false;
    if (web_slice_eq_ci(acao_hdr, web_strlen(acao_hdr), "*")) return true;
    char cur[160];
    web_sec_origin_str(&sec->current_origin, cur, sizeof(cur));
    return web_streq_ci(acao_hdr, cur);
}

void web_sec_compute_referer(const WebSecurity *sec, const char *from_url, const char *to_url,
                             char *out_ref, usize cap) {
    if (!out_ref || cap == 0) return;
    out_ref[0] = 0;
    if (!sec || !from_url || !from_url[0] || !to_url || !to_url[0]) return;
    WebOrigin fo, to;
    if (!web_sec_parse_origin(from_url, &fo) || !web_sec_parse_origin(to_url, &to)) return;
    if (!web_streq_ci(fo.scheme, "http") && !web_streq_ci(fo.scheme, "https")) return;

    const char *pol = sec->current_ref_policy[0] ? sec->current_ref_policy : "strict-origin-when-cross-origin";
    if (sec_str_contains_ci(pol, "no-referrer")) return;
    if (sec_str_contains_ci(pol, "same-origin")) {
        if (web_sec_same_origin(&fo, &to)) web_strcpy(out_ref, from_url, cap);
        return;
    }
    if (web_sec_same_origin(&fo, &to)) {
        web_strcpy(out_ref, from_url, cap);
        return;
    }
    /* Never downgrade HTTPS -> HTTP referrer */
    if (web_streq_ci(fo.scheme, "https") && web_streq_ci(to.scheme, "http")) return;
    web_sec_origin_str(&fo, out_ref, cap);
    sec_cat(out_ref, cap, "/");
}

/* ==================== Cookies (HttpOnly / Secure / SameSite) ==================== */

bool web_sec_cookie_set(WebSecurity *sec, const char *page_url, const char *hdr, bool from_js) {
    if (!sec || !page_url || !hdr || !hdr[0]) return false;
    WebOrigin po;
    if (!web_sec_parse_origin(page_url, &po)) return false;

    /* Split on ';' */
    usize hlen = web_strlen(hdr);
    usize i = 0;
    while (i < hlen && web_isspace(hdr[i])) i++;
    usize eq = i;
    while (eq < hlen && hdr[eq] != '=' && hdr[eq] != ';') eq++;
    if (eq == i || eq >= hlen || hdr[eq] != '=') return false;

    char cname[48], cval[128], cdom[96], cpath[64];
    web_zero(cname, sizeof(cname));
    web_zero(cval, sizeof(cval));
    web_strcpy(cdom, po.host, sizeof(cdom));
    web_strcpy(cpath, "/", sizeof(cpath));

    usize nl = eq - i;
    while (nl > 0 && web_isspace(hdr[i + nl - 1])) nl--;
    if (nl >= sizeof(cname)) nl = sizeof(cname) - 1;
    web_memcpy(cname, hdr + i, nl);
    cname[nl] = 0;

    i = eq + 1;
    usize vs = i;
    while (i < hlen && hdr[i] != ';') i++;
    usize vl = i - vs;
    while (vl > 0 && web_isspace(hdr[vs + vl - 1])) vl--;
    if (vl >= sizeof(cval)) vl = sizeof(cval) - 1;
    web_memcpy(cval, hdr + vs, vl);
    cval[vl] = 0;

    u8 secure = 0, http_only = 0, same_site = WEB_SAMESITE_LAX;
    bool expired = false;

    while (i < hlen) {
        if (hdr[i] == ';') i++;
        while (i < hlen && web_isspace(hdr[i])) i++;
        usize as = i;
        while (i < hlen && hdr[i] != ';') i++;
        usize al = i - as;
        while (al > 0 && web_isspace(hdr[as + al - 1])) al--;
        const char *attr = hdr + as;
        if (al == 0) continue;

        if (web_slice_eq_ci(attr, al, "secure")) secure = 1;
        else if (web_slice_eq_ci(attr, al, "httponly")) http_only = 1;
        else if (al > 7 && web_slice_eq_ci(attr, 7, "domain=")) {
            char cand[96];
            usize cl = al - 7;
            if (cl >= sizeof(cand)) cl = sizeof(cand) - 1;
            web_memcpy(cand, attr + 7, cl);
            cand[cl] = 0;
            if (sec_host_matches_suffix(po.host, cand)) {
                web_strcpy(cdom, cand[0] == '.' ? cand + 1 : cand, sizeof(cdom));
            } else {
                return false; /* reject cross-domain cookie */
            }
        } else if (al > 5 && web_slice_eq_ci(attr, 5, "path=")) {
            usize cl = al - 5;
            if (cl >= sizeof(cpath)) cl = sizeof(cpath) - 1;
            web_memcpy(cpath, attr + 5, cl);
            cpath[cl] = 0;
        } else if (al > 9 && web_slice_eq_ci(attr, 9, "samesite=")) {
            if (web_slice_eq_ci(attr + 9, al - 9, "strict")) same_site = WEB_SAMESITE_STRICT;
            else if (web_slice_eq_ci(attr + 9, al - 9, "none")) same_site = WEB_SAMESITE_NONE;
            else same_site = WEB_SAMESITE_LAX;
        } else if (al > 8 && web_slice_eq_ci(attr, 8, "max-age=")) {
            if (attr[8] == '0' || attr[8] == '-') expired = true;
        }
    }

    if (secure && !web_streq_ci(po.scheme, "https")) return false;
    if (from_js && http_only) return false;

    /* Update existing matching cookie (protecting existing HttpOnly from JS overwrite) */
    i32 slot = -1;
    for (u32 k = 0; k < WEB_SEC_MAX_COOKIES; k++) {
        WebCookie *c = &sec->cookies[k];
        if (!c->valid) { if (slot < 0) slot = (i32)k; continue; }
        if (web_streq_ci(c->domain, cdom) && web_streq_ci(c->name, cname)) {
            if (from_js && c->http_only) return false;
            if (expired) {
                c->valid = 0;
                return true;
            }
            web_strcpy(c->value, cval, sizeof(c->value));
            web_strcpy(c->path, cpath, sizeof(c->path));
            c->secure = secure;
            c->http_only = http_only;
            c->same_site = same_site;
            return true;
        }
    }
    if (expired) return true;
    if (slot < 0) slot = 0;
    WebCookie *nc = &sec->cookies[slot];
    web_zero(nc, sizeof(*nc));
    web_strcpy(nc->name, cname, sizeof(nc->name));
    web_strcpy(nc->value, cval, sizeof(nc->value));
    web_strcpy(nc->domain, cdom, sizeof(nc->domain));
    web_strcpy(nc->path, cpath, sizeof(nc->path));
    nc->secure = secure;
    nc->http_only = http_only;
    nc->same_site = same_site;
    nc->valid = 1;
    if ((u32)slot >= sec->cookie_cnt) sec->cookie_cnt = (u32)slot + 1;
    return true;
}

void web_sec_cookie_apply_multi(WebSecurity *sec, const char *page_url, const char *lines) {
    if (!sec || !page_url || !lines || !lines[0]) return;
    usize len = web_strlen(lines);
    usize p = 0;
    char line[256];
    while (p < len) {
        usize le = p;
        while (le < len && lines[le] != '\n') le++;
        usize cl = le - p;
        if (cl >= sizeof(line)) cl = sizeof(line) - 1;
        web_memcpy(line, lines + p, cl);
        line[cl] = 0;
        if (cl > 0) (void)web_sec_cookie_set(sec, page_url, line, false);
        p = (le < len) ? le + 1 : len;
    }
}

static void cookie_format(const WebSecurity *sec, const char *url, bool for_js, bool is_same_site,
                          char *out, usize cap) {
    if (!out || cap == 0) return;
    out[0] = 0;
    if (!sec || !url) return;
    WebOrigin uo;
    if (!web_sec_parse_origin(url, &uo)) return;
    bool is_https = web_streq_ci(uo.scheme, "https");

    for (u32 i = 0; i < WEB_SEC_MAX_COOKIES; i++) {
        const WebCookie *c = &sec->cookies[i];
        if (!c->valid) continue;
        if (!sec_host_matches_suffix(uo.host, c->domain)) continue;
        if (c->secure && !is_https) continue;
        if (for_js && c->http_only) continue;
        if (!for_js && !is_same_site && c->same_site != WEB_SAMESITE_NONE) continue;
        if (out[0]) sec_cat(out, cap, "; ");
        sec_cat(out, cap, c->name);
        sec_cat(out, cap, "=");
        sec_cat(out, cap, c->value);
    }
}

void web_sec_cookie_header(const WebSecurity *sec, const char *req_url, bool is_same_site,
                           char *out, usize cap) {
    cookie_format(sec, req_url, false, is_same_site, out, cap);
}

void web_sec_cookie_js_get(const WebSecurity *sec, const char *page_url, char *out, usize cap) {
    cookie_format(sec, page_url, true, true, out, cap);
}

/* ==================== Origin-Partitioned Web Storage ==================== */

bool web_sec_storage_set(WebSecurity *sec, const char *origin, bool is_session,
                         const char *key, const char *val) {
    if (!sec || !origin || !key || !key[0]) return false;
    u8 ss = is_session ? 1 : 0;
    i32 free_slot = -1;
    for (u32 i = 0; i < WEB_SEC_MAX_STORAGE; i++) {
        WebStorageItem *it = &sec->storage[i];
        if (!it->valid) { if (free_slot < 0) free_slot = (i32)i; continue; }
        if (it->is_session == ss && web_streq_ci(it->origin, origin) &&
            web_slice_eq(it->key, web_strlen(it->key), key, web_strlen(key))) {
            web_strcpy(it->val, val ? val : "", sizeof(it->val));
            return true;
        }
    }
    if (free_slot < 0) return false;
    WebStorageItem *it = &sec->storage[free_slot];
    web_strcpy(it->origin, origin, sizeof(it->origin));
    web_strcpy(it->key, key, sizeof(it->key));
    web_strcpy(it->val, val ? val : "", sizeof(it->val));
    it->is_session = ss;
    it->valid = 1;
    if ((u32)free_slot >= sec->storage_cnt) sec->storage_cnt = (u32)free_slot + 1;
    return true;
}

const char *web_sec_storage_get(const WebSecurity *sec, const char *origin, bool is_session,
                                const char *key) {
    if (!sec || !origin || !key) return NULL;
    u8 ss = is_session ? 1 : 0;
    usize kl = web_strlen(key);
    for (u32 i = 0; i < WEB_SEC_MAX_STORAGE; i++) {
        const WebStorageItem *it = &sec->storage[i];
        if (it->valid && it->is_session == ss && web_streq_ci(it->origin, origin) &&
            web_slice_eq(it->key, web_strlen(it->key), key, kl)) {
            return it->val;
        }
    }
    return NULL;
}

bool web_sec_storage_remove(WebSecurity *sec, const char *origin, bool is_session, const char *key) {
    if (!sec || !origin || !key) return false;
    u8 ss = is_session ? 1 : 0;
    usize kl = web_strlen(key);
    for (u32 i = 0; i < WEB_SEC_MAX_STORAGE; i++) {
        WebStorageItem *it = &sec->storage[i];
        if (it->valid && it->is_session == ss && web_streq_ci(it->origin, origin) &&
            web_slice_eq(it->key, web_strlen(it->key), key, kl)) {
            it->valid = 0;
            return true;
        }
    }
    return false;
}

void web_sec_storage_clear(WebSecurity *sec, const char *origin, bool is_session) {
    if (!sec || !origin) return;
    u8 ss = is_session ? 1 : 0;
    for (u32 i = 0; i < WEB_SEC_MAX_STORAGE; i++) {
        WebStorageItem *it = &sec->storage[i];
        if (it->valid && it->is_session == ss && web_streq_ci(it->origin, origin)) {
            it->valid = 0;
        }
    }
}

u32 web_sec_storage_count(const WebSecurity *sec, const char *origin, bool is_session) {
    if (!sec || !origin) return 0;
    u8 ss = is_session ? 1 : 0;
    u32 n = 0;
    for (u32 i = 0; i < WEB_SEC_MAX_STORAGE; i++) {
        const WebStorageItem *it = &sec->storage[i];
        if (it->valid && it->is_session == ss && web_streq_ci(it->origin, origin)) n++;
    }
    return n;
}

const char *web_sec_storage_key(const WebSecurity *sec, const char *origin, bool is_session, u32 idx) {
    if (!sec || !origin) return NULL;
    u8 ss = is_session ? 1 : 0;
    u32 n = 0;
    for (u32 i = 0; i < WEB_SEC_MAX_STORAGE; i++) {
        const WebStorageItem *it = &sec->storage[i];
        if (it->valid && it->is_session == ss && web_streq_ci(it->origin, origin)) {
            if (n == idx) return it->key;
            n++;
        }
    }
    return NULL;
}

/* ==================== Tracker Shield ==================== */

bool web_sec_is_tracker(const WebSecurity *sec, const char *url) {
    if (!sec || !sec->tracker_shield || !url || !url[0]) return false;
    WebOrigin uo;
    if (!web_sec_parse_origin(url, &uo)) return false;
    for (u32 i = 0; k_tracker_domains[i]; i++) {
        if (sec_host_matches_suffix(uo.host, k_tracker_domains[i])) return true;
    }
    return false;
}

/* ==================== DevTools Console & Network Logs ==================== */

void web_sec_console_add(WebSecurity *sec, u8 level, const char *text) {
    if (!sec || !text) return;
    if (sec->console_cnt >= WEB_SEC_MAX_CONSOLE) {
        for (u32 i = 1; i < WEB_SEC_MAX_CONSOLE; i++) {
            web_memcpy(&sec->console[i - 1], &sec->console[i], sizeof(WebConsoleMsg));
        }
        sec->console_cnt = WEB_SEC_MAX_CONSOLE - 1;
    }
    WebConsoleMsg *m = &sec->console[sec->console_cnt++];
    m->level = level;
    web_strcpy(m->text, text, sizeof(m->text));
}

void web_sec_console_clear(WebSecurity *sec) {
    if (!sec) return;
    sec->console_cnt = 0;
}

void web_sec_netlog_add(WebSecurity *sec, const char *method, const char *type, const char *url,
                        i32 status, u32 raw_bytes, u32 decoded_bytes, u32 rtt_ms,
                        u32 tls_cipher, u32 resp_flags, bool blocked, bool is_https,
                        const char *reason, const char *content_type, const char *cert_cn) {
    if (!sec || !url) return;
    if (sec->netlog_cnt >= WEB_SEC_MAX_NETLOG) {
        for (u32 i = 1; i < WEB_SEC_MAX_NETLOG; i++) {
            web_memcpy(&sec->netlog[i - 1], &sec->netlog[i], sizeof(WebNetLogEntry));
        }
        sec->netlog_cnt = WEB_SEC_MAX_NETLOG - 1;
    }
    WebNetLogEntry *e = &sec->netlog[sec->netlog_cnt++];
    web_zero(e, sizeof(*e));
    web_strcpy(e->method, method ? method : "GET", sizeof(e->method));
    web_strcpy(e->type, type ? type : "doc", sizeof(e->type));
    web_strcpy(e->url, url, sizeof(e->url));
    e->status = status;
    e->raw_bytes = raw_bytes;
    e->decoded_bytes = decoded_bytes;
    e->rtt_ms = rtt_ms;
    e->tls_cipher = tls_cipher;
    e->resp_flags = resp_flags;
    e->blocked = blocked ? 1 : 0;
    e->is_https = is_https ? 1 : 0;
    web_strcpy(e->reason, reason ? reason : "", sizeof(e->reason));
    web_strcpy(e->content_type, content_type ? content_type : "", sizeof(e->content_type));
    web_strcpy(e->cert_cn, cert_cn ? cert_cn : "", sizeof(e->cert_cn));
}

void web_sec_netlog_clear(WebSecurity *sec) {
    if (!sec) return;
    sec->netlog_cnt = 0;
}
