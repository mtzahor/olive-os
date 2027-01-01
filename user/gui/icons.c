#include "icons.h"

/* ---- Cross-Architecture Freestanding Math ---- */

static inline float ic_absf(float x) { return x < 0.0f ? -x : x; }
static inline float ic_minf(float a, float b) { return a < b ? a : b; }
static inline float ic_maxf(float a, float b) { return a > b ? a : b; }
static inline float ic_clamp01(float x) {
    return x < 0.0f ? 0.0f : (x > 1.0f ? 1.0f : x);
}
static inline float ic_smoothstep(float e0, float e1, float x) {
    float t = ic_clamp01((x - e0) / (e1 - e0));
    return t * t * (3.0f - 2.0f * t);
}
static inline float ic_smin(float a, float b, float k) {
    if (k <= 0.0001f) return ic_minf(a, b);
    float h = ic_clamp01(0.5f + 0.5f * (b - a) / k);
    return b * (1.0f - h) + a * h - k * h * (1.0f - h);
}
static inline float ic_smax(float a, float b, float k) {
    return -ic_smin(-a, -b, k);
}

static inline float ic_sqrtf(float x) {
    if (x <= 0.0f) return 0.0f;
#if defined(__x86_64__)
    float r;
    __asm__ volatile("sqrtss %1, %0" : "=x"(r) : "x"(x));
    return r;
#else
    return __builtin_sqrtf(x);
#endif
}

static float ic_sinf(float x) {
    const float PI = 3.14159265f;
    const float TP = 6.28318531f;
    x -= TP * (float)(i32)(x / TP);
    if (x > PI) x -= TP;
    if (x < -PI) x += TP;
    float x2 = x * x;
    return x * (1.0f - x2 * (1.0f / 6.0f - x2 * (1.0f / 120.0f - x2 / 5040.0f)));
}

static inline float ic_cosf(float x) {
    return ic_sinf(x + 1.57079633f);
}

/* ---- Color Helpers (Premultiplied ARGB) ---- */

static inline u32 ic_lerp_rgb(u32 a, u32 b, float t) {
    t = ic_clamp01(t);
    float it = 1.0f - t;
    u32 ar = (a >> 16) & 0xFFU, ag = (a >> 8) & 0xFFU, ab = a & 0xFFU;
    u32 br = (b >> 16) & 0xFFU, bg = (b >> 8) & 0xFFU, bb = b & 0xFFU;
    u32 r = (u32)((float)ar * it + (float)br * t + 0.5f);
    u32 g = (u32)((float)ag * it + (float)bg * t + 0.5f);
    u32 bl = (u32)((float)ab * it + (float)bb * t + 0.5f);
    if (r > 255U) r = 255U;
    if (g > 255U) g = 255U;
    if (bl > 255U) bl = 255U;
    return 0xFF000000U | (r << 16) | (g << 8) | bl;
}

static inline u32 ic_premul(u32 rgb, float alpha) {
    float a = ic_clamp01(alpha);
    u32 ai = (u32)(a * 255.0f + 0.5f);
    if (ai == 0U) return 0U;
    if (ai >= 255U) return 0xFF000000U | (rgb & 0x00FFFFFFU);
    u32 r = (((rgb >> 16) & 0xFFU) * ai + 127U) / 255U;
    u32 g = (((rgb >> 8)  & 0xFFU) * ai + 127U) / 255U;
    u32 b = (( rgb        & 0xFFU) * ai + 127U) / 255U;
    return (ai << 24) | (r << 16) | (g << 8) | b;
}

static inline u32 ic_over_premul(u32 dst, u32 src_rgb, float alpha) {
    float a = ic_clamp01(alpha);
    u32 sa = (u32)(a * 255.0f + 0.5f);
    if (sa == 0U) return dst;
    if (sa >= 255U) return 0xFF000000U | (src_rgb & 0x00FFFFFFU);
    u32 inv = 255U - sa;
    u32 da = (dst >> 24) & 0xFFU;
    u32 dr = (dst >> 16) & 0xFFU;
    u32 dg = (dst >> 8)  & 0xFFU;
    u32 db =  dst        & 0xFFU;
    u32 sr = (((src_rgb >> 16) & 0xFFU) * sa + 127U) / 255U;
    u32 sg = (((src_rgb >> 8)  & 0xFFU) * sa + 127U) / 255U;
    u32 sb = (( src_rgb        & 0xFFU) * sa + 127U) / 255U;
    u32 oa = sa + (da * inv + 127U) / 255U;
    u32 or_ = sr + (dr * inv + 127U) / 255U;
    u32 og = sg + (dg * inv + 127U) / 255U;
    u32 ob = sb + (db * inv + 127U) / 255U;
    if (oa > 255U) oa = 255U;
    if (or_ > 255U) or_ = 255U;
    if (og > 255U) og = 255U;
    if (ob > 255U) ob = 255U;
    return (oa << 24) | (or_ << 16) | (og << 8) | ob;
}

/* ---- SDF Geometry Primitives (0..100 Artboard Coordinates) ---- */

static inline float sdf_circle(float px, float py, float cx, float cy, float r) {
    float dx = px - cx, dy = py - cy;
    return ic_sqrtf(dx * dx + dy * dy) - r;
}

static inline float sdf_rrect(float px, float py, float cx, float cy, float hw, float hh, float r) {
    float qx = ic_absf(px - cx) - (hw - r);
    float qy = ic_absf(py - cy) - (hh - r);
    float ox = ic_maxf(qx, 0.0f);
    float oy = ic_maxf(qy, 0.0f);
    float ins = ic_minf(ic_maxf(qx, qy), 0.0f);
    return ic_sqrtf(ox * ox + oy * oy) + ins - r;
}

static inline float sdf_box_rot(float px, float py, float cx, float cy,
                                float hw, float hh, float r, float ca, float sa) {
    float dx = px - cx, dy = py - cy;
    float lx = dx * ca + dy * sa;
    float ly = -dx * sa + dy * ca;
    return sdf_rrect(lx, ly, 0.0f, 0.0f, hw, hh, r);
}

static inline float sdf_segment(float px, float py, float ax, float ay, float bx, float by) {
    float pax = px - ax, pay = py - ay;
    float bax = bx - ax, bay = by - ay;
    float den = bax * bax + bay * bay;
    float h = (den > 1e-6f) ? ic_clamp01((pax * bax + pay * bay) / den) : 0.0f;
    float dx = pax - bax * h, dy = pay - bay * h;
    return ic_sqrtf(dx * dx + dy * dy);
}

static inline float sdf_capsule(float px, float py, float ax, float ay, float bx, float by, float r) {
    return sdf_segment(px, py, ax, ay, bx, by) - r;
}

/* Gradient-normalized ellipse SDF for crisp uniform stroke/shadow AA */
static inline float sdf_ellipse(float px, float py, float cx, float cy, float rx, float ry) {
    float dx = px - cx, dy = py - cy;
    float nx = dx / rx, ny = dy / ry;
    float k0 = ic_sqrtf(nx * nx + ny * ny);
    if (k0 < 1e-5f) return -ic_minf(rx, ry);
    float gx = dx / (rx * rx), gy = dy / (ry * ry);
    float k1 = ic_sqrtf(gx * gx + gy * gy);
    return k0 * (k0 - 1.0f) / k1;
}

static inline float sdf_tri(float px, float py,
                            float ax, float ay, float bx, float by, float cx, float cy) {
    float e0x = bx - ax, e0y = by - ay;
    float e1x = cx - bx, e1y = cy - by;
    float e2x = ax - cx, e2y = ay - cy;
    float v0x = px - ax, v0y = py - ay;
    float v1x = px - bx, v1y = py - by;
    float v2x = px - cx, v2y = py - cy;

    float d0 = ic_clamp01((v0x * e0x + v0y * e0y) / (e0x * e0x + e0y * e0y + 1e-6f));
    float d1 = ic_clamp01((v1x * e1x + v1y * e1y) / (e1x * e1x + e1y * e1y + 1e-6f));
    float d2 = ic_clamp01((v2x * e2x + v2y * e2y) / (e2x * e2x + e2y * e2y + 1e-6f));

    float pq0x = v0x - e0x * d0, pq0y = v0y - e0y * d0;
    float pq1x = v1x - e1x * d1, pq1y = v1y - e1y * d1;
    float pq2x = v2x - e2x * d2, pq2y = v2y - e2y * d2;

    float s = (e0x * e2y - e0y * e2x) < 0.0f ? -1.0f : 1.0f;

    float l0 = pq0x * pq0x + pq0y * pq0y;
    float c0 = s * (v0x * e0y - v0y * e0x);
    float l1 = pq1x * pq1x + pq1y * pq1y;
    float c1 = s * (v1x * e1y - v1y * e1x);
    float l2 = pq2x * pq2x + pq2y * pq2y;
    float c2 = s * (v2x * e2y - v2y * e2x);

    float mdist = ic_minf(l0, ic_minf(l1, l2));
    float mcross = ic_minf(c0, ic_minf(c1, c2));
    return -ic_sqrtf(mdist) * (mcross < 0.0f ? -1.0f : 1.0f);
}

/* Clean symmetric arc open around top (-Y): angle measured from -Y axis */
static float sdf_arc_sym_top(float px, float py, float cx, float cy,
                             float rad, float half_span_rad, float half_thick) {
    float dx = ic_absf(px - cx);
    float dy = -(py - cy); /* +Y is UP in local coords */
    float scx = ic_sinf(half_span_rad);
    float scy = ic_cosf(half_span_rad);
    /* Inside wedge if dy*scx >= dx*scy */
    float d;
    if (scy * dx < scx * dy) {
        d = ic_absf(ic_sqrtf(dx * dx + dy * dy) - rad);
    } else {
        float qx = dx - rad * scx;
        float qy = dy - rad * scy;
        d = ic_sqrtf(qx * qx + qy * qy);
    }
    return d - half_thick;
}

/* Exact superellipse (squircle, n = 4.5) SDF and outward normal */
static float sdf_squircle_n(float px, float py, float cx, float cy, float half,
                            float *out_nx, float *out_ny) {
    float dx = px - cx;
    float dy = py - cy;
    float u = ic_absf(dx) / half;
    float v = ic_absf(dy) / half;
    if (u < 1e-4f && v < 1e-4f) {
        if (out_nx) *out_nx = 0.0f;
        if (out_ny) *out_ny = -1.0f;
        return -half;
    }
    float su = ic_sqrtf(u);
    float sv = ic_sqrtf(v);
    float u2 = u * u, u3 = u2 * u, u35 = u3 * su, u45 = u35 * u, u7 = u35 * u35;
    float v2 = v * v, v3 = v2 * v, v35 = v3 * sv, v45 = v35 * v, v7 = v35 * v35;
    float f = u45 + v45 - 1.0f;
    float gn = ic_sqrtf(u7 + v7);
    if (gn < 1e-4f) {
        if (out_nx) *out_nx = 0.0f;
        if (out_ny) *out_ny = -1.0f;
        return -half;
    }
    if (out_nx && out_ny) {
        float gx = (dx >= 0.0f ? u35 : -u35) / gn;
        float gy = (dy >= 0.0f ? v35 : -v35) / gn;
        *out_nx = gx;
        *out_ny = gy;
    }
    return (f / (4.5f * gn)) * half;
}

static inline float sdf_cov(float d) {
    /* 1 artboard unit ~ 1.28 pixels, so +/-0.42 artboard unit gives ~1.1px crisp AA edge */
    return ic_clamp01(0.5f - d / 0.85f);
}

static inline float sdf_shadow_a(float d, float blur, float opacity) {
    return ic_smoothstep(blur, -blur * 0.25f, d) * opacity;
}

/* ---- Curated Editorial Theme Material Palettes ---- */

enum {
    MAT_OBSIDIAN  = 0,
    MAT_SIGNATURE = 1,
    MAT_TEAL      = 2,
    MAT_OCEAN     = 3,
    MAT_AMBER     = 4,
    MAT_CORAL     = 5,
    MAT_VIOLET    = 6,
    MAT_PAPER     = 7,
    MAT_COUNT     = 8,
};

typedef struct {
    u32 tl;      /* top-left bright gradient stop */
    u32 mid;     /* center rich chroma stop */
    u32 br;      /* bottom-right deep saturated stop */
    u32 rim;     /* specular bevel rim tint */
    u32 glow;    /* subtle bottom internal bounce glow */
    u32 shadow;  /* tinted drop shadow color */
} IconMat;

typedef struct {
    IconMat mat[MAT_COUNT];
    u32 ink;          /* primary crisp glyph ink (on dark/rich tiles) */
    u32 ink_soft;     /* secondary glyph ink */
    u32 paper_hi;     /* crisp warm/cool paper highlight */
    u32 paper_lo;     /* paper bottom shade */
    u32 paper_ink;    /* crisp ink on paper surfaces */
    u32 accent;       /* signature brand accent */
    u32 accent2;      /* complementary luminous accent */
    u8  is_light;
    u8  pad[3];
} ThemeIconSet;

static const ThemeIconSet g_icon_sets[THEME_COUNT] = {
    [THEME_OBSIDIAN] = { /* Olive Grove — botanical dark luxury */
        .mat = {
            [MAT_OBSIDIAN]  = { RGB(44, 58, 46),  RGB(25, 34, 27),  RGB(12, 18, 14),  RGB(214, 238, 188), RGB(144, 200, 82),  RGB(6, 10, 7) },
            [MAT_SIGNATURE] = { RGB(126, 174, 56),RGB(78, 122, 34), RGB(40, 72, 20),  RGB(232, 252, 184), RGB(182, 230, 96),  RGB(16, 30, 8) },
            [MAT_TEAL]      = { RGB(48, 148, 130),RGB(26, 104, 94), RGB(14, 58, 54),  RGB(178, 244, 224), RGB(82, 224, 186),  RGB(6, 26, 24) },
            [MAT_OCEAN]     = { RGB(62, 128, 168),RGB(36, 86, 124), RGB(20, 48, 76),  RGB(190, 228, 252), RGB(104, 192, 238), RGB(8, 20, 34) },
            [MAT_AMBER]     = { RGB(186, 140, 50),RGB(134, 94, 30), RGB(76, 50, 16),  RGB(254, 232, 168), RGB(240, 196, 82),  RGB(32, 20, 6) },
            [MAT_CORAL]     = { RGB(206, 98, 76), RGB(156, 62, 48), RGB(92, 32, 26),  RGB(255, 212, 196), RGB(244, 128, 98),  RGB(38, 12, 10) },
            [MAT_VIOLET]    = { RGB(114, 98, 166),RGB(76, 62, 122), RGB(42, 32, 74),  RGB(224, 212, 255), RGB(172, 152, 236), RGB(18, 12, 34) },
            [MAT_PAPER]     = { RGB(246, 246, 236),RGB(228, 228, 212),RGB(198, 202, 182),RGB(255, 255, 248),RGB(168, 192, 134), RGB(34, 42, 28) },
        },
        .ink       = RGB(244, 248, 236),
        .ink_soft  = RGB(194, 208, 178),
        .paper_hi  = RGB(248, 249, 240),
        .paper_lo  = RGB(214, 218, 198),
        .paper_ink = RGB(36, 46, 28),
        .accent    = RGB(176, 224, 96),
        .accent2   = RGB(86, 218, 178),
        .is_light  = 0,
    },
    [THEME_SLATE] = { /* Midnight Aurora — crisp alpine sapphire & cyan */
        .mat = {
            [MAT_OBSIDIAN]  = { RGB(38, 50, 82),  RGB(20, 28, 50),  RGB(10, 14, 28),  RGB(196, 220, 255), RGB(98, 178, 255),  RGB(4, 7, 16) },
            [MAT_SIGNATURE] = { RGB(62, 148, 238),RGB(34, 96, 186), RGB(18, 54, 122), RGB(198, 232, 255), RGB(108, 204, 255), RGB(8, 20, 52) },
            [MAT_TEAL]      = { RGB(38, 164, 178),RGB(20, 112, 132),RGB(12, 62, 82),  RGB(178, 248, 255), RGB(76, 228, 224),  RGB(4, 24, 34) },
            [MAT_OCEAN]     = { RGB(74, 116, 214),RGB(46, 78, 164), RGB(24, 42, 102), RGB(204, 222, 255), RGB(122, 174, 255), RGB(10, 18, 46) },
            [MAT_AMBER]     = { RGB(192, 152, 68),RGB(138, 102, 42),RGB(78, 54, 22),  RGB(255, 236, 184), RGB(246, 206, 104), RGB(32, 20, 8) },
            [MAT_CORAL]     = { RGB(214, 94, 116),RGB(160, 56, 78), RGB(96, 28, 46),  RGB(255, 212, 224), RGB(248, 124, 142), RGB(40, 10, 20) },
            [MAT_VIOLET]    = { RGB(132, 92, 214),RGB(88, 56, 162), RGB(48, 28, 100), RGB(230, 212, 255), RGB(184, 142, 255), RGB(20, 10, 44) },
            [MAT_PAPER]     = { RGB(242, 246, 255),RGB(220, 230, 248),RGB(188, 204, 230),RGB(255, 255, 255),RGB(130, 186, 255), RGB(22, 34, 62) },
        },
        .ink       = RGB(242, 247, 255),
        .ink_soft  = RGB(182, 202, 232),
        .paper_hi  = RGB(246, 249, 255),
        .paper_lo  = RGB(206, 220, 244),
        .paper_ink = RGB(24, 34, 58),
        .accent    = RGB(104, 198, 255),
        .accent2   = RGB(74, 228, 214),
        .is_light  = 0,
    },
    [THEME_AMBER] = { /* Desert Dusk — golden-hour espresso, copper & ochre */
        .mat = {
            [MAT_OBSIDIAN]  = { RGB(62, 42, 38),  RGB(36, 22, 22),  RGB(18, 11, 12),  RGB(246, 216, 186), RGB(238, 152, 68),  RGB(10, 5, 5) },
            [MAT_SIGNATURE] = { RGB(214, 134, 54),RGB(160, 88, 30), RGB(94, 46, 16),  RGB(255, 232, 186), RGB(252, 186, 86),  RGB(42, 18, 6) },
            [MAT_TEAL]      = { RGB(58, 142, 128),RGB(34, 98, 90),  RGB(18, 56, 52),  RGB(186, 238, 222), RGB(114, 208, 184), RGB(8, 24, 22) },
            [MAT_OCEAN]     = { RGB(84, 114, 156),RGB(54, 76, 112), RGB(30, 44, 70),  RGB(206, 222, 246), RGB(144, 182, 228), RGB(12, 18, 32) },
            [MAT_AMBER]     = { RGB(222, 162, 64),RGB(168, 112, 34),RGB(102, 62, 18), RGB(255, 238, 184), RGB(254, 212, 98),  RGB(44, 24, 6) },
            [MAT_CORAL]     = { RGB(212, 86, 72), RGB(158, 50, 42), RGB(94, 26, 24),  RGB(255, 210, 196), RGB(246, 118, 96),  RGB(42, 10, 10) },
            [MAT_VIOLET]    = { RGB(148, 86, 128),RGB(102, 54, 88), RGB(58, 28, 52),  RGB(242, 206, 230), RGB(204, 134, 178), RGB(26, 10, 22) },
            [MAT_PAPER]     = { RGB(252, 244, 232),RGB(236, 222, 202),RGB(210, 192, 168),RGB(255, 252, 244),RGB(242, 184, 108), RGB(48, 32, 20) },
        },
        .ink       = RGB(252, 244, 232),
        .ink_soft  = RGB(218, 192, 168),
        .paper_hi  = RGB(254, 247, 236),
        .paper_lo  = RGB(226, 206, 182),
        .paper_ink = RGB(52, 34, 24),
        .accent    = RGB(248, 178, 80),
        .accent2   = RGB(114, 204, 178),
        .is_light  = 0,
    },
    [THEME_IVORY] = { /* Ivory Terrace — sunlit porcelain & Mediterranean ceramics */
        .mat = {
            [MAT_OBSIDIAN]  = { RGB(62, 68, 56),  RGB(38, 44, 34),  RGB(22, 26, 20),  RGB(226, 234, 212), RGB(144, 186, 86),  RGB(12, 16, 10) },
            [MAT_SIGNATURE] = { RGB(132, 172, 68),RGB(94, 134, 42), RGB(62, 94, 26),  RGB(242, 255, 214), RGB(180, 220, 104), RGB(34, 52, 14) },
            [MAT_TEAL]      = { RGB(64, 172, 152),RGB(38, 134, 118),RGB(24, 92, 82),  RGB(218, 255, 246), RGB(104, 214, 192), RGB(12, 50, 44) },
            [MAT_OCEAN]     = { RGB(78, 152, 212),RGB(46, 112, 172),RGB(28, 76, 128), RGB(222, 242, 255), RGB(118, 188, 244), RGB(14, 38, 68) },
            [MAT_AMBER]     = { RGB(236, 184, 72),RGB(204, 144, 36),RGB(154, 98, 20), RGB(255, 246, 208), RGB(252, 214, 112), RGB(76, 46, 10) },
            [MAT_CORAL]     = { RGB(226, 104, 86),RGB(192, 70, 56), RGB(140, 44, 34), RGB(255, 228, 218), RGB(248, 144, 124), RGB(72, 22, 18) },
            [MAT_VIOLET]    = { RGB(146, 114, 196),RGB(108, 78, 156),RGB(74, 50, 114),RGB(240, 228, 255), RGB(184, 156, 232), RGB(38, 24, 62) },
            [MAT_PAPER]     = { RGB(255, 254, 250),RGB(246, 243, 234),RGB(228, 223, 208),RGB(255, 255, 255),RGB(214, 222, 196), RGB(56, 62, 48) },
        },
        .ink       = RGB(255, 254, 250),
        .ink_soft  = RGB(232, 236, 224),
        .paper_hi  = RGB(255, 254, 250),
        .paper_lo  = RGB(234, 229, 216),
        .paper_ink = RGB(36, 44, 28),
        .accent    = RGB(94, 134, 48),
        .accent2   = RGB(42, 138, 122),
        .is_light  = 1,
    },
};

/* ---- Unified Sculpted Squircle Tile Base ---- */

static inline u32 eval_tile_bg(const IconMat *m, float x, float y, float d, float nx, float ny, bool is_light) {
    /* Diagonal 2D gradient: top-left bright -> mid -> bottom-right deep saturated */
    float u = ic_clamp01((x - 3.0f) / 94.0f);
    float v = ic_clamp01((y - 3.0f) / 94.0f);
    float diag = ic_clamp01(u * 0.34f + v * 0.66f);
    u32 col = (diag < 0.5f)
        ? ic_lerp_rgb(m->tl, m->mid, diag * 2.0f)
        : ic_lerp_rgb(m->mid, m->br, (diag - 0.5f) * 2.0f);

    /* Soft overhead studio dome sheen (no hard horizontal bands!) */
    float dx = (x - 50.0f) / 60.0f;
    float dy = (y - 12.0f) / 56.0f;
    float dome = 1.0f - ic_sqrtf(dx * dx + dy * dy);
    if (dome > 0.0f) {
        float s = dome * dome * (is_light ? 0.16f : 0.20f);
        col = ic_lerp_rgb(col, 0xFFFFFFU, s);
    }

    /* Subtle bottom internal bounce glow for jewel-like depth */
    float gx = (x - 50.0f) / 48.0f;
    float gy = (y - 92.0f) / 34.0f;
    float bounce = 1.0f - ic_sqrtf(gx * gx + gy * gy);
    if (bounce > 0.0f) {
        col = ic_lerp_rgb(col, m->glow, bounce * bounce * (is_light ? 0.14f : 0.22f));
    }

    /* Subtle vignette darkening near bottom edge for grounded sculptural feel */
    if (v > 0.72f) {
        float vt = (v - 0.72f) / 0.28f;
        col = ic_lerp_rgb(col, m->shadow, vt * vt * (is_light ? 0.08f : 0.18f));
    }

    /* Continuous 360-degree normal-driven glass bevel inside the squircle edge */
    if (d > -3.4f) {
        float rim_band = ic_smoothstep(-3.4f, -0.5f, d);
        /* Top-lit key light from (-0.18, -0.98) */
        float ndl = (-0.18f * nx + -0.98f * ny);
        if (ndl > 0.0f) {
            float spec = rim_band * (0.28f + 0.72f * ndl * ndl);
            col = ic_lerp_rgb(col, m->rim, spec * (is_light ? 0.65f : 0.50f));
        } else {
            float ao = rim_band * (-ndl);
            col = ic_lerp_rgb(col, m->shadow, ao * (is_light ? 0.24f : 0.42f));
        }
        /* Crisp 1px outer hairline for clean separation on any wallpaper */
        float hair = ic_smoothstep(-1.15f, -0.15f, d);
        if (hair > 0.0f) {
            if (is_light) {
                col = ic_lerp_rgb(col, m->shadow, hair * 0.22f);
            } else {
                col = ic_lerp_rgb(col, 0x000000U, hair * 0.30f);
            }
        }
    }
    return col;
}

/* ---- Clean Rounded-Stroke Vector Numerals (for live Calendar day) ---- */

static float sdf_digit(float px, float py, int d, float cx, float cy, float h, float r) {
    float w = h * 0.54f;
    float hw = w * 0.5f;
    float hh = h * 0.5f;
    float x0 = cx - hw, x1 = cx + hw;
    float y0 = cy - hh, ym = cy, y1 = cy + hh;
    float s = 1e6f;

    switch (d) {
    case 0:
        s = ic_absf(sdf_rrect(px, py, cx, cy, hw, hh, hw)) - r;
        break;
    case 1:
        s = sdf_capsule(px, py, cx + hw * 0.1f, y0, cx + hw * 0.1f, y1, r);
        s = ic_minf(s, sdf_capsule(px, py, x0 + hw * 0.35f, y0 + hh * 0.32f, cx + hw * 0.1f, y0, r));
        s = ic_minf(s, sdf_capsule(px, py, x0 + hw * 0.25f, y1, x1 - hw * 0.15f, y1, r));
        break;
    case 2: {
        float ar = hw;
        float top = sdf_arc_sym_top(px, py, cx, y0 + ar, ar, 1.98f, r);
        float diag = sdf_capsule(px, py, x1 - ar * 0.15f, y0 + ar * 1.38f, x0, y1, r);
        float bot = sdf_capsule(px, py, x0, y1, x1, y1, r);
        s = ic_minf(top, ic_minf(diag, bot));
        break;
    }
    case 3: {
        float rr = hh * 0.5f;
        /* Upper loop open left */
        float dx0 = px - cx, dy0 = py - (y0 + rr);
        float da0 = ic_absf(ic_sqrtf(dx0 * dx0 + dy0 * dy0) - rr) - r;
        if (dx0 < -rr * 0.05f && dy0 > -rr * 0.48f) da0 = 1e6f;
        /* Lower loop open left */
        float dx1 = px - cx, dy1 = py - (y1 - rr);
        float da1 = ic_absf(ic_sqrtf(dx1 * dx1 + dy1 * dy1) - rr) - r;
        if (dx1 < -rr * 0.05f && dy1 < rr * 0.48f) da1 = 1e6f;
        float cap_t = sdf_circle(px, py, cx - rr * 0.88f, y0 + rr * 0.52f, r);
        float cap_b = sdf_circle(px, py, cx - rr * 0.88f, y1 - rr * 0.52f, r);
        float mid = sdf_capsule(px, py, cx - hw * 0.16f, ym, cx, ym, r);
        s = ic_minf(ic_minf(da0, da1), ic_minf(mid, ic_minf(cap_t, cap_b)));
        break;
    }
    case 4: {
        float bar_y = ym + hh * 0.24f;
        s = sdf_capsule(px, py, x1 - hw * 0.34f, y0, x1 - hw * 0.34f, y1, r);
        s = ic_minf(s, sdf_capsule(px, py, x0, bar_y, x1, bar_y, r));
        s = ic_minf(s, sdf_capsule(px, py, x0, bar_y, x1 - hw * 0.34f, y0, r));
        break;
    }
    case 5: {
        float rr = hh * 0.58f;
        float top = sdf_capsule(px, py, x0 + hw * 0.12f, y0, x1 - hw * 0.1f, y0, r);
        float stem = sdf_capsule(px, py, x0 + hw * 0.12f, y0, x0 + hw * 0.08f, ym - hh * 0.08f, r);
        float dx = px - cx, dy = py - (y1 - rr);
        float loop = ic_absf(ic_sqrtf(dx * dx + dy * dy) - rr) - r;
        if (dx < -rr * 0.15f && dy < rr * 0.45f) loop = 1e6f;
        float bridge = sdf_capsule(px, py, x0 + hw * 0.08f, ym - hh * 0.08f, cx, y1 - rr * 2.0f, r);
        float cap_b = sdf_circle(px, py, x0 + hw * 0.14f, y1 - rr * 0.42f, r);
        s = ic_minf(ic_minf(top, stem), ic_minf(ic_minf(loop, bridge), cap_b));
        break;
    }
    case 6: {
        float rr = hw;
        float loop = ic_absf(sdf_circle(px, py, cx, y1 - rr, rr)) - r;
        /* Smooth upper C-hook mirroring rotated 9 */
        float sx = px - cx, sy = py - (y0 + rr);
        float top_arc = ic_absf(ic_sqrtf(sx * sx + sy * sy) - rr) - r;
        if (sx > rr * 0.25f && sy > -rr * 0.55f) top_arc = 1e6f;
        float spine = sdf_capsule(px, py, x0, y0 + rr, x0, y1 - rr, r);
        float cap_r = sdf_circle(px, py, cx + rr * 0.72f, y0 + rr * 0.34f, r);
        s = ic_minf(loop, ic_minf(spine, ic_minf(top_arc, cap_r)));
        break;
    }
    case 7:
        s = sdf_capsule(px, py, x0, y0, x1, y0, r);
        s = ic_minf(s, sdf_capsule(px, py, x1, y0, cx - hw * 0.28f, y1, r));
        break;
    case 8: {
        float rr_t = hh * 0.47f;
        float rr_b = hh * 0.53f;
        float d0 = ic_absf(sdf_circle(px, py, cx, y0 + rr_t, rr_t)) - r;
        float d1 = ic_absf(sdf_circle(px, py, cx, y1 - rr_b, rr_b)) - r;
        s = ic_minf(d0, d1);
        break;
    }
    case 9: {
        float rr = hw;
        float loop = ic_absf(sdf_circle(px, py, cx, y0 + rr, rr)) - r;
        /* Smooth lower inverted C-hook mirroring 6 */
        float sx = px - cx, sy = py - (y1 - rr);
        float bot_arc = ic_absf(ic_sqrtf(sx * sx + sy * sy) - rr) - r;
        if (sx < -rr * 0.25f && sy < rr * 0.55f) bot_arc = 1e6f;
        float spine = sdf_capsule(px, py, x1, y0 + rr, x1, y1 - rr, r);
        float cap_l = sdf_circle(px, py, cx - rr * 0.72f, y1 - rr * 0.34f, r);
        s = ic_minf(loop, ic_minf(spine, ic_minf(bot_arc, cap_l)));
        break;
    }
    default:
        break;
    }
    return s;
}

static float sdf_day_number(float px, float py, u32 day, float cx, float cy, float h, float r) {
    if (day < 1U || day > 31U) day = 25U;
    if (day < 10U) return sdf_digit(px, py, (int)day, cx, cy, h, r);
    int d0 = (int)(day / 10U);
    int d1 = (int)(day % 10U);
    float sp = (d0 == 1) ? h * 0.28f : h * 0.35f;
    float ox = (d0 == 1) ? -h * 0.04f : 0.0f;
    float a = sdf_digit(px, py, d0, cx - sp + ox, cy, h, r);
    float b = sdf_digit(px, py, d1, cx + sp + ox, cy, h, r);
    return ic_minf(a, b);
}

/* ---- Master Icon Pixel Shaders (All 20 Icons) ---- */

static inline float icon_mat_for_slot(int slot) {
    switch (slot) {
    case APP_TERMINAL:      return (float)MAT_OBSIDIAN;
    case APP_MONITOR:       return (float)MAT_TEAL;
    case APP_FILES:         return (float)MAT_OCEAN;
    case APP_NOTES:         return (float)MAT_AMBER;
    case APP_CALC:          return (float)MAT_OBSIDIAN;
    case APP_BROWSER:       return (float)MAT_OCEAN;
    case APP_APPEARANCE:    return (float)MAT_VIOLET;
    case APP_CLOCK:         return (float)MAT_OBSIDIAN;
    case APP_PAINT:         return (float)MAT_CORAL;
    case APP_CALENDAR:      return (float)MAT_PAPER;
    case APP_CONVERTER:     return (float)MAT_VIOLET;
    case APP_2048:          return (float)MAT_AMBER;
    case APP_MINES:         return (float)MAT_OBSIDIAN;
    case APP_SNAKE:         return (float)MAT_SIGNATURE;
    case APP_CRASHLAB:      return (float)MAT_OBSIDIAN;
    case APP_BENCH3D:       return (float)MAT_TEAL;
    case APP_WIFI:          return (float)MAT_TEAL;
    case APP_INSTALLER:     return (float)MAT_SIGNATURE;
    case ICON_SLOT_LAUNCHER:return (float)MAT_OBSIDIAN;
    case ICON_SLOT_POWER:   return (float)MAT_CORAL;
    default:                return (float)MAT_SIGNATURE;
    }
}

/* Paint a sculpted glossy foreground shape with soft tinted shadow & top specular */
static inline u32 paint_glossy_shape(u32 col, float d, float d_sh, float sh_blur, float sh_alpha,
                                     u32 sh_col, u32 top_col, u32 bot_col, float y, float y0, float y1) {
    float sa = sdf_shadow_a(d_sh, sh_blur, sh_alpha);
    if (sa > 0.004f) col = ic_over_premul(col, sh_col, sa);
    float cov = sdf_cov(d);
    if (cov > 0.004f) {
        float t = ic_clamp01((y - y0) / ic_maxf(y1 - y0, 1.0f));
        u32 fill = ic_lerp_rgb(top_col, bot_col, t);
        if (d > -1.8f && y < (y0 + y1) * 0.55f) {
            fill = ic_lerp_rgb(fill, 0xFFFFFFU, ic_smoothstep(-1.8f, -0.3f, d) * 0.24f);
        }
        col = ic_over_premul(col, fill, cov);
    }
    return col;
}

static u32 shade_icon_pixel(const ThemeIconSet *ts, int slot, u32 day,
                            float x, float y, float tile_d, float nx, float ny) {
    int mat_idx = (int)icon_mat_for_slot(slot);
    if (ts->is_light) {
        if (slot == APP_CALC || slot == APP_CLOCK || slot == APP_APPEARANCE || slot == APP_CRASHLAB) {
            mat_idx = MAT_PAPER;
        }
    }
    const IconMat *m = &ts->mat[mat_idx];
    u32 col = eval_tile_bg(m, x, y, tile_d, nx, ny, ts->is_light != 0);
    u32 sh = m->shadow;

    switch (slot) {
    case ICON_SLOT_LAUNCHER: {
        /* Precision 3x3 rounded-squircle jewel grid */
        u32 gem_hi[9] = {
            ts->accent,
            ts->mat[MAT_TEAL].glow,
            ts->mat[MAT_OCEAN].glow,
            ts->mat[MAT_AMBER].glow,
            ts->paper_hi,
            ts->mat[MAT_SIGNATURE].glow,
            ts->mat[MAT_CORAL].glow,
            ts->mat[MAT_VIOLET].glow,
            ts->accent2,
        };
        u32 gem_lo[9] = {
            ts->mat[MAT_SIGNATURE].mid,
            ts->mat[MAT_TEAL].mid,
            ts->mat[MAT_OCEAN].mid,
            ts->mat[MAT_AMBER].mid,
            ts->paper_lo,
            ts->mat[MAT_SIGNATURE].br,
            ts->mat[MAT_CORAL].mid,
            ts->mat[MAT_VIOLET].mid,
            ts->mat[MAT_TEAL].mid,
        };
        const float cell = 13.4f, gap = 6.6f;
        const float start = 50.0f - (cell + gap);
        for (int gy = 0; gy < 3; gy++) {
            float cy = start + (float)gy * (cell + gap);
            for (int gx = 0; gx < 3; gx++) {
                float cx = start + (float)gx * (cell + gap);
                int idx = gy * 3 + gx;
                float d = sdf_rrect(x, y, cx, cy, cell * 0.5f, cell * 0.5f, 3.6f);
                float d_sh = sdf_rrect(x, y - 2.0f, cx, cy, cell * 0.5f, cell * 0.5f, 3.6f);
                col = paint_glossy_shape(col, d, d_sh, 2.8f, 0.38f, sh,
                                         gem_hi[idx], gem_lo[idx], y, cy - cell * 0.5f, cy + cell * 0.5f);
            }
        }
        break;
    }
    case ICON_SLOT_POWER: {
        float ring = sdf_arc_sym_top(x, y, 50.0f, 52.0f, 21.5f, 2.50f, 3.9f);
        float stem = sdf_capsule(x, y, 50.0f, 24.0f, 50.0f, 47.0f, 3.9f);
        float d = ic_minf(ring, stem);
        float ring_sh = sdf_arc_sym_top(x, y - 2.8f, 50.0f, 52.0f, 21.5f, 2.50f, 3.9f);
        float stem_sh = sdf_capsule(x, y - 2.8f, 50.0f, 24.0f, 50.0f, 47.0f, 3.9f);
        float d_sh = ic_minf(ring_sh, stem_sh);
        col = paint_glossy_shape(col, d, d_sh, 4.0f, 0.42f, sh,
                                 RGB(255, 252, 248), RGB(255, 224, 216), y, 22.0f, 76.0f);
        break;
    }
    case APP_TERMINAL: {
        /* Machined recessed console glass well */
        float well = sdf_rrect(x, y, 50.0f, 50.0f, 34.5f, 31.0f, 9.0f);
        float well_cov = sdf_cov(well);
        if (well_cov > 0.004f) {
            u32 wbg = ic_lerp_rgb(ts->is_light ? RGB(18, 22, 16) : RGB(9, 13, 10),
                                  ts->is_light ? RGB(28, 34, 24) : RGB(15, 21, 17),
                                  ic_clamp01((y - 19.0f) / 62.0f));
            /* Soft accent bloom behind chevron */
            float bx = (x - 36.0f) / 26.0f, by = (y - 51.0f) / 24.0f;
            float bl = ic_maxf(0.0f, 1.0f - ic_sqrtf(bx * bx + by * by));
            wbg = ic_lerp_rgb(wbg, ts->accent, bl * bl * 0.22f);
            /* Subtle diagonal glass reflection across top-left of screen */
            float ref = ic_smoothstep(58.0f, 16.0f, x * 0.55f + y * 0.85f);
            wbg = ic_lerp_rgb(wbg, 0xFFFFFFU, ref * 0.06f);
            col = ic_over_premul(col, wbg, well_cov);
            /* Subtle inner screen border */
            float ring = ic_smoothstep(1.2f, 0.2f, ic_absf(well + 0.5f));
            col = ic_over_premul(col, ts->accent, ring * 0.22f);
        }
        /* Subtle top-left micro window indicator dots */
        u32 dotc[3] = { RGB(242, 102, 92), RGB(246, 194, 78), RGB(104, 214, 114) };
        for (int i = 0; i < 3; i++) {
            float dc = sdf_circle(x, y, 25.0f + (float)i * 6.4f, 27.5f, 1.85f);
            col = ic_over_premul(col, dotc[i], sdf_cov(dc) * 0.86f);
        }
        /* Bold glowing prompt chevron > */
        float c1 = sdf_capsule(x, y, 29.0f, 41.5f, 44.0f, 52.5f, 3.6f);
        float c2 = sdf_capsule(x, y, 44.0f, 52.5f, 29.0f, 63.5f, 3.6f);
        float chev = ic_minf(c1, c2);
        float halo = sdf_shadow_a(chev, 5.2f, 0.30f);
        col = ic_over_premul(col, ts->accent, halo);
        float csh = ic_minf(sdf_capsule(x, y - 2.0f, 29.0f, 41.5f, 44.0f, 52.5f, 3.6f),
                            sdf_capsule(x, y - 2.0f, 44.0f, 52.5f, 29.0f, 63.5f, 3.6f));
        col = paint_glossy_shape(col, chev, csh, 2.2f, 0.40f, RGB(0, 0, 0),
                                 ic_lerp_rgb(ts->accent, 0xFFFFFFU, 0.28f), ts->accent, y, 38.0f, 66.0f);
        /* Crisp bright cursor underscore bar _ */
        float bar = sdf_rrect(x, y, 60.5f, 62.5f, 9.5f, 3.1f, 2.6f);
        float bar_sh = sdf_rrect(x, y - 2.0f, 60.5f, 62.5f, 9.5f, 3.1f, 2.6f);
        col = paint_glossy_shape(col, bar, bar_sh, 2.2f, 0.35f, RGB(0, 0, 0),
                                 RGB(252, 254, 248), RGB(214, 224, 206), y, 59.0f, 66.0f);
        break;
    }
    case APP_MONITOR: {
        /* Subtle precision telemetry grid */
        float in_g = sdf_rrect(x, y, 50.0f, 50.0f, 35.0f, 30.0f, 6.0f);
        float gmask = sdf_cov(in_g);
        if (gmask > 0.004f) {
            for (int g = 0; g < 3; g++) {
                float gy = 32.0f + (float)g * 18.0f;
                float gl = ic_smoothstep(0.75f, 0.1f, ic_absf(y - gy));
                col = ic_over_premul(col, 0xFFFFFFU, gl * gmask * 0.12f);
            }
            for (int g = 0; g < 3; g++) {
                float gx = 32.0f + (float)g * 18.0f;
                float gl = ic_smoothstep(0.75f, 0.1f, ic_absf(x - gx));
                col = ic_over_premul(col, 0xFFFFFFU, gl * gmask * 0.09f);
            }
        }
        /* ECG polyline vertices */
        static const float px_w[6] = { 16.0f, 33.5f, 43.0f, 54.5f, 65.5f, 84.0f };
        static const float py_w[6] = { 56.0f, 56.0f, 27.0f, 74.0f, 45.0f, 45.0f };
        /* Soft translucent gradient fill below the waveform */
        if (x >= 16.0f && x <= 84.0f && y <= 79.0f) {
            float wy = 56.0f;
            for (int i = 0; i < 5; i++) {
                if (x >= px_w[i] && x <= px_w[i + 1]) {
                    float t = (x - px_w[i]) / (px_w[i + 1] - px_w[i]);
                    wy = py_w[i] + (py_w[i + 1] - py_w[i]) * t;
                    break;
                }
            }
            if (y > wy) {
                float fa = ic_smoothstep(80.0f, wy, y);
                float edge = ic_smoothstep(16.0f, 20.0f, x) * ic_smoothstep(84.0f, 80.0f, x);
                col = ic_over_premul(col, m->glow, fa * fa * edge * 0.28f);
            }
        }
        float wave = 1e6f, wave_sh = 1e6f;
        for (int i = 0; i < 5; i++) {
            wave = ic_minf(wave, sdf_capsule(x, y, px_w[i], py_w[i], px_w[i + 1], py_w[i + 1], 3.3f));
            wave_sh = ic_minf(wave_sh, sdf_capsule(x, y - 2.6f, px_w[i], py_w[i], px_w[i + 1], py_w[i + 1], 3.3f));
        }
        col = ic_over_premul(col, m->glow, sdf_shadow_a(wave, 5.0f, 0.34f));
        col = paint_glossy_shape(col, wave, wave_sh, 3.0f, 0.40f, sh,
                                 RGB(246, 255, 252), ic_lerp_rgb(m->glow, 0xFFFFFFU, 0.45f), y, 25.0f, 76.0f);
        /* Luminous peak beacon dot */
        float pk_halo = sdf_circle(x, y, 43.0f, 27.0f, 7.2f);
        col = ic_over_premul(col, ts->accent, ic_smoothstep(7.2f, 1.5f, pk_halo + 7.2f) * 0.38f);
        float pk = sdf_circle(x, y, 43.0f, 27.0f, 4.1f);
        col = ic_over_premul(col, ts->accent, sdf_cov(pk));
        float pk_in = sdf_circle(x, y, 42.3f, 26.2f, 1.5f);
        col = ic_over_premul(col, 0xFFFFFFU, sdf_cov(pk_in) * 0.85f);
        break;
    }
    case APP_FILES: {
        /* Smooth organic back folder with tab joined via smin */
        float back_body = sdf_rrect(x, y, 50.0f, 54.0f, 32.0f, 22.5f, 8.5f);
        float back_tab  = sdf_rrect(x, y, 32.0f, 32.0f, 14.0f, 10.0f, 6.0f);
        float back = ic_smin(back_body, back_tab, 4.5f);
        float back_sh = ic_smin(sdf_rrect(x, y - 3.2f, 50.0f, 54.0f, 32.0f, 22.5f, 8.5f),
                                sdf_rrect(x, y - 3.2f, 32.0f, 32.0f, 14.0f, 10.0f, 6.0f), 4.5f);
        col = paint_glossy_shape(col, back, back_sh, 4.5f, 0.44f, sh,
                                 ic_lerp_rgb(m->glow, 0xFFFFFFU, 0.14f), m->br, y, 22.0f, 76.0f);
        /* Crisp warm paper document tucked neatly inside */
        float doc = sdf_rrect(x, y, 50.0f, 43.5f, 26.0f, 11.5f, 4.0f);
        float doc_sh = sdf_rrect(x, y - 1.8f, 50.0f, 43.5f, 26.0f, 11.5f, 4.0f);
        col = paint_glossy_shape(col, doc, doc_sh, 2.8f, 0.30f, m->shadow,
                                 ts->paper_hi, ts->paper_lo, y, 32.0f, 55.0f);
        /* Subtle faint line on peeked paper */
        float dl = sdf_capsule(x, y, 31.0f, 38.0f, 56.0f, 38.0f, 1.0f);
        col = ic_over_premul(col, ts->paper_ink, sdf_cov(dl) * 0.22f);
        /* Sculpted translucent-feel front pocket */
        float front = sdf_rrect(x, y, 50.0f, 59.5f, 32.0f, 18.5f, 8.0f);
        float front_sh = sdf_rrect(x, y - 2.6f, 50.0f, 59.5f, 32.0f, 18.5f, 8.0f);
        u32 ftop = ic_lerp_rgb(m->glow, 0xFFFFFFU, 0.34f);
        u32 fbot = ic_lerp_rgb(m->mid, m->glow, 0.22f);
        col = paint_glossy_shape(col, front, front_sh, 3.6f, 0.36f, sh, ftop, fbot, y, 41.0f, 78.0f);
        /* Crisp top edge glint along front pocket */
        float glint = ic_smoothstep(1.3f, 0.2f, ic_absf(front + 0.7f)) * ic_smoothstep(52.0f, 41.0f, y);
        col = ic_over_premul(col, 0xFFFFFFU, glint * 0.52f);
        /* Minimal centered clasp handle bar */
        float grip = sdf_capsule(x, y, 41.5f, 59.5f, 58.5f, 59.5f, 2.2f);
        col = ic_over_premul(col, RGB(255, 255, 255), sdf_cov(grip) * 0.58f);
        break;
    }
    case APP_NOTES: {
        /* Sculpted cream notebook page */
        float pad = sdf_rrect(x, y, 48.0f, 50.5f, 28.0f, 33.5f, 8.0f);
        float pad_sh = sdf_rrect(x, y - 3.2f, 48.0f, 50.5f, 28.0f, 33.5f, 8.0f);
        col = paint_glossy_shape(col, pad, pad_sh, 4.8f, 0.44f, sh,
                                 ts->paper_hi, ts->paper_lo, y, 17.0f, 84.0f);
        float pmask = sdf_cov(pad);
        /* Rich amber binding header clipped to page + subtle cast shadow onto paper */
        if (pmask > 0.004f && y < 38.0f) {
            float sh_hdr = ic_smoothstep(36.8f, 32.0f, y) * pmask;
            col = ic_over_premul(col, ts->paper_ink, sh_hdr * 0.14f);
            float hdr_cov = ic_smoothstep(32.5f, 31.2f, y) * pmask;
            u32 hcol = ic_lerp_rgb(ts->mat[MAT_AMBER].glow, ts->mat[MAT_AMBER].mid,
                                   ic_clamp01((y - 17.0f) / 15.0f));
            col = ic_over_premul(col, hcol, hdr_cov);
            /* Subtle spiral binding dots */
            for (int i = 0; i < 4; i++) {
                float bx = 30.0f + (float)i * 12.0f;
                float bd = sdf_circle(x, y, bx, 24.5f, 2.1f);
                col = ic_over_premul(col, ts->paper_hi, sdf_cov(bd) * hdr_cov * 0.72f);
            }
        }
        /* Clean ruled writing lines */
        static const float lw[4] = { 36.0f, 40.0f, 34.0f, 24.0f };
        for (int i = 0; i < 4; i++) {
            float ly = 42.5f + (float)i * 9.8f;
            float ln = sdf_capsule(x, y, 28.0f, ly, 28.0f + lw[i], ly, 1.35f);
            u32 lc = (i == 0) ? ts->mat[MAT_CORAL].mid : ts->paper_ink;
            float la = (i == 0) ? 0.55f : 0.24f;
            col = ic_over_premul(col, lc, sdf_cov(ln) * pmask * la);
        }
        /* Sleek angled stylus pen cleanly inside lower-right corner */
        const float ca = 0.7071f, sa = 0.7071f;
        float pen_b = sdf_box_rot(x, y, 70.0f, 65.0f, 12.0f, 3.6f, 2.4f, ca, -sa);
        float pen_tip = sdf_tri(x, y, 58.5f, 76.5f, 60.5f, 69.5f, 65.5f, 74.5f);
        float pen_sh = ic_minf(sdf_box_rot(x, y - 2.6f, 70.0f, 65.0f, 12.0f, 3.6f, 2.4f, ca, -sa),
                               sdf_tri(x, y - 2.6f, 58.5f, 76.5f, 60.5f, 69.5f, 65.5f, 74.5f));
        col = ic_over_premul(col, sh, sdf_shadow_a(pen_sh, 3.4f, 0.42f));
        if (sdf_cov(pen_tip) > 0.004f) {
            col = ic_over_premul(col, ts->paper_hi, sdf_cov(pen_tip));
            float nib = sdf_circle(x, y, 59.0f, 76.0f, 1.7f);
            col = ic_over_premul(col, ts->paper_ink, sdf_cov(nib));
        }
        float bcov = sdf_cov(pen_b);
        if (bcov > 0.004f) {
            u32 pc = ic_lerp_rgb(ts->mat[MAT_CORAL].glow, ts->mat[MAT_CORAL].br,
                                 ic_clamp01((y - 54.0f) / 22.0f));
            col = ic_over_premul(col, pc, bcov);
            /* Brushed metallic collar band */
            float band = sdf_box_rot(x, y, 75.0f, 60.0f, 2.1f, 3.7f, 0.8f, ca, -sa);
            col = ic_over_premul(col, ts->paper_hi, sdf_cov(band) * bcov * 0.90f);
        }
        break;
    }
    case APP_CALC: {
        /* Dieter Rams / Braun-inspired calculator */
        bool lt = ts->is_light != 0;
        /* Recessed glass LCD readout */
        float lcd = sdf_rrect(x, y, 50.0f, 27.5f, 30.0f, 10.5f, 5.5f);
        float lcd_cov = sdf_cov(lcd);
        if (lcd_cov > 0.004f) {
            u32 lbg = lt ? RGB(34, 42, 32) : RGB(10, 15, 12);
            col = ic_over_premul(col, lbg, lcd_cov);
            float lr = ic_smoothstep(1.1f, 0.2f, ic_absf(lcd + 0.5f));
            col = ic_over_premul(col, lt ? 0x000000U : 0xFFFFFFU, lr * 0.20f);
            /* Glowing sleek readout bars */
            float r1 = sdf_capsule(x, y, 56.0f, 27.5f, 72.0f, 27.5f, 2.1f);
            float r2 = sdf_circle(x, y, 47.0f, 27.5f, 2.1f);
            col = ic_over_premul(col, ts->accent, sdf_shadow_a(ic_minf(r1, r2), 3.6f, 0.35f));
            col = ic_over_premul(col, lt ? RGB(204, 240, 126) : ts->accent, sdf_cov(ic_minf(r1, r2)));
        }
        /* 3x3 keycap grid with tall vivid = pill on right */
        const float kw = 17.6f, kh = 11.4f, gx = 20.0f, gy = 14.2f;
        const float sx0 = 30.0f, sy0 = 49.0f;
        u32 key_hi = lt ? RGB(255, 255, 255) : RGB(78, 90, 80);
        u32 key_lo = lt ? RGB(222, 220, 208) : RGB(44, 54, 46);
        u32 glyph = lt ? ts->paper_ink : ts->ink;
        if (ts->is_light == 0 && ts->mat[MAT_OBSIDIAN].tl == RGB(38, 50, 82)) {
            key_hi = RGB(68, 86, 126); key_lo = RGB(38, 50, 78);
        } else if (ts->is_light == 0 && ts->mat[MAT_OBSIDIAN].tl == RGB(62, 42, 38)) {
            key_hi = RGB(96, 70, 64); key_lo = RGB(58, 40, 36);
        }
        for (int row = 0; row < 3; row++) {
            for (int col_i = 0; col_i < 2; col_i++) {
                float cx = sx0 + (float)col_i * gx;
                float cy = sy0 + (float)row * gy;
                float kd = sdf_rrect(x, y, cx, cy, kw * 0.5f, kh * 0.5f, 4.0f);
                float ksh = sdf_rrect(x, y - 1.8f, cx, cy, kw * 0.5f, kh * 0.5f, 4.0f);
                col = paint_glossy_shape(col, kd, ksh, 2.2f, 0.30f, sh,
                                         key_hi, key_lo, y, cy - kh * 0.5f, cy + kh * 0.5f);
                /* + on (0,0), - on (1,0), x on (0,1), subtle dots on bottom row */
                if (row == 0 && col_i == 0) {
                    float g = ic_minf(sdf_capsule(x, y, cx - 3.6f, cy, cx + 3.6f, cy, 1.15f),
                                      sdf_capsule(x, y, cx, cy - 3.6f, cx, cy + 3.6f, 1.15f));
                    col = ic_over_premul(col, glyph, sdf_cov(g) * 0.88f);
                } else if (row == 0 && col_i == 1) {
                    float g = sdf_capsule(x, y, cx - 3.6f, cy, cx + 3.6f, cy, 1.15f);
                    col = ic_over_premul(col, glyph, sdf_cov(g) * 0.88f);
                } else if (row == 1 && col_i == 0) {
                    float g = ic_minf(sdf_capsule(x, y, cx - 2.8f, cy - 2.8f, cx + 2.8f, cy + 2.8f, 1.1f),
                                      sdf_capsule(x, y, cx - 2.8f, cy + 2.8f, cx + 2.8f, cy - 2.8f, 1.1f));
                    col = ic_over_premul(col, glyph, sdf_cov(g) * 0.85f);
                } else if (row == 1 && col_i == 1) {
                    float g = ic_minf(sdf_capsule(x, y, cx - 3.4f, cy, cx + 3.4f, cy, 1.05f),
                                      ic_minf(sdf_circle(x, y, cx, cy - 3.0f, 1.15f),
                                              sdf_circle(x, y, cx, cy + 3.0f, 1.15f)));
                    col = ic_over_premul(col, glyph, sdf_cov(g) * 0.85f);
                } else if (row == 2 && col_i == 0) {
                    float g = sdf_circle(x, y, cx, cy, 1.6f);
                    col = ic_over_premul(col, glyph, sdf_cov(g) * 0.50f);
                } else if (row == 2 && col_i == 1) {
                    float g = sdf_circle(x, y, cx, cy, 1.6f);
                    col = ic_over_premul(col, glyph, sdf_cov(g) * 0.50f);
                }
            }
        }
        /* Top-right AC dot key + tall glowing = pill */
        float rcx = sx0 + 2.0f * gx;
        float rtop = sdf_rrect(x, y, rcx, sy0, kw * 0.5f, kh * 0.5f, 4.0f);
        float rtop_sh = sdf_rrect(x, y - 1.8f, rcx, sy0, kw * 0.5f, kh * 0.5f, 4.0f);
        col = paint_glossy_shape(col, rtop, rtop_sh, 2.2f, 0.34f, sh,
                                 ts->mat[MAT_CORAL].glow, ts->mat[MAT_CORAL].mid, y, sy0 - kh * 0.5f, sy0 + kh * 0.5f);
        float eq_cy = sy0 + gy * 1.5f;
        float eq_hh = (gy + kh) * 0.5f;
        float eq_d = sdf_rrect(x, y, rcx, eq_cy, kw * 0.5f, eq_hh, 5.2f);
        float eq_sh = sdf_rrect(x, y - 2.0f, rcx, eq_cy, kw * 0.5f, eq_hh, 5.2f);
        col = paint_glossy_shape(col, eq_d, eq_sh, 2.8f, 0.38f, sh,
                                 ic_lerp_rgb(ts->accent, 0xFFFFFFU, 0.22f), ts->mat[MAT_SIGNATURE].mid,
                                 y, eq_cy - eq_hh, eq_cy + eq_hh);
        float eq_g = ic_minf(sdf_capsule(x, y, rcx - 3.6f, eq_cy - 2.2f, rcx + 3.6f, eq_cy - 2.2f, 1.2f),
                             sdf_capsule(x, y, rcx - 3.6f, eq_cy + 2.2f, rcx + 3.6f, eq_cy + 2.2f, 1.2f));
        col = ic_over_premul(col, lt ? RGB(255, 255, 255) : ts->paper_ink, sdf_cov(eq_g) * 0.94f);
        break;
    }
    case APP_BROWSER: {
        /* Precision maritime compass */
        float dial_r = 34.0f;
        float dial = sdf_circle(x, y, 50.0f, 50.0f, dial_r);
        float dial_sh = sdf_circle(x, y - 3.0f, 50.0f, 50.0f, dial_r);
        col = ic_over_premul(col, sh, sdf_shadow_a(dial_sh, 4.8f, 0.44f));
        float dcov = sdf_cov(dial);
        if (dcov > 0.004f) {
            /* Outer brushed pearl bezel */
            u32 rim_col = ic_lerp_rgb(RGB(252, 254, 255), RGB(196, 212, 228), ic_clamp01((y - 16.0f) / 68.0f));
            col = ic_over_premul(col, rim_col, dcov);
            /* Inner deep radial compass face */
            float face = sdf_circle(x, y, 50.0f, 50.0f, dial_r - 3.8f);
            float fcov = sdf_cov(face);
            if (fcov > 0.004f) {
                float rdist = ic_sqrtf((x - 50.0f) * (x - 50.0f) + (y - 50.0f) * (y - 50.0f)) / (dial_r - 3.8f);
                u32 fbg = ic_lerp_rgb(ic_lerp_rgb(m->mid, m->glow, 0.25f), m->br, rdist * rdist);
                /* Subtle top-left glass sheen */
                float gsh = ic_maxf(0.0f, 1.0f - ic_sqrtf((x - 40.0f) * (x - 40.0f) + (y - 34.0f) * (y - 34.0f)) / 36.0f);
                fbg = ic_lerp_rgb(fbg, 0xFFFFFFU, gsh * gsh * 0.22f);
                col = ic_over_premul(col, fbg, fcov);
                /* 12 crisp degree ticks */
                for (int i = 0; i < 12; i++) {
                    float a = (float)i * (6.28318531f / 12.0f);
                    float dx = ic_sinf(a), dy = -ic_cosf(a);
                    bool card = (i % 3 == 0);
                    float r0 = card ? 23.0f : 25.4f;
                    float r1 = 28.0f;
                    float tk = sdf_capsule(x, y, 50.0f + dx * r0, 50.0f + dy * r0,
                                           50.0f + dx * r1, 50.0f + dy * r1, card ? 1.05f : 0.65f);
                    col = ic_over_premul(col, 0xFFFFFFU, sdf_cov(tk) * fcov * (card ? 0.85f : 0.44f));
                }
            }
        }
        /* Faceted 3D dual-tone compass needle rotated 40 deg NE */
        float ux = 0.6428f, uy = -0.7660f; /* North direction */
        float px_v = -uy, py_v = ux;       /* Perpendicular right */
        float tip = 23.5f, side = 7.4f;
        float nx = 50.0f + ux * tip, ny_t = 50.0f + uy * tip;
        float sx = 50.0f - ux * tip, sy_t = 50.0f - uy * tip;
        float lx = 50.0f - px_v * side, ly = 50.0f - py_v * side;
        float rx = 50.0f + px_v * side, ry = 50.0f + py_v * side;
        /* Soft cast shadow of whole diamond */
        float sh_n = sdf_tri(x, y - 2.6f, nx, ny_t, lx, ly, rx, ry);
        float sh_s = sdf_tri(x, y - 2.6f, sx, sy_t, lx, ly, rx, ry);
        col = ic_over_premul(col, sh, sdf_shadow_a(ic_minf(sh_n, sh_s), 3.4f, 0.46f));
        /* North needle (two shaded facets) */
        float nl = sdf_tri(x, y, nx, ny_t, 50.0f, 50.0f, lx, ly);
        float nr = sdf_tri(x, y, nx, ny_t, rx, ry, 50.0f, 50.0f);
        col = ic_over_premul(col, RGB(255, 118, 98), sdf_cov(nl));
        col = ic_over_premul(col, RGB(204, 62, 52), sdf_cov(nr));
        /* South needle (two shaded porcelain facets) */
        float sl = sdf_tri(x, y, sx, sy_t, lx, ly, 50.0f, 50.0f);
        float sr = sdf_tri(x, y, sx, sy_t, 50.0f, 50.0f, rx, ry);
        col = ic_over_premul(col, RGB(252, 254, 255), sdf_cov(sl));
        col = ic_over_premul(col, RGB(196, 210, 226), sdf_cov(sr));
        /* Center metallic pin */
        float pin = sdf_circle(x, y, 50.0f, 50.0f, 3.3f);
        col = ic_over_premul(col, RGB(255, 255, 255), sdf_cov(pin));
        float pin_in = sdf_circle(x, y, 50.0f, 50.0f, 1.5f);
        col = ic_over_premul(col, m->br, sdf_cov(pin_in));
        break;
    }
    case APP_APPEARANCE: {
        /* Luminous 6-petal overlapping translucent color-wheel rosette */
        u32 petals[6] = {
            ts->accent,
            ts->mat[MAT_TEAL].glow,
            ts->mat[MAT_OCEAN].glow,
            ts->mat[MAT_VIOLET].glow,
            ts->mat[MAT_CORAL].glow,
            ts->mat[MAT_AMBER].glow,
        };
        float orbit = 13.8f, pr = 15.2f;
        /* Soft combined ambient shadow */
        float all_sh = 1e6f;
        for (int i = 0; i < 6; i++) {
            float a = (float)i * (6.28318531f / 6.0f) - 0.5236f;
            float cx = 50.0f + ic_cosf(a) * orbit;
            float cy = 50.0f + ic_sinf(a) * orbit;
            all_sh = ic_minf(all_sh, sdf_circle(x, y - 2.6f, cx, cy, pr));
        }
        col = ic_over_premul(col, sh, sdf_shadow_a(all_sh, 4.4f, 0.34f));
        for (int i = 0; i < 6; i++) {
            float a = (float)i * (6.28318531f / 6.0f) - 0.5236f;
            float cx = 50.0f + ic_cosf(a) * orbit;
            float cy = 50.0f + ic_sinf(a) * orbit;
            float pd = sdf_circle(x, y, cx, cy, pr);
            float pc = sdf_cov(pd);
            if (pc > 0.004f) {
                float grad = ic_clamp01((y - (cy - pr)) / (pr * 2.0f));
                u32 base_p = ts->is_light ? ic_lerp_rgb(petals[i], ts->mat[(i == 0 ? MAT_SIGNATURE : (i == 1 ? MAT_TEAL : (i == 2 ? MAT_OCEAN : (i == 3 ? MAT_VIOLET : (i == 4 ? MAT_CORAL : MAT_AMBER)))))].mid, 0.42f) : petals[i];
                u32 pcol = ic_lerp_rgb(ic_lerp_rgb(base_p, 0xFFFFFFU, 0.16f), base_p, grad);
                col = ic_over_premul(col, pcol, pc * (ts->is_light ? 0.86f : 0.80f));
                /* Crisp delicate inner petal rim */
                float rim = ic_smoothstep(1.1f, 0.1f, ic_absf(pd + 0.55f));
                col = ic_over_premul(col, 0xFFFFFFU, rim * 0.24f);
            }
        }
        /* Crisp pearlescent center orb with subtle ring */
        float hub_sh = sdf_circle(x, y - 1.6f, 50.0f, 50.0f, 8.8f);
        col = ic_over_premul(col, sh, sdf_shadow_a(hub_sh, 3.2f, ts->is_light ? 0.26f : 0.36f));
        float hub = sdf_circle(x, y, 50.0f, 50.0f, 8.0f);
        col = paint_glossy_shape(col, hub, 1e6f, 1.0f, 0.0f, 0,
                                 RGB(255, 255, 255), ts->paper_lo, y, 42.0f, 58.0f);
        float hub_rim = ic_smoothstep(1.0f, 0.15f, ic_absf(hub));
        col = ic_over_premul(col, sh, hub_rim * (ts->is_light ? 0.22f : 0.14f));
        break;
    }
    case APP_WIFI: {
        /* 3 concentric rounded-cap SDF signal arcs + glowing anchor orb */
        float cy_w = 72.5f;
        float a1 = sdf_arc_sym_top(x, y, 50.0f, cy_w, 41.0f, 0.78f, 3.8f);
        float a2 = sdf_arc_sym_top(x, y, 50.0f, cy_w, 27.5f, 0.78f, 3.8f);
        float a3 = sdf_arc_sym_top(x, y, 50.0f, cy_w, 14.5f, 0.78f, 3.8f);
        float dot = sdf_circle(x, y, 50.0f, cy_w - 0.5f, 5.4f);
        float a1s = sdf_arc_sym_top(x, y - 2.8f, 50.0f, cy_w, 41.0f, 0.78f, 3.8f);
        float a2s = sdf_arc_sym_top(x, y - 2.8f, 50.0f, cy_w, 27.5f, 0.78f, 3.8f);
        float a3s = sdf_arc_sym_top(x, y - 2.8f, 50.0f, cy_w, 14.5f, 0.78f, 3.8f);
        float ds = ic_minf(ic_minf(a1s, a2s), ic_minf(a3s, sdf_circle(x, y - 2.8f, 50.0f, cy_w - 0.5f, 5.4f)));
        col = ic_over_premul(col, sh, sdf_shadow_a(ds, 3.8f, 0.40f));
        col = ic_over_premul(col, ic_lerp_rgb(m->glow, 0xFFFFFFU, 0.72f), sdf_cov(a1));
        col = ic_over_premul(col, ic_lerp_rgb(m->glow, 0xFFFFFFU, 0.85f), sdf_cov(a2));
        col = ic_over_premul(col, RGB(255, 255, 255), sdf_cov(ic_minf(a3, dot)));
        break;
    }
    case APP_INSTALLER: {
        /* Sleek SSD drive slab at bottom */
        float drv = sdf_rrect(x, y, 50.0f, 70.0f, 30.0f, 9.5f, 5.5f);
        float drv_sh = sdf_rrect(x, y - 2.8f, 50.0f, 70.0f, 30.0f, 9.5f, 5.5f);
        u32 dtop = ts->is_light ? RGB(252, 254, 248) : RGB(242, 248, 232);
        u32 dbot = ts->is_light ? RGB(214, 224, 198) : RGB(192, 206, 174);
        col = paint_glossy_shape(col, drv, drv_sh, 4.0f, 0.42f, sh, dtop, dbot, y, 60.5f, 79.5f);
        /* Subtle drive bay slot line + glowing status LED */
        float slot_l = sdf_capsule(x, y, 27.0f, 70.0f, 60.0f, 70.0f, 1.4f);
        col = ic_over_premul(col, m->br, sdf_cov(slot_l) * 0.36f);
        float led_h = sdf_circle(x, y, 71.0f, 70.0f, 5.2f);
        col = ic_over_premul(col, ts->accent, ic_smoothstep(5.2f, 1.0f, led_h + 5.2f) * 0.42f);
        float led = sdf_circle(x, y, 71.0f, 70.0f, 2.7f);
        col = ic_over_premul(col, ts->mat[MAT_SIGNATURE].glow, sdf_cov(led));
        /* Bold descending install arrow */
        float stem = sdf_capsule(x, y, 50.0f, 21.5f, 50.0f, 51.0f, 4.4f);
        float lwing = sdf_capsule(x, y, 36.0f, 39.5f, 50.0f, 53.5f, 4.4f);
        float rwing = sdf_capsule(x, y, 64.0f, 39.5f, 50.0f, 53.5f, 4.4f);
        float arr = ic_minf(stem, ic_minf(lwing, rwing));
        float arr_sh = ic_minf(sdf_capsule(x, y - 2.8f, 50.0f, 21.5f, 50.0f, 51.0f, 4.4f),
                               ic_minf(sdf_capsule(x, y - 2.8f, 36.0f, 39.5f, 50.0f, 53.5f, 4.4f),
                                       sdf_capsule(x, y - 2.8f, 64.0f, 39.5f, 50.0f, 53.5f, 4.4f)));
        col = ic_over_premul(col, m->glow, sdf_shadow_a(arr, 5.0f, 0.25f));
        col = paint_glossy_shape(col, arr, arr_sh, 3.6f, 0.40f, sh,
                                 RGB(255, 255, 252), ic_lerp_rgb(m->glow, 0xFFFFFFU, 0.72f), y, 18.0f, 58.0f);
        break;
    }
    case APP_CLOCK: {
        /* Refined horological dial */
        bool lt = ts->is_light != 0;
        float dial_r = 34.5f;
        float dial = sdf_circle(x, y, 50.0f, 50.0f, dial_r);
        float dial_sh = sdf_circle(x, y - 2.8f, 50.0f, 50.0f, dial_r);
        col = ic_over_premul(col, sh, sdf_shadow_a(dial_sh, 4.5f, 0.36f));
        float dcov = sdf_cov(dial);
        if (dcov > 0.004f) {
            u32 bezel = lt ? RGB(236, 232, 220) : RGB(84, 96, 86);
            if (!lt && ts->mat[MAT_OBSIDIAN].tl == RGB(38, 50, 82)) bezel = RGB(74, 94, 134);
            else if (!lt && ts->mat[MAT_OBSIDIAN].tl == RGB(62, 42, 38)) bezel = RGB(114, 86, 76);
            col = ic_over_premul(col, bezel, dcov);
            float face = sdf_circle(x, y, 50.0f, 50.0f, dial_r - 2.6f);
            float fcov = sdf_cov(face);
            if (fcov > 0.004f) {
                u32 ftop = lt ? RGB(255, 255, 252) : RGB(246, 246, 238);
                u32 fbot = lt ? RGB(236, 232, 220) : RGB(214, 218, 204);
                col = ic_over_premul(col, ic_lerp_rgb(ftop, fbot, ic_clamp01((y - 18.0f) / 64.0f)), fcov);
                /* 12 crisp radial hour batons */
                for (int i = 0; i < 12; i++) {
                    float a = (float)i * (6.28318531f / 12.0f);
                    float dx = ic_sinf(a), dy = -ic_cosf(a);
                    bool q = (i % 3 == 0);
                    float r0 = q ? 23.0f : 25.8f, r1 = 28.6f;
                    float tk = sdf_capsule(x, y, 50.0f + dx * r0, 50.0f + dy * r0,
                                           50.0f + dx * r1, 50.0f + dy * r1, q ? 1.45f : 0.85f);
                    col = ic_over_premul(col, ts->paper_ink, sdf_cov(tk) * fcov * (q ? 0.90f : 0.42f));
                }
            }
        }
        /* Classic graceful 10:10 hands with soft shadows */
        float hr_d = sdf_capsule(x, y, 50.0f, 50.0f, 35.8f, 40.6f, 2.45f);
        float mn_d = sdf_capsule(x, y, 50.0f, 50.0f, 69.2f, 34.4f, 1.85f);
        float h_sh = ic_minf(sdf_capsule(x, y - 1.8f, 50.0f, 50.0f, 35.8f, 40.6f, 2.45f),
                             sdf_capsule(x, y - 1.8f, 50.0f, 50.0f, 69.2f, 34.4f, 1.85f));
        col = ic_over_premul(col, RGB(0, 0, 0), sdf_shadow_a(h_sh, 2.4f, 0.26f));
        col = ic_over_premul(col, ts->paper_ink, sdf_cov(ic_minf(hr_d, mn_d)));
        /* Accent second hand + short counterweight tail */
        float sc_d = sdf_capsule(x, y, 54.0f, 44.5f, 34.5f, 70.5f, 0.95f);
        col = ic_over_premul(col, ts->mat[MAT_AMBER].mid, sdf_cov(sc_d));
        float cap = sdf_circle(x, y, 50.0f, 50.0f, 3.1f);
        col = ic_over_premul(col, ts->mat[MAT_AMBER].mid, sdf_cov(cap));
        col = ic_over_premul(col, RGB(255, 255, 255), sdf_cov(sdf_circle(x, y, 50.0f, 50.0f, 1.2f)));
        break;
    }
    case APP_PAINT: {
        /* Ergonomic sculpted artist palette with thumb hole + 5 glossy paint wells */
        float e1 = sdf_ellipse(x, y, 47.0f, 50.0f, 31.5f, 27.5f);
        float e2 = sdf_ellipse(x, y, 60.0f, 46.0f, 21.0f, 19.0f);
        float outer = ic_smin(e1, e2, 9.0f);
        float hole = sdf_circle(x, y, 65.5f, 60.0f, 6.2f);
        float pal = ic_smax(outer, -hole, 2.4f);

        float e1s = sdf_ellipse(x, y - 3.0f, 47.0f, 50.0f, 31.5f, 27.5f);
        float e2s = sdf_ellipse(x, y - 3.0f, 60.0f, 46.0f, 21.0f, 19.0f);
        float pal_sh = ic_smax(ic_smin(e1s, e2s, 9.0f), -sdf_circle(x, y - 3.0f, 65.5f, 60.0f, 6.2f), 2.4f);
        col = paint_glossy_shape(col, pal, pal_sh, 4.6f, 0.42f, sh,
                                 ts->paper_hi, ts->paper_lo, y, 22.0f, 78.0f);
        /* 5 glossy domed pigment wells */
        static const float wx[5] = { 30.0f, 40.5f, 54.0f, 66.5f, 36.0f };
        static const float wy[5] = { 49.0f, 34.0f, 31.0f, 38.0f, 64.5f };
        u32 wc[5] = {
            ts->accent,
            ts->mat[MAT_AMBER].glow,
            ts->mat[MAT_OCEAN].glow,
            ts->mat[MAT_VIOLET].glow,
            ts->mat[MAT_TEAL].glow,
        };
        for (int i = 0; i < 5; i++) {
            float wd = sdf_circle(x, y, wx[i], wy[i], 5.6f);
            float wcov = sdf_cov(wd);
            if (wcov > 0.004f) {
                col = ic_over_premul(col, ic_lerp_rgb(wc[i], 0x000000U, ic_clamp01((y - wy[i] + 5.6f) / 14.0f) * 0.28f), wcov);
                float sp = sdf_circle(x, y, wx[i] - 1.6f, wy[i] - 1.8f, 1.7f);
                col = ic_over_premul(col, 0xFFFFFFU, sdf_cov(sp) * 0.72f);
            }
        }
        /* Sleek tapered brush tucked neatly at lower-right */
        const float ca = 0.7071f, sa = 0.7071f;
        float br = sdf_box_rot(x, y, 66.0f, 67.0f, 11.8f, 2.6f, 1.8f, ca, -sa);
        float br_sh = sdf_box_rot(x, y - 2.0f, 66.0f, 67.0f, 11.8f, 2.6f, 1.8f, ca, -sa);
        col = paint_glossy_shape(col, br, br_sh, 2.6f, 0.36f, sh,
                                 ts->paper_ink, RGB(24, 18, 16), y, 56.0f, 78.0f);
        float ferr = sdf_box_rot(x, y, 59.0f, 74.0f, 2.2f, 2.8f, 0.7f, ca, -sa);
        col = ic_over_premul(col, RGB(224, 228, 232), sdf_cov(ferr));
        float tip = sdf_tri(x, y, 53.0f, 80.0f, 55.6f, 73.2f, 59.8f, 77.4f);
        col = ic_over_premul(col, ts->accent, sdf_cov(tip));
        break;
    }
    case APP_CALENDAR: {
        /* Crisp tear-off desk calendar with live vector day numeral */
        float pg = sdf_rrect(x, y, 50.0f, 52.0f, 32.0f, 31.0f, 9.0f);
        float pg_sh = sdf_rrect(x, y - 3.0f, 50.0f, 52.0f, 32.0f, 31.0f, 9.0f);
        col = paint_glossy_shape(col, pg, pg_sh, 4.4f, 0.28f, sh,
                                 ts->paper_hi, ts->paper_lo, y, 21.0f, 83.0f);
        float pmask = sdf_cov(pg);
        if (pmask > 0.004f && y < 41.0f) {
            float hc = ic_smoothstep(39.8f, 38.6f, y) * pmask;
            u32 hcol = ic_lerp_rgb(ts->mat[MAT_CORAL].tl, ts->mat[MAT_CORAL].mid,
                                   ic_clamp01((y - 21.0f) / 18.0f));
            col = ic_over_premul(col, hcol, hc);
        }
        /* Two brushed metal binder rings + eyelets */
        for (int i = 0; i < 2; i++) {
            float rx = (i == 0) ? 35.0f : 65.0f;
            float hole = sdf_circle(x, y, rx, 27.0f, 3.6f);
            col = ic_over_premul(col, ts->mat[MAT_CORAL].br, sdf_cov(hole) * 0.72f);
            float rng = sdf_capsule(x, y, rx, 16.5f, rx, 27.0f, 2.5f);
            float rsh = sdf_capsule(x, y - 1.6f, rx, 16.5f, rx, 27.0f, 2.5f);
            col = paint_glossy_shape(col, rng, rsh, 2.0f, 0.30f, sh,
                                     RGB(248, 250, 252), RGB(170, 178, 186), y, 14.0f, 29.0f);
        }
        /* Bold crisp optical-centered LIVE day number */
        float nd = sdf_day_number(x, y, day, 50.0f, 61.5f, 27.5f, 2.85f);
        col = ic_over_premul(col, ts->paper_ink, sdf_cov(nd) * pmask);
        break;
    }
    case APP_CONVERTER: {
        /* Opposing sculpted rounded arrows */
        float top = ic_minf(sdf_capsule(x, y, 24.0f, 38.0f, 74.0f, 38.0f, 4.0f),
                            ic_minf(sdf_capsule(x, y, 61.0f, 26.5f, 74.5f, 38.0f, 4.0f),
                                    sdf_capsule(x, y, 61.0f, 49.5f, 74.5f, 38.0f, 4.0f)));
        float top_sh = ic_minf(sdf_capsule(x, y - 2.6f, 24.0f, 38.0f, 74.0f, 38.0f, 4.0f),
                               ic_minf(sdf_capsule(x, y - 2.6f, 61.0f, 26.5f, 74.5f, 38.0f, 4.0f),
                                       sdf_capsule(x, y - 2.6f, 61.0f, 49.5f, 74.5f, 38.0f, 4.0f)));
        col = paint_glossy_shape(col, top, top_sh, 3.6f, 0.40f, sh,
                                 RGB(255, 255, 255), RGB(224, 218, 242), y, 22.0f, 52.0f);
        float bot = ic_minf(sdf_capsule(x, y, 76.0f, 64.0f, 26.0f, 64.0f, 4.0f),
                            ic_minf(sdf_capsule(x, y, 39.0f, 52.5f, 25.5f, 64.0f, 4.0f),
                                    sdf_capsule(x, y, 39.0f, 75.5f, 25.5f, 64.0f, 4.0f)));
        float bot_sh = ic_minf(sdf_capsule(x, y - 2.6f, 76.0f, 64.0f, 26.0f, 64.0f, 4.0f),
                               ic_minf(sdf_capsule(x, y - 2.6f, 39.0f, 52.5f, 25.5f, 64.0f, 4.0f),
                                       sdf_capsule(x, y - 2.6f, 39.0f, 75.5f, 25.5f, 64.0f, 4.0f)));
        col = paint_glossy_shape(col, bot, bot_sh, 3.6f, 0.40f, sh,
                                 ic_lerp_rgb(ts->accent, 0xFFFFFFU, 0.25f), ts->accent, y, 48.0f, 78.0f);
        break;
    }
    case APP_2048: {
        /* Tactile recessed 2x2 ceramic tile board with clean pip progressions */
        float brd = sdf_rrect(x, y, 50.0f, 50.0f, 32.0f, 32.0f, 10.0f);
        col = ic_over_premul(col, m->shadow, sdf_cov(brd) * (ts->is_light ? 0.22f : 0.30f));
        float brd_rim = ic_smoothstep(1.2f, 0.2f, ic_absf(brd));
        col = ic_over_premul(col, 0xFFFFFFU, brd_rim * (ts->is_light ? 0.32f : 0.14f));
        u32 t_hi[4] = { ts->paper_hi, RGB(255, 224, 152), RGB(252, 168, 86), RGB(244, 108, 86) };
        u32 t_lo[4] = { ts->paper_lo, RGB(238, 184, 96),  RGB(224, 122, 48), RGB(194, 66, 52) };
        u32 pip_c[4] = { ts->paper_ink, RGB(122, 72, 22), RGB(255, 252, 244), RGB(255, 252, 244) };
        const float cx_t[4] = { 36.2f, 63.8f, 36.2f, 63.8f };
        const float cy_t[4] = { 36.2f, 36.2f, 63.8f, 63.8f };
        for (int i = 0; i < 4; i++) {
            float td = sdf_rrect(x, y, cx_t[i], cy_t[i], 11.4f, 11.4f, 4.8f);
            float tsh = sdf_rrect(x, y - 2.0f, cx_t[i], cy_t[i], 11.4f, 11.4f, 4.8f);
            col = paint_glossy_shape(col, td, tsh, 2.8f, 0.36f, sh,
                                     t_hi[i], t_lo[i], y, cy_t[i] - 11.4f, cy_t[i] + 11.4f);
            /* Minimalist pip count: 1, 2, 3, 4 crisp pips */
            float pd = 1e6f;
            if (i == 0) {
                pd = sdf_circle(x, y, cx_t[i], cy_t[i], 2.7f);
            } else if (i == 1) {
                pd = ic_minf(sdf_circle(x, y, cx_t[i] - 3.6f, cy_t[i], 2.3f),
                             sdf_circle(x, y, cx_t[i] + 3.6f, cy_t[i], 2.3f));
            } else if (i == 2) {
                pd = ic_minf(sdf_circle(x, y, cx_t[i], cy_t[i] - 3.4f, 2.2f),
                             ic_minf(sdf_circle(x, y, cx_t[i] - 3.8f, cy_t[i] + 3.0f, 2.2f),
                                     sdf_circle(x, y, cx_t[i] + 3.8f, cy_t[i] + 3.0f, 2.2f)));
            } else {
                pd = ic_minf(ic_minf(sdf_circle(x, y, cx_t[i] - 3.6f, cy_t[i] - 3.6f, 2.2f),
                                     sdf_circle(x, y, cx_t[i] + 3.6f, cy_t[i] - 3.6f, 2.2f)),
                             ic_minf(sdf_circle(x, y, cx_t[i] - 3.6f, cy_t[i] + 3.6f, 2.2f),
                                     sdf_circle(x, y, cx_t[i] + 3.6f, cy_t[i] + 3.6f, 2.2f)));
            }
            col = ic_over_premul(col, pip_c[i], sdf_cov(pd) * 0.90f);
        }
        break;
    }
    case APP_MINES: {
        /* Etched subtle 3x3 board grid */
        float gm = sdf_cov(sdf_rrect(x, y, 50.0f, 50.0f, 35.0f, 35.0f, 8.0f));
        for (int g = 0; g < 2; g++) {
            float pos = (g == 0) ? 38.0f : 62.0f;
            float l = ic_minf(ic_absf(x - pos), ic_absf(y - pos));
            col = ic_over_premul(col, 0xFFFFFFU, ic_smoothstep(0.7f, 0.1f, l) * gm * 0.10f);
        }
        /* 8 radial naval mine contact horns */
        float sp = 1e6f, sp_sh = 1e6f;
        for (int i = 0; i < 8; i++) {
            float a = (float)i * (6.28318531f / 8.0f);
            float ex = 50.0f + ic_cosf(a) * 28.0f;
            float ey = 50.0f + ic_sinf(a) * 28.0f;
            float hr = (i % 2 == 0) ? 2.6f : 2.1f;
            float cap_r = (i % 2 == 0) ? 3.5f : 2.9f;
            sp = ic_minf(sp, sdf_capsule(x, y, 50.0f, 50.0f, ex, ey, hr));
            sp = ic_minf(sp, sdf_circle(x, y, ex, ey, cap_r));
            sp_sh = ic_minf(sp_sh, sdf_capsule(x, y - 2.6f, 50.0f, 50.0f, ex, ey, hr));
            sp_sh = ic_minf(sp_sh, sdf_circle(x, y - 2.6f, ex, ey, cap_r));
        }
        u32 sp_hi = RGB(196, 206, 202), sp_lo = RGB(102, 112, 108);
        col = paint_glossy_shape(col, sp, sp_sh, 3.6f, 0.44f, RGB(0, 0, 0), sp_hi, sp_lo, y, 22.0f, 78.0f);
        /* 3D metallic core sphere */
        float orb = sdf_circle(x, y, 50.0f, 50.0f, 18.8f);
        float oc = sdf_cov(orb);
        if (oc > 0.004f) {
            float dx = (x - 43.0f) / 22.0f, dy = (y - 42.0f) / 22.0f;
            float lit = ic_clamp01(1.0f - ic_sqrtf(dx * dx + dy * dy));
            u32 scol = ic_lerp_rgb(RGB(18, 22, 24), RGB(114, 126, 122), lit * lit);
            col = ic_over_premul(col, scol, oc);
            /* Specular studio glint */
            float gl = sdf_circle(x, y, 42.5f, 41.5f, 4.0f);
            col = ic_over_premul(col, 0xFFFFFFU, sdf_cov(gl) * oc * 0.42f);
            /* Glowing coral danger core indicator */
            float ch_r = sdf_circle(x, y, 50.0f, 50.0f, 8.8f);
            col = ic_over_premul(col, ts->mat[MAT_CORAL].glow, ic_smoothstep(8.8f, 1.0f, ch_r + 8.8f) * 0.36f);
            float core = sdf_circle(x, y, 50.0f, 50.0f, 4.4f);
            col = ic_over_premul(col, ts->mat[MAT_CORAL].glow, sdf_cov(core));
            float core_hi = sdf_circle(x, y, 49.0f, 49.0f, 1.5f);
            col = ic_over_premul(col, 0xFFFFFFU, sdf_cov(core_hi) * 0.72f);
        }
        break;
    }
    case APP_SNAKE: {
        /* Smooth continuous tubular S-curve snake using clean tapered capsules */
        float b1 = sdf_capsule(x, y, 22.0f, 67.5f, 34.0f, 67.5f, 4.8f);
        float b2 = sdf_capsule(x, y, 34.0f, 67.5f, 45.5f, 67.5f, 5.6f);
        float b3 = sdf_capsule(x, y, 45.5f, 67.5f, 49.5f, 51.0f, 5.8f);
        float b4 = sdf_capsule(x, y, 49.5f, 51.0f, 53.5f, 34.5f, 6.0f);
        float b5 = sdf_capsule(x, y, 53.5f, 34.5f, 62.5f, 34.5f, 6.6f);
        float body = ic_smin(ic_smin(ic_minf(b1, b2), b3, 4.2f), ic_smin(b4, b5, 3.6f), 3.6f);
        float bsh = ic_smin(
            ic_smin(ic_minf(sdf_capsule(x, y - 2.8f, 22.0f, 67.5f, 34.0f, 67.5f, 4.8f),
                            sdf_capsule(x, y - 2.8f, 34.0f, 67.5f, 45.5f, 67.5f, 5.6f)),
                    sdf_capsule(x, y - 2.8f, 45.5f, 67.5f, 49.5f, 51.0f, 5.8f), 4.2f),
            ic_smin(sdf_capsule(x, y - 2.8f, 49.5f, 51.0f, 53.5f, 34.5f, 6.0f),
                    sdf_capsule(x, y - 2.8f, 53.5f, 34.5f, 62.5f, 34.5f, 6.6f), 3.6f), 3.6f);
        u32 sh_top = ic_lerp_rgb(ts->accent, 0xFFFFFFU, 0.28f);
        u32 sh_bot = ic_lerp_rgb(m->glow, m->mid, 0.40f);
        col = paint_glossy_shape(col, body, bsh, 4.0f, 0.40f, sh, sh_top, sh_bot, y, 27.0f, 75.0f);
        /* Tiny subtle forked tongue peeking toward the apple */
        float tng = ic_minf(sdf_capsule(x, y, 68.5f, 34.5f, 71.5f, 34.5f, 0.7f),
                            ic_minf(sdf_capsule(x, y, 71.5f, 34.5f, 73.2f, 33.2f, 0.55f),
                                    sdf_capsule(x, y, 71.5f, 34.5f, 73.2f, 35.8f, 0.55f)));
        col = ic_over_premul(col, RGB(246, 108, 92), sdf_cov(tng));
        /* Crisp tiny eyes on head */
        float e1 = sdf_circle(x, y, 64.0f, 31.6f, 1.85f);
        float e2 = sdf_circle(x, y, 64.0f, 37.2f, 1.85f);
        col = ic_over_premul(col, RGB(255, 255, 255), sdf_cov(ic_minf(e1, e2)));
        col = ic_over_premul(col, RGB(22, 30, 18), sdf_cov(ic_minf(sdf_circle(x, y, 64.6f, 31.6f, 0.95f),
                                                                    sdf_circle(x, y, 64.6f, 37.2f, 0.95f))));
        /* Glossy coral apple target + mini leaf */
        float ap = sdf_circle(x, y, 79.0f, 34.0f, 7.2f);
        float ap_sh = sdf_circle(x, y - 2.4f, 79.0f, 34.0f, 7.2f);
        col = paint_glossy_shape(col, ap, ap_sh, 3.0f, 0.40f, sh,
                                 RGB(255, 134, 110), RGB(204, 58, 48), y, 26.8f, 41.2f);
        col = ic_over_premul(col, 0xFFFFFFU, sdf_cov(sdf_circle(x, y, 76.6f, 31.4f, 1.9f)) * 0.72f);
        float lf = sdf_capsule(x, y, 79.0f, 26.8f, 82.5f, 22.8f, 1.5f);
        col = ic_over_premul(col, RGB(184, 240, 122), sdf_cov(lf));
        break;
    }
    case APP_CRASHLAB: {
        /* Clean regal faceted heraldic shield (no waist flare!) */
        float lx_s = ic_absf(x - 50.0f);
        float t_s = ic_clamp01((y - 23.0f) / 57.0f);
        /* Width profile: crisp rounded shoulders curving cleanly down to bottom point */
        float w_prof = (t_s < 0.46f) ? 26.5f : 26.5f * (1.0f - ((t_s - 0.46f) / 0.54f) * ((t_s - 0.46f) / 0.54f));
        float sh_top = 22.0f + (lx_s / 26.5f) * 3.8f;
        float shield = ic_maxf(ic_maxf(lx_s - w_prof, sh_top - y), y - 80.5f) - 1.2f;
        /* Slightly round top-left/right corners */
        float t_sh = ic_clamp01(((y - 3.0f) - 23.0f) / 57.0f);
        float w_sh = (t_sh < 0.46f) ? 26.5f : 26.5f * (1.0f - ((t_sh - 0.46f) / 0.54f) * ((t_sh - 0.46f) / 0.54f));
        float sh_d = ic_maxf(ic_maxf(lx_s - w_sh, sh_top - (y - 3.0f)), (y - 3.0f) - 80.5f) - 1.2f;
        col = ic_over_premul(col, sh, sdf_shadow_a(sh_d, 4.6f, 0.44f));
        float scov = sdf_cov(shield);
        if (scov > 0.004f) {
            float vt = ic_clamp01((y - 22.0f) / 59.0f);
            u32 left_c  = ic_lerp_rgb(ts->mat[MAT_SIGNATURE].glow, ts->mat[MAT_SIGNATURE].mid, vt);
            u32 right_c = ic_lerp_rgb(ts->mat[MAT_SIGNATURE].mid,  ts->mat[MAT_SIGNATURE].br,  vt);
            if (ts->is_light) {
                left_c  = ic_lerp_rgb(ts->mat[MAT_SIGNATURE].tl, ts->mat[MAT_SIGNATURE].mid, vt);
                right_c = ic_lerp_rgb(ts->mat[MAT_SIGNATURE].mid, ts->mat[MAT_SIGNATURE].br, vt);
            }
            u32 fc = (x < 50.0f) ? left_c : right_c;
            float seam = ic_smoothstep(1.2f, 0.0f, ic_absf(x - 50.0f));
            if (x < 50.0f) fc = ic_lerp_rgb(fc, 0xFFFFFFU, seam * 0.14f);
            if (shield > -2.4f) fc = ic_lerp_rgb(fc, 0xFFFFFFU, ic_smoothstep(-2.4f, -0.4f, shield) * 0.36f);
            col = ic_over_premul(col, fc, scov);
        }
        /* Bold crisp isolation checkmark */
        float ck = ic_minf(sdf_capsule(x, y, 37.0f, 49.0f, 46.2f, 59.0f, 3.8f),
                           sdf_capsule(x, y, 46.2f, 59.0f, 64.0f, 39.5f, 3.8f));
        float ck_sh = ic_minf(sdf_capsule(x, y - 2.0f, 37.0f, 49.0f, 46.2f, 59.0f, 3.8f),
                              sdf_capsule(x, y - 2.0f, 46.2f, 59.0f, 64.0f, 39.5f, 3.8f));
        col = paint_glossy_shape(col, ck, ck_sh, 2.6f, 0.34f, RGB(0, 0, 0),
                                 RGB(255, 255, 252), RGB(224, 240, 214), y, 36.0f, 64.0f);
        break;
    }
    case APP_BENCH3D: {
        /* Luminous isometric crystal cube */
        const float rx = 28.0f, ry = 15.6f, hh = 15.6f;
        const float top_x = 50.0f, top_y = 50.0f - hh * 2.0f;
        const float mid_x = 50.0f, mid_y = 50.0f;
        const float bot_x = 50.0f, bot_y = 50.0f + hh * 2.0f;
        const float l0x = 50.0f - rx, l0y = 50.0f - ry;
        const float l1x = 50.0f - rx, l1y = 50.0f + ry;
        const float r0x = 50.0f + rx, r0y = 50.0f - ry;
        const float r1x = 50.0f + rx, r1y = 50.0f + ry;

        /* Soft ground contact halo beneath bottom vertex */
        float fx_g = (x - 50.0f) / 30.0f, fy_g = (y - 79.0f) / 10.0f;
        float halo = ic_maxf(0.0f, 1.0f - ic_sqrtf(fx_g * fx_g + fy_g * fy_g));
        col = ic_over_premul(col, ts->accent, halo * halo * 0.36f);

        /* Soft silhouette drop shadow */
        float sh_d = ic_minf(ic_minf(sdf_tri(x, y - 3.0f, top_x, top_y, r0x, r0y, mid_x, mid_y),
                                     sdf_tri(x, y - 3.0f, top_x, top_y, mid_x, mid_y, l0x, l0y)),
                             ic_minf(sdf_tri(x, y - 3.0f, l0x, l0y, mid_x, mid_y, l1x, l1y),
                                     sdf_tri(x, y - 3.0f, mid_x, mid_y, r0x, r0y, r1x, r1y)));
        sh_d = ic_minf(sh_d, ic_minf(sdf_tri(x, y - 3.0f, l1x, l1y, mid_x, mid_y, bot_x, bot_y),
                                     sdf_tri(x, y - 3.0f, mid_x, mid_y, r1x, r1y, bot_x, bot_y)));
        col = ic_over_premul(col, sh, sdf_shadow_a(sh_d, 4.4f, 0.44f));

        /* Top luminous face */
        float f_top = ic_minf(sdf_tri(x, y, top_x, top_y, r0x, r0y, mid_x, mid_y),
                              sdf_tri(x, y, top_x, top_y, mid_x, mid_y, l0x, l0y));
        col = ic_over_premul(col, ic_lerp_rgb(ic_lerp_rgb(ts->accent, 0xFFFFFFU, 0.38f), ts->accent,
                                              ic_clamp01((y - top_y) / (mid_y - top_y))), sdf_cov(f_top));
        /* Left cool teal face */
        float f_left = ic_minf(sdf_tri(x, y, l0x, l0y, mid_x, mid_y, bot_x, bot_y),
                               sdf_tri(x, y, l0x, l0y, bot_x, bot_y, l1x, l1y));
        col = ic_over_premul(col, ic_lerp_rgb(ts->mat[MAT_TEAL].glow, ts->mat[MAT_OCEAN].mid,
                                              ic_clamp01((y - l0y) / (bot_y - l0y))), sdf_cov(f_left));
        /* Right warm gold face */
        float f_right = ic_minf(sdf_tri(x, y, mid_x, mid_y, r0x, r0y, r1x, r1y),
                                sdf_tri(x, y, mid_x, mid_y, r1x, r1y, bot_x, bot_y));
        col = ic_over_premul(col, ic_lerp_rgb(ts->mat[MAT_AMBER].glow, ts->mat[MAT_CORAL].mid,
                                              ic_clamp01((y - r0y) / (bot_y - r0y))), sdf_cov(f_right));

        /* Crisp AA inner & outer bevel ridge highlights */
        float e_l = sdf_capsule(x, y, mid_x, mid_y, l0x, l0y, 0.85f);
        float e_r = sdf_capsule(x, y, mid_x, mid_y, r0x, r0y, 0.85f);
        float e_d = sdf_capsule(x, y, mid_x, mid_y, bot_x, bot_y, 0.85f);
        col = ic_over_premul(col, 0xFFFFFFU, sdf_cov(ic_minf(e_l, ic_minf(e_r, e_d))) * 0.72f);
        float eo = ic_minf(sdf_capsule(x, y, top_x, top_y, l0x, l0y, 0.7f),
                           sdf_capsule(x, y, top_x, top_y, r0x, r0y, 0.7f));
        col = ic_over_premul(col, 0xFFFFFFU, sdf_cov(eo) * 0.50f);
        /* Luminous front vertex specular spark */
        float sp = sdf_circle(x, y, mid_x, mid_y, 4.4f);
        col = ic_over_premul(col, 0xFFFFFFU, ic_smoothstep(4.4f, 0.4f, sp + 4.4f) * 0.68f);
        break;
    }
    default:
        break;
    }

    return col;
}

/* ---- Master Buffer Renderer & Lazy Per-Slot Cache ---- */

static u32 s_icon_cache[ICON_SLOT_COUNT][OLIVE_ICON_MASTER_SZ * OLIVE_ICON_MASTER_SZ];
static int s_cached_theme[ICON_SLOT_COUNT];
static u32 s_cached_day = 0;
static u32 s_cur_day = 25U;
static bool s_cache_inited = false;

void olive_icon_cache_invalidate(void) {
    for (int i = 0; i < ICON_SLOT_COUNT; i++) s_cached_theme[i] = -1;
    s_cache_inited = true;
}

void olive_icon_set_day(u32 day_of_month) {
    if (day_of_month < 1U || day_of_month > 31U) return;
    if (day_of_month != s_cur_day) {
        s_cur_day = day_of_month;
        if (APP_CALENDAR < ICON_SLOT_COUNT) s_cached_theme[APP_CALENDAR] = -1;
    }
}

void olive_icon_render_master(u32 *out_premul_argb, int slot, ThemeId theme_id, u32 day_of_month) {
    if (!out_premul_argb) return;
    int tid = (int)theme_id;
    if (tid < 0 || tid >= THEME_COUNT) tid = 0;
    const ThemeIconSet *ts = &g_icon_sets[tid];
    const float inv_sz = 100.0f / (float)OLIVE_ICON_MASTER_SZ;

    for (int py = 0; py < OLIVE_ICON_MASTER_SZ; py++) {
        float y = ((float)py + 0.5f) * inv_sz;
        u32 *row = out_premul_argb + (usize)py * OLIVE_ICON_MASTER_SZ;
        for (int px = 0; px < OLIVE_ICON_MASTER_SZ; px++) {
            float x = ((float)px + 0.5f) * inv_sz;
            float nx = 0.0f, ny = -1.0f;
            float d = sdf_squircle_n(x, y, 50.0f, 50.0f, 47.0f, &nx, &ny);
            float cov = sdf_cov(d);
            if (cov <= 0.002f) {
                row[px] = 0U;
                continue;
            }
            u32 rgb = shade_icon_pixel(ts, slot, day_of_month, x, y, d, nx, ny);
            row[px] = ic_premul(rgb, cov);
        }
    }
}

const u32 *olive_icon_get_master(int slot, ThemeId theme_id) {
    if (slot < 0 || slot >= ICON_SLOT_COUNT) slot = 0;
    if (!s_cache_inited) olive_icon_cache_invalidate();
    int tid = (int)theme_id;
    if (tid < 0 || tid >= THEME_COUNT) tid = 0;
    if (s_cached_theme[slot] != tid || (slot == APP_CALENDAR && s_cached_day != s_cur_day)) {
        olive_icon_render_master(s_icon_cache[slot], slot, (ThemeId)tid, s_cur_day);
        s_cached_theme[slot] = tid;
        if (slot == APP_CALENDAR) s_cached_day = s_cur_day;
    }
    return s_icon_cache[slot];
}
