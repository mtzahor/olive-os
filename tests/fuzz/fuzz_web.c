#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
#include "web_engine.h"

static WebEngine *g_eng = NULL;

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    if (!g_eng) {
        g_eng = (WebEngine *)calloc(1, sizeof(WebEngine));
        if (!g_eng) return 0;
    }
    if (size == 0 || size > 32768) return 0;

    bool dark = (data[0] & 1U) != 0;
    i32 vw = 320 + (i32)(data[0] % 8) * 120;
    web_engine_reset(g_eng, vw, 600, dark);
    web_css_load_ua(g_eng);
    web_parse_html(g_eng, (const char *)(data + 1), size - 1);
    for (u32 i = 0; i < g_eng->inline_sheet_cnt; i++) {
        web_parse_css(g_eng, g_eng->text_pool + g_eng->inline_sheets[i].off,
                      g_eng->inline_sheets[i].len, 1);
    }
    web_compute_styles(g_eng, (data[0] & 2U) ? (i32)(g_eng->node_cnt / 2) : WEB_NODE_NONE);
    web_layout_and_paint(g_eng, NULL, NULL);
    (void)web_hit_test_link(g_eng, vw / 2, 100);
    (void)web_hit_test_node(g_eng, vw / 2, 100);
    return 0;
}
