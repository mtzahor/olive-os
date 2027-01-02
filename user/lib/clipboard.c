#include <olive/clipboard.h>

/* Freestanding system clipboard engine (zero libc, zero float/double,
 * zero unsafe C APIs, zero >16B struct value assignment). */

static void clip_zero(void *p, usize n) {
    u8 *b = (u8 *)p;
    for (usize i = 0; i < n; i++) b[i] = 0;
}

static void clip_memcpy(void *dst, const void *src, usize n) {
    u8 *d = (u8 *)dst;
    const u8 *s = (const u8 *)src;
    if (d == s || n == 0) return;
    if (d < s) {
        for (usize i = 0; i < n; i++) d[i] = s[i];
    } else {
        for (usize i = n; i > 0; i--) d[i - 1U] = s[i - 1U];
    }
}

static usize clip_strlen(const char *s) {
    usize n = 0;
    if (!s) return 0;
    while (s[n]) n++;
    return n;
}

static void clip_strcpy(char *dst, const char *src, usize cap) {
    if (!dst || cap == 0) return;
    usize i = 0;
    if (src) {
        while (src[i] && i + 1U < cap) {
            dst[i] = src[i];
            i++;
        }
    }
    dst[i] = 0;
}

static bool clip_streq(const char *a, const char *b) {
    if (!a || !b) return false;
    while (*a && *b) {
        if (*a != *b) return false;
        a++; b++;
    }
    return *a == 0 && *b == 0;
}

static bool clip_bytes_eq(const char *a, const char *b, usize n) {
    for (usize i = 0; i < n; i++) {
        if (a[i] != b[i]) return false;
    }
    return true;
}

static char clip_lower(char c) {
    return (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c;
}

static bool clip_mime_char_ok(char c) {
    return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
           c == '.' || c == '+' || c == '-';
}

static void clip_entry_scrub(OliveClipEntry *e) {
    clip_scrub_mem(e->data, sizeof(e->data));
    clip_scrub_mem(e->mime, sizeof(e->mime));
    e->seq = 0;
    e->len = 0;
    e->flags = 0;
    e->source_app = 0;
    e->created_ns = 0;
    e->expires_ns = 0;
}

static void clip_entry_move(OliveClipEntry *dst, const OliveClipEntry *src) {
    if (dst == src) return;
    dst->seq = src->seq;
    dst->len = src->len;
    dst->flags = src->flags;
    dst->source_app = src->source_app;
    dst->created_ns = src->created_ns;
    dst->expires_ns = src->expires_ns;
    clip_memcpy(dst->mime, src->mime, OLIVE_CLIP_MIME_MAX);
    usize n = src->len;
    if (n > OLIVE_CLIP_MAX_DATA) n = OLIVE_CLIP_MAX_DATA;
    clip_memcpy(dst->data, src->data, n);
    dst->data[n] = 0;
    if (n + 1U < sizeof(dst->data)) {
        clip_zero(dst->data + n + 1U, sizeof(dst->data) - (n + 1U));
    }
}

void clip_init(OliveClipStore *st) {
    if (!st) return;
    clip_scrub_mem(st, sizeof(*st));
    st->next_seq = 1U;
    st->count = 0U;
}

void clip_sanitize_mime(const char *in, char *out, usize cap) {
    if (!out || cap == 0) return;
    if (!in || !in[0]) {
        clip_strcpy(out, "text/plain", cap);
        return;
    }
    /* Skip leading whitespace */
    usize i = 0;
    while (in[i] == ' ' || in[i] == '\t') i++;

    char tmp[OLIVE_CLIP_MIME_MAX];
    usize p = 0;
    u32 slashes = 0;
    usize slash_pos = 0;
    bool valid = true;

    while (in[i] && in[i] != ';' && in[i] != ' ' && in[i] != '\t') {
        char c = clip_lower(in[i]);
        if (c == '/') {
            slashes++;
            slash_pos = p;
            if (slashes > 1U) { valid = false; break; }
        } else if (!clip_mime_char_ok(c)) {
            valid = false;
            break;
        }
        if (p + 1U >= sizeof(tmp)) { valid = false; break; }
        tmp[p++] = c;
        i++;
    }
    tmp[p] = 0;

    if (!valid || slashes != 1U || slash_pos == 0U || slash_pos + 1U >= p) {
        clip_strcpy(out, "text/plain", cap);
        return;
    }
    clip_strcpy(out, tmp, cap);
}

void clip_format_preview(const OliveClipEntry *e, char *out, usize cap) {
    if (!out || cap == 0) return;
    out[0] = 0;
    if (!e) return;
    if (e->flags & OLIVE_CLIP_FLAG_SENSITIVE) {
        clip_strcpy(out, "[Sensitive - hidden]", cap);
        return;
    }
    usize n = e->len;
    if (n > OLIVE_CLIP_MAX_DATA) n = OLIVE_CLIP_MAX_DATA;
    usize p = 0;
    bool prev_space = true;
    for (usize i = 0; i < n && p + 1U < cap; i++) {
        u8 ch = (u8)e->data[i];
        if (ch == '\r' || ch == '\n' || ch == '\t' || ch == ' ') {
            if (!prev_space) {
                out[p++] = ' ';
                prev_space = true;
            }
        } else if (ch >= 0x20U && ch < 0x7FU) {
            out[p++] = (char)ch;
            prev_space = false;
        } else {
            out[p++] = '.';
            prev_space = false;
        }
    }
    while (p > 0 && out[p - 1U] == ' ') p--;
    out[p] = 0;
    if (p == 0 && e->len > 0) clip_strcpy(out, "(whitespace)", cap);
}

static void clip_remove_at(OliveClipStore *st, u32 idx) {
    if (!st || idx >= st->count || st->count > OLIVE_CLIP_HIST_MAX) return;
    u32 cnt = st->count;
    for (u32 i = idx; i + 1U < cnt; i++) {
        clip_entry_move(&st->entries[i], &st->entries[i + 1U]);
    }
    clip_entry_scrub(&st->entries[cnt - 1U]);
    st->count = cnt - 1U;
}

static void clip_promote_at(OliveClipStore *st, u32 idx, u64 now_ns, u32 *out_seq) {
    if (!st || idx >= st->count || st->count > OLIVE_CLIP_HIST_MAX) return;
    u32 new_seq = st->next_seq++;
    if (st->next_seq == 0) st->next_seq = 1U;
    if (idx == 0U) {
        st->entries[0].seq = new_seq;
        if (now_ns != 0) st->entries[0].created_ns = now_ns;
        if (out_seq) *out_seq = new_seq;
        return;
    }
    /* Copy entry via static-free local? Keep stack small: copy metadata + byte shift */
    u32 saved_len = st->entries[idx].len;
    u32 saved_flags = st->entries[idx].flags;
    u32 saved_src = st->entries[idx].source_app;
    u64 saved_exp = st->entries[idx].expires_ns;
    char saved_mime[OLIVE_CLIP_MIME_MAX];
    clip_memcpy(saved_mime, st->entries[idx].mime, OLIVE_CLIP_MIME_MAX);
    if (saved_len > OLIVE_CLIP_MAX_DATA) saved_len = OLIVE_CLIP_MAX_DATA;

    /* Copy data to scratch without allocating 8 KiB on a 64 KiB Ring 3 stack:
     * rotate in-place in 256-byte chunks. */
    u8 chunk[256];
    for (u32 off = 0; off < saved_len; off += (u32)sizeof(chunk)) {
        u32 take = saved_len - off;
        if (take > (u32)sizeof(chunk)) take = (u32)sizeof(chunk);
        clip_memcpy(chunk, st->entries[idx].data + off, take);
        for (u32 i = idx; i > 0U; i--) {
            clip_memcpy(st->entries[i].data + off, st->entries[i - 1U].data + off, take);
        }
        clip_memcpy(st->entries[0].data + off, chunk, take);
    }
    clip_scrub_mem(chunk, sizeof(chunk));

    /* Shift metadata down */
    for (u32 i = idx; i > 0U; i--) {
        OliveClipEntry *d = &st->entries[i];
        const OliveClipEntry *s = &st->entries[i - 1U];
        d->seq = s->seq;
        d->len = s->len;
        d->flags = s->flags;
        d->source_app = s->source_app;
        d->created_ns = s->created_ns;
        d->expires_ns = s->expires_ns;
        clip_memcpy(d->mime, s->mime, OLIVE_CLIP_MIME_MAX);
        u32 sl = s->len <= OLIVE_CLIP_MAX_DATA ? s->len : OLIVE_CLIP_MAX_DATA;
        d->data[sl] = 0;
        if (sl + 1U < sizeof(d->data)) clip_scrub_mem(d->data + sl + 1U, sizeof(d->data) - (sl + 1U));
    }

    OliveClipEntry *top = &st->entries[0];
    top->seq = new_seq;
    top->len = saved_len;
    top->flags = saved_flags;
    top->source_app = saved_src;
    top->created_ns = now_ns;
    top->expires_ns = saved_exp;
    clip_memcpy(top->mime, saved_mime, OLIVE_CLIP_MIME_MAX);
    top->data[saved_len] = 0;
    if (saved_len + 1U < sizeof(top->data)) {
        clip_scrub_mem(top->data + saved_len + 1U, sizeof(top->data) - (saved_len + 1U));
    }
    if (out_seq) *out_seq = new_seq;
}

u32 clip_expire(OliveClipStore *st, u64 now_ns) {
    if (!st || st->count == 0U) return 0U;
    if (st->count > OLIVE_CLIP_HIST_MAX) st->count = OLIVE_CLIP_HIST_MAX;
    u32 expired = 0U;
    u32 i = 0U;
    while (i < st->count) {
        OliveClipEntry *e = &st->entries[i];
        if (e->expires_ns != 0ULL && now_ns >= e->expires_ns) {
            clip_remove_at(st, i);
            expired++;
        } else {
            i++;
        }
    }
    return expired;
}

i64 clip_set(OliveClipStore *st, const char *data, usize len, const char *mime,
             u32 flags, u32 source_app, u64 now_ns, u32 *out_seq) {
    if (!st || !data || len == 0U) return OLIVE_ERR_INVAL;
    if (st->count > OLIVE_CLIP_HIST_MAX) st->count = OLIVE_CLIP_HIST_MAX;
    (void)clip_expire(st, now_ns);

    if (len > OLIVE_CLIP_MAX_DATA) len = OLIVE_CLIP_MAX_DATA;
    char smime[OLIVE_CLIP_MIME_MAX];
    clip_sanitize_mime(mime, smime, sizeof(smime));

    /* Sensitive entries may never be pinned */
    u32 eff_flags = flags & (OLIVE_CLIP_FLAG_SENSITIVE | OLIVE_CLIP_FLAG_PINNED);
    if (eff_flags & OLIVE_CLIP_FLAG_SENSITIVE) {
        eff_flags &= ~OLIVE_CLIP_FLAG_PINNED;
    }

    /* Deduplicate non-sensitive identical (mime, data) by promoting to index 0 */
    if ((eff_flags & OLIVE_CLIP_FLAG_SENSITIVE) == 0U) {
        for (u32 i = 0U; i < st->count; i++) {
            const OliveClipEntry *e = &st->entries[i];
            if ((e->flags & OLIVE_CLIP_FLAG_SENSITIVE) != 0U) continue;
            if (e->len == (u32)len && clip_streq(e->mime, smime) &&
                clip_bytes_eq(e->data, data, len)) {
                st->entries[i].source_app = source_app;
                clip_promote_at(st, i, now_ns, out_seq);
                return OLIVE_OK;
            }
        }
    }

    /* Choose eviction slot if history is full (prefer oldest unpinned) */
    if (st->count >= OLIVE_CLIP_HIST_MAX) {
        i32 evict = -1;
        for (i32 i = (i32)st->count - 1; i >= 0; i--) {
            if ((st->entries[i].flags & OLIVE_CLIP_FLAG_PINNED) == 0U) {
                evict = i;
                break;
            }
        }
        if (evict < 0) evict = (i32)st->count - 1;
        clip_remove_at(st, (u32)evict);
    }

    /* Shift entries down by 1 and write new entry at index 0 */
    for (u32 i = st->count; i > 0U; i--) {
        clip_entry_move(&st->entries[i], &st->entries[i - 1U]);
    }
    st->count++;

    u32 new_seq = st->next_seq++;
    if (st->next_seq == 0) st->next_seq = 1U;

    OliveClipEntry *top = &st->entries[0];
    clip_entry_scrub(top);
    top->seq = new_seq;
    top->len = (u32)len;
    top->flags = eff_flags;
    top->source_app = source_app;
    top->created_ns = now_ns;
    top->expires_ns = (eff_flags & OLIVE_CLIP_FLAG_SENSITIVE)
                      ? (now_ns + OLIVE_CLIP_SENSITIVE_TTL_NS) : 0ULL;
    clip_memcpy(top->mime, smime, clip_strlen(smime) + 1U);
    clip_memcpy(top->data, data, len);
    top->data[len] = 0;

    if (out_seq) *out_seq = new_seq;
    return OLIVE_OK;
}

i64 clip_get(OliveClipStore *st, u32 idx, char *out, usize cap,
             char *mime_out, usize mime_cap, u32 *out_flags, u32 *out_seq,
             u64 now_ns) {
    if (!st) return OLIVE_ERR_INVAL;
    (void)clip_expire(st, now_ns);
    if (idx >= st->count || st->count > OLIVE_CLIP_HIST_MAX) return OLIVE_ERR_NOTFOUND;
    const OliveClipEntry *e = &st->entries[idx];
    if (mime_out && mime_cap > 0U) clip_strcpy(mime_out, e->mime, mime_cap);
    if (out_flags) *out_flags = e->flags;
    if (out_seq) *out_seq = e->seq;

    usize n = e->len;
    if (n > OLIVE_CLIP_MAX_DATA) n = OLIVE_CLIP_MAX_DATA;
    if (out && cap > 0U) {
        usize copy = n < (cap - 1U) ? n : (cap - 1U);
        if (copy > 0U) clip_memcpy(out, e->data, copy);
        out[copy] = 0;
        return (i64)copy;
    }
    return (i64)n;
}

u32 clip_list(OliveClipStore *st, OliveClipMeta *out, u32 max_items, u64 now_ns) {
    if (!st || !out || max_items == 0U) return 0U;
    (void)clip_expire(st, now_ns);
    u32 cnt = st->count;
    if (cnt > OLIVE_CLIP_HIST_MAX) cnt = OLIVE_CLIP_HIST_MAX;
    if (cnt > max_items) cnt = max_items;
    for (u32 i = 0U; i < cnt; i++) {
        const OliveClipEntry *e = &st->entries[i];
        OliveClipMeta *m = &out[i];
        clip_zero(m, sizeof(*m));
        m->seq = e->seq;
        m->len = e->len;
        m->flags = e->flags;
        m->source_app = e->source_app;
        if (now_ns >= e->created_ns) {
            m->age_sec = (u32)((now_ns - e->created_ns) / 1000000000ULL);
        }
        if (e->expires_ns != 0ULL && e->expires_ns > now_ns) {
            m->ttl_left_sec = (u32)(((e->expires_ns - now_ns) + 999999999ULL) / 1000000000ULL);
        }
        clip_strcpy(m->mime, e->mime, sizeof(m->mime));
        clip_format_preview(e, m->preview, sizeof(m->preview));
    }
    return cnt;
}

i64 clip_select(OliveClipStore *st, u32 idx, u32 action, u64 now_ns) {
    if (!st) return OLIVE_ERR_INVAL;
    (void)clip_expire(st, now_ns);
    if (idx >= st->count || st->count > OLIVE_CLIP_HIST_MAX) return OLIVE_ERR_NOTFOUND;
    if (action == OLIVE_CLIP_SEL_PROMOTE) {
        u32 seq = 0;
        clip_promote_at(st, idx, now_ns, &seq);
        return OLIVE_OK;
    }
    if (action == OLIVE_CLIP_SEL_PIN) {
        if (st->entries[idx].flags & OLIVE_CLIP_FLAG_SENSITIVE) return OLIVE_ERR_INVAL;
        st->entries[idx].flags ^= OLIVE_CLIP_FLAG_PINNED;
        return OLIVE_OK;
    }
    if (action == OLIVE_CLIP_SEL_DELETE) {
        clip_remove_at(st, idx);
        return OLIVE_OK;
    }
    return OLIVE_ERR_INVAL;
}

void clip_clear(OliveClipStore *st, bool all_history) {
    if (!st) return;
    if (st->count > OLIVE_CLIP_HIST_MAX) st->count = OLIVE_CLIP_HIST_MAX;
    if (all_history) {
        for (u32 i = 0U; i < OLIVE_CLIP_HIST_MAX; i++) clip_entry_scrub(&st->entries[i]);
        st->count = 0U;
    } else if (st->count > 0U) {
        clip_remove_at(st, 0U);
    }
}

void clip_info(OliveClipStore *st, u64 now_ns, u32 *out_seq, u32 *out_count, u32 *out_len) {
    if (!st) {
        if (out_seq) *out_seq = 0U;
        if (out_count) *out_count = 0U;
        if (out_len) *out_len = 0U;
        return;
    }
    (void)clip_expire(st, now_ns);
    if (out_seq) *out_seq = (st->count > 0U) ? st->entries[0].seq : 0U;
    if (out_count) *out_count = st->count;
    if (out_len) *out_len = (st->count > 0U) ? st->entries[0].len : 0U;
}
