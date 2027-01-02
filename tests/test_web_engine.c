#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "web_engine.h"
#include "web_sec.h"
#include "web_js.h"

static WebEngine *alloc_eng(i32 vw, i32 vh, bool dark) {
    WebEngine *e = (WebEngine *)calloc(1, sizeof(WebEngine));
    assert(e != NULL);
    web_engine_reset(e, vw, vh, dark);
    return e;
}

static i32 find_node_by_id(const WebEngine *e, const char *id) {
    for (u32 i = 0; i < e->node_cnt; i++) {
        usize vl = 0;
        const char *v = web_node_attr(e, (i32)i, "id", &vl);
        if (v && vl == strlen(id) && memcmp(v, id, vl) == 0) return (i32)i;
    }
    return -1;
}

static void test_html5_parser_and_entities(void) {
    WebEngine *e = alloc_eng(800, 600, false);
    const char *doc =
        "<!DOCTYPE html><html><head><title>  Hello &amp;   World </title>"
        "<base href='https://example.com/dir/page.html'>"
        "<link rel='stylesheet' href='styles.css'></head>"
        "<body><!-- comment --!><p id='p1'>A &mdash; B &copy; &#65; &#x42; &lt;ok&gt;"
        "<p id='p2'>Implicit close</p>"
        "<ul><li id='l1'>One<li id='l2'>Two</ul>"
        "<script>var x = '<div>ignored</div>';</script>"
        "<style>.x{color:red}</style>"
        "<details id='det'><summary>Sum</summary><p>Hidden</p></details>"
        "</body></html>";
    web_css_load_ua(e);
    web_parse_html(e, doc, strlen(doc));
    assert(strcmp(e->title, "Hello & World") == 0);
    assert(e->ext_sheet_cnt == 1 && strcmp(e->ext_sheets[0], "styles.css") == 0);
    assert(e->inline_sheet_cnt == 1);

    /* Implicit close: p2 must NOT be a child of p1 */
    i32 p1 = find_node_by_id(e, "p1");
    i32 p2 = find_node_by_id(e, "p2");
    assert(p1 > 0 && p2 > 0);
    assert(e->nodes[p1].parent == e->nodes[p2].parent);

    /* Implicit close: l2 must be sibling of l1 */
    i32 l1 = find_node_by_id(e, "l1");
    i32 l2 = find_node_by_id(e, "l2");
    assert(l1 > 0 && l2 > 0 && e->nodes[l1].parent == e->nodes[l2].parent);

    /* URL resolution */
    char u[256];
    web_resolve_url("https://example.com/a/b/c.html", "d.css", u, sizeof(u));
    assert(strcmp(u, "https://example.com/a/b/d.css") == 0);
    web_resolve_url("https://example.com/a/b/c.html", "/root.css", u, sizeof(u));
    assert(strcmp(u, "https://example.com/root.css") == 0);
    web_resolve_url("https://example.com/a/b/c.html", "//cdn.test/x.css", u, sizeof(u));
    assert(strcmp(u, "https://cdn.test/x.css") == 0);
    web_resolve_url("https://example.com/a/b/c.html", "#sec", u, sizeof(u));
    assert(strcmp(u, "https://example.com/a/b/c.html#sec") == 0);

    free(e);
    printf("  [PASS] HTML5 tokenizer, entities, implicit close & RFC 3986 URLs\n");
}

static void test_css_cascade_vars_color_media(void) {
    WebEngine *e = alloc_eng(800, 600, true);
    const char *html =
        "<html><head><style>"
        "@layer base, theme;"
        ":root { --accent: #ff0000; }"
        "@media (prefers-color-scheme: dark) { :root { --accent: #00ff00; } }"
        "@media (max-width: 500px) { #m { color: #111111; } }"
        "@media (min-width: 700px) { #m { color: #222222; } }"
        "@layer base { #lay { color: #aaaaaa; } }"
        "@layer theme { #lay { color: #bbbbbb; } }"
        "#spec { color: #101010; }"
        ".cls { color: #202020; }"
        "#imp { color: #333333 !important; }"
        "#imp { color: #444444; }"
        "#v { color: var(--accent); background: var(--missing, hsl(240, 100%, 50%)); }"
        "#c { width: calc(100px + 50px); height: clamp(20px, 50px, 40px); }"
        ".card { color: #010203; .inner { color: #040506; } }"
        "@supports (display: grid) { #sup { display: grid; } }"
        "</style></head><body>"
        "<div id='m'></div><div id='lay'></div><div id='spec' class='cls'></div>"
        "<div id='imp'></div><div id='v'></div><div id='c'></div>"
        "<div class='card'><span id='in' class='inner'></span></div>"
        "<div id='sup'></div>"
        "<div id='inl' style='color: rgb(10, 20, 30)'></div>"
        "</body></html>";

    web_css_load_ua(e);
    web_parse_html(e, html, strlen(html));
    for (u32 i = 0; i < e->inline_sheet_cnt; i++) {
        web_parse_css(e, e->text_pool + e->inline_sheets[i].off, e->inline_sheets[i].len, 1);
    }
    web_compute_styles(e, WEB_NODE_NONE);

    assert(e->styles[find_node_by_id(e, "m")].color == WEB_RGB(0x22, 0x22, 0x22));
    assert(e->styles[find_node_by_id(e, "lay")].color == WEB_RGB(0xbb, 0xbb, 0xbb));
    assert(e->styles[find_node_by_id(e, "spec")].color == WEB_RGB(0x10, 0x10, 0x10));
    assert(e->styles[find_node_by_id(e, "imp")].color == WEB_RGB(0x33, 0x33, 0x33));
    assert(e->styles[find_node_by_id(e, "v")].color == WEB_RGB(0x00, 0xff, 0x00));
    assert(e->styles[find_node_by_id(e, "v")].bg_color == WEB_RGB(0x00, 0x00, 0xff));
    assert(e->styles[find_node_by_id(e, "c")].width.val == 150);
    assert(e->styles[find_node_by_id(e, "c")].height.val == 40);
    assert(e->styles[find_node_by_id(e, "in")].color == WEB_RGB(0x04, 0x05, 0x06));
    assert(e->styles[find_node_by_id(e, "sup")].display == WEB_DISP_GRID);
    assert(e->styles[find_node_by_id(e, "inl")].color == WEB_RGB(10, 20, 30));

    free(e);
    printf("  [PASS] CSS cascade, @layer, @media, @supports, nesting, vars, calc/clamp & Color 4\n");
}

static void test_layout_flex_grid_table_details(void) {
    WebEngine *e = alloc_eng(800, 600, false);
    const char *html =
        "<html><head><style>"
        ".fx{display:flex;gap:10px}.fi{flex:1}"
        ".gr{display:grid;grid-template-columns:1fr 2fr;gap:10px}"
        "</style></head><body>"
        "<div class='fx'><div id='f1' class='fi'>A</div><div id='f2' class='fi'>B</div></div>"
        "<div class='gr'><div id='g1'>L</div><div id='g2'>R</div></div>"
        "<table><tr><th>H1</th><th>H2</th></tr><tr><td>C1</td><td>C2</td></tr></table>"
        "<details id='d'><summary>More</summary><p id='dp'>Inside</p></details>"
        "<a id='lk' href='https://example.com/'>Link</a>"
        "</body></html>";

    web_css_load_ua(e);
    web_parse_html(e, html, strlen(html));
    for (u32 i = 0; i < e->inline_sheet_cnt; i++) {
        web_parse_css(e, e->text_pool + e->inline_sheets[i].off, e->inline_sheets[i].len, 1);
    }
    web_compute_styles(e, WEB_NODE_NONE);
    web_layout_and_paint(e, NULL, NULL);

    i32 f1 = find_node_by_id(e, "f1"), f2 = find_node_by_id(e, "f2");
    assert(e->nodes[f1].box_idx >= 0 && e->nodes[f2].box_idx >= 0);
    assert(e->boxes[e->nodes[f2].box_idx].x > e->boxes[e->nodes[f1].box_idx].x);

    i32 g1 = find_node_by_id(e, "g1"), g2 = find_node_by_id(e, "g2");
    i32 g1w = e->boxes[e->nodes[g1].box_idx].w;
    i32 g2w = e->boxes[e->nodes[g2].box_idx].w;
    assert(g2w > g1w + 100); /* 2fr > 1fr */

    assert(e->link_cnt >= 1);
    assert(e->content_h > 80);

    /* Closed <details> hides child; toggling open reveals it */
    i32 d = find_node_by_id(e, "d"), dp = find_node_by_id(e, "dp");
    assert(e->nodes[dp].box_idx < 0);
    assert(web_toggle_details(e, d));
    web_layout_and_paint(e, NULL, NULL);
    assert(e->nodes[dp].box_idx >= 0);

    free(e);
    printf("  [PASS] Flexbox, Grid (1fr/2fr), Table, Links & <details> toggle\n");
}

static void run_doc(WebEngine *e, const char *html, i32 w, i32 h, bool dark) {
    web_engine_reset(e, w, h, dark);
    web_css_load_ua(e);
    web_parse_html(e, html, strlen(html));
    for (u32 i = 0; i < e->inline_sheet_cnt; i++) {
        web_parse_css(e, e->text_pool + e->inline_sheets[i].off, e->inline_sheets[i].len, 1);
    }
    web_compute_styles(e, WEB_NODE_NONE);
    web_layout_and_paint(e, NULL, NULL);
}

static void test_bugfix_regressions(void) {
    WebEngine *e = (WebEngine *)malloc(sizeof(WebEngine));
    assert(e != NULL);

    /* 1. Malformed minmax(), calc(+10px), calc(min()+10px), calc(100px - -20px),
     *    deeply nested :is(:is(...)), short nested @-rule, and comment tail */
    const char *edge_html =
        "<!DOCTYPE html><html><head><style>"
        ".mm{display:grid;grid-template-columns:minmax(100px,}"
        ".c1{width:calc(+10px)}.c2{width:calc(min(100px,200px) + 10px)}.c3{width:calc(100px - -20px)}"
        ":is(:is(:is(:is(:is(:is(:is(:is(:is(:is(div)))))))))){color:red}"
        ".a{@x{}}"
        "@layer base, theme;"
        "@layer theme{.lay{color:#445566}}"
        "@layer base{.lay{color:#112233}}"
        ".nth p:nth-child(2n + 1){color:#00aa00}"
        ".m1{margin:10px 0}.m2{margin:10px 0}"
        ".hov:hover{color:#ff0000}"
        "</style></head><body>"
        "<div id='mm' class='mm'><p>ok</p></div>"
        "<div id='c1' class='c1'></div><div id='c2' class='c2'></div><div id='c3' class='c3'></div>"
        "<div id='lay' class='lay'>layer</div>"
        "<div class='nth'><p id='n1'>1</p><p id='n2'>2</p><p id='n3'>3</p></div>"
        "<div id='m1' class='m1'>A</div><div id='m2' class='m2'>B</div>"
        "<div id='hov' class='hov'>Hover me</div>"
        "<!--ok-->ab"
        "</body></html>";
    run_doc(e, edge_html, 800, 600, false);

    assert(e->styles[find_node_by_id(e, "c1")].width.val == 10);
    assert(e->styles[find_node_by_id(e, "c2")].width.val == 110);
    assert(e->styles[find_node_by_id(e, "c3")].width.val == 120);

    /* @layer order: theme (index 1) overrides base (index 0) even when theme appears earlier */
    assert(e->styles[find_node_by_id(e, "lay")].color == WEB_RGB(0x44, 0x55, 0x66));

    /* :nth-child(2n + 1) matches 1st and 3rd, not 2nd */
    assert(e->styles[find_node_by_id(e, "n1")].color == WEB_RGB(0x00, 0xaa, 0x00));
    assert(e->styles[find_node_by_id(e, "n2")].color != WEB_RGB(0x00, 0xaa, 0x00));
    assert(e->styles[find_node_by_id(e, "n3")].color == WEB_RGB(0x00, 0xaa, 0x00));

    /* Vertical sibling margin collapse: m1 (mb=10) and m2 (mt=10) have 10px gap, not 0px */
    i32 m1b = e->nodes[find_node_by_id(e, "m1")].box_idx;
    i32 m2b = e->nodes[find_node_by_id(e, "m2")].box_idx;
    assert(m1b >= 0 && m2b >= 0);
    assert(e->boxes[m2b].y == e->boxes[m1b].y + e->boxes[m1b].h + 10);

    /* Pre-order hit testing returns deepest element (#hov), not <html> */
    i32 hov_id = find_node_by_id(e, "hov");
    i32 hov_b = e->nodes[hov_id].box_idx;
    assert(hov_b >= 0);
    assert(web_hit_test_node(e, e->boxes[hov_b].x + 2, e->boxes[hov_b].y + 2) == hov_id);

    /* Repeated relayouts do not leak text_pool */
    u32 base_used = e->text_used;
    for (int i = 0; i < 50; i++) {
        web_compute_styles(e, (i & 1) ? hov_id : WEB_NODE_NONE);
        web_layout_and_paint(e, NULL, NULL);
    }
    assert(e->text_used == base_used);

    /* Wide DOM (>50 children) styles every child including the first */
    static char wide[8192];
    size_t wp = 0;
    wp += (size_t)snprintf(wide + wp, sizeof(wide) - wp,
                           "<!DOCTYPE html><html><head><style>.w{color:#223344}</style></head><body>");
    for (int i = 0; i < 60; i++) {
        wp += (size_t)snprintf(wide + wp, sizeof(wide) - wp, "<div id='w%d' class='w'>%d</div>", i, i);
    }
    wp += (size_t)snprintf(wide + wp, sizeof(wide) - wp, "</body></html>");
    run_doc(e, wide, 800, 600, false);
    assert(e->styles[find_node_by_id(e, "w0")].opacity == 255);
    assert(e->styles[find_node_by_id(e, "w0")].color == WEB_RGB(0x22, 0x33, 0x44));
    assert(e->styles[find_node_by_id(e, "w59")].color == WEB_RGB(0x22, 0x33, 0x44));

    /* Query-relative URL resolution */
    char uout[256];
    web_resolve_url("https://example.com/list", "?page=2", uout, sizeof(uout));
    assert(strcmp(uout, "https://example.com/list?page=2") == 0);

    free(e);
    printf("  [PASS] Bugfix regressions (calc/minmax/:is/@layer/:nth/margin/hover/pool/wide-DOM/URL)\n");
}

static void test_js_engine_language(void) {
    WebEngine *e = (WebEngine *)calloc(1, sizeof(WebEngine));
    WebSecurity *sec = (WebSecurity *)calloc(1, sizeof(WebSecurity));
    JsVm *vm = (JsVm *)calloc(1, sizeof(JsVm));
    assert(e && sec && vm);
    web_engine_reset(e, 800, 600, false);
    web_sec_init(sec);
    js_vm_init(vm, e, sec, NULL);

    char out[256];
    /* Pure-integer IEEE-754 math & expressions */
    const char *mexpr = "Math.sqrt(16) + Math.floor(3.9) + Math.ceil(1.1)";
    JsVal v = js_vm_eval(vm, mexpr, strlen(mexpr), "t");
    js_val_to_cstr(vm, v, out, sizeof(out));
    assert(strcmp(out, "9") == 0);

    /* Closures, arrow functions, array map/filter/reduce, destructuring, spread */
    static const char k_lang[] =
        "function makeAdder(x){ return (y) => x + y; }"
        "const add10 = makeAdder(10);"
        "const nums = [1, 2, 3, 4];"
        "const doubled = [...nums].map(n => n * 2).filter(n => n > 2);"
        "const sum = doubled.reduce((a, b) => a + b, 0);"
        "const obj = { a: 5, b: null };"
        "const { a } = obj;"
        "const fb = obj.b ?? 7;"
        "const opt = obj?.missing?.x ?? 3;"
        "add10(sum) + a + fb + opt;";
    v = js_vm_eval(vm, k_lang, sizeof(k_lang) - 1, "lang");
    js_val_to_cstr(vm, v, out, sizeof(out));
    assert(strcmp(out, "43") == 0); /* 10 + (4+6+8) + 5 + 7 + 3 = 43 */

    /* Classes, template literals, try/catch, JSON */
    static const char k_cls[] =
        "class Box { constructor(v){ this.v = v; } get(){ return this.v * 3; } }"
        "const bx = new Box(4);"
        "let caught = '';"
        "try { throw new Error('boom'); } catch (e) { caught = e.message; }"
        "const parsed = JSON.parse('{\"k\":42}');"
        "`${bx.get()}-${caught}-${parsed.k}`;";
    v = js_vm_eval(vm, k_cls, sizeof(k_cls) - 1, "cls");
    js_val_to_cstr(vm, v, out, sizeof(out));
    assert(strcmp(out, "12-boom-42") == 0);

    /* Map, Set, Promise */
    static const char k_col[] =
        "const m = new Map(); m.set('x', 9);"
        "const s = new Set(); s.add(1); s.add(1); s.add(2);"
        "let pv = 0; Promise.resolve(5).then(x => { pv = x; });"
        "m.get('x') + s.size + pv;";
    v = js_vm_eval(vm, k_col, sizeof(k_col) - 1, "col");
    js_val_to_cstr(vm, v, out, sizeof(out));
    assert(strcmp(out, "16") == 0); /* 9 + 2 + 5 */

    /* Step-budget terminates infinite loops safely */
    vm->step_budget = 5000U;
    (void)js_vm_eval(vm, "while(true){}", 13, "dos");
    assert(vm->throwing || vm->timed_out);

    free(vm); free(sec); free(e);
    printf("  [PASS] JS engine language (soft-f64, closures, arrows, classes, JSON, Map/Set, Promise, DoS budget)\n");
}

static void test_js_dom_events_canvas_timers(void) {
    WebEngine *e = (WebEngine *)calloc(1, sizeof(WebEngine));
    WebSecurity *sec = (WebSecurity *)calloc(1, sizeof(WebSecurity));
    JsVm *vm = (JsVm *)calloc(1, sizeof(JsVm));
    assert(e && sec && vm);
    web_engine_reset(e, 800, 600, false);
    web_strcpy(e->base_href, "https://app.olive.test/", sizeof(e->base_href));
    web_sec_init(sec);
    web_sec_reset_page(sec, "https://app.olive.test/");
    web_css_load_ua(e);

    static const char k_html[] =
        "<!DOCTYPE html><html><body>"
        "<div id='box' class='init'>old</div>"
        "<button id='btn'>Go</button>"
        "<canvas id='cv' width='200' height='80'></canvas>"
        "<script>"
        "const b = document.getElementById('box');"
        "b.textContent = 'updated';"
        "b.classList.add('active');"
        "b.style.backgroundColor = '#10b981';"
        "const li = document.createElement('span');"
        "li.textContent = 'child';"
        "b.appendChild(li);"
        "const btn = document.getElementById('btn');"
        "btn.addEventListener('click', (ev) => { b.setAttribute('data-clicked', 'yes'); ev.preventDefault(); });"
        "const ctx = document.getElementById('cv').getContext('2d');"
        "ctx.fillStyle = '#4f46e5'; ctx.fillRect(10, 10, 50, 30);"
        "ctx.beginPath(); ctx.arc(80, 40, 12, 0, 6); ctx.fill();"
        "setTimeout(() => { b.setAttribute('data-timer', 'fired'); }, 50);"
        "</script></body></html>";

    web_parse_html(e, k_html, sizeof(k_html) - 1);
    web_compute_styles(e, WEB_NODE_NONE);
    js_vm_init(vm, e, sec, NULL);
    js_vm_run_page_scripts(vm, NULL, NULL);

    i32 box = web_dom_get_node_by_id(e, "box");
    i32 btn = web_dom_get_node_by_id(e, "btn");
    assert(box >= 0 && btn >= 0);

    char txt[128];
    web_dom_get_text(e, box, txt, sizeof(txt));
    assert(strstr(txt, "updated") && strstr(txt, "child"));

    usize al = 0;
    const char *cls = web_node_attr(e, box, "class", &al);
    assert(cls && strstr(cls, "active"));
    const char *sty = web_node_attr(e, box, "style", &al);
    assert(sty && strstr(sty, "background-color"));

    bool prevented = js_vm_dispatch_event(vm, btn, "click", 0);
    assert(prevented);
    assert(web_node_attr(e, box, "data-clicked", &al) != NULL);

    assert(e->canvas_cmd_cnt == 2);
    assert(js_vm_has_timers(vm));
    assert(js_vm_tick_timers(vm, 100) == 1);
    assert(web_node_attr(e, box, "data-timer", &al) != NULL);

    web_compute_styles(e, WEB_NODE_NONE);
    web_layout_and_paint(e, NULL, NULL);
    assert(e->dl_cnt > 10);

    free(vm); free(sec); free(e);
    printf("  [PASS] JS DOM/Events/Canvas2D/Timers + live relayout\n");
}

static void test_browser_security_and_image_decode(void) {
    WebSecurity *sec = (WebSecurity *)calloc(1, sizeof(WebSecurity));
    WebEngine *e = (WebEngine *)calloc(1, sizeof(WebEngine));
    u32 *px = (u32 *)calloc(WEB_IMG_PX_POOL_CAP / sizeof(u32), sizeof(u32));
    assert(sec && e && px);

    web_sec_init(sec);
    web_sec_reset_page(sec, "https://example.com/page");

    /* Navigation safety */
    assert(!web_sec_url_safe_nav("javascript:alert(1)"));
    assert(!web_sec_url_safe_nav("vbscript:msgbox(1)"));
    assert(!web_sec_url_safe_nav("data:text/html,<script>alert(1)</script>"));
    assert(web_sec_url_safe_nav("https://example.com/ok"));

    /* Origin & SOP */
    WebOrigin oa, ob, oc;
    assert(web_sec_parse_origin("https://example.com:443/a", &oa));
    assert(web_sec_parse_origin("https://example.com/b", &ob));
    assert(web_sec_parse_origin("http://example.com/b", &oc));
    assert(web_sec_same_origin(&oa, &ob));
    assert(!web_sec_same_origin(&oa, &oc));

    /* HSTS & HTTPS-Only upgrade */
    char upg[256];
    assert(web_sec_upgrade_url(sec, "http://github.com/repo", upg, sizeof(upg)));
    assert(strncmp(upg, "https://github.com/", 19) == 0);

    /* Mixed content */
    assert(!web_sec_check_mixed_content(sec, "http://insecure.test/a.js", true));

    /* Tracker shield */
    assert(web_sec_is_tracker(sec, "https://www.google-analytics.com/analytics.js"));
    assert(!web_sec_is_tracker(sec, "https://example.com/app.js"));

    /* CSP Level 2/3 */
    web_csp_parse(&sec->active_csp, "default-src 'self'; script-src 'self' https://cdn.example.com");
    assert(web_csp_allow(sec, WEB_CSP_SCRIPT, "https://example.com/app.js", false, false));
    assert(web_csp_allow(sec, WEB_CSP_SCRIPT, "https://cdn.example.com/lib.js", false, false));
    assert(!web_csp_allow(sec, WEB_CSP_SCRIPT, "https://evil.test/x.js", false, false));
    assert(!web_csp_allow(sec, WEB_CSP_SCRIPT, "https://example.com/", true, false));
    assert(!web_csp_allow(sec, WEB_CSP_SCRIPT, "https://example.com/", false, true));

    /* CORS */
    assert(web_sec_check_cors(sec, "https://api.other.test/data", "*"));
    assert(web_sec_check_cors(sec, "https://api.other.test/data", "https://example.com"));
    assert(!web_sec_check_cors(sec, "https://api.other.test/data", "https://other.test"));

    /* Cookie HttpOnly / Secure / SameSite */
    assert(web_sec_cookie_set(sec, "https://example.com/", "sid=secret; HttpOnly; Secure; SameSite=Strict", false));
    assert(web_sec_cookie_set(sec, "https://example.com/", "theme=dark; Path=/", true));
    char chdr[256];
    web_sec_cookie_js_get(sec, "https://example.com/", chdr, sizeof(chdr));
    assert(strstr(chdr, "theme=dark") && !strstr(chdr, "sid="));
    web_sec_cookie_header(sec, "https://example.com/", true, chdr, sizeof(chdr));
    assert(strstr(chdr, "sid=secret") && strstr(chdr, "theme=dark"));
    web_sec_cookie_header(sec, "http://example.com/", true, chdr, sizeof(chdr));
    assert(!strstr(chdr, "sid=secret"));

    /* Origin-partitioned Web Storage */
    web_sec_storage_set(sec, "https://a.test", false, "k", "valA");
    web_sec_storage_set(sec, "https://b.test", false, "k", "valB");
    assert(strcmp(web_sec_storage_get(sec, "https://a.test", false, "k"), "valA") == 0);
    assert(strcmp(web_sec_storage_get(sec, "https://b.test", false, "k"), "valB") == 0);

    /* Data-URI BMP image decode */
    e->image_pixels = px;
    e->image_px_cap = (u32)(WEB_IMG_PX_POOL_CAP / sizeof(u32));
    web_engine_reset(e, 800, 600, false);
    static const char k_bmp_uri[] =
        "data:image/bmp;base64,Qk1GAAAAAAAAADYAAAAoAAAAAgAAAAIAAAABABgAAAAAABAAAAATCwAAEwsAAAAAAAAAAAAAaUblgbkQAAALnvUqFw8AAA==";
    i32 slot = web_img_decode(e, k_bmp_uri, (const u8 *)k_bmp_uri, sizeof(k_bmp_uri) - 1);
    assert(slot >= 0 && e->images[slot].valid && e->images[slot].w == 2 && e->images[slot].h == 2);

    free(px); free(e); free(sec);
    printf("  [PASS] Security engine (SOP/CSP/HSTS/Mixed/Tracker/CORS/Cookies/Storage) + BMP decode\n");
}

static char g_mock_clip[256];
static usize g_mock_clip_len = 0;
static bool mock_clip_write(void *ctx, const char *data, usize len) {
    (void)ctx;
    if (len >= sizeof(g_mock_clip)) len = sizeof(g_mock_clip) - 1;
    memcpy(g_mock_clip, data, len);
    g_mock_clip[len] = 0;
    g_mock_clip_len = len;
    return true;
}
static i64 mock_clip_read(void *ctx, char *out, usize cap) {
    (void)ctx;
    usize n = g_mock_clip_len < cap - 1 ? g_mock_clip_len : cap - 1;
    memcpy(out, g_mock_clip, n);
    out[n] = 0;
    return (i64)n;
}

static void test_js_navigator_clipboard(void) {
    WebEngine *e = (WebEngine *)calloc(1, sizeof(WebEngine));
    WebSecurity *sec = (WebSecurity *)calloc(1, sizeof(WebSecurity));
    JsVm *vm = (JsVm *)calloc(1, sizeof(JsVm));
    assert(e && sec && vm);
    JsHostCallbacks host;
    memset(&host, 0, sizeof(host));
    host.clip_read_fn = mock_clip_read;
    host.clip_write_fn = mock_clip_write;

    /* Secure context (https://) allows writeText / readText */
    web_engine_reset(e, 800, 600, false);
    web_strcpy(e->base_href, "https://app.olive.test/", sizeof(e->base_href));
    web_sec_init(sec);
    js_vm_init(vm, e, sec, &host);
    static const char k_ok[] =
        "let res = '';"
        "navigator.clipboard.writeText('clip-js-ok');"
        "navigator.clipboard.readText().then(t => { res = t; });"
        "res;";
    JsVal v = js_vm_eval(vm, k_ok, sizeof(k_ok) - 1, "clip");
    char out[64];
    js_val_to_cstr(vm, v, out, sizeof(out));
    assert(strcmp(out, "clip-js-ok") == 0);

    /* Insecure context (http://) rejects clipboard access */
    web_strcpy(e->base_href, "http://insecure.olive.test/", sizeof(e->base_href));
    js_vm_reset(vm);
    static const char k_deny[] =
        "let denied = false;"
        "navigator.clipboard.readText().catch(() => { denied = true; });"
        "denied;";
    v = js_vm_eval(vm, k_deny, sizeof(k_deny) - 1, "clip_deny");
    js_val_to_cstr(vm, v, out, sizeof(out));
    assert(strcmp(out, "true") == 0);

    free(vm); free(sec); free(e);
    printf("  [PASS] JS navigator.clipboard (HTTPS allowed, HTTP rejected)\n");
}

int main(void) {
    printf("[WEB-TEST] Running HTML5 + CSS3/CSS4 + JS + Security engine unit tests...\n");
    test_html5_parser_and_entities();
    test_css_cascade_vars_color_media();
    test_layout_flex_grid_table_details();
    test_bugfix_regressions();
    test_js_engine_language();
    test_js_dom_events_canvas_timers();
    test_browser_security_and_image_decode();
    test_js_navigator_clipboard();
    printf("[WEB-TEST] ALL CHECKS PASSED\n");
    return 0;
}
