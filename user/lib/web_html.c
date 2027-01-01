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
    web_zero(eng, sizeof(*eng));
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
    if (nd->attr_count == 0) nd->attr_start = (u16)eng->attr_cnt;
    usize dlen = decode_text_into(val, vlen, eng->scratch_c, sizeof(eng->scratch_c));
    if (nlen > 64) nlen = 64;
    if (dlen > 1020) dlen = 1020;

    u32 noff = web_pool_add(eng, name, nlen);
    if (noff == 0) return;
    WebAttr *a = &eng->attrs[eng->attr_cnt++];
    a->name_off = noff;
    a->name_len = (u16)nlen;
    a->val_off  = dlen > 0 ? web_pool_add(eng, eng->scratch_c, dlen) : 0;
    a->val_len  = (u16)(a->val_off ? dlen : 0);
    nd->attr_count++;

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

void web_parse_html(WebEngine *eng, const char *html, usize len) {
    if (!eng || !html || len == 0) return;
    if (eng->node_cnt == 0) web_engine_reset(eng, eng->vp_w, eng->vp_h, eng->dark_mode);

    i16 stack[WEB_MAX_DEPTH];
    u32 sp = 0;
    stack[sp++] = 0; /* #document */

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

        /* Handle <base href> and <link rel="stylesheet" href="..."> */
        if (nd >= 0 && tag == WEB_TAG_BASE) {
            usize hl = 0;
            const char *href = web_node_attr(eng, nd, "href", &hl);
            if (href && hl > 0) {
                char resolved[256];
                web_resolve_url(eng->base_href, href, resolved, sizeof(resolved));
                web_strcpy(eng->base_href, resolved, sizeof(eng->base_href));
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
