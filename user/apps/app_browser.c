#include "app_sdk.h"
#include "../lib/web_engine.h"
#include "../lib/web_sec.h"
#include "../lib/web_js.h"

/* Out-of-process Olive Browser powered by:
 *   - HTML5/CSS3/CSS4 engine (user/lib/web_{html,css,layout}.c)
 *   - Pure-integer ES5/ES6+ JS engine (user/lib/web_js{,_dom}.c)
 *   - Security engine: Origin/SOP/CORS/CSP/HSTS/HTTPS-Only/Mixed-Content/Cookies/Shield (user/lib/web_sec.c)
 *   - Docked 4-tab DevTools (Elements, Console+REPL, Network, Security)
 * All large arenas (WebEngine, JsVm, WebSecurity, Image pixels, Fetch/Page buffers)
 * are allocated in dedicated VMOs so apps.elf .bss stays small. */

#define BR_HIST_MAX     16
#define BR_TOOLBAR_H    46
#define BR_FOOTER_H     24
#define BR_DEV_MIN_H    210
#define BR_REPL_HIST    16

typedef struct {
    char url[256];
    i32  scroll;
} BrHistEntry;

/* Dedicated VMO-backed arenas */
static u32          g_eng_vmo = 0;
static u64          g_eng_va = 0;
static WebEngine   *g_eng = NULL;

static u32          g_sec_vmo = 0;
static u64          g_sec_va = 0;
static WebSecurity *g_sec = NULL;

static u32          g_js_vmo = 0;
static u64          g_js_va = 0;
static JsVm        *g_js = NULL;

static u32          g_img_vmo = 0;
static u64          g_img_va = 0;

static u32          g_fetch_vmo = 0;
static u64          g_fetch_va = 0;

static u32          g_page_vmo = 0;
static u64          g_page_va = 0;
static usize        g_page_len = 0;
static bool         g_has_page = false;

/* Navigation & viewport state */
static char         g_url[256] = "olive://home";
static char         g_edit[256] = "olive://home";
static usize        g_edit_len = 12;
static bool         g_url_focus = false;
static bool         g_is_https = true;
static i32          g_status = 200;
static u32          g_rtt = 0;
static char         g_hover_url[192];
static i32          g_hover_node = WEB_NODE_NONE;
static i32          g_scroll = 0;
static i32          g_vp_w = 840;
static i32          g_vp_h = 480;
static i32          g_last_theme_dark = -1;
static u32          g_meta_refresh_hops = 0;
static bool         g_in_nav = false;
static char         g_pending_nav[256];

/* Interactive form state */
static i32          g_focus_ctrl_node = -1;

/* History */
static BrHistEntry  g_hist[BR_HIST_MAX];
static i32          g_hist_len = 0;
static i32          g_hist_pos = -1;

/* External stylesheets for relayout */
static char         g_ext_css_buf[WEB_MAX_EXT_SHEETS][8192];
static usize        g_ext_css_len[WEB_MAX_EXT_SHEETS];
static u32          g_ext_css_cnt = 0;

/* Docked DevTools state */
static bool         g_dev_open = false;
static i32          g_dev_tab = 0;     /* 0=Elements, 1=Console, 2=Network, 3=Security */
static bool         g_dev_pick = false;
static i32          g_dev_sel_node = -1;
static i32          g_dev_sel_net = -1;
static i32          g_dev_scroll = 0;
static bool         g_last_y_in_dev = false;
static bool         g_repl_focus = false;
static char         g_repl[224];
static usize        g_repl_len = 0;
static char         g_repl_hist[BR_REPL_HIST][192];
static i32          g_repl_hcnt = 0;
static i32          g_repl_hpos = -1;

/* Forward declarations */
static void navigate_internal(const char *raw_url, bool push_hist);
static void br_relayout_live(void);
static void br_relayout_full(void);

/* ==================== Built-in HTML5 + CSS3 + JS Pages ==================== */

static const char k_home_html[] =
    "<!DOCTYPE html><html><head><title>Olive Home</title><style>"
    ":root{--bg:#f8fafc;--card:#ffffff;--fg:#0f172a;--mut:#64748b;--acc:#4f46e5;--bdr:#e2e8f0;--acc2:#0ea5e9}"
    "@media (prefers-color-scheme: dark){:root{--bg:#0f172a;--card:#1e293b;--fg:#f1f5f9;--mut:#94a3b8;--acc:#818cf8;--bdr:#334155;--acc2:#38bdf8}}"
    "body{background:var(--bg);color:var(--fg);padding:20px;font-size:14px}"
    ".hero{background:linear-gradient(#1e293b,#312e81);color:#f8fafc;padding:22px 24px;border-radius:14px;margin-bottom:16px}"
    ".hero h1{margin:0 0 6px 0;font-size:28px;color:#ffffff}"
    ".hero p{margin:0;color:#cbd5e1}"
    ".grid{display:grid;grid-template-columns:repeat(auto-fit,minmax(200px,1fr));gap:12px;margin:14px 0}"
    ".card{background:var(--card);border:1px solid var(--bdr);border-radius:12px;padding:14px 16px;"
    "  .title{font-weight:700;font-size:15px;color:var(--acc);margin-bottom:4px}"
    "}"
    ".card:hover{border-color:var(--acc)}"
    ".badge{display:inline-block;background:var(--acc);color:#ffffff;padding:2px 8px;border-radius:8px;font-size:12px;font-weight:700}"
    "a{color:var(--acc2);text-decoration:underline}"
    "</style></head><body>"
    "<header class='hero'><h1>Olive Browser</h1>"
    "<p>Isolated Ring 3 HTML5, CSS3/CSS4 &amp; JavaScript engine &bull; TLS 1.3 &bull; CSP/HSTS/Tracker Shield</p></header>"
    "<main><div class='grid'>"
    "<section class='card'><div class='title'>JS &amp; Security Lab</div>"
    "<p>Live DOM mutation, Canvas 2D, interactive forms, localStorage, embedded image &amp; DevTools.</p>"
    "<a href='olive://lab'>Open olive://lab &rarr;</a></section>"
    "<section class='card'><div class='title'>Standards Showcase</div>"
    "<p>CSS Grid, Flexbox, Custom Properties, Nesting, @media, @supports, Tables &amp; Forms.</p>"
    "<a href='olive://standards'>Open olive://standards &rarr;</a></section>"
    "<section class='card'><div class='title'>Network &amp; TLS</div>"
    "<p>Inspect IPv4, Gateway, DNS, TLS 1.3 readiness, and hardware network adapters.</p>"
    "<a href='olive://network'>Open olive://network &rarr;</a></section>"
    "<section class='card'><div class='title'>Live Web Fetch</div>"
    "<p><a href='https://example.com/'>https://example.com/</a><br>"
    "<a href='http://info.cern.ch/'>http://info.cern.ch/</a><br>"
    "<a href='http://neverssl.com/'>http://neverssl.com/</a></p></section>"
    "</div>"
    "<details open><summary>Engine Architecture</summary>"
    "<p>Runs in its own CR3 address space separated from the compositor, kernel, RAMFS, and netd. "
    "Pure-integer C11 tokenizer, DOM tree, Selector Level 4 matcher, cascade resolver, "
    "sandboxed JS engine with step budgets, and gzip/deflate HTTP/1.1 client.</p>"
    "<p><span class='badge'>HTML5</span> <span class='badge'>CSS Grid</span> "
    "<span class='badge'>Flexbox</span> <span class='badge'>JS ES6+</span> "
    "<span class='badge'>DevTools</span> <span class='badge'>CSP/HSTS</span> "
    "<span class='badge'>TLS 1.3</span></p></details>"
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

/* 2x2 valid 32-bit BMP (olive/indigo checker) base64 encoded for inline image decode test */
static const char k_lab_html[] =
    "<!DOCTYPE html><html><head><title>Olive JS Lab</title><style>"
    ":root{--bg:#f8fafc;--card:#ffffff;--fg:#0f172a;--acc:#4f46e5;--bdr:#cbd5e1;--ok:#16a34a}"
    "@media (prefers-color-scheme: dark){:root{--bg:#0f172a;--card:#1e293b;--fg:#f1f5f9;--acc:#818cf8;--bdr:#334155;--ok:#4ade80}}"
    "body{background:var(--bg);color:var(--fg);padding:18px;font-size:14px}"
    ".card{background:var(--card);border:1px solid var(--bdr);border-radius:10px;padding:12px 16px;margin:10px 0}"
    ".btn{display:inline-block;background:var(--acc);color:#fff;padding:6px 12px;border-radius:6px;font-weight:700;margin-right:8px}"
    ".ok{color:var(--ok);font-weight:700}"
    "canvas{border:1px solid var(--bdr);border-radius:8px;background:#0f172a}"
    "</style></head><body>"
    "<h1>Olive JS, Canvas 2D &amp; Security Lab</h1>"
    "<p>Open <b>Dev</b> (or Ctrl+Shift+I) to inspect Elements, Console REPL, Network, and Security.</p>"
    "<div class='card'><h2>1. Live DOM &amp; Counter</h2>"
    "<p id='cnt'>Count: 0</p>"
    "<button id='inc' class='btn'>Increment</button>"
    "<button id='rst' class='btn'>Reset</button>"
    "<p id='jsok' class='ok'>JS pending...</p></div>"
    "<div class='card'><h2>2. Canvas 2D</h2>"
    "<canvas id='cv' width='320' height='90'></canvas></div>"
    "<div class='card'><h2>3. Interactive Form &amp; localStorage</h2>"
    "<form id='f' action='#saved'>"
    "<p><input id='nm' type='text' placeholder='Your name...' value=''> "
    "<input type='password' placeholder='secret' value=''> "
    "<button type='submit' class='btn'>Save</button></p></form>"
    "<p id='greet'>Not saved yet.</p></div>"
    "<div class='card'><h2>4. Inline Data Image (BMP)</h2>"
    "<img id='bmp' width='48' height='48' src='data:image/bmp;base64,"
    "Qk1GAAAAAAAAADYAAAAoAAAAAgAAAAIAAAABABgAAAAAABAAAAATCwAAEwsAAAAAAAAAAAAAaUblgbkQAAALnvUqFw8AAA==' alt='swatch'></div>"
    "<p><a href='olive://home'>&larr; Back to olive://home</a></p>"
    "<script>"
    "let count = Number(localStorage.getItem('lab_cnt') || '0');"
    "const cntEl = document.getElementById('cnt');"
    "const okEl = document.getElementById('jsok');"
    "function renderCount(){ cntEl.textContent = 'Count: ' + count; }"
    "renderCount();"
    "okEl.textContent = 'JS Engine Active! Math.sqrt(16) = ' + Math.sqrt(16);"
    "document.getElementById('inc').addEventListener('click', () => {"
    "  count++; localStorage.setItem('lab_cnt', String(count)); renderCount();"
    "  console.log('Incremented count to', count);"
    "});"
    "document.getElementById('rst').addEventListener('click', () => {"
    "  count = 0; localStorage.setItem('lab_cnt', '0'); renderCount();"
    "  console.info('Counter reset');"
    "});"
    "const nmEl = document.getElementById('nm');"
    "const gEl = document.getElementById('greet');"
    "const saved = localStorage.getItem('lab_name');"
    "if (saved) { nmEl.value = saved; gEl.textContent = 'Welcome back, ' + saved + '!'; }"
    "document.getElementById('f').addEventListener('submit', (e) => {"
    "  e.preventDefault();"
    "  const v = nmEl.value || 'Explorer';"
    "  localStorage.setItem('lab_name', v);"
    "  gEl.textContent = 'Saved locally: ' + v;"
    "  console.log('Form saved:', v);"
    "});"
    "const cv = document.getElementById('cv');"
    "const ctx = cv.getContext('2d');"
    "ctx.fillStyle = '#0f172a'; ctx.fillRect(0, 0, 320, 90);"
    "ctx.fillStyle = '#4f46e5'; ctx.fillRect(16, 18, 90, 54);"
    "ctx.fillStyle = '#10b981'; ctx.beginPath(); ctx.arc(160, 45, 26, 0, 6); ctx.fill();"
    "ctx.strokeStyle = '#f59e0b'; ctx.lineWidth = 3; ctx.beginPath(); ctx.moveTo(210, 70); ctx.lineTo(295, 20); ctx.stroke();"
    "ctx.fillStyle = '#f8fafc'; ctx.fillText('Olive Canvas 2D', 20, 42);"
    "console.log('olive://lab initialized cleanly');"
    "</script></body></html>";

/* ==================== Font Mapping & Arena Sizing ==================== */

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

static usize page_align_up(usize sz) {
    return (sz + 4095U) & ~(usize)4095U;
}

static bool alloc_vmo_arena(usize bytes, u32 *out_cap, u64 *out_va) {
    if (*out_va) return true;
    usize sz = page_align_up(bytes);
    i64 v = sys_vmo_create(sz);
    if (v <= 0) return false;
    u32 cap = (u32)v;
    u64 va = 0;
    if (sys_vmo_map(cap, 0, VMO_PROT_READ | VMO_PROT_WRITE, &va) != OLIVE_OK) {
        sys_cap_close(cap);
        return false;
    }
    *out_cap = cap;
    *out_va = va;
    return true;
}

static void free_vmo_arena(usize bytes, u32 *cap, u64 *va) {
    if (*va) { sys_vmo_unmap(*va, page_align_up(bytes)); *va = 0; }
    if (*cap) { sys_cap_close(*cap); *cap = 0; }
}

/* ==================== JS Host Callbacks ==================== */

static u64 br_host_now_ms(void *ctx) {
    (void)ctx;
    return sys_get_time_ns() / 1000000ULL;
}

static void br_host_mark_dirty(void *ctx) {
    (void)ctx;
}

static void br_host_navigate(void *ctx, const char *url) {
    (void)ctx;
    if (!url || !url[0]) return;
    if (g_in_nav) {
        a_strcpy(g_pending_nav, url, sizeof(g_pending_nav));
    } else {
        navigate_internal(url, true);
    }
}

static bool br_fetch_with_sec(const char *url, const char *method,
                              const char *body, usize body_len,
                              const char *content_type, bool is_same_site,
                              const char *req_type, OliveHttpResp **out_resp) {
    if (!g_fetch_vmo || !g_fetch_va || !url) return false;
    OliveHttpResp *r = (OliveHttpResp *)g_fetch_va;
    web_zero(r, sizeof(*r));
    a_strcpy(r->final_url, url, sizeof(r->final_url));
    a_strcpy(r->req_method, (method && method[0]) ? method : "GET", sizeof(r->req_method));
    if (g_sec) {
        web_sec_cookie_header(g_sec, url, is_same_site, r->req_cookie, sizeof(r->req_cookie));
        web_sec_compute_referer(g_sec, g_url, url, r->req_referer, sizeof(r->req_referer));
        if (g_sec->current_origin.valid) {
            web_sec_origin_str(&g_sec->current_origin, r->req_origin, sizeof(r->req_origin));
        }
    }
    if (content_type && content_type[0]) {
        a_strcpy(r->req_content_type, content_type, sizeof(r->req_content_type));
    }
    if (body && body_len > 0) {
        usize take = body_len < 16384U ? body_len : 16384U;
        a_memcpy((void *)(g_fetch_va + OLIVE_HTTP_BODY_OFF), body, take);
        r->req_body_len = (u32)take;
    }

    u64 t0 = sys_get_time_ns() / 1000000ULL;
    bool ok = rpc_net_fetch_ex_vmo(g_fetch_vmo, r);
    u32 rtt = (u32)((sys_get_time_ns() / 1000000ULL) - t0);
    bool is_https = (u_strncmp(url, "https://", 8) == 0);
    if (!ok || r->error_msg[0]) {
        if (g_sec) {
            web_sec_netlog_add(g_sec, r->req_method, req_type, url, r->status_code, 0, 0, rtt,
                               0, 0, false, is_https, r->error_msg[0] ? r->error_msg : "fetch-failed",
                               "", "");
        }
        *out_resp = r;
        return false;
    }
    if (g_sec) {
        const char *eff_url = r->final_url[0] ? r->final_url : url;
        web_sec_cookie_apply_multi(g_sec, eff_url, r->resp_set_cookie);
        if (r->resp_hsts[0] && r->is_https) {
            WebOrigin o;
            if (web_sec_parse_origin(eff_url, &o)) web_sec_hsts_record(g_sec, o.host, r->resp_hsts);
        }
        web_sec_netlog_add(g_sec, r->req_method, req_type, eff_url, r->status_code,
                           r->raw_bytes ? r->raw_bytes : r->body_len, r->body_len,
                           r->rtt_ms ? r->rtt_ms : rtt, r->tls_cipher, r->resp_flags,
                           false, r->is_https != 0, "", r->content_type, r->tls_cert_cn);
    }
    *out_resp = r;
    return true;
}

static bool br_host_fetch(void *ctx, const char *url, const char *method,
                          const char *body, usize body_len, const char *content_type,
                          i32 *out_status, char *out_body, usize out_cap,
                          usize *out_len, char *out_acao, usize acao_cap) {
    (void)ctx;
    OliveHttpResp *r = NULL;
    bool ok = br_fetch_with_sec(url, method, body, body_len, content_type, false, "fetch", &r);
    if (out_status) *out_status = r ? r->status_code : 0;
    if (out_acao && acao_cap > 0) {
        a_strcpy(out_acao, (r && r->resp_cors_origin[0]) ? r->resp_cors_origin : "", acao_cap);
    }
    if (!ok || !r) {
        if (out_len) *out_len = 0;
        return false;
    }
    usize take = r->body_len < out_cap ? r->body_len : out_cap;
    if (out_body && take > 0) a_memcpy(out_body, (const void *)(g_fetch_va + OLIVE_HTTP_BODY_OFF), take);
    if (out_body && out_cap > 0) out_body[take] = 0;
    if (out_len) *out_len = take;
    return true;
}

static bool br_ext_js_loader(void *ctx, const char *src, char *out, usize cap, usize *out_len) {
    (void)ctx;
    if (u_strncmp(src, "http://", 7) != 0 && u_strncmp(src, "https://", 8) != 0) return false;
    OliveHttpResp *r = NULL;
    if (!br_fetch_with_sec(src, "GET", NULL, 0, NULL, true, "script", &r) || !r) return false;
    if (r->status_code != 200 || r->body_len == 0) return false;
    usize take = r->body_len < cap ? r->body_len : cap;
    a_memcpy(out, (const void *)(g_fetch_va + OLIVE_HTTP_BODY_OFF), take);
    *out_len = take;
    return true;
}

static i64 br_host_clip_read(void *ctx, char *out, usize cap) {
    (void)ctx;
    u32 flags = 0U, seq = 0U;
    i64 n = rpc_clip_get(out, cap, NULL, 0, &flags, &seq);
    if (n >= 0 && (flags & OLIVE_CLIP_FLAG_SENSITIVE)) {
        clip_scrub_mem(out, (usize)n);
        if (g_sec) web_sec_console_add(g_sec, WEB_CON_WARN, "Blocked JS read of sensitive clipboard entry");
        return OLIVE_ERR_ACCESS;
    }
    return n;
}

static bool br_host_clip_write(void *ctx, const char *data, usize len) {
    (void)ctx;
    return rpc_clip_set(data, len, "text/plain", 0U) == OLIVE_OK;
}

static const JsHostCallbacks k_js_host = {
    .fetch_fn = br_host_fetch,
    .navigate_fn = br_host_navigate,
    .now_ms_fn = br_host_now_ms,
    .mark_dirty_fn = br_host_mark_dirty,
    .clip_read_fn = br_host_clip_read,
    .clip_write_fn = br_host_clip_write,
    .ctx = NULL,
};

static bool ensure_arenas(void) {
    if (!alloc_vmo_arena(sizeof(WebEngine), &g_eng_vmo, &g_eng_va)) return false;
    g_eng = (WebEngine *)g_eng_va;
    if (!alloc_vmo_arena(sizeof(WebSecurity), &g_sec_vmo, &g_sec_va)) return false;
    if (!g_sec) {
        g_sec = (WebSecurity *)g_sec_va;
        web_sec_init(g_sec);
    }
    if (!alloc_vmo_arena(WEB_IMG_PX_POOL_CAP, &g_img_vmo, &g_img_va)) return false;
    g_eng->image_pixels = (u32 *)g_img_va;
    g_eng->image_px_cap = (u32)(WEB_IMG_PX_POOL_CAP / sizeof(u32));
    if (!alloc_vmo_arena(sizeof(JsVm), &g_js_vmo, &g_js_va)) return false;
    if (!g_js) {
        g_js = (JsVm *)g_js_va;
        js_vm_init(g_js, g_eng, g_sec, &k_js_host);
    }
    if (!alloc_vmo_arena(OLIVE_HTTP_VMO_SIZE, &g_fetch_vmo, &g_fetch_va)) return false;
    if (!alloc_vmo_arena(OLIVE_HTTP_VMO_SIZE, &g_page_vmo, &g_page_va)) return false;
    return true;
}

/* ==================== Layout Geometry Helpers ==================== */

static i32 br_dev_h(i32 h) {
    if (!g_dev_open) return 0;
    i32 dh = h * 2 / 5;
    if (dh < BR_DEV_MIN_H) dh = BR_DEV_MIN_H;
    if (dh > h - BR_TOOLBAR_H - BR_FOOTER_H - 90) dh = h - BR_TOOLBAR_H - BR_FOOTER_H - 90;
    return dh > 80 ? dh : 0;
}

static i32 br_view_h(i32 h) {
    i32 vh = h - BR_TOOLBAR_H - BR_FOOTER_H - br_dev_h(h);
    return vh > 20 ? vh : 20;
}

static void clamp_scroll(void) {
    if (g_scroll < 0) g_scroll = 0;
    i32 view_h = br_view_h(g_h);
    i32 ch = g_eng ? g_eng->content_h : 0;
    i32 max_s = (view_h > 0 && ch > view_h) ? (ch - view_h) : 0;
    if (g_scroll > max_s) g_scroll = max_s;
}

static void sync_subtitle(void) {
    if (g_eng && g_eng->title[0]) {
        char sub[24];
        a_strcpy(sub, g_eng->title, sizeof(sub));
        app_send_action(ACT_SET_SUBTITLE, 0, sub);
    }
}

static void br_relayout_live(void) {
    if (!g_eng || !g_has_page) return;
    g_eng->vp_w = g_vp_w;
    g_eng->vp_h = g_vp_h;
    g_eng->dark_mode = !g_th->is_light;
    web_compute_styles(g_eng, g_hover_node);
    web_layout_and_paint(g_eng, br_measure_text, NULL);
    clamp_scroll();
    sync_subtitle();
}

static void br_relayout_full(void) {
    if (!g_eng || !g_has_page) return;
    bool dark = !g_th->is_light;
    g_eng->image_pixels = (u32 *)g_img_va;
    g_eng->image_px_cap = (u32)(WEB_IMG_PX_POOL_CAP / sizeof(u32));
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
    sync_subtitle();
}

static void load_page_images(bool fetch_remote) {
    if (!g_eng || !g_eng->image_pixels) return;
    for (u32 i = 0; i < g_eng->node_cnt && g_eng->image_cnt < WEB_MAX_IMAGES; i++) {
        if (g_eng->nodes[i].tag != WEB_TAG_IMG) continue;
        usize slen = 0;
        const char *src = web_node_attr(g_eng, (i32)i, "src", &slen);
        if (!src || slen == 0) continue;
        char sbuf[256];
        usize take = slen < sizeof(sbuf) - 1U ? slen : sizeof(sbuf) - 1U;
        a_memcpy(sbuf, src, take);
        sbuf[take] = 0;
        if (u_strncmp(sbuf, "data:image/", 11) == 0) {
            if (!g_sec || web_csp_allow(g_sec, WEB_CSP_IMG, sbuf, false, false)) {
                web_img_decode(g_eng, sbuf, (const u8 *)src, slen);
            }
            continue;
        }
        if (!fetch_remote) continue;
        char abs_url[256];
        web_resolve_url(g_eng->base_href, sbuf, abs_url, sizeof(abs_url));
        if (web_img_find(g_eng, abs_url) >= 0) continue;
        if (u_strncmp(abs_url, "http://", 7) != 0 && u_strncmp(abs_url, "https://", 8) != 0) continue;
        if (g_sec) {
            char upg[256];
            if (web_sec_upgrade_url(g_sec, abs_url, upg, sizeof(upg))) a_strcpy(abs_url, upg, sizeof(abs_url));
            if (web_sec_is_tracker(g_sec, abs_url)) {
                g_sec->blocked_trackers++;
                web_sec_netlog_add(g_sec, "GET", "img", abs_url, 0, 0, 0, 0, 0, 0, true, false,
                                   "tracker-shield", "", "");
                continue;
            }
            if (!web_sec_check_mixed_content(g_sec, abs_url, false)) {
                web_sec_netlog_add(g_sec, "GET", "img", abs_url, 0, 0, 0, 0, 0, 0, true, false,
                                   "mixed-content", "", "");
                continue;
            }
            if (!web_csp_allow(g_sec, WEB_CSP_IMG, abs_url, false, false)) {
                web_sec_netlog_add(g_sec, "GET", "img", abs_url, 0, 0, 0, 0, 0, 0, true, false,
                                   "csp-img-src", "", "");
                continue;
            }
        }
        OliveHttpResp *r = NULL;
        if (br_fetch_with_sec(abs_url, "GET", NULL, 0, NULL, true, "img", &r) && r &&
            r->status_code == 200 && r->body_len > 0) {
            web_img_decode(g_eng, abs_url, (const u8 *)(g_fetch_va + OLIVE_HTTP_BODY_OFF), r->body_len);
        }
    }
}

static void set_page_html(const char *html, usize len, bool fetch_subres, bool run_js) {
    if (!ensure_arenas()) return;
    if (len > OLIVE_HTTP_MAX_BODY) len = OLIVE_HTTP_MAX_BODY;
    a_memcpy((void *)g_page_va, html, len);
    ((char *)g_page_va)[len] = 0;
    g_page_len = len;
    g_has_page = true;
    g_ext_css_cnt = 0;
    g_hover_node = WEB_NODE_NONE;
    g_hover_url[0] = 0;
    g_focus_ctrl_node = -1;
    g_dev_sel_node = -1;
    g_vp_w = g_w > 120 ? (g_w - 10) : 820;
    g_vp_h = br_view_h(g_h);
    br_relayout_full();

    /* Apply <meta http-equiv="Content-Security-Policy"> */
    if (g_sec && g_eng->meta_csp[0]) {
        web_csp_parse(&g_sec->active_csp, g_eng->meta_csp);
    }

    if (fetch_subres && g_eng->ext_sheet_cnt > 0 && g_fetch_vmo) {
        u32 n = g_eng->ext_sheet_cnt;
        if (n > WEB_MAX_EXT_SHEETS) n = WEB_MAX_EXT_SHEETS;
        for (u32 i = 0; i < n; i++) {
            char abs_url[256];
            web_resolve_url(g_eng->base_href, g_eng->ext_sheets[i], abs_url, sizeof(abs_url));
            if (u_strncmp(abs_url, "http://", 7) != 0 && u_strncmp(abs_url, "https://", 8) != 0) continue;
            if (g_sec) {
                char upg[256];
                if (web_sec_upgrade_url(g_sec, abs_url, upg, sizeof(upg))) a_strcpy(abs_url, upg, sizeof(abs_url));
                if (web_sec_is_tracker(g_sec, abs_url)) {
                    g_sec->blocked_trackers++;
                    web_sec_netlog_add(g_sec, "GET", "css", abs_url, 0, 0, 0, 0, 0, 0, true, false,
                                       "tracker-shield", "", "");
                    continue;
                }
                if (!web_sec_check_mixed_content(g_sec, abs_url, true)) {
                    web_sec_netlog_add(g_sec, "GET", "css", abs_url, 0, 0, 0, 0, 0, 0, true, false,
                                       "mixed-content", "", "");
                    continue;
                }
                if (!web_csp_allow(g_sec, WEB_CSP_STYLE, abs_url, false, false)) {
                    web_sec_netlog_add(g_sec, "GET", "css", abs_url, 0, 0, 0, 0, 0, 0, true, false,
                                       "csp-style-src", "", "");
                    continue;
                }
            }
            OliveHttpResp *r = NULL;
            if (br_fetch_with_sec(abs_url, "GET", NULL, 0, NULL, true, "css", &r) && r &&
                r->status_code == 200 && r->body_len > 0) {
                usize take = r->body_len < sizeof(g_ext_css_buf[0]) - 1U ? r->body_len : sizeof(g_ext_css_buf[0]) - 1U;
                a_memcpy(g_ext_css_buf[g_ext_css_cnt], (const void *)(g_fetch_va + OLIVE_HTTP_BODY_OFF), take);
                g_ext_css_buf[g_ext_css_cnt][take] = 0;
                g_ext_css_len[g_ext_css_cnt] = take;
                g_ext_css_cnt++;
            }
        }
        if (g_ext_css_cnt > 0) br_relayout_full();
    }

    load_page_images(fetch_subres);
    if (g_eng->image_cnt > 0) br_relayout_live();

    if (g_js) {
        js_vm_reset(g_js);
        if (run_js) {
            g_js->dom_dirty = false;
            js_vm_run_page_scripts(g_js, fetch_subres ? br_ext_js_loader : NULL, NULL);
            if (g_js->dom_dirty) {
                g_js->dom_dirty = false;
                br_relayout_live();
            }
        }
        app_set_tick(js_vm_has_timers(g_js) ? 50 : 0);
    }

    if (g_eng->meta_refresh[0] && g_meta_refresh_hops < 1U && run_js) {
        g_meta_refresh_hops++;
        char next_u[256];
        web_resolve_url(g_eng->base_href, g_eng->meta_refresh, next_u, sizeof(next_u));
        if (web_sec_url_safe_nav(next_u)) a_strcpy(g_pending_nav, next_u, sizeof(g_pending_nav));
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
    set_page_html(html, p, false, false);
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
    } else if (!web_sec_url_safe_nav(raw_url)) {
        if (g_sec) web_sec_console_add(g_sec, WEB_CON_CSP, "Blocked unsafe navigation scheme");
        g_is_https = false; g_status = 0;
        static const char k_blk[] = "<!DOCTYPE html><html><head><title>Blocked</title></head>"
            "<body style='padding:24px'><h1>Navigation Blocked</h1>"
            "<p>Unsafe URL scheme blocked by Olive Browser security policy.</p>"
            "<p><a href='olive://home'>&larr; Home</a></p></body></html>";
        set_page_html(k_blk, sizeof(k_blk) - 1, false, false);
        return;
    } else if (u_strncmp(raw_url, "olive://", 8) == 0 || u_strncmp(raw_url, "file://", 7) == 0 ||
               u_strncmp(raw_url, "http://", 7) == 0 || u_strncmp(raw_url, "https://", 8) == 0) {
        a_strcpy(url, raw_url, sizeof(url));
    } else {
        a_strcpy(url, "https://", sizeof(url));
        usize ul = u_strlen(url);
        a_strcpy(url + ul, raw_url, sizeof(url) - ul);
    }

    /* HSTS / HTTPS-Only upgrade */
    if (g_sec) {
        char upg[256];
        if (web_sec_upgrade_url(g_sec, url, upg, sizeof(upg))) a_strcpy(url, upg, sizeof(url));
    }

    /* Same-page #fragment navigation */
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

    g_in_nav = true;
    g_pending_nav[0] = 0;
    g_meta_refresh_hops = 0;
    a_strcpy(g_url, url, sizeof(g_url));
    a_strcpy(g_edit, url, sizeof(g_edit));
    g_edit_len = u_strlen(g_edit);
    g_scroll = 0;
    if (push_hist) hist_push(url);
    if (g_sec) {
        web_sec_reset_page(g_sec, url);
        web_sec_netlog_clear(g_sec);
    }

    if (u_strcmp(url, "olive://home") == 0) {
        g_is_https = true; g_status = 200; g_rtt = 0;
        if (g_sec) a_strcpy(g_sec->current_cert_cn, "Olive Internal", sizeof(g_sec->current_cert_cn));
        set_page_html(k_home_html, sizeof(k_home_html) - 1, false, true);
    } else if (u_strcmp(url, "olive://standards") == 0) {
        g_is_https = true; g_status = 200; g_rtt = 0;
        if (g_sec) a_strcpy(g_sec->current_cert_cn, "Olive Internal", sizeof(g_sec->current_cert_cn));
        set_page_html(k_standards_html, sizeof(k_standards_html) - 1, false, true);
    } else if (u_strcmp(url, "olive://lab") == 0) {
        g_is_https = true; g_status = 200; g_rtt = 0;
        if (g_sec) a_strcpy(g_sec->current_cert_cn, "Olive Internal", sizeof(g_sec->current_cert_cn));
        set_page_html(k_lab_html, sizeof(k_lab_html) - 1, false, true);
    } else if (u_strcmp(url, "olive://network") == 0) {
        g_is_https = true; g_status = 200; g_rtt = 0;
        load_network_html();
    } else if (u_strncmp(url, "file:///", 8) == 0) {
        char fbuf[8192];
        i64 got = rpc_fs_read(url + 8, fbuf, sizeof(fbuf));
        if (got > 0) {
            g_is_https = true; g_status = 200; g_rtt = 0;
            set_page_html(fbuf, (usize)got, false, true);
        } else {
            g_is_https = false; g_status = 404; g_rtt = 0;
            static const char k_404[] = "<!DOCTYPE html><html><head><title>Not Found</title></head>"
                "<body><h1>404 Local File Not Found</h1><p><a href='olive://home'>Home</a></p></body></html>";
            set_page_html(k_404, sizeof(k_404) - 1, false, false);
        }
    } else {
        g_is_https = (u_strncmp(url, "https://", 8) == 0);
        g_status = 0; g_rtt = 0;
        {
            char lhtml[512]; usize lp = 0;
            a_append(lhtml, &lp, sizeof(lhtml), "<!DOCTYPE html><html><head><title>Loading...</title></head><body style='padding:28px'><h1>Loading...</h1><p>");
            a_append(lhtml, &lp, sizeof(lhtml), url);
            a_append(lhtml, &lp, sizeof(lhtml), "</p></body></html>");
            set_page_html(lhtml, lp, false, false);
            app_flush_frame();
        }
        OliveHttpResp *resp = NULL;
        if (!br_fetch_with_sec(url, "GET", NULL, 0, NULL, true, "doc", &resp) || !resp) {
            g_is_https = false; g_status = 0;
            char ehtml[768]; usize ep = 0;
            a_append(ehtml, &ep, sizeof(ehtml), "<!DOCTYPE html><html><head><title>Error</title></head><body style='padding:24px'><h1>Unable to Load Page</h1><p>");
            a_append(ehtml, &ep, sizeof(ehtml), (resp && resp->error_msg[0]) ? resp->error_msg : "Network fetch failed");
            a_append(ehtml, &ep, sizeof(ehtml), "</p><p><a href='olive://home'>&larr; Back to olive://home</a></p></body></html>");
            set_page_html(ehtml, ep, false, false);
        } else {
            if (resp->final_url[0]) {
                a_strcpy(g_url, resp->final_url, sizeof(g_url));
                a_strcpy(g_edit, resp->final_url, sizeof(g_edit));
                g_edit_len = u_strlen(g_edit);
                if (g_sec) web_sec_reset_page(g_sec, g_url);
            }
            if (g_sec) {
                if (resp->resp_csp[0]) web_csp_parse(&g_sec->active_csp, resp->resp_csp);
                a_strcpy(g_sec->current_xfo, resp->resp_xfo, sizeof(g_sec->current_xfo));
                a_strcpy(g_sec->current_ref_policy, resp->resp_referrer_policy, sizeof(g_sec->current_ref_policy));
                g_sec->current_nosniff = (resp->resp_flags & OLIVE_HTTP_FLAG_NOSNIFF) != 0;
                g_sec->current_tls_cipher = resp->tls_cipher;
                a_strcpy(g_sec->current_cert_cn, resp->tls_cert_cn, sizeof(g_sec->current_cert_cn));
            }
            g_is_https = resp->is_https != 0;
            g_status = resp->status_code;
            g_rtt = resp->rtt_ms;
            set_page_html((const char *)(g_fetch_va + OLIVE_HTTP_BODY_OFF), resp->body_len, true, true);
        }
    }

    g_in_nav = false;
    if (g_pending_nav[0]) {
        char next_url[256];
        a_strcpy(next_url, g_pending_nav, sizeof(next_url));
        g_pending_nav[0] = 0;
        navigate_internal(next_url, true);
    }
}

/* ==================== Form Submission Helper ==================== */

static void url_encode_append(char *dst, usize *pos, usize cap, const char *s) {
    static const char hx[] = "0123456789ABCDEF";
    for (usize i = 0; s[i] && *pos + 4U < cap; i++) {
        u8 c = (u8)s[i];
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~') {
            dst[(*pos)++] = (char)c;
        } else if (c == ' ') {
            dst[(*pos)++] = '+';
        } else {
            dst[(*pos)++] = '%';
            dst[(*pos)++] = hx[(c >> 4) & 0xFU];
            dst[(*pos)++] = hx[c & 0xFU];
        }
    }
    dst[*pos] = 0;
}

static void submit_form(i32 form_node) {
    if (!g_eng || form_node < 0 || (u32)form_node >= g_eng->node_cnt) return;
    if (g_js && js_vm_dispatch_event(g_js, form_node, "submit", 0)) {
        if (g_js->dom_dirty) { g_js->dom_dirty = false; br_relayout_live(); }
        return; /* preventDefault() */
    }
    if (g_js && g_js->dom_dirty) { g_js->dom_dirty = false; br_relayout_live(); }

    usize alen = 0, mlen = 0;
    const char *act = web_node_attr(g_eng, form_node, "action", &alen);
    const char *mth = web_node_attr(g_eng, form_node, "method", &mlen);
    char action_url[256], method[8];
    a_strcpy(method, "GET", sizeof(method));
    if (mth && mlen > 0 && web_slice_eq_ci(mth, mlen, "post")) a_strcpy(method, "POST", sizeof(method));
    if (act && alen > 0) {
        char raw[192];
        usize take = alen < sizeof(raw) - 1U ? alen : sizeof(raw) - 1U;
        a_memcpy(raw, act, take); raw[take] = 0;
        if (raw[0] == '#') return;
        web_resolve_url(g_eng->base_href, raw, action_url, sizeof(action_url));
    } else {
        a_strcpy(action_url, g_url, sizeof(action_url));
    }
    if (!web_sec_url_safe_nav(action_url)) return;

    char qs[1024];
    usize qp = 0;
    qs[0] = 0;
    for (u32 i = 0; i < g_eng->control_cnt; i++) {
        const WebControl *ct = &g_eng->controls[i];
        if (ct->form_node != form_node || !ct->name[0]) continue;
        if (ct->kind == WEB_CTRL_CHECKBOX || ct->kind == WEB_CTRL_RADIO) {
            if (!g_eng->nodes[ct->node_idx].checked) continue;
        }
        if (qp > 0) a_append(qs, &qp, sizeof(qs), "&");
        url_encode_append(qs, &qp, sizeof(qs), ct->name);
        a_append(qs, &qp, sizeof(qs), "=");
        usize vl = 0;
        const char *vv = web_node_attr(g_eng, ct->node_idx, "value", &vl);
        if (vv && vl > 0) {
            char vbuf[160];
            usize take = vl < sizeof(vbuf) - 1U ? vl : sizeof(vbuf) - 1U;
            a_memcpy(vbuf, vv, take); vbuf[take] = 0;
            url_encode_append(qs, &qp, sizeof(qs), vbuf);
        } else if (ct->value[0]) {
            url_encode_append(qs, &qp, sizeof(qs), ct->value);
        }
    }

    if (u_strcmp(method, "POST") == 0) {
        if (g_sec) {
            char upg[256];
            if (web_sec_upgrade_url(g_sec, action_url, upg, sizeof(upg))) a_strcpy(action_url, upg, sizeof(action_url));
        }
        OliveHttpResp *resp = NULL;
        if (br_fetch_with_sec(action_url, "POST", qs, qp, "application/x-www-form-urlencoded",
                              true, "doc", &resp) && resp) {
            g_is_https = resp->is_https != 0;
            g_status = resp->status_code;
            g_rtt = resp->rtt_ms;
            set_page_html((const char *)(g_fetch_va + OLIVE_HTTP_BODY_OFF), resp->body_len, true, true);
        }
    } else {
        char full[256];
        usize fp = 0;
        a_append(full, &fp, sizeof(full), action_url);
        if (qp > 0) {
            a_append(full, &fp, sizeof(full), "?");
            a_append(full, &fp, sizeof(full), qs);
        }
        navigate_internal(full, true);
    }
}

/* ==================== Self-Test ==================== */

static void run_selftest(void) {
    if (!ensure_arenas()) { u_print("[BROWSER] HTML5/CSS3/JS/Security engine selftest FAIL (VMO)\n"); return; }
    navigate_internal("olive://lab", false);
    bool dom_ok = (g_eng->node_cnt > 20 && g_eng->css_rule_cnt > 20 && g_eng->dl_cnt > 20 && g_eng->content_h > 100);
    bool js_ok = false, img_ok = (g_eng->image_cnt >= 1), cv_ok = (g_eng->canvas_cmd_cnt >= 3);
    if (g_js) {
        JsVal v = js_vm_eval(g_js, "document.getElementById('jsok').textContent", 43, "selftest");
        char buf[96]; js_val_to_cstr(g_js, v, buf, sizeof(buf));
        js_ok = (u_strncmp(buf, "JS Engine Active!", 17) == 0);
    }
    bool sec_ok = !web_sec_url_safe_nav("javascript:alert(1)") && web_sec_url_safe_nav("https://example.com/");
    if (dom_ok && js_ok && img_ok && cv_ok && sec_ok) {
        char msg[192]; usize p = 0;
        a_append(msg, &p, sizeof(msg), "[BROWSER] HTML5/CSS3/JS/Security engine selftest PASS (nodes=");
        p += a_fmt_u64(msg + p, sizeof(msg) - p, g_eng->node_cnt);
        a_append(msg, &p, sizeof(msg), " rules=");
        p += a_fmt_u64(msg + p, sizeof(msg) - p, g_eng->css_rule_cnt);
        a_append(msg, &p, sizeof(msg), " dl=");
        p += a_fmt_u64(msg + p, sizeof(msg) - p, g_eng->dl_cnt);
        a_append(msg, &p, sizeof(msg), " img=");
        p += a_fmt_u64(msg + p, sizeof(msg) - p, g_eng->image_cnt);
        a_append(msg, &p, sizeof(msg), " cv=");
        p += a_fmt_u64(msg + p, sizeof(msg) - p, g_eng->canvas_cmd_cnt);
        a_append(msg, &p, sizeof(msg), " h=");
        p += a_fmt_i64(msg + p, sizeof(msg) - p, g_eng->content_h);
        a_append(msg, &p, sizeof(msg), ")\n");
        u_print(msg);
    } else {
        u_print("[BROWSER] HTML5/CSS3/JS/Security engine selftest FAIL\n");
    }
}

/* ==================== DevTools Renderer ==================== */

static void draw_devtools(i32 w, i32 h, i32 dy, i32 dh) {
    (void)h;
    agfx_fill_rect(0, dy, w, dh, g_th->term_bg);
    agfx_hline(0, dy, w, g_th->accent);

    /* Tab bar */
    agfx_fill_rect(0, dy + 1, w, 28, g_th->card_bg_alt);
    agfx_hline(0, dy + 29, w, g_th->border_subtle);
    static const char *k_tabs[4] = { "Elements", "Console", "Network", "Security" };
    for (int i = 0; i < 4; i++) {
        ARect tr = { 6 + i * 86, dy + 3, 82, 24 };
        aui_button(tr, k_tabs[i], g_dev_tab == i, false);
    }
    if (g_dev_tab == 0) {
        aui_button((ARect){ 360, dy + 3, 56, 24 }, "Pick", g_dev_pick, false);
    } else if (g_dev_tab == 1) {
        aui_button((ARect){ 360, dy + 3, 56, 24 }, "Clear", false, false);
    }
    aui_button((ARect){ w - 34, dy + 3, 26, 24 }, "X", false, false);

    i32 by = dy + 32;
    i32 bh = dh - 34;
    if (bh < 20) return;

    if (g_dev_tab == 0 && g_eng) {
        /* Elements: left DOM tree, right inspector */
        i32 split = w * 3 / 5;
        agfx_set_clip((ARect){ 4, by, split - 8, bh });
        i32 y = by + 4 - g_dev_scroll;
        for (u32 i = 0; i < g_eng->node_cnt && i < 160U; i++) {
            const WebNode *n = &g_eng->nodes[i];
            if (n->tag == WEB_TAG_TEXT || n->tag == WEB_TAG_DOCUMENT) continue;
            if (y > by + bh) break;
            if (y + 16 >= by) {
                i32 depth = 0;
                i32 p = n->parent;
                u32 g = 0;
                while (p > 0 && (u32)p < g_eng->node_cnt && g++ < 24U) { depth++; p = g_eng->nodes[p].parent; }
                if (depth > 10) depth = 10;
                if ((i32)i == g_dev_sel_node) agfx_fill_rect(4, y, split - 10, 16, g_th->accent_soft);
                char line[128]; usize lp = 0;
                a_append(line, &lp, sizeof(line), "<");
                a_append(line, &lp, sizeof(line), web_tag_name(n->tag));
                usize al = 0;
                const char *id = web_node_attr(g_eng, (i32)i, "id", &al);
                if (id && al > 0) {
                    a_append(line, &lp, sizeof(line), "#");
                    usize take = al < 24 ? al : 24;
                    if (lp + take < sizeof(line) - 1) { a_memcpy(line + lp, id, take); lp += take; line[lp] = 0; }
                }
                const char *cl = web_node_attr(g_eng, (i32)i, "class", &al);
                if (cl && al > 0) {
                    a_append(line, &lp, sizeof(line), ".");
                    usize take = al < 28 ? al : 28;
                    if (lp + take < sizeof(line) - 1) { a_memcpy(line + lp, cl, take); lp += take; line[lp] = 0; }
                }
                a_append(line, &lp, sizeof(line), ">");
                agfx_draw_text_trunc(&g_font_mono13, 10 + depth * 12, y + 1, split - 20 - depth * 12,
                                     line, (i32)i == g_dev_sel_node ? g_th->text_primary : g_th->info);
            }
            y += 16;
        }
        agfx_reset_clip();
        agfx_vline(split, by, bh, g_th->border_subtle);
        /* Right panel: computed style + attrs */
        i32 rx = split + 10;
        i32 rw = w - split - 18;
        if (g_dev_sel_node >= 0 && (u32)g_dev_sel_node < g_eng->node_cnt) {
            const WebNode *sn = &g_eng->nodes[g_dev_sel_node];
            const WebStyle *st = &g_eng->styles[g_dev_sel_node];
            char hdr[96]; usize hp = 0;
            a_append(hdr, &hp, sizeof(hdr), "Node #"); hp += a_fmt_i64(hdr + hp, sizeof(hdr) - hp, g_dev_sel_node);
            a_append(hdr, &hp, sizeof(hdr), " <"); a_append(hdr, &hp, sizeof(hdr), web_tag_name(sn->tag));
            a_append(hdr, &hp, sizeof(hdr), ">");
            agfx_draw_text_trunc(&g_font_ui14, rx, by + 4, rw, hdr, g_th->accent);
            char stline[128]; usize sp = 0;
            a_append(stline, &sp, sizeof(stline), "font: "); sp += a_fmt_i64(stline + sp, sizeof(stline) - sp, st->font_size);
            a_append(stline, &sp, sizeof(stline), "px  pad: "); sp += a_fmt_i64(stline + sp, sizeof(stline) - sp, st->padding[0]);
            a_append(stline, &sp, sizeof(stline), "  mar: "); sp += a_fmt_i64(stline + sp, sizeof(stline) - sp, st->margin[0]);
            agfx_draw_text_trunc(&g_font_mono13, rx, by + 26, rw, stline, g_th->text_primary);
            if (sn->box_idx >= 0 && (u32)sn->box_idx < g_eng->box_cnt) {
                const WebBox *bx = &g_eng->boxes[sn->box_idx];
                char bl[96]; usize bp = 0;
                a_append(bl, &bp, sizeof(bl), "box: "); bp += a_fmt_i64(bl + bp, sizeof(bl) - bp, bx->w);
                a_append(bl, &bp, sizeof(bl), "x"); bp += a_fmt_i64(bl + bp, sizeof(bl) - bp, bx->h);
                a_append(bl, &bp, sizeof(bl), " @ "); bp += a_fmt_i64(bl + bp, sizeof(bl) - bp, bx->x);
                a_append(bl, &bp, sizeof(bl), ","); bp += a_fmt_i64(bl + bp, sizeof(bl) - bp, bx->y);
                agfx_draw_text_trunc(&g_font_mono13, rx, by + 44, rw, bl, g_th->text_muted);
            }
            i32 ay = by + 68;
            i16 ai = sn->first_attr;
            u32 ag = 0;
            while (ai >= 0 && (u32)ai < g_eng->attr_cnt && ay + 16 < by + bh && ag++ < 12U) {
                const WebAttr *at = &g_eng->attrs[ai];
                char aln[160]; usize ap = 0;
                usize nl = at->name_len < 32 ? at->name_len : 32;
                usize vl = at->val_len < 96 ? at->val_len : 96;
                a_memcpy(aln + ap, g_eng->text_pool + at->name_off, nl); ap += nl; aln[ap] = 0;
                a_append(aln, &ap, sizeof(aln), "=\"");
                a_memcpy(aln + ap, g_eng->text_pool + at->val_off, vl); ap += vl; aln[ap] = 0;
                a_append(aln, &ap, sizeof(aln), "\"");
                agfx_draw_text_trunc(&g_font_mono13, rx, ay, rw, aln, g_th->ok);
                ay += 16;
                ai = at->next_attr;
            }
        } else {
            agfx_draw_text(&g_font_ui12, rx, by + 8, "Click a node or press Pick to inspect.", g_th->text_muted);
        }
    } else if (g_dev_tab == 1 && g_sec) {
        /* Console + REPL */
        i32 list_h = bh - 30;
        agfx_set_clip((ARect){ 4, by, w - 8, list_h });
        i32 line_h = 16;
        i32 max_vis = list_h / line_h;
        u32 start = (g_sec->console_cnt > (u32)max_vis) ? (g_sec->console_cnt - (u32)max_vis) : 0;
        i32 y = by + 4;
        for (u32 i = start; i < g_sec->console_cnt; i++) {
            const WebConsoleMsg *m = &g_sec->console[i];
            u32 col = g_th->text_primary;
            const char *pfx = "log ";
            if (m->level == WEB_CON_INFO) { col = g_th->info; pfx = "inf "; }
            else if (m->level == WEB_CON_WARN) { col = g_th->warn; pfx = "wrn "; }
            else if (m->level == WEB_CON_ERROR) { col = g_th->danger; pfx = "err "; }
            else if (m->level == WEB_CON_CSP) { col = g_th->danger; pfx = "csp "; }
            else if (m->level == WEB_CON_RET) { col = g_th->ok; pfx = " <- "; }
            agfx_draw_text(&g_font_mono13, 8, y, pfx, col);
            agfx_draw_text_trunc(&g_font_mono13, 42, y, w - 54, m->text, col);
            y += line_h;
        }
        agfx_reset_clip();
        /* REPL input */
        i32 ry = by + list_h + 2;
        agfx_fill_rrect(6, ry, w - 12, 24, 6, g_th->card_bg);
        agfx_stroke_rrect(6, ry, w - 12, 24, 6, g_repl_focus ? g_th->accent : g_th->border_subtle);
        agfx_draw_text(&g_font_mono13, 12, ry + 5, ">", g_th->accent);
        agfx_draw_text_trunc(&g_font_mono13, 26, ry + 5, w - 44, g_repl, g_th->text_primary);
    } else if (g_dev_tab == 2 && g_sec) {
        /* Network waterfall */
        agfx_draw_text(&g_font_ui12, 10, by + 2, "TYPE    ST   SIZE       RTT   URL", g_th->text_muted);
        i32 y = by + 20;
        for (u32 i = 0; i < g_sec->netlog_cnt && y + 16 < by + bh; i++) {
            const WebNetLogEntry *e = &g_sec->netlog[i];
            if ((i32)i == g_dev_sel_net) agfx_fill_rect(4, y, w - 8, 16, g_th->accent_soft);
            u32 col = e->blocked ? g_th->danger : (e->status >= 400 ? g_th->warn : g_th->text_primary);
            char row[192]; usize rp = 0;
            a_append(row, &rp, sizeof(row), e->type);
            while (rp < 7) row[rp++] = ' ';
            row[rp] = 0;
            if (e->blocked) a_append(row, &rp, sizeof(row), "BLK ");
            else { rp += a_fmt_i64(row + rp, sizeof(row) - rp, e->status); a_append(row, &rp, sizeof(row), " "); }
            if (e->resp_flags & OLIVE_HTTP_FLAG_GZIP) a_append(row, &rp, sizeof(row), "gz ");
            else if (e->resp_flags & OLIVE_HTTP_FLAG_DEFLATE) a_append(row, &rp, sizeof(row), "df ");
            rp += a_fmt_u64(row + rp, sizeof(row) - rp, e->decoded_bytes);
            a_append(row, &rp, sizeof(row), "B  ");
            rp += a_fmt_u64(row + rp, sizeof(row) - rp, e->rtt_ms);
            a_append(row, &rp, sizeof(row), "ms  ");
            a_append(row, &rp, sizeof(row), e->blocked ? e->reason : e->url);
            agfx_draw_text_trunc(&g_font_mono13, 10, y + 1, w - 20, row, col);
            y += 16;
        }
    } else if (g_dev_tab == 3 && g_sec) {
        /* Security tab */
        char orig[160]; web_sec_origin_str(&g_sec->current_origin, orig, sizeof(orig));
        char l1[200]; usize p = 0;
        a_append(l1, &p, sizeof(l1), "Origin: "); a_append(l1, &p, sizeof(l1), orig[0] ? orig : "(internal)");
        a_append(l1, &p, sizeof(l1), "   TLS Cert: "); a_append(l1, &p, sizeof(l1), g_sec->current_cert_cn[0] ? g_sec->current_cert_cn : "none");
        agfx_draw_text_trunc(&g_font_mono13, 12, by + 6, w - 24, l1, g_th->ok);

        char l2[200]; p = 0;
        a_append(l2, &p, sizeof(l2), "HSTS: ");
        a_append(l2, &p, sizeof(l2), web_sec_hsts_matches(g_sec, g_sec->current_origin.host) ? "YES" : "no");
        a_append(l2, &p, sizeof(l2), "  CSP: ");
        a_append(l2, &p, sizeof(l2), g_sec->active_csp.has_policy ? "ACTIVE" : "none");
        a_append(l2, &p, sizeof(l2), "  nosniff: ");
        a_append(l2, &p, sizeof(l2), g_sec->current_nosniff ? "YES" : "no");
        a_append(l2, &p, sizeof(l2), "  Blocked T/M/C: ");
        p += a_fmt_u64(l2 + p, sizeof(l2) - p, g_sec->blocked_trackers);
        a_append(l2, &p, sizeof(l2), "/");
        p += a_fmt_u64(l2 + p, sizeof(l2) - p, g_sec->blocked_mixed);
        a_append(l2, &p, sizeof(l2), "/");
        p += a_fmt_u64(l2 + p, sizeof(l2) - p, g_sec->blocked_csp);
        agfx_draw_text_trunc(&g_font_mono13, 12, by + 26, w - 24, l2, g_th->text_primary);

        char l3[160]; p = 0;
        a_append(l3, &p, sizeof(l3), "Cookies: "); p += a_fmt_u64(l3 + p, sizeof(l3) - p, g_sec->cookie_cnt);
        a_append(l3, &p, sizeof(l3), "   Storage items: "); p += a_fmt_u64(l3 + p, sizeof(l3) - p, g_sec->storage_cnt);
        agfx_draw_text_trunc(&g_font_mono13, 12, by + 46, w - 24, l3, g_th->text_muted);

        /* Toggles */
        aui_button((ARect){ 12, by + 76, 120, 26 }, g_sec->https_only ? "HTTPS-Only: ON" : "HTTPS-Only: OFF", g_sec->https_only, false);
        aui_button((ARect){ 140, by + 76, 84, 26 }, g_sec->js_enabled ? "JS: ON" : "JS: OFF", g_sec->js_enabled, false);
        aui_button((ARect){ 232, by + 76, 108, 26 }, g_sec->tracker_shield ? "Shield: ON" : "Shield: OFF", g_sec->tracker_shield, false);
        aui_button((ARect){ 348, by + 76, 98, 26 }, "Clear Data", false, false);
    }
}

/* ==================== Lifecycle & Rendering ==================== */

static void br_init(void) {
    if (ensure_arenas()) navigate_internal("olive://home", true);
    app_set_tick(0);
}

static void br_on_close(void) {
    free_vmo_arena(OLIVE_HTTP_VMO_SIZE, &g_page_vmo, &g_page_va);
    free_vmo_arena(OLIVE_HTTP_VMO_SIZE, &g_fetch_vmo, &g_fetch_va);
    free_vmo_arena(sizeof(JsVm), &g_js_vmo, &g_js_va); g_js = NULL;
    free_vmo_arena(WEB_IMG_PX_POOL_CAP, &g_img_vmo, &g_img_va);
    free_vmo_arena(sizeof(WebSecurity), &g_sec_vmo, &g_sec_va); g_sec = NULL;
    free_vmo_arena(sizeof(WebEngine), &g_eng_vmo, &g_eng_va); g_eng = NULL;
}

static void br_open_arg(const char *name, const char *content, u32 len) {
    (void)content; (void)len;
    if (!name || !name[0]) return;
    if (u_strcmp(name, "selftest") == 0) { run_selftest(); return; }
    navigate_internal(name, true);
}

static void br_tick(u64 now_ns) {
    if (!g_js || !js_vm_has_timers(g_js)) { app_set_tick(0); return; }
    u32 fired = js_vm_tick_timers(g_js, now_ns / 1000000ULL);
    if (fired > 0 && g_js->dom_dirty) {
        g_js->dom_dirty = false;
        br_relayout_live();
        app_request_redraw();
    }
    if (!js_vm_has_timers(g_js)) app_set_tick(0);
}

static void br_draw(i32 w, i32 h) {
    i32 nvp_w = w > 120 ? (w - 10) : 120;
    i32 nvp_h = br_view_h(h);
    i32 dark_now = g_th->is_light ? 0 : 1;
    if (g_eng && g_has_page && (nvp_w != g_vp_w || nvp_h != g_vp_h || dark_now != g_last_theme_dark)) {
        g_vp_w = nvp_w; g_vp_h = nvp_h;
        br_relayout_full();
    }

    /* Toolbar */
    agfx_fill_rect(0, 0, w, BR_TOOLBAR_H, g_th->card_bg_alt);
    agfx_hline(0, BR_TOOLBAR_H - 1, w, g_th->border_subtle);
    aui_button((ARect){ 8, 9, 28, 28 }, "<", false, false);
    aui_button((ARect){ 40, 9, 28, 28 }, ">", false, false);
    aui_button((ARect){ 72, 9, 28, 28 }, "R", false, false);
    aui_button((ARect){ 104, 9, 44, 28 }, "Home", false, false);
    aui_button((ARect){ 152, 9, 36, 28 }, "Lab", false, false);
    aui_button((ARect){ 192, 9, 36, 28 }, "CSS", false, false);

    ARect ab = { 234, 8, w - 344, 30 };
    if (ab.w < 90) ab.w = 90;
    agfx_fill_rrect(ab.x, ab.y, ab.w, ab.h, 10, g_th->term_bg);
    agfx_stroke_rrect(ab.x, ab.y, ab.w, ab.h, 10, g_url_focus ? g_th->accent : g_th->border_subtle);
    agfx_fill_circle(ab.x + 14, ab.y + 15, 4, g_is_https ? g_th->ok : g_th->warn);
    agfx_draw_text_trunc(&g_font_mono13, ab.x + 26, ab.y + 7, ab.w - 36, g_edit, g_th->text_primary);
    aui_button((ARect){ w - 104, 9, 44, 28 }, "Go", true, false);
    aui_button((ARect){ w - 56, 9, 48, 28 }, "Dev", g_dev_open, false);

    /* Document viewport */
    i32 view_y = BR_TOOLBAR_H;
    i32 view_h = br_view_h(h);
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
                    if (clip_depth < 8) { cur_clip = clip_stack[clip_depth]; agfx_set_clip(cur_clip); }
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
            case WEB_DL_RECT: agfx_fill_rect(c->x, dy, c->w, c->h, col); break;
            case WEB_DL_RRECT: agfx_fill_rrect(c->x, dy, c->w, c->h, c->r, col); break;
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
            case WEB_DL_SHADOW: agfx_fill_rrect(c->x, dy, c->w, c->h, c->r, apply_opacity(col, 80)); break;
            case WEB_DL_TEXT: {
                const AaFont *f = pick_font(c->font_px, c->bold != 0, c->mono != 0);
                agfx_draw_textn(f, c->x, dy, g_eng->text_pool + c->text_off, c->text_len, col);
                break;
            }
            case WEB_DL_LINE: agfx_draw_line(c->x, dy, c->w, view_y + c->h - g_scroll, col, c->r); break;
            case WEB_DL_CIRCLE:
                if (c->w) agfx_fill_circle(c->x, dy, c->r, col);
                else agfx_stroke_circle(c->x, dy, c->r, col);
                break;
            case WEB_DL_IMAGE:
                if (g_eng->image_pixels && c->text_off < WEB_MAX_IMAGES) {
                    const WebImageSlot *sl = &g_eng->images[c->text_off];
                    if (sl->valid && sl->w > 0 && sl->h > 0) {
                        agfx_blit_argb(c->x, dy, c->w, c->h, g_eng->image_pixels + sl->px_off, sl->w, sl->h);
                    }
                }
                break;
            default: break;
            }
        }
        /* Highlight selected element when DevTools is open */
        if (g_dev_open && g_dev_sel_node >= 0 && (u32)g_dev_sel_node < g_eng->node_cnt) {
            i16 bi = g_eng->nodes[g_dev_sel_node].box_idx;
            if (bi >= 0 && (u32)bi < g_eng->box_cnt) {
                const WebBox *bx = &g_eng->boxes[bi];
                agfx_stroke_rrect_thick(bx->x, view_y + bx->y - g_scroll, bx->w, bx->h, 2, 2, g_th->accent);
            }
        }
    }
    agfx_reset_clip();

    /* Scrollbar */
    if (g_eng && g_eng->content_h > view_h) {
        i32 track_h = view_h - 4;
        i32 thumb_h = (track_h * view_h) / g_eng->content_h;
        if (thumb_h < 24) thumb_h = 24;
        i32 max_s = g_eng->content_h - view_h;
        i32 thumb_y = view_y + 2 + ((track_h - thumb_h) * g_scroll) / (max_s > 0 ? max_s : 1);
        agfx_fill_rrect(w - 7, thumb_y, 5, thumb_h, 2, g_th->border_light);
    }

    /* Docked DevTools */
    if (g_dev_open) {
        i32 dh = br_dev_h(h);
        if (dh > 0) draw_devtools(w, h, h - BR_FOOTER_H - dh, dh);
    }

    /* Footer */
    agfx_fill_rect(0, h - BR_FOOTER_H, w, BR_FOOTER_H, g_th->card_bg_alt);
    agfx_hline(0, h - BR_FOOTER_H, w, g_th->border_subtle);
    if (g_hover_url[0]) {
        agfx_draw_text_trunc(&g_font_ui12, 14, h - 18, w - 28, g_hover_url, g_th->info);
    } else {
        char foot[160]; usize fp = 0;
        a_append(foot, &fp, sizeof(foot), g_is_https ? "TLS 1.3  -  " : "HTTP  -  ");
        a_append(foot, &fp, sizeof(foot), "HTTP "); fp += a_fmt_i64(foot + fp, sizeof(foot) - fp, g_status);
        a_append(foot, &fp, sizeof(foot), "  -  "); fp += a_fmt_u64(foot + fp, sizeof(foot) - fp, g_rtt);
        a_append(foot, &fp, sizeof(foot), "ms  -  ");
        if (g_eng) {
            fp += a_fmt_u64(foot + fp, sizeof(foot) - fp, g_eng->node_cnt);
            a_append(foot, &fp, sizeof(foot), " nodes  -  ");
        }
        if (g_sec && (g_sec->blocked_trackers || g_sec->blocked_mixed || g_sec->blocked_csp)) {
            a_append(foot, &fp, sizeof(foot), "blocked ");
            fp += a_fmt_u64(foot + fp, sizeof(foot) - fp,
                            g_sec->blocked_trackers + g_sec->blocked_mixed + g_sec->blocked_csp);
        } else {
            a_append(foot, &fp, sizeof(foot), "Shield OK");
        }
        agfx_draw_text(&g_font_ui12, 14, h - 18, foot, g_th->text_muted);
    }
}

/* ==================== Input Handling ==================== */

static void br_mouse(i32 x, i32 y, i32 dx, i32 dy, u32 buttons, u32 evt_type, u32 btn_code, bool pressed) {
    (void)dx; (void)dy; (void)buttons; (void)btn_code;
    i32 view_h = br_view_h(g_h);
    i32 dev_y = g_h - BR_FOOTER_H - br_dev_h(g_h);
    g_last_y_in_dev = g_dev_open && y >= dev_y && y < g_h - BR_FOOTER_H;

    if (evt_type == OLIVE_EVT_MOUSE_MOVE && g_eng && y >= BR_TOOLBAR_H && y < BR_TOOLBAR_H + view_h) {
        i32 doc_y = (y - BR_TOOLBAR_H) + g_scroll;
        i32 li = web_hit_test_link(g_eng, x, doc_y);
        if (li >= 0) a_strcpy(g_hover_url, g_eng->links[li].href, sizeof(g_hover_url));
        else g_hover_url[0] = 0;
        i32 hn = web_hit_test_node(g_eng, x, doc_y);
        if (hn != g_hover_node) {
            g_hover_node = hn;
            if (g_dev_pick) g_dev_sel_node = hn;
            br_relayout_live();
        }
        return;
    }
    if (evt_type != OLIVE_EVT_MOUSE_BTN || !pressed) return;
    g_url_focus = false;
    g_repl_focus = false;

    if (y < BR_TOOLBAR_H) {
        if (apt_in(x, y, (ARect){ 8, 9, 28, 28 })) {
            if (g_hist_pos > 0) {
                g_hist[g_hist_pos].scroll = g_scroll; g_hist_pos--;
                navigate_internal(g_hist[g_hist_pos].url, false);
                g_scroll = g_hist[g_hist_pos].scroll; clamp_scroll();
            }
            return;
        }
        if (apt_in(x, y, (ARect){ 40, 9, 28, 28 })) {
            if (g_hist_pos + 1 < g_hist_len) {
                g_hist[g_hist_pos].scroll = g_scroll; g_hist_pos++;
                navigate_internal(g_hist[g_hist_pos].url, false);
                g_scroll = g_hist[g_hist_pos].scroll; clamp_scroll();
            }
            return;
        }
        if (apt_in(x, y, (ARect){ 72, 9, 28, 28 })) { navigate_internal(g_url, false); return; }
        if (apt_in(x, y, (ARect){ 104, 9, 44, 28 })) { navigate_internal("olive://home", true); return; }
        if (apt_in(x, y, (ARect){ 152, 9, 36, 28 })) { navigate_internal("olive://lab", true); return; }
        if (apt_in(x, y, (ARect){ 192, 9, 36, 28 })) { navigate_internal("olive://standards", true); return; }
        if (apt_in(x, y, (ARect){ 234, 8, g_w - 344, 30 })) { g_url_focus = true; return; }
        if (apt_in(x, y, (ARect){ g_w - 104, 9, 44, 28 })) { navigate_internal(g_edit, true); return; }
        if (apt_in(x, y, (ARect){ g_w - 56, 9, 48, 28 })) { g_dev_open = !g_dev_open; g_dev_pick = false; return; }
        return;
    }

    /* DevTools click handling */
    if (g_dev_open && y >= dev_y && y < g_h - BR_FOOTER_H) {
        if (y < dev_y + 30) {
            if (apt_in(x, y, (ARect){ g_w - 34, dev_y + 3, 26, 24 })) { g_dev_open = false; g_dev_pick = false; return; }
            for (int i = 0; i < 4; i++) {
                if (apt_in(x, y, (ARect){ 6 + i * 86, dev_y + 3, 82, 24 })) {
                    g_dev_tab = i; g_dev_scroll = 0; g_dev_pick = false; return;
                }
            }
            if (g_dev_tab == 0 && apt_in(x, y, (ARect){ 360, dev_y + 3, 56, 24 })) { g_dev_pick = !g_dev_pick; return; }
            if (g_dev_tab == 1 && apt_in(x, y, (ARect){ 360, dev_y + 3, 56, 24 }) && g_sec) {
                web_sec_console_clear(g_sec); return;
            }
            return;
        }
        i32 by = dev_y + 32;
        if (g_dev_tab == 1 && y >= g_h - BR_FOOTER_H - 30) { g_repl_focus = true; return; }
        if (g_dev_tab == 2) { g_dev_sel_net = (y - (by + 20)) / 16; return; }
        if (g_dev_tab == 3 && g_sec && y >= by + 74 && y <= by + 104) {
            if (apt_in(x, y, (ARect){ 12, by + 76, 120, 26 })) { g_sec->https_only = !g_sec->https_only; return; }
            if (apt_in(x, y, (ARect){ 140, by + 76, 84, 26 })) { g_sec->js_enabled = !g_sec->js_enabled; return; }
            if (apt_in(x, y, (ARect){ 232, by + 76, 108, 26 })) { g_sec->tracker_shield = !g_sec->tracker_shield; return; }
            if (apt_in(x, y, (ARect){ 348, by + 76, 98, 26 })) { web_sec_clear_site_data(g_sec); app_toast("Cleared site data"); return; }
        }
        return;
    }

    if (!g_eng || y >= BR_TOOLBAR_H + view_h) return;
    i32 doc_x = x;
    i32 doc_y = (y - BR_TOOLBAR_H) + g_scroll;

    if (g_dev_pick) {
        g_dev_sel_node = web_hit_test_node(g_eng, doc_x, doc_y);
        g_dev_pick = false;
        return;
    }

    /* Interactive controls */
    g_focus_ctrl_node = -1;
    for (u32 i = 0; i < g_eng->node_cnt; i++) g_eng->nodes[i].focused = 0;
    g_eng->focus_node = -1;

    for (i32 i = (i32)g_eng->control_cnt - 1; i >= 0; i--) {
        const WebControl *ct = &g_eng->controls[i];
        if (doc_x >= ct->x && doc_x < ct->x + ct->w && doc_y >= ct->y && doc_y < ct->y + ct->h) {
            if (ct->kind == WEB_CTRL_TEXT || ct->kind == WEB_CTRL_PASSWORD || ct->kind == WEB_CTRL_TEXTAREA) {
                g_focus_ctrl_node = ct->node_idx;
                g_eng->focus_node = ct->node_idx;
                g_eng->nodes[ct->node_idx].focused = 1;
                br_relayout_live();
                return;
            }
            if (ct->kind == WEB_CTRL_DETAILS && web_toggle_details(g_eng, ct->node_idx)) {
                br_relayout_live();
                return;
            }
            if (ct->kind == WEB_CTRL_CHECKBOX || ct->kind == WEB_CTRL_RADIO) {
                g_eng->nodes[ct->node_idx].checked = g_eng->nodes[ct->node_idx].checked ? 0 : 1;
                if (g_js) {
                    js_vm_dispatch_event(g_js, ct->node_idx, "click", 0);
                    js_vm_dispatch_event(g_js, ct->node_idx, "change", 0);
                    if (g_js->dom_dirty) g_js->dom_dirty = false;
                }
                br_relayout_live();
                return;
            }
            if (ct->kind == WEB_CTRL_BUTTON || ct->kind == WEB_CTRL_SUBMIT) {
                bool prevented = false;
                if (g_js) prevented = js_vm_dispatch_event(g_js, ct->node_idx, "click", 0);
                if (g_js && g_js->dom_dirty) { g_js->dom_dirty = false; br_relayout_live(); }
                if (!prevented && ct->kind == WEB_CTRL_SUBMIT && ct->form_node >= 0) {
                    submit_form(ct->form_node);
                }
                return;
            }
            return;
        }
    }

    /* Click on any non-control node with JS listener */
    i32 hn = web_hit_test_node(g_eng, doc_x, doc_y);
    i32 li = web_hit_test_link(g_eng, doc_x, doc_y);
    bool prevented = false;
    if (g_js && hn >= 0) {
        prevented = js_vm_dispatch_event(g_js, hn, "click", 0);
        if (g_js->dom_dirty) { g_js->dom_dirty = false; br_relayout_live(); }
    }
    if (!prevented && li >= 0) {
        if (g_eng->links[li].href[0] == '#') navigate_internal(g_eng->links[li].href, false);
        else {
            char target[256];
            web_resolve_url(g_eng->base_href, g_eng->links[li].href, target, sizeof(target));
            navigate_internal(target, true);
        }
    }
}

static void br_key(u32 key, u32 mods) {
    /* DevTools shortcuts: Ctrl+Shift+I / Ctrl+Shift+J */
    if ((mods & (OLIVE_MOD_CTRL | OLIVE_MOD_SHIFT)) == (OLIVE_MOD_CTRL | OLIVE_MOD_SHIFT)) {
        if (key == 'I' || key == 'i') { g_dev_open = !g_dev_open; g_dev_pick = false; return; }
        if (key == 'J' || key == 'j') { g_dev_open = true; g_dev_tab = 1; g_repl_focus = true; return; }
    }

    if (g_url_focus) {
        if (mods & OLIVE_MOD_CTRL) {
            if (key == 'c' || key == 'C' || key == 'x' || key == 'X') {
                if (g_edit_len > 0 && rpc_clip_set(g_edit, g_edit_len, "text/plain", 0U) == OLIVE_OK) {
                    app_toast(key == 'x' || key == 'X' ? "Cut URL" : "Copied URL");
                }
                if (key == 'x' || key == 'X') { g_edit[0] = 0; g_edit_len = 0; }
                return;
            }
            if (key == 'v' || key == 'V') {
                char pbuf[256]; u32 fl = 0, sq = 0;
                i64 n = rpc_clip_get(pbuf, sizeof(pbuf), NULL, 0, &fl, &sq);
                if (n > 0) {
                    for (i64 i = 0; i < n && g_edit_len + 1 < sizeof(g_edit); i++) {
                        char ch = pbuf[i];
                        if (ch >= 0x20 && ch < 0x7F) { g_edit[g_edit_len++] = ch; g_edit[g_edit_len] = 0; }
                    }
                    if (fl & OLIVE_CLIP_FLAG_SENSITIVE) clip_scrub_mem(pbuf, (usize)n);
                }
                return;
            }
        }
        if (key == '\n' || key == '\r') { g_url_focus = false; navigate_internal(g_edit, true); }
        else if (key == '\b' || key == 127) { if (g_edit_len > 0) g_edit[--g_edit_len] = 0; }
        else if (key >= 0x20 && key < 0x7F && g_edit_len + 1 < sizeof(g_edit)) {
            g_edit[g_edit_len++] = (char)key; g_edit[g_edit_len] = 0;
        }
        return;
    }

    if (g_dev_open && g_repl_focus && g_js && g_sec) {
        if (mods & OLIVE_MOD_CTRL) {
            if (key == 'c' || key == 'C' || key == 'x' || key == 'X') {
                if (g_repl_len > 0) (void)rpc_clip_set(g_repl, g_repl_len, "text/plain", 0U);
                if (key == 'x' || key == 'X') { g_repl[0] = 0; g_repl_len = 0; }
                return;
            }
            if (key == 'v' || key == 'V') {
                char pbuf[224]; u32 fl = 0, sq = 0;
                i64 n = rpc_clip_get(pbuf, sizeof(pbuf), NULL, 0, &fl, &sq);
                if (n > 0) {
                    for (i64 i = 0; i < n && g_repl_len + 1 < sizeof(g_repl); i++) {
                        char ch = pbuf[i];
                        if (ch == '\r') continue;
                        if (ch == '\n') ch = ' ';
                        if (ch >= 0x20 && ch < 0x7F) { g_repl[g_repl_len++] = ch; g_repl[g_repl_len] = 0; }
                    }
                    if (fl & OLIVE_CLIP_FLAG_SENSITIVE) clip_scrub_mem(pbuf, (usize)n);
                }
                return;
            }
        }
        if (key == OLIVE_KEY_UP && g_repl_hcnt > 0) {
            if (g_repl_hpos < 0) g_repl_hpos = g_repl_hcnt - 1;
            else if (g_repl_hpos > 0) g_repl_hpos--;
            a_strcpy(g_repl, g_repl_hist[g_repl_hpos], sizeof(g_repl));
            g_repl_len = u_strlen(g_repl);
        } else if (key == OLIVE_KEY_DOWN && g_repl_hcnt > 0) {
            if (g_repl_hpos >= 0 && g_repl_hpos + 1 < g_repl_hcnt) {
                g_repl_hpos++;
                a_strcpy(g_repl, g_repl_hist[g_repl_hpos], sizeof(g_repl));
            } else { g_repl_hpos = -1; g_repl[0] = 0; }
            g_repl_len = u_strlen(g_repl);
        } else if (key == '\n' || key == '\r') {
            if (g_repl_len > 0) {
                char echo[256]; usize ep = 0;
                a_append(echo, &ep, sizeof(echo), "> "); a_append(echo, &ep, sizeof(echo), g_repl);
                web_sec_console_add(g_sec, WEB_CON_LOG, echo);
                if (g_repl_hcnt < BR_REPL_HIST) a_strcpy(g_repl_hist[g_repl_hcnt++], g_repl, sizeof(g_repl_hist[0]));
                else {
                    for (int i = 1; i < BR_REPL_HIST; i++) a_strcpy(g_repl_hist[i - 1], g_repl_hist[i], sizeof(g_repl_hist[0]));
                    a_strcpy(g_repl_hist[BR_REPL_HIST - 1], g_repl, sizeof(g_repl_hist[0]));
                }
                g_repl_hpos = -1;
                JsVal res = js_vm_eval(g_js, g_repl, g_repl_len, "repl");
                if (!g_js->throwing) {
                    char out[192];
                    js_val_to_cstr(g_js, res, out, sizeof(out));
                    web_sec_console_add(g_sec, WEB_CON_RET, out);
                }
                if (g_js->dom_dirty) { g_js->dom_dirty = false; br_relayout_live(); }
                g_repl[0] = 0; g_repl_len = 0;
            }
        } else if (key == '\b' || key == 127) {
            if (g_repl_len > 0) g_repl[--g_repl_len] = 0;
        } else if (key >= 0x20 && key < 0x7F && g_repl_len + 1 < sizeof(g_repl)) {
            g_repl[g_repl_len++] = (char)key; g_repl[g_repl_len] = 0;
        }
        return;
    }

    /* Active <input> / <textarea> typing */
    if (g_eng && g_focus_ctrl_node >= 0 && (u32)g_focus_ctrl_node < g_eng->node_cnt) {
        if (key == '\n' || key == '\r') {
            for (u32 i = 0; i < g_eng->control_cnt; i++) {
                if (g_eng->controls[i].node_idx == g_focus_ctrl_node && g_eng->controls[i].form_node >= 0) {
                    submit_form(g_eng->controls[i].form_node);
                    return;
                }
            }
            return;
        }
        usize vl = 0;
        const char *cur = web_node_attr(g_eng, g_focus_ctrl_node, "value", &vl);
        char buf[192];
        usize len = 0;
        if (cur && vl > 0) {
            len = vl < sizeof(buf) - 2U ? vl : sizeof(buf) - 2U;
            a_memcpy(buf, cur, len);
        }
        buf[len] = 0;
        if (mods & OLIVE_MOD_CTRL) {
            bool is_pw = false;
            for (u32 ci = 0; ci < g_eng->control_cnt; ci++) {
                if (g_eng->controls[ci].node_idx == g_focus_ctrl_node &&
                    g_eng->controls[ci].kind == WEB_CTRL_PASSWORD) {
                    is_pw = true;
                    break;
                }
            }
            if (key == 'c' || key == 'C' || key == 'x' || key == 'X') {
                if (is_pw) {
                    app_toast("Cannot copy password field");
                    return;
                }
                if (len > 0) (void)rpc_clip_set(buf, len, "text/plain", 0U);
                if (key == 'x' || key == 'X') {
                    buf[0] = 0; len = 0;
                    web_dom_set_attr(g_eng, g_focus_ctrl_node, "value", buf);
                    if (g_js) { js_vm_dispatch_event(g_js, g_focus_ctrl_node, "input", key); if (g_js->dom_dirty) g_js->dom_dirty = false; }
                    br_relayout_live();
                }
                return;
            }
            if (key == 'v' || key == 'V') {
                char pbuf[192]; u32 fl = 0, sq = 0;
                i64 n = rpc_clip_get(pbuf, sizeof(pbuf), NULL, 0, &fl, &sq);
                if (n > 0) {
                    for (i64 i = 0; i < n && len + 1 < sizeof(buf); i++) {
                        char ch = pbuf[i];
                        if (ch >= 0x20 && ch < 0x7F) { buf[len++] = ch; buf[len] = 0; }
                    }
                    clip_scrub_mem(pbuf, sizeof(pbuf));
                    web_dom_set_attr(g_eng, g_focus_ctrl_node, "value", buf);
                    if (g_js) { js_vm_dispatch_event(g_js, g_focus_ctrl_node, "input", key); if (g_js->dom_dirty) g_js->dom_dirty = false; }
                    br_relayout_live();
                }
                return;
            }
            return;
        }
        if (key == '\b' || key == 127) {
            if (len > 0) buf[--len] = 0;
        } else if (key >= 0x20 && key < 0x7F && len + 1 < sizeof(buf)) {
            buf[len++] = (char)key; buf[len] = 0;
        } else return;
        web_dom_set_attr(g_eng, g_focus_ctrl_node, "value", buf);
        if (g_js) {
            js_vm_dispatch_event(g_js, g_focus_ctrl_node, "input", key);
            if (g_js->dom_dirty) g_js->dom_dirty = false;
        }
        br_relayout_live();
    }
}

static void br_scroll(i32 dy) {
    if (g_dev_open && g_dev_tab == 0 && g_last_y_in_dev) {
        g_dev_scroll -= dy * 24;
        if (g_dev_scroll < 0) g_dev_scroll = 0;
        return;
    }
    g_scroll -= dy * 32;
    clamp_scroll();
}

static const AppCallbacks g_cb = {
    .init = br_init,
    .draw = br_draw,
    .on_mouse = br_mouse,
    .on_key = br_key,
    .on_scroll = br_scroll,
    .on_tick = br_tick,
    .on_open_file = br_open_arg,
    .on_close = br_on_close,
};
const AppCallbacks *app_browser_cb(void) { return &g_cb; }
