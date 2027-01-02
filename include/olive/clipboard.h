#pragma once

#include <olive/types.h>
#include <olive/syscall.h>

/* Freestanding, security-hardened system clipboard engine for Olive OS.
 * Supports up to 16 history entries (up to 8 KiB each), sanitized MIME types,
 * deduplication, pinning, sensitive 30-second TTL with volatile zero-scrubbing,
 * and masked previews. Pure integer C11, ZERO libc, ZERO float/double. */

#define OLIVE_CLIP_HIST_MAX          16U
#define OLIVE_CLIP_MAX_DATA          8192U
#define OLIVE_CLIP_MIME_MAX          32U
#define OLIVE_CLIP_PREVIEW_MAX       64U
#define OLIVE_CLIP_SENSITIVE_TTL_NS  (30ULL * 1000000000ULL)

#define OLIVE_CLIP_FLAG_SENSITIVE    (1U << 0)
#define OLIVE_CLIP_FLAG_PINNED       (1U << 1)

#define OLIVE_CLIP_SRC_SYSTEM        0xFFFFFFFFU

#define OLIVE_CLIP_SEL_PROMOTE       0U
#define OLIVE_CLIP_SEL_PIN           1U
#define OLIVE_CLIP_SEL_DELETE        2U

typedef struct {
    u32  seq;
    u32  len;
    u32  flags;
    u32  source_app;
    u64  created_ns;
    u64  expires_ns; /* 0 = no expiry */
    char mime[OLIVE_CLIP_MIME_MAX];
    char data[OLIVE_CLIP_MAX_DATA + 1U];
} OliveClipEntry;

typedef struct {
    u32  seq;
    u32  len;
    u32  flags;
    u32  source_app;
    u32  age_sec;
    u32  ttl_left_sec; /* 0 if non-expiring */
    char mime[OLIVE_CLIP_MIME_MAX];
    char preview[OLIVE_CLIP_PREVIEW_MAX];
} OliveClipMeta;

typedef struct {
    u32            next_seq;
    u32            count;
    OliveClipEntry entries[OLIVE_CLIP_HIST_MAX];
} OliveClipStore;

static inline void clip_scrub_mem(void *p, usize n) {
    if (!p || n == 0) return;
    volatile u8 *vp = (volatile u8 *)p;
    for (usize i = 0; i < n; i++) vp[i] = 0;
}

void  clip_init(OliveClipStore *st);
void  clip_sanitize_mime(const char *in, char *out, usize cap);
void  clip_format_preview(const OliveClipEntry *e, char *out, usize cap);
u32   clip_expire(OliveClipStore *st, u64 now_ns);
i64   clip_set(OliveClipStore *st, const char *data, usize len, const char *mime,
               u32 flags, u32 source_app, u64 now_ns, u32 *out_seq);
i64   clip_get(OliveClipStore *st, u32 idx, char *out, usize cap,
               char *mime_out, usize mime_cap, u32 *out_flags, u32 *out_seq,
               u64 now_ns);
u32   clip_list(OliveClipStore *st, OliveClipMeta *out, u32 max_items, u64 now_ns);
i64   clip_select(OliveClipStore *st, u32 idx, u32 action, u64 now_ns);
void  clip_clear(OliveClipStore *st, bool all_history);
void  clip_info(OliveClipStore *st, u64 now_ns, u32 *out_seq, u32 *out_count, u32 *out_len);
