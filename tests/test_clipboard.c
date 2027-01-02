#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <olive/clipboard.h>

int main(void) {
    printf("[CLIP-TEST] Running system clipboard unit tests...\n");
    OliveClipStore *st = (OliveClipStore *)calloc(1, sizeof(OliveClipStore));
    assert(st != NULL);

    /* 1. Init & empty behavior */
    clip_init(st);
    u32 seq = 0, cnt = 0, alen = 0;
    clip_info(st, 0, &seq, &cnt, &alen);
    assert(seq == 0 && cnt == 0 && alen == 0);
    char buf[OLIVE_CLIP_MAX_DATA + 64];
    char mime[OLIVE_CLIP_MIME_MAX];
    u32 flags = 0;
    assert(clip_get(st, 0, buf, sizeof(buf), mime, sizeof(mime), &flags, &seq, 0) == OLIVE_ERR_NOTFOUND);
    assert(clip_set(st, "", 0, "text/plain", 0, 1, 1000, &seq) == OLIVE_ERR_INVAL);

    /* 2. Set / get & MIME sanitization */
    assert(clip_set(st, "hello world", 11, "TEXT/HTML; charset=utf-8", 0, 2, 1000000000ULL, &seq) == OLIVE_OK);
    assert(seq == 1);
    i64 got = clip_get(st, 0, buf, sizeof(buf), mime, sizeof(mime), &flags, &seq, 2000000000ULL);
    assert(got == 11 && strcmp(buf, "hello world") == 0 && strcmp(mime, "text/html") == 0 && flags == 0 && seq == 1);

    clip_sanitize_mime("bad\r\nmime", mime, sizeof(mime));
    assert(strcmp(mime, "text/plain") == 0);
    clip_sanitize_mime("a/b/c", mime, sizeof(mime));
    assert(strcmp(mime, "text/plain") == 0);
    clip_sanitize_mime("/plain", mime, sizeof(mime));
    assert(strcmp(mime, "text/plain") == 0);
    clip_sanitize_mime("text/", mime, sizeof(mime));
    assert(strcmp(mime, "text/plain") == 0);
    clip_sanitize_mime("Text/URI-List", mime, sizeof(mime));
    assert(strcmp(mime, "text/uri-list") == 0);

    /* 3. Deduplication promotes existing non-sensitive entry */
    assert(clip_set(st, "second", 6, "text/plain", 0, 3, 3000000000ULL, &seq) == OLIVE_OK);
    assert(clip_set(st, "hello world", 11, "text/html", 0, 4, 4000000000ULL, &seq) == OLIVE_OK);
    clip_info(st, 4000000000ULL, &seq, &cnt, &alen);
    assert(cnt == 2 && alen == 11);
    assert(clip_get(st, 0, buf, sizeof(buf), mime, sizeof(mime), &flags, &seq, 4000000000ULL) == 11);
    assert(strcmp(buf, "hello world") == 0);

    /* 4. Pinning & 16-entry ring eviction preserves pinned entry */
    assert(clip_select(st, 1, OLIVE_CLIP_SEL_PIN, 4000000000ULL) == OLIVE_OK); /* pin "second" */
    for (int i = 0; i < 20; i++) {
        char item[32];
        int n = snprintf(item, sizeof(item), "entry-%02d", i);
        assert(clip_set(st, item, (usize)n, "text/plain", 0, 1, 5000000000ULL + (u64)i * 1000000ULL, &seq) == OLIVE_OK);
    }
    clip_info(st, 6000000000ULL, &seq, &cnt, &alen);
    assert(cnt == OLIVE_CLIP_HIST_MAX);
    bool found_pinned = false;
    for (u32 i = 0; i < cnt; i++) {
        assert(clip_get(st, i, buf, sizeof(buf), mime, sizeof(mime), &flags, &seq, 6000000000ULL) > 0);
        if (strcmp(buf, "second") == 0 && (flags & OLIVE_CLIP_FLAG_PINNED)) found_pinned = true;
    }
    assert(found_pinned);

    /* 5. Sensitive item: masked preview, no pin, no dedup, 30s TTL expiry + zero scrub */
    clip_clear(st, true);
    u64 t0 = 100ULL * 1000000000ULL;
    assert(clip_set(st, "s3cr3t-tok", 10, "text/plain", OLIVE_CLIP_FLAG_SENSITIVE | OLIVE_CLIP_FLAG_PINNED, 5, t0, &seq) == OLIVE_OK);
    assert(clip_set(st, "s3cr3t-tok", 10, "text/plain", OLIVE_CLIP_FLAG_SENSITIVE, 5, t0 + 1000ULL, &seq) == OLIVE_OK);
    clip_info(st, t0 + 2000ULL, &seq, &cnt, &alen);
    assert(cnt == 2); /* no dedup for sensitive */
    assert(clip_select(st, 0, OLIVE_CLIP_SEL_PIN, t0 + 2000ULL) == OLIVE_ERR_INVAL); /* unpinnable */

    OliveClipMeta meta[OLIVE_CLIP_HIST_MAX];
    assert(clip_list(st, meta, OLIVE_CLIP_HIST_MAX, t0 + 5ULL * 1000000000ULL) == 2);
    assert(strcmp(meta[0].preview, "[Sensitive - hidden]") == 0);
    assert(meta[0].ttl_left_sec >= 24 && meta[0].ttl_left_sec <= 26);

    /* Expire after 30s TTL and verify raw entry memory was scrubbed */
    assert(clip_expire(st, t0 + OLIVE_CLIP_SENSITIVE_TTL_NS + 10000ULL) == 2);
    clip_info(st, t0 + OLIVE_CLIP_SENSITIVE_TTL_NS + 10000ULL, &seq, &cnt, &alen);
    assert(cnt == 0);
    for (usize i = 0; i < 16; i++) assert(st->entries[0].data[i] == 0);

    /* 6. Select promote / delete & clamping max size */
    char big[OLIVE_CLIP_MAX_DATA + 128];
    memset(big, 'A', sizeof(big));
    assert(clip_set(st, big, sizeof(big), "text/plain", 0, 1, t0, &seq) == OLIVE_OK);
    assert(clip_get(st, 0, buf, sizeof(buf), NULL, 0, NULL, NULL, t0) == (i64)OLIVE_CLIP_MAX_DATA);
    assert(clip_set(st, "alpha\nbeta\tgamma", 16, "text/plain", 0, 2, t0, &seq) == OLIVE_OK);
    assert(clip_list(st, meta, OLIVE_CLIP_HIST_MAX, t0) == 2);
    assert(strcmp(meta[0].preview, "alpha beta gamma") == 0);
    assert(clip_select(st, 1, OLIVE_CLIP_SEL_PROMOTE, t0) == OLIVE_OK);
    assert(clip_get(st, 0, buf, sizeof(buf), NULL, 0, NULL, NULL, t0) == (i64)OLIVE_CLIP_MAX_DATA);
    assert(clip_select(st, 0, OLIVE_CLIP_SEL_DELETE, t0) == OLIVE_OK);
    assert(clip_list(st, meta, OLIVE_CLIP_HIST_MAX, t0) == 1);

    /* 7. Small output buffer truncation safety */
    assert(clip_get(st, 0, buf, 6, NULL, 0, NULL, NULL, t0) == 5);
    assert(strcmp(buf, "alpha") == 0);

    free(st);
    printf("[CLIP-TEST] ALL CHECKS PASSED\n");
    return 0;
}
