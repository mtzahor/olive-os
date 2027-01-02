#include "web_engine.h"

/* Pure-integer Block / Inline / Flexbox / Grid / Table Layout Engine & Display List Painter.
 * Zero libc, zero float, bounded recursion, single WebEngine arena. */

typedef struct {
    WebEngine *eng;
    WebTextMeasureFn measure;
    void *mctx;
    i16  cur_link;
    i16  cur_form;
    i16  cur_z;
    i32  list_counter;
    i32  next_abs_y;
    u32  flex_depth;
} LayoutCtx;

/* ==================== Display List Helpers ==================== */

static void dl_push(LayoutCtx *ctx, const WebDisplayCmd *cmd) {
    WebEngine *eng = ctx->eng;
    if (eng->dl_cnt >= WEB_MAX_DL_CMDS) return;
    WebDisplayCmd *d = &eng->dl[eng->dl_cnt];
    *d = *cmd;
    d->z_index = ctx->cur_z;
    d->seq = (u16)eng->dl_cnt;
    eng->dl_cnt++;
}

static void dl_rect(LayoutCtx *ctx, i32 x, i32 y, i32 w, i32 h, u32 col, i32 r, u8 op) {
    if (w <= 0 || h <= 0 || (col >> 24) == 0 || op == 0) return;
    WebDisplayCmd c;
    web_zero(&c, sizeof(c));
    c.kind = (r > 0) ? WEB_DL_RRECT : WEB_DL_RECT;
    c.x = x; c.y = y; c.w = w; c.h = h; c.r = r;
    c.color = col; c.opacity = op;
    dl_push(ctx, &c);
}

static void dl_grad_rrect(LayoutCtx *ctx, i32 x, i32 y, i32 w, i32 h, i32 r, u32 top, u32 bot, u8 op) {
    if (w <= 0 || h <= 0 || op == 0) return;
    WebDisplayCmd c;
    web_zero(&c, sizeof(c));
    c.kind = WEB_DL_GRAD_RRECT;
    c.x = x; c.y = y; c.w = w; c.h = h; c.r = r;
    c.color = top; c.color2 = bot; c.opacity = op;
    dl_push(ctx, &c);
}

static void dl_border(LayoutCtx *ctx, i32 x, i32 y, i32 w, i32 h, i32 r, i32 bw, u32 col, u8 sides, u8 op) {
    if (w <= 0 || h <= 0 || bw <= 0 || (col >> 24) == 0 || op == 0) return;
    WebDisplayCmd c;
    web_zero(&c, sizeof(c));
    c.kind = WEB_DL_BORDER;
    c.x = x; c.y = y; c.w = w; c.h = h; c.r = r;
    c.font_px = bw; c.color = col; c.border_side = sides; c.opacity = op;
    dl_push(ctx, &c);
}

static void dl_shadow(LayoutCtx *ctx, i32 x, i32 y, i32 w, i32 h, i32 r, i32 blur, u32 col, u8 op) {
    if (w <= 0 || h <= 0 || blur <= 0 || (col >> 24) == 0 || op == 0) return;
    WebDisplayCmd c;
    web_zero(&c, sizeof(c));
    c.kind = WEB_DL_SHADOW;
    c.x = x; c.y = y; c.w = w; c.h = h; c.r = r;
    c.font_px = blur; c.color = col; c.opacity = op;
    dl_push(ctx, &c);
}

static void dl_text(LayoutCtx *ctx, i32 x, i32 y, i32 w, i32 h, const WebStyle *st,
                    const char *s, usize len, u32 color_override) {
    if (!s || len == 0) return;
    u32 col = color_override ? color_override : st->color;
    if ((col >> 24) == 0 || st->visibility) return;
    u32 off = web_pool_add(ctx->eng, s, len);
    if (off == 0) return;
    WebDisplayCmd c;
    web_zero(&c, sizeof(c));
    c.kind = WEB_DL_TEXT;
    c.x = x; c.y = y; c.w = w; c.h = h;
    c.font_px = st->font_size > 0 ? st->font_size : 14;
    c.bold = (st->font_weight >= 600) ? 1 : 0;
    c.italic = st->font_italic;
    c.mono = st->font_mono;
    c.color = col;
    c.opacity = st->opacity;
    c.text_off = off;
    c.text_len = (u32)len;
    dl_push(ctx, &c);
}

static void dl_line(LayoutCtx *ctx, i32 x0, i32 y0, i32 x1, i32 y1, i32 thick, u32 col, u8 op) {
    if ((col >> 24) == 0 || op == 0) return;
    WebDisplayCmd c;
    web_zero(&c, sizeof(c));
    c.kind = WEB_DL_LINE;
    c.x = x0; c.y = y0; c.w = x1; c.h = y1; c.r = thick > 0 ? thick : 1;
    c.color = col; c.opacity = op;
    dl_push(ctx, &c);
}

static void dl_circle(LayoutCtx *ctx, i32 cx, i32 cy, i32 rad, u32 col, bool filled, u8 op) {
    if (rad <= 0 || (col >> 24) == 0 || op == 0) return;
    WebDisplayCmd c;
    web_zero(&c, sizeof(c));
    c.kind = WEB_DL_CIRCLE;
    c.x = cx; c.y = cy; c.r = rad; c.w = filled ? 1 : 0;
    c.color = col; c.opacity = op;
    dl_push(ctx, &c);
}

static void dl_clip_push(LayoutCtx *ctx, i32 x, i32 y, i32 w, i32 h) {
    WebDisplayCmd c;
    web_zero(&c, sizeof(c));
    c.kind = WEB_DL_CLIP_PUSH;
    c.x = x; c.y = y; c.w = w; c.h = h;
    dl_push(ctx, &c);
}

static void dl_clip_pop(LayoutCtx *ctx) {
    WebDisplayCmd c;
    web_zero(&c, sizeof(c));
    c.kind = WEB_DL_CLIP_POP;
    dl_push(ctx, &c);
}

static void measure_text(LayoutCtx *ctx, const WebStyle *st, const char *s, usize len, i32 *out_w, i32 *out_h) {
    i32 fpx = st->font_size > 0 ? st->font_size : 14;
    if (ctx->measure) {
        ctx->measure(ctx->mctx, fpx, st->font_weight >= 600, st->font_mono != 0, s, len, out_w, out_h);
        return;
    }
    i32 cw = st->font_mono ? (fpx * 6 / 10) : (fpx * 52 / 100);
    if (cw < 5) cw = 5;
    if (out_w) *out_w = (i32)len * cw;
    if (out_h) *out_h = fpx + 4;
}

static i32 resolve_len_px(WebLen l, i32 avail, i32 vp_w, i32 vp_h, i32 fallback) {
    switch (l.unit) {
    case WEB_UNIT_PX:  return l.val;
    case WEB_UNIT_PCT: return (i32)(((i64)l.val * avail) / 1000LL);
    case WEB_UNIT_VW:  return (i32)(((i64)l.val * vp_w) / 10000LL);
    case WEB_UNIT_VH:  return (i32)(((i64)l.val * vp_h) / 10000LL);
    default:           return fallback;
    }
}

static i32 parse_attr_i32(const WebEngine *eng, i32 node_idx, const char *attr, i32 def) {
    usize vl = 0;
    const char *s = web_node_attr(eng, node_idx, attr, &vl);
    if (!s || vl == 0) return def;
    bool neg = false;
    usize i = 0;
    while (i < vl && web_isspace(s[i])) i++;
    if (i < vl && s[i] == '-') { neg = true; i++; }
    if (i >= vl || !web_isdigit(s[i])) return def;
    i64 v = 0;
    while (i < vl && web_isdigit(s[i])) {
        if (v < 1000000LL) v = v * 10LL + (i64)(s[i] - '0');
        i++;
    }
    return (i32)(neg ? -v : v);
}

static void add_link_rect(LayoutCtx *ctx, i32 node_idx, i32 x, i32 y, i32 w, i32 h, const char *href, usize hlen) {
    WebEngine *eng = ctx->eng;
    if (eng->link_cnt >= WEB_MAX_LINKS || w <= 0 || h <= 0) return;
    WebLink *lk = &eng->links[eng->link_cnt++];
    lk->node_idx = (i16)node_idx;
    lk->x = x; lk->y = y; lk->w = w; lk->h = h;
    usize cl = hlen < sizeof(lk->href) - 1 ? hlen : sizeof(lk->href) - 1;
    web_memcpy(lk->href, href, cl);
    lk->href[cl] = 0;
}

static void add_control(LayoutCtx *ctx, u8 kind, i32 node_idx, i32 x, i32 y, i32 w, i32 h,
                        const char *name, usize nlen, const char *val, usize vlen) {
    WebEngine *eng = ctx->eng;
    if (eng->control_cnt >= WEB_MAX_CONTROLS) return;
    WebControl *ct = &eng->controls[eng->control_cnt++];
    ct->kind = kind;
    ct->node_idx = (i16)node_idx;
    ct->form_node = ctx->cur_form;
    ct->x = x; ct->y = y; ct->w = w; ct->h = h;
    usize nl = nlen < sizeof(ct->name) - 1 ? nlen : sizeof(ct->name) - 1;
    usize vl = vlen < sizeof(ct->value) - 1 ? vlen : sizeof(ct->value) - 1;
    if (name && nl) web_memcpy(ct->name, name, nl);
    ct->name[nl] = 0;
    if (val && vl) web_memcpy(ct->value, val, vl);
    ct->value[vl] = 0;
}

static void transform_text(const WebStyle *st, const char *src, usize len, char *dst, usize cap) {
    usize n = len < cap - 1 ? len : cap - 1;
    bool prev_ws = true;
    for (usize i = 0; i < n; i++) {
        char c = src[i];
        if (st->text_transform == WEB_TT_UPPER) c = web_upper(c);
        else if (st->text_transform == WEB_TT_LOWER) c = web_lower(c);
        else if (st->text_transform == WEB_TT_CAP) {
            if (prev_ws && web_isalpha(c)) c = web_upper(c);
            prev_ws = web_isspace(c) || c == '-';
        }
        dst[i] = c;
    }
    dst[n] = 0;
}

static void draw_box_decor(LayoutCtx *ctx, const WebStyle *st, i32 x, i32 y, i32 w, i32 h) {
    if (st->visibility) return;
    if (st->shadow_blur > 0 && (st->shadow_col >> 24) > 0) {
        dl_shadow(ctx, x + st->shadow_x, y + st->shadow_y, w, h, st->border_radius,
                  st->shadow_blur, st->shadow_col, st->opacity);
    }
    if (st->has_grad) {
        dl_grad_rrect(ctx, x, y, w, h, st->border_radius, st->bg_grad_top, st->bg_grad_bot, st->opacity);
    } else if ((st->bg_color >> 24) > 0) {
        dl_rect(ctx, x, y, w, h, st->bg_color, st->border_radius, st->opacity);
    }
    bool same_b = (st->border_w[0] == st->border_w[1] && st->border_w[1] == st->border_w[2] &&
                   st->border_w[2] == st->border_w[3] &&
                   st->border_col[0] == st->border_col[1] && st->border_col[1] == st->border_col[2] &&
                   st->border_col[2] == st->border_col[3]);
    if (same_b && st->border_w[0] > 0) {
        dl_border(ctx, x, y, w, h, st->border_radius, st->border_w[0], st->border_col[0], 0, st->opacity);
    } else {
        if (st->border_w[WEB_TOP] > 0)
            dl_border(ctx, x, y, w, h, 0, st->border_w[WEB_TOP], st->border_col[WEB_TOP], 1, st->opacity);
        if (st->border_w[WEB_RIGHT] > 0)
            dl_border(ctx, x, y, w, h, 0, st->border_w[WEB_RIGHT], st->border_col[WEB_RIGHT], 2, st->opacity);
        if (st->border_w[WEB_BOTTOM] > 0)
            dl_border(ctx, x, y, w, h, 0, st->border_w[WEB_BOTTOM], st->border_col[WEB_BOTTOM], 4, st->opacity);
        if (st->border_w[WEB_LEFT] > 0)
            dl_border(ctx, x, y, w, h, 0, st->border_w[WEB_LEFT], st->border_col[WEB_LEFT], 8, st->opacity);
    }
}

static i16 alloc_box(LayoutCtx *ctx, i32 node_idx, i32 x, i32 y, i32 w, i32 h) {
    WebEngine *eng = ctx->eng;
    if (eng->box_cnt >= WEB_MAX_BOXES) return -1;
    i16 bi = (i16)(eng->box_cnt++);
    WebBox *b = &eng->boxes[bi];
    web_zero(b, sizeof(*b));
    b->node_idx = (i16)node_idx;
    b->x = x; b->y = y; b->w = w; b->h = h;
    b->z_index = ctx->cur_z;
    b->display = eng->styles[node_idx].display;
    if (eng->nodes[node_idx].box_idx < 0) eng->nodes[node_idx].box_idx = bi;
    return bi;
}

static i32 compute_block_width(const WebEngine *eng, const WebStyle *st, i32 avail_w) {
    i32 pad_b = st->padding[WEB_LEFT] + st->padding[WEB_RIGHT] +
                st->border_w[WEB_LEFT] + st->border_w[WEB_RIGHT];
    i32 w = avail_w - st->margin[WEB_LEFT] - st->margin[WEB_RIGHT];
    if (st->width.unit != WEB_UNIT_AUTO && st->width.unit != WEB_UNIT_NONE) {
        i32 raw = resolve_len_px(st->width, avail_w, eng->vp_w, eng->vp_h, w);
        w = st->box_sizing ? raw : (raw + pad_b);
    }
    if (st->max_w.unit != WEB_UNIT_AUTO && st->max_w.unit != WEB_UNIT_NONE) {
        i32 mw = resolve_len_px(st->max_w, avail_w, eng->vp_w, eng->vp_h, w);
        if (!st->box_sizing) mw += pad_b;
        if (w > mw) w = mw;
    }
    if (st->min_w.unit != WEB_UNIT_AUTO && st->min_w.unit != WEB_UNIT_NONE) {
        i32 mn = resolve_len_px(st->min_w, avail_w, eng->vp_w, eng->vp_h, 0);
        if (!st->box_sizing) mn += pad_b;
        if (w < mn) w = mn;
    }
    if (w < pad_b) w = pad_b;
    return w;
}

/* ==================== Inline Flow & Replaced Elements ==================== */

static void collect_node_text(const WebEngine *eng, i32 node_idx, char *dst, usize *pos, usize cap, u32 depth) {
    if (node_idx < 0 || depth > 16 || *pos + 1 >= cap) return;
    const WebNode *nd = &eng->nodes[node_idx];
    if (nd->tag == WEB_TAG_TEXT) {
        const char *s = eng->text_pool + nd->text_off;
        for (u32 i = 0; i < nd->text_len && *pos + 1 < cap; i++) dst[(*pos)++] = s[i];
        dst[*pos] = 0;
        return;
    }
    i16 ch = nd->first_child;
    while (ch >= 0 && *pos + 1 < cap) {
        collect_node_text(eng, ch, dst, pos, cap, depth + 1);
        ch = eng->nodes[ch].next_sib;
    }
}

static i32 layout_node(LayoutCtx *ctx, i32 node_idx, i32 x, i32 y, i32 avail_w, bool dry_run, u32 depth);

typedef struct {
    i32 x, y, max_x, start_x, line_h, base_line_h, avail_w;
    i32 max_line_w;
    bool at_line_start;
    bool dry_run;
    i32 align_start_dl;
    u32 align_start_link;
    u32 align_start_ctrl;
    u32 align_start_box;
    u8  text_align;
} InlineCursor;

static void ic_finish_line(LayoutCtx *ctx, InlineCursor *ic) {
    if (!ic->dry_run && ic->text_align != WEB_ALIGN_LEFT && ic->x > ic->start_x) {
        i32 line_w = ic->x - ic->start_x;
        i32 shift = 0;
        if (ic->text_align == WEB_ALIGN_CENTER) shift = (ic->avail_w - line_w) / 2;
        else if (ic->text_align == WEB_ALIGN_RIGHT) shift = ic->avail_w - line_w;
        if (shift > 0) {
            for (u32 k = (u32)ic->align_start_dl; k < ctx->eng->dl_cnt; k++) {
                if (ctx->eng->dl[k].y >= ic->y && ctx->eng->dl[k].y < ic->y + ic->line_h + 2) {
                    ctx->eng->dl[k].x += shift;
                    if (ctx->eng->dl[k].kind == WEB_DL_LINE) ctx->eng->dl[k].w += shift;
                }
            }
            for (u32 k = ic->align_start_link; k < ctx->eng->link_cnt; k++) {
                if (ctx->eng->links[k].y >= ic->y && ctx->eng->links[k].y < ic->y + ic->line_h + 2) {
                    ctx->eng->links[k].x += shift;
                }
            }
            for (u32 k = ic->align_start_ctrl; k < ctx->eng->control_cnt; k++) {
                if (ctx->eng->controls[k].y >= ic->y && ctx->eng->controls[k].y < ic->y + ic->line_h + 2) {
                    ctx->eng->controls[k].x += shift;
                }
            }
            for (u32 k = ic->align_start_box; k < ctx->eng->box_cnt; k++) {
                if (ctx->eng->boxes[k].y >= ic->y && ctx->eng->boxes[k].y < ic->y + ic->line_h + 2) {
                    ctx->eng->boxes[k].x += shift;
                }
            }
        }
    }
    if (ic->x - ic->start_x > ic->max_line_w) ic->max_line_w = ic->x - ic->start_x;
    ic->y += ic->line_h;
    ic->line_h = ic->base_line_h;
    ic->x = ic->start_x;
    ic->at_line_start = true;
    ic->align_start_dl = (i32)ctx->eng->dl_cnt;
    ic->align_start_link = ctx->eng->link_cnt;
    ic->align_start_ctrl = ctx->eng->control_cnt;
    ic->align_start_box = ctx->eng->box_cnt;
}

static void ic_emit_text(LayoutCtx *ctx, InlineCursor *ic, i32 owner_node, const WebStyle *st,
                         const char *raw, usize raw_len) {
    if (!raw || raw_len == 0) return;
    if (raw_len > 1020) {
        usize off = 0;
        while (off < raw_len) {
            usize chunk = raw_len - off;
            if (chunk > 960) {
                chunk = 960;
                while (chunk > 64 && !web_isspace(raw[off + chunk - 1])) chunk--;
                if (chunk <= 64) chunk = 960;
            }
            ic_emit_text(ctx, ic, owner_node, st, raw + off, chunk);
            off += chunk;
        }
        return;
    }
    char tbuf[1024];
    usize n = raw_len;
    transform_text(st, raw, n, tbuf, sizeof(tbuf));

    i32 lh = st->line_height > 0 ? st->line_height : 20;
    if (lh > ic->line_h) ic->line_h = lh;
    bool pre = (st->white_space == WEB_WS_PRE || st->white_space == WEB_WS_PRE_WRAP);
    bool wrap = (st->white_space != WEB_WS_NOWRAP && st->white_space != WEB_WS_PRE);

    if (pre) {
        usize p = 0;
        while (p < n) {
            usize nl = p;
            while (nl < n && tbuf[nl] != '\n') nl++;
            usize seg = nl - p;
            if (seg > 0) {
                i32 tw = 0, th = 0;
                measure_text(ctx, st, tbuf + p, seg, &tw, &th);
                if (!ic->dry_run) {
                    if ((st->bg_color >> 24) > 0) dl_rect(ctx, ic->x, ic->y, tw + 2, th, st->bg_color, st->border_radius, st->opacity);
                    dl_text(ctx, ic->x, ic->y + (lh - th) / 2, tw, th, st, tbuf + p, seg, 0);
                }
                ic->x += tw;
                ic->at_line_start = false;
            }
            if (nl < n && tbuf[nl] == '\n') ic_finish_line(ctx, ic);
            p = (nl < n) ? (nl + 1) : n;
        }
        return;
    }

    /* Word-wrapped normal inline text */
    usize i = 0;
    while (i < n) {
        if (web_isspace(tbuf[i])) {
            while (i < n && web_isspace(tbuf[i])) i++;
            if (ic->at_line_start) continue;
            i32 sw = 0, sh = 0;
            measure_text(ctx, st, " ", 1, &sw, &sh);
            if (ic->x + sw > ic->max_x && wrap) ic_finish_line(ctx, ic);
            else { ic->x += sw; }
            continue;
        }
        usize ws = i;
        while (i < n && !web_isspace(tbuf[i])) i++;
        usize wlen = i - ws;
        i32 tw = 0, th = 0;
        measure_text(ctx, st, tbuf + ws, wlen, &tw, &th);
        if (wrap && !ic->at_line_start && ic->x + tw > ic->max_x) {
            ic_finish_line(ctx, ic);
        }
        if (!ic->dry_run) {
            i32 py = ic->y + (ic->line_h > th ? (ic->line_h - th) / 2 : 0);
            if ((st->bg_color >> 24) > 0) {
                dl_rect(ctx, ic->x - 1, py - 1, tw + 2, th + 2, st->bg_color, st->border_radius > 0 ? st->border_radius : 3, st->opacity);
            }
            dl_text(ctx, ic->x, py, tw, th, st, tbuf + ws, wlen, 0);
            if (st->text_decor == WEB_DECOR_UNDERLINE) {
                dl_line(ctx, ic->x, py + th - 1, ic->x + tw, py + th - 1, 1, st->color, st->opacity);
            } else if (st->text_decor == WEB_DECOR_LINE_THROUGH) {
                dl_line(ctx, ic->x, py + th / 2, ic->x + tw, py + th / 2, 1, st->color, st->opacity);
            }
            if (ctx->cur_link >= 0) {
                usize hl = 0;
                const char *href = web_node_attr(ctx->eng, ctx->cur_link, "href", &hl);
                if (href && hl > 0) add_link_rect(ctx, ctx->cur_link, ic->x, py, tw, th + 2, href, hl);
            }
        }
        ic->x += tw;
        ic->at_line_start = false;
        (void)owner_node;
    }
}

static void ic_walk_inline(LayoutCtx *ctx, InlineCursor *ic, i32 node_idx, u32 depth) {
    if (node_idx < 0 || depth > WEB_MAX_DEPTH) return;
    WebEngine *eng = ctx->eng;
    const WebNode *nd = &eng->nodes[node_idx];
    const WebStyle *st = &eng->styles[node_idx];
    if (nd->tag == WEB_TAG_TEXT) {
        ic_emit_text(ctx, ic, node_idx, st, eng->text_pool + nd->text_off, nd->text_len);
        return;
    }
    if (st->display == WEB_DISP_NONE) return;
    if (nd->tag == WEB_TAG_BR) { ic_finish_line(ctx, ic); return; }

    /* Inline replaced controls */
    if (nd->tag == WEB_TAG_INPUT || nd->tag == WEB_TAG_BUTTON || nd->tag == WEB_TAG_SELECT ||
        nd->tag == WEB_TAG_PROGRESS || nd->tag == WEB_TAG_METER || nd->tag == WEB_TAG_IMG) {
        i32 h = layout_node(ctx, node_idx, ic->x, ic->y, ic->max_x - ic->x, ic->dry_run, depth + 1);
        i32 bi = eng->nodes[node_idx].box_idx;
        i32 bw = (bi >= 0 && (u32)bi < eng->box_cnt) ? eng->boxes[bi].w : 60;
        if (ic->x + bw > ic->max_x && !ic->at_line_start) {
            ic_finish_line(ctx, ic);
            if (!ic->dry_run) layout_node(ctx, node_idx, ic->x, ic->y, ic->max_x - ic->x, false, depth + 1);
        }
        ic->x += bw + 6;
        if (h > ic->line_h) ic->line_h = h;
        ic->at_line_start = false;
        return;
    }

    if (st->display == WEB_DISP_INLINE_BLOCK || st->display == WEB_DISP_INLINE_FLEX ||
        st->display == WEB_DISP_INLINE_GRID) {
        i32 sub_w = st->width.unit != WEB_UNIT_AUTO ? resolve_len_px(st->width, ic->avail_w, eng->vp_w, eng->vp_h, 120) : (ic->max_x - ic->x);
        if (sub_w > ic->max_x - ic->x && !ic->at_line_start) ic_finish_line(ctx, ic);
        i32 h = layout_node(ctx, node_idx, ic->x, ic->y, sub_w, ic->dry_run, depth + 1);
        i32 bi = eng->nodes[node_idx].box_idx;
        i32 bw = (bi >= 0 && (u32)bi < eng->box_cnt) ? eng->boxes[bi].w : sub_w;
        ic->x += bw + st->margin[WEB_RIGHT];
        if (h > ic->line_h) ic->line_h = h;
        ic->at_line_start = false;
        return;
    }

    i16 prev_link = ctx->cur_link;
    if (nd->tag == WEB_TAG_A && web_node_has_attr(eng, node_idx, "href")) ctx->cur_link = (i16)node_idx;

    if (st->before_len > 0) ic_emit_text(ctx, ic, node_idx, st, eng->text_pool + st->before_off, st->before_len);
    i16 ch = nd->first_child;
    while (ch >= 0) {
        ic_walk_inline(ctx, ic, ch, depth + 1);
        ch = eng->nodes[ch].next_sib;
    }
    if (st->after_len > 0) ic_emit_text(ctx, ic, node_idx, st, eng->text_pool + st->after_off, st->after_len);

    ctx->cur_link = prev_link;
}

static i32 layout_inline_run(LayoutCtx *ctx, i32 first_node, i32 stop_node, i32 x, i32 y, i32 avail_w,
                             const WebStyle *container_st, bool dry_run, u32 depth) {
    InlineCursor ic;
    web_zero(&ic, sizeof(ic));
    ic.x = x; ic.start_x = x; ic.y = y;
    ic.avail_w = avail_w > 16 ? avail_w : 16;
    ic.max_x = x + ic.avail_w;
    ic.line_h = container_st->line_height > 0 ? container_st->line_height : 20;
    ic.base_line_h = ic.line_h;
    ic.at_line_start = true;
    ic.dry_run = dry_run;
    ic.text_align = container_st->text_align;
    ic.align_start_dl = (i32)ctx->eng->dl_cnt;
    ic.align_start_link = ctx->eng->link_cnt;
    ic.align_start_ctrl = ctx->eng->control_cnt;
    ic.align_start_box = ctx->eng->box_cnt;

    i32 cur = first_node;
    while (cur >= 0 && cur != stop_node) {
        ic_walk_inline(ctx, &ic, cur, depth + 1);
        cur = ctx->eng->nodes[cur].next_sib;
    }
    if (!ic.at_line_start) ic_finish_line(ctx, &ic);
    return ic.y - y;
}

/* ==================== Flex, Grid & Table Layout ==================== */

static i32 layout_flex(LayoutCtx *ctx, i32 node_idx, i32 cx, i32 cy, i32 cw, bool dry_run, u32 depth) {
    WebEngine *eng = ctx->eng;
    const WebStyle *st = &eng->styles[node_idx];
    bool is_row = (st->flex_dir == WEB_FLEX_ROW || st->flex_dir == WEB_FLEX_ROW_REV);
    bool is_rev = (st->flex_dir == WEB_FLEX_ROW_REV || st->flex_dir == WEB_FLEX_COL_REV);
    i32 gap_main = is_row ? st->gap_col : st->gap_row;
    i32 gap_cross = is_row ? st->gap_row : st->gap_col;

    u32 fd = ctx->flex_depth < 4U ? ctx->flex_depth : 3U;
    i32 *f_order  = eng->flex_order[fd];
    i32 *f_base   = eng->flex_base[fd];
    i32 *f_main   = eng->flex_main[fd];
    i32 *f_cross  = eng->flex_cross[fd];
    i32 *f_grow   = eng->flex_grow[fd];
    i32 *f_shrink = eng->flex_shrink[fd];

    i32 items[WEB_MAX_FLEX_ITEMS];
    i32 icnt = 0;
    i16 ch = eng->nodes[node_idx].first_child;
    while (ch >= 0 && icnt < (i32)WEB_MAX_FLEX_ITEMS) {
        if (eng->nodes[ch].tag != WEB_TAG_TEXT && eng->styles[ch].display != WEB_DISP_NONE) {
            items[icnt] = ch;
            f_order[icnt] = eng->styles[ch].order;
            icnt++;
        }
        ch = eng->nodes[ch].next_sib;
    }
    if (icnt == 0) return 0;

    /* Stable sort by CSS order */
    for (i32 i = 1; i < icnt; i++) {
        i32 it = items[i], od = f_order[i];
        i32 j = i - 1;
        while (j >= 0 && f_order[j] > od) {
            items[j + 1] = items[j];
            f_order[j + 1] = f_order[j];
            j--;
        }
        items[j + 1] = it;
        f_order[j + 1] = od;
    }
    if (is_rev) {
        for (i32 i = 0; i < icnt / 2; i++) {
            i32 tmp = items[i]; items[i] = items[icnt - 1 - i]; items[icnt - 1 - i] = tmp;
        }
    }

    if (!is_row) {
        /* flex-direction: column */
        i32 y = cy;
        ctx->flex_depth++;
        for (i32 i = 0; i < icnt; i++) {
            i32 ih = layout_node(ctx, items[i], cx, y, cw, dry_run, depth + 1);
            y += ih + gap_main;
        }
        ctx->flex_depth--;
        return (y - cy) - (icnt > 0 ? gap_main : 0);
    }

    /* Compute flex basis and grow weights */
    i32 total_grow = 0;
    i32 total_base = 0;
    for (i32 i = 0; i < icnt; i++) {
        const WebStyle *is = &eng->styles[items[i]];
        i32 base;
        if (is->flex_basis.unit != WEB_UNIT_AUTO && is->flex_basis.unit != WEB_UNIT_NONE) {
            base = resolve_len_px(is->flex_basis, cw, eng->vp_w, eng->vp_h, cw / icnt);
        } else if (is->width.unit != WEB_UNIT_AUTO && is->width.unit != WEB_UNIT_NONE) {
            base = resolve_len_px(is->width, cw, eng->vp_w, eng->vp_h, cw / icnt);
        } else {
            base = cw / icnt;
        }
        if (base < 40) base = 40;
        f_base[i] = base;
        f_grow[i] = is->flex_grow;
        f_shrink[i] = is->flex_shrink;
        total_grow += is->flex_grow;
        total_base += base;
    }

    /* Handle flex-wrap: wrap by emitting multi-line rows */
    i32 line_start = 0;
    i32 cur_y = cy;
    ctx->flex_depth++;
    while (line_start < icnt) {
        i32 line_end = line_start;
        i32 used_w = 0;
        i32 line_grow = 0;
        while (line_end < icnt) {
            i32 add = f_base[line_end] + (line_end > line_start ? gap_main : 0);
            if (st->flex_wrap && line_end > line_start && used_w + add > cw) break;
            used_w += add;
            line_grow += f_grow[line_end];
            line_end++;
        }
        i32 lcnt = line_end - line_start;
        i32 gaps_w = (lcnt > 1) ? gap_main * (lcnt - 1) : 0;
        i32 rem = cw - used_w;

        /* Distribute free space via flex-grow or shrink proportionally */
        i32 row_used = gaps_w;
        for (i32 i = line_start; i < line_end; i++) {
            i32 mw = f_base[i];
            if (rem > 0 && line_grow > 0) {
                mw += (i32)(((i64)rem * f_grow[i]) / line_grow);
            } else if (rem < 0 && used_w > gaps_w) {
                i32 avail_no_gap = cw - gaps_w;
                if (avail_no_gap < 20 * lcnt) avail_no_gap = 20 * lcnt;
                mw = (i32)(((i64)mw * avail_no_gap) / (used_w - gaps_w));
            }
            f_main[i] = mw > 16 ? mw : 16;
            row_used += f_main[i];
        }

        /* Measure cross-axis heights */
        i32 max_h = 0;
        for (i32 i = line_start; i < line_end; i++) {
            i32 ih = layout_node(ctx, items[i], cx, cur_y, f_main[i], true, depth + 1);
            f_cross[i] = ih;
            if (ih > max_h) max_h = ih;
        }

        /* justify-content offset & extra gap */
        i32 free_sp = cw - row_used;
        if (free_sp < 0) free_sp = 0;
        i32 x = cx;
        i32 extra_gap = 0;
        if (st->justify_content == WEB_JUST_CENTER) x += free_sp / 2;
        else if (st->justify_content == WEB_JUST_END) x += free_sp;
        else if (st->justify_content == WEB_JUST_BETWEEN && lcnt > 1) extra_gap = free_sp / (lcnt - 1);
        else if (st->justify_content == WEB_JUST_AROUND && lcnt > 0) { extra_gap = free_sp / lcnt; x += extra_gap / 2; }
        else if (st->justify_content == WEB_JUST_EVENLY && lcnt > 0) { extra_gap = free_sp / (lcnt + 1); x += extra_gap; }

        for (i32 i = line_start; i < line_end; i++) {
            const WebStyle *is = &eng->styles[items[i]];
            u8 ai = (is->align_self != WEB_ITEMS_AUTO) ? is->align_self : st->align_items;
            i32 iy = cur_y;
            if (ai == WEB_ITEMS_CENTER) iy += (max_h - f_cross[i]) / 2;
            else if (ai == WEB_ITEMS_END) iy += (max_h - f_cross[i]);
            if (!dry_run) layout_node(ctx, items[i], x, iy, f_main[i], false, depth + 1);
            x += f_main[i] + gap_main + extra_gap;
        }
        cur_y += max_h + (line_end < icnt ? gap_cross : 0);
        line_start = line_end;
    }
    ctx->flex_depth--;
    (void)total_grow;
    (void)total_base;
    return cur_y - cy;
}

static i32 layout_grid(LayoutCtx *ctx, i32 node_idx, i32 cx, i32 cy, i32 cw, bool dry_run, u32 depth) {
    WebEngine *eng = ctx->eng;
    const WebStyle *st = &eng->styles[node_idx];
    i32 ncols = st->grid_cols;
    if (ncols <= 0) {
        if (st->grid_auto_min_w > 0) {
            ncols = (cw + st->gap_col) / (st->grid_auto_min_w + st->gap_col);
            if (ncols < 1) ncols = 1;
            if (ncols > (i32)WEB_MAX_GRID_TRACKS) ncols = (i32)WEB_MAX_GRID_TRACKS;
        } else {
            ncols = 1;
        }
    }
    i32 col_x[WEB_MAX_GRID_TRACKS];
    i32 col_w[WEB_MAX_GRID_TRACKS];
    i32 total_gap = (ncols > 1) ? st->gap_col * (ncols - 1) : 0;
    i64 fixed_w = 0, fr_sum = 0;
    for (i32 c = 0; c < ncols; c++) {
        WebLen t = (st->grid_cols > 0) ? st->grid_col_tracks[c] : (WebLen){ .val = 100, .unit = WEB_UNIT_FR };
        if (t.unit == WEB_UNIT_FR) fr_sum += t.val > 0 ? t.val : 100;
        else if (t.unit == WEB_UNIT_PX) fixed_w += t.val;
        else if (t.unit == WEB_UNIT_PCT) fixed_w += ((i64)t.val * cw) / 1000LL;
        else fr_sum += 100;
    }
    i64 rem = (i64)cw - (i64)total_gap - fixed_w;
    if (rem < 0) rem = 0;
    i32 gx = cx;
    for (i32 c = 0; c < ncols; c++) {
        WebLen t = (st->grid_cols > 0) ? st->grid_col_tracks[c] : (WebLen){ .val = 100, .unit = WEB_UNIT_FR };
        i64 tw;
        if (t.unit == WEB_UNIT_PX) tw = t.val;
        else if (t.unit == WEB_UNIT_PCT) tw = ((i64)t.val * cw) / 1000LL;
        else tw = (fr_sum > 0) ? (rem * (t.val > 0 ? t.val : 100)) / fr_sum : (cw / ncols);
        if (tw < 16) tw = 16;
        if (tw > 100000) tw = 100000;
        col_x[c] = gx;
        col_w[c] = (i32)tw;
        gx += (i32)tw + st->gap_col;
    }

    i32 col = 0, row_y = cy, row_h = 0;
    i16 ch = eng->nodes[node_idx].first_child;
    while (ch >= 0) {
        if (eng->nodes[ch].tag != WEB_TAG_TEXT && eng->styles[ch].display != WEB_DISP_NONE) {
            i32 span = eng->styles[ch].grid_col_span;
            if (span < 1) span = 1;
            if (span > ncols) span = ncols;
            if (col + span > ncols) {
                row_y += row_h + st->gap_row;
                row_h = 0;
                col = 0;
            }
            i32 span_w = 0;
            for (i32 s = 0; s < span; s++) span_w += col_w[col + s];
            if (span > 1) span_w += st->gap_col * (span - 1);
            i32 ih = layout_node(ctx, ch, col_x[col], row_y, span_w, dry_run, depth + 1);
            if (ih > row_h) row_h = ih;
            col += span;
        }
        ch = eng->nodes[ch].next_sib;
    }
    return (row_y + row_h) - cy;
}

static void collect_table_rows(const WebEngine *eng, i32 node_idx, i32 rows[], i32 *rcnt, i32 max_r) {
    i16 ch = eng->nodes[node_idx].first_child;
    while (ch >= 0 && *rcnt < max_r) {
        u8 t = eng->nodes[ch].tag;
        if (t == WEB_TAG_TR) rows[(*rcnt)++] = ch;
        else if (t == WEB_TAG_THEAD || t == WEB_TAG_TBODY || t == WEB_TAG_TFOOT) {
            collect_table_rows(eng, ch, rows, rcnt, max_r);
        }
        ch = eng->nodes[ch].next_sib;
    }
}

static i32 layout_table(LayoutCtx *ctx, i32 node_idx, i32 cx, i32 cy, i32 cw, bool dry_run, u32 depth) {
    WebEngine *eng = ctx->eng;
    i32 y = cy;

    /* Optional <caption> */
    i16 cap_ch = eng->nodes[node_idx].first_child;
    while (cap_ch >= 0) {
        if (eng->nodes[cap_ch].tag == WEB_TAG_CAPTION) {
            y += layout_node(ctx, cap_ch, cx, y, cw, dry_run, depth + 1);
        }
        cap_ch = eng->nodes[cap_ch].next_sib;
    }

    i32 rows[64];
    i32 rcnt = 0;
    collect_table_rows(eng, node_idx, rows, &rcnt, 64);
    if (rcnt == 0) return y - cy;

    i32 max_cols = 0;
    for (i32 r = 0; r < rcnt; r++) {
        i32 cc = 0;
        i16 cell = eng->nodes[rows[r]].first_child;
        while (cell >= 0) {
            if (eng->nodes[cell].tag == WEB_TAG_TD || eng->nodes[cell].tag == WEB_TAG_TH) {
                i32 sp = parse_attr_i32(eng, cell, "colspan", 1);
                cc += (sp >= 1 && sp <= 16) ? sp : 1;
            }
            cell = eng->nodes[cell].next_sib;
        }
        if (cc > max_cols) max_cols = cc;
    }
    if (max_cols < 1) return y - cy;
    if (max_cols > (i32)WEB_MAX_TABLE_COLS) max_cols = (i32)WEB_MAX_TABLE_COLS;
    i32 col_w = cw / max_cols;
    for (i32 c = 0; c < max_cols; c++) eng->tbl_col_w[c] = col_w;

    for (i32 r = 0; r < rcnt; r++) {
        i32 col = 0, row_h = 22;
        i16 cell = eng->nodes[rows[r]].first_child;
        while (cell >= 0 && col < max_cols) {
            if (eng->nodes[cell].tag == WEB_TAG_TD || eng->nodes[cell].tag == WEB_TAG_TH) {
                i32 sp = parse_attr_i32(eng, cell, "colspan", 1);
                if (sp < 1) sp = 1;
                if (col + sp > max_cols) sp = max_cols - col;
                i32 cell_w = col_w * sp;
                i32 ch_h = layout_node(ctx, cell, cx + col * col_w, y, cell_w, true, depth + 1);
                if (ch_h > row_h) row_h = ch_h;
                col += sp;
            }
            cell = eng->nodes[cell].next_sib;
        }
        if (!dry_run) {
            col = 0;
            cell = eng->nodes[rows[r]].first_child;
            while (cell >= 0 && col < max_cols) {
                if (eng->nodes[cell].tag == WEB_TAG_TD || eng->nodes[cell].tag == WEB_TAG_TH) {
                    i32 sp = parse_attr_i32(eng, cell, "colspan", 1);
                    if (sp < 1) sp = 1;
                    if (col + sp > max_cols) sp = max_cols - col;
                    i32 cell_x = cx + col * col_w;
                    i32 cell_w = col_w * sp;
                    const WebStyle *cs = &eng->styles[cell];
                    draw_box_decor(ctx, cs, cell_x, y, cell_w, row_h);
                    layout_inline_run(ctx, eng->nodes[cell].first_child, -1,
                                      cell_x + cs->padding[WEB_LEFT],
                                      y + cs->padding[WEB_TOP],
                                      cell_w - cs->padding[WEB_LEFT] - cs->padding[WEB_RIGHT],
                                      cs, false, depth + 1);
                    col += sp;
                }
                cell = eng->nodes[cell].next_sib;
            }
        }
        y += row_h;
    }
    return y - cy;
}

/* ==================== Replaced / Special Element Layout ==================== */

static i32 layout_replaced(LayoutCtx *ctx, i32 node_idx, i32 x, i32 y, i32 avail_w, bool dry_run) {
    WebEngine *eng = ctx->eng;
    const WebNode *nd = &eng->nodes[node_idx];
    const WebStyle *st = &eng->styles[node_idx];

    if (nd->tag == WEB_TAG_HR) {
        if (!dry_run) dl_line(ctx, x, y + st->margin[WEB_TOP], x + avail_w, y + st->margin[WEB_TOP],
                              st->border_w[WEB_TOP] > 0 ? st->border_w[WEB_TOP] : 1,
                              st->border_col[WEB_TOP] ? st->border_col[WEB_TOP] : WEB_RGB(148, 163, 184),
                              st->opacity);
        return st->margin[WEB_TOP] + st->margin[WEB_BOTTOM] + 2;
    }

    if (nd->tag == WEB_TAG_PROGRESS || nd->tag == WEB_TAG_METER) {
        i32 w = st->width.unit != WEB_UNIT_AUTO ? resolve_len_px(st->width, avail_w, eng->vp_w, eng->vp_h, 160) : 160;
        i32 h = st->height.unit != WEB_UNIT_AUTO ? resolve_len_px(st->height, 20, eng->vp_w, eng->vp_h, 14) : 14;
        i32 val = parse_attr_i32(eng, node_idx, "value", 50);
        i32 max = parse_attr_i32(eng, node_idx, "max", 100);
        if (max <= 0) max = 100;
        if (val < 0) val = 0;
        if (val > max) val = max;
        if (!dry_run) {
            alloc_box(ctx, node_idx, x, y, w, h);
            dl_rect(ctx, x, y, w, h, eng->dark_mode ? WEB_RGB(51, 65, 85) : WEB_RGB(226, 232, 240), h / 2, st->opacity);
            i32 fw = (i32)(((i64)w * val) / max);
            if (fw > 0) dl_rect(ctx, x, y, fw, h, nd->tag == WEB_TAG_METER ? WEB_RGB(34, 197, 94) : WEB_RGB(59, 130, 246), h / 2, st->opacity);
        }
        return h + 4;
    }

    if (nd->tag == WEB_TAG_IMG) {
        usize sl = 0, al = 0;
        const char *src = web_node_attr(eng, node_idx, "src", &sl);
        const char *alt = web_node_attr(eng, node_idx, "alt", &al);
        i32 slot = -1;
        if (src && sl > 0 && eng->image_pixels) {
            char url_buf[192];
            usize cl = sl < sizeof(url_buf) - 1 ? sl : sizeof(url_buf) - 1;
            web_memcpy(url_buf, src, cl); url_buf[cl] = 0;
            slot = web_img_find(eng, url_buf);
        }
        i32 def_w = (slot >= 0) ? (i32)eng->images[slot].w : 180;
        i32 def_h = (slot >= 0) ? (i32)eng->images[slot].h : 56;
        i32 w = parse_attr_i32(eng, node_idx, "width", def_w);
        i32 h = parse_attr_i32(eng, node_idx, "height", def_h);
        if (w > avail_w) {
            if (def_w > 0 && slot >= 0) h = (h * avail_w) / def_w;
            w = avail_w;
        }
        if (slot < 0) { if (w < 48) w = 48; if (h < 28) h = 28; }
        else { if (w < 1) w = 1; if (h < 1) h = 1; }
        if (!dry_run) {
            alloc_box(ctx, node_idx, x, y, w, h);
            if (slot >= 0) {
                WebDisplayCmd c;
                web_zero(&c, sizeof(c));
                c.kind = WEB_DL_IMAGE;
                c.x = x; c.y = y; c.w = w; c.h = h;
                c.r = slot;
                c.opacity = st->opacity;
                dl_push(ctx, &c);
            } else {
                dl_rect(ctx, x, y, w, h, eng->dark_mode ? WEB_RGB(30, 41, 59) : WEB_RGB(226, 232, 240), 6, st->opacity);
                dl_border(ctx, x, y, w, h, 6, 1, WEB_RGB(148, 163, 184), 0, st->opacity);
                const char *lbl = (alt && al > 0) ? alt : "[image]";
                usize ll = (alt && al > 0) ? al : 7;
                dl_text(ctx, x + 10, y + (h - 14) / 2, w - 20, 14, st, lbl, ll, WEB_RGB(100, 116, 139));
            }
        }
        return h + 6;
    }

    if (nd->tag == WEB_TAG_CANVAS) {
        i32 w = parse_attr_i32(eng, node_idx, "width", 260);
        i32 h = parse_attr_i32(eng, node_idx, "height", 120);
        if (w > avail_w) w = avail_w;
        if (w < 16) w = 16;
        if (h < 16) h = 16;
        if (!dry_run) {
            alloc_box(ctx, node_idx, x, y, w, h);
            draw_box_decor(ctx, st, x, y, w, h);
            dl_clip_push(ctx, x, y, w, h);
            for (u32 i = 0; i < eng->canvas_cmd_cnt; i++) {
                const WebCanvasCmd *cc = &eng->canvas_cmds[i];
                if (cc->node_idx != node_idx) continue;
                switch (cc->kind) {
                case WEB_CANVAS_FILL_RECT:
                    dl_rect(ctx, x + cc->x, y + cc->y, cc->w, cc->h, cc->color, 0, st->opacity);
                    break;
                case WEB_CANVAS_STROKE_RECT:
                    dl_border(ctx, x + cc->x, y + cc->y, cc->w, cc->h, 0, 1, cc->color, 0, st->opacity);
                    break;
                case WEB_CANVAS_CLEAR_RECT:
                    dl_rect(ctx, x + cc->x, y + cc->y, cc->w, cc->h,
                            (st->bg_color >> 24) > 0 ? st->bg_color : (eng->dark_mode ? WEB_RGB(15, 23, 42) : WEB_RGB(255, 255, 255)), 0, 255);
                    break;
                case WEB_CANVAS_LINE:
                    dl_line(ctx, x + cc->x, y + cc->y, x + cc->w, y + cc->h, cc->r > 0 ? cc->r : 2, cc->color, st->opacity);
                    break;
                case WEB_CANVAS_CIRCLE:
                    dl_circle(ctx, x + cc->x, y + cc->y, cc->r, cc->color, cc->filled != 0, st->opacity);
                    break;
                case WEB_CANVAS_TEXT:
                    if (cc->text_off && cc->text_len > 0) {
                        dl_text(ctx, x + cc->x, y + cc->y, w - cc->x, 18, st,
                                eng->text_pool + cc->text_off, cc->text_len, cc->color);
                    }
                    break;
                default: break;
                }
            }
            dl_clip_pop(ctx);
        }
        return h + 6;
    }

    if (nd->tag == WEB_TAG_SVG) {
        i32 w = parse_attr_i32(eng, node_idx, "width", 120);
        i32 h = parse_attr_i32(eng, node_idx, "height", 60);
        if (w > avail_w) w = avail_w;
        if (!dry_run) {
            alloc_box(ctx, node_idx, x, y, w, h);
            draw_box_decor(ctx, st, x, y, w, h);
            i16 ch = nd->first_child;
            while (ch >= 0) {
                u8 ct = eng->nodes[ch].tag;
                usize fl = 0; const char *fill_s = web_node_attr(eng, ch, "fill", &fl);
                u32 col = WEB_RGB(99, 102, 241);
                if (fill_s && fl == 7 && fill_s[0] == '#') {
                    /* quick #RRGGBB */
                    u32 rgb = 0;
                    for (int k = 1; k < 7; k++) {
                        char c = fill_s[k];
                        u32 d = web_isdigit(c) ? (u32)(c - '0') : (u32)(web_lower(c) - 'a' + 10);
                        rgb = (rgb << 4) | (d & 0xFU);
                    }
                    col = 0xFF000000U | rgb;
                }
                if (ct == WEB_TAG_RECT) {
                    dl_rect(ctx, x + parse_attr_i32(eng, ch, "x", 0), y + parse_attr_i32(eng, ch, "y", 0),
                            parse_attr_i32(eng, ch, "width", 20), parse_attr_i32(eng, ch, "height", 20),
                            col, parse_attr_i32(eng, ch, "rx", 0), st->opacity);
                } else if (ct == WEB_TAG_CIRCLE) {
                    dl_circle(ctx, x + parse_attr_i32(eng, ch, "cx", 20), y + parse_attr_i32(eng, ch, "cy", 20),
                              parse_attr_i32(eng, ch, "r", 10), col, true, st->opacity);
                } else if (ct == WEB_TAG_LINE) {
                    dl_line(ctx, x + parse_attr_i32(eng, ch, "x1", 0), y + parse_attr_i32(eng, ch, "y1", 0),
                            x + parse_attr_i32(eng, ch, "x2", 40), y + parse_attr_i32(eng, ch, "y2", 0), 2, col, st->opacity);
                }
                ch = eng->nodes[ch].next_sib;
            }
        }
        return h + 4;
    }

    if (nd->tag == WEB_TAG_INPUT) {
        usize tl = 0, nl = 0, vl = 0, pl = 0;
        const char *tp = web_node_attr(eng, node_idx, "type", &tl);
        const char *nm = web_node_attr(eng, node_idx, "name", &nl);
        const char *vl_s = web_node_attr(eng, node_idx, "value", &vl);
        const char *ph = web_node_attr(eng, node_idx, "placeholder", &pl);
        if (tp && (web_slice_eq_ci(tp, tl, "checkbox") || web_slice_eq_ci(tp, tl, "radio"))) {
            i32 sz = 16;
            if (!dry_run) {
                alloc_box(ctx, node_idx, x, y + 2, sz, sz);
                dl_rect(ctx, x, y + 2, sz, sz, nd->checked ? WEB_RGB(59, 130, 246) : WEB_RGB(255, 255, 255),
                        web_slice_eq_ci(tp, tl, "radio") ? 8 : 3, st->opacity);
                dl_border(ctx, x, y + 2, sz, sz, web_slice_eq_ci(tp, tl, "radio") ? 8 : 3, 1, WEB_RGB(100, 116, 139), 0, st->opacity);
                if (nd->checked) dl_text(ctx, x + 4, y + 2, 10, 14, st, "+", 1, WEB_RGB(255, 255, 255));
                add_control(ctx, web_slice_eq_ci(tp, tl, "radio") ? WEB_CTRL_RADIO : WEB_CTRL_CHECKBOX,
                            node_idx, x, y + 2, sz, sz, nm, nl, vl_s, vl);
            }
            return sz + 6;
        }
        if (tp && (web_slice_eq_ci(tp, tl, "submit") || web_slice_eq_ci(tp, tl, "button"))) {
            const char *lbl = (vl_s && vl > 0) ? vl_s : "Submit";
            usize ll = (vl_s && vl > 0) ? vl : 6;
            i32 tw = 0, th = 0;
            measure_text(ctx, st, lbl, ll, &tw, &th);
            i32 bw = tw + 24, bh = th + 12;
            if (!dry_run) {
                alloc_box(ctx, node_idx, x, y, bw, bh);
                dl_rect(ctx, x, y, bw, bh, WEB_RGB(59, 130, 246), 6, st->opacity);
                dl_text(ctx, x + 12, y + 6, tw, th, st, lbl, ll, WEB_RGB(255, 255, 255));
                add_control(ctx, WEB_CTRL_SUBMIT, node_idx, x, y, bw, bh, nm, nl, lbl, ll);
            }
            return bh + 4;
        }
        i32 bw = 180;
        if (avail_w < bw) bw = avail_w;
        i32 bh = 28;
        bool is_pw = (tp && web_slice_eq_ci(tp, tl, "password"));
        char masked[96];
        const char *show = (vl_s && vl > 0) ? vl_s : ((ph && pl > 0) ? ph : "");
        usize sl = (vl_s && vl > 0) ? vl : ((ph && pl > 0) ? pl : 0);
        if (is_pw && vl_s && vl > 0) {
            usize ml = vl < sizeof(masked) - 1 ? vl : sizeof(masked) - 1;
            for (usize k = 0; k < ml; k++) masked[k] = '*';
            masked[ml] = 0;
            show = masked;
            sl = ml;
        }
        u32 tcol = (vl_s && vl > 0) ? st->color : WEB_RGB(148, 163, 184);
        if (!dry_run) {
            alloc_box(ctx, node_idx, x, y, bw, bh);
            draw_box_decor(ctx, st, x, y, bw, bh);
            if (nd->focused) dl_border(ctx, x, y, bw, bh, 4, 2, WEB_RGB(99, 102, 241), 0, 255);
            if (sl > 0) dl_text(ctx, x + 8, y + 6, bw - 16, 16, st, show, sl, tcol);
            add_control(ctx, is_pw ? WEB_CTRL_PASSWORD : WEB_CTRL_TEXT,
                        node_idx, x, y, bw, bh, nm, nl, vl_s, vl);
        }
        return bh + 4;
    }

    if (nd->tag == WEB_TAG_BUTTON) {
        char lbl[96]; usize lp = 0; lbl[0] = 0;
        collect_node_text(eng, node_idx, lbl, &lp, sizeof(lbl), 0);
        if (lp == 0) { web_strcpy(lbl, "Button", sizeof(lbl)); lp = 6; }
        i32 tw = 0, th = 0;
        measure_text(ctx, st, lbl, lp, &tw, &th);
        i32 bw = tw + st->padding[WEB_LEFT] + st->padding[WEB_RIGHT];
        i32 bh = th + st->padding[WEB_TOP] + st->padding[WEB_BOTTOM];
        if (!dry_run) {
            alloc_box(ctx, node_idx, x, y, bw, bh);
            draw_box_decor(ctx, st, x, y, bw, bh);
            dl_text(ctx, x + st->padding[WEB_LEFT], y + st->padding[WEB_TOP], tw, th, st, lbl, lp, 0);
            usize nl = 0, vl = 0;
            const char *nm = web_node_attr(eng, node_idx, "name", &nl);
            const char *vl_s = web_node_attr(eng, node_idx, "value", &vl);
            add_control(ctx, WEB_CTRL_BUTTON, node_idx, x, y, bw, bh, nm, nl, vl_s, vl);
        }
        return bh + 4;
    }

    if (nd->tag == WEB_TAG_SELECT) {
        i32 bw = 150, bh = 28;
        if (!dry_run) {
            alloc_box(ctx, node_idx, x, y, bw, bh);
            dl_rect(ctx, x, y, bw, bh, WEB_RGB(255, 255, 255), 5, st->opacity);
            dl_border(ctx, x, y, bw, bh, 5, 1, WEB_RGB(148, 163, 184), 0, st->opacity);
            char opt[64]; usize op = 0; opt[0] = 0;
            i16 ch = nd->first_child;
            while (ch >= 0 && op == 0) {
                if (eng->nodes[ch].tag == WEB_TAG_OPTION) collect_node_text(eng, ch, opt, &op, sizeof(opt), 0);
                ch = eng->nodes[ch].next_sib;
            }
            if (op > 0) dl_text(ctx, x + 8, y + 6, bw - 26, 16, st, opt, op, WEB_RGB(15, 23, 42));
            dl_text(ctx, x + bw - 16, y + 6, 12, 16, st, "v", 1, WEB_RGB(100, 116, 139));
        }
        return bh + 4;
    }
    return 0;
}

/* ==================== Core Block/Recursive Layout ==================== */

static i32 layout_children_flow(LayoutCtx *ctx, i32 node_idx, i32 cx, i32 cy, i32 cw, bool dry_run, u32 depth) {
    WebEngine *eng = ctx->eng;
    const WebStyle *st = &eng->styles[node_idx];
    i32 y = cy;
    i32 prev_mb = 0;
    i16 ch = eng->nodes[node_idx].first_child;
    i32 saved_list = ctx->list_counter;
    ctx->list_counter = 1;

    while (ch >= 0) {
        WebNode *cn = &eng->nodes[ch];
        const WebStyle *cs = &eng->styles[ch];
        if (cs->display == WEB_DISP_NONE) { ch = cn->next_sib; continue; }

        /* <details>: hide children other than <summary> when closed */
        if (eng->nodes[node_idx].tag == WEB_TAG_DETAILS && !eng->nodes[node_idx].is_open &&
            cn->tag != WEB_TAG_SUMMARY) {
            ch = cn->next_sib;
            continue;
        }

        if (cn->tag != WEB_TAG_TEXT &&
            (cs->display == WEB_DISP_BLOCK || cs->display == WEB_DISP_FLEX ||
             cs->display == WEB_DISP_GRID || cs->display == WEB_DISP_TABLE ||
             cs->display == WEB_DISP_LIST_ITEM)) {
            /* Vertical sibling margin collapse */
            i32 mt = cs->margin[WEB_TOP];
            i32 gap;
            if (mt >= 0 && prev_mb >= 0) gap = (mt > prev_mb) ? mt : prev_mb;
            else if (mt < 0 && prev_mb < 0) gap = (mt < prev_mb) ? mt : prev_mb;
            else gap = mt + prev_mb;
            i32 bh = layout_node(ctx, ch, cx, y + gap, cw, dry_run, depth + 1);
            y += gap + bh;
            prev_mb = cs->margin[WEB_BOTTOM];
            ch = cn->next_sib;
        } else {
            y += prev_mb;
            prev_mb = 0;
            /* Collect contiguous inline run until next block sibling */
            i32 run_end = cn->next_sib;
            while (run_end >= 0) {
                const WebStyle *rs = &eng->styles[run_end];
                if (eng->nodes[run_end].tag != WEB_TAG_TEXT &&
                    (rs->display == WEB_DISP_BLOCK || rs->display == WEB_DISP_FLEX ||
                     rs->display == WEB_DISP_GRID || rs->display == WEB_DISP_TABLE ||
                     rs->display == WEB_DISP_LIST_ITEM)) {
                    break;
                }
                run_end = eng->nodes[run_end].next_sib;
            }
            i32 ih = layout_inline_run(ctx, ch, run_end, cx, y, cw, st, dry_run, depth + 1);
            y += ih;
            ch = run_end;
        }
    }
    y += prev_mb;
    ctx->list_counter = saved_list;
    return y - cy;
}

static i32 layout_node(LayoutCtx *ctx, i32 node_idx, i32 x, i32 y, i32 avail_w, bool dry_run, u32 depth) {
    if (node_idx < 0 || depth > WEB_MAX_DEPTH) return 0;
    WebEngine *eng = ctx->eng;
    const WebNode *nd = &eng->nodes[node_idx];
    const WebStyle *st = &eng->styles[node_idx];
    if (st->display == WEB_DISP_NONE) return 0;

    if (nd->tag == WEB_TAG_HR || nd->tag == WEB_TAG_PROGRESS || nd->tag == WEB_TAG_METER ||
        nd->tag == WEB_TAG_IMG || nd->tag == WEB_TAG_SVG || nd->tag == WEB_TAG_CANVAS ||
        nd->tag == WEB_TAG_INPUT || nd->tag == WEB_TAG_BUTTON || nd->tag == WEB_TAG_SELECT) {
        return layout_replaced(ctx, node_idx, x + st->margin[WEB_LEFT], y,
                               avail_w - st->margin[WEB_LEFT] - st->margin[WEB_RIGHT], dry_run);
    }

    i16 saved_form = ctx->cur_form;
    i16 saved_z = ctx->cur_z;
    if (nd->tag == WEB_TAG_FORM) ctx->cur_form = (i16)node_idx;
    if (st->has_z_index) ctx->cur_z = st->z_index;

    i32 box_w = compute_block_width(eng, st, avail_w);
    i32 box_x = x + st->margin[WEB_LEFT];
    if (st->margin_auto_l && st->margin_auto_r && box_w < avail_w) {
        box_x = x + (avail_w - box_w) / 2;
    } else if (st->margin_auto_l && !st->margin_auto_r && box_w < avail_w) {
        box_x = x + (avail_w - box_w);
    }
    i32 box_y = y;

    /* position: relative offset */
    if (st->position == WEB_POS_RELATIVE) {
        if (st->top.unit == WEB_UNIT_PX) box_y += st->top.val;
        else if (st->bottom.unit == WEB_UNIT_PX) box_y -= st->bottom.val;
        if (st->left.unit == WEB_UNIT_PX) box_x += st->left.val;
        else if (st->right.unit == WEB_UNIT_PX) box_x -= st->right.val;
    }

    i32 pad_l = st->padding[WEB_LEFT] + st->border_w[WEB_LEFT];
    i32 pad_r = st->padding[WEB_RIGHT] + st->border_w[WEB_RIGHT];
    i32 pad_t = st->padding[WEB_TOP] + st->border_w[WEB_TOP];
    i32 pad_b = st->padding[WEB_BOTTOM] + st->border_w[WEB_BOTTOM];
    i32 cx = box_x + pad_l;
    i32 cy = box_y + pad_t;
    i32 cw = box_w - pad_l - pad_r;
    if (cw < 8) cw = 8;

    i32 content_h = 0;
    /* Allocate parent box in pre-order so hit-testing scans deepest descendants first */
    i16 box_i = dry_run ? -1 : alloc_box(ctx, node_idx, box_x, box_y, box_w, 0);
    /* Reserve display list slot for background/border emitted BEFORE children */
    u32 decor_dl_idx = eng->dl_cnt;
    bool clipped = (st->overflow == WEB_OVF_HIDDEN || st->overflow == WEB_OVF_AUTO || st->overflow == WEB_OVF_SCROLL);
    if (!dry_run && clipped) dl_clip_push(ctx, box_x, box_y, box_w, 10000);

    if (st->display == WEB_DISP_FLEX || st->display == WEB_DISP_INLINE_FLEX) {
        content_h = layout_flex(ctx, node_idx, cx, cy, cw, dry_run, depth + 1);
    } else if (st->display == WEB_DISP_GRID || st->display == WEB_DISP_INLINE_GRID) {
        content_h = layout_grid(ctx, node_idx, cx, cy, cw, dry_run, depth + 1);
    } else if (st->display == WEB_DISP_TABLE) {
        content_h = layout_table(ctx, node_idx, cx, cy, cw, dry_run, depth + 1);
    } else {
        /* List-item bullet / decimal marker */
        if (!dry_run && st->display == WEB_DISP_LIST_ITEM && st->list_style != WEB_LIST_NONE) {
            if (st->list_style == WEB_LIST_DECIMAL) {
                char num[16]; usize np = 0;
                i32 v = ctx->list_counter++;
                char tmp[12]; int tn = 0;
                if (v == 0) tmp[tn++] = '0';
                while (v > 0) { tmp[tn++] = (char)('0' + (v % 10)); v /= 10; }
                while (tn > 0) num[np++] = tmp[--tn];
                num[np++] = '.'; num[np] = 0;
                dl_text(ctx, box_x - 20, cy + 2, 18, 16, st, num, np, 0);
            } else {
                dl_circle(ctx, box_x - 10, cy + st->line_height / 2, 2, st->color,
                          st->list_style != WEB_LIST_CIRCLE, st->opacity);
            }
        }
        /* <summary> disclosure triangle */
        if (!dry_run && nd->tag == WEB_TAG_SUMMARY && nd->parent >= 0) {
            bool op = eng->nodes[nd->parent].is_open != 0;
            dl_text(ctx, cx, cy + 2, 12, 16, st, op ? "v" : ">", 1, st->color);
            cx += 14; cw = cw > 14 ? cw - 14 : 8;
        }
        if (st->before_len > 0 && !dry_run) {
            dl_text(ctx, cx, cy, 40, st->line_height, st, eng->text_pool + st->before_off, st->before_len, 0);
        }
        content_h = layout_children_flow(ctx, node_idx, cx, cy, cw, dry_run, depth + 1);
    }

    i32 box_h = content_h + pad_t + pad_b;
    if (st->height.unit == WEB_UNIT_PX) {
        i32 eh = st->box_sizing ? st->height.val : (st->height.val + pad_t + pad_b);
        if (eh > box_h) box_h = eh;
    }
    if (st->min_h.unit == WEB_UNIT_PX && box_h < st->min_h.val) box_h = st->min_h.val;
    if (st->max_h.unit == WEB_UNIT_PX && box_h > st->max_h.val) box_h = st->max_h.val;

    if (!dry_run) {
        if (clipped) {
            if (decor_dl_idx < eng->dl_cnt && eng->dl[decor_dl_idx].kind == WEB_DL_CLIP_PUSH) {
                eng->dl[decor_dl_idx].h = box_h;
            }
            dl_clip_pop(ctx);
        }
        if (box_i >= 0 && (u32)box_i < eng->box_cnt) eng->boxes[box_i].h = box_h;
        if (nd->tag == WEB_TAG_SUMMARY && nd->parent >= 0) {
            add_control(ctx, WEB_CTRL_DETAILS, nd->parent, box_x, box_y, box_w, box_h, NULL, 0, NULL, 0);
        }
        /* Emit box background/border/shadow behind children by inserting at decor_dl_idx */
        u32 before_d = eng->dl_cnt;
        draw_box_decor(ctx, st, box_x, box_y, box_w, box_h);
        u32 added = eng->dl_cnt - before_d;
        if (added > 0 && decor_dl_idx < before_d) {
            for (u32 k = 0; k < added; k++) eng->dl_tmp[k] = eng->dl[before_d + k];
            for (i32 k = (i32)before_d - 1; k >= (i32)decor_dl_idx; k--) {
                eng->dl[(u32)k + added] = eng->dl[k];
            }
            for (u32 k = 0; k < added; k++) eng->dl[decor_dl_idx + k] = eng->dl_tmp[k];
        }
    }

    ctx->cur_form = saved_form;
    ctx->cur_z = saved_z;
    return box_h;
}

/* ==================== Entry Point & Hit Testing ==================== */

void web_layout_and_paint(WebEngine *eng, WebTextMeasureFn measure, void *mctx) {
    if (!eng || eng->node_cnt == 0) return;
    if (eng->text_style_end > 0) eng->text_used = eng->text_style_end;
    eng->box_cnt = 0;
    eng->dl_cnt = 0;
    eng->link_cnt = 0;
    eng->control_cnt = 0;
    for (u32 i = 0; i < eng->node_cnt; i++) eng->nodes[i].box_idx = -1;

    LayoutCtx ctx;
    web_zero(&ctx, sizeof(ctx));
    ctx.eng = eng;
    ctx.measure = measure;
    ctx.mctx = mctx;
    ctx.cur_link = -1;
    ctx.cur_form = -1;
    ctx.cur_z = 0;

    i32 y = 0;
    i16 ch = eng->nodes[0].first_child;
    while (ch >= 0) {
        if (eng->nodes[ch].tag != WEB_TAG_TEXT && eng->styles[ch].display != WEB_DISP_NONE) {
            y += layout_node(&ctx, ch, 0, y, eng->vp_w, false, 0);
        }
        ch = eng->nodes[ch].next_sib;
    }
    eng->content_h = y;

    /* Fill document background with body/html background color if present */
    u32 doc_bg = eng->dark_mode ? WEB_RGB(15, 23, 42) : WEB_RGB(248, 250, 252);
    for (u32 i = 0; i < eng->node_cnt; i++) {
        if (eng->nodes[i].tag == WEB_TAG_BODY && (eng->styles[i].bg_color >> 24) > 0) {
            doc_bg = eng->styles[i].bg_color;
            break;
        }
    }
    if (eng->dl_cnt < WEB_MAX_DL_CMDS) {
        for (i32 k = (i32)eng->dl_cnt; k > 0; k--) eng->dl[k] = eng->dl[k - 1];
        WebDisplayCmd bg;
        web_zero(&bg, sizeof(bg));
        bg.kind = WEB_DL_RECT;
        bg.x = 0; bg.y = 0; bg.w = eng->vp_w;
        bg.h = (eng->content_h > eng->vp_h ? eng->content_h : eng->vp_h) + 32;
        bg.color = doc_bg; bg.opacity = 255; bg.z_index = -32767;
        eng->dl[0] = bg;
        eng->dl_cnt++;
    }
}

i32 web_hit_test_link(const WebEngine *eng, i32 doc_x, i32 doc_y) {
    if (!eng) return -1;
    for (i32 i = (i32)eng->link_cnt - 1; i >= 0; i--) {
        const WebLink *l = &eng->links[i];
        if (doc_x >= l->x && doc_x < l->x + l->w && doc_y >= l->y && doc_y < l->y + l->h) {
            return i;
        }
    }
    return -1;
}

i32 web_hit_test_node(const WebEngine *eng, i32 doc_x, i32 doc_y) {
    if (!eng) return WEB_NODE_NONE;
    for (i32 i = (i32)eng->box_cnt - 1; i >= 0; i--) {
        const WebBox *b = &eng->boxes[i];
        if (doc_x >= b->x && doc_x < b->x + b->w && doc_y >= b->y && doc_y < b->y + b->h) {
            return b->node_idx;
        }
    }
    return WEB_NODE_NONE;
}

bool web_toggle_details(WebEngine *eng, i32 node_idx) {
    if (!eng || node_idx < 0 || (u32)node_idx >= eng->node_cnt) return false;
    if (eng->nodes[node_idx].tag != WEB_TAG_DETAILS) return false;
    eng->nodes[node_idx].is_open = eng->nodes[node_idx].is_open ? 0 : 1;
    return true;
}

i32 web_find_anchor_y(const WebEngine *eng, const char *id) {
    if (!eng || !id || !id[0]) return -1;
    usize idl = web_strlen(id);
    for (u32 i = 0; i < eng->node_cnt; i++) {
        usize vl = 0;
        const char *v = web_node_attr(eng, (i32)i, "id", &vl);
        if (v && web_slice_eq(v, vl, id, idl)) {
            i16 bi = eng->nodes[i].box_idx;
            if (bi >= 0 && (u32)bi < eng->box_cnt) return eng->boxes[bi].y;
        }
    }
    return -1;
}
