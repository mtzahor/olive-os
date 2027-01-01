#include "app_sdk.h"
#include "../lib/web_engine.h"

/* Out-of-process Olive Browser powered by the freestanding HTML5 + CSS3/CSS4
 * web engine (user/lib/web_{html,css,layout}.c). WebEngine arena is allocated
 * in a dedicated VMO so apps.elf .bss stays tiny. */

#define BR_HIST_MAX     16
#define BR_TOOLBAR_H    46
#define BR_FOOTER_H     24

typedef struct {
    char url[256];
    i32  scroll;
} BrHistEntry;

static u32        g_eng_vmo = 0;
static u64        g_eng_va = 0;
static WebEngine *g_eng = NULL;

static u32        g_fetch_vmo = 0;
static u64        g_fetch_va = 0;

static char       g_url[256] = "olive://home";
static char       g_edit[256] = "olive://home";
static usize      g_edit_len = 12;
static bool       g_url_focus = false;
static bool       g_is_https = true;
static i32        g_status = 200;
static u32        g_rtt = 0;
static char       g_hover_url[192];
static i32        g_hover_node = WEB_NODE_NONE;
static i32        g_scroll = 0;
static i32        g_vp_w = 840;
static i32        g_vp_h = 480;
static i32        g_last_theme_dark = -1;

static BrHistEntry g_hist[BR_HIST_MAX];
static i32         g_hist_len = 0;
static i32         g_hist_pos = -1;

/* Active page HTML buffer stored in dedicated VMO? Keep small local copy for relayout */
static u32         g_page_vmo = 0;
static u64         g_page_va = 0;
static usize       g_page_len = 0;
static bool        g_has_page = false;

static char        g_ext_css_buf[WEB_MAX_EXT_SHEETS][8192];
static usize       g_ext_css_len[WEB_MAX_EXT_SHEETS];
static u32         g_ext_css_cnt = 0;

/* ==================== Built-in HTML5 + CSS3 Pages ==================== */

static const char k_home_html[] =
    "<!DOCTYPE html><html><head><title>Olive Home</title><style>"
    ":root{--bg:#f8fafc;--card:#ffffff;--fg:#0f172a;--mut:#64748b;--acc:#4f46e5;--bdr:#e2e8f0;--acc2:#0ea5e9}"
    "@media (prefers-color-scheme: dark){:root{--bg:#0f172a;--card:#1e293b;--fg:#f1f5f9;--mut:#94a3b8;--acc:#818cf8;--bdr:#334155;--acc2:#38bdf8}}"
    "body{background:var(--bg);color:var(--fg);padding:20px;font-size:14px}"
    ".hero{background:linear-gradient(#1e293b,#312e81);color:#f8fafc;padding:22px 24px;border-radius:14px;margin-bottom:16px}"
    ".hero h1{margin:0 0 6px 0;font-size:28px;color:#ffffff}"
    ".hero p{margin:0;color:#cbd5e1}"
    ".grid{display:grid;grid-template-columns:repeat(auto-fit,minmax(220px,1fr));gap:12px;margin:14px 0}"
    ".card{background:var(--card);border:1px solid var(--bdr);border-radius:12px;padding:14px 16px;"
    "  .title{font-weight:700;font-size:15px;color:var(--acc);margin-bottom:4px}"
    "}"
    ".card:hover{border-color:var(--acc)}"
    ".badge{display:inline-block;background:var(--acc);color:#ffffff;padding:2px 8px;border-radius:8px;font-size:12px;font-weight:700}"
    "a{color:var(--acc2);text-decoration:underline}"
    "pre{background:#020617;color:#e2e8f0;border:1px solid #334155;border-radius:8px;padding:10px 12px}"
    "</style></head><body>"
    "<header class='hero'><h1>Olive Browser</h1>"
    "<p>Isolated Ring 3 HTML5 &amp; CSS3/CSS4 engine &bull; TLS 1.3 (X25519 + AES-128-GCM / ChaCha20)</p></header>"
    "<main><div class='grid'>"
    "<section class='card'><div class='title'>Standards Showcase</div>"
    "<p>Explore CSS Grid, Flexbox, Custom Properties, Nesting, @media, @supports, Tables &amp; Forms.</p>"
    "<a href='olive://standards'>Open olive://standards &rarr;</a></section>"
    "<section class='card'><div class='title'>Network &amp; Wi-Fi</div>"
    "<p>Inspect IPv4, Gateway, DNS, TLS 1.3 readiness, and hardware network adapters.</p>"
    "<a href='olive://network'>Open olive://network &rarr;</a></section>"
    "<section class='card'><div class='title'>Live Web Fetch</div>"
    "<p><a href='https://example.com/'>https://example.com/</a><br>"
    "<a href='http://info.cern.ch/'>http://info.cern.ch/</a><br>"
    "<a href='http://neverssl.com/'>http://neverssl.com/</a></p></section>"
    "</div>"
    "<details open><summary>Engine Architecture</summary>"
    "<p>Runs in its own CR3 address space separated from the compositor, kernel, RAMFS, and netd. "
    "Pure-integer C11 tokenizer, DOM tree, Selector Level 4 matcher, cascade resolver, and "
    "Block/Inline/Flex/Grid/Table layout painter.</p>"
    "<p><span class='badge'>HTML5</span> <span class='badge'>CSS Grid</span> "
    "<span class='badge'>Flexbox</span> <span class='badge'>CSS Vars</span> "
    "<span class='badge'>Nesting</span> <span class='badge'>TLS 1.3</span></p></details>"
    "</main></body></html>";

static const char k_standards_html[] =
    "<!DOCTYPE html><html><head><title>HTML5 &amp; CSS3 Standards</title><style>"
    "@layer base, theme;"
    ":root{--bg:#f8fafc;--card:#ffffff;--fg:#0f172a;--mut:#64748b;--acc:#4f46e5;--bdr:#cbd5e1;--ok:#16a34a;--warn:#d97706}"
    "@media (prefers-color-scheme: dark){:root{--bg:#0f172a;--card:#1e293b;--fg:#e2e8f0;--mut:#94a3b8;--acc:#818cf8;--bdr:#334155;--ok:#4ade80;--warn:#fbbf24}}"
    "@layer base{body{background:var(--bg);color:var(--fg);padding:18px;font-size:14px}}"
    "@layer theme{.box{background:var(--card);border:1px solid var(--bdr);border-radius:10px;padding:12px 14px;margin:10px 0}}"
    ".row{display:flex;gap:10px;flex-wrap:wrap;margin:8px 0}"
    ".pill{flex:1 1 120px;background:hsl(230,70%,52%);color:#fff;padding:10px 12px;border-radius:8px;font-weight:700;text-align:center}"
    ".pill.alt{background:hsl(160,65%,38%)}"
    ".pill.warm{background:hsl(32,90%,48%)}"
    ".g3{display:grid;grid-template-columns:1fr 2fr 1fr;gap:8px;margin:8px 0}"
    ".cell{background:var(--card);border:1px solid var(--bdr);border-radius:8px;padding:8px 10px;text-align:center}"
    ".cell.span2{grid-column:span 2;border-color:var(--acc)}"
    "@supports (display: grid){.sup-ok{color:var(--ok);font-weight:700}}"
    "ul li:nth-child(odd){color:var(--acc)}"
    "blockquote{border-left:4px solid var(--acc);color:var(--mut)}"
    "</style></head><body>"
    "<h1>HTML5 &amp; CSS3/CSS4 Test Suite</h1>"
    "<p class='sup-ok'>@supports (display: grid) matched! &bull; Entities: &copy; &mdash; &laquo;OK&raquo; &larr;&rarr; &euro; &plusmn;</p>"
    "<div class='box'><h2>Flexbox &amp; HSL Colors</h2>"
    "<div class='row'><div class='pill'>flex: 1 (HSL Blue)</div>"
    "<div class='pill alt'>flex: 1 (HSL Teal)</div>"
    "<div class='pill warm'>flex: 1 (HSL Amber)</div></div></div>"
    "<div class='box'><h2>CSS Grid (1fr 2fr 1fr &amp; span 2)</h2>"
    "<div class='g3'><div class='cell'>1fr</div><div class='cell'>2fr (Double)</div><div class='cell'>1fr</div>"
    "<div class='cell span2'>grid-column: span 2</div><div class='cell'>Right</div></div></div>"
    "<div class='box'><h2>HTML5 Table</h2>"
    "<table><thead><tr><th>Feature</th><th>Status</th><th>Standard</th></tr></thead>"
    "<tbody><tr><td>Tokenizer &amp; Entities</td><td>PASS</td><td>WHATWG HTML5</td></tr>"
    "<tr><td>Selectors &amp; Nesting</td><td>PASS</td><td>CSS Level 4</td></tr>"
    "<tr><td>Flexbox &amp; Grid</td><td>PASS</td><td>CSS Layout</td></tr>"
    "<tr><td>Custom Properties</td><td>PASS</td><td>CSS Variables</td></tr></tbody></table></div>"
    "<div class='box'><h2>Interactive Elements</h2>"
    "<p>Progress: <progress value='78' max='100'></progress> &nbsp; Meter: <meter value='92' max='100'></meter></p>"
    "<p><input type='checkbox' checked> HTML5 semantic tags &nbsp; <input type='text' placeholder='Search query...'></p>"
    "<details><summary>Toggleable &lt;details&gt; Disclosure (click me)</summary>"
    "<p>Dynamic DOM state updates trigger immediate style recalculation and relayout!</p></details></div>"
    "<blockquote>&ldquo;The web, rendered cleanly inside an isolated microkernel process.&rdquo;</blockquote>"
    "<ul><li>First odd item (styled via :nth-child(odd))</li><li>Second even item</li><li>Third odd item</li></ul>"
    "<p><a href='olive://home'>&larr; Back to olive://home</a></p></body></html>";

/* ==================== Font Mapping & Display List Painter ==================== */

static const AaFont *pick_font(i32 fpx, bool bold, bool mono) {
    if (mono) return &g_font_mono13;
    if (fpx >= 23) return &g_font_ui28;
    if (fpx >= 16) return &g_font_ui17;
    if (bold && fpx >= 14) return &g_font_ui15b;
    if (fpx <= 12) return &g_font_ui12;
    return &g_font_ui14;
}

static void br_measure_text(void *ctx, i32 fpx, bool bold, bool mono,
                            const char *s, usize len, i32 *out_w, i32 *out_h) {
    (void)ctx;
    const AaFont *f = pick_font(fpx, bold, mono);
    if (out_w) *out_w = agfx_text_wn(f, s, len);
    if (out_h) *out_h = f->line_height;
}

static u32 apply_opacity(u32 argb, u8 op) {
    if (op >= 255) return argb;
    u32 a = ((argb >> 24) * (u32)op) / 255U;
    return (argb & 0x00FFFFFFU) | (a << 24);
}

static usize web_eng_vmo_size(void) {
    return (sizeof(WebEngine) + 4095U) & ~(usize)4095U;
}

static bool ensure_arenas(void) {
    if (!g_eng) {
        usize sz = web_eng_vmo_size();
        i64 v = sys_vmo_create(sz);
        if (v <= 0) return false;
        g_eng_vmo = (u32)v;
        if (sys_vmo_map(g_eng_vmo, 0, VMO_PROT_READ | VMO_PROT_WRITE, &g_eng_va) != OLIVE_OK) {
            sys_cap_close(g_eng_vmo);
            g_eng_vmo = 0; g_eng_va = 0;
            return false;
        }
        g_eng = (WebEngine *)g_eng_va;
    }
    if (!g_fetch_vmo) {
        i64 v = sys_vmo_create(OLIVE_HTTP_VMO_SIZE);
        if (v <= 0) return false;
        g_fetch_vmo = (u32)v;
        if (sys_vmo_map(g_fetch_vmo, 0, VMO_PROT_READ | VMO_PROT_WRITE, &g_fetch_va) != OLIVE_OK) {
            sys_cap_close(g_fetch_vmo);
            g_fetch_vmo = 0; g_fetch_va = 0;
            return false;
        }
    }
    if (!g_page_vmo) {
        i64 v = sys_vmo_create(OLIVE_HTTP_VMO_SIZE);
        if (v <= 0) return false;
        g_page_vmo = (u32)v;
        if (sys_vmo_map(g_page_vmo, 0, VMO_PROT_READ | VMO_PROT_WRITE, &g_page_va) != OLIVE_OK) {
            sys_cap_close(g_page_vmo);
            g_page_vmo = 0; g_page_va = 0;
            return false;
        }
    }
    return true;
}

static void clamp_scroll(void) {
    if (g_scroll < 0) g_scroll = 0;
    i32 view_h = g_h - BR_TOOLBAR_H - BR_FOOTER_H;
    i32 ch = g_eng ? g_eng->content_h : 0;
    i32 max_s = (view_h > 0 && ch > view_h) ? (ch - view_h) : 0;
    if (g_scroll > max_s) g_scroll = max_s;
}

static void br_relayout(void) {
    if (!g_eng || !g_has_page) return;
    bool dark = !g_th->is_light;
    web_engine_reset(g_eng, g_vp_w, g_vp_h, dark);
    web_strcpy(g_eng->base_href, g_url, sizeof(g_eng->base_href));
    web_css_load_ua(g_eng);
    web_parse_html(g_eng, (const char *)g_page_va, g_page_len);
    for (u32 i = 0; i < g_eng->inline_sheet_cnt; i++) {
        web_parse_css(g_eng, g_eng->text_pool + g_eng->inline_sheets[i].off,
                      g_eng->inline_sheets[i].len, 1);
    }
    for (u32 i = 0; i < g_ext_css_cnt; i++) {
        if (g_ext_css_len[i] > 0) web_parse_css(g_eng, g_ext_css_buf[i], g_ext_css_len[i], 1);
    }
    web_compute_styles(g_eng, g_hover_node);
    web_layout_and_paint(g_eng, br_measure_text, NULL);
    clamp_scroll();
    g_last_theme_dark = dark ? 1 : 0;
    if (g_eng->title[0]) {
        char sub[24];
        a_strcpy(sub, g_eng->title, sizeof(sub));
        app_send_action(ACT_SET_SUBTITLE, 0, sub);
    }
}

static void set_page_html(const char *html, usize len, bool fetch_ext_css) {
    if (!ensure_arenas()) return;
    if (len > OLIVE_HTTP_MAX_BODY) len = OLIVE_HTTP_MAX_BODY;
    a_memcpy((void *)g_page_va, html, len);
    ((char *)g_page_va)[len] = 0;
    g_page_len = len;
    g_has_page = true;
    g_ext_css_cnt = 0;
    g_hover_node = WEB_NODE_NONE;
    g_hover_url[0] = 0;
    g_vp_w = g_w > 120 ? (g_w - 10) : 820;
    g_vp_h = g_h > (BR_TOOLBAR_H + BR_FOOTER_H + 20) ? (g_h - BR_TOOLBAR_H - BR_FOOTER_H) : 480;
    br_relayout();

    if (fetch_ext_css && g_eng->ext_sheet_cnt > 0 && g_fetch_vmo) {
        u32 n = g_eng->ext_sheet_cnt;
        if (n > WEB_MAX_EXT_SHEETS) n = WEB_MAX_EXT_SHEETS;
        for (u32 i = 0; i < n; i++) {
            char abs_url[256];
            web_resolve_url(g_eng->base_href, g_eng->ext_sheets[i], abs_url, sizeof(abs_url));
            if (u_strncmp(abs_url, "http://", 7) != 0 && u_strncmp(abs_url, "https://", 8) != 0) continue;
            OliveHttpResp *r = (OliveHttpResp *)g_fetch_va;
            if (rpc_net_fetch_vmo(abs_url, g_fetch_vmo, r) && r->status_code == 200 && r->body_len > 0) {
                usize take = r->body_len < sizeof(g_ext_css_buf[0]) - 1 ? r->body_len : sizeof(g_ext_css_buf[0]) - 1;
                a_memcpy(g_ext_css_buf[g_ext_css_cnt], (const void *)(g_fetch_va + OLIVE_HTTP_BODY_OFF), take);
                g_ext_css_buf[g_ext_css_cnt][take] = 0;
                g_ext_css_len[g_ext_css_cnt] = take;
                g_ext_css_cnt++;
            }
        }
        if (g_ext_css_cnt > 0) br_relayout();
    }
}

static void hist_push(const char *url) {
    if (g_hist_pos >= 0 && g_hist_pos < g_hist_len) {
        g_hist[g_hist_pos].scroll = g_scroll;
        if (u_strcmp(g_hist[g_hist_pos].url, url) == 0) return;
    }
    if (g_hist_pos + 1 < BR_HIST_MAX) g_hist_pos++;
    else {
        for (int i = 1; i < BR_HIST_MAX; i++) a_memcpy(&g_hist[i - 1], &g_hist[i], sizeof(g_hist[0]));
        g_hist_pos = BR_HIST_MAX - 1;
    }
    a_strcpy(g_hist[g_hist_pos].url, url, sizeof(g_hist[0].url));
    g_hist[g_hist_pos].scroll = 0;
    g_hist_len = g_hist_pos + 1;
}

static void load_network_html(void) {
    char html[2048];
    usize p = 0;
    a_append(html, &p, sizeof(html), "<!DOCTYPE html><html><head><title>Network</title><style>"
        "body{padding:20px}.card{border:1px solid #64748b;border-radius:10px;padding:14px;margin:10px 0}"
        "</style></head><body><h1>Network &amp; TLS Status</h1><div class='card'>");
    OliveNetStatus ns;
    if (rpc_net_status(&ns)) {
        char ip[20], gw[20], dns[20];
        a_fmt_ipv4(ns.ip, ip, sizeof(ip));
        a_fmt_ipv4(ns.gateway, gw, sizeof(gw));
        a_fmt_ipv4(ns.dns, dns, sizeof(dns));
        a_append(html, &p, sizeof(html), "<p><b>IPv4:</b> "); a_append(html, &p, sizeof(html), ip);
        a_append(html, &p, sizeof(html), " &nbsp; <b>Gateway:</b> "); a_append(html, &p, sizeof(html), gw);
        a_append(html, &p, sizeof(html), " &nbsp; <b>DNS:</b> "); a_append(html, &p, sizeof(html), dns);
        a_append(html, &p, sizeof(html), "</p><p><b>TLS 1.3 Stack:</b> ");
        a_append(html, &p, sizeof(html), ns.tls_ready ? "READY" : "OFFLINE");
        a_append(html, &p, sizeof(html), "</p>");
    } else {
        a_append(html, &p, sizeof(html), "<p>netd IPC unavailable or no link yet.</p>");
    }
    a_append(html, &p, sizeof(html), "</div><p><a href='olive://home'>&larr; Back to olive://home</a></p></body></html>");
    set_page_html(html, p, false);
}

static void navigate_internal(const char *raw_url, bool push_hist) {
    if (!ensure_arenas()) return;
    char url[256];
    if (!raw_url || !raw_url[0]) a_strcpy(url, "olive://home", sizeof(url));
    else if (raw_url[0] == '#') {
        if (g_eng) {
            i32 ay = web_find_anchor_y(g_eng, raw_url + 1);
            if (ay >= 0) { g_scroll = ay; clamp_scroll(); }
        }
        return;
    } else if (u_strncmp(raw_url, "olive://", 8) == 0 || u_strncmp(raw_url, "file://", 7) == 0 ||
               u_strncmp(raw_url, "http://", 7) == 0 || u_strncmp(raw_url, "https://", 8) == 0) {
        a_strcpy(url, raw_url, sizeof(url));
    } else {
        a_strcpy(url, "https://", sizeof(url));
        usize ul = u_strlen(url);
        a_strcpy(url + ul, raw_url, sizeof(url) - ul);
    }

    /* Handle same-page #fragment navigation without re-fetching */
    {
        const char *hash = NULL;
        for (usize k = 0; url[k]; k++) {
            if (url[k] == '#') { hash = url + k; break; }
        }
        if (hash) {
            usize base_len = (usize)(hash - url);
            usize cur_len = 0;
            while (g_url[cur_len] && g_url[cur_len] != '#') cur_len++;
            if (base_len == cur_len && u_strncmp(url, g_url, base_len) == 0 && g_has_page && g_eng) {
                i32 ay = web_find_anchor_y(g_eng, hash + 1);
                if (ay >= 0) { g_scroll = ay; clamp_scroll(); }
                return;
            }
        }
    }

    a_strcpy(g_url, url, sizeof(g_url));
    a_strcpy(g_edit, url, sizeof(g_edit));
    g_edit_len = u_strlen(g_edit);
    g_scroll = 0;
    if (push_hist) hist_push(url);

    if (u_strcmp(url, "olive://home") == 0) {
        g_is_https = true; g_status = 200; g_rtt = 0;
        set_page_html(k_home_html, sizeof(k_home_html) - 1, false);
        return;
    }
    if (u_strcmp(url, "olive://standards") == 0) {
        g_is_https = true; g_status = 200; g_rtt = 0;
        set_page_html(k_standards_html, sizeof(k_standards_html) - 1, false);
        return;
    }
    if (u_strcmp(url, "olive://network") == 0) {
        g_is_https = true; g_status = 200; g_rtt = 0;
        load_network_html();
        return;
    }
    if (u_strncmp(url, "file:///", 8) == 0) {
        char fbuf[8192];
        i64 got = rpc_fs_read(url + 8, fbuf, sizeof(fbuf));
        if (got > 0) {
            g_is_https = true; g_status = 200; g_rtt = 0;
            set_page_html(fbuf, (usize)got, false);
        } else {
            g_is_https = false; g_status = 404; g_rtt = 0;
            static const char k_404[] = "<!DOCTYPE html><html><head><title>Not Found</title></head><body><h1>404 Local File Not Found</h1><p><a href='olive://home'>Home</a></p></body></html>";
            set_page_html(k_404, sizeof(k_404) - 1, false);
        }
        return;
    }

    /* Loading state before blocking RPC fetch */
    g_is_https = (u_strncmp(url, "https://", 8) == 0);
    g_status = 0; g_rtt = 0;
    {
        char lhtml[512]; usize lp = 0;
        a_append(lhtml, &lp, sizeof(lhtml), "<!DOCTYPE html><html><head><title>Loading...</title></head><body style='padding:28px'><h1>Loading...</h1><p>");
        a_append(lhtml, &lp, sizeof(lhtml), url);
        a_append(lhtml, &lp, sizeof(lhtml), "</p></body></html>");
        set_page_html(lhtml, lp, false);
        app_flush_frame();
    }

    OliveHttpResp *resp = (OliveHttpResp *)g_fetch_va;
    if (!rpc_net_fetch_vmo(url, g_fetch_vmo, resp) || resp->error_msg[0]) {
        g_is_https = false; g_status = 0;
        char ehtml[768]; usize ep = 0;
        a_append(ehtml, &ep, sizeof(ehtml), "<!DOCTYPE html><html><head><title>Error</title></head><body style='padding:24px'><h1>Unable to Load Page</h1><p>");
        a_append(ehtml, &ep, sizeof(ehtml), resp->error_msg[0] ? resp->error_msg : "Network fetch failed");
        a_append(ehtml, &ep, sizeof(ehtml), "</p><p><a href='olive://home'>&larr; Back to olive://home</a></p></body></html>");
        set_page_html(ehtml, ep, false);
        return;
    }
    g_is_https = resp->is_https != 0;
    g_status = resp->status_code;
    g_rtt = resp->rtt_ms;
    set_page_html((const char *)(g_fetch_va + OLIVE_HTTP_BODY_OFF), resp->body_len, true);
}

static void run_selftest(void) {
    if (!ensure_arenas()) { u_print("[BROWSER] HTML5/CSS3 engine selftest FAIL (VMO)\n"); return; }
    navigate_internal("olive://standards", false);
    if (g_eng->node_cnt > 20 && g_eng->css_rule_cnt > 20 && g_eng->dl_cnt > 20 && g_eng->content_h > 100) {
        char msg[128]; usize p = 0;
        a_append(msg, &p, sizeof(msg), "[BROWSER] HTML5/CSS3 engine selftest PASS (nodes=");
        p += a_fmt_u64(msg + p, sizeof(msg) - p, g_eng->node_cnt);
        a_append(msg, &p, sizeof(msg), " rules=");
        p += a_fmt_u64(msg + p, sizeof(msg) - p, g_eng->css_rule_cnt);
        a_append(msg, &p, sizeof(msg), " dl=");
        p += a_fmt_u64(msg + p, sizeof(msg) - p, g_eng->dl_cnt);
        a_append(msg, &p, sizeof(msg), " h=");
        p += a_fmt_i64(msg + p, sizeof(msg) - p, g_eng->content_h);
        a_append(msg, &p, sizeof(msg), ")\n");
        u_print(msg);
    } else {
        u_print("[BROWSER] HTML5/CSS3 engine selftest FAIL (layout empty)\n");
    }
}

/* ==================== Lifecycle & Rendering ==================== */

static void br_init(void) {
    if (ensure_arenas()) navigate_internal("olive://home", true);
    app_set_tick(0);
}

static void br_on_close(void) {
    if (g_page_va) { sys_vmo_unmap(g_page_va, OLIVE_HTTP_VMO_SIZE); g_page_va = 0; }
    if (g_page_vmo) { sys_cap_close(g_page_vmo); g_page_vmo = 0; }
    if (g_fetch_va) { sys_vmo_unmap(g_fetch_va, OLIVE_HTTP_VMO_SIZE); g_fetch_va = 0; }
    if (g_fetch_vmo) { sys_cap_close(g_fetch_vmo); g_fetch_vmo = 0; }
    if (g_eng_va) { sys_vmo_unmap(g_eng_va, web_eng_vmo_size()); g_eng_va = 0; g_eng = NULL; }
    if (g_eng_vmo) { sys_cap_close(g_eng_vmo); g_eng_vmo = 0; }
}

static void br_open_arg(const char *name, const char *content, u32 len) {
    (void)content; (void)len;
    if (!name || !name[0]) return;
    if (u_strcmp(name, "selftest") == 0) { run_selftest(); return; }
    navigate_internal(name, true);
}

static void br_draw(i32 w, i32 h) {
    i32 nvp_w = w > 120 ? (w - 10) : 120;
    i32 nvp_h = h > (BR_TOOLBAR_H + BR_FOOTER_H + 20) ? (h - BR_TOOLBAR_H - BR_FOOTER_H) : 100;
    i32 dark_now = g_th->is_light ? 0 : 1;
    if (g_eng && g_has_page && (nvp_w != g_vp_w || nvp_h != g_vp_h || dark_now != g_last_theme_dark)) {
        g_vp_w = nvp_w; g_vp_h = nvp_h;
        br_relayout();
    }

    /* Toolbar */
    agfx_fill_rect(0, 0, w, BR_TOOLBAR_H, g_th->card_bg_alt);
    agfx_hline(0, BR_TOOLBAR_H - 1, w, g_th->border_subtle);
    aui_button((ARect){ 8, 9, 28, 28 }, "<", false, false);
    aui_button((ARect){ 40, 9, 28, 28 }, ">", false, false);
    aui_button((ARect){ 72, 9, 28, 28 }, "R", false, false);
    aui_button((ARect){ 104, 9, 46, 28 }, "Home", false, false);
    aui_button((ARect){ 154, 9, 38, 28 }, "CSS", false, false);
    aui_button((ARect){ 196, 9, 38, 28 }, "Net", false, false);

    ARect ab = { 242, 8, w - 308, 30 };
    if (ab.w < 100) ab.w = 100;
    agfx_fill_rrect(ab.x, ab.y, ab.w, ab.h, 10, g_th->term_bg);
    agfx_stroke_rrect(ab.x, ab.y, ab.w, ab.h, 10, g_url_focus ? g_th->accent : g_th->border_subtle);
    agfx_fill_circle(ab.x + 14, ab.y + 15, 4, g_is_https ? g_th->ok : g_th->warn);
    agfx_draw_text_trunc(&g_font_mono13, ab.x + 26, ab.y + 7, ab.w - 36, g_edit, g_th->text_primary);
    aui_button((ARect){ w - 58, 9, 50, 28 }, "Go", true, false);

    /* Document viewport */
    i32 view_y = BR_TOOLBAR_H;
    i32 view_h = h - BR_TOOLBAR_H - BR_FOOTER_H;
    if (view_h < 20) view_h = 20;
    agfx_set_clip((ARect){ 0, view_y, w - 8, view_h });
    if (g_eng) {
        ARect cur_clip = { 0, view_y, w - 8, view_h };
        ARect clip_stack[8];
        int clip_depth = 0;
        for (u32 i = 0; i < g_eng->dl_cnt; i++) {
            const WebDisplayCmd *c = &g_eng->dl[i];
            i32 dy = view_y + c->y - g_scroll;
            if (c->kind == WEB_DL_CLIP_PUSH) {
                if (clip_depth < 8) {
                    clip_stack[clip_depth] = cur_clip;
                    i32 nx0 = c->x > cur_clip.x ? c->x : cur_clip.x;
                    i32 ny0 = dy > cur_clip.y ? dy : cur_clip.y;
                    i32 nx1 = (c->x + c->w) < (cur_clip.x + cur_clip.w) ? (c->x + c->w) : (cur_clip.x + cur_clip.w);
                    i32 ny1 = (dy + c->h) < (cur_clip.y + cur_clip.h) ? (dy + c->h) : (cur_clip.y + cur_clip.h);
                    cur_clip = (ARect){ nx0, ny0, nx1 > nx0 ? (nx1 - nx0) : 0, ny1 > ny0 ? (ny1 - ny0) : 0 };
                    agfx_set_clip(cur_clip);
                }
                clip_depth++;
                continue;
            }
            if (c->kind == WEB_DL_CLIP_POP) {
                if (clip_depth > 0) {
                    clip_depth--;
                    if (clip_depth < 8) {
                        cur_clip = clip_stack[clip_depth];
                        agfx_set_clip(cur_clip);
                    }
                } else {
                    cur_clip = (ARect){ 0, view_y, w - 8, view_h };
                    agfx_set_clip(cur_clip);
                }
                continue;
            }
            if (c->kind == WEB_DL_CIRCLE) {
                if (dy + c->r < view_y - 4 || dy - c->r > view_y + view_h + 4) continue;
            } else if (c->kind != WEB_DL_LINE && (dy + c->h < view_y - 4 || dy > view_y + view_h + 4)) {
                continue;
            }
            u32 col = apply_opacity(c->color, c->opacity);
            switch (c->kind) {
            case WEB_DL_RECT:
                agfx_fill_rect(c->x, dy, c->w, c->h, col);
                break;
            case WEB_DL_RRECT:
                agfx_fill_rrect(c->x, dy, c->w, c->h, c->r, col);
                break;
            case WEB_DL_GRAD_RRECT:
                agfx_fill_rrect_vgrad(c->x, dy, c->w, c->h, c->r, col, apply_opacity(c->color2, c->opacity));
                break;
            case WEB_DL_BORDER:
                if (c->border_side == 0) {
                    if (c->font_px > 1) agfx_stroke_rrect_thick(c->x, dy, c->w, c->h, c->r, c->font_px, col);
                    else agfx_stroke_rrect(c->x, dy, c->w, c->h, c->r, col);
                } else {
                    if (c->border_side & 1) agfx_fill_rect(c->x, dy, c->w, c->font_px, col);
                    if (c->border_side & 2) agfx_fill_rect(c->x + c->w - c->font_px, dy, c->font_px, c->h, col);
                    if (c->border_side & 4) agfx_fill_rect(c->x, dy + c->h - c->font_px, c->w, c->font_px, col);
                    if (c->border_side & 8) agfx_fill_rect(c->x, dy, c->font_px, c->h, col);
                }
                break;
            case WEB_DL_SHADOW:
                agfx_fill_rrect(c->x, dy, c->w, c->h, c->r, apply_opacity(col, 80));
                break;
            case WEB_DL_TEXT: {
                const AaFont *f = pick_font(c->font_px, c->bold != 0, c->mono != 0);
                agfx_draw_textn(f, c->x, dy, g_eng->text_pool + c->text_off, c->text_len, col);
                break;
            }
            case WEB_DL_LINE:
                agfx_draw_line(c->x, dy, c->w, view_y + c->h - g_scroll, col, c->r);
                break;
            case WEB_DL_CIRCLE:
                if (c->w) agfx_fill_circle(c->x, dy, c->r, col);
                else agfx_stroke_circle(c->x, dy, c->r, col);
                break;
            default:
                break;
            }
        }
    }
    agfx_reset_clip();

    /* Vertical scrollbar */
    if (g_eng && g_eng->content_h > view_h) {
        i32 track_h = view_h - 4;
        i32 thumb_h = (track_h * view_h) / g_eng->content_h;
        if (thumb_h < 24) thumb_h = 24;
        i32 max_s = g_eng->content_h - view_h;
        i32 thumb_y = view_y + 2 + ((track_h - thumb_h) * g_scroll) / (max_s > 0 ? max_s : 1);
        agfx_fill_rrect(w - 7, thumb_y, 5, thumb_h, 2, g_th->border_light);
    }

    /* Footer */
    agfx_fill_rect(0, h - BR_FOOTER_H, w, BR_FOOTER_H, g_th->card_bg_alt);
    agfx_hline(0, h - BR_FOOTER_H, w, g_th->border_subtle);
    if (g_hover_url[0]) {
        agfx_draw_text_trunc(&g_font_ui12, 14, h - 18, w - 28, g_hover_url, g_th->info);
    } else {
        char foot[128]; usize fp = 0;
        a_append(foot, &fp, sizeof(foot), g_is_https ? "TLS 1.3  -  " : "HTTP  -  ");
        a_append(foot, &fp, sizeof(foot), "HTTP "); fp += a_fmt_i64(foot + fp, sizeof(foot) - fp, g_status);
        a_append(foot, &fp, sizeof(foot), "  -  rtt "); fp += a_fmt_u64(foot + fp, sizeof(foot) - fp, g_rtt);
        a_append(foot, &fp, sizeof(foot), "ms  -  ");
        if (g_eng) {
            fp += a_fmt_u64(foot + fp, sizeof(foot) - fp, g_eng->node_cnt);
            a_append(foot, &fp, sizeof(foot), " nodes / ");
            fp += a_fmt_u64(foot + fp, sizeof(foot) - fp, g_eng->css_rule_cnt);
            a_append(foot, &fp, sizeof(foot), " rules");
        }
        agfx_draw_text(&g_font_ui12, 14, h - 18, foot, g_th->text_muted);
    }
}

static void br_mouse(i32 x, i32 y, i32 dx, i32 dy, u32 buttons, u32 evt_type, u32 btn_code, bool pressed) {
    (void)dx; (void)dy; (void)buttons; (void)btn_code;
    if (evt_type == OLIVE_EVT_MOUSE_MOVE && g_eng && y >= BR_TOOLBAR_H && y < g_h - BR_FOOTER_H) {
        i32 doc_x = x;
        i32 doc_y = (y - BR_TOOLBAR_H) + g_scroll;
        i32 li = web_hit_test_link(g_eng, doc_x, doc_y);
        if (li >= 0) a_strcpy(g_hover_url, g_eng->links[li].href, sizeof(g_hover_url));
        else g_hover_url[0] = 0;
        i32 hn = web_hit_test_node(g_eng, doc_x, doc_y);
        if (hn != g_hover_node) {
            g_hover_node = hn;
            web_compute_styles(g_eng, g_hover_node);
            web_layout_and_paint(g_eng, br_measure_text, NULL);
        }
        return;
    }
    if (evt_type != OLIVE_EVT_MOUSE_BTN || !pressed) return;
    g_url_focus = false;

    if (y < BR_TOOLBAR_H) {
        if (apt_in(x, y, (ARect){ 8, 9, 28, 28 })) {
            if (g_hist_pos > 0) {
                g_hist[g_hist_pos].scroll = g_scroll;
                g_hist_pos--;
                navigate_internal(g_hist[g_hist_pos].url, false);
                g_scroll = g_hist[g_hist_pos].scroll;
                clamp_scroll();
            }
            return;
        }
        if (apt_in(x, y, (ARect){ 40, 9, 28, 28 })) {
            if (g_hist_pos + 1 < g_hist_len) {
                g_hist[g_hist_pos].scroll = g_scroll;
                g_hist_pos++;
                navigate_internal(g_hist[g_hist_pos].url, false);
                g_scroll = g_hist[g_hist_pos].scroll;
                clamp_scroll();
            }
            return;
        }
        if (apt_in(x, y, (ARect){ 72, 9, 28, 28 })) { navigate_internal(g_url, false); return; }
        if (apt_in(x, y, (ARect){ 104, 9, 46, 28 })) { navigate_internal("olive://home", true); return; }
        if (apt_in(x, y, (ARect){ 154, 9, 38, 28 })) { navigate_internal("olive://standards", true); return; }
        if (apt_in(x, y, (ARect){ 196, 9, 38, 28 })) { navigate_internal("olive://network", true); return; }
        if (apt_in(x, y, (ARect){ 242, 8, g_w - 308, 30 })) { g_url_focus = true; return; }
        if (apt_in(x, y, (ARect){ g_w - 58, 9, 50, 28 })) { navigate_internal(g_edit, true); return; }
        return;
    }
    if (!g_eng || y >= g_h - BR_FOOTER_H) return;
    i32 doc_x = x;
    i32 doc_y = (y - BR_TOOLBAR_H) + g_scroll;

    /* Interactive controls (<details>/<summary>, checkboxes, radios) */
    for (i32 i = (i32)g_eng->control_cnt - 1; i >= 0; i--) {
        const WebControl *ct = &g_eng->controls[i];
        if (doc_x >= ct->x && doc_x < ct->x + ct->w && doc_y >= ct->y && doc_y < ct->y + ct->h) {
            if (ct->kind == WEB_CTRL_DETAILS && web_toggle_details(g_eng, ct->node_idx)) {
                web_compute_styles(g_eng, g_hover_node);
                web_layout_and_paint(g_eng, br_measure_text, NULL);
                clamp_scroll();
                return;
            }
            if ((ct->kind == WEB_CTRL_CHECKBOX || ct->kind == WEB_CTRL_RADIO) &&
                ct->node_idx >= 0 && (u32)ct->node_idx < g_eng->node_cnt) {
                g_eng->nodes[ct->node_idx].checked = g_eng->nodes[ct->node_idx].checked ? 0 : 1;
                web_compute_styles(g_eng, g_hover_node);
                web_layout_and_paint(g_eng, br_measure_text, NULL);
                clamp_scroll();
                return;
            }
            return;
        }
    }

    i32 li = web_hit_test_link(g_eng, doc_x, doc_y);
    if (li >= 0) {
        if (g_eng->links[li].href[0] == '#') {
            navigate_internal(g_eng->links[li].href, false);
        } else {
            char target[256];
            web_resolve_url(g_eng->base_href, g_eng->links[li].href, target, sizeof(target));
            navigate_internal(target, true);
        }
    }
}

static void br_key(u32 key, u32 mods) {
    (void)mods;
    if (!g_url_focus) return;
    if (key == '\n' || key == '\r') { g_url_focus = false; navigate_internal(g_edit, true); }
    else if (key == '\b' || key == 127) { if (g_edit_len > 0) g_edit[--g_edit_len] = 0; }
    else if (key >= 0x20 && key < 0x7F && g_edit_len + 1 < sizeof(g_edit)) {
        g_edit[g_edit_len++] = (char)key;
        g_edit[g_edit_len] = 0;
    }
}

static void br_scroll(i32 dy) {
    g_scroll -= dy * 32;
    if (g_scroll < 0) g_scroll = 0;
    i32 view_h = g_h - BR_TOOLBAR_H - BR_FOOTER_H;
    i32 ch = g_eng ? g_eng->content_h : 0;
    i32 max_s = (view_h > 0 && ch > view_h) ? (ch - view_h) : 0;
    if (g_scroll > max_s) g_scroll = max_s;
}

static const AppCallbacks g_cb = {
    .init = br_init,
    .draw = br_draw,
    .on_mouse = br_mouse,
    .on_key = br_key,
    .on_scroll = br_scroll,
    .on_open_file = br_open_arg,
    .on_close = br_on_close,
};
const AppCallbacks *app_browser_cb(void) { return &g_cb; }
