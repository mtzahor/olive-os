#include "web_engine.h"

/* WHATWG HTML5 Tokenizer, Tree Builder, Entity Decoder, UTF-8 normalizer,
 * and RFC 3986 URL resolver. Pure integer C11, zero libc, bounded arena. */

static const char *const k_tag_names[WEB_TAG_COUNT] = {
    [WEB_TAG_UNKNOWN]    = "unknown",
    [WEB_TAG_DOCUMENT]   = "#document",
    [WEB_TAG_TEXT]       = "#text",
    [WEB_TAG_HTML]       = "html",
    [WEB_TAG_HEAD]       = "head",
    [WEB_TAG_BODY]       = "body",
    [WEB_TAG_TITLE]      = "title",
    [WEB_TAG_META]       = "meta",
    [WEB_TAG_LINK]       = "link",
    [WEB_TAG_STYLE]      = "style",
    [WEB_TAG_BASE]       = "base",
    [WEB_TAG_SCRIPT]     = "script",
    [WEB_TAG_NOSCRIPT]   = "noscript",
    [WEB_TAG_TEMPLATE]   = "template",
    [WEB_TAG_HEADER]     = "header",
    [WEB_TAG_FOOTER]     = "footer",
    [WEB_TAG_NAV]        = "nav",
    [WEB_TAG_MAIN]       = "main",
    [WEB_TAG_SECTION]    = "section",
    [WEB_TAG_ARTICLE]    = "article",
    [WEB_TAG_ASIDE]      = "aside",
    [WEB_TAG_ADDRESS]    = "address",
    [WEB_TAG_SEARCH]     = "search",
    [WEB_TAG_HGROUP]     = "hgroup",
    [WEB_TAG_H1]         = "h1",
    [WEB_TAG_H2]         = "h2",
    [WEB_TAG_H3]         = "h3",
    [WEB_TAG_H4]         = "h4",
    [WEB_TAG_H5]         = "h5",
    [WEB_TAG_H6]         = "h6",
    [WEB_TAG_DIV]        = "div",
    [WEB_TAG_P]          = "p",
    [WEB_TAG_HR]         = "hr",
    [WEB_TAG_PRE]        = "pre",
    [WEB_TAG_BLOCKQUOTE] = "blockquote",
    [WEB_TAG_OL]         = "ol",
    [WEB_TAG_UL]         = "ul",
    [WEB_TAG_MENU]       = "menu",
    [WEB_TAG_LI]         = "li",
    [WEB_TAG_DL]         = "dl",
    [WEB_TAG_DT]         = "dt",
    [WEB_TAG_DD]         = "dd",
    [WEB_TAG_FIGURE]     = "figure",
    [WEB_TAG_FIGCAPTION] = "figcaption",
    [WEB_TAG_A]          = "a",
    [WEB_TAG_EM]         = "em",
    [WEB_TAG_STRONG]     = "strong",
    [WEB_TAG_SMALL]      = "small",
    [WEB_TAG_S]          = "s",
    [WEB_TAG_DEL]        = "del",
    [WEB_TAG_INS]        = "ins",
    [WEB_TAG_CITE]       = "cite",
    [WEB_TAG_Q]          = "q",
    [WEB_TAG_DFN]        = "dfn",
    [WEB_TAG_ABBR]       = "abbr",
    [WEB_TAG_CODE]       = "code",
    [WEB_TAG_VAR]        = "var",
    [WEB_TAG_SAMP]       = "samp",
    [WEB_TAG_KBD]        = "kbd",
    [WEB_TAG_SUB]        = "sub",
    [WEB_TAG_SUP]        = "sup",
    [WEB_TAG_I]          = "i",
    [WEB_TAG_B]          = "b",
    [WEB_TAG_U]          = "u",
    [WEB_TAG_MARK]       = "mark",
    [WEB_TAG_SPAN]       = "span",
    [WEB_TAG_BR]         = "br",
    [WEB_TAG_WBR]        = "wbr",
    [WEB_TAG_TIME]       = "time",
    [WEB_TAG_TABLE]      = "table",
    [WEB_TAG_CAPTION]    = "caption",
    [WEB_TAG_COLGROUP]   = "colgroup",
    [WEB_TAG_COL]        = "col",
    [WEB_TAG_THEAD]      = "thead",
    [WEB_TAG_TBODY]      = "tbody",
    [WEB_TAG_TFOOT]      = "tfoot",
    [WEB_TAG_TR]         = "tr",
    [WEB_TAG_TH]         = "th",
    [WEB_TAG_TD]         = "td",
    [WEB_TAG_FORM]       = "form",
    [WEB_TAG_FIELDSET]   = "fieldset",
    [WEB_TAG_LEGEND]     = "legend",
    [WEB_TAG_LABEL]      = "label",
    [WEB_TAG_INPUT]      = "input",
    [WEB_TAG_BUTTON]     = "button",
    [WEB_TAG_SELECT]     = "select",
    [WEB_TAG_OPTION]     = "option",
    [WEB_TAG_OPTGROUP]   = "optgroup",
    [WEB_TAG_TEXTAREA]   = "textarea",
    [WEB_TAG_OUTPUT]     = "output",
    [WEB_TAG_PROGRESS]   = "progress",
    [WEB_TAG_METER]      = "meter",
    [WEB_TAG_DETAILS]    = "details",
    [WEB_TAG_SUMMARY]    = "summary",
    [WEB_TAG_DIALOG]     = "dialog",
    [WEB_TAG_IMG]        = "img",
    [WEB_TAG_PICTURE]    = "picture",
    [WEB_TAG_SOURCE]     = "source",
    [WEB_TAG_SVG]        = "svg",
    [WEB_TAG_RECT]       = "rect",
    [WEB_TAG_CIRCLE]     = "circle",
    [WEB_TAG_LINE]       = "line",
    [WEB_TAG_CANVAS]     = "canvas",
    [WEB_TAG_AUDIO]      = "audio",
    [WEB_TAG_VIDEO]      = "video",
    [WEB_TAG_IFRAME]     = "iframe",
};

const char *web_tag_name(u8 tag) {
    if (tag >= WEB_TAG_COUNT) return "unknown";
    return k_tag_names[tag] ? k_tag_names[tag] : "unknown";
}

u8 web_tag_from_slice(const char *s, usize len) {
    if (!s || len == 0) return WEB_TAG_UNKNOWN;
    for (u32 i = WEB_TAG_HTML; i < WEB_TAG_COUNT; i++) {
        if (k_tag_names[i] && web_slice_eq_ci(s, len, k_tag_names[i])) {
            return (u8)i;
        }
    }
    /* Extra void/legacy aliases mapped cleanly */
    if (web_slice_eq_ci(s, len, "area") || web_slice_eq_ci(s, len, "embed") ||
        web_slice_eq_ci(s, len, "param") || web_slice_eq_ci(s, len, "track")) {
        return WEB_TAG_META;
    }
    if (web_slice_eq_ci(s, len, "center")) return WEB_TAG_DIV;
    if (web_slice_eq_ci(s, len, "font")) return WEB_TAG_SPAN;
    return WEB_TAG_UNKNOWN;
}

bool web_tag_is_void(u8 tag) {
    switch (tag) {
    case WEB_TAG_BASE:
    case WEB_TAG_BR:
    case WEB_TAG_COL:
    case WEB_TAG_HR:
    case WEB_TAG_IMG:
    case WEB_TAG_INPUT:
    case WEB_TAG_LINK:
    case WEB_TAG_META:
    case WEB_TAG_SOURCE:
    case WEB_TAG_WBR:
    case WEB_TAG_RECT:
    case WEB_TAG_CIRCLE:
    case WEB_TAG_LINE:
        return true;
    default:
        return false;
    }
}

bool web_tag_is_block(u8 tag) {
    switch (tag) {
    case WEB_TAG_HTML: case WEB_TAG_BODY: case WEB_TAG_HEADER: case WEB_TAG_FOOTER:
    case WEB_TAG_NAV: case WEB_TAG_MAIN: case WEB_TAG_SECTION: case WEB_TAG_ARTICLE:
    case WEB_TAG_ASIDE: case WEB_TAG_ADDRESS: case WEB_TAG_SEARCH: case WEB_TAG_HGROUP:
    case WEB_TAG_H1: case WEB_TAG_H2: case WEB_TAG_H3: case WEB_TAG_H4:
    case WEB_TAG_H5: case WEB_TAG_H6: case WEB_TAG_DIV: case WEB_TAG_P:
    case WEB_TAG_HR: case WEB_TAG_PRE: case WEB_TAG_BLOCKQUOTE: case WEB_TAG_OL:
    case WEB_TAG_UL: case WEB_TAG_MENU: case WEB_TAG_LI: case WEB_TAG_DL:
    case WEB_TAG_DT: case WEB_TAG_DD: case WEB_TAG_FIGURE: case WEB_TAG_FIGCAPTION:
    case WEB_TAG_TABLE: case WEB_TAG_CAPTION: case WEB_TAG_THEAD: case WEB_TAG_TBODY:
    case WEB_TAG_TFOOT: case WEB_TAG_TR: case WEB_TAG_TH: case WEB_TAG_TD:
    case WEB_TAG_FORM: case WEB_TAG_FIELDSET: case WEB_TAG_LEGEND:
    case WEB_TAG_DETAILS: case WEB_TAG_SUMMARY: case WEB_TAG_DIALOG:
    case WEB_TAG_SVG: case WEB_TAG_CANVAS: case WEB_TAG_AUDIO: case WEB_TAG_VIDEO:
    case WEB_TAG_IFRAME:
        return true;
    default:
        return false;
    }
}

static bool tag_closes_p(u8 tag) {
    switch (tag) {
    case WEB_TAG_ADDRESS: case WEB_TAG_ARTICLE: case WEB_TAG_ASIDE:
    case WEB_TAG_BLOCKQUOTE: case WEB_TAG_DETAILS: case WEB_TAG_DIALOG:
    case WEB_TAG_DIV: case WEB_TAG_DL: case WEB_TAG_FIELDSET:
    case WEB_TAG_FIGCAPTION: case WEB_TAG_FIGURE: case WEB_TAG_FOOTER:
    case WEB_TAG_FORM: case WEB_TAG_H1: case WEB_TAG_H2: case WEB_TAG_H3:
    case WEB_TAG_H4: case WEB_TAG_H5: case WEB_TAG_H6: case WEB_TAG_HEADER:
    case WEB_TAG_HGROUP: case WEB_TAG_HR: case WEB_TAG_MAIN: case WEB_TAG_MENU:
    case WEB_TAG_NAV: case WEB_TAG_OL: case WEB_TAG_P: case WEB_TAG_PRE:
    case WEB_TAG_SEARCH: case WEB_TAG_SECTION: case WEB_TAG_TABLE: case WEB_TAG_UL:
        return true;
    default:
        return false;
    }
}

static bool tag_is_rawtext(u8 tag) {
    return tag == WEB_TAG_SCRIPT || tag == WEB_TAG_STYLE ||
           tag == WEB_TAG_TITLE || tag == WEB_TAG_TEXTAREA ||
           tag == WEB_TAG_NOSCRIPT || tag == WEB_TAG_TEMPLATE;
}

void web_engine_reset(WebEngine *eng, i32 vp_w, i32 vp_h, bool dark_mode) {
    if (!eng) return;
    u32 *saved_px = eng->image_pixels;
    u32  saved_cap = eng->image_px_cap;
    web_zero(eng, sizeof(*eng));
    eng->image_pixels = saved_px;
    eng->image_px_cap = saved_cap;
    eng->vp_w = vp_w > 64 ? vp_w : 64;
    eng->vp_h = vp_h > 64 ? vp_h : 64;
    eng->dark_mode = dark_mode;
    eng->hover_node = WEB_NODE_NONE;
    eng->focus_node = WEB_NODE_NONE;
    eng->text_used = 1;
    eng->cur_layer_rank = 255;

    /* Node 0 is always #document */
    eng->node_cnt = 1;
    eng->nodes[0].tag = WEB_TAG_DOCUMENT;
    eng->nodes[0].parent = WEB_NODE_NONE;
    eng->nodes[0].first_child = WEB_NODE_NONE;
    eng->nodes[0].last_child = WEB_NODE_NONE;
    eng->nodes[0].next_sib = WEB_NODE_NONE;
    eng->nodes[0].prev_sib = WEB_NODE_NONE;
    eng->nodes[0].first_attr = -1;
    eng->nodes[0].box_idx = -1;
}

/* ==================== Entity Decoder & UTF-8 Transliteration ==================== */

static void append_codepoint_ascii(u32 cp, char *dst, usize *pos, usize cap) {
    if (*pos + 4 >= cap) return;
    if (cp == 0U) return;
    if (cp >= 0x20U && cp <= 0x7EU) {
        dst[(*pos)++] = (char)cp;
        return;
    }
    if (cp == '\n' || cp == '\r' || cp == '\t') {
        dst[(*pos)++] = (char)cp;
        return;
    }
    switch (cp) {
    case 0x00A0U: dst[(*pos)++] = ' '; return;                  /* nbsp */
    case 0x00A3U: dst[(*pos)++] = 'G'; dst[(*pos)++] = 'B'; dst[(*pos)++] = 'P'; return;
    case 0x00A5U: dst[(*pos)++] = 'Y'; return;
    case 0x00A9U: dst[(*pos)++] = '('; dst[(*pos)++] = 'c'; dst[(*pos)++] = ')'; return;
    case 0x00AEU: dst[(*pos)++] = '('; dst[(*pos)++] = 'R'; dst[(*pos)++] = ')'; return;
    case 0x2122U: dst[(*pos)++] = 'T'; dst[(*pos)++] = 'M'; return;
    case 0x00ABU: dst[(*pos)++] = '<'; dst[(*pos)++] = '<'; return;
    case 0x00BBU: dst[(*pos)++] = '>'; dst[(*pos)++] = '>'; return;
    case 0x00B0U: dst[(*pos)++] = 'd'; dst[(*pos)++] = 'e'; dst[(*pos)++] = 'g'; return;
    case 0x00B1U: dst[(*pos)++] = '+'; dst[(*pos)++] = '-'; return;
    case 0x00B7U: dst[(*pos)++] = '.'; return;
    case 0x00D7U: dst[(*pos)++] = 'x'; return;
    case 0x00F7U: dst[(*pos)++] = '/'; return;
    case 0x2013U: dst[(*pos)++] = '-'; return;                  /* ndash */
    case 0x2014U: dst[(*pos)++] = '-'; dst[(*pos)++] = '-'; return; /* mdash */
    case 0x2018U: case 0x2019U: dst[(*pos)++] = '\''; return;
    case 0x201CU: case 0x201DU: dst[(*pos)++] = '"'; return;
    case 0x2022U: dst[(*pos)++] = '*'; return;                  /* bull */
    case 0x2026U: dst[(*pos)++] = '.'; dst[(*pos)++] = '.'; dst[(*pos)++] = '.'; return;
    case 0x20ACU: dst[(*pos)++] = 'E'; dst[(*pos)++] = 'U'; dst[(*pos)++] = 'R'; return;
    case 0x2190U: dst[(*pos)++] = '<'; dst[(*pos)++] = '-'; return;
    case 0x2191U: dst[(*pos)++] = '^'; return;
    case 0x2192U: dst[(*pos)++] = '-'; dst[(*pos)++] = '>'; return;
    case 0x2193U: dst[(*pos)++] = 'v'; return;
    case 0x25B8U: case 0x25B6U: dst[(*pos)++] = '>'; return;
    case 0x25BEU: case 0x25BCU: dst[(*pos)++] = 'v'; return;
    case 0x2713U: case 0x2714U: dst[(*pos)++] = '+'; return;
    case 0x2715U: case 0x2716U: dst[(*pos)++] = 'x'; return;
    default: break;
    }
    /* Latin-1 accented fallback */
    if (cp >= 0xC0U && cp <= 0xC5U) { dst[(*pos)++] = 'A'; return; }
    if (cp == 0xC7U) { dst[(*pos)++] = 'C'; return; }
    if (cp >= 0xC8U && cp <= 0xCBU) { dst[(*pos)++] = 'E'; return; }
    if (cp >= 0xCCU && cp <= 0xCFU) { dst[(*pos)++] = 'I'; return; }
    if (cp == 0xD1U) { dst[(*pos)++] = 'N'; return; }
    if (cp >= 0xD2U && cp <= 0xD6U) { dst[(*pos)++] = 'O'; return; }
    if (cp >= 0xD9U && cp <= 0xDCU) { dst[(*pos)++] = 'U'; return; }
    if (cp >= 0xE0U && cp <= 0xE5U) { dst[(*pos)++] = 'a'; return; }
    if (cp == 0xE7U) { dst[(*pos)++] = 'c'; return; }
    if (cp >= 0xE8U && cp <= 0xEBU) { dst[(*pos)++] = 'e'; return; }
    if (cp >= 0xECU && cp <= 0xEFU) { dst[(*pos)++] = 'i'; return; }
    if (cp == 0xF1U) { dst[(*pos)++] = 'n'; return; }
    if (cp >= 0xF2U && cp <= 0xF6U) { dst[(*pos)++] = 'o'; return; }
    if (cp >= 0xF9U && cp <= 0xFCU) { dst[(*pos)++] = 'u'; return; }
    dst[(*pos)++] = ' ';
}

static usize decode_entity(const char *src, usize avail, u32 *out_cp) {
    if (avail < 3 || src[0] != '&') return 0;
    usize end = 1;
    while (end < avail && end < 12 && src[end] != ';' && src[end] != '&' && !web_isspace(src[end])) {
        end++;
    }
    if (end >= avail || src[end] != ';') return 0;
    const char *name = src + 1;
    usize nlen = end - 1;
    if (nlen == 0) return 0;

    if (name[0] == '#') {
        u32 cp = 0;
        if (nlen >= 3 && (name[1] == 'x' || name[1] == 'X')) {
            for (usize i = 2; i < nlen; i++) {
                char c = name[i];
                u32 d;
                if (c >= '0' && c <= '9') d = (u32)(c - '0');
                else if (c >= 'a' && c <= 'f') d = (u32)(c - 'a' + 10);
                else if (c >= 'A' && c <= 'F') d = (u32)(c - 'A' + 10);
                else return 0;
                if (cp > 0x10FFFFU) return 0;
                cp = (cp << 4) | d;
            }
        } else {
            for (usize i = 1; i < nlen; i++) {
                if (!web_isdigit(name[i])) return 0;
                if (cp > 0x10FFFFU) return 0;
                cp = cp * 10U + (u32)(name[i] - '0');
            }
        }
        *out_cp = cp;
        return end + 1;
    }

    static const struct { const char *n; u32 cp; } k_ents[] = {
        { "amp",    '&' },    { "lt",     '<' },    { "gt",     '>' },
        { "quot",   '"' },    { "apos",   '\'' },   { "nbsp",   0x00A0 },
        { "copy",   0x00A9 }, { "reg",    0x00AE }, { "trade",  0x2122 },
        { "mdash",  0x2014 }, { "ndash",  0x2013 }, { "hellip", 0x2026 },
        { "lsquo",  0x2018 }, { "rsquo",  0x2019 }, { "ldquo",  0x201C },
        { "rdquo",  0x201D }, { "bull",   0x2022 }, { "middot", 0x00B7 },
        { "laquo",  0x00AB }, { "raquo",  0x00BB }, { "times",  0x00D7 },
        { "divide", 0x00F7 }, { "plusmn", 0x00B1 }, { "deg",    0x00B0 },
        { "euro",   0x20AC }, { "pound",  0x00A3 }, { "yen",    0x00A5 },
        { "larr",   0x2190 }, { "uarr",   0x2191 }, { "rarr",   0x2192 },
        { "darr",   0x2193 }, { "check",  0x2713 },
    };
    for (usize i = 0; i < sizeof(k_ents) / sizeof(k_ents[0]); i++) {
        if (web_slice_eq_ci(name, nlen, k_ents[i].n)) {
            *out_cp = k_ents[i].cp;
            return end + 1;
        }
    }
    return 0;
}

static usize decode_text_into(const char *src, usize len, char *dst, usize cap) {
    usize sp = 0, dp = 0;
    while (sp < len && dp + 4 < cap) {
        u8 ch = (u8)src[sp];
        if (ch == '&') {
            u32 cp = 0;
            usize used = decode_entity(src + sp, len - sp, &cp);
            if (used > 0) {
                append_codepoint_ascii(cp, dst, &dp, cap);
                sp += used;
                continue;
            }
        }
        if (ch < 0x80U) {
            dst[dp++] = (char)ch;
            sp++;
            continue;
        }
        /* UTF-8 multi-byte decode */
        u32 cp = 0x20;
        usize step = 1;
        if ((ch & 0xE0U) == 0xC0U && sp + 1 < len && ((u8)src[sp + 1] & 0xC0U) == 0x80U) {
            cp = (((u32)(ch & 0x1FU)) << 6) | ((u32)src[sp + 1] & 0x3FU);
            step = 2;
        } else if ((ch & 0xF0U) == 0xE0U && sp + 2 < len &&
                   ((u8)src[sp + 1] & 0xC0U) == 0x80U && ((u8)src[sp + 2] & 0xC0U) == 0x80U) {
            cp = (((u32)(ch & 0x0FU)) << 12) | (((u32)src[sp + 1] & 0x3FU) << 6) | ((u32)src[sp + 2] & 0x3FU);
            step = 3;
        } else if ((ch & 0xF8U) == 0xF0U && sp + 3 < len &&
                   ((u8)src[sp + 1] & 0xC0U) == 0x80U && ((u8)src[sp + 2] & 0xC0U) == 0x80U &&
                   ((u8)src[sp + 3] & 0xC0U) == 0x80U) {
            cp = (((u32)(ch & 0x07U)) << 18) | (((u32)src[sp + 1] & 0x3FU) << 12) |
                 (((u32)src[sp + 2] & 0x3FU) << 6) | ((u32)src[sp + 3] & 0x3FU);
            step = 4;
        }
        append_codepoint_ascii(cp, dst, &dp, cap);
        sp += step;
    }
    if (cap > 0) dst[dp] = 0;
    return dp;
}

/* ==================== DOM Tree Helpers ==================== */

static i16 dom_alloc_node(WebEngine *eng, u8 tag) {
    if (eng->node_cnt >= WEB_MAX_NODES) return WEB_NODE_NONE;
    i16 idx = (i16)(eng->node_cnt++);
    WebNode *nd = &eng->nodes[idx];
    web_zero(nd, sizeof(*nd));
    nd->tag = tag;
    nd->parent = WEB_NODE_NONE;
    nd->first_child = WEB_NODE_NONE;
    nd->last_child = WEB_NODE_NONE;
    nd->next_sib = WEB_NODE_NONE;
    nd->prev_sib = WEB_NODE_NONE;
    nd->first_attr = -1;
    nd->box_idx = -1;
    return idx;
}

static void dom_append_child(WebEngine *eng, i16 parent_idx, i16 child_idx) {
    if (parent_idx < 0 || child_idx < 0) return;
    WebNode *p = &eng->nodes[parent_idx];
    WebNode *c = &eng->nodes[child_idx];
    c->parent = parent_idx;
    c->next_sib = WEB_NODE_NONE;
    c->prev_sib = p->last_child;
    if (p->last_child >= 0) {
        eng->nodes[p->last_child].next_sib = child_idx;
    } else {
        p->first_child = child_idx;
    }
    p->last_child = child_idx;
}

static void dom_add_attr(WebEngine *eng, i16 node_idx, const char *name, usize nlen,
                         const char *val, usize vlen) {
    if (node_idx < 0 || eng->attr_cnt >= WEB_MAX_ATTRS || nlen == 0) return;
    WebNode *nd = &eng->nodes[node_idx];
    usize dlen = decode_text_into(val, vlen, eng->scratch_c, sizeof(eng->scratch_c));
    if (nlen > 64) nlen = 64;
    if (dlen > 1020) dlen = 1020;

    u32 noff = web_pool_add(eng, name, nlen);
    if (noff == 0) return;
    i16 aidx = (i16)(eng->attr_cnt++);
    WebAttr *a = &eng->attrs[aidx];
    a->name_off = noff;
    a->name_len = (u16)nlen;
    a->val_off  = dlen > 0 ? web_pool_add(eng, eng->scratch_c, dlen) : 0;
    a->val_len  = (u16)(a->val_off ? dlen : 0);
    a->next_attr = -1;
    a->pad = 0;

    if (nd->first_attr < 0) {
        nd->first_attr = aidx;
    } else {
        i16 cur = nd->first_attr;
        u32 guard = 0;
        while (cur >= 0 && eng->attrs[cur].next_attr >= 0 && guard++ < WEB_MAX_ATTRS) {
            cur = eng->attrs[cur].next_attr;
        }
        if (cur >= 0 && guard < WEB_MAX_ATTRS) eng->attrs[cur].next_attr = aidx;
    }

    if (web_slice_eq_ci(name, nlen, "open")) nd->is_open = 1;
    else if (web_slice_eq_ci(name, nlen, "checked")) nd->checked = 1;
    else if (web_slice_eq_ci(name, nlen, "disabled")) nd->disabled = 1;
}

static void dom_emit_text(WebEngine *eng, i16 parent_idx, const char *src, usize len) {
    if (parent_idx < 0 || len == 0) return;
    usize off = 0;
    while (off < len) {
        usize chunk = len - off;
        if (chunk > sizeof(eng->scratch_a) - 8) chunk = sizeof(eng->scratch_a) - 8;
        usize dlen = decode_text_into(src + off, chunk, eng->scratch_a, sizeof(eng->scratch_a));
        off += chunk;
        if (dlen == 0) continue;
        /* Ignore pure whitespace nodes inside non-pre elements if no previous content */
        i16 tn = dom_alloc_node(eng, WEB_TAG_TEXT);
        if (tn < 0) return;
        u32 po = web_pool_add(eng, eng->scratch_a, dlen);
        if (po == 0) return;
        eng->nodes[tn].text_off = po;
        eng->nodes[tn].text_len = (u32)dlen;
        dom_append_child(eng, parent_idx, tn);
    }
}

/* ==================== Main HTML5 Parser ==================== */

static void parse_html_into(WebEngine *eng, i16 root_node, const char *html, usize len, bool skip_scripts) {
    if (!eng || !html || len == 0 || root_node < 0 || (u32)root_node >= eng->node_cnt) return;

    i16 stack[WEB_MAX_DEPTH];
    u32 sp = 0;
    stack[sp++] = root_node;

    usize i = 0;
    while (i < len) {
        /* Raw-text / RCDATA mode for script/style/title/textarea/noscript/template */
        u8 cur_tag = eng->nodes[stack[sp - 1]].tag;
        if (tag_is_rawtext(cur_tag)) {
            const char *tname = web_tag_name(cur_tag);
            usize tlen = web_strlen(tname);
            usize start = i;
            usize close_pos = len;
            usize after_close = len;
            while (i < len) {
                if (html[i] == '<' && i + 2 + tlen < len && html[i + 1] == '/' &&
                    web_slice_eq_ci(html + i + 2, tlen, tname)) {
                    char nx = html[i + 2 + tlen];
                    if (nx == '>' || web_isspace(nx) || nx == '/') {
                        close_pos = i;
                        usize j = i + 2 + tlen;
                        while (j < len && html[j] != '>') j++;
                        after_close = (j < len) ? (j + 1) : len;
                        break;
                    }
                }
                i++;
            }
            usize body_len = close_pos - start;
            if (cur_tag == WEB_TAG_STYLE && body_len > 0 && eng->inline_sheet_cnt < WEB_MAX_STYLESHEETS) {
                u32 soff = web_pool_add(eng, html + start, body_len);
                if (soff != 0) {
                    eng->inline_sheets[eng->inline_sheet_cnt].off = soff;
                    eng->inline_sheets[eng->inline_sheet_cnt].len = (u32)body_len;
                    eng->inline_sheets[eng->inline_sheet_cnt].origin = 1;
                    eng->inline_sheet_cnt++;
                }
            } else if (cur_tag == WEB_TAG_SCRIPT && !skip_scripts && !eng->ignore_scripts &&
                       eng->script_cnt < WEB_MAX_SCRIPTS) {
                i16 snode = stack[sp - 1];
                usize tl = 0, sl = 0;
                const char *tp = web_node_attr(eng, snode, "type", &tl);
                const char *src_a = web_node_attr(eng, snode, "src", &sl);
                bool is_js = true;
                bool is_mod = false;
                if (tp && tl > 0) {
                    if (web_slice_eq_ci(tp, tl, "module")) is_mod = true;
                    else if (!web_slice_eq_ci(tp, tl, "text/javascript") &&
                             !web_slice_eq_ci(tp, tl, "application/javascript") &&
                             !web_slice_eq_ci(tp, tl, "text/ecmascript")) {
                        is_js = false; /* skip application/json, application/ld+json, importmap */
                    }
                }
                if (is_js) {
                    WebScriptRef *sr = &eng->scripts[eng->script_cnt];
                    web_zero(sr, sizeof(*sr));
                    sr->node_idx = snode;
                    sr->is_module = is_mod ? 1 : 0;
                    sr->is_defer = web_node_has_attr(eng, snode, "defer") ? 1 : 0;
                    if (src_a && sl > 0) {
                        sr->is_ext = 1;
                        usize cl = sl < sizeof(sr->src) - 1 ? sl : sizeof(sr->src) - 1;
                        web_memcpy(sr->src, src_a, cl);
                        sr->src[cl] = 0;
                        eng->script_cnt++;
                    } else if (body_len > 0) {
                        u32 soff = web_pool_add(eng, html + start, body_len);
                        if (soff != 0) {
                            sr->off = soff;
                            sr->len = (u32)body_len;
                            eng->script_cnt++;
                        }
                    }
                }
            } else if (cur_tag == WEB_TAG_TITLE && body_len > 0) {
                usize dlen = decode_text_into(html + start, body_len, eng->scratch_c, sizeof(eng->title));
                usize tp = 0;
                for (usize k = 0; k < dlen && tp + 1 < sizeof(eng->title); k++) {
                    char c = eng->scratch_c[k];
                    if (web_isspace(c)) c = ' ';
                    if (c == ' ' && (tp == 0 || eng->title[tp - 1] == ' ')) continue;
                    eng->title[tp++] = c;
                }
                while (tp > 0 && eng->title[tp - 1] == ' ') tp--;
                eng->title[tp] = 0;
            } else if (cur_tag == WEB_TAG_TEXTAREA && body_len > 0) {
                dom_emit_text(eng, stack[sp - 1], html + start, body_len);
            }
            if (sp > 1) sp--;
            i = after_close;
            continue;
        }

        if (html[i] != '<') {
            usize start = i;
            while (i < len && html[i] != '<') i++;
            dom_emit_text(eng, stack[sp - 1], html + start, i - start);
            continue;
        }

        /* Comments <!-- ... --> (also handles --!>) */
        if (i + 3 < len && html[i + 1] == '!' && html[i + 2] == '-' && html[i + 3] == '-') {
            i += 4;
            bool closed = false;
            while (i + 2 < len) {
                if (html[i] == '-' && html[i + 1] == '-' && html[i + 2] == '>') { i += 3; closed = true; break; }
                if (i + 3 < len && html[i] == '-' && html[i + 1] == '-' && html[i + 2] == '!' && html[i + 3] == '>') {
                    i += 4; closed = true; break;
                }
                i++;
            }
            if (!closed) i = len;
            continue;
        }

        /* <!DOCTYPE ...> or bogus declaration */
        if (i + 1 < len && (html[i + 1] == '!' || html[i + 1] == '?')) {
            i += 2;
            while (i < len && html[i] != '>') i++;
            if (i < len) i++;
            continue;
        }

        /* Closing tag </name> */
        if (i + 1 < len && html[i + 1] == '/') {
            i += 2;
            usize ns = i;
            while (i < len && !web_isspace(html[i]) && html[i] != '>' && html[i] != '/') i++;
            usize nlen = i - ns;
            while (i < len && html[i] != '>') i++;
            if (i < len) i++;
            u8 ct = web_tag_from_slice(html + ns, nlen);
            if (ct != WEB_TAG_UNKNOWN && nlen > 0) {
                for (i32 k = (i32)sp - 1; k >= 1; k--) {
                    if (eng->nodes[stack[k]].tag == ct) {
                        sp = (u32)k;
                        break;
                    }
                }
            } else if (nlen > 0) {
                /* Pop most recent custom/unknown element within top 4 frames */
                i32 lim = ((i32)sp > 5) ? ((i32)sp - 4) : 1;
                for (i32 k = (i32)sp - 1; k >= lim; k--) {
                    if (eng->nodes[stack[k]].tag == WEB_TAG_UNKNOWN) {
                        sp = (u32)k;
                        break;
                    }
                }
            }
            continue;
        }

        /* Opening tag <name attrs...> */
        if (i + 1 >= len || !web_isalpha(html[i + 1])) {
            dom_emit_text(eng, stack[sp - 1], "<", 1);
            i++;
            continue;
        }

        i++; /* skip '<' */
        usize ns = i;
        while (i < len && (web_isalnum(html[i]) || html[i] == '-' || html[i] == '_' || html[i] == ':')) i++;
        u8 tag = web_tag_from_slice(html + ns, i - ns);

        /* Implicit HTML5 closing rules */
        while (sp > 1) {
            u8 top = eng->nodes[stack[sp - 1]].tag;
            if (top == WEB_TAG_P && tag_closes_p(tag)) { sp--; continue; }
            if (top == WEB_TAG_LI && tag == WEB_TAG_LI) { sp--; continue; }
            if ((top == WEB_TAG_DT || top == WEB_TAG_DD) && (tag == WEB_TAG_DT || tag == WEB_TAG_DD)) { sp--; continue; }
            if ((top == WEB_TAG_TD || top == WEB_TAG_TH) &&
                (tag == WEB_TAG_TD || tag == WEB_TAG_TH || tag == WEB_TAG_TR)) { sp--; continue; }
            if (top == WEB_TAG_TR && (tag == WEB_TAG_TR || tag == WEB_TAG_THEAD || tag == WEB_TAG_TBODY || tag == WEB_TAG_TFOOT)) { sp--; continue; }
            if ((top == WEB_TAG_THEAD || top == WEB_TAG_TBODY || top == WEB_TAG_TFOOT) &&
                (tag == WEB_TAG_THEAD || tag == WEB_TAG_TBODY || tag == WEB_TAG_TFOOT)) { sp--; continue; }
            if (top == WEB_TAG_OPTION && (tag == WEB_TAG_OPTION || tag == WEB_TAG_OPTGROUP)) { sp--; continue; }
            if (top == WEB_TAG_HEAD && tag == WEB_TAG_BODY) { sp--; continue; }
            break;
        }

        i16 nd = dom_alloc_node(eng, tag);
        if (nd >= 0) dom_append_child(eng, stack[sp - 1], nd);

        bool self_close = false;
        while (i < len) {
            while (i < len && web_isspace(html[i])) i++;
            if (i >= len) break;
            if (html[i] == '>') { i++; break; }
            if (html[i] == '/' && i + 1 < len && html[i + 1] == '>') {
                self_close = true;
                i += 2;
                break;
            }
            usize as = i;
            while (i < len && !web_isspace(html[i]) && html[i] != '=' && html[i] != '>' && html[i] != '/') i++;
            usize alen = i - as;
            if (alen == 0) { i++; continue; }
            while (i < len && web_isspace(html[i])) i++;
            const char *val = "";
            usize vlen = 0;
            if (i < len && html[i] == '=') {
                i++;
                while (i < len && web_isspace(html[i])) i++;
                if (i < len && (html[i] == '"' || html[i] == '\'')) {
                    char q = html[i++];
                    usize vs = i;
                    while (i < len && html[i] != q) i++;
                    val = html + vs;
                    vlen = i - vs;
                    if (i < len) i++;
                } else {
                    usize vs = i;
                    while (i < len && !web_isspace(html[i]) && html[i] != '>') i++;
                    val = html + vs;
                    vlen = i - vs;
                }
            }
            if (nd >= 0) dom_add_attr(eng, nd, html + as, alen, val, vlen);
        }

        /* Handle <base href>, <meta http-equiv>, and <link rel="stylesheet" href="..."> */
        if (nd >= 0 && tag == WEB_TAG_BASE) {
            usize hl = 0;
            const char *href = web_node_attr(eng, nd, "href", &hl);
            if (href && hl > 0) {
                char resolved[256];
                web_resolve_url(eng->base_href, href, resolved, sizeof(resolved));
                web_strcpy(eng->base_href, resolved, sizeof(eng->base_href));
            }
        } else if (nd >= 0 && tag == WEB_TAG_META) {
            usize hel = 0, cl = 0;
            const char *he = web_node_attr(eng, nd, "http-equiv", &hel);
            const char *cnt = web_node_attr(eng, nd, "content", &cl);
            if (he && cnt && cl > 0) {
                if (web_slice_eq_ci(he, hel, "Content-Security-Policy") && !eng->meta_csp[0]) {
                    usize take = cl < sizeof(eng->meta_csp) - 1 ? cl : sizeof(eng->meta_csp) - 1;
                    web_memcpy(eng->meta_csp, cnt, take);
                    eng->meta_csp[take] = 0;
                } else if (web_slice_eq_ci(he, hel, "refresh") && !eng->meta_refresh[0]) {
                    usize take = cl < sizeof(eng->meta_refresh) - 1 ? cl : sizeof(eng->meta_refresh) - 1;
                    web_memcpy(eng->meta_refresh, cnt, take);
                    eng->meta_refresh[take] = 0;
                }
            }
        } else if (nd >= 0 && tag == WEB_TAG_LINK && eng->ext_sheet_cnt < WEB_MAX_EXT_SHEETS) {
            usize rl = 0, hl = 0;
            const char *rel = web_node_attr(eng, nd, "rel", &rl);
            const char *href = web_node_attr(eng, nd, "href", &hl);
            if (rel && href && hl > 0) {
                bool is_ss = false;
                for (usize k = 0; k + 10 <= rl; k++) {
                    if (web_slice_eq_ci(rel + k, 10, "stylesheet")) { is_ss = true; break; }
                }
                if (is_ss) {
                    web_strcpy(eng->ext_sheets[eng->ext_sheet_cnt++], href, sizeof(eng->ext_sheets[0]));
                }
            }
        }

        if (nd >= 0 && !self_close && !web_tag_is_void(tag) && sp < WEB_MAX_DEPTH) {
            stack[sp++] = nd;
        }
    }
}

void web_parse_html(WebEngine *eng, const char *html, usize len) {
    if (!eng || !html || len == 0) return;
    if (eng->node_cnt == 0) web_engine_reset(eng, eng->vp_w, eng->vp_h, eng->dark_mode);
    parse_html_into(eng, 0, html, len, false);
}

void web_parse_html_fragment(WebEngine *eng, i32 parent_node, const char *html, usize len) {
    if (!eng || !html || len == 0 || parent_node < 0 || (u32)parent_node >= eng->node_cnt) return;
    parse_html_into(eng, (i16)parent_node, html, len, true);
    if (eng->text_used > eng->text_parse_end) eng->text_parse_end = eng->text_used;
    eng->text_style_end = 0;
}

/* ==================== Live DOM Mutation API ==================== */

static void dom_touch_text_pool(WebEngine *eng) {
    if (eng->text_used > eng->text_parse_end) eng->text_parse_end = eng->text_used;
    eng->text_style_end = 0;
}

i32 web_dom_create_node(WebEngine *eng, u8 tag) {
    if (!eng || tag >= WEB_TAG_COUNT) return WEB_NODE_NONE;
    return dom_alloc_node(eng, tag);
}

i32 web_dom_create_text(WebEngine *eng, const char *s, usize len) {
    if (!eng) return WEB_NODE_NONE;
    i16 tn = dom_alloc_node(eng, WEB_TAG_TEXT);
    if (tn < 0) return WEB_NODE_NONE;
    if (s && len > 0) {
        u32 po = web_pool_add(eng, s, len);
        if (po != 0) {
            eng->nodes[tn].text_off = po;
            eng->nodes[tn].text_len = (u32)len;
        }
        dom_touch_text_pool(eng);
    }
    return tn;
}

static bool dom_is_descendant(const WebEngine *eng, i32 anc, i32 node) {
    u32 guard = 0;
    while (node >= 0 && (u32)node < eng->node_cnt && guard++ < WEB_MAX_NODES) {
        if (node == anc) return true;
        node = eng->nodes[node].parent;
    }
    return false;
}

bool web_dom_remove_child(WebEngine *eng, i32 parent_idx, i32 child_idx) {
    if (!eng || parent_idx < 0 || child_idx < 0 ||
        (u32)parent_idx >= eng->node_cnt || (u32)child_idx >= eng->node_cnt) return false;
    WebNode *p = &eng->nodes[parent_idx];
    WebNode *c = &eng->nodes[child_idx];
    if (c->parent != parent_idx) return false;
    if (c->prev_sib >= 0) eng->nodes[c->prev_sib].next_sib = c->next_sib;
    else p->first_child = c->next_sib;
    if (c->next_sib >= 0) eng->nodes[c->next_sib].prev_sib = c->prev_sib;
    else p->last_child = c->prev_sib;
    c->parent = WEB_NODE_NONE;
    c->prev_sib = WEB_NODE_NONE;
    c->next_sib = WEB_NODE_NONE;
    eng->text_style_end = 0;
    return true;
}

bool web_dom_append_child(WebEngine *eng, i32 parent_idx, i32 child_idx) {
    if (!eng || parent_idx < 0 || child_idx < 0 ||
        (u32)parent_idx >= eng->node_cnt || (u32)child_idx >= eng->node_cnt) return false;
    if (parent_idx == child_idx || dom_is_descendant(eng, child_idx, parent_idx)) return false;
    WebNode *c = &eng->nodes[child_idx];
    if (c->parent >= 0) web_dom_remove_child(eng, c->parent, child_idx);
    dom_append_child(eng, (i16)parent_idx, (i16)child_idx);
    eng->text_style_end = 0;
    return true;
}

bool web_dom_insert_before(WebEngine *eng, i32 parent_idx, i32 new_idx, i32 ref_idx) {
    if (ref_idx < 0) return web_dom_append_child(eng, parent_idx, new_idx);
    if (!eng || parent_idx < 0 || new_idx < 0 ||
        (u32)parent_idx >= eng->node_cnt || (u32)new_idx >= eng->node_cnt || (u32)ref_idx >= eng->node_cnt) return false;
    if (new_idx == parent_idx || new_idx == ref_idx || dom_is_descendant(eng, new_idx, parent_idx)) return false;
    WebNode *r = &eng->nodes[ref_idx];
    if (r->parent != parent_idx) return false;
    WebNode *n = &eng->nodes[new_idx];
    if (n->parent >= 0) web_dom_remove_child(eng, n->parent, new_idx);
    n->parent = (i16)parent_idx;
    n->prev_sib = r->prev_sib;
    n->next_sib = (i16)ref_idx;
    if (r->prev_sib >= 0) eng->nodes[r->prev_sib].next_sib = (i16)new_idx;
    else eng->nodes[parent_idx].first_child = (i16)new_idx;
    r->prev_sib = (i16)new_idx;
    eng->text_style_end = 0;
    return true;
}

void web_dom_clear_children(WebEngine *eng, i32 parent_idx) {
    if (!eng || parent_idx < 0 || (u32)parent_idx >= eng->node_cnt) return;
    WebNode *p = &eng->nodes[parent_idx];
    i16 ch = p->first_child;
    u32 guard = 0;
    while (ch >= 0 && (u32)ch < eng->node_cnt && guard++ < WEB_MAX_NODES) {
        i16 nx = eng->nodes[ch].next_sib;
        eng->nodes[ch].parent = WEB_NODE_NONE;
        eng->nodes[ch].prev_sib = WEB_NODE_NONE;
        eng->nodes[ch].next_sib = WEB_NODE_NONE;
        ch = nx;
    }
    p->first_child = WEB_NODE_NONE;
    p->last_child = WEB_NODE_NONE;
    eng->text_style_end = 0;
}

bool web_dom_set_attr(WebEngine *eng, i32 node_idx, const char *name, const char *val) {
    if (!eng || node_idx < 0 || (u32)node_idx >= eng->node_cnt || !name || !name[0]) return false;
    usize nlen = web_strlen(name);
    usize vlen = val ? web_strlen(val) : 0;
    if (vlen > 1020) vlen = 1020;

    WebNode *nd = &eng->nodes[node_idx];
    i16 ai = nd->first_attr;
    i16 last = -1;
    u32 guard = 0;
    while (ai >= 0 && (u32)ai < eng->attr_cnt && guard++ < WEB_MAX_ATTRS) {
        WebAttr *a = &eng->attrs[ai];
        if (web_slice_eq_ci(eng->text_pool + a->name_off, a->name_len, name)) {
            u32 voff = vlen > 0 ? web_pool_add(eng, val, vlen) : 0;
            a->val_off = voff;
            a->val_len = (u16)(voff ? vlen : 0);
            if (web_slice_eq_ci(name, nlen, "open")) nd->is_open = 1;
            else if (web_slice_eq_ci(name, nlen, "checked")) nd->checked = 1;
            else if (web_slice_eq_ci(name, nlen, "disabled")) nd->disabled = 1;
            dom_touch_text_pool(eng);
            return true;
        }
        last = ai;
        ai = a->next_attr;
    }
    if (eng->attr_cnt >= WEB_MAX_ATTRS) return false;
    u32 noff = web_pool_add(eng, name, nlen > 64 ? 64 : nlen);
    if (noff == 0) return false;
    i16 na = (i16)(eng->attr_cnt++);
    WebAttr *a = &eng->attrs[na];
    a->name_off = noff;
    a->name_len = (u16)(nlen > 64 ? 64 : nlen);
    a->val_off = vlen > 0 ? web_pool_add(eng, val, vlen) : 0;
    a->val_len = (u16)(a->val_off ? vlen : 0);
    a->next_attr = -1;
    a->pad = 0;
    if (last >= 0) eng->attrs[last].next_attr = na;
    else nd->first_attr = na;
    if (web_slice_eq_ci(name, nlen, "open")) nd->is_open = 1;
    else if (web_slice_eq_ci(name, nlen, "checked")) nd->checked = 1;
    else if (web_slice_eq_ci(name, nlen, "disabled")) nd->disabled = 1;
    dom_touch_text_pool(eng);
    return true;
}

bool web_dom_remove_attr(WebEngine *eng, i32 node_idx, const char *name) {
    if (!eng || node_idx < 0 || (u32)node_idx >= eng->node_cnt || !name || !name[0]) return false;
    WebNode *nd = &eng->nodes[node_idx];
    i16 prev = -1;
    i16 ai = nd->first_attr;
    u32 guard = 0;
    while (ai >= 0 && (u32)ai < eng->attr_cnt && guard++ < WEB_MAX_ATTRS) {
        WebAttr *a = &eng->attrs[ai];
        if (web_slice_eq_ci(eng->text_pool + a->name_off, a->name_len, name)) {
            if (prev >= 0) eng->attrs[prev].next_attr = a->next_attr;
            else nd->first_attr = a->next_attr;
            if (web_streq_ci(name, "open")) nd->is_open = 0;
            else if (web_streq_ci(name, "checked")) nd->checked = 0;
            else if (web_streq_ci(name, "disabled")) nd->disabled = 0;
            eng->text_style_end = 0;
            return true;
        }
        prev = ai;
        ai = a->next_attr;
    }
    return false;
}

bool web_dom_set_text(WebEngine *eng, i32 node_idx, const char *s, usize len) {
    if (!eng || node_idx < 0 || (u32)node_idx >= eng->node_cnt) return false;
    WebNode *nd = &eng->nodes[node_idx];
    if (nd->tag == WEB_TAG_TEXT) {
        u32 po = (s && len > 0) ? web_pool_add(eng, s, len) : 0;
        nd->text_off = po;
        nd->text_len = (u32)(po ? len : 0);
        dom_touch_text_pool(eng);
        return true;
    }
    web_dom_clear_children(eng, node_idx);
    if (s && len > 0) {
        i32 tn = web_dom_create_text(eng, s, len);
        if (tn >= 0) web_dom_append_child(eng, node_idx, tn);
    }
    dom_touch_text_pool(eng);
    return true;
}

static void dom_collect_text_rec(const WebEngine *eng, i32 node_idx, char *out, usize *pos, usize cap, u32 depth) {
    if (node_idx < 0 || (u32)node_idx >= eng->node_cnt || depth > WEB_MAX_DEPTH || *pos + 1 >= cap) return;
    const WebNode *nd = &eng->nodes[node_idx];
    if (nd->tag == WEB_TAG_TEXT) {
        const char *t = eng->text_pool + nd->text_off;
        for (u32 i = 0; i < nd->text_len && *pos + 1 < cap; i++) out[(*pos)++] = t[i];
        return;
    }
    i16 ch = nd->first_child;
    u32 guard = 0;
    while (ch >= 0 && guard++ < WEB_MAX_NODES) {
        dom_collect_text_rec(eng, ch, out, pos, cap, depth + 1);
        ch = eng->nodes[ch].next_sib;
    }
}

usize web_dom_get_text(const WebEngine *eng, i32 node_idx, char *out, usize cap) {
    if (!out || cap == 0) return 0;
    out[0] = 0;
    if (!eng || node_idx < 0 || (u32)node_idx >= eng->node_cnt) return 0;
    usize p = 0;
    dom_collect_text_rec(eng, node_idx, out, &p, cap, 0);
    out[p] = 0;
    return p;
}

void web_dom_set_inner_html(WebEngine *eng, i32 node_idx, const char *html, usize len) {
    if (!eng || node_idx < 0 || (u32)node_idx >= eng->node_cnt) return;
    web_dom_clear_children(eng, node_idx);
    if (html && len > 0) web_parse_html_fragment(eng, node_idx, html, len);
    dom_touch_text_pool(eng);
}

static void dom_ser_append(char *out, usize *pos, usize cap, const char *s, usize n) {
    for (usize i = 0; i < n && *pos + 1 < cap; i++) out[(*pos)++] = s[i];
}

static void dom_ser_rec(const WebEngine *eng, i32 node_idx, char *out, usize *pos, usize cap, u32 depth) {
    if (node_idx < 0 || (u32)node_idx >= eng->node_cnt || depth > WEB_MAX_DEPTH || *pos + 1 >= cap) return;
    const WebNode *nd = &eng->nodes[node_idx];
    if (nd->tag == WEB_TAG_TEXT) {
        dom_ser_append(out, pos, cap, eng->text_pool + nd->text_off, nd->text_len);
        return;
    }
    const char *tn = web_tag_name(nd->tag);
    dom_ser_append(out, pos, cap, "<", 1);
    dom_ser_append(out, pos, cap, tn, web_strlen(tn));
    i16 ai = nd->first_attr;
    u32 guard = 0;
    while (ai >= 0 && (u32)ai < eng->attr_cnt && guard++ < WEB_MAX_ATTRS) {
        const WebAttr *a = &eng->attrs[ai];
        dom_ser_append(out, pos, cap, " ", 1);
        dom_ser_append(out, pos, cap, eng->text_pool + a->name_off, a->name_len);
        dom_ser_append(out, pos, cap, "=\"", 2);
        dom_ser_append(out, pos, cap, eng->text_pool + a->val_off, a->val_len);
        dom_ser_append(out, pos, cap, "\"", 1);
        ai = a->next_attr;
    }
    dom_ser_append(out, pos, cap, ">", 1);
    if (!web_tag_is_void(nd->tag)) {
        i16 ch = nd->first_child;
        u32 cguard = 0;
        while (ch >= 0 && cguard++ < WEB_MAX_NODES) {
            dom_ser_rec(eng, ch, out, pos, cap, depth + 1);
            ch = eng->nodes[ch].next_sib;
        }
        dom_ser_append(out, pos, cap, "</", 2);
        dom_ser_append(out, pos, cap, tn, web_strlen(tn));
        dom_ser_append(out, pos, cap, ">", 1);
    }
}

usize web_dom_get_inner_html(const WebEngine *eng, i32 node_idx, char *out, usize cap) {
    if (!out || cap == 0) return 0;
    out[0] = 0;
    if (!eng || node_idx < 0 || (u32)node_idx >= eng->node_cnt) return 0;
    usize p = 0;
    i16 ch = eng->nodes[node_idx].first_child;
    u32 guard = 0;
    while (ch >= 0 && guard++ < WEB_MAX_NODES) {
        dom_ser_rec(eng, ch, out, &p, cap, 0);
        ch = eng->nodes[ch].next_sib;
    }
    out[p] = 0;
    return p;
}

i32 web_dom_get_node_by_id(const WebEngine *eng, const char *id) {
    if (!eng || !id || !id[0]) return WEB_NODE_NONE;
    usize idl = web_strlen(id);
    for (u32 i = 0; i < eng->node_cnt; i++) {
        usize vl = 0;
        const char *v = web_node_attr(eng, (i32)i, "id", &vl);
        if (v && web_slice_eq(v, vl, id, idl)) return (i32)i;
    }
    return WEB_NODE_NONE;
}

/* ==================== Freestanding PNG / BMP / Base64 Image Decoder ==================== */

static u32 be32_img(const u8 *p) {
    return ((u32)p[0] << 24) | ((u32)p[1] << 16) | ((u32)p[2] << 8) | (u32)p[3];
}
static u32 le32_img(const u8 *p) {
    return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24);
}
static u16 le16_img(const u8 *p) {
    return (u16)((u16)p[0] | ((u16)p[1] << 8));
}

static i32 img_b64_val(char c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

static usize img_b64_decode(const char *s, usize slen, u8 *dst, usize cap) {
    usize dp = 0;
    u32 buf = 0;
    int bits = 0;
    for (usize i = 0; i < slen && dp < cap; i++) {
        if (s[i] == '=') break;
        i32 v = img_b64_val(s[i]);
        if (v < 0) continue;
        buf = (buf << 6) | (u32)v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            dst[dp++] = (u8)((buf >> bits) & 0xFFU);
        }
    }
    return dp;
}

/* Minimal RFC 1951 inflate for PNG IDAT (stored, fixed, dynamic Huffman) */
typedef struct {
    const u8 *src;
    usize     len;
    usize     pos;
    u64       bitbuf;
    u32       bitcnt;
} PngBits;

static void png_fill(PngBits *b, u32 need) {
    while (b->bitcnt < need && b->pos < b->len) {
        b->bitbuf |= (u64)b->src[b->pos++] << b->bitcnt;
        b->bitcnt += 8U;
    }
}
static bool png_read_bits(PngBits *b, u32 n, u32 *out) {
    if (n == 0) { *out = 0; return true; }
    png_fill(b, n);
    if (b->bitcnt < n) return false;
    *out = (u32)(b->bitbuf & ((1ULL << n) - 1ULL));
    b->bitbuf >>= n;
    b->bitcnt -= n;
    return true;
}

typedef struct {
    u16 count[16];
    u16 sym[320];
} PngHuff;

static bool png_huff_build(PngHuff *h, const u8 *lens, u32 n) {
    if (n > 320U) return false;
    web_zero(h->count, sizeof(h->count));
    for (u32 i = 0; i < n; i++) {
        if (lens[i] > 15U) return false;
        h->count[lens[i]]++;
    }
    if (h->count[0] == n) return true;
    i32 left = 1;
    for (u32 l = 1; l <= 15U; l++) { left = (left << 1) - (i32)h->count[l]; if (left < 0) return false; }
    u16 offs[16]; offs[1] = 0;
    for (u32 l = 1; l < 15U; l++) offs[l + 1] = (u16)(offs[l] + h->count[l]);
    for (u32 s = 0; s < n; s++) {
        u8 l = lens[s];
        if (l) { u16 ix = offs[l]++; if (ix >= 320U) return false; h->sym[ix] = (u16)s; }
    }
    return true;
}
static bool png_huff_dec(PngBits *b, const PngHuff *h, u32 *out) {
    u32 code = 0, first = 0, idx = 0;
    for (u32 l = 1; l <= 15U; l++) {
        u32 bit = 0;
        if (!png_read_bits(b, 1, &bit)) return false;
        code |= bit;
        u32 cnt = h->count[l];
        if (code < first + cnt) {
            u32 ix = idx + (code - first);
            if (ix >= 320U) return false;
            *out = h->sym[ix];
            return true;
        }
        idx += cnt; first = (first + cnt) << 1; code <<= 1;
    }
    return false;
}

static i64 png_inflate_zlib(const u8 *src, usize len, u8 *dst, usize cap) {
    if (!src || !dst || len < 6U) return -1;
    if ((src[0] & 0x0FU) != 8U || (src[1] & 0x20U) != 0U) return -1;
    static const u16 lb[29] = {3,4,5,6,7,8,9,10,11,13,15,17,19,23,27,31,35,43,51,59,67,83,99,115,131,163,195,227,258};
    static const u8  le[29] = {0,0,0,0,0,0,0,0,1,1,1,1,2,2,2,2,3,3,3,3,4,4,4,4,5,5,5,5,0};
    static const u16 db[30] = {1,2,3,4,5,7,9,13,17,25,33,49,65,97,129,193,257,385,513,769,1025,1537,2049,3073,4097,6145,8193,12289,16385,24577};
    static const u8  de[30] = {0,0,0,0,1,1,2,2,3,3,4,4,5,5,6,6,7,7,8,8,9,9,10,10,11,11,12,12,13,13};
    static const u8  co[19] = {16,17,18,0,8,7,9,6,10,5,11,4,12,3,13,2,14,1,15};

    PngBits b; web_zero(&b, sizeof(b)); b.src = src + 2; b.len = len - 6;
    PngHuff lh, dh, ch;
    u8 lens[320];
    usize dp = 0; u32 bfinal = 0, blks = 0;
    do {
        if (++blks > 16384U) return -1;
        u32 bt = 0;
        if (!png_read_bits(&b, 1, &bfinal) || !png_read_bits(&b, 2, &bt)) return -1;
        if (bt == 0U) {
            u32 drop = b.bitcnt & 7U; b.bitbuf >>= drop; b.bitcnt -= drop;
            u32 bl = 0, bn = 0;
            if (!png_read_bits(&b, 16, &bl) || !png_read_bits(&b, 16, &bn)) return -1;
            if (((bl ^ bn) & 0xFFFFU) != 0xFFFFU || bl > cap - dp) return -1;
            for (u32 k = 0; k < bl; k++) { u32 v = 0; if (!png_read_bits(&b, 8, &v)) return -1; dst[dp++] = (u8)v; }
            continue;
        }
        if (bt == 1U) {
            for (u32 i = 0; i <= 143U; i++) lens[i] = 8;
            for (u32 i = 144U; i <= 255U; i++) lens[i] = 9;
            for (u32 i = 256U; i <= 279U; i++) lens[i] = 7;
            for (u32 i = 280U; i <= 287U; i++) lens[i] = 8;
            if (!png_huff_build(&lh, lens, 288U)) return -1;
            for (u32 i = 0; i < 32U; i++) lens[i] = 5;
            if (!png_huff_build(&dh, lens, 32U)) return -1;
        } else if (bt == 2U) {
            u32 hlit = 0, hdist = 0, hclen = 0;
            if (!png_read_bits(&b, 5, &hlit) || !png_read_bits(&b, 5, &hdist) || !png_read_bits(&b, 4, &hclen)) return -1;
            u32 nl = hlit + 257U, nd = hdist + 1U, nc = hclen + 4U;
            if (nl > 286U || nd > 30U || nc > 19U) return -1;
            web_zero(lens, sizeof(lens));
            for (u32 i = 0; i < nc; i++) { u32 v = 0; if (!png_read_bits(&b, 3, &v)) return -1; lens[co[i]] = (u8)v; }
            if (!png_huff_build(&ch, lens, 19U)) return -1;
            u32 tot = nl + nd, ix = 0;
            web_zero(lens, sizeof(lens));
            while (ix < tot) {
                u32 s = 0; if (!png_huff_dec(&b, &ch, &s)) return -1;
                if (s < 16U) lens[ix++] = (u8)s;
                else {
                    u32 rep = 0; u8 val = 0;
                    if (s == 16U) { if (ix == 0 || !png_read_bits(&b, 2, &rep)) return -1; rep += 3U; val = lens[ix - 1]; }
                    else if (s == 17U) { if (!png_read_bits(&b, 3, &rep)) return -1; rep += 3U; }
                    else { if (!png_read_bits(&b, 7, &rep)) return -1; rep += 11U; }
                    if (ix + rep > tot) return -1;
                    for (u32 k = 0; k < rep; k++) lens[ix++] = val;
                }
            }
            if (!png_huff_build(&lh, lens, nl) || !png_huff_build(&dh, lens + nl, nd)) return -1;
        } else return -1;

        for (;;) {
            u32 s = 0; if (!png_huff_dec(&b, &lh, &s)) return -1;
            if (s < 256U) { if (dp >= cap) return -1; dst[dp++] = (u8)s; }
            else if (s == 256U) break;
            else {
                u32 li = s - 257U; if (li >= 29U) return -1;
                u32 lx = 0; if (!png_read_bits(&b, le[li], &lx)) return -1;
                u32 mlen = (u32)lb[li] + lx;
                u32 ds = 0; if (!png_huff_dec(&b, &dh, &ds) || ds >= 30U) return -1;
                u32 dx = 0; if (!png_read_bits(&b, de[ds], &dx)) return -1;
                u32 dist = (u32)db[ds] + dx;
                if (dist == 0 || dist > dp || mlen > cap - dp) return -1;
                for (u32 k = 0; k < mlen; k++) { dst[dp] = dst[dp - dist]; dp++; }
            }
        }
    } while (!bfinal);
    return (i64)dp;
}

static u8 paeth(u8 a, u8 b, u8 c) {
    i32 p = (i32)a + (i32)b - (i32)c;
    i32 pa = p - (i32)a; if (pa < 0) pa = -pa;
    i32 pb = p - (i32)b; if (pb < 0) pb = -pb;
    i32 pc = p - (i32)c; if (pc < 0) pc = -pc;
    if (pa <= pb && pa <= pc) return a;
    if (pb <= pc) return b;
    return c;
}

i32 web_img_find(const WebEngine *eng, const char *url) {
    if (!eng || !url || !url[0]) return -1;
    for (u32 i = 0; i < eng->image_cnt; i++) {
        if (eng->images[i].valid && web_slice_eq(eng->images[i].url, web_strlen(eng->images[i].url), url, web_strlen(url))) {
            return (i32)i;
        }
    }
    return -1;
}

static i32 img_decode_bmp(WebEngine *eng, const char *url, const u8 *d, usize len) {
    if (len < 54U || d[0] != 'B' || d[1] != 'M') return -1;
    u32 off = le32_img(d + 10);
    i32 w = (i32)le32_img(d + 18);
    i32 h_raw = (i32)le32_img(d + 22);
    u16 bpp = le16_img(d + 28);
    if (w <= 0 || h_raw == 0 || (bpp != 24U && bpp != 32U)) return -1;
    bool top_down = (h_raw < 0);
    i32 h = top_down ? -h_raw : h_raw;
    if (w > 1024 || h > 1024) return -1;
    u32 step = 1;
    while ((w / (i32)step) > 256 || (h / (i32)step) > 256) step++;
    u32 ow = (u32)(w / (i32)step);
    u32 oh = (u32)(h / (i32)step);
    if (ow == 0 || oh == 0 || ow * oh > eng->image_px_cap - eng->image_px_used) return -1;
    u32 row_bytes = (((u32)w * (u32)(bpp / 8U)) + 3U) & ~3U;
    if ((u64)off + (u64)row_bytes * (u64)h > len) return -1;

    u32 slot = eng->image_cnt++;
    u32 px_off = eng->image_px_used;
    u32 *dst = eng->image_pixels + px_off;
    for (u32 oy = 0; oy < oh; oy++) {
        i32 sy = top_down ? (i32)(oy * step) : (h - 1 - (i32)(oy * step));
        const u8 *row = d + off + (usize)sy * row_bytes;
        for (u32 ox = 0; ox < ow; ox++) {
            const u8 *px = row + (usize)(ox * step) * (bpp / 8U);
            u8 b = px[0], g = px[1], r = px[2], a = (bpp == 32U) ? px[3] : 255U;
            dst[oy * ow + ox] = WEB_ARGB(a, r, g, b);
        }
    }
    eng->image_px_used += ow * oh;
    WebImageSlot *is = &eng->images[slot];
    web_zero(is, sizeof(*is));
    is->w = (u16)ow; is->h = (u16)oh; is->px_off = px_off; is->valid = 1;
    web_strcpy(is->url, url, sizeof(is->url));
    return (i32)slot;
}

static i32 img_decode_png(WebEngine *eng, const char *url, const u8 *d, usize len) {
    static const u8 sig[8] = { 137, 80, 78, 71, 13, 10, 26, 10 };
    if (len < 33U) return -1;
    for (int k = 0; k < 8; k++) if (d[k] != sig[k]) return -1;

    u32 w = 0, h = 0; u8 bitd = 0, coltype = 0, interlace = 0;
    usize idat_len = 0;
    /* Use eng->scratch_a/b/c only up to pool limit? Use dedicated static decode cap (192 KiB max) in text_pool tail if free, else small static? Keep small bounded static in BSS (not in stack!) */
    static u8 s_idat[65536];
    static u8 s_raw[131072];

    usize p = 8;
    while (p + 12U <= len) {
        u32 clen = be32_img(d + p);
        if (p + 12U + clen > len) return -1;
        const u8 *ct = d + p + 4;
        const u8 *cd = d + p + 8;
        if (ct[0]=='I' && ct[1]=='H' && ct[2]=='D' && ct[3]=='R' && clen >= 13U) {
            w = be32_img(cd);
            h = be32_img(cd + 4);
            bitd = cd[8];
            coltype = cd[9];
            interlace = cd[12];
        } else if (ct[0]=='I' && ct[1]=='D' && ct[2]=='A' && ct[3]=='T') {
            if (idat_len + clen <= sizeof(s_idat)) {
                web_memcpy(s_idat + idat_len, cd, clen);
                idat_len += clen;
            } else {
                return -1;
            }
        } else if (ct[0]=='I' && ct[1]=='E' && ct[2]=='N' && ct[3]=='D') {
            break;
        }
        p += 12U + clen;
    }
    if (w == 0 || h == 0 || w > 512U || h > 512U || bitd != 8U || interlace != 0U) return -1;
    u32 bpp = (coltype == 6U) ? 4U : (coltype == 2U ? 3U : (coltype == 0U ? 1U : 0U));
    if (bpp == 0U || idat_len == 0U) return -1;
    u32 stride = w * bpp;
    u64 need_raw = (u64)h * (u64)(stride + 1U);
    if (need_raw > sizeof(s_raw)) return -1;
    i64 got = png_inflate_zlib(s_idat, idat_len, s_raw, sizeof(s_raw));
    if (got < (i64)need_raw) return -1;

    /* Unfilter scanlines in place */
    for (u32 y = 0; y < h; y++) {
        u8 *row = s_raw + (usize)y * (stride + 1U);
        u8 ft = row[0];
        u8 *cur = row + 1;
        u8 *prev = (y > 0) ? (s_raw + (usize)(y - 1) * (stride + 1U) + 1) : NULL;
        for (u32 x = 0; x < stride; x++) {
            u8 a = (x >= bpp) ? cur[x - bpp] : 0;
            u8 b = prev ? prev[x] : 0;
            u8 c = (prev && x >= bpp) ? prev[x - bpp] : 0;
            if (ft == 1U) cur[x] = (u8)(cur[x] + a);
            else if (ft == 2U) cur[x] = (u8)(cur[x] + b);
            else if (ft == 3U) cur[x] = (u8)(cur[x] + (((u32)a + (u32)b) >> 1));
            else if (ft == 4U) cur[x] = (u8)(cur[x] + paeth(a, b, c));
        }
    }

    u32 step = 1;
    while ((w / step) > 256U || (h / step) > 256U) step++;
    u32 ow = w / step, oh = h / step;
    if (ow == 0 || oh == 0 || ow * oh > eng->image_px_cap - eng->image_px_used) return -1;
    u32 slot = eng->image_cnt++;
    u32 px_off = eng->image_px_used;
    u32 *dst = eng->image_pixels + px_off;
    for (u32 oy = 0; oy < oh; oy++) {
        const u8 *cur = s_raw + (usize)(oy * step) * (stride + 1U) + 1;
        for (u32 ox = 0; ox < ow; ox++) {
            const u8 *px = cur + (usize)(ox * step) * bpp;
            if (bpp == 4U) dst[oy * ow + ox] = WEB_ARGB(px[3], px[0], px[1], px[2]);
            else if (bpp == 3U) dst[oy * ow + ox] = WEB_RGB(px[0], px[1], px[2]);
            else dst[oy * ow + ox] = WEB_RGB(px[0], px[0], px[0]);
        }
    }
    eng->image_px_used += ow * oh;
    WebImageSlot *is = &eng->images[slot];
    web_zero(is, sizeof(*is));
    is->w = (u16)ow; is->h = (u16)oh; is->px_off = px_off; is->valid = 1;
    web_strcpy(is->url, url, sizeof(is->url));
    return (i32)slot;
}

i32 web_img_decode(WebEngine *eng, const char *url, const u8 *data, usize len) {
    if (!eng || !eng->image_pixels || !url || !url[0] || !data || len == 0) return -1;
    i32 ex = web_img_find(eng, url);
    if (ex >= 0) return ex;
    if (eng->image_cnt >= WEB_MAX_IMAGES) return -1;

    /* data:image/...;base64,... */
    if (len > 22U && web_slice_eq_ci((const char *)data, 5, "data:")) {
        const char *cs = (const char *)data;
        usize comma = 0;
        for (usize i = 5; i < len && i < 96; i++) {
            if (cs[i] == ',') { comma = i; break; }
        }
        if (comma > 0 && comma + 1 < len) {
            static u8 s_b64[32768];
            usize bl = img_b64_decode(cs + comma + 1, len - comma - 1, s_b64, sizeof(s_b64));
            if (bl >= 8 && s_b64[0] == 137 && s_b64[1] == 80) return img_decode_png(eng, url, s_b64, bl);
            if (bl >= 54 && s_b64[0] == 'B' && s_b64[1] == 'M') return img_decode_bmp(eng, url, s_b64, bl);
        }
        return -1;
    }
    if (len >= 8 && data[0] == 137 && data[1] == 80) return img_decode_png(eng, url, data, len);
    if (len >= 54 && data[0] == 'B' && data[1] == 'M') return img_decode_bmp(eng, url, data, len);
    return -1;
}

/* ==================== RFC 3986 URL Resolver ==================== */

void web_resolve_url(const char *base_url, const char *rel, char *out, usize cap) {
    if (!out || cap == 0) return;
    out[0] = 0;
    if (!rel || !rel[0]) {
        if (base_url) web_strcpy(out, base_url, cap);
        return;
    }
    /* Already absolute URL (scheme://) */
    for (usize i = 0; rel[i] && i < 16; i++) {
        if (rel[i] == ':' && rel[i + 1] == '/' && rel[i + 2] == '/') {
            web_strcpy(out, rel, cap);
            return;
        }
        if (rel[i] == '/' || rel[i] == '?' || rel[i] == '#') break;
    }
    if (!base_url || !base_url[0]) {
        web_strcpy(out, rel, cap);
        return;
    }

    /* Fragment-only */
    if (rel[0] == '#') {
        usize bl = 0;
        while (base_url[bl] && base_url[bl] != '#' && bl + 1 < cap) {
            out[bl] = base_url[bl];
            bl++;
        }
        usize rl = 0;
        while (rel[rl] && bl + 1 < cap) out[bl++] = rel[rl++];
        out[bl] = 0;
        return;
    }

    /* Find scheme://origin end */
    usize scheme_end = 0;
    for (usize i = 0; base_url[i]; i++) {
        if (base_url[i] == ':' && base_url[i + 1] == '/' && base_url[i + 2] == '/') {
            scheme_end = i + 3;
            break;
        }
    }
    if (scheme_end == 0) {
        web_strcpy(out, rel, cap);
        return;
    }

    /* Protocol-relative //host/path */
    if (rel[0] == '/' && rel[1] == '/') {
        usize p = 0;
        usize sl = scheme_end - 2; /* keep "https:" */
        for (usize i = 0; i < sl && p + 1 < cap; i++) out[p++] = base_url[i];
        for (usize i = 0; rel[i] && p + 1 < cap; i++) out[p++] = rel[i];
        out[p] = 0;
        return;
    }

    usize origin_end = scheme_end;
    while (base_url[origin_end] && base_url[origin_end] != '/' &&
           base_url[origin_end] != '?' && base_url[origin_end] != '#') {
        origin_end++;
    }

    /* Query-relative ?query */
    if (rel[0] == '?') {
        usize ql = 0;
        while (base_url[ql] && base_url[ql] != '?' && base_url[ql] != '#' && ql + 1 < cap) {
            out[ql] = base_url[ql];
            ql++;
        }
        usize rl = 0;
        while (rel[rl] && ql + 1 < cap) out[ql++] = rel[rl++];
        out[ql] = 0;
        return;
    }

    /* Root-relative /path */
    if (rel[0] == '/') {
        usize p = 0;
        for (usize i = 0; i < origin_end && p + 1 < cap; i++) out[p++] = base_url[i];
        for (usize i = 0; rel[i] && p + 1 < cap; i++) out[p++] = rel[i];
        out[p] = 0;
        return;
    }

    /* Directory-relative path */
    usize dir_end = origin_end;
    for (usize i = origin_end; base_url[i] && base_url[i] != '?' && base_url[i] != '#'; i++) {
        if (base_url[i] == '/') dir_end = i + 1;
    }
    usize p = 0;
    for (usize i = 0; i < dir_end && p + 1 < cap; i++) out[p++] = base_url[i];
    if (p == origin_end && p + 1 < cap) out[p++] = '/';
    for (usize i = 0; rel[i] && p + 1 < cap; i++) out[p++] = rel[i];
    out[p] = 0;
}
