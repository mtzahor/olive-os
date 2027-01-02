#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
#include "web_engine.h"
#include "web_sec.h"
#include "web_js.h"

static WebEngine   *g_eng = NULL;
static WebSecurity *g_sec = NULL;
static JsVm        *g_js  = NULL;
static u32         *g_px  = NULL;

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    if (!g_eng) {
        g_eng = (WebEngine *)calloc(1, sizeof(WebEngine));
        g_sec = (WebSecurity *)calloc(1, sizeof(WebSecurity));
        g_js  = (JsVm *)calloc(1, sizeof(JsVm));
        g_px  = (u32 *)calloc(WEB_IMG_PX_POOL_CAP / sizeof(u32), sizeof(u32));
        if (!g_eng || !g_sec || !g_js || !g_px) return 0;
    }
    if (size == 0 || size > 32768) return 0;

    u8 mode = data[0];
    bool dark = (mode & 1U) != 0;
    i32 vw = 320 + (i32)(mode % 8) * 120;
    g_eng->image_pixels = g_px;
    g_eng->image_px_cap = (u32)(WEB_IMG_PX_POOL_CAP / sizeof(u32));
    web_engine_reset(g_eng, vw, 600, dark);
    web_strcpy(g_eng->base_href, "https://fuzz.olive.test/", sizeof(g_eng->base_href));
    web_sec_init(g_sec);
    web_sec_reset_page(g_sec, "https://fuzz.olive.test/");
    web_css_load_ua(g_eng);

    if ((mode & 0x0C) == 0x04) {
        /* Direct JS fuzzing with strict step budget */
        js_vm_init(g_js, g_eng, g_sec, NULL);
        g_js->step_budget = 10000U;
        (void)js_vm_eval(g_js, (const char *)(data + 1), size - 1, "fuzz.js");
    } else if ((mode & 0x0C) == 0x08) {
        /* Direct CSP / Cookie / Origin / Image decode fuzzing */
        char hdr[512];
        usize hlen = size - 1 < sizeof(hdr) - 1 ? size - 1 : sizeof(hdr) - 1;
        web_memcpy(hdr, data + 1, hlen);
        hdr[hlen] = 0;
        web_csp_parse(&g_sec->active_csp, hdr);
        (void)web_csp_allow(g_sec, WEB_CSP_SCRIPT, "https://evil.example/x.js", false, false);
        (void)web_sec_cookie_set(g_sec, "https://fuzz.olive.test/", hdr, false);
        (void)web_sec_url_safe_nav(hdr);
        (void)web_img_decode(g_eng, "fuzz://img", data + 1, size - 1);
    } else {
        /* Full HTML5 + CSS3 + JS DOM + layout fuzzing */
        web_parse_html(g_eng, (const char *)(data + 1), size - 1);
        for (u32 i = 0; i < g_eng->inline_sheet_cnt; i++) {
            web_parse_css(g_eng, g_eng->text_pool + g_eng->inline_sheets[i].off,
                          g_eng->inline_sheets[i].len, 1);
        }
        web_compute_styles(g_eng, (mode & 2U) ? (i32)(g_eng->node_cnt / 2) : WEB_NODE_NONE);
        web_layout_and_paint(g_eng, NULL, NULL);
        if (g_eng->script_cnt > 0) {
            js_vm_init(g_js, g_eng, g_sec, NULL);
            g_js->step_budget = 10000U;
            js_vm_run_page_scripts(g_js, NULL, NULL);
            if (g_js->dom_dirty) {
                web_compute_styles(g_eng, WEB_NODE_NONE);
                web_layout_and_paint(g_eng, NULL, NULL);
            }
        }
        (void)web_hit_test_link(g_eng, vw / 2, 100);
        (void)web_hit_test_node(g_eng, vw / 2, 100);
    }
    return 0;
}
