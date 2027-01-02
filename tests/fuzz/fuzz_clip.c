#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <olive/clipboard.h>

static OliveClipStore *g_st = NULL;

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    if (!g_st) {
        g_st = (OliveClipStore *)calloc(1, sizeof(OliveClipStore));
        if (!g_st) return 0;
        clip_init(g_st);
    }
    if (size < 2) return 0;

    u8 op = data[0] % 6U;
    u64 now_ns = (u64)data[1] * 1000000000ULL;
    const char *pay = (const char *)(data + 2);
    usize plen = size - 2;

    char mime[OLIVE_CLIP_MIME_MAX];
    char out[256];
    OliveClipMeta meta[OLIVE_CLIP_HIST_MAX];
    u32 seq = 0, cnt = 0, alen = 0, flags = 0;

    switch (op) {
    case 0: {
        char mime_in[64];
        usize ml = plen < sizeof(mime_in) - 1U ? plen : sizeof(mime_in) - 1U;
        if (ml > 0) memcpy(mime_in, pay, ml);
        mime_in[ml] = '\0';
        clip_sanitize_mime(mime_in, mime, sizeof(mime));
        (void)clip_set(g_st, pay, plen, (data[1] & 4U) ? mime_in : mime,
                       (data[1] & 3U), (u32)data[0], now_ns, &seq);
        break;
    }
    case 1:
        (void)clip_get(g_st, (u32)(data[1] % (OLIVE_CLIP_HIST_MAX + 2U)),
                       out, sizeof(out), mime, sizeof(mime), &flags, &seq, now_ns);
        break;
    case 2:
        (void)clip_list(g_st, meta, OLIVE_CLIP_HIST_MAX, now_ns);
        break;
    case 3:
        (void)clip_select(g_st, (u32)(data[1] % (OLIVE_CLIP_HIST_MAX + 2U)),
                          (u32)(data[0] % 4U), now_ns);
        break;
    case 4:
        clip_clear(g_st, (data[1] & 1U) != 0);
        break;
    default:
        (void)clip_expire(g_st, now_ns);
        clip_info(g_st, now_ns, &seq, &cnt, &alen);
        break;
    }
    return 0;
}
