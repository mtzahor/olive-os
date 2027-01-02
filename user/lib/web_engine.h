#pragma once

#include <olive/types.h>

/* Freestanding, pure-integer HTML5 + CSS3/CSS4 browser engine for Olive OS.
 * Zero libc, zero floating-point, bounded recursion, single caller-allocated arena. */

#define WEB_MAX_NODES       3072U
#define WEB_MAX_ATTRS       4096U
#define WEB_TEXT_POOL       393216U /* 384 KiB */
#define WEB_MAX_CSS_RULES   1024U
#define WEB_MAX_CSS_SELS    2048U
#define WEB_MAX_CSS_DECLS   8192U
#define WEB_MAX_CSS_VARS    128U
#define WEB_MAX_CSS_LAYERS  16U
#define WEB_MAX_STYLESHEETS 16U
#define WEB_MAX_EXT_SHEETS  8U
#define WEB_MAX_SCRIPTS     16U
#define WEB_MAX_IMAGES      16U
#define WEB_MAX_CANVAS_CMDS 256U
#define WEB_IMG_PX_POOL_CAP (512U * 1024U) /* bytes (131072 ARGB pixels) */
#define WEB_MAX_BOXES       3072U
#define WEB_MAX_DL_CMDS     6144U
#define WEB_MAX_LINKS       256U
#define WEB_MAX_CONTROLS    64U
#define WEB_MAX_DEPTH       48U
#define WEB_MAX_GRID_TRACKS 12U
#define WEB_MAX_MATCH_DECLS 256U
#define WEB_MAX_VAR_DEPTH   8U
#define WEB_MAX_SVGS        64U
#define WEB_MAX_TABLE_COLS  16U
#define WEB_MAX_FLEX_ITEMS  64U
#define WEB_MAX_SEL_PARTS   8U

#define WEB_NODE_NONE (-1)

/* ARGB helpers (0xAARRGGBB) */
#define WEB_ARGB(a, r, g, b) (((u32)(a) << 24) | ((u32)(r) << 16) | ((u32)(g) << 8) | (u32)(b))
#define WEB_RGB(r, g, b)     WEB_ARGB(255U, (r), (g), (b))
#define WEB_TRANSPARENT      0x00000000U

/* HTML5 element tags */
typedef enum {
    WEB_TAG_UNKNOWN = 0,
    WEB_TAG_DOCUMENT,
    WEB_TAG_TEXT,
    WEB_TAG_HTML,
    WEB_TAG_HEAD,
    WEB_TAG_BODY,
    WEB_TAG_TITLE,
    WEB_TAG_META,
    WEB_TAG_LINK,
    WEB_TAG_STYLE,
    WEB_TAG_BASE,
    WEB_TAG_SCRIPT,
    WEB_TAG_NOSCRIPT,
    WEB_TAG_TEMPLATE,
    WEB_TAG_HEADER,
    WEB_TAG_FOOTER,
    WEB_TAG_NAV,
    WEB_TAG_MAIN,
    WEB_TAG_SECTION,
    WEB_TAG_ARTICLE,
    WEB_TAG_ASIDE,
    WEB_TAG_ADDRESS,
    WEB_TAG_SEARCH,
    WEB_TAG_HGROUP,
    WEB_TAG_H1,
    WEB_TAG_H2,
    WEB_TAG_H3,
    WEB_TAG_H4,
    WEB_TAG_H5,
    WEB_TAG_H6,
    WEB_TAG_DIV,
    WEB_TAG_P,
    WEB_TAG_HR,
    WEB_TAG_PRE,
    WEB_TAG_BLOCKQUOTE,
    WEB_TAG_OL,
    WEB_TAG_UL,
    WEB_TAG_MENU,
    WEB_TAG_LI,
    WEB_TAG_DL,
    WEB_TAG_DT,
    WEB_TAG_DD,
    WEB_TAG_FIGURE,
    WEB_TAG_FIGCAPTION,
    WEB_TAG_A,
    WEB_TAG_EM,
    WEB_TAG_STRONG,
    WEB_TAG_SMALL,
    WEB_TAG_S,
    WEB_TAG_DEL,
    WEB_TAG_INS,
    WEB_TAG_CITE,
    WEB_TAG_Q,
    WEB_TAG_DFN,
    WEB_TAG_ABBR,
    WEB_TAG_CODE,
    WEB_TAG_VAR,
    WEB_TAG_SAMP,
    WEB_TAG_KBD,
    WEB_TAG_SUB,
    WEB_TAG_SUP,
    WEB_TAG_I,
    WEB_TAG_B,
    WEB_TAG_U,
    WEB_TAG_MARK,
    WEB_TAG_SPAN,
    WEB_TAG_BR,
    WEB_TAG_WBR,
    WEB_TAG_TIME,
    WEB_TAG_TABLE,
    WEB_TAG_CAPTION,
    WEB_TAG_COLGROUP,
    WEB_TAG_COL,
    WEB_TAG_THEAD,
    WEB_TAG_TBODY,
    WEB_TAG_TFOOT,
    WEB_TAG_TR,
    WEB_TAG_TH,
    WEB_TAG_TD,
    WEB_TAG_FORM,
    WEB_TAG_FIELDSET,
    WEB_TAG_LEGEND,
    WEB_TAG_LABEL,
    WEB_TAG_INPUT,
    WEB_TAG_BUTTON,
    WEB_TAG_SELECT,
    WEB_TAG_OPTION,
    WEB_TAG_OPTGROUP,
    WEB_TAG_TEXTAREA,
    WEB_TAG_OUTPUT,
    WEB_TAG_PROGRESS,
    WEB_TAG_METER,
    WEB_TAG_DETAILS,
    WEB_TAG_SUMMARY,
    WEB_TAG_DIALOG,
    WEB_TAG_IMG,
    WEB_TAG_PICTURE,
    WEB_TAG_SOURCE,
    WEB_TAG_SVG,
    WEB_TAG_RECT,
    WEB_TAG_CIRCLE,
    WEB_TAG_LINE,
    WEB_TAG_CANVAS,
    WEB_TAG_AUDIO,
    WEB_TAG_VIDEO,
    WEB_TAG_IFRAME,
    WEB_TAG_COUNT
} WebTag;

/* CSS enum values */
typedef enum {
    WEB_DISP_BLOCK = 0,
    WEB_DISP_INLINE,
    WEB_DISP_INLINE_BLOCK,
    WEB_DISP_FLEX,
    WEB_DISP_INLINE_FLEX,
    WEB_DISP_GRID,
    WEB_DISP_INLINE_GRID,
    WEB_DISP_LIST_ITEM,
    WEB_DISP_TABLE,
    WEB_DISP_TABLE_ROW,
    WEB_DISP_TABLE_CELL,
    WEB_DISP_TABLE_ROW_GROUP,
    WEB_DISP_TABLE_CAPTION,
    WEB_DISP_NONE
} WebDisplay;

typedef enum {
    WEB_POS_STATIC = 0,
    WEB_POS_RELATIVE,
    WEB_POS_ABSOLUTE,
    WEB_POS_FIXED,
    WEB_POS_STICKY
} WebPosition;

typedef enum {
    WEB_UNIT_AUTO = 0,
    WEB_UNIT_PX,
    WEB_UNIT_PCT,
    WEB_UNIT_VW,
    WEB_UNIT_VH,
    WEB_UNIT_FR,
    WEB_UNIT_NONE /* e.g. max-width: none */
} WebUnit;

typedef struct {
    i32 val; /* value in px (or pct*10, or fr*100) */
    u8  unit;
} WebLen;

typedef enum {
    WEB_ALIGN_LEFT = 0,
    WEB_ALIGN_CENTER,
    WEB_ALIGN_RIGHT,
    WEB_ALIGN_JUSTIFY
} WebTextAlign;

typedef enum {
    WEB_DECOR_NONE = 0,
    WEB_DECOR_UNDERLINE,
    WEB_DECOR_LINE_THROUGH,
    WEB_DECOR_OVERLINE
} WebTextDecor;

typedef enum {
    WEB_TT_NONE = 0,
    WEB_TT_UPPER,
    WEB_TT_LOWER,
    WEB_TT_CAP
} WebTextTransform;

typedef enum {
    WEB_WS_NORMAL = 0,
    WEB_WS_NOWRAP,
    WEB_WS_PRE,
    WEB_WS_PRE_WRAP
} WebWhiteSpace;

typedef enum {
    WEB_LIST_NONE = 0,
    WEB_LIST_DISC,
    WEB_LIST_CIRCLE,
    WEB_LIST_SQUARE,
    WEB_LIST_DECIMAL
} WebListStyle;

typedef enum {
    WEB_FLEX_ROW = 0,
    WEB_FLEX_ROW_REV,
    WEB_FLEX_COL,
    WEB_FLEX_COL_REV
} WebFlexDir;

typedef enum {
    WEB_JUST_START = 0,
    WEB_JUST_END,
    WEB_JUST_CENTER,
    WEB_JUST_BETWEEN,
    WEB_JUST_AROUND,
    WEB_JUST_EVENLY
} WebJustify;

typedef enum {
    WEB_ITEMS_STRETCH = 0,
    WEB_ITEMS_START,
    WEB_ITEMS_END,
    WEB_ITEMS_CENTER,
    WEB_ITEMS_AUTO
} WebAlignItems;

typedef enum {
    WEB_BDR_NONE = 0,
    WEB_BDR_SOLID,
    WEB_BDR_DASHED,
    WEB_BDR_DOTTED
} WebBorderStyle;

typedef enum {
    WEB_FLOAT_NONE = 0,
    WEB_FLOAT_LEFT,
    WEB_FLOAT_RIGHT
} WebFloatMode;

typedef enum {
    WEB_CLEAR_NONE = 0,
    WEB_CLEAR_LEFT,
    WEB_CLEAR_RIGHT,
    WEB_CLEAR_BOTH
} WebClearMode;

typedef enum {
    WEB_OVF_VISIBLE = 0,
    WEB_OVF_HIDDEN,
    WEB_OVF_AUTO,
    WEB_OVF_SCROLL
} WebOverflow;

/* Box side indices: CSS clockwise order */
#define WEB_TOP    0
#define WEB_RIGHT  1
#define WEB_BOTTOM 2
#define WEB_LEFT   3

typedef struct {
    u8     display;
    u8     visibility;       /* 0=visible, 1=hidden */
    u8     box_sizing;       /* 0=content-box, 1=border-box */
    u8     position;
    u8     float_mode;
    u8     clear_mode;
    u8     overflow;
    u8     opacity;          /* 0..255 */
    i16    z_index;
    u8     has_z_index;
    u8     has_grad;

    u32    color;            /* ARGB */
    u32    bg_color;         /* ARGB */
    u32    bg_grad_top;
    u32    bg_grad_bot;

    WebLen width;
    WebLen height;
    WebLen min_w;
    WebLen max_w;
    WebLen min_h;
    WebLen max_h;

    WebLen top;
    WebLen right;
    WebLen bottom;
    WebLen left;

    i32    margin[4];
    u8     margin_auto_l;
    u8     margin_auto_r;
    i32    padding[4];
    i32    border_w[4];
    u32    border_col[4];
    u8     border_style[4];
    i32    border_radius;

    i16    shadow_x;
    i16    shadow_y;
    i16    shadow_blur;
    u32    shadow_col;

    i16    font_size;        /* px */
    i16    font_weight;      /* 400=normal, 700=bold */
    u8     font_italic;
    u8     font_mono;
    i16    line_height;      /* px */
    u8     text_align;
    u8     text_decor;
    u8     text_transform;
    u8     white_space;
    u8     list_style;

    u8     flex_dir;
    u8     flex_wrap;        /* 0=nowrap, 1=wrap */
    u8     justify_content;
    u8     align_items;
    u8     align_self;
    i16    flex_grow;        /* scaled x100 */
    i16    flex_shrink;      /* scaled x100 */
    WebLen flex_basis;
    i16    order;

    i32    gap_row;
    i32    gap_col;

    u8     grid_cols;
    u8     grid_col_span;
    i16    grid_auto_min_w;
    WebLen grid_col_tracks[WEB_MAX_GRID_TRACKS];

    u32    before_off;       /* offset in text_pool (0 = none) */
    u32    before_len;
    u32    after_off;
    u32    after_len;
    u32    color_is_current;
} WebStyle;

/* DOM */
typedef struct {
    u32 name_off;
    u16 name_len;
    u32 val_off;
    u16 val_len;
    i16 next_attr;
    u16 pad;
} WebAttr;

typedef struct {
    u8  tag;
    u8  is_open;     /* for <details> */
    u8  checked;     /* for <input type=checkbox|radio> */
    u8  disabled;
    i16 parent;
    i16 first_child;
    i16 last_child;
    i16 next_sib;
    i16 prev_sib;
    i16 first_attr;
    u16 pad_a;
    u32 text_off;    /* for WEB_TAG_TEXT */
    u32 text_len;
    u16 var_start;   /* index into computed var table (optional) */
    u16 var_count;
    i16 box_idx;     /* primary layout box for hit testing/anchor scroll */
    u8  hovered;
    u8  focused;
} WebNode;

typedef struct {
    u32 off;
    u32 len;
    i16 node_idx;
    u8  is_ext;
    u8  is_defer;
    u8  is_module;
    u8  pad[3];
    char src[192];
} WebScriptRef;

typedef struct {
    u16 w;
    u16 h;
    u32 px_off;  /* pixel offset inside image_pixels[] */
    u8  valid;
    u8  pad[3];
    char url[192];
} WebImageSlot;

enum {
    WEB_CANVAS_FILL_RECT = 0,
    WEB_CANVAS_STROKE_RECT,
    WEB_CANVAS_CLEAR_RECT,
    WEB_CANVAS_LINE,
    WEB_CANVAS_CIRCLE,
    WEB_CANVAS_TEXT
};

typedef struct {
    i16 node_idx;
    u8  kind;
    u8  filled;
    i16 x, y, w, h, r;
    u16 pad;
    u32 color;
    u32 text_off;
    u32 text_len;
} WebCanvasCmd;

/* CSS OM */
typedef struct {
    u32 prop_off;
    u16 prop_len;
    u32 val_off;
    u16 val_len;
    u8  important;
    u8  is_custom;   /* --foo */
} WebCssDecl;

typedef struct {
    u32 sel_off;
    u16 sel_len;
    u16 spec_a;      /* #id */
    u16 spec_b;      /* .class, [attr], :pseudo */
    u16 spec_c;      /* type, ::pseudo */
    u8  pseudo_el;   /* 0=none, 1=before, 2=after */
    u8  pad;
} WebCssSel;

typedef struct {
    u16 sel_start;
    u16 sel_count;
    u16 decl_start;
    u16 decl_count;
    u8  origin;      /* 0=UA, 1=author */
    u8  layer_rank;  /* 0..254, 255=unlayered (highest) */
    u16 order;
} WebCssRule;

typedef struct {
    u32 name_off;
    u16 name_len;
    u32 val_off;
    u16 val_len;
    i16 owner_node;
} WebCssVar;

typedef struct {
    u32 off;
    u32 len;
    u8  origin;
} WebStylesheetRef;

/* Layout Box */
typedef struct {
    i16 node_idx;
    i16 parent;
    i16 first_child;
    i16 next_sib;
    i32 x, y, w, h;           /* border box in doc coords */
    i32 content_x, content_y, content_w, content_h;
    i32 margin[4];
    i32 padding[4];
    i32 border_w[4];
    i32 baseline;
    i16 z_index;
    u8  display;
    u8  is_link;
    i16 link_idx;
} WebBox;

/* Display List */
typedef enum {
    WEB_DL_RECT = 0,
    WEB_DL_RRECT,
    WEB_DL_GRAD_RRECT,
    WEB_DL_BORDER,
    WEB_DL_SHADOW,
    WEB_DL_TEXT,
    WEB_DL_LINE,
    WEB_DL_CIRCLE,
    WEB_DL_IMAGE,
    WEB_DL_CLIP_PUSH,
    WEB_DL_CLIP_POP
} WebDlKind;

typedef struct {
    u8  kind;
    u8  bold;
    u8  italic;
    u8  mono;
    u8  opacity;     /* 0..255 */
    u8  border_side; /* bitmask 1=T,2=R,4=B,8=L or 0=all */
    i16 z_index;
    u16 seq;
    i32 x, y, w, h;
    i32 r;           /* radius or line thickness */
    i32 font_px;
    u32 color;
    u32 color2;
    u32 text_off;
    u32 text_len;
} WebDisplayCmd;

/* Interactive links & form controls */
typedef struct {
    i16 node_idx;
    i32 x, y, w, h;
    char href[192];
} WebLink;

typedef enum {
    WEB_CTRL_TEXT = 0,
    WEB_CTRL_PASSWORD,
    WEB_CTRL_CHECKBOX,
    WEB_CTRL_RADIO,
    WEB_CTRL_BUTTON,
    WEB_CTRL_SUBMIT,
    WEB_CTRL_SELECT,
    WEB_CTRL_TEXTAREA,
    WEB_CTRL_DETAILS
} WebCtrlKind;

typedef struct {
    u8   kind;
    i16  node_idx;
    i16  form_node;
    i32  x, y, w, h;
    char name[32];
    char value[96];
} WebControl;

/* Text measurement callback (provided by app_browser or host tests) */
typedef void (*WebTextMeasureFn)(void *ctx, i32 font_px, bool bold, bool mono,
                                 const char *s, usize len, i32 *out_w, i32 *out_h);

/* Complete caller-allocated engine arena (zero static .bss in apps.elf) */
typedef struct {
    i32  vp_w;
    i32  vp_h;
    bool dark_mode;
    i32  content_h;
    i32  hover_node;
    i32  focus_node;

    char title[128];
    char base_href[256];
    char meta_csp[512];
    char meta_refresh[256];

    /* External stylesheet URLs discovered in HTML <link rel="stylesheet"> */
    char ext_sheets[WEB_MAX_EXT_SHEETS][192];
    u32  ext_sheet_cnt;

    /* Inline <style> slices discovered in HTML */
    WebStylesheetRef inline_sheets[WEB_MAX_STYLESHEETS];
    u32  inline_sheet_cnt;

    /* Scripts discovered in HTML <script> */
    WebScriptRef scripts[WEB_MAX_SCRIPTS];
    u32          script_cnt;

    /* Decoded images (pixels stored in caller-allocated VMO pool) */
    WebImageSlot images[WEB_MAX_IMAGES];
    u32          image_cnt;
    u32         *image_pixels;
    u32          image_px_cap;  /* in u32 pixels */
    u32          image_px_used;

    /* Canvas 2D command buffer */
    WebCanvasCmd canvas_cmds[WEB_MAX_CANVAS_CMDS];
    u32          canvas_cmd_cnt;

    bool ignore_scripts;

    /* Text pool (all strings: DOM text, attrs, CSS tokens, generated text) */
    char text_pool[WEB_TEXT_POOL];
    u32  text_used;
    u32  text_parse_end;
    u32  text_style_end;

    /* DOM tree */
    WebNode nodes[WEB_MAX_NODES];
    u32     node_cnt;
    WebAttr attrs[WEB_MAX_ATTRS];
    u32     attr_cnt;

    /* CSS OM */
    WebCssRule css_rules[WEB_MAX_CSS_RULES];
    u32        css_rule_cnt;
    WebCssSel  css_sels[WEB_MAX_CSS_SELS];
    u32        css_sel_cnt;
    WebCssDecl css_decls[WEB_MAX_CSS_DECLS];
    u32        css_decl_cnt;
    char       css_layers[WEB_MAX_CSS_LAYERS][32];
    u32        css_layer_cnt;
    u8         cur_layer_rank;
    u16        cur_css_order;

    /* Computed styles & inherited custom properties */
    WebStyle  styles[WEB_MAX_NODES];
    WebCssVar css_vars[WEB_MAX_CSS_VARS];
    u32       css_var_cnt;

    /* Layout & paint */
    WebBox        boxes[WEB_MAX_BOXES];
    u32           box_cnt;
    WebDisplayCmd dl[WEB_MAX_DL_CMDS];
    u32           dl_cnt;
    WebLink       links[WEB_MAX_LINKS];
    u32           link_cnt;
    WebControl    controls[WEB_MAX_CONTROLS];
    u32           control_cnt;

    /* Shared scratch (keeps Ring 3 64 KiB stacks tiny) */
    i32  layout_line_items[128];
    char scratch_a[4096];
    char scratch_b[4096];
    char scratch_c[1024];
    i32  flex_order[4][WEB_MAX_FLEX_ITEMS];
    i32  flex_base[4][WEB_MAX_FLEX_ITEMS];
    i32  flex_main[4][WEB_MAX_FLEX_ITEMS];
    i32  flex_cross[4][WEB_MAX_FLEX_ITEMS];
    i32  flex_grow[4][WEB_MAX_FLEX_ITEMS];
    i32  flex_shrink[4][WEB_MAX_FLEX_ITEMS];
    i32  grid_col_x[WEB_MAX_GRID_TRACKS];
    i32  grid_col_w[WEB_MAX_GRID_TRACKS];
    i32  tbl_col_w[WEB_MAX_TABLE_COLS];
    u32  match_idx[WEB_MAX_MATCH_DECLS];
    u64  match_key[WEB_MAX_MATCH_DECLS];
    u32  match_cnt;
    WebDisplayCmd dl_tmp[WEB_MAX_DL_CMDS];
} WebEngine;

/* ==================== Tiny freestanding string helpers ==================== */

static inline void web_zero(void *p, usize n) {
    u8 *b = (u8 *)p;
    while (n > 0 && (((usize)b & 7U) != 0U)) {
        *b++ = 0;
        n--;
    }
    u64 *w = (u64 *)b;
    usize words = n / 8U;
    for (usize i = 0; i < words; i++) w[i] = 0;
    b = (u8 *)(w + words);
    n &= 7U;
    for (usize i = 0; i < n; i++) b[i] = 0;
}

static inline void web_memcpy(void *dst, const void *src, usize n) {
    u8 *d = (u8 *)dst;
    const u8 *s = (const u8 *)src;
    for (usize i = 0; i < n; i++) d[i] = s[i];
}

static inline char web_lower(char c) {
    return (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c;
}

static inline char web_upper(char c) {
    return (c >= 'a' && c <= 'z') ? (char)(c - 32) : c;
}

static inline bool web_isspace(char c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f';
}

static inline bool web_isdigit(char c) {
    return c >= '0' && c <= '9';
}

static inline bool web_isalpha(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

static inline bool web_isalnum(char c) {
    return web_isalpha(c) || web_isdigit(c);
}

static inline usize web_strlen(const char *s) {
    usize n = 0;
    if (!s) return 0;
    while (s[n]) n++;
    return n;
}

static inline void web_strcpy(char *dst, const char *src, usize cap) {
    if (!dst || cap == 0) return;
    usize i = 0;
    if (src) {
        while (src[i] && i + 1 < cap) { dst[i] = src[i]; i++; }
    }
    dst[i] = 0;
}

static inline bool web_streq_ci(const char *a, const char *b) {
    if (!a || !b) return false;
    while (*a && *b) {
        if (web_lower(*a) != web_lower(*b)) return false;
        a++; b++;
    }
    return *a == 0 && *b == 0;
}

static inline bool web_slice_eq_ci(const char *s, usize slen, const char *lit) {
    usize i = 0;
    while (i < slen && lit[i]) {
        if (web_lower(s[i]) != web_lower(lit[i])) return false;
        i++;
    }
    return i == slen && lit[i] == 0;
}

static inline bool web_slice_eq(const char *a, usize alen, const char *b, usize blen) {
    if (alen != blen) return false;
    for (usize i = 0; i < alen; i++) {
        if (a[i] != b[i]) return false;
    }
    return true;
}

static inline bool web_slice_eq_ci2(const char *a, usize alen, const char *b, usize blen) {
    if (alen != blen) return false;
    for (usize i = 0; i < alen; i++) {
        if (web_lower(a[i]) != web_lower(b[i])) return false;
    }
    return true;
}

static inline u32 web_pool_add(WebEngine *eng, const char *s, usize len) {
    if (!eng || !s || len == 0) return 0;
    if (eng->text_used == 0) eng->text_used = 1; /* offset 0 reserved for "empty" */
    if (len >= WEB_TEXT_POOL || eng->text_used + len + 1U > WEB_TEXT_POOL) {
        return 0;
    }
    u32 off = eng->text_used;
    web_memcpy(eng->text_pool + off, s, len);
    eng->text_pool[off + len] = 0;
    eng->text_used += (u32)(len + 1U);
    return off;
}

static inline const char *web_node_attr(const WebEngine *eng, i32 node_idx, const char *name, usize *out_len) {
    if (!eng || node_idx < 0 || (u32)node_idx >= eng->node_cnt || !name) return NULL;
    i16 ai = eng->nodes[node_idx].first_attr;
    u32 guard = 0;
    while (ai >= 0 && (u32)ai < eng->attr_cnt && guard++ < WEB_MAX_ATTRS) {
        const WebAttr *a = &eng->attrs[ai];
        if (web_slice_eq_ci(eng->text_pool + a->name_off, a->name_len, name)) {
            if (out_len) *out_len = a->val_len;
            return eng->text_pool + a->val_off;
        }
        ai = a->next_attr;
    }
    return NULL;
}

static inline bool web_node_has_attr(const WebEngine *eng, i32 node_idx, const char *name) {
    return web_node_attr(eng, node_idx, name, NULL) != NULL;
}

/* ==================== Public Engine API ==================== */

void web_engine_reset(WebEngine *eng, i32 vp_w, i32 vp_h, bool dark_mode);
void web_parse_html(WebEngine *eng, const char *html, usize len);
void web_parse_html_fragment(WebEngine *eng, i32 parent_node, const char *html, usize len);
void web_parse_css(WebEngine *eng, const char *css, usize len, u8 origin);
void web_css_load_ua(WebEngine *eng);
bool web_css_match_selector(const WebEngine *eng, i32 node_idx, const char *sel, usize len);
void web_compute_styles(WebEngine *eng, i32 hover_node);
void web_layout_and_paint(WebEngine *eng, WebTextMeasureFn measure, void *mctx);
void web_resolve_url(const char *base_url, const char *rel, char *out, usize cap);
i32  web_hit_test_node(const WebEngine *eng, i32 doc_x, i32 doc_y);
i32  web_hit_test_link(const WebEngine *eng, i32 doc_x, i32 doc_y);
bool web_toggle_details(WebEngine *eng, i32 node_idx);
i32  web_find_anchor_y(const WebEngine *eng, const char *id);

/* Live DOM mutation API (used by JS engine & interactive browser forms) */
i32  web_dom_create_node(WebEngine *eng, u8 tag);
i32  web_dom_create_text(WebEngine *eng, const char *s, usize len);
bool web_dom_append_child(WebEngine *eng, i32 parent_idx, i32 child_idx);
bool web_dom_remove_child(WebEngine *eng, i32 parent_idx, i32 child_idx);
bool web_dom_insert_before(WebEngine *eng, i32 parent_idx, i32 new_idx, i32 ref_idx);
void web_dom_clear_children(WebEngine *eng, i32 parent_idx);
bool web_dom_set_attr(WebEngine *eng, i32 node_idx, const char *name, const char *val);
bool web_dom_remove_attr(WebEngine *eng, i32 node_idx, const char *name);
bool web_dom_set_text(WebEngine *eng, i32 node_idx, const char *s, usize len);
usize web_dom_get_text(const WebEngine *eng, i32 node_idx, char *out, usize cap);
void web_dom_set_inner_html(WebEngine *eng, i32 node_idx, const char *html, usize len);
usize web_dom_get_inner_html(const WebEngine *eng, i32 node_idx, char *out, usize cap);
i32  web_dom_get_node_by_id(const WebEngine *eng, const char *id);

/* Image decoding (PNG, 24/32-bit BMP, data:image/...;base64,...) */
i32  web_img_decode(WebEngine *eng, const char *url, const u8 *data, usize len);
i32  web_img_find(const WebEngine *eng, const char *url);

const char *web_tag_name(u8 tag);
u8   web_tag_from_slice(const char *s, usize len);
bool web_tag_is_void(u8 tag);
bool web_tag_is_block(u8 tag);
