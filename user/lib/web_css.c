#include "web_engine.h"

/* CSS3 / CSS4 Parser, Selectors Level 4, @media, @supports, @layer, CSS Nesting,
 * Custom Properties (--var / var()), calc/min/max/clamp, Color Level 4, Cascade.
 * Pure integer C11, zero libc, zero float, bounded recursion. */

/* ==================== Tiny integer/parsing helpers ==================== */

static i32 css_clamp_i32(i32 v, i32 lo, i32 hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static bool css_parse_i32_x100(const char *s, usize len, usize *pos, i32 *out_x100) {
    usize i = *pos;
    while (i < len && web_isspace(s[i])) i++;
    if (i >= len) return false;
    bool neg = false;
    if (s[i] == '-') { neg = true; i++; }
    else if (s[i] == '+') { i++; }
    if (i >= len || (!web_isdigit(s[i]) && s[i] != '.')) return false;

    i64 whole = 0;
    bool any = false;
    while (i < len && web_isdigit(s[i])) {
        any = true;
        if (whole < 10000000LL) whole = whole * 10LL + (i64)(s[i] - '0');
        i++;
    }
    i64 frac = 0;
    if (i < len && s[i] == '.') {
        i++;
        i64 scale = 10;
        while (i < len && web_isdigit(s[i])) {
            any = true;
            if (scale >= 1) { frac += (i64)(s[i] - '0') * scale; scale /= 10; }
            i++;
        }
    }
    if (!any) return false;
    i64 v = whole * 100LL + frac;
    if (v > 2000000000LL) v = 2000000000LL;
    if (neg) v = -v;
    *out_x100 = (i32)v;
    *pos = i;
    return true;
}

static usize css_trim(const char *s, usize len, const char **out_s) {
    usize a = 0, b = len;
    while (a < b && web_isspace(s[a])) a++;
    while (b > a && web_isspace(s[b - 1])) b--;
    *out_s = s + a;
    return b - a;
}

static usize css_skip_ws_cmt(const char *s, usize len, usize i) {
    while (i < len) {
        if (web_isspace(s[i])) { i++; continue; }
        if (i + 1 < len && s[i] == '/' && s[i + 1] == '*') {
            i += 2;
            while (i + 1 < len && !(s[i] == '*' && s[i + 1] == '/')) i++;
            i = (i + 1 < len) ? (i + 2) : len;
            continue;
        }
        break;
    }
    return i;
}

static usize css_find_matching(const char *s, usize len, usize open_pos, char open_c, char close_c) {
    i32 depth = 1;
    usize i = open_pos + 1;
    while (i < len && depth > 0) {
        char c = s[i];
        if (c == '"' || c == '\'') {
            char q = c;
            i++;
            while (i < len && s[i] != q) {
                if (s[i] == '\\' && i + 1 < len) i++;
                i++;
            }
            if (i < len) i++;
            continue;
        }
        if (i + 1 < len && c == '/' && s[i + 1] == '*') {
            i += 2;
            while (i + 1 < len && !(s[i] == '*' && s[i + 1] == '/')) i++;
            i = (i + 1 < len) ? (i + 2) : len;
            continue;
        }
        if (c == open_c) depth++;
        else if (c == close_c) depth--;
        if (depth == 0) return i;
        i++;
    }
    return len;
}

static int css_hex_val(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* ==================== Color Level 4 Parser ==================== */

typedef struct { const char *name; u32 rgb; } NamedColor;

static const NamedColor k_colors[] = {
    { "black", 0x000000 }, { "white", 0xFFFFFF }, { "red", 0xFF0000 },
    { "green", 0x008000 }, { "blue", 0x0000FF }, { "yellow", 0xFFFF00 },
    { "cyan", 0x00FFFF }, { "aqua", 0x00FFFF }, { "magenta", 0xFF00FF },
    { "fuchsia", 0xFF00FF }, { "gray", 0x808080 }, { "grey", 0x808080 },
    { "silver", 0xC0C0C0 }, { "maroon", 0x800000 }, { "olive", 0x808000 },
    { "lime", 0x00FF00 }, { "teal", 0x008080 }, { "navy", 0x000080 },
    { "purple", 0x800080 }, { "orange", 0xFFA500 }, { "orangered", 0xFF4500 },
    { "gold", 0xFFD700 }, { "pink", 0xFFC0CB }, { "hotpink", 0xFF69B4 },
    { "deeppink", 0xFF1493 }, { "crimson", 0xDC143C }, { "coral", 0xFF7F50 },
    { "salmon", 0xFA8072 }, { "tomato", 0xFF6347 }, { "firebrick", 0xB22222 },
    { "darkred", 0x8B0000 }, { "indianred", 0xCD5C5C }, { "khaki", 0xF0E68C },
    { "ivory", 0xFFFFF0 }, { "beige", 0xF5F5DC }, { "linen", 0xFAF0E6 },
    { "wheat", 0xF5DEB3 }, { "tan", 0xD2B48C }, { "brown", 0xA52A2A },
    { "chocolate", 0xD2691E }, { "sienna", 0xA0522D }, { "peru", 0xCD853F },
    { "darkgray", 0xA9A9A9 }, { "darkgrey", 0xA9A9A9 }, { "dimgray", 0x696969 },
    { "dimgrey", 0x696969 }, { "lightgray", 0xD3D3D3 }, { "lightgrey", 0xD3D3D3 },
    { "gainsboro", 0xDCDCDC }, { "whitesmoke", 0xF5F5F5 }, { "snow", 0xFFFAFA },
    { "aliceblue", 0xF0F8FF }, { "ghostwhite", 0xF8F8FF }, { "azure", 0xF0FFFF },
    { "mintcream", 0xF5FFFA }, { "honeydew", 0xF0FFF0 }, { "lavender", 0xE6E6FA },
    { "plum", 0xDDA0DD }, { "violet", 0xEE82EE }, { "orchid", 0xDA70D6 },
    { "indigo", 0x4B0082 }, { "rebeccapurple", 0x663399 }, { "slateblue", 0x6A5ACD },
    { "darkslateblue", 0x483D8B }, { "mediumpurple", 0x9370DB }, { "blueviolet", 0x8A2BE2 },
    { "royalblue", 0x4169E1 }, { "dodgerblue", 0x1E90FF }, { "deepskyblue", 0x00BFFF },
    { "skyblue", 0x87CEEB }, { "lightskyblue", 0x87CEFA }, { "lightblue", 0xADD8E6 },
    { "powderblue", 0xB0E0E6 }, { "steelblue", 0x4682B4 }, { "cornflowerblue", 0x6495ED },
    { "cadetblue", 0x5F9EA0 }, { "midnightblue", 0x191970 }, { "darkblue", 0x00008B },
    { "mediumblue", 0x0000CD }, { "turquoise", 0x40E0D0 }, { "mediumturquoise", 0x48D1CC },
    { "darkturquoise", 0x00CED1 }, { "darkcyan", 0x008B8B }, { "aquamarine", 0x7FFFD4 },
    { "seagreen", 0x2E8B57 }, { "mediumseagreen", 0x3CB371 }, { "lightseagreen", 0x20B2AA },
    { "forestgreen", 0x228B22 }, { "darkgreen", 0x006400 }, { "darkolivegreen", 0x556B2F },
    { "olivedrab", 0x6B8E23 }, { "yellowgreen", 0x9ACD32 }, { "limegreen", 0x32CD32 },
    { "chartreuse", 0x7FFF00 }, { "lawngreen", 0x7CFC00 }, { "springgreen", 0x00FF7F },
    { "lightgreen", 0x90EE90 }, { "palegreen", 0x98FB98 }, { "darkseagreen", 0x8FBC8F },
    { "darkslategray", 0x2F4F4F }, { "darkslategrey", 0x2F4F4F }, { "slategray", 0x708090 },
    { "slategrey", 0x708090 }, { "lightslategray", 0x778899 }, { "lightsteelblue", 0xB0C4DE },
    { "darkorange", 0xFF8C00 }, { "sandybrown", 0xF4A460 }, { "peachpuff", 0xFFDAB9 },
    { "moccasin", 0xFFE4B5 }, { "bisque", 0xFFE4C4 }, { "navajowhite", 0xFFDEAD },
    { "palegoldenrod", 0xEEE8AA }, { "goldenrod", 0xDAA520 }, { "darkgoldenrod", 0xB8860B },
    { "amber", 0xFFBF00 }, { "chocolate", 0xD2691E }, { "darkmagenta", 0x8B008B },
    { "darkviolet", 0x9400D3 }, { "mediumorchid", 0xBA55D3 }, { "thistle", 0xD8BFD8 },
    { "mistyrose", 0xFFE4E1 }, { "lavenderblush", 0xFFF0F5 }, { "lightcoral", 0xF08080 },
    { "rosybrown", 0xBC8F8F }, { "saddlebrown", 0x8B4513 }, { "burlywood", 0xDEB887 },
    { "cornsilk", 0xFFF8DC }, { "lemonchiffon", 0xFFFACD }, { "lightyellow", 0xFFFFE0 },
    { "floralwhite", 0xFFFAF0 }, { "seashell", 0xFFF5EE }, { "oldlace", 0xFDF5E6 },
    { "antiquewhite", 0xFAEBD7 }, { "papayawhip", 0xFFEFD5 }, { "blanchedalmond", 0xFFEBCD },
    { "lightcyan", 0xE0FFFF }, { "paleturquoise", 0xAFEEEE }, { "mediumspringgreen", 0x00FA9A },
    { "greenyellow", 0xADFF2F }, { "darkkhaki", 0xBDB76B }, { "mediumaquamarine", 0x66CDAA },
    { "hotpink", 0xFF69B4 }, { "palevioletred", 0xDB7093 }, { "mediumvioletred", 0xC71585 },
};

/* Pure integer HSL (h=0..360, s=0..100, l=0..100) -> RGB */
static u32 hsl_to_argb(i32 h, i32 s, i32 l, u32 a) {
    h = h % 360;
    if (h < 0) h += 360;
    s = css_clamp_i32(s, 0, 100);
    l = css_clamp_i32(l, 0, 100);
    i32 c = ((100 - (l * 2 - 100 >= 0 ? l * 2 - 100 : 100 - l * 2)) * s) / 100; /* 0..100 */
    i32 hseg = (h * 6) % 720; /* 0..719 */
    i32 absd = hseg >= 360 ? (hseg - 360) : (360 - hseg);
    i32 x = (c * (360 - absd)) / 360;
    i32 m = l - c / 2;
    i32 r = 0, g = 0, b = 0;
    if (h < 60)       { r = c; g = x; b = 0; }
    else if (h < 120) { r = x; g = c; b = 0; }
    else if (h < 180) { r = 0; g = c; b = x; }
    else if (h < 240) { r = 0; g = x; b = c; }
    else if (h < 300) { r = x; g = 0; b = c; }
    else              { r = c; g = 0; b = x; }
    u32 R = (u32)css_clamp_i32(((r + m) * 255) / 100, 0, 255);
    u32 G = (u32)css_clamp_i32(((g + m) * 255) / 100, 0, 255);
    u32 B = (u32)css_clamp_i32(((b + m) * 255) / 100, 0, 255);
    return WEB_ARGB(a, R, G, B);
}

static bool css_parse_color(const char *s, usize len, u32 current_col, u32 *out_argb) {
    len = css_trim(s, len, &s);
    if (len == 0 || !out_argb) return false;
    if (web_slice_eq_ci(s, len, "transparent")) { *out_argb = WEB_TRANSPARENT; return true; }
    if (web_slice_eq_ci(s, len, "currentcolor")) { *out_argb = current_col; return true; }
    if (s[0] == '#') {
        if (len == 4 || len == 5) {
            int r = css_hex_val(s[1]), g = css_hex_val(s[2]), b = css_hex_val(s[3]);
            int a = (len == 5) ? css_hex_val(s[4]) : 15;
            if (r < 0 || g < 0 || b < 0 || a < 0) return false;
            *out_argb = WEB_ARGB((u32)(a * 17), (u32)(r * 17), (u32)(g * 17), (u32)(b * 17));
            return true;
        }
        if (len == 7 || len == 9) {
            int r1 = css_hex_val(s[1]), r2 = css_hex_val(s[2]);
            int g1 = css_hex_val(s[3]), g2 = css_hex_val(s[4]);
            int b1 = css_hex_val(s[5]), b2 = css_hex_val(s[6]);
            int a = 255;
            if (r1 < 0 || r2 < 0 || g1 < 0 || g2 < 0 || b1 < 0 || b2 < 0) return false;
            if (len == 9) {
                int a1 = css_hex_val(s[7]), a2 = css_hex_val(s[8]);
                if (a1 < 0 || a2 < 0) return false;
                a = a1 * 16 + a2;
            }
            *out_argb = WEB_ARGB((u32)a, (u32)(r1 * 16 + r2), (u32)(g1 * 16 + g2), (u32)(b1 * 16 + b2));
            return true;
        }
        return false;
    }

    /* rgb()/rgba() and hsl()/hsla() (comma & CSS4 space/slash syntax) */
    bool is_rgb = (len > 4 && (web_slice_eq_ci(s, 4, "rgb(") || (len > 5 && web_slice_eq_ci(s, 5, "rgba("))));
    bool is_hsl = (len > 4 && (web_slice_eq_ci(s, 4, "hsl(") || (len > 5 && web_slice_eq_ci(s, 5, "hsla("))));
    if (is_rgb || is_hsl) {
        usize lp = 0;
        while (lp < len && s[lp] != '(') lp++;
        if (lp >= len) return false;
        usize rp = css_find_matching(s, len, lp, '(', ')');
        if (rp >= len) return false;
        const char *args = s + lp + 1;
        usize alen = rp - lp - 1;
        i32 vals[4] = { 0, 0, 0, 100 };
        bool pcts[4] = { false, false, false, false };
        int n = 0;
        usize p = 0;
        while (p < alen && n < 4) {
            while (p < alen && (web_isspace(args[p]) || args[p] == ',' || args[p] == '/')) p++;
            if (p >= alen) break;
            if (!css_parse_i32_x100(args, alen, &p, &vals[n])) break;
            if (p < alen && args[p] == '%') { pcts[n] = true; p++; }
            else if (p + 3 <= alen && web_slice_eq_ci(args + p, 3, "deg")) p += 3;
            n++;
        }
        if (n < 3) return false;
        u32 a = 255;
        if (n == 4) {
            if (pcts[3]) a = (u32)css_clamp_i32((i32)(((i64)vals[3] * 255LL) / 10000LL), 0, 255);
            else a = (u32)css_clamp_i32((i32)(((i64)vals[3] * 255LL) / 100LL), 0, 255);
        }
        if (is_rgb) {
            i32 r = pcts[0] ? (i32)(((i64)vals[0] * 255LL) / 10000LL) : vals[0] / 100;
            i32 g = pcts[1] ? (i32)(((i64)vals[1] * 255LL) / 10000LL) : vals[1] / 100;
            i32 b = pcts[2] ? (i32)(((i64)vals[2] * 255LL) / 10000LL) : vals[2] / 100;
            *out_argb = WEB_ARGB(a, (u32)css_clamp_i32(r, 0, 255),
                                    (u32)css_clamp_i32(g, 0, 255),
                                    (u32)css_clamp_i32(b, 0, 255));
            return true;
        }
        *out_argb = hsl_to_argb(vals[0] / 100, vals[1] / 100, vals[2] / 100, a);
        return true;
    }

    for (usize i = 0; i < sizeof(k_colors) / sizeof(k_colors[0]); i++) {
        if (web_slice_eq_ci(s, len, k_colors[i].name)) {
            *out_argb = 0xFF000000U | k_colors[i].rgb;
            return true;
        }
    }
    return false;
}

/* ==================== Length & Math Functions (calc/min/max/clamp) ==================== */

static bool css_parse_single_len(const char *s, usize len, i32 font_px, i32 vp_w, i32 vp_h,
                                 bool allow_unitless_px, WebLen *out) {
    len = css_trim(s, len, &s);
    if (len == 0) return false;
    if (web_slice_eq_ci(s, len, "auto")) { out->val = 0; out->unit = WEB_UNIT_AUTO; return true; }
    if (web_slice_eq_ci(s, len, "none")) { out->val = 0; out->unit = WEB_UNIT_NONE; return true; }

    usize p = 0;
    i32 v100 = 0;
    if (!css_parse_i32_x100(s, len, &p, &v100)) return false;
    while (p < len && web_isspace(s[p])) p++;
    const char *u = s + p;
    usize ulen = len - p;
    if (ulen == 0) {
        if (v100 == 0 || allow_unitless_px) { out->val = v100 / 100; out->unit = WEB_UNIT_PX; return true; }
        return false;
    }
    if (web_slice_eq_ci(u, ulen, "px"))  { out->val = v100 / 100; out->unit = WEB_UNIT_PX; return true; }
    if (web_slice_eq_ci(u, ulen, "rem")) { out->val = (i32)css_clamp_i32((i32)(((i64)v100 * 16LL) / 100LL), -100000, 100000); out->unit = WEB_UNIT_PX; return true; }
    if (web_slice_eq_ci(u, ulen, "em"))  { out->val = (i32)css_clamp_i32((i32)(((i64)v100 * (font_px > 0 ? font_px : 14)) / 100LL), -100000, 100000); out->unit = WEB_UNIT_PX; return true; }
    if (web_slice_eq_ci(u, ulen, "ch"))  { out->val = (i32)css_clamp_i32((i32)(((i64)v100 * ((font_px > 0 ? font_px : 14) / 2)) / 100LL), -100000, 100000); out->unit = WEB_UNIT_PX; return true; }
    if (web_slice_eq_ci(u, ulen, "pt"))  { out->val = (i32)css_clamp_i32((i32)(((i64)v100 * 4LL) / 300LL), -100000, 100000); out->unit = WEB_UNIT_PX; return true; }
    if (web_slice_eq_ci(u, ulen, "%"))   { out->val = v100 / 10; out->unit = WEB_UNIT_PCT; return true; }
    if (web_slice_eq_ci(u, ulen, "vw"))  { out->val = (i32)(((i64)v100 * vp_w) / 10000LL); out->unit = WEB_UNIT_PX; return true; }
    if (web_slice_eq_ci(u, ulen, "vh"))  { out->val = (i32)(((i64)v100 * vp_h) / 10000LL); out->unit = WEB_UNIT_PX; return true; }
    if (web_slice_eq_ci(u, ulen, "fr"))  { out->val = v100; out->unit = WEB_UNIT_FR; return true; }
    return false;
}

static i32 css_eval_calc_expr(const char *s, usize len, i32 font_px, i32 vp_w, i32 vp_h, i32 depth) {
    if (depth > 6) return 0;
    len = css_trim(s, len, &s);
    if (len == 0) return 0;
    /* Handle min/max/clamp/calc wrappers only when they span the entire expression */
    if (len > 5 && web_slice_eq_ci(s, 5, "calc(") &&
        css_find_matching(s, len, 4, '(', ')') == len - 1) {
        return css_eval_calc_expr(s + 5, len - 6, font_px, vp_w, vp_h, depth + 1);
    }
    if ((len > 4 && web_slice_eq_ci(s, 4, "min(")) ||
        (len > 4 && web_slice_eq_ci(s, 4, "max(")) ||
        (len > 6 && web_slice_eq_ci(s, 6, "clamp("))) {
        bool is_min = web_slice_eq_ci(s, 4, "min(");
        bool is_clamp = web_slice_eq_ci(s, 6, "clamp(");
        usize lp = is_clamp ? 5 : 3;
        usize rp = css_find_matching(s, len, lp, '(', ')');
        if (rp == len - 1) {
            const char *inner = s + lp + 1;
            usize ilen = rp - lp - 1;
            i32 vals[4] = { 0, 0, 0, 0 };
            int n = 0;
            usize st = 0;
            i32 pdep = 0;
            for (usize i = 0; i <= ilen && n < 4; i++) {
                if (i < ilen) {
                    if (inner[i] == '(') pdep++;
                    else if (inner[i] == ')') pdep--;
                }
                if (i == ilen || (inner[i] == ',' && pdep == 0)) {
                    vals[n++] = css_eval_calc_expr(inner + st, i - st, font_px, vp_w, vp_h, depth + 1);
                    st = i + 1;
                }
            }
            if (is_clamp && n >= 3) return css_clamp_i32(vals[1], vals[0], vals[2]);
            if (n >= 1) {
                i32 best = vals[0];
                for (int k = 1; k < n; k++) {
                    if (is_min && vals[k] < best) best = vals[k];
                    if (!is_min && vals[k] > best) best = vals[k];
                }
                return best;
            }
        }
    }
    /* Split simple additive terms (+/- surrounded by spaces or after digit/unit) */
    i32 sum = 0;
    i32 sign = 1;
    usize i = 0;
    while (i < len) {
        while (i < len && web_isspace(s[i])) i++;
        if (i >= len) break;
        if (s[i] == '+') { i++; continue; }
        if (s[i] == '-' && (i == 0 || web_isspace(s[i - 1])) &&
            i + 1 < len && (web_isspace(s[i + 1]) || s[i + 1] == '-' || s[i + 1] == '+')) {
            sign = -sign; i++; continue;
        }
        usize ts = i;
        i32 pdep = 0;
        while (i < len) {
            if (s[i] == '(') pdep++;
            else if (s[i] == ')') pdep--;
            else if (pdep == 0 && i > ts && (s[i] == '+' || (s[i] == '-' && web_isspace(s[i - 1])))) break;
            i++;
        }
        if (i == ts) { i++; continue; }
        const char *tok;
        usize tlen = css_trim(s + ts, i - ts, &tok);
        if (tlen > 0) {
            WebLen wl;
            if (css_parse_single_len(tok, tlen, font_px, vp_w, vp_h, true, &wl)) {
                i32 px = (wl.unit == WEB_UNIT_PCT) ? (wl.val * vp_w) / 1000 : wl.val;
                sum += sign * px;
            } else if (tlen > 4 && (web_slice_eq_ci(tok, 4, "min(") || web_slice_eq_ci(tok, 4, "max(") ||
                                    web_slice_eq_ci(tok, 5, "calc(") || web_slice_eq_ci(tok, 6, "clamp("))) {
                sum += sign * css_eval_calc_expr(tok, tlen, font_px, vp_w, vp_h, depth + 1);
            }
        }
        sign = 1;
    }
    return sum;
}

static bool css_parse_len(const char *s, usize len, i32 font_px, i32 vp_w, i32 vp_h, WebLen *out) {
    len = css_trim(s, len, &s);
    if (len == 0) return false;
    if ((len > 5 && web_slice_eq_ci(s, 5, "calc(")) ||
        (len > 4 && web_slice_eq_ci(s, 4, "min(")) ||
        (len > 4 && web_slice_eq_ci(s, 4, "max(")) ||
        (len > 6 && web_slice_eq_ci(s, 6, "clamp("))) {
        out->val = css_eval_calc_expr(s, len, font_px, vp_w, vp_h, 0);
        out->unit = WEB_UNIT_PX;
        return true;
    }
    return css_parse_single_len(s, len, font_px, vp_w, vp_h, false, out);
}

/* ==================== Specificity & Selector Parsing ==================== */

static void compute_specificity_d(const char *sel, usize len, u16 *out_a, u16 *out_b, u16 *out_c, u8 *out_pe, u32 depth) {
    u16 a = 0, b = 0, c = 0;
    u8 pe = 0;
    if (depth > 8) { *out_a = 0; *out_b = 0; *out_c = 0; *out_pe = 0; return; }
    usize i = 0;
    while (i < len) {
        char ch = sel[i];
        if (web_isspace(ch) || ch == '>' || ch == '+' || ch == '~' || ch == '*') { i++; continue; }
        if (ch == '#') {
            a++; i++;
            while (i < len && (web_isalnum(sel[i]) || sel[i] == '-' || sel[i] == '_')) i++;
        } else if (ch == '.') {
            b++; i++;
            while (i < len && (web_isalnum(sel[i]) || sel[i] == '-' || sel[i] == '_')) i++;
        } else if (ch == '[') {
            b++;
            usize close = css_find_matching(sel, len, i, '[', ']');
            i = (close < len) ? (close + 1) : len;
        } else if (ch == ':') {
            if (i + 1 < len && sel[i + 1] == ':') {
                i += 2;
                usize ns = i;
                while (i < len && (web_isalnum(sel[i]) || sel[i] == '-')) i++;
                if (web_slice_eq_ci(sel + ns, i - ns, "before")) pe = 1;
                else if (web_slice_eq_ci(sel + ns, i - ns, "after")) pe = 2;
                c++;
            } else {
                i++;
                usize ns = i;
                while (i < len && (web_isalnum(sel[i]) || sel[i] == '-')) i++;
                usize nlen = i - ns;
                bool is_where = web_slice_eq_ci(sel + ns, nlen, "where");
                bool is_fn = (i < len && sel[i] == '(');
                if (is_fn) {
                    usize close = css_find_matching(sel, len, i, '(', ')');
                    if (!is_where && (web_slice_eq_ci(sel + ns, nlen, "not") ||
                                      web_slice_eq_ci(sel + ns, nlen, "is"))) {
                        const char *arg = sel + i + 1;
                        usize argl = (close > i + 1) ? (close - i - 1) : 0;
                        u16 ma = 0, mb = 0, mc = 0;
                        u32 best = 0;
                        usize st = 0; i32 pd = 0;
                        for (usize k = 0; k <= argl; k++) {
                            if (k < argl) { if (arg[k] == '(') pd++; else if (arg[k] == ')') pd--; }
                            if (k == argl || (arg[k] == ',' && pd == 0)) {
                                u16 sa = 0, sb = 0, sc = 0; u8 spe = 0;
                                compute_specificity_d(arg + st, k - st, &sa, &sb, &sc, &spe, depth + 1);
                                u32 pack = ((u32)sa << 16) | ((u32)sb << 8) | (u32)sc;
                                if (pack >= best) { best = pack; ma = sa; mb = sb; mc = sc; }
                                st = k + 1;
                            }
                        }
                        a = (u16)(a + ma); b = (u16)(b + mb); c = (u16)(c + mc);
                    } else if (!is_where) {
                        b++;
                    }
                    i = (close < len) ? (close + 1) : len;
                } else {
                    if (web_slice_eq_ci(sel + ns, nlen, "before")) pe = 1;
                    else if (web_slice_eq_ci(sel + ns, nlen, "after")) pe = 2;
                    else b++;
                }
            }
        } else if (web_isalpha(ch)) {
            c++;
            while (i < len && (web_isalnum(sel[i]) || sel[i] == '-' || sel[i] == '_')) i++;
        } else {
            i++;
        }
    }
    *out_a = a; *out_b = b; *out_c = c; *out_pe = pe;
}

static void compute_specificity(const char *sel, usize len, u16 *out_a, u16 *out_b, u16 *out_c, u8 *out_pe) {
    compute_specificity_d(sel, len, out_a, out_b, out_c, out_pe, 0);
}

/* ==================== @media & @supports Evaluation ==================== */

static bool eval_media_feature(const WebEngine *eng, const char *feat, usize len) {
    len = css_trim(feat, len, &feat);
    if (len == 0) return true;
    if (web_slice_eq_ci(feat, len, "all") || web_slice_eq_ci(feat, len, "screen")) return true;
    if (web_slice_eq_ci(feat, len, "print") || web_slice_eq_ci(feat, len, "speech")) return false;
    if (feat[0] == '(' && feat[len - 1] == ')') {
        feat++; len -= 2;
        len = css_trim(feat, len, &feat);
    }
    usize colon = len;
    for (usize i = 0; i < len; i++) if (feat[i] == ':') { colon = i; break; }
    if (colon >= len) return true;
    const char *k, *v;
    usize kl = css_trim(feat, colon, &k);
    usize vl = css_trim(feat + colon + 1, len - colon - 1, &v);

    if (web_slice_eq_ci(k, kl, "prefers-color-scheme")) {
        if (web_slice_eq_ci(v, vl, "dark")) return eng->dark_mode;
        if (web_slice_eq_ci(v, vl, "light")) return !eng->dark_mode;
        return false;
    }
    if (web_slice_eq_ci(k, kl, "orientation")) {
        if (web_slice_eq_ci(v, vl, "landscape")) return eng->vp_w >= eng->vp_h;
        if (web_slice_eq_ci(v, vl, "portrait")) return eng->vp_h > eng->vp_w;
        return false;
    }
    WebLen wl;
    if (css_parse_len(v, vl, 16, eng->vp_w, eng->vp_h, &wl)) {
        i32 px = wl.val;
        if (web_slice_eq_ci(k, kl, "min-width"))  return eng->vp_w >= px;
        if (web_slice_eq_ci(k, kl, "max-width"))  return eng->vp_w <= px;
        if (web_slice_eq_ci(k, kl, "min-height")) return eng->vp_h >= px;
        if (web_slice_eq_ci(k, kl, "max-height")) return eng->vp_h <= px;
        if (web_slice_eq_ci(k, kl, "width"))      return eng->vp_w == px;
    }
    return false;
}

static bool eval_media_query_list(const WebEngine *eng, const char *q, usize len) {
    len = css_trim(q, len, &q);
    if (len == 0) return true;
    usize st = 0;
    for (usize i = 0; i <= len; i++) {
        if (i == len || q[i] == ',') {
            const char *one;
            usize ol = css_trim(q + st, i - st, &one);
            st = i + 1;
            if (ol == 0) continue;
            bool neg = false;
            if (ol > 4 && web_slice_eq_ci(one, 4, "not ")) { neg = true; one += 4; ol -= 4; }
            else if (ol > 5 && web_slice_eq_ci(one, 5, "only ")) { one += 5; ol -= 5; }
            /* Split by "and" outside parens */
            bool ok = true;
            usize ast = 0;
            i32 pd = 0;
            for (usize j = 0; j <= ol; j++) {
                if (j < ol) {
                    if (one[j] == '(') pd++;
                    else if (one[j] == ')') pd--;
                }
                bool is_and = (pd == 0 && j + 5 <= ol && web_isspace(one[j]) &&
                               web_slice_eq_ci(one + j + 1, 3, "and") && web_isspace(one[j + 4]));
                if (j == ol || is_and) {
                    const char *part;
                    usize pl = css_trim(one + ast, j - ast, &part);
                    if (pl > 0 && !eval_media_feature(eng, part, pl)) ok = false;
                    if (is_and) { j += 4; ast = j + 1; }
                }
            }
            if (neg) ok = !ok;
            if (ok) return true;
        }
    }
    return false;
}

static bool eval_supports(const char *q, usize len) {
    len = css_trim(q, len, &q);
    if (len == 0) return false;
    /* Handle top-level 'or' and 'and' combinators */
    i32 pd = 0;
    for (usize i = 0; i + 4 <= len; i++) {
        if (q[i] == '(') pd++;
        else if (q[i] == ')') pd--;
        else if (pd == 0 && i > 0 && web_isspace(q[i - 1]) &&
                 web_slice_eq_ci(q + i, 2, "or") && web_isspace(q[i + 2])) {
            return eval_supports(q, i) || eval_supports(q + i + 2, len - i - 2);
        }
    }
    pd = 0;
    for (usize i = 0; i + 5 <= len; i++) {
        if (q[i] == '(') pd++;
        else if (q[i] == ')') pd--;
        else if (pd == 0 && i > 0 && web_isspace(q[i - 1]) &&
                 web_slice_eq_ci(q + i, 3, "and") && web_isspace(q[i + 3])) {
            return eval_supports(q, i) && eval_supports(q + i + 3, len - i - 3);
        }
    }
    bool neg = false;
    if (len > 4 && web_slice_eq_ci(q, 4, "not ")) { neg = true; q += 4; len -= 4; len = css_trim(q, len, &q); }
    if (len >= 2 && q[0] == '(' && css_find_matching(q, len, 0, '(', ')') == len - 1) {
        q++; len -= 2; len = css_trim(q, len, &q);
    }
    usize colon = len;
    for (usize i = 0; i < len; i++) if (q[i] == ':') { colon = i; break; }
    bool res = false;
    if (colon < len) {
        const char *k, *v;
        usize kl = css_trim(q, colon, &k);
        usize vl = css_trim(q + colon + 1, len - colon - 1, &v);
        if (kl >= 2 && k[0] == '-' && k[1] == '-') res = true;
        else if (web_slice_eq_ci(k, kl, "display") &&
                 (web_slice_eq_ci(v, vl, "flex") || web_slice_eq_ci(v, vl, "grid") ||
                  web_slice_eq_ci(v, vl, "block") || web_slice_eq_ci(v, vl, "inline-flex"))) res = true;
        else if (web_slice_eq_ci(k, kl, "gap") || web_slice_eq_ci(k, kl, "border-radius") ||
                 web_slice_eq_ci(k, kl, "color") || web_slice_eq_ci(k, kl, "background") ||
                 web_slice_eq_ci(k, kl, "box-sizing") || web_slice_eq_ci(k, kl, "position")) res = true;
    }
    return neg ? !res : res;
}

static u8 css_layer_index(WebEngine *eng, const char *name, usize len) {
    len = css_trim(name, len, &name);
    if (len == 0) return 255;
    for (u32 i = 0; i < eng->css_layer_cnt; i++) {
        usize ll = web_strlen(eng->css_layers[i]);
        if (web_slice_eq_ci2(eng->css_layers[i], ll, name, len)) {
            return (u8)i;
        }
    }
    if (eng->css_layer_cnt < WEB_MAX_CSS_LAYERS) {
        usize cl = len < 31 ? len : 31;
        web_memcpy(eng->css_layers[eng->css_layer_cnt], name, cl);
        eng->css_layers[eng->css_layer_cnt][cl] = 0;
        return (u8)(eng->css_layer_cnt++);
    }
    return 255;
}

/* ==================== CSS Rule Parser (with CSS Nesting) ==================== */

static void parse_css_block(WebEngine *eng, const char *css, usize len, u8 origin,
                            const char *parent_sel, usize parent_len, u32 depth);

static void emit_css_rule(WebEngine *eng, const char *sel_list, usize sel_len,
                          const char *decls_src, usize decls_len, u8 origin,
                          const char *parent_sel, usize parent_len) {
    if (eng->css_rule_cnt >= WEB_MAX_CSS_RULES) return;
    u16 s_start = (u16)eng->css_sel_cnt;
    u16 d_start = (u16)eng->css_decl_cnt;

    /* Split selector list by comma outside ()/[] */
    usize st = 0;
    i32 pd = 0, bd = 0;
    for (usize i = 0; i <= sel_len; i++) {
        if (i < sel_len) {
            if (sel_list[i] == '(') pd++;
            else if (sel_list[i] == ')') pd--;
            else if (sel_list[i] == '[') bd++;
            else if (sel_list[i] == ']') bd--;
        }
        if (i == sel_len || (sel_list[i] == ',' && pd == 0 && bd == 0)) {
            const char *one;
            usize ol = css_trim(sel_list + st, i - st, &one);
            st = i + 1;
            if (ol == 0 || eng->css_sel_cnt >= WEB_MAX_CSS_SELS) continue;

            const char *final_sel = one;
            usize final_len = ol;
            /* Resolve CSS Nesting parent selector */
            if (parent_sel && parent_len > 0) {
                char buf[256];
                usize bp = 0;
                bool has_amp = false;
                for (usize k = 0; k < ol; k++) if (one[k] == '&') has_amp = true;
                if (has_amp) {
                    for (usize k = 0; k < ol && bp + 1 < sizeof(buf); k++) {
                        if (one[k] == '&') {
                            for (usize m = 0; m < parent_len && bp + 1 < sizeof(buf); m++) buf[bp++] = parent_sel[m];
                        } else {
                            buf[bp++] = one[k];
                        }
                    }
                } else {
                    for (usize m = 0; m < parent_len && bp + 1 < sizeof(buf); m++) buf[bp++] = parent_sel[m];
                    if (bp + 1 < sizeof(buf)) buf[bp++] = ' ';
                    for (usize k = 0; k < ol && bp + 1 < sizeof(buf); k++) buf[bp++] = one[k];
                }
                buf[bp] = 0;
                u32 soff = web_pool_add(eng, buf, bp);
                if (soff == 0) continue;
                final_sel = eng->text_pool + soff;
                final_len = bp;
            } else {
                u32 soff = web_pool_add(eng, one, ol);
                if (soff == 0) continue;
                final_sel = eng->text_pool + soff;
                final_len = ol;
            }
            WebCssSel *cs = &eng->css_sels[eng->css_sel_cnt++];
            cs->sel_off = (u32)(final_sel - eng->text_pool);
            cs->sel_len = (u16)final_len;
            compute_specificity(final_sel, final_len, &cs->spec_a, &cs->spec_b, &cs->spec_c, &cs->pseudo_el);
        }
    }
    if (eng->css_sel_cnt == s_start) return;

    /* Parse declarations separated by ';' (skip nested blocks here; handled by caller) */
    usize i = 0;
    while (i < decls_len) {
        i = css_skip_ws_cmt(decls_src, decls_len, i);
        if (i >= decls_len) break;
        usize dst = i;
        i32 pdep = 0;
        bool is_nested = false;
        while (i < decls_len) {
            char c = decls_src[i];
            if (c == '"' || c == '\'') {
                char q = c; i++;
                while (i < decls_len && decls_src[i] != q) { if (decls_src[i] == '\\' && i + 1 < decls_len) i++; i++; }
                if (i < decls_len) i++;
                continue;
            }
            if (c == '(') pdep++;
            else if (c == ')') pdep--;
            else if (c == '{' && pdep == 0) {
                is_nested = true;
                usize close = css_find_matching(decls_src, decls_len, i, '{', '}');
                i = (close < decls_len) ? (close + 1) : decls_len;
                break;
            } else if (c == ';' && pdep == 0) {
                break;
            }
            i++;
        }
        usize dend = i;
        if (i < decls_len && decls_src[i] == ';') i++;
        if (is_nested) continue;

        /* Find ':' separating prop and val */
        usize colon = dend;
        for (usize k = dst; k < dend; k++) {
            if (decls_src[k] == ':') { colon = k; break; }
        }
        if (colon >= dend) continue;
        const char *pn, *pv;
        usize pnl = css_trim(decls_src + dst, colon - dst, &pn);
        usize pvl = css_trim(decls_src + colon + 1, dend - colon - 1, &pv);
        if (pnl == 0 || pvl == 0 || eng->css_decl_cnt >= WEB_MAX_CSS_DECLS) continue;

        u8 imp = 0;
        if (pvl >= 10 && web_slice_eq_ci(pv + pvl - 10, 10, "!important")) {
            imp = 1;
            pvl = css_trim(pv, pvl - 10, &pv);
        }
        u32 po = web_pool_add(eng, pn, pnl);
        u32 vo = web_pool_add(eng, pv, pvl);
        if (po == 0 || vo == 0) continue;

        WebCssDecl *cd = &eng->css_decls[eng->css_decl_cnt++];
        cd->prop_off = po;
        cd->prop_len = (u16)pnl;
        cd->val_off = vo;
        cd->val_len = (u16)pvl;
        cd->important = imp;
        cd->is_custom = (pnl >= 2 && pn[0] == '-' && pn[1] == '-') ? 1 : 0;
    }

    if (eng->css_decl_cnt == d_start) {
        eng->css_sel_cnt = s_start;
        return;
    }
    WebCssRule *r = &eng->css_rules[eng->css_rule_cnt++];
    r->sel_start = s_start;
    r->sel_count = (u16)(eng->css_sel_cnt - s_start);
    r->decl_start = d_start;
    r->decl_count = (u16)(eng->css_decl_cnt - d_start);
    r->origin = origin;
    r->layer_rank = (origin == 0) ? 0 : eng->cur_layer_rank;
    r->order = eng->cur_css_order++;
}

static void parse_css_block(WebEngine *eng, const char *css, usize len, u8 origin,
                            const char *parent_sel, usize parent_len, u32 depth) {
    if (!eng || !css || depth > 12) return;
    usize i = 0;
    while (i < len) {
        i = css_skip_ws_cmt(css, len, i);
        if (i >= len) break;

        if (css[i] == '@') {
            i++;
            usize as = i;
            while (i < len && (web_isalnum(css[i]) || css[i] == '-')) i++;
            const char *an = css + as;
            usize al = i - as;
            usize ps = i;
            while (i < len && css[i] != '{' && css[i] != ';') i++;
            const char *prelude;
            usize pl = css_trim(css + ps, i - ps, &prelude);

            if (i < len && css[i] == ';') {
                if (web_slice_eq_ci(an, al, "layer")) {
                    usize ls = 0;
                    for (usize k = 0; k <= pl; k++) {
                        if (k == pl || prelude[k] == ',') {
                            css_layer_index(eng, prelude + ls, k - ls);
                            ls = k + 1;
                        }
                    }
                }
                i++;
                continue;
            }
            if (i >= len) break;
            usize close = css_find_matching(css, len, i, '{', '}');
            const char *body = css + i + 1;
            usize blen = (close > i + 1) ? (close - i - 1) : 0;
            i = (close < len) ? (close + 1) : len;

            if (web_slice_eq_ci(an, al, "media")) {
                if (eval_media_query_list(eng, prelude, pl)) {
                    parse_css_block(eng, body, blen, origin, parent_sel, parent_len, depth + 1);
                }
            } else if (web_slice_eq_ci(an, al, "supports")) {
                if (eval_supports(prelude, pl)) {
                    parse_css_block(eng, body, blen, origin, parent_sel, parent_len, depth + 1);
                }
            } else if (web_slice_eq_ci(an, al, "layer")) {
                u8 prev = eng->cur_layer_rank;
                eng->cur_layer_rank = css_layer_index(eng, prelude, pl);
                parse_css_block(eng, body, blen, origin, parent_sel, parent_len, depth + 1);
                eng->cur_layer_rank = prev;
            }
            /* @keyframes, @font-face, @page gracefully skipped */
            continue;
        }

        /* Read selector prelude until '{' (or skip stray ';') */
        usize hs = i;
        i32 pd = 0;
        while (i < len) {
            char c = css[i];
            if (c == '"' || c == '\'') {
                char q = c; i++;
                while (i < len && css[i] != q) { if (css[i] == '\\' && i + 1 < len) i++; i++; }
                if (i < len) i++;
                continue;
            }
            if (i + 1 < len && c == '/' && css[i + 1] == '*') {
                i += 2;
                while (i + 1 < len && !(css[i] == '*' && css[i + 1] == '/')) i++;
                i = (i + 1 < len) ? (i + 2) : len;
                continue;
            }
            if (c == '(') pd++;
            else if (c == ')') pd--;
            else if (c == '{' && pd == 0) break;
            else if (c == ';' && pd == 0) { hs = i + 1; }
            i++;
        }
        if (i >= len || css[i] != '{') break;
        const char *sel_p;
        usize sel_l = css_trim(css + hs, i - hs, &sel_p);
        usize close = css_find_matching(css, len, i, '{', '}');
        const char *body = css + i + 1;
        usize blen = (close > i + 1) ? (close - i - 1) : 0;
        i = (close < len) ? (close + 1) : len;

        if (sel_l == 0) continue;
        emit_css_rule(eng, sel_p, sel_l, body, blen, origin, parent_sel, parent_len);

        /* Check for nested rules inside body (CSS Nesting) */
        bool has_brace = false;
        for (usize k = 0; k < blen; k++) if (body[k] == '{') { has_brace = true; break; }
        if (has_brace && depth < 6) {
            /* Resolve first parent selector for nested context */
            char pbuf[192];
            usize plen = 0;
            if (parent_sel && parent_len > 0) {
                bool amp = false;
                for (usize k = 0; k < sel_l; k++) if (sel_p[k] == '&') amp = true;
                if (amp) {
                    for (usize k = 0; k < sel_l && plen + 1 < sizeof(pbuf); k++) {
                        if (sel_p[k] == '&') {
                            for (usize m = 0; m < parent_len && plen + 1 < sizeof(pbuf); m++) pbuf[plen++] = parent_sel[m];
                        } else pbuf[plen++] = sel_p[k];
                    }
                } else {
                    for (usize m = 0; m < parent_len && plen + 1 < sizeof(pbuf); m++) pbuf[plen++] = parent_sel[m];
                    if (plen + 1 < sizeof(pbuf)) pbuf[plen++] = ' ';
                    for (usize k = 0; k < sel_l && plen + 1 < sizeof(pbuf); k++) pbuf[plen++] = sel_p[k];
                }
            } else {
                for (usize k = 0; k < sel_l && plen + 1 < sizeof(pbuf); k++) pbuf[plen++] = sel_p[k];
            }
            pbuf[plen] = 0;
            /* Walk nested sub-blocks inside body */
            usize j = 0;
            while (j < blen) {
                j = css_skip_ws_cmt(body, blen, j);
                if (j >= blen) break;
                usize ns = j;
                i32 npd = 0;
                while (j < blen) {
                    char c = body[j];
                    if (c == '(') npd++;
                    else if (c == ')') npd--;
                    else if (c == ';' && npd == 0) { j++; ns = j; continue; }
                    else if (c == '{' && npd == 0) break;
                    j++;
                }
                if (j >= blen || body[j] != '{') break;
                const char *nsel;
                usize nsl = css_trim(body + ns, j - ns, &nsel);
                usize nc = css_find_matching(body, blen, j, '{', '}');
                const char *nbody = body + j + 1;
                usize nblen = (nc > j + 1) ? (nc - j - 1) : 0;
                j = (nc < blen) ? (nc + 1) : blen;
                if (nsl > 0) {
                    if (nsl >= 6 && nsel[0] == '@' && web_slice_eq_ci(nsel, 6, "@media")) {
                        if (eval_media_query_list(eng, nsel + 6, nsl - 6)) {
                            emit_css_rule(eng, pbuf, plen, nbody, nblen, origin, NULL, 0);
                        }
                    } else {
                        emit_css_rule(eng, nsel, nsl, nbody, nblen, origin, pbuf, plen);
                    }
                }
            }
        }
    }
}

void web_parse_css(WebEngine *eng, const char *css, usize len, u8 origin) {
    parse_css_block(eng, css, len, origin, NULL, 0, 0);
}

/* ==================== Built-in HTML5 User-Agent Stylesheet ==================== */

void web_css_load_ua(WebEngine *eng) {
    static const char k_ua[] =
        "head,title,meta,link,style,base,script,noscript,template,option,optgroup{display:none}"
        "[hidden]{display:none !important}"
        "html,body{display:block;margin:0;padding:0;font-size:14px;line-height:20px;color:#1e293b;background-color:#f8fafc}"
        "body{padding:16px}"
        "header,footer,nav,main,section,article,aside,address,search,hgroup,div,figure,figcaption,form,fieldset,dialog{display:block}"
        "h1{display:block;font-size:28px;font-weight:700;line-height:34px;margin:14px 0 8px 0}"
        "h2{display:block;font-size:20px;font-weight:700;line-height:26px;margin:12px 0 6px 0}"
        "h3{display:block;font-size:16px;font-weight:700;line-height:22px;margin:10px 0 5px 0}"
        "h4,h5,h6{display:block;font-size:14px;font-weight:700;line-height:20px;margin:8px 0 4px 0}"
        "p{display:block;margin:6px 0}"
        "hr{display:block;border-top:1px solid #cbd5e1;margin:12px 0;height:0}"
        "pre{display:block;font-family:monospace;font-size:13px;white-space:pre;padding:10px 12px;margin:8px 0;border-radius:6px;background-color:#0f172a;color:#e2e8f0;border:1px solid #334155}"
        "code,kbd,samp,var{font-family:monospace;font-size:13px}"
        "blockquote{display:block;margin:8px 0;padding:6px 14px;border-left:3px solid #6366f1;color:#475569}"
        "ul,ol,menu{display:block;margin:6px 0;padding-left:24px}"
        "ul,menu{list-style-type:disc}"
        "ol{list-style-type:decimal}"
        "li{display:list-item;margin:2px 0}"
        "dl{display:block;margin:6px 0}"
        "dt{display:block;font-weight:700}"
        "dd{display:block;margin-left:20px}"
        "a{color:#2563eb;text-decoration:underline}"
        "strong,b{font-weight:700}"
        "em,i,cite,dfn{font-style:italic}"
        "u,ins{text-decoration:underline}"
        "s,del{text-decoration:line-through}"
        "small{font-size:12px}"
        "mark{background-color:#fef08a;color:#1e293b;padding:0 3px;border-radius:3px}"
        "table{display:table;margin:8px 0;border-collapse:collapse;width:100%}"
        "caption{display:table-caption;font-weight:700;padding:4px 0}"
        "thead,tbody,tfoot{display:table-row-group}"
        "tr{display:table-row}"
        "th,td{display:table-cell;padding:6px 10px;border:1px solid #cbd5e1}"
        "th{font-weight:700;background-color:#e2e8f0}"
        "details{display:block;margin:8px 0;padding:8px 12px;border:1px solid #cbd5e1;border-radius:8px}"
        "summary{display:block;font-weight:700}"
        "button,input,select{display:inline-block;font-size:13px}"
        "button{padding:6px 14px;border-radius:6px;background-color:#3b82f6;color:#ffffff;font-weight:700;border:1px solid #2563eb}"
        "input{padding:5px 8px;border:1px solid #94a3b8;border-radius:5px;background-color:#ffffff;color:#0f172a}"
        "progress,meter{display:inline-block;height:14px;width:160px}"
        "fieldset{border:1px solid #cbd5e1;border-radius:6px;padding:10px;margin:8px 0}"
        "legend{font-weight:700;padding:0 4px}";
    web_parse_css(eng, k_ua, sizeof(k_ua) - 1, 0);
}

/* ==================== Selector Level 4 Matching ==================== */

static bool match_attr_sel(const WebEngine *eng, i32 node_idx, const char *expr, usize len) {
    len = css_trim(expr, len, &expr);
    if (len == 0) return false;
    bool ci = false;
    if (len >= 2 && (expr[len - 1] == 'i' || expr[len - 1] == 'I') && web_isspace(expr[len - 2])) {
        ci = true;
        len = css_trim(expr, len - 1, &expr);
    }
    usize op_pos = len;
    u8 op = 0; /* 0=exists, 1==, 2=~=, 3=|=, 4=^=, 5=$=, 6=*= */
    for (usize i = 0; i < len; i++) {
        if (expr[i] == '=') { op_pos = i; op = 1; break; }
        if (i + 1 < len && expr[i + 1] == '=') {
            if (expr[i] == '~') { op_pos = i; op = 2; break; }
            if (expr[i] == '|') { op_pos = i; op = 3; break; }
            if (expr[i] == '^') { op_pos = i; op = 4; break; }
            if (expr[i] == '$') { op_pos = i; op = 5; break; }
            if (expr[i] == '*') { op_pos = i; op = 6; break; }
        }
    }
    const char *an;
    usize al = css_trim(expr, op_pos, &an);
    if (al == 0) return false;
    char aname[64];
    usize cl = al < 63 ? al : 63;
    web_memcpy(aname, an, cl); aname[cl] = 0;
    usize vl = 0;
    const char *val = web_node_attr(eng, node_idx, aname, &vl);
    if (!val) return false;
    if (op == 0) return true;

    const char *want;
    usize wl = css_trim(expr + op_pos + (op == 1 ? 1 : 2), len - op_pos - (op == 1 ? 1 : 2), &want);
    if (wl >= 2 && ((want[0] == '"' && want[wl - 1] == '"') || (want[0] == '\'' && want[wl - 1] == '\''))) {
        want++; wl -= 2;
    }
    switch (op) {
    case 1: return ci ? web_slice_eq_ci2(val, vl, want, wl) : web_slice_eq(val, vl, want, wl);
    case 2: { /* ~= whitespace word */
        usize p = 0;
        while (p < vl) {
            while (p < vl && web_isspace(val[p])) p++;
            usize ws = p;
            while (p < vl && !web_isspace(val[p])) p++;
            if (p > ws && (ci ? web_slice_eq_ci2(val + ws, p - ws, want, wl) : web_slice_eq(val + ws, p - ws, want, wl)))
                return true;
        }
        return false;
    }
    case 3: /* |= */
        if (vl == wl && (ci ? web_slice_eq_ci2(val, vl, want, wl) : web_slice_eq(val, vl, want, wl))) return true;
        return vl > wl && val[wl] == '-' && (ci ? web_slice_eq_ci2(val, wl, want, wl) : web_slice_eq(val, wl, want, wl));
    case 4: return vl >= wl && (ci ? web_slice_eq_ci2(val, wl, want, wl) : web_slice_eq(val, wl, want, wl));
    case 5: return vl >= wl && (ci ? web_slice_eq_ci2(val + vl - wl, wl, want, wl) : web_slice_eq(val + vl - wl, wl, want, wl));
    case 6:
        if (wl == 0) return true;
        for (usize i = 0; i + wl <= vl; i++) {
            if (ci ? web_slice_eq_ci2(val + i, wl, want, wl) : web_slice_eq(val + i, wl, want, wl)) return true;
        }
        return false;
    default: return false;
    }
}

static bool match_nth(i32 idx1, const char *expr, usize len) {
    len = css_trim(expr, len, &expr);
    if (len == 0) return false;
    if (web_slice_eq_ci(expr, len, "odd"))  return (idx1 % 2) == 1;
    if (web_slice_eq_ci(expr, len, "even")) return (idx1 % 2) == 0;
    /* Parse An+B */
    i32 a = 0, b = 0;
    bool has_n = false;
    usize np = len;
    for (usize i = 0; i < len; i++) if (expr[i] == 'n' || expr[i] == 'N') { np = i; has_n = true; break; }
    if (!has_n) {
        usize p = 0; i32 v = 0;
        if (!css_parse_i32_x100(expr, len, &p, &v)) return false;
        return idx1 == (v / 100);
    }
    const char *ap; usize al = css_trim(expr, np, &ap);
    if (al == 0 || (al == 1 && ap[0] == '+')) a = 1;
    else if (al == 1 && ap[0] == '-') a = -1;
    else { usize p = 0; i32 v = 0; if (!css_parse_i32_x100(ap, al, &p, &v)) return false; a = v / 100; }
    if (np + 1 < len) {
        const char *bp; usize bl = css_trim(expr + np + 1, len - np - 1, &bp);
        if (bl > 0) {
            i32 bsign = 1;
            usize k = 0;
            if (bp[k] == '+') { bsign = 1; k++; }
            else if (bp[k] == '-') { bsign = -1; k++; }
            while (k < bl && web_isspace(bp[k])) k++;
            usize p = 0; i32 v = 0;
            if (k >= bl || !css_parse_i32_x100(bp + k, bl - k, &p, &v) || p != bl - k) return false;
            b = bsign * (v / 100);
        }
    }
    if (a == 0) return idx1 == b;
    i32 diff = idx1 - b;
    if (a > 0) return diff >= 0 && (diff % a) == 0;
    return diff <= 0 && ((-diff) % (-a)) == 0;
}

static bool match_selector_full(const WebEngine *eng, i32 node_idx, const char *sel, usize len, u32 depth);

static i32 elem_sibling_index(const WebEngine *eng, i32 node_idx, bool from_end, bool same_type) {
    const WebNode *nd = &eng->nodes[node_idx];
    if (nd->parent < 0) return 1;
    i32 idx = 1;
    i16 cur = from_end ? nd->next_sib : nd->prev_sib;
    while (cur >= 0) {
        const WebNode *s = &eng->nodes[cur];
        if (s->tag != WEB_TAG_TEXT && (!same_type || s->tag == nd->tag)) idx++;
        cur = from_end ? s->next_sib : s->prev_sib;
    }
    return idx;
}

static bool match_compound(const WebEngine *eng, i32 node_idx, const char *sel, usize len, u32 depth) {
    if (node_idx < 0 || (u32)node_idx >= eng->node_cnt || depth > 8) return false;
    const WebNode *nd = &eng->nodes[node_idx];
    if (nd->tag == WEB_TAG_TEXT || nd->tag == WEB_TAG_DOCUMENT) return false;
    len = css_trim(sel, len, &sel);
    if (len == 0) return false;

    usize i = 0;
    while (i < len) {
        char ch = sel[i];
        if (ch == '*') { i++; continue; }
        if (ch == '#') {
            i++;
            usize ns = i;
            while (i < len && (web_isalnum(sel[i]) || sel[i] == '-' || sel[i] == '_')) i++;
            usize il = 0;
            const char *id = web_node_attr(eng, node_idx, "id", &il);
            if (!id || !web_slice_eq(id, il, sel + ns, i - ns)) return false;
        } else if (ch == '.') {
            i++;
            usize ns = i;
            while (i < len && (web_isalnum(sel[i]) || sel[i] == '-' || sel[i] == '_')) i++;
            usize cl = 0;
            const char *cls = web_node_attr(eng, node_idx, "class", &cl);
            if (!cls) return false;
            bool found = false;
            usize p = 0;
            while (p < cl) {
                while (p < cl && web_isspace(cls[p])) p++;
                usize ws = p;
                while (p < cl && !web_isspace(cls[p])) p++;
                if (p > ws && web_slice_eq(cls + ws, p - ws, sel + ns, i - ns)) { found = true; break; }
            }
            if (!found) return false;
        } else if (ch == '[') {
            usize close = css_find_matching(sel, len, i, '[', ']');
            if (!match_attr_sel(eng, node_idx, sel + i + 1, (close > i + 1) ? (close - i - 1) : 0)) return false;
            i = (close < len) ? (close + 1) : len;
        } else if (ch == ':') {
            if (i + 1 < len && sel[i + 1] == ':') {
                i += 2;
                while (i < len && (web_isalnum(sel[i]) || sel[i] == '-')) i++;
                continue; /* ::before / ::after handled via cs->pseudo_el */
            }
            i++;
            usize ns = i;
            while (i < len && (web_isalnum(sel[i]) || sel[i] == '-')) i++;
            usize nlen = i - ns;
            const char *arg = NULL;
            usize argl = 0;
            if (i < len && sel[i] == '(') {
                usize close = css_find_matching(sel, len, i, '(', ')');
                arg = sel + i + 1;
                argl = (close > i + 1) ? (close - i - 1) : 0;
                i = (close < len) ? (close + 1) : len;
            }
            if (web_slice_eq_ci(sel + ns, nlen, "root")) {
                if (nd->tag != WEB_TAG_HTML) return false;
            } else if (web_slice_eq_ci(sel + ns, nlen, "first-child")) {
                if (elem_sibling_index(eng, node_idx, false, false) != 1) return false;
            } else if (web_slice_eq_ci(sel + ns, nlen, "last-child")) {
                if (elem_sibling_index(eng, node_idx, true, false) != 1) return false;
            } else if (web_slice_eq_ci(sel + ns, nlen, "only-child")) {
                if (elem_sibling_index(eng, node_idx, false, false) != 1 ||
                    elem_sibling_index(eng, node_idx, true, false) != 1) return false;
            } else if (web_slice_eq_ci(sel + ns, nlen, "first-of-type")) {
                if (elem_sibling_index(eng, node_idx, false, true) != 1) return false;
            } else if (web_slice_eq_ci(sel + ns, nlen, "last-of-type")) {
                if (elem_sibling_index(eng, node_idx, true, true) != 1) return false;
            } else if (web_slice_eq_ci(sel + ns, nlen, "nth-child") && arg) {
                if (!match_nth(elem_sibling_index(eng, node_idx, false, false), arg, argl)) return false;
            } else if (web_slice_eq_ci(sel + ns, nlen, "nth-last-child") && arg) {
                if (!match_nth(elem_sibling_index(eng, node_idx, true, false), arg, argl)) return false;
            } else if (web_slice_eq_ci(sel + ns, nlen, "empty")) {
                if (nd->first_child >= 0) return false;
            } else if (web_slice_eq_ci(sel + ns, nlen, "link") || web_slice_eq_ci(sel + ns, nlen, "any-link")) {
                if (nd->tag != WEB_TAG_A || !web_node_has_attr(eng, node_idx, "href")) return false;
            } else if (web_slice_eq_ci(sel + ns, nlen, "visited")) {
                return false;
            } else if (web_slice_eq_ci(sel + ns, nlen, "hover")) {
                if (!nd->hovered) return false;
            } else if (web_slice_eq_ci(sel + ns, nlen, "focus")) {
                if (!nd->focused) return false;
            } else if (web_slice_eq_ci(sel + ns, nlen, "checked")) {
                if (!nd->checked) return false;
            } else if (web_slice_eq_ci(sel + ns, nlen, "disabled")) {
                if (!nd->disabled) return false;
            } else if (web_slice_eq_ci(sel + ns, nlen, "enabled")) {
                if (nd->disabled) return false;
            } else if (web_slice_eq_ci(sel + ns, nlen, "open")) {
                if (!nd->is_open) return false;
            } else if (web_slice_eq_ci(sel + ns, nlen, "before") || web_slice_eq_ci(sel + ns, nlen, "after")) {
                continue;
            } else if (web_slice_eq_ci(sel + ns, nlen, "not") && arg) {
                usize st = 0; i32 pd = 0;
                for (usize k = 0; k <= argl; k++) {
                    if (k < argl) { if (arg[k] == '(') pd++; else if (arg[k] == ')') pd--; }
                    if (k == argl || (arg[k] == ',' && pd == 0)) {
                        if (match_selector_full(eng, node_idx, arg + st, k - st, depth + 1)) return false;
                        st = k + 1;
                    }
                }
            } else if ((web_slice_eq_ci(sel + ns, nlen, "is") || web_slice_eq_ci(sel + ns, nlen, "where")) && arg) {
                bool any = false;
                usize st = 0; i32 pd = 0;
                for (usize k = 0; k <= argl; k++) {
                    if (k < argl) { if (arg[k] == '(') pd++; else if (arg[k] == ')') pd--; }
                    if (k == argl || (arg[k] == ',' && pd == 0)) {
                        if (match_selector_full(eng, node_idx, arg + st, k - st, depth + 1)) { any = true; break; }
                        st = k + 1;
                    }
                }
                if (!any) return false;
            } else if (web_slice_eq_ci(sel + ns, nlen, "has") && arg) {
                /* Basic :has(descendant) matcher bounded by WEB_MAX_NODES */
                bool matched = false;
                i16 cur = nd->first_child;
                u32 visited = 0;
                while (cur >= 0 && (u32)cur < eng->node_cnt && visited++ < 128U) {
                    if (match_selector_full(eng, cur, arg, argl, depth + 1)) { matched = true; break; }
                    if (eng->nodes[cur].first_child >= 0) cur = eng->nodes[cur].first_child;
                    else {
                        while (cur >= 0 && cur != node_idx && eng->nodes[cur].next_sib < 0) cur = eng->nodes[cur].parent;
                        if (cur == node_idx || cur < 0) break;
                        cur = eng->nodes[cur].next_sib;
                    }
                }
                if (!matched) return false;
            } else {
                return false;
            }
        } else if (web_isalpha(ch)) {
            usize ns = i;
            while (i < len && (web_isalnum(sel[i]) || sel[i] == '-' || sel[i] == '_')) i++;
            const char *tn = web_tag_name(nd->tag);
            if (!web_slice_eq_ci(sel + ns, i - ns, tn)) return false;
        } else {
            return false;
        }
    }
    return true;
}

static bool match_selector_full(const WebEngine *eng, i32 node_idx, const char *sel, usize len, u32 depth) {
    if (depth > 8) return false;
    len = css_trim(sel, len, &sel);
    if (len == 0) return false;

    /* Split selector into compound parts + combinator preceding each part */
    const char *parts[WEB_MAX_SEL_PARTS];
    usize plens[WEB_MAX_SEL_PARTS];
    char combs[WEB_MAX_SEL_PARTS]; /* ' ', '>', '+', '~' */
    u32 pcnt = 0;

    usize i = 0;
    while (i < len && pcnt < WEB_MAX_SEL_PARTS) {
        while (i < len && web_isspace(sel[i])) i++;
        if (i >= len) break;
        char cb = ' ';
        if (pcnt > 0 && (sel[i] == '>' || sel[i] == '+' || sel[i] == '~')) {
            cb = sel[i++];
            while (i < len && web_isspace(sel[i])) i++;
        }
        usize ps = i;
        i32 pd = 0, bd = 0;
        while (i < len) {
            char c = sel[i];
            if (c == '(') pd++;
            else if (c == ')') pd--;
            else if (c == '[') bd++;
            else if (c == ']') bd--;
            else if (pd == 0 && bd == 0 && (web_isspace(c) || c == '>' || c == '+' || c == '~')) break;
            i++;
        }
        if (i > ps) {
            parts[pcnt] = sel + ps;
            plens[pcnt] = i - ps;
            combs[pcnt] = cb;
            pcnt++;
        }
    }
    while (i < len && web_isspace(sel[i])) i++;
    if (i < len) return false; /* selector exceeded WEB_MAX_SEL_PARTS */
    if (pcnt == 0) return false;
    if (!match_compound(eng, node_idx, parts[pcnt - 1], plens[pcnt - 1], depth + 1)) return false;

    i32 cur = node_idx;
    for (i32 k = (i32)pcnt - 2; k >= 0; k--) {
        char cb = combs[k + 1];
        bool matched = false;
        if (cb == '>') {
            i32 par = eng->nodes[cur].parent;
            if (par >= 0 && match_compound(eng, par, parts[k], plens[k], depth + 1)) {
                cur = par; matched = true;
            }
        } else if (cb == '+') {
            i32 sb = eng->nodes[cur].prev_sib;
            while (sb >= 0 && eng->nodes[sb].tag == WEB_TAG_TEXT) sb = eng->nodes[sb].prev_sib;
            if (sb >= 0 && match_compound(eng, sb, parts[k], plens[k], depth + 1)) {
                cur = sb; matched = true;
            }
        } else if (cb == '~') {
            i32 sb = eng->nodes[cur].prev_sib;
            while (sb >= 0) {
                if (eng->nodes[sb].tag != WEB_TAG_TEXT &&
                    match_compound(eng, sb, parts[k], plens[k], depth + 1)) {
                    cur = sb; matched = true; break;
                }
                sb = eng->nodes[sb].prev_sib;
            }
        } else { /* descendant ' ' */
            i32 anc = eng->nodes[cur].parent;
            while (anc >= 0) {
                if (match_compound(eng, anc, parts[k], plens[k], depth + 1)) {
                    cur = anc; matched = true; break;
                }
                anc = eng->nodes[anc].parent;
            }
        }
        if (!matched) return false;
    }
    return true;
}

/* ==================== Custom Property (--var) Resolution ==================== */

static const char *lookup_var(const WebEngine *eng, i32 node_idx, const char *name, usize nlen, usize *out_len) {
    i32 cur = node_idx;
    u32 steps = 0;
    while (cur >= 0 && steps < WEB_MAX_DEPTH) {
        const WebNode *nd = &eng->nodes[cur];
        for (i32 k = (i32)nd->var_count - 1; k >= 0; k--) {
            const WebCssVar *v = &eng->css_vars[nd->var_start + k];
            if (web_slice_eq(eng->text_pool + v->name_off, v->name_len, name, nlen)) {
                if (out_len) *out_len = v->val_len;
                return eng->text_pool + v->val_off;
            }
        }
        cur = nd->parent;
        steps++;
    }
    return NULL;
}

static usize resolve_vars_into(const WebEngine *eng, i32 node_idx, const char *src, usize len,
                               char *dst, usize cap, u32 depth) {
    if (depth > WEB_MAX_VAR_DEPTH || cap == 0) { if (cap) dst[0] = 0; return 0; }
    usize i = 0, dp = 0;
    while (i < len && dp + 1 < cap) {
        if (i + 4 < len && web_slice_eq_ci(src + i, 4, "var(")) {
            usize rp = css_find_matching(src, len, i + 3, '(', ')');
            if (rp < len) {
                const char *inner = src + i + 4;
                usize ilen = rp - (i + 4);
                usize comma = ilen;
                i32 pd = 0;
                for (usize k = 0; k < ilen; k++) {
                    if (inner[k] == '(') pd++;
                    else if (inner[k] == ')') pd--;
                    else if (inner[k] == ',' && pd == 0) { comma = k; break; }
                }
                const char *vn; usize vl = css_trim(inner, comma, &vn);
                usize rl = 0;
                const char *found = lookup_var(eng, node_idx, vn, vl, &rl);
                if (found) {
                    char tmp[256];
                    usize tl = resolve_vars_into(eng, node_idx, found, rl, tmp, sizeof(tmp), depth + 1);
                    for (usize k = 0; k < tl && dp + 1 < cap; k++) dst[dp++] = tmp[k];
                } else if (comma < ilen) {
                    const char *fb; usize fl = css_trim(inner + comma + 1, ilen - comma - 1, &fb);
                    char tmp[256];
                    usize tl = resolve_vars_into(eng, node_idx, fb, fl, tmp, sizeof(tmp), depth + 1);
                    for (usize k = 0; k < tl && dp + 1 < cap; k++) dst[dp++] = tmp[k];
                }
                i = rp + 1;
                continue;
            }
        }
        dst[dp++] = src[i++];
    }
    dst[dp] = 0;
    return dp;
}

/* ==================== Property Application ==================== */

static usize split_ws_tokens(const char *s, usize len, const char *toks[], usize tlens[], usize max_t) {
    usize n = 0, i = 0;
    while (i < len && n < max_t) {
        while (i < len && web_isspace(s[i])) i++;
        if (i >= len) break;
        usize st = i;
        i32 pd = 0;
        while (i < len) {
            if (s[i] == '(') pd++;
            else if (s[i] == ')') pd--;
            else if (pd == 0 && web_isspace(s[i])) break;
            i++;
        }
        toks[n] = s + st;
        tlens[n] = i - st;
        n++;
    }
    return n;
}

static void parse_grid_tracks(const char *val, usize len, i32 font_px, i32 vp_w, i32 vp_h, WebStyle *st) {
    st->grid_cols = 0;
    st->grid_auto_min_w = 0;
    const char *toks[WEB_MAX_GRID_TRACKS];
    usize tl[WEB_MAX_GRID_TRACKS];
    usize nt = split_ws_tokens(val, len, toks, tl, WEB_MAX_GRID_TRACKS);
    for (usize i = 0; i < nt && st->grid_cols < WEB_MAX_GRID_TRACKS; i++) {
        if (tl[i] > 7 && web_slice_eq_ci(toks[i], 7, "repeat(") && toks[i][tl[i] - 1] == ')') {
            const char *in = toks[i] + 7;
            usize il = tl[i] - 8;
            usize comma = il;
            for (usize k = 0; k < il; k++) if (in[k] == ',') { comma = k; break; }
            if (comma < il) {
                const char *cnt_s, *trk_s;
                usize cnt_l = css_trim(in, comma, &cnt_s);
                usize trk_l = css_trim(in + comma + 1, il - comma - 1, &trk_s);
                if (web_slice_eq_ci(cnt_s, cnt_l, "auto-fit") || web_slice_eq_ci(cnt_s, cnt_l, "auto-fill")) {
                    if (trk_l > 7 && web_slice_eq_ci(trk_s, 7, "minmax(")) {
                        usize cm = trk_l;
                        for (usize k = 7; k < trk_l; k++) if (trk_s[k] == ',') { cm = k; break; }
                        WebLen minw;
                        if (css_parse_len(trk_s + 7, cm - 7, font_px, vp_w, vp_h, &minw)) {
                            st->grid_auto_min_w = (i16)css_clamp_i32(minw.val, 40, 800);
                        }
                    }
                    st->grid_cols = 0; /* dynamic from available width */
                    return;
                }
                usize p = 0; i32 cnt100 = 0;
                if (css_parse_i32_x100(cnt_s, cnt_l, &p, &cnt100)) {
                    i32 nrep = css_clamp_i32(cnt100 / 100, 1, (i32)WEB_MAX_GRID_TRACKS);
                    WebLen tw = { .val = 100, .unit = WEB_UNIT_FR };
                    if (trk_l > 7 && web_slice_eq_ci(trk_s, 7, "minmax(")) {
                        usize cm = trk_l;
                        for (usize k = 7; k < trk_l; k++) if (trk_s[k] == ',') { cm = k; break; }
                        if (cm + 1 < trk_l) {
                            usize sub_l = (trk_s[trk_l - 1] == ')') ? (trk_l - cm - 2) : (trk_l - cm - 1);
                            if (sub_l > 0 && cm + 1 + sub_l <= trk_l) {
                                css_parse_len(trk_s + cm + 1, sub_l, font_px, vp_w, vp_h, &tw);
                            }
                        }
                    } else {
                        css_parse_len(trk_s, trk_l, font_px, vp_w, vp_h, &tw);
                    }
                    for (i32 r = 0; r < nrep && st->grid_cols < WEB_MAX_GRID_TRACKS; r++) {
                        st->grid_col_tracks[st->grid_cols++] = tw;
                    }
                    continue;
                }
            }
        }
        WebLen tw = { .val = 100, .unit = WEB_UNIT_FR };
        if (tl[i] > 7 && web_slice_eq_ci(toks[i], 7, "minmax(")) {
            usize cm = tl[i];
            for (usize k = 7; k < tl[i]; k++) if (toks[i][k] == ',') { cm = k; break; }
            if (cm + 1 < tl[i]) {
                usize sub_l = (toks[i][tl[i] - 1] == ')') ? (tl[i] - cm - 2) : (tl[i] - cm - 1);
                if (sub_l > 0 && cm + 1 + sub_l <= tl[i]) {
                    css_parse_len(toks[i] + cm + 1, sub_l, font_px, vp_w, vp_h, &tw);
                }
            }
        } else {
            css_parse_len(toks[i], tl[i], font_px, vp_w, vp_h, &tw);
        }
        st->grid_col_tracks[st->grid_cols++] = tw;
    }
}

static void apply_border_side(WebStyle *st, int side, const char *val, usize len, i32 fpx, i32 vw, i32 vh) {
    if (web_slice_eq_ci(val, len, "none") || web_slice_eq_ci(val, len, "0")) {
        st->border_w[side] = 0; st->border_style[side] = WEB_BDR_NONE; return;
    }
    const char *toks[4]; usize tl[4];
    usize nt = split_ws_tokens(val, len, toks, tl, 4);
    for (usize i = 0; i < nt; i++) {
        WebLen wl;
        u32 col;
        if (web_slice_eq_ci(toks[i], tl[i], "solid")) st->border_style[side] = WEB_BDR_SOLID;
        else if (web_slice_eq_ci(toks[i], tl[i], "dashed")) st->border_style[side] = WEB_BDR_DASHED;
        else if (web_slice_eq_ci(toks[i], tl[i], "dotted")) st->border_style[side] = WEB_BDR_DOTTED;
        else if (web_slice_eq_ci(toks[i], tl[i], "none")) st->border_style[side] = WEB_BDR_NONE;
        else if (css_parse_color(toks[i], tl[i], st->color, &col)) st->border_col[side] = col;
        else if (css_parse_len(toks[i], tl[i], fpx, vw, vh, &wl)) st->border_w[side] = css_clamp_i32(wl.val, 0, 32);
    }
    if (st->border_w[side] > 0 && st->border_style[side] == WEB_BDR_NONE) st->border_style[side] = WEB_BDR_SOLID;
}

static void apply_decl(WebEngine *eng, WebStyle *st, const char *prop, usize plen,
                       const char *val, usize vlen) {
    i32 fpx = st->font_size > 0 ? st->font_size : 14;
    i32 vw = eng->vp_w, vh = eng->vp_h;
    val = (vlen = css_trim(val, vlen, &val), val);
    if (vlen == 0) return;

    if (web_slice_eq_ci(prop, plen, "display")) {
        if (web_slice_eq_ci(val, vlen, "none")) st->display = WEB_DISP_NONE;
        else if (web_slice_eq_ci(val, vlen, "block")) st->display = WEB_DISP_BLOCK;
        else if (web_slice_eq_ci(val, vlen, "inline")) st->display = WEB_DISP_INLINE;
        else if (web_slice_eq_ci(val, vlen, "inline-block")) st->display = WEB_DISP_INLINE_BLOCK;
        else if (web_slice_eq_ci(val, vlen, "flex")) st->display = WEB_DISP_FLEX;
        else if (web_slice_eq_ci(val, vlen, "inline-flex")) st->display = WEB_DISP_INLINE_FLEX;
        else if (web_slice_eq_ci(val, vlen, "grid")) st->display = WEB_DISP_GRID;
        else if (web_slice_eq_ci(val, vlen, "inline-grid")) st->display = WEB_DISP_INLINE_GRID;
        else if (web_slice_eq_ci(val, vlen, "list-item")) st->display = WEB_DISP_LIST_ITEM;
        else if (web_slice_eq_ci(val, vlen, "table")) st->display = WEB_DISP_TABLE;
        else if (web_slice_eq_ci(val, vlen, "table-row")) st->display = WEB_DISP_TABLE_ROW;
        else if (web_slice_eq_ci(val, vlen, "table-cell")) st->display = WEB_DISP_TABLE_CELL;
        else if (web_slice_eq_ci(val, vlen, "table-row-group")) st->display = WEB_DISP_TABLE_ROW_GROUP;
        else if (web_slice_eq_ci(val, vlen, "table-caption")) st->display = WEB_DISP_TABLE_CAPTION;
    } else if (web_slice_eq_ci(prop, plen, "visibility")) {
        st->visibility = web_slice_eq_ci(val, vlen, "hidden") ? 1 : 0;
    } else if (web_slice_eq_ci(prop, plen, "box-sizing")) {
        st->box_sizing = web_slice_eq_ci(val, vlen, "border-box") ? 1 : 0;
    } else if (web_slice_eq_ci(prop, plen, "position")) {
        if (web_slice_eq_ci(val, vlen, "relative")) st->position = WEB_POS_RELATIVE;
        else if (web_slice_eq_ci(val, vlen, "absolute")) st->position = WEB_POS_ABSOLUTE;
        else if (web_slice_eq_ci(val, vlen, "fixed")) st->position = WEB_POS_FIXED;
        else if (web_slice_eq_ci(val, vlen, "sticky")) st->position = WEB_POS_STICKY;
        else st->position = WEB_POS_STATIC;
    } else if (web_slice_eq_ci(prop, plen, "float")) {
        if (web_slice_eq_ci(val, vlen, "left")) st->float_mode = WEB_FLOAT_LEFT;
        else if (web_slice_eq_ci(val, vlen, "right")) st->float_mode = WEB_FLOAT_RIGHT;
        else st->float_mode = WEB_FLOAT_NONE;
    } else if (web_slice_eq_ci(prop, plen, "clear")) {
        if (web_slice_eq_ci(val, vlen, "left")) st->clear_mode = WEB_CLEAR_LEFT;
        else if (web_slice_eq_ci(val, vlen, "right")) st->clear_mode = WEB_CLEAR_RIGHT;
        else if (web_slice_eq_ci(val, vlen, "both")) st->clear_mode = WEB_CLEAR_BOTH;
        else st->clear_mode = WEB_CLEAR_NONE;
    } else if (web_slice_eq_ci(prop, plen, "overflow")) {
        if (web_slice_eq_ci(val, vlen, "hidden") || web_slice_eq_ci(val, vlen, "clip")) st->overflow = WEB_OVF_HIDDEN;
        else if (web_slice_eq_ci(val, vlen, "auto")) st->overflow = WEB_OVF_AUTO;
        else if (web_slice_eq_ci(val, vlen, "scroll")) st->overflow = WEB_OVF_SCROLL;
        else st->overflow = WEB_OVF_VISIBLE;
    } else if (web_slice_eq_ci(prop, plen, "z-index")) {
        usize p = 0; i32 z = 0;
        if (css_parse_i32_x100(val, vlen, &p, &z)) { st->z_index = (i16)css_clamp_i32(z / 100, -1000, 1000); st->has_z_index = 1; }
    } else if (web_slice_eq_ci(prop, plen, "opacity")) {
        usize p = 0; i32 o = 100;
        if (css_parse_i32_x100(val, vlen, &p, &o)) st->opacity = (u8)css_clamp_i32((i32)(((i64)o * 255LL) / 100LL), 0, 255);
    } else if (web_slice_eq_ci(prop, plen, "color")) {
        u32 col; if (css_parse_color(val, vlen, st->color, &col)) st->color = col;
    } else if (web_slice_eq_ci(prop, plen, "background-color")) {
        u32 col; if (css_parse_color(val, vlen, st->color, &col)) { st->bg_color = col; st->has_grad = 0; }
    } else if (web_slice_eq_ci(prop, plen, "background") || web_slice_eq_ci(prop, plen, "background-image")) {
        if (vlen > 16 && web_slice_eq_ci(val, 16, "linear-gradient(")) {
            usize rp = css_find_matching(val, vlen, 15, '(', ')');
            const char *in = val + 16;
            usize il = (rp > 16) ? (rp - 16) : 0;
            u32 cols[3] = { 0, 0, 0 }; int nc = 0;
            usize stp = 0; i32 pd = 0;
            for (usize i = 0; i <= il && nc < 2; i++) {
                if (i < il) { if (in[i] == '(') pd++; else if (in[i] == ')') pd--; }
                if (i == il || (in[i] == ',' && pd == 0)) {
                    const char *t; usize tl = css_trim(in + stp, i - stp, &t);
                    stp = i + 1;
                    /* Strip trailing stop percentage */
                    const char *t0[2]; usize t0l[2];
                    if (split_ws_tokens(t, tl, t0, t0l, 2) >= 1) {
                        u32 c = 0;
                        if (css_parse_color(t0[0], t0l[0], st->color, &c)) cols[nc++] = c;
                    }
                }
            }
            if (nc >= 2) { st->bg_grad_top = cols[0]; st->bg_grad_bot = cols[1]; st->bg_color = cols[0]; st->has_grad = 1; }
            else if (nc == 1) { st->bg_color = cols[0]; st->has_grad = 0; }
        } else {
            u32 col;
            if (css_parse_color(val, vlen, st->color, &col)) { st->bg_color = col; st->has_grad = 0; }
        }
    } else if (web_slice_eq_ci(prop, plen, "width")) {
        css_parse_len(val, vlen, fpx, vw, vh, &st->width);
    } else if (web_slice_eq_ci(prop, plen, "height")) {
        css_parse_len(val, vlen, fpx, vw, vh, &st->height);
    } else if (web_slice_eq_ci(prop, plen, "min-width")) {
        css_parse_len(val, vlen, fpx, vw, vh, &st->min_w);
    } else if (web_slice_eq_ci(prop, plen, "max-width")) {
        css_parse_len(val, vlen, fpx, vw, vh, &st->max_w);
    } else if (web_slice_eq_ci(prop, plen, "min-height")) {
        css_parse_len(val, vlen, fpx, vw, vh, &st->min_h);
    } else if (web_slice_eq_ci(prop, plen, "max-height")) {
        css_parse_len(val, vlen, fpx, vw, vh, &st->max_h);
    } else if (web_slice_eq_ci(prop, plen, "top")) {
        css_parse_len(val, vlen, fpx, vw, vh, &st->top);
    } else if (web_slice_eq_ci(prop, plen, "right")) {
        css_parse_len(val, vlen, fpx, vw, vh, &st->right);
    } else if (web_slice_eq_ci(prop, plen, "bottom")) {
        css_parse_len(val, vlen, fpx, vw, vh, &st->bottom);
    } else if (web_slice_eq_ci(prop, plen, "left")) {
        css_parse_len(val, vlen, fpx, vw, vh, &st->left);
    } else if (web_slice_eq_ci(prop, plen, "margin") || web_slice_eq_ci(prop, plen, "padding")) {
        bool is_m = web_slice_eq_ci(prop, plen, "margin");
        const char *toks[4]; usize tl[4];
        usize nt = split_ws_tokens(val, vlen, toks, tl, 4);
        WebLen wl[4] = { {0,0},{0,0},{0,0},{0,0} };
        for (usize i = 0; i < nt; i++) css_parse_len(toks[i], tl[i], fpx, vw, vh, &wl[i]);
        if (nt == 1) wl[1] = wl[2] = wl[3] = wl[0];
        else if (nt == 2) { wl[2] = wl[0]; wl[3] = wl[1]; }
        else if (nt == 3) { wl[3] = wl[1]; }
        if (nt > 0) {
            if (is_m) {
                st->margin_auto_r = (wl[1].unit == WEB_UNIT_AUTO);
                st->margin_auto_l = (wl[3].unit == WEB_UNIT_AUTO);
                for (int s = 0; s < 4; s++) st->margin[s] = wl[s].unit == WEB_UNIT_PX ? wl[s].val : (wl[s].unit == WEB_UNIT_PCT ? (wl[s].val * vw) / 1000 : 0);
            } else {
                for (int s = 0; s < 4; s++) st->padding[s] = wl[s].unit == WEB_UNIT_PX ? css_clamp_i32(wl[s].val, 0, 200) : (wl[s].unit == WEB_UNIT_PCT ? (wl[s].val * vw) / 1000 : 0);
            }
        }
    } else if (web_slice_eq_ci(prop, plen, "margin-inline")) {
        const char *toks[2]; usize tl[2];
        usize nt = split_ws_tokens(val, vlen, toks, tl, 2);
        WebLen wl0 = {0,0}, wl1 = {0,0};
        if (nt >= 1) css_parse_len(toks[0], tl[0], fpx, vw, vh, &wl0);
        wl1 = (nt >= 2) ? (css_parse_len(toks[1], tl[1], fpx, vw, vh, &wl1), wl1) : wl0;
        st->margin_auto_l = (wl0.unit == WEB_UNIT_AUTO);
        st->margin_auto_r = (wl1.unit == WEB_UNIT_AUTO);
        st->margin[WEB_LEFT] = wl0.unit == WEB_UNIT_PX ? wl0.val : 0;
        st->margin[WEB_RIGHT] = wl1.unit == WEB_UNIT_PX ? wl1.val : 0;
    } else if (web_slice_eq_ci(prop, plen, "margin-block")) {
        const char *toks[2]; usize tl[2];
        usize nt = split_ws_tokens(val, vlen, toks, tl, 2);
        WebLen wl0 = {0,0}, wl1 = {0,0};
        if (nt >= 1) css_parse_len(toks[0], tl[0], fpx, vw, vh, &wl0);
        wl1 = (nt >= 2) ? (css_parse_len(toks[1], tl[1], fpx, vw, vh, &wl1), wl1) : wl0;
        st->margin[WEB_TOP] = wl0.unit == WEB_UNIT_PX ? wl0.val : 0;
        st->margin[WEB_BOTTOM] = wl1.unit == WEB_UNIT_PX ? wl1.val : 0;
    } else if (web_slice_eq_ci(prop, plen, "margin-top")) {
        WebLen wl; if (css_parse_len(val, vlen, fpx, vw, vh, &wl) && wl.unit == WEB_UNIT_PX) st->margin[WEB_TOP] = wl.val;
    } else if (web_slice_eq_ci(prop, plen, "margin-right")) {
        WebLen wl; if (css_parse_len(val, vlen, fpx, vw, vh, &wl)) { st->margin_auto_r = (wl.unit == WEB_UNIT_AUTO); if (wl.unit == WEB_UNIT_PX) st->margin[WEB_RIGHT] = wl.val; }
    } else if (web_slice_eq_ci(prop, plen, "margin-bottom")) {
        WebLen wl; if (css_parse_len(val, vlen, fpx, vw, vh, &wl) && wl.unit == WEB_UNIT_PX) st->margin[WEB_BOTTOM] = wl.val;
    } else if (web_slice_eq_ci(prop, plen, "margin-left")) {
        WebLen wl; if (css_parse_len(val, vlen, fpx, vw, vh, &wl)) { st->margin_auto_l = (wl.unit == WEB_UNIT_AUTO); if (wl.unit == WEB_UNIT_PX) st->margin[WEB_LEFT] = wl.val; }
    } else if (web_slice_eq_ci(prop, plen, "padding-inline")) {
        WebLen wl; if (css_parse_len(val, vlen, fpx, vw, vh, &wl) && wl.unit == WEB_UNIT_PX) st->padding[WEB_LEFT] = st->padding[WEB_RIGHT] = css_clamp_i32(wl.val, 0, 200);
    } else if (web_slice_eq_ci(prop, plen, "padding-block")) {
        WebLen wl; if (css_parse_len(val, vlen, fpx, vw, vh, &wl) && wl.unit == WEB_UNIT_PX) st->padding[WEB_TOP] = st->padding[WEB_BOTTOM] = css_clamp_i32(wl.val, 0, 200);
    } else if (web_slice_eq_ci(prop, plen, "padding-top")) {
        WebLen wl; if (css_parse_len(val, vlen, fpx, vw, vh, &wl) && wl.unit == WEB_UNIT_PX) st->padding[WEB_TOP] = css_clamp_i32(wl.val, 0, 200);
    } else if (web_slice_eq_ci(prop, plen, "padding-right")) {
        WebLen wl; if (css_parse_len(val, vlen, fpx, vw, vh, &wl) && wl.unit == WEB_UNIT_PX) st->padding[WEB_RIGHT] = css_clamp_i32(wl.val, 0, 200);
    } else if (web_slice_eq_ci(prop, plen, "padding-bottom")) {
        WebLen wl; if (css_parse_len(val, vlen, fpx, vw, vh, &wl) && wl.unit == WEB_UNIT_PX) st->padding[WEB_BOTTOM] = css_clamp_i32(wl.val, 0, 200);
    } else if (web_slice_eq_ci(prop, plen, "padding-left")) {
        WebLen wl; if (css_parse_len(val, vlen, fpx, vw, vh, &wl) && wl.unit == WEB_UNIT_PX) st->padding[WEB_LEFT] = css_clamp_i32(wl.val, 0, 200);
    } else if (web_slice_eq_ci(prop, plen, "border")) {
        for (int s = 0; s < 4; s++) apply_border_side(st, s, val, vlen, fpx, vw, vh);
    } else if (web_slice_eq_ci(prop, plen, "border-top")) {
        apply_border_side(st, WEB_TOP, val, vlen, fpx, vw, vh);
    } else if (web_slice_eq_ci(prop, plen, "border-right")) {
        apply_border_side(st, WEB_RIGHT, val, vlen, fpx, vw, vh);
    } else if (web_slice_eq_ci(prop, plen, "border-bottom")) {
        apply_border_side(st, WEB_BOTTOM, val, vlen, fpx, vw, vh);
    } else if (web_slice_eq_ci(prop, plen, "border-left")) {
        apply_border_side(st, WEB_LEFT, val, vlen, fpx, vw, vh);
    } else if (web_slice_eq_ci(prop, plen, "border-color")) {
        u32 col; if (css_parse_color(val, vlen, st->color, &col)) for (int s = 0; s < 4; s++) st->border_col[s] = col;
    } else if (web_slice_eq_ci(prop, plen, "border-width")) {
        WebLen wl; if (css_parse_len(val, vlen, fpx, vw, vh, &wl)) for (int s = 0; s < 4; s++) st->border_w[s] = css_clamp_i32(wl.val, 0, 32);
    } else if (web_slice_eq_ci(prop, plen, "border-radius")) {
        WebLen wl; if (css_parse_len(val, vlen, fpx, vw, vh, &wl)) st->border_radius = css_clamp_i32(wl.val, 0, 64);
    } else if (web_slice_eq_ci(prop, plen, "box-shadow")) {
        if (web_slice_eq_ci(val, vlen, "none")) { st->shadow_blur = 0; st->shadow_col = 0; }
        else {
            const char *toks[6]; usize tl[6];
            usize nt = split_ws_tokens(val, vlen, toks, tl, 6);
            i32 nums[3] = { 0, 0, 0 }; int nn = 0;
            for (usize i = 0; i < nt; i++) {
                u32 col; WebLen wl;
                if (css_parse_color(toks[i], tl[i], st->color, &col)) st->shadow_col = col;
                else if (nn < 3 && css_parse_len(toks[i], tl[i], fpx, vw, vh, &wl)) nums[nn++] = wl.val;
            }
            if (nn >= 2) {
                st->shadow_x = (i16)css_clamp_i32(nums[0], -32, 32);
                st->shadow_y = (i16)css_clamp_i32(nums[1], -32, 32);
                st->shadow_blur = (i16)css_clamp_i32(nn >= 3 ? nums[2] : 4, 0, 32);
                if (st->shadow_col == 0) st->shadow_col = WEB_ARGB(60, 0, 0, 0);
            }
        }
    } else if (web_slice_eq_ci(prop, plen, "font-size")) {
        WebLen wl;
        if (css_parse_len(val, vlen, fpx, vw, vh, &wl)) {
            i32 px = (wl.unit == WEB_UNIT_PCT) ? (i32)(((i64)fpx * wl.val) / 1000LL) : wl.val;
            st->font_size = (i16)css_clamp_i32(px, 10, 48);
            st->line_height = (i16)(st->font_size + (st->font_size / 3) + 2);
        }
    } else if (web_slice_eq_ci(prop, plen, "font-weight")) {
        if (web_slice_eq_ci(val, vlen, "bold") || web_slice_eq_ci(val, vlen, "bolder")) st->font_weight = 700;
        else if (web_slice_eq_ci(val, vlen, "normal") || web_slice_eq_ci(val, vlen, "lighter")) st->font_weight = 400;
        else { usize p = 0; i32 w100 = 40000; if (css_parse_i32_x100(val, vlen, &p, &w100)) st->font_weight = (i16)css_clamp_i32(w100 / 100, 100, 900); }
    } else if (web_slice_eq_ci(prop, plen, "font-style")) {
        st->font_italic = (web_slice_eq_ci(val, vlen, "italic") || web_slice_eq_ci(val, vlen, "oblique")) ? 1 : 0;
    } else if (web_slice_eq_ci(prop, plen, "font-family")) {
        bool mono = false;
        for (usize i = 0; i + 4 <= vlen; i++) {
            if (web_slice_eq_ci(val + i, 4, "mono") || (i + 7 <= vlen && web_slice_eq_ci(val + i, 7, "courier")) ||
                (i + 8 <= vlen && web_slice_eq_ci(val + i, 8, "consolas"))) { mono = true; break; }
        }
        st->font_mono = mono ? 1 : 0;
    } else if (web_slice_eq_ci(prop, plen, "line-height")) {
        WebLen wl;
        if (css_parse_len(val, vlen, fpx, vw, vh, &wl)) {
            i32 lh = (wl.unit == WEB_UNIT_PCT) ? (i32)(((i64)fpx * wl.val) / 1000LL) : wl.val;
            st->line_height = (i16)css_clamp_i32(lh, 10, 80);
        } else {
            usize p = 0; i32 m100 = 140;
            if (css_parse_i32_x100(val, vlen, &p, &m100)) st->line_height = (i16)css_clamp_i32((i32)(((i64)fpx * m100) / 100LL), 10, 80);
        }
    } else if (web_slice_eq_ci(prop, plen, "text-align")) {
        if (web_slice_eq_ci(val, vlen, "center")) st->text_align = WEB_ALIGN_CENTER;
        else if (web_slice_eq_ci(val, vlen, "right") || web_slice_eq_ci(val, vlen, "end")) st->text_align = WEB_ALIGN_RIGHT;
        else if (web_slice_eq_ci(val, vlen, "justify")) st->text_align = WEB_ALIGN_JUSTIFY;
        else st->text_align = WEB_ALIGN_LEFT;
    } else if (web_slice_eq_ci(prop, plen, "text-decoration") || web_slice_eq_ci(prop, plen, "text-decoration-line")) {
        if (web_slice_eq_ci(val, vlen, "underline")) st->text_decor = WEB_DECOR_UNDERLINE;
        else if (web_slice_eq_ci(val, vlen, "line-through")) st->text_decor = WEB_DECOR_LINE_THROUGH;
        else if (web_slice_eq_ci(val, vlen, "overline")) st->text_decor = WEB_DECOR_OVERLINE;
        else st->text_decor = WEB_DECOR_NONE;
    } else if (web_slice_eq_ci(prop, plen, "text-transform")) {
        if (web_slice_eq_ci(val, vlen, "uppercase")) st->text_transform = WEB_TT_UPPER;
        else if (web_slice_eq_ci(val, vlen, "lowercase")) st->text_transform = WEB_TT_LOWER;
        else if (web_slice_eq_ci(val, vlen, "capitalize")) st->text_transform = WEB_TT_CAP;
        else st->text_transform = WEB_TT_NONE;
    } else if (web_slice_eq_ci(prop, plen, "white-space")) {
        if (web_slice_eq_ci(val, vlen, "pre")) st->white_space = WEB_WS_PRE;
        else if (web_slice_eq_ci(val, vlen, "pre-wrap")) st->white_space = WEB_WS_PRE_WRAP;
        else if (web_slice_eq_ci(val, vlen, "nowrap")) st->white_space = WEB_WS_NOWRAP;
        else st->white_space = WEB_WS_NORMAL;
    } else if (web_slice_eq_ci(prop, plen, "list-style-type") || web_slice_eq_ci(prop, plen, "list-style")) {
        if (web_slice_eq_ci(val, vlen, "none")) st->list_style = WEB_LIST_NONE;
        else if (web_slice_eq_ci(val, vlen, "disc")) st->list_style = WEB_LIST_DISC;
        else if (web_slice_eq_ci(val, vlen, "circle")) st->list_style = WEB_LIST_CIRCLE;
        else if (web_slice_eq_ci(val, vlen, "square")) st->list_style = WEB_LIST_SQUARE;
        else if (web_slice_eq_ci(val, vlen, "decimal")) st->list_style = WEB_LIST_DECIMAL;
    } else if (web_slice_eq_ci(prop, plen, "flex-direction")) {
        if (web_slice_eq_ci(val, vlen, "row-reverse")) st->flex_dir = WEB_FLEX_ROW_REV;
        else if (web_slice_eq_ci(val, vlen, "column")) st->flex_dir = WEB_FLEX_COL;
        else if (web_slice_eq_ci(val, vlen, "column-reverse")) st->flex_dir = WEB_FLEX_COL_REV;
        else st->flex_dir = WEB_FLEX_ROW;
    } else if (web_slice_eq_ci(prop, plen, "flex-wrap")) {
        st->flex_wrap = (web_slice_eq_ci(val, vlen, "wrap") || web_slice_eq_ci(val, vlen, "wrap-reverse")) ? 1 : 0;
    } else if (web_slice_eq_ci(prop, plen, "justify-content")) {
        if (web_slice_eq_ci(val, vlen, "center")) st->justify_content = WEB_JUST_CENTER;
        else if (web_slice_eq_ci(val, vlen, "flex-end") || web_slice_eq_ci(val, vlen, "end") || web_slice_eq_ci(val, vlen, "right")) st->justify_content = WEB_JUST_END;
        else if (web_slice_eq_ci(val, vlen, "space-between")) st->justify_content = WEB_JUST_BETWEEN;
        else if (web_slice_eq_ci(val, vlen, "space-around")) st->justify_content = WEB_JUST_AROUND;
        else if (web_slice_eq_ci(val, vlen, "space-evenly")) st->justify_content = WEB_JUST_EVENLY;
        else st->justify_content = WEB_JUST_START;
    } else if (web_slice_eq_ci(prop, plen, "align-items")) {
        if (web_slice_eq_ci(val, vlen, "center")) st->align_items = WEB_ITEMS_CENTER;
        else if (web_slice_eq_ci(val, vlen, "flex-start") || web_slice_eq_ci(val, vlen, "start")) st->align_items = WEB_ITEMS_START;
        else if (web_slice_eq_ci(val, vlen, "flex-end") || web_slice_eq_ci(val, vlen, "end")) st->align_items = WEB_ITEMS_END;
        else st->align_items = WEB_ITEMS_STRETCH;
    } else if (web_slice_eq_ci(prop, plen, "align-self")) {
        if (web_slice_eq_ci(val, vlen, "center")) st->align_self = WEB_ITEMS_CENTER;
        else if (web_slice_eq_ci(val, vlen, "flex-start") || web_slice_eq_ci(val, vlen, "start")) st->align_self = WEB_ITEMS_START;
        else if (web_slice_eq_ci(val, vlen, "flex-end") || web_slice_eq_ci(val, vlen, "end")) st->align_self = WEB_ITEMS_END;
        else if (web_slice_eq_ci(val, vlen, "stretch")) st->align_self = WEB_ITEMS_STRETCH;
        else st->align_self = WEB_ITEMS_AUTO;
    } else if (web_slice_eq_ci(prop, plen, "flex-grow")) {
        usize p = 0; i32 g = 0; if (css_parse_i32_x100(val, vlen, &p, &g)) st->flex_grow = (i16)css_clamp_i32(g, 0, 10000);
    } else if (web_slice_eq_ci(prop, plen, "flex-shrink")) {
        usize p = 0; i32 g = 100; if (css_parse_i32_x100(val, vlen, &p, &g)) st->flex_shrink = (i16)css_clamp_i32(g, 0, 10000);
    } else if (web_slice_eq_ci(prop, plen, "flex-basis")) {
        css_parse_len(val, vlen, fpx, vw, vh, &st->flex_basis);
    } else if (web_slice_eq_ci(prop, plen, "flex")) {
        if (web_slice_eq_ci(val, vlen, "none")) { st->flex_grow = 0; st->flex_shrink = 0; st->flex_basis.unit = WEB_UNIT_AUTO; }
        else if (web_slice_eq_ci(val, vlen, "auto")) { st->flex_grow = 100; st->flex_shrink = 100; st->flex_basis.unit = WEB_UNIT_AUTO; }
        else {
            const char *toks[3]; usize tl[3];
            usize nt = split_ws_tokens(val, vlen, toks, tl, 3);
            usize p = 0; i32 g = 0;
            if (nt >= 1) {
                if (css_parse_i32_x100(toks[0], tl[0], &p, &g) && p == tl[0]) st->flex_grow = (i16)css_clamp_i32(g, 0, 10000);
                else css_parse_len(toks[0], tl[0], fpx, vw, vh, &st->flex_basis);
            }
            if (nt >= 2) {
                p = 0;
                if (css_parse_i32_x100(toks[1], tl[1], &p, &g) && p == tl[1]) st->flex_shrink = (i16)css_clamp_i32(g, 0, 10000);
                else css_parse_len(toks[1], tl[1], fpx, vw, vh, &st->flex_basis);
            }
            if (nt >= 3) css_parse_len(toks[2], tl[2], fpx, vw, vh, &st->flex_basis);
        }
    } else if (web_slice_eq_ci(prop, plen, "order")) {
        usize p = 0; i32 o = 0; if (css_parse_i32_x100(val, vlen, &p, &o)) st->order = (i16)css_clamp_i32(o / 100, -100, 100);
    } else if (web_slice_eq_ci(prop, plen, "gap") || web_slice_eq_ci(prop, plen, "grid-gap")) {
        const char *toks[2]; usize tl[2];
        usize nt = split_ws_tokens(val, vlen, toks, tl, 2);
        WebLen r, c;
        if (nt >= 1 && css_parse_len(toks[0], tl[0], fpx, vw, vh, &r)) {
            st->gap_row = css_clamp_i32(r.val, 0, 200);
            st->gap_col = st->gap_row;
        }
        if (nt >= 2 && css_parse_len(toks[1], tl[1], fpx, vw, vh, &c)) {
            st->gap_col = css_clamp_i32(c.val, 0, 200);
        }
    } else if (web_slice_eq_ci(prop, plen, "row-gap")) {
        WebLen wl; if (css_parse_len(val, vlen, fpx, vw, vh, &wl)) st->gap_row = css_clamp_i32(wl.val, 0, 200);
    } else if (web_slice_eq_ci(prop, plen, "column-gap")) {
        WebLen wl; if (css_parse_len(val, vlen, fpx, vw, vh, &wl)) st->gap_col = css_clamp_i32(wl.val, 0, 200);
    } else if (web_slice_eq_ci(prop, plen, "grid-template-columns")) {
        parse_grid_tracks(val, vlen, fpx, vw, vh, st);
    } else if (web_slice_eq_ci(prop, plen, "grid-column")) {
        for (usize i = 0; i + 5 < vlen; i++) {
            if (web_slice_eq_ci(val + i, 5, "span ")) {
                usize p = i + 5; i32 sp = 100;
                if (css_parse_i32_x100(val, vlen, &p, &sp)) st->grid_col_span = (u8)css_clamp_i32(sp / 100, 1, WEB_MAX_GRID_TRACKS);
                break;
            }
        }
    }
}

/* ==================== Style Cascade Computation ==================== */

static void compute_node_style(WebEngine *eng, i32 node_idx) {
    WebNode *nd = &eng->nodes[node_idx];
    WebStyle *st = &eng->styles[node_idx];

    /* Start from defaults or inherit from parent */
    web_zero(st, sizeof(*st));
    st->opacity = 255;
    st->font_size = 14;
    st->font_weight = 400;
    st->line_height = 20;
    st->color = eng->dark_mode ? WEB_RGB(226, 232, 240) : WEB_RGB(30, 41, 59);
    st->flex_shrink = 100;
    st->align_self = WEB_ITEMS_AUTO;
    st->grid_col_span = 1;

    if (nd->parent >= 0) {
        const WebStyle *ps = &eng->styles[nd->parent];
        st->color = ps->color;
        st->font_size = ps->font_size;
        st->font_weight = ps->font_weight;
        st->font_italic = ps->font_italic;
        st->font_mono = ps->font_mono;
        st->line_height = ps->line_height;
        st->text_align = ps->text_align;
        st->text_transform = ps->text_transform;
        st->white_space = ps->white_space;
        st->list_style = ps->list_style;
        st->visibility = ps->visibility;
    }
    st->display = web_tag_is_block(nd->tag) ? WEB_DISP_BLOCK : WEB_DISP_INLINE;

    if (nd->tag == WEB_TAG_TEXT || nd->tag == WEB_TAG_DOCUMENT) return;

    /* Collect all matching declarations with cascade sort key */
    eng->match_cnt = 0;
    for (u32 ri = 0; ri < eng->css_rule_cnt; ri++) {
        const WebCssRule *r = &eng->css_rules[ri];
        bool hit = false;
        u8 hit_pe = 0;
        u32 best_spec = 0;
        for (u16 si = 0; si < r->sel_count; si++) {
            const WebCssSel *cs = &eng->css_sels[r->sel_start + si];
            if (match_selector_full(eng, node_idx, eng->text_pool + cs->sel_off, cs->sel_len, 0)) {
                u32 sp = ((u32)cs->spec_a << 16) | ((u32)cs->spec_b << 8) | (u32)cs->spec_c;
                if (!hit || sp >= best_spec) { hit = true; best_spec = sp; hit_pe = cs->pseudo_el; }
            }
        }
        if (!hit) continue;
        if (hit_pe != 0) {
            /* Only extract `content: "..."` for ::before / ::after */
            for (u16 di = 0; di < r->decl_count; di++) {
                const WebCssDecl *cd = &eng->css_decls[r->decl_start + di];
                if (web_slice_eq_ci(eng->text_pool + cd->prop_off, cd->prop_len, "content")) {
                    const char *cv; usize cl = css_trim(eng->text_pool + cd->val_off, cd->val_len, &cv);
                    if (cl >= 2 && ((cv[0] == '"' && cv[cl - 1] == '"') || (cv[0] == '\'' && cv[cl - 1] == '\''))) {
                        u32 po = web_pool_add(eng, cv + 1, cl - 2);
                        if (po != 0) {
                            if (hit_pe == 1) { st->before_off = po; st->before_len = (u32)(cl - 2); }
                            else { st->after_off = po; st->after_len = (u32)(cl - 2); }
                        }
                    }
                }
            }
            continue;
        }
        for (u16 di = 0; di < r->decl_count && eng->match_cnt < WEB_MAX_MATCH_DECLS; di++) {
            u32 d_idx = (u32)r->decl_start + di;
            const WebCssDecl *cd = &eng->css_decls[d_idx];
            u64 key = ((u64)(cd->important ? 1U : 0U) << 56) |
                      ((u64)(r->origin & 1U) << 55) |
                      ((u64)(r->layer_rank & 0xFFU) << 47) |
                      ((u64)(best_spec & 0xFFFFFFU) << 23) |
                      ((u64)(r->order & 0xFFFFU) << 7) |
                      (u64)(di & 0x7FU);
            eng->match_idx[eng->match_cnt] = d_idx;
            eng->match_key[eng->match_cnt] = key;
            eng->match_cnt++;
        }
    }

    /* Insertion sort by cascade key ascending */
    for (u32 i = 1; i < eng->match_cnt; i++) {
        u64 k = eng->match_key[i];
        u32 idx = eng->match_idx[i];
        i32 j = (i32)i - 1;
        while (j >= 0 && eng->match_key[j] > k) {
            eng->match_key[j + 1] = eng->match_key[j];
            eng->match_idx[j + 1] = eng->match_idx[j];
            j--;
        }
        eng->match_key[j + 1] = k;
        eng->match_idx[j + 1] = idx;
    }

    /* Pass 1: record custom properties (--var) on this node */
    nd->var_start = (u16)eng->css_var_cnt;
    nd->var_count = 0;
    for (u32 i = 0; i < eng->match_cnt; i++) {
        const WebCssDecl *cd = &eng->css_decls[eng->match_idx[i]];
        if (!cd->is_custom || eng->css_var_cnt >= WEB_MAX_CSS_VARS) continue;
        WebCssVar *v = &eng->css_vars[eng->css_var_cnt++];
        v->name_off = cd->prop_off;
        v->name_len = cd->prop_len;
        v->val_off = cd->val_off;
        v->val_len = cd->val_len;
        v->owner_node = (i16)node_idx;
        nd->var_count++;
    }

    /* Also grab inline style="" custom vars first */
    usize ilen = 0;
    const char *inl = web_node_attr(eng, node_idx, "style", &ilen);
    if (inl && ilen > 0) {
        usize p = 0;
        while (p < ilen) {
            usize end = p;
            while (end < ilen && inl[end] != ';') end++;
            usize colon = end;
            for (usize k = p; k < end; k++) if (inl[k] == ':') { colon = k; break; }
            if (colon < end) {
                const char *pn, *pv;
                usize pnl = css_trim(inl + p, colon - p, &pn);
                usize pvl = css_trim(inl + colon + 1, end - colon - 1, &pv);
                if (pnl >= 2 && pn[0] == '-' && pn[1] == '-' && eng->css_var_cnt < WEB_MAX_CSS_VARS) {
                    u32 no = web_pool_add(eng, pn, pnl);
                    u32 vo = pvl > 0 ? web_pool_add(eng, pv, pvl) : 0;
                    if (no != 0 && (pvl == 0 || vo != 0)) {
                        WebCssVar *v = &eng->css_vars[eng->css_var_cnt++];
                        v->name_off = no;
                        v->name_len = (u16)pnl;
                        v->val_off = vo;
                        v->val_len = (u16)(vo ? pvl : 0);
                        v->owner_node = (i16)node_idx;
                        nd->var_count++;
                    }
                }
            }
            p = end + 1;
        }
    }

    /* Pass 2: apply regular declarations (resolving var()) */
    for (u32 i = 0; i < eng->match_cnt; i++) {
        const WebCssDecl *cd = &eng->css_decls[eng->match_idx[i]];
        if (cd->is_custom) continue;
        const char *pn = eng->text_pool + cd->prop_off;
        const char *pv = eng->text_pool + cd->val_off;
        usize rlen = resolve_vars_into(eng, node_idx, pv, cd->val_len,
                                       eng->scratch_b, sizeof(eng->scratch_b), 0);
        apply_decl(eng, st, pn, cd->prop_len, eng->scratch_b, rlen);
    }

    /* Pass 3: apply inline style="" (highest author specificity) */
    if (inl && ilen > 0) {
        usize p = 0;
        while (p < ilen) {
            usize end = p;
            while (end < ilen && inl[end] != ';') end++;
            usize colon = end;
            for (usize k = p; k < end; k++) if (inl[k] == ':') { colon = k; break; }
            if (colon < end) {
                const char *pn, *pv;
                usize pnl = css_trim(inl + p, colon - p, &pn);
                usize pvl = css_trim(inl + colon + 1, end - colon - 1, &pv);
                if (pnl > 0 && pvl > 0 && !(pnl >= 2 && pn[0] == '-' && pn[1] == '-')) {
                    if (pvl >= 10 && web_slice_eq_ci(pv + pvl - 10, 10, "!important")) {
                        pvl = css_trim(pv, pvl - 10, &pv);
                    }
                    usize rlen = resolve_vars_into(eng, node_idx, pv, pvl,
                                                   eng->scratch_b, sizeof(eng->scratch_b), 0);
                    apply_decl(eng, st, pn, pnl, eng->scratch_b, rlen);
                }
            }
            p = end + 1;
        }
    }
}

void web_compute_styles(WebEngine *eng, i32 hover_node) {
    if (!eng || eng->node_cnt == 0) return;
    if (eng->text_parse_end == 0) eng->text_parse_end = eng->text_used;
    else eng->text_used = eng->text_parse_end;
    eng->hover_node = hover_node;
    eng->css_var_cnt = 0;

    for (u32 i = 0; i < eng->node_cnt; i++) {
        eng->nodes[i].hovered = 0;
        eng->nodes[i].focused = (eng->focus_node == (i32)i) ? 1 : 0;
    }
    i32 h = hover_node;
    u32 steps = 0;
    while (h >= 0 && (u32)h < eng->node_cnt && steps < WEB_MAX_DEPTH) {
        eng->nodes[h].hovered = 1;
        h = eng->nodes[h].parent;
        steps++;
    }

    /* O(1)-space parent-pointer pre-order DFS (never drops siblings on wide DOMs) */
    i16 cur = 0;
    while (cur >= 0 && (u32)cur < eng->node_cnt) {
        compute_node_style(eng, cur);
        if (eng->nodes[cur].first_child >= 0) {
            cur = eng->nodes[cur].first_child;
        } else {
            while (cur >= 0 && eng->nodes[cur].next_sib < 0) {
                cur = eng->nodes[cur].parent;
            }
            if (cur >= 0) cur = eng->nodes[cur].next_sib;
        }
    }
    eng->text_style_end = eng->text_used;
}

bool web_css_match_selector(const WebEngine *eng, i32 node_idx, const char *sel, usize len) {
    if (!eng || node_idx < 0 || (u32)node_idx >= eng->node_cnt || !sel || len == 0) return false;
    usize st = 0;
    i32 pd = 0, bd = 0;
    for (usize i = 0; i <= len; i++) {
        if (i < len) {
            if (sel[i] == '(') pd++;
            else if (sel[i] == ')' && pd > 0) pd--;
            else if (sel[i] == '[') bd++;
            else if (sel[i] == ']' && bd > 0) bd--;
        }
        if (i == len || (sel[i] == ',' && pd == 0 && bd == 0)) {
            if (i > st && match_selector_full(eng, node_idx, sel + st, i - st, 0)) return true;
            st = i + 1;
        }
    }
    return false;
}
