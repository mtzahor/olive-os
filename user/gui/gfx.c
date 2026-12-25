#include "gui.h"

u32 *g_backbuf = NULL;
u32 *g_wallpaper = NULL;
u32 *g_wallblur = NULL;
u32  g_fb_w = 0;
u32  g_fb_h = 0;
u32  g_fb_stride = 0;
u32  g_fb_format = OLIVE_FB_BGRX;
volatile u32 *g_fb_hw = NULL;

static Rect g_clip = { 0, 0, 0, 0 };

const Theme g_themes[THEME_COUNT] = {
    [THEME_OBSIDIAN] = {
        .name             = "Olive Grove",
        .wp_base          = RGB(7, 11, 10),
        .wp_glow1         = RGB(104, 150, 52),
        .wp_glow2         = RGB(20, 118, 104),
        .wp_glow3         = RGB(176, 140, 58),
        .wp_grid          = ARGB(0, 0, 0, 0),
        .menubar_bg       = ARGB(140, 14, 20, 17),
        .dock_bg          = ARGB(130, 18, 24, 20),
        .border_light     = ARGB(55, 232, 245, 220),
        .border_subtle    = ARGB(28, 210, 228, 198),
        .win_bg           = ARGB(255, 21, 26, 22),
        .win_title_active = ARGB(255, 26, 32, 27),
        .win_title_idle   = ARGB(255, 22, 27, 23),
        .card_bg          = ARGB(255, 28, 34, 29),
        .card_bg_alt      = ARGB(255, 36, 43, 37),
        .term_bg          = ARGB(255, 13, 17, 15),
        .text_primary     = RGB(236, 241, 230),
        .text_secondary   = RGB(166, 179, 156),
        .text_muted       = RGB(108, 121, 100),
        .accent           = RGB(168, 212, 96),
        .accent_soft      = ARGB(44, 168, 212, 96),
        .accent_hover     = RGB(190, 230, 120),
        .accent_text      = RGB(14, 22, 10),
        .danger           = RGB(239, 98, 92),
        .warn             = RGB(240, 186, 78),
        .ok               = RGB(130, 212, 122),
        .info             = RGB(112, 190, 238),
        .wp_top           = RGB(12, 20, 19),
        .wp_glow4         = RGB(70, 178, 120),
        .glass_tint       = ARGB(140, 16, 22, 18),
        .win_border       = ARGB(36, 220, 240, 210),
        .title_top        = ARGB(255, 34, 41, 35),
        .sel_bg           = ARGB(235, 150, 196, 84),
    },
    [THEME_SLATE] = {
        .name             = "Midnight Aurora",
        .wp_base          = RGB(7, 9, 20),
        .wp_glow1         = RGB(72, 88, 222),
        .wp_glow2         = RGB(28, 160, 206),
        .wp_glow3         = RGB(150, 72, 206),
        .wp_grid          = ARGB(0, 0, 0, 0),
        .menubar_bg       = ARGB(140, 14, 18, 34),
        .dock_bg          = ARGB(130, 16, 22, 38),
        .border_light     = ARGB(56, 200, 224, 255),
        .border_subtle    = ARGB(28, 180, 205, 245),
        .win_bg           = ARGB(255, 18, 22, 34),
        .win_title_active = ARGB(255, 23, 28, 43),
        .win_title_idle   = ARGB(255, 19, 23, 35),
        .card_bg          = ARGB(255, 25, 31, 46),
        .card_bg_alt      = ARGB(255, 32, 40, 58),
        .term_bg          = ARGB(255, 11, 14, 24),
        .text_primary     = RGB(232, 238, 248),
        .text_secondary   = RGB(154, 169, 194),
        .text_muted       = RGB(98, 114, 140),
        .accent           = RGB(96, 178, 255),
        .accent_soft      = ARGB(44, 96, 178, 255),
        .accent_hover     = RGB(128, 198, 255),
        .accent_text      = RGB(12, 20, 32),
        .danger           = RGB(242, 98, 108),
        .warn             = RGB(246, 190, 84),
        .ok               = RGB(96, 214, 164),
        .info             = RGB(122, 190, 255),
        .wp_top           = RGB(14, 18, 42),
        .wp_glow4         = RGB(56, 204, 190),
        .glass_tint       = ARGB(140, 14, 18, 34),
        .win_border       = ARGB(38, 200, 220, 255),
        .title_top        = ARGB(255, 31, 37, 56),
        .sel_bg           = ARGB(235, 86, 160, 250),
    },
    [THEME_AMBER] = {
        .name             = "Desert Dusk",
        .wp_base          = RGB(16, 9, 12),
        .wp_glow1         = RGB(232, 112, 52),
        .wp_glow2         = RGB(186, 58, 104),
        .wp_glow3         = RGB(250, 182, 82),
        .wp_grid          = ARGB(0, 0, 0, 0),
        .menubar_bg       = ARGB(140, 30, 18, 20),
        .dock_bg          = ARGB(130, 30, 20, 20),
        .border_light     = ARGB(54, 252, 224, 190),
        .border_subtle    = ARGB(28, 230, 198, 168),
        .win_bg           = ARGB(255, 25, 19, 19),
        .win_title_active = ARGB(255, 32, 24, 23),
        .win_title_idle   = ARGB(255, 26, 20, 19),
        .card_bg          = ARGB(255, 34, 27, 25),
        .card_bg_alt      = ARGB(255, 43, 34, 31),
        .term_bg          = ARGB(255, 17, 12, 12),
        .text_primary     = RGB(246, 236, 224),
        .text_secondary   = RGB(184, 164, 146),
        .text_muted       = RGB(124, 106, 90),
        .accent           = RGB(242, 168, 76),
        .accent_soft      = ARGB(44, 242, 168, 76),
        .accent_hover     = RGB(255, 190, 108),
        .accent_text      = RGB(26, 16, 8),
        .danger           = RGB(238, 96, 86),
        .warn             = RGB(245, 192, 74),
        .ok               = RGB(144, 206, 118),
        .info             = RGB(130, 184, 232),
        .wp_top           = RGB(38, 16, 28),
        .wp_glow4         = RGB(240, 124, 92),
        .glass_tint       = ARGB(140, 30, 18, 20),
        .win_border       = ARGB(36, 255, 225, 200),
        .title_top        = ARGB(255, 42, 32, 30),
        .sel_bg           = ARGB(235, 236, 160, 72),
    },
};

ThemeId g_theme_id = THEME_OBSIDIAN;
const Theme *g_th = &g_themes[THEME_OBSIDIAN];

void g_memset(void *dst, int v, usize n) {
    u8 *p = (u8 *)dst;
    while (n--) *p++ = (u8)v;
}

void g_memcpy(void *dst, const void *src, usize n) {
    u8 *d = (u8 *)dst;
    const u8 *s = (const u8 *)src;
    while (n--) *d++ = *s++;
}

void g_strcpy_lim(char *dst, const char *src, usize cap) {
    if (!cap) return;
    usize i = 0;
    while (src[i] && i + 1 < cap) { dst[i] = src[i]; i++; }
    dst[i] = 0;
}

usize g_fmt_u64(char *buf, usize cap, u64 val) {
    char tmp[24];
    int n = 0;
    if (val == 0) tmp[n++] = '0';
    else while (val > 0) { tmp[n++] = (char)('0' + (val % 10)); val /= 10; }
    usize p = 0;
    while (n > 0 && p + 1 < cap) buf[p++] = tmp[--n];
    if (cap) buf[p] = 0;
    return p;
}

usize g_fmt_i64(char *buf, usize cap, i64 val) {
    if (!cap) return 0;
    if (val < 0) {
        buf[0] = '-';
        return 1 + g_fmt_u64(buf + 1, cap - 1, (u64)(-val));
    }
    return g_fmt_u64(buf, cap, (u64)val);
}

usize g_fmt_hex(char *buf, usize cap, u64 val, int width) {
    static const char h[] = "0123456789abcdef";
    usize p = 0;
    for (int i = width - 1; i >= 0 && p + 1 < cap; i--) {
        buf[p++] = h[(val >> (i * 4)) & 0xF];
    }
    if (cap) buf[p] = 0;
    return p;
}

void g_append(char *buf, usize *pos, usize cap, const char *s) {
    while (*s && *pos + 1 < cap) buf[(*pos)++] = *s++;
    if (cap) buf[*pos] = 0;
}

Rect rect_intersect(Rect a, Rect b) {
    i32 x0 = a.x > b.x ? a.x : b.x;
    i32 y0 = a.y > b.y ? a.y : b.y;
    i32 x1 = (a.x + a.w) < (b.x + b.w) ? (a.x + a.w) : (b.x + b.w);
    i32 y1 = (a.y + a.h) < (b.y + b.h) ? (a.y + a.h) : (b.y + b.h);
    if (x1 <= x0 || y1 <= y0) return (Rect){ 0, 0, 0, 0 };
    return (Rect){ x0, y0, x1 - x0, y1 - y0 };
}

Rect rect_union(Rect a, Rect b) {
    if (a.w <= 0 || a.h <= 0) return b;
    if (b.w <= 0 || b.h <= 0) return a;
    i32 x0 = a.x < b.x ? a.x : b.x;
    i32 y0 = a.y < b.y ? a.y : b.y;
    i32 x1 = (a.x + a.w) > (b.x + b.w) ? (a.x + a.w) : (b.x + b.w);
    i32 y1 = (a.y + a.h) > (b.y + b.h) ? (a.y + a.h) : (b.y + b.h);
    return (Rect){ x0, y0, x1 - x0, y1 - y0 };
}

static inline u32 blend_over(u32 dst, u32 src_rgb, u32 a) {
    if (a == 0) return dst;
    if (a >= 255) return src_rgb | 0xFF000000U;
    u32 ia = 255U - a;
    u32 rb = (((src_rgb & 0x00FF00FFU) * a) + ((dst & 0x00FF00FFU) * ia) + 0x00800080U) >> 8;
    u32 g  = (((src_rgb & 0x0000FF00U) * a) + ((dst & 0x0000FF00U) * ia) + 0x00008000U) >> 8;
    return 0xFF000000U | (rb & 0x00FF00FFU) | (g & 0x0000FF00U);
}

static inline u32 lerp_rgb(u32 a, u32 b, u32 t256) {
    u32 it = 256U - t256;
    u32 rb = (((a & 0x00FF00FFU) * it) + ((b & 0x00FF00FFU) * t256)) >> 8;
    u32 g  = (((a & 0x0000FF00U) * it) + ((b & 0x0000FF00U) * t256)) >> 8;
    return 0xFF000000U | (rb & 0x00FF00FFU) | (g & 0x0000FF00U);
}

static inline float f_sqrt(float x) {
    if (x <= 0.0f) return 0.0f;
    float r;
    __asm__ volatile("sqrtss %1, %0" : "=x"(r) : "x"(x));
    return r;
}

static inline float f_clamp01(float x) {
    return x < 0.0f ? 0.0f : (x > 1.0f ? 1.0f : x);
}

static float f_sin(float x) {
    const float PI = 3.14159265f, TP = 6.28318531f;
    x -= TP * (float)(i32)(x / TP);
    if (x > PI) x -= TP;
    if (x < -PI) x += TP;
    float y = 1.27323954f * x - 0.405284735f * x * (x < 0.0f ? -x : x);
    return 0.225f * (y * (y < 0.0f ? -y : y) - y) + y;
}

static float f_cos(float x) {
    return f_sin(x + 1.57079633f);
}

static float f_atan2(float y, float x) {
    float ax = x < 0.0f ? -x : x;
    float ay = y < 0.0f ? -y : y;
    float mx = ax > ay ? ax : ay;
    float mn = ax > ay ? ay : ax;
    if (mx == 0.0f) return 0.0f;
    float a = mn / mx;
    float s = a * a;
    float r = ((-0.0464964749f * s + 0.15931422f) * s - 0.327622764f) * s * a + a;
    if (ay > ax) r = 1.57079637f - r;
    if (x < 0.0f) r = 3.14159265f - r;
    if (y < 0.0f) r = -r;
    return r;
}

void gfx_init(u32 *backbuf, u32 *wallpaper, u32 *wall_blur, volatile u32 *hw,
              u32 w, u32 h, u32 stride, u32 fmt) {
    g_backbuf = backbuf;
    g_wallpaper = wallpaper;
    g_wallblur = wall_blur;
    g_fb_hw = hw;
    g_fb_w = w;
    g_fb_h = h;
    g_fb_stride = stride;
    g_fb_format = fmt;
    g_clip = (Rect){ 0, 0, (i32)w, (i32)h };
}

void gfx_set_clip(Rect r) {
    Rect full = { 0, 0, (i32)g_fb_w, (i32)g_fb_h };
    g_clip = rect_intersect(r, full);
}

void gfx_reset_clip(void) {
    g_clip = (Rect){ 0, 0, (i32)g_fb_w, (i32)g_fb_h };
}

Rect gfx_get_clip(void) {
    return g_clip;
}

/* ---------- Wallpaper + Precomputed Separable Box Blur ---------- */

static float s_rib1[4096];
static float s_rib2[4096];
static u32   s_tmp[4096];

static void gfx_build_blur(void) {
    if (!g_wallblur || g_fb_w == 0 || g_fb_h == 0) return;
    if (g_fb_w > 4096 || g_fb_h > 4096) return;

    usize total = (usize)g_fb_w * (usize)g_fb_h;
    g_memcpy(g_wallblur, g_wallpaper, total * 4);

    const i32 rad = 22;
    const u32 win = (u32)(rad * 2 + 1);
    const i32 w = (i32)g_fb_w;
    const i32 h = (i32)g_fb_h;

    for (int pass = 0; pass < 3; pass++) {
        /* Horizontal pass */
        for (i32 y = 0; y < h; y++) {
            u32 *row = g_wallblur + (usize)y * (usize)w;
            u32 sr = 0, sg = 0, sb = 0;
            for (i32 k = -rad; k <= rad; k++) {
                i32 sx = k < 0 ? 0 : (k >= w ? w - 1 : k);
                u32 p = row[sx];
                sr += (p >> 16) & 0xFFU;
                sg += (p >> 8) & 0xFFU;
                sb += p & 0xFFU;
            }
            for (i32 x = 0; x < w; x++) {
                s_tmp[x] = 0xFF000000U | ((sr / win) << 16) | ((sg / win) << 8) | (sb / win);
                i32 lx = x - rad;
                i32 rx = x + rad + 1;
                if (lx < 0) lx = 0;
                if (rx >= w) rx = w - 1;
                u32 pl = row[lx];
                u32 pr = row[rx];
                sr += ((pr >> 16) & 0xFFU) - ((pl >> 16) & 0xFFU);
                sg += ((pr >> 8) & 0xFFU) - ((pl >> 8) & 0xFFU);
                sb += (pr & 0xFFU) - (pl & 0xFFU);
            }
            g_memcpy(row, s_tmp, (usize)w * 4);
        }

        /* Vertical pass */
        for (i32 x = 0; x < w; x++) {
            u32 sr = 0, sg = 0, sb = 0;
            for (i32 k = -rad; k <= rad; k++) {
                i32 sy = k < 0 ? 0 : (k >= h ? h - 1 : k);
                u32 p = g_wallblur[(usize)sy * (usize)w + x];
                sr += (p >> 16) & 0xFFU;
                sg += (p >> 8) & 0xFFU;
                sb += p & 0xFFU;
            }
            for (i32 y = 0; y < h; y++) {
                s_tmp[y] = 0xFF000000U | ((sr / win) << 16) | ((sg / win) << 8) | (sb / win);
                i32 ty = y - rad;
                i32 by = y + rad + 1;
                if (ty < 0) ty = 0;
                if (by >= h) by = h - 1;
                u32 pt = g_wallblur[(usize)ty * (usize)w + x];
                u32 pb = g_wallblur[(usize)by * (usize)w + x];
                sr += ((pb >> 16) & 0xFFU) - ((pt >> 16) & 0xFFU);
                sg += ((pb >> 8) & 0xFFU) - ((pt >> 8) & 0xFFU);
                sb += (pb & 0xFFU) - (pt & 0xFFU);
            }
            for (i32 y = 0; y < h; y++) {
                g_wallblur[(usize)y * (usize)w + x] = s_tmp[y];
            }
        }
    }
}

void gfx_build_wallpaper(const Theme *th) {
    float fw = (float)g_fb_w;
    float fh = (float)g_fb_h;
    const float PI = 3.14159265f;
    const float TP = 6.28318531f;

    /* Soft atmospheric radial glows */
    float g1x = fw * 0.22f, g1y = fh * 0.28f, g1r = fw * 0.62f;
    float g2x = fw * 0.80f, g2y = fh * 0.72f, g2r = fw * 0.58f;
    float g3x = fw * 0.74f, g3y = fh * 0.16f, g3r = fw * 0.46f;
    float inv1 = 1.0f / (g1r * g1r);
    float inv2 = 1.0f / (g2r * g2r);
    float inv3 = 1.0f / (g3r * g3r);

    u32 t_r = (th->wp_top >> 16) & 0xFFU, t_g = (th->wp_top >> 8) & 0xFFU, t_b = th->wp_top & 0xFFU;
    u32 b_r = (th->wp_base >> 16) & 0xFFU, b_g = (th->wp_base >> 8) & 0xFFU, b_b = th->wp_base & 0xFFU;
    u32 c1_r = (th->wp_glow1 >> 16) & 0xFFU, c1_g = (th->wp_glow1 >> 8) & 0xFFU, c1_b = th->wp_glow1 & 0xFFU;
    u32 c2_r = (th->wp_glow2 >> 16) & 0xFFU, c2_g = (th->wp_glow2 >> 8) & 0xFFU, c2_b = th->wp_glow2 & 0xFFU;
    u32 c3_r = (th->wp_glow3 >> 16) & 0xFFU, c3_g = (th->wp_glow3 >> 8) & 0xFFU, c3_b = th->wp_glow3 & 0xFFU;
    u32 c4_r = (th->wp_glow4 >> 16) & 0xFFU, c4_g = (th->wp_glow4 >> 8) & 0xFFU, c4_b = th->wp_glow4 & 0xFFU;

    bool use_ribbons = (g_fb_w <= 4096);
    if (use_ribbons) {
        for (u32 x = 0; x < g_fb_w; x++) {
            float fx = (float)x / fw;
            s_rib1[x] = fh * (0.62f + 0.07f * f_sin(fx * TP * 1.3f + 0.8f) +
                              0.03f * f_sin(fx * TP * 3.1f + 2.0f));
            s_rib2[x] = fh * (0.74f + 0.06f * f_sin(fx * TP * 0.9f + 2.4f) +
                              0.025f * f_sin(fx * TP * 2.3f));
        }
    }

    float inv_rw = 1.0f / (fh * 0.11f);
    float inv_rk = 1.0f / (fh * 0.010f);
    u32 star_ymax = (u32)(fh * 0.55f);

    for (u32 y = 0; y < g_fb_h; y++) {
        float fy = (float)y;
        float ty = fy / fh;
        float br = (float)t_r + ((float)b_r - (float)t_r) * ty;
        float bg = (float)t_g + ((float)b_g - (float)t_g) * ty;
        float bb = (float)t_b + ((float)b_b - (float)t_b) * ty;

        float dy1 = fy - g1y, dy2 = fy - g2y, dy3 = fy - g3y;
        float dy1_2 = dy1 * dy1, dy2_2 = dy2 * dy2, dy3_2 = dy3 * dy3;
        float vy = (fy / fh) * 2.0f - 1.0f;
        float vy2 = vy * vy;

        u32 *row = g_wallpaper + (usize)y * g_fb_w;
        for (u32 x = 0; x < g_fb_w; x++) {
            float fx = (float)x;
            float u = fx / fw;

            /* 3 soft cubic-falloff radial glows */
            float dx1 = fx - g1x, dx2 = fx - g2x, dx3 = fx - g3x;
            float w1 = 1.0f - (dx1 * dx1 + dy1_2) * inv1;
            float w2 = 1.0f - (dx2 * dx2 + dy2_2) * inv2;
            float w3 = 1.0f - (dx3 * dx3 + dy3_2) * inv3;
            w1 = w1 > 0.0f ? w1 * w1 * w1 * 0.55f : 0.0f;
            w2 = w2 > 0.0f ? w2 * w2 * w2 * 0.45f : 0.0f;
            w3 = w3 > 0.0f ? w3 * w3 * w3 * 0.35f : 0.0f;

            float r = br + (float)c1_r * w1 + (float)c2_r * w2 + (float)c3_r * w3;
            float g = bg + (float)c1_g * w1 + (float)c2_g * w2 + (float)c3_g * w3;
            float b = bb + (float)c1_b * w1 + (float)c2_b * w2 + (float)c3_b * w3;

            /* 2 sweeping aurora ribbons */
            if (use_ribbons) {
                float sinfade = 0.35f + 0.65f * f_sin(PI * u);

                float d1 = fy - s_rib1[x];
                if (d1 < 0.0f) d1 = -d1;
                float a1 = 1.0f - d1 * inv_rw;
                float k1 = 1.0f - d1 * inv_rk;
                float e1 = (a1 > 0.0f ? a1 * a1 * 0.70f : 0.0f) +
                           (k1 > 0.0f ? k1 * k1 * 0.45f : 0.0f);
                if (e1 > 0.0f) {
                    e1 *= sinfade;
                    float rc1 = (float)c1_r + ((float)c4_r - (float)c1_r) * u;
                    float gc1 = (float)c1_g + ((float)c4_g - (float)c1_g) * u;
                    float bc1 = (float)c1_b + ((float)c4_b - (float)c1_b) * u;
                    r += rc1 * e1;
                    g += gc1 * e1;
                    b += bc1 * e1;
                }

                float d2 = fy - s_rib2[x];
                if (d2 < 0.0f) d2 = -d2;
                float a2 = 1.0f - d2 * inv_rw;
                float k2 = 1.0f - d2 * inv_rk;
                float e2 = (a2 > 0.0f ? a2 * a2 * 0.70f : 0.0f) +
                           (k2 > 0.0f ? k2 * k2 * 0.45f : 0.0f);
                if (e2 > 0.0f) {
                    e2 *= sinfade;
                    float rc2 = (float)c2_r + ((float)c3_r - (float)c2_r) * u;
                    float gc2 = (float)c2_g + ((float)c3_g - (float)c2_g) * u;
                    float bc2 = (float)c2_b + ((float)c3_b - (float)c2_b) * u;
                    r += rc2 * e2;
                    g += gc2 * e2;
                    b += bc2 * e2;
                }
            }

            /* Radial vignette */
            float vx = u * 2.0f - 1.0f;
            float vig = 1.0f - 0.38f * (vx * vx + vy2) * 0.5f;
            if (vig < 0.60f) vig = 0.60f;
            r *= vig;
            g *= vig;
            b *= vig;

            /* Subtle film grain (eliminates 8-bit gradient banding) */
            u32 hsh = (x * 73856093U) ^ (y * 19349663U);
            i32 grain = (i32)((hsh >> 8) & 3U) - 1;
            i32 ri = (i32)r + grain;
            i32 gi = (i32)g + grain;
            i32 bi = (i32)b + grain;
            if (ri < 0) ri = 0;
            else if (ri > 255) ri = 255;
            if (gi < 0) gi = 0;
            else if (gi > 255) gi = 255;
            if (bi < 0) bi = 0;
            else if (bi > 255) bi = 255;
            u32 px = RGB(ri, gi, bi);

            /* Sparse stars in upper 55% of sky */
            if (y < star_ymax && (hsh % 2600U) == 0U) {
                u32 sa = 40U + ((hsh >> 12) % 71U);
                px = blend_over(px, 0x00FFFFFFU, sa);
            }
            row[x] = px;
        }
    }

    gfx_build_blur();
}

void gfx_blit_wallpaper(Rect r) {
    Rect c = rect_intersect(r, (Rect){ 0, 0, (i32)g_fb_w, (i32)g_fb_h });
    if (c.w <= 0 || c.h <= 0) return;
    for (i32 y = c.y; y < c.y + c.h; y++) {
        u32 *dst = g_backbuf + (usize)y * g_fb_w + c.x;
        const u32 *src = g_wallpaper + (usize)y * g_fb_w + c.x;
        g_memcpy(dst, src, (usize)c.w * 4);
    }
}

void gfx_present(Rect dirty) {
    Rect c = rect_intersect(dirty, (Rect){ 0, 0, (i32)g_fb_w, (i32)g_fb_h });
    if (c.w <= 0 || c.h <= 0) return;
    if (g_fb_format == OLIVE_FB_BGRX) {
        for (i32 y = c.y; y < c.y + c.h; y++) {
            volatile u32 *dst = g_fb_hw + (usize)y * g_fb_stride + c.x;
            const u32 *src = g_backbuf + (usize)y * g_fb_w + c.x;
            for (i32 i = 0; i < c.w; i++) dst[i] = src[i];
        }
    } else {
        for (i32 y = c.y; y < c.y + c.h; y++) {
            volatile u32 *dst = g_fb_hw + (usize)y * g_fb_stride + c.x;
            const u32 *src = g_backbuf + (usize)y * g_fb_w + c.x;
            for (i32 i = 0; i < c.w; i++) {
                u32 p = src[i];
                dst[i] = (p & 0xFF00FF00U) | ((p & 0x00FF0000U) >> 16) | ((p & 0x000000FFU) << 16);
            }
        }
    }
}

void gfx_blend_px(i32 x, i32 y, u32 col, u8 alpha) {
    if (x < g_clip.x || y < g_clip.y || x >= g_clip.x + g_clip.w || y >= g_clip.y + g_clip.h) return;
    u32 *p = &g_backbuf[(usize)y * g_fb_w + x];
    *p = blend_over(*p, col, alpha);
}

void gfx_fill_rect(i32 x, i32 y, i32 w, i32 h, u32 argb) {
    Rect c = rect_intersect((Rect){ x, y, w, h }, g_clip);
    if (c.w <= 0 || c.h <= 0) return;
    u32 a = (argb >> 24) & 0xFFU;
    if (a == 0) return;
    if (a == 255) {
        u32 solid = argb | 0xFF000000U;
        for (i32 py = c.y; py < c.y + c.h; py++) {
            u32 *row = g_backbuf + (usize)py * g_fb_w + c.x;
            for (i32 i = 0; i < c.w; i++) row[i] = solid;
        }
    } else {
        for (i32 py = c.y; py < c.y + c.h; py++) {
            u32 *row = g_backbuf + (usize)py * g_fb_w + c.x;
            for (i32 i = 0; i < c.w; i++) row[i] = blend_over(row[i], argb, a);
        }
    }
}

void gfx_hline(i32 x, i32 y, i32 w, u32 argb) { gfx_fill_rect(x, y, w, 1, argb); }
void gfx_vline(i32 x, i32 y, i32 h, u32 argb) { gfx_fill_rect(x, y, 1, h, argb); }

/* Exact SDF rounded-box distance (negative inside) */
static inline float sdf_rrect(float px, float py, float cx, float cy, float hw, float hh, float r) {
    float qx = (px > cx ? px - cx : cx - px) - (hw - r);
    float qy = (py > cy ? py - cy : cy - py) - (hh - r);
    float ox = qx > 0.0f ? qx : 0.0f;
    float oy = qy > 0.0f ? qy : 0.0f;
    float inside = (qx > qy ? qx : qy);
    if (inside > 0.0f) inside = 0.0f;
    return f_sqrt(ox * ox + oy * oy) + inside - r;
}

void gfx_fill_rrect(i32 x, i32 y, i32 w, i32 h, i32 r, u32 argb) {
    if (w <= 0 || h <= 0) return;
    u32 base_a = (argb >> 24) & 0xFFU;
    if (base_a == 0) return;
    if (r <= 0) { gfx_fill_rect(x, y, w, h, argb); return; }
    i32 max_r = (w < h ? w : h) / 2;
    if (r > max_r) r = max_r;

    Rect c = rect_intersect((Rect){ x, y, w, h }, g_clip);
    if (c.w <= 0 || c.h <= 0) return;

    i32 inner_y0 = y + r;
    i32 inner_y1 = y + h - r;
    if (inner_y1 > inner_y0) {
        gfx_fill_rect(x, inner_y0, w, inner_y1 - inner_y0, argb);
    }

    float cx = (float)x + (float)w * 0.5f;
    float cy = (float)y + (float)h * 0.5f;
    float hw = (float)w * 0.5f;
    float hh = (float)h * 0.5f;
    float fr = (float)r;

    for (i32 py = c.y; py < c.y + c.h; py++) {
        if (py >= inner_y0 && py < inner_y1) continue;
        float fy = (float)py + 0.5f;
        u32 *row = g_backbuf + (usize)py * g_fb_w;
        i32 mid_x0 = x + r;
        i32 mid_x1 = x + w - r;
        if (mid_x0 < c.x) mid_x0 = c.x;
        if (mid_x1 > c.x + c.w) mid_x1 = c.x + c.w;
        for (i32 px = mid_x0; px < mid_x1; px++) {
            row[px] = (base_a == 255) ? (argb | 0xFF000000U) : blend_over(row[px], argb, base_a);
        }
        i32 lx1 = (x + r) < (c.x + c.w) ? (x + r) : (c.x + c.w);
        for (i32 px = c.x; px < lx1; px++) {
            float d = sdf_rrect((float)px + 0.5f, fy, cx, cy, hw, hh, fr);
            float cov = f_clamp01(0.5f - d);
            u32 a = (u32)((float)base_a * cov);
            if (a) row[px] = blend_over(row[px], argb, a);
        }
        i32 rx0 = (x + w - r) > c.x ? (x + w - r) : c.x;
        for (i32 px = rx0; px < c.x + c.w; px++) {
            float d = sdf_rrect((float)px + 0.5f, fy, cx, cy, hw, hh, fr);
            float cov = f_clamp01(0.5f - d);
            u32 a = (u32)((float)base_a * cov);
            if (a) row[px] = blend_over(row[px], argb, a);
        }
    }
}

void gfx_fill_rrect_bottom(i32 x, i32 y, i32 w, i32 h, i32 r, u32 argb) {
    if (w <= 0 || h <= 0) return;
    if (r <= 0 || h <= r) { gfx_fill_rrect(x, y, w, h, r, argb); return; }
    gfx_fill_rect(x, y, w, h - r, argb);
    Rect prev = g_clip;
    Rect bot_clip = rect_intersect((Rect){ x, y + h - r, w, r }, prev);
    gfx_set_clip(bot_clip);
    gfx_fill_rrect(x, y + h - 2 * r, w, 2 * r, r, argb);
    gfx_set_clip(prev);
}

void gfx_fill_rrect_vgrad(i32 x, i32 y, i32 w, i32 h, i32 r, u32 top_argb, u32 bot_argb) {
    if (w <= 0 || h <= 0) return;
    i32 max_r = (w < h ? w : h) / 2;
    if (r > max_r) r = max_r;
    Rect c = rect_intersect((Rect){ x, y, w, h }, g_clip);
    if (c.w <= 0 || c.h <= 0) return;

    float cx = (float)x + (float)w * 0.5f;
    float cy = (float)y + (float)h * 0.5f;
    float hw = (float)w * 0.5f;
    float hh = (float)h * 0.5f;
    float fr = (float)r;
    u32 ta = (top_argb >> 24) & 0xFFU;
    u32 ba = (bot_argb >> 24) & 0xFFU;

    for (i32 py = c.y; py < c.y + c.h; py++) {
        u32 t = (h > 1) ? (u32)(((py - y) * 256) / (h - 1)) : 0;
        u32 col = lerp_rgb(top_argb, bot_argb, t);
        u32 base_a = ((ta * (256U - t)) + (ba * t)) >> 8;
        if (base_a == 0) continue;
        float fy = (float)py + 0.5f;
        u32 *row = g_backbuf + (usize)py * g_fb_w;
        bool in_corner_y = (py < y + r || py >= y + h - r);
        for (i32 px = c.x; px < c.x + c.w; px++) {
            if (!in_corner_y || (px >= x + r && px < x + w - r)) {
                row[px] = (base_a == 255) ? col : blend_over(row[px], col, base_a);
            } else {
                float d = sdf_rrect((float)px + 0.5f, fy, cx, cy, hw, hh, fr);
                float cov = f_clamp01(0.5f - d);
                u32 a = (u32)((float)base_a * cov);
                if (a) row[px] = blend_over(row[px], col, a);
            }
        }
    }
}

void gfx_stroke_rrect(i32 x, i32 y, i32 w, i32 h, i32 r, u32 argb) {
    if (w <= 1 || h <= 1) return;
    u32 base_a = (argb >> 24) & 0xFFU;
    if (base_a == 0) return;
    i32 max_r = (w < h ? w : h) / 2;
    if (r > max_r) r = max_r;
    Rect c = rect_intersect((Rect){ x, y, w, h }, g_clip);
    if (c.w <= 0 || c.h <= 0) return;

    gfx_fill_rect(x + r, y, w - 2 * r, 1, argb);
    gfx_fill_rect(x + r, y + h - 1, w - 2 * r, 1, argb);
    gfx_fill_rect(x, y + r, 1, h - 2 * r, argb);
    gfx_fill_rect(x + w - 1, y + r, 1, h - 2 * r, argb);

    if (r <= 0) return;
    float cx = (float)x + (float)w * 0.5f;
    float cy = (float)y + (float)h * 0.5f;
    float hw = (float)w * 0.5f - 0.5f;
    float hh = (float)h * 0.5f - 0.5f;
    float fr = (float)r - 0.5f;
    if (fr < 0.0f) fr = 0.0f;

    for (int q = 0; q < 4; q++) {
        i32 qx0 = (q & 1) ? (x + w - r - 1) : x;
        i32 qy0 = (q & 2) ? (y + h - r - 1) : y;
        Rect qr = rect_intersect((Rect){ qx0, qy0, r + 1, r + 1 }, c);
        for (i32 py = qr.y; py < qr.y + qr.h; py++) {
            float fy = (float)py + 0.5f;
            u32 *row = g_backbuf + (usize)py * g_fb_w;
            for (i32 px = qr.x; px < qr.x + qr.w; px++) {
                float d = sdf_rrect((float)px + 0.5f, fy, cx, cy, hw, hh, fr);
                float ad = d < 0.0f ? -d : d;
                float cov = f_clamp01(1.0f - ad);
                if (cov > 0.0f) {
                    u32 a = (u32)((float)base_a * cov);
                    if (a) row[px] = blend_over(row[px], argb, a);
                }
            }
        }
    }
}

void gfx_draw_shadow_ex(i32 x, i32 y, i32 w, i32 h, i32 r, i32 spread, u8 max_alpha, i32 off_y) {
    if (spread <= 0 || max_alpha == 0) return;
    Rect outer = { x - spread, y - spread + off_y, w + spread * 2, h + spread * 2 };
    Rect c = rect_intersect(outer, g_clip);
    if (c.w <= 0 || c.h <= 0) return;

    float cx = (float)x + (float)w * 0.5f;
    float cy = (float)(y + off_y) + (float)h * 0.5f;
    float hw = (float)w * 0.5f;
    float hh = (float)h * 0.5f;
    float fr = (float)r;
    float inv_s = 1.0f / (float)spread;

    i32 ix0 = x + r;
    i32 ix1 = x + w - r;
    i32 iy0 = y + off_y + r;
    i32 iy1 = y + off_y + h - r;

    for (i32 py = c.y; py < c.y + c.h; py++) {
        float fy = (float)py + 0.5f;
        u32 *row = g_backbuf + (usize)py * g_fb_w;
        bool inside_y = (py >= iy0 && py < iy1);
        for (i32 px = c.x; px < c.x + c.w; px++) {
            if (inside_y && px >= ix0 && px < ix1) {
                px = ix1 - 1;
                continue;
            }
            float d = sdf_rrect((float)px + 0.5f, fy, cx, cy, hw, hh, fr);
            if (d <= 0.0f || d >= (float)spread) continue;
            float t = 1.0f - d * inv_s;
            u32 a = (u32)((float)max_alpha * t * t);
            if (a) row[px] = blend_over(row[px], 0x000000, a);
        }
    }
}

void gfx_draw_shadow(i32 x, i32 y, i32 w, i32 h, i32 r, i32 spread, u8 max_alpha) {
    gfx_draw_shadow_ex(x, y, w, h, r, spread, max_alpha, 4);
}

void gfx_frost_rrect(i32 x, i32 y, i32 w, i32 h, i32 r, u32 tint_argb) {
    if (w <= 0 || h <= 0) return;
    if (!g_wallblur) {
        gfx_fill_rrect(x, y, w, h, r, (tint_argb & 0x00FFFFFFU) | (230U << 24));
        return;
    }
    i32 max_r = (w < h ? w : h) / 2;
    if (r < 0) r = 0;
    if (r > max_r) r = max_r;

    Rect c = rect_intersect((Rect){ x, y, w, h }, g_clip);
    if (c.w <= 0 || c.h <= 0) return;

    u32 ta = (tint_argb >> 24) & 0xFFU;
    u32 trgb = tint_argb & 0x00FFFFFFU;
    i32 inner_y0 = y + r;
    i32 inner_y1 = y + h - r;

    float cx = (float)x + (float)w * 0.5f;
    float cy = (float)y + (float)h * 0.5f;
    float hw = (float)w * 0.5f;
    float hh = (float)h * 0.5f;
    float fr = (float)r;

    for (i32 py = c.y; py < c.y + c.h; py++) {
        u32 *dst = g_backbuf + (usize)py * g_fb_w;
        const u32 *blur = g_wallblur + (usize)py * g_fb_w;
        bool in_corner_y = (r > 0) && (py < inner_y0 || py >= inner_y1);
        if (!in_corner_y) {
            for (i32 px = c.x; px < c.x + c.w; px++) {
                dst[px] = blend_over(blur[px], trgb, ta);
            }
        } else {
            float fy = (float)py + 0.5f;
            i32 mid_x0 = x + r;
            i32 mid_x1 = x + w - r;
            if (mid_x0 < c.x) mid_x0 = c.x;
            if (mid_x1 > c.x + c.w) mid_x1 = c.x + c.w;
            for (i32 px = mid_x0; px < mid_x1; px++) {
                dst[px] = blend_over(blur[px], trgb, ta);
            }
            i32 lx1 = (x + r) < (c.x + c.w) ? (x + r) : (c.x + c.w);
            for (i32 px = c.x; px < lx1; px++) {
                float d = sdf_rrect((float)px + 0.5f, fy, cx, cy, hw, hh, fr);
                float cov = f_clamp01(0.5f - d);
                u32 a = (u32)(cov * 255.0f);
                if (a) {
                    u32 fc = blend_over(blur[px], trgb, ta);
                    dst[px] = (a >= 255) ? fc : blend_over(dst[px], fc, a);
                }
            }
            i32 rx0 = (x + w - r) > c.x ? (x + w - r) : c.x;
            for (i32 px = rx0; px < c.x + c.w; px++) {
                float d = sdf_rrect((float)px + 0.5f, fy, cx, cy, hw, hh, fr);
                float cov = f_clamp01(0.5f - d);
                u32 a = (u32)(cov * 255.0f);
                if (a) {
                    u32 fc = blend_over(blur[px], trgb, ta);
                    dst[px] = (a >= 255) ? fc : blend_over(dst[px], fc, a);
                }
            }
        }
    }
}

void gfx_draw_frost_panel(i32 x, i32 y, i32 w, i32 h, i32 r, u32 tint_argb) {
    gfx_frost_rrect(x, y, w, h, r, tint_argb);
    i32 sheen_h = (h * 9) / 20;
    if (sheen_h > 0 && w > 2) {
        gfx_fill_rrect_vgrad(x + 1, y + 1, w - 2, sheen_h, r > 1 ? r - 1 : 0,
                             ARGB(22, 255, 255, 255), ARGB(0, 255, 255, 255));
    }
    gfx_stroke_rrect(x, y, w, h, r, ARGB(38, 255, 255, 255));
    if (w > r * 2 + 2) {
        gfx_hline(x + r, y, w - 2 * r, ARGB(70, 255, 255, 255));
    }
}

void gfx_draw_glass_panel(i32 x, i32 y, i32 w, i32 h, i32 r, u32 tint_argb, u32 border_argb, u32 top_spec_argb) {
    gfx_fill_rrect(x, y, w, h, r, tint_argb);
    gfx_fill_rrect_vgrad(x + 1, y + 1, w - 2, h / 2, r > 1 ? r - 1 : 0,
                         ARGB(16, 255, 255, 255), ARGB(0, 255, 255, 255));
    gfx_stroke_rrect(x, y, w, h, r, border_argb);
    if (w > r * 2 + 4) {
        gfx_hline(x + r, y, w - 2 * r, top_spec_argb);
    }
}

void ui_card(i32 x, i32 y, i32 w, i32 h) {
    gfx_fill_rrect(x, y, w, h, 12, g_th->card_bg);
    i32 sheen_h = (h * 2) / 5;
    if (sheen_h > 0 && w > 2) {
        gfx_fill_rrect_vgrad(x + 1, y + 1, w - 2, sheen_h, 11,
                             ARGB(14, 255, 255, 255), ARGB(0, 255, 255, 255));
    }
    gfx_stroke_rrect(x, y, w, h, 12, ARGB(26, 255, 255, 255));
    if (w > 24) {
        gfx_hline(x + 12, y, w - 24, ARGB(40, 255, 255, 255));
    }
}

void gfx_fill_circle(i32 cx, i32 cy, i32 rad, u32 argb) {
    if (rad <= 0) return;
    u32 base_a = (argb >> 24) & 0xFFU;
    if (base_a == 0) return;
    Rect c = rect_intersect((Rect){ cx - rad - 1, cy - rad - 1, rad * 2 + 3, rad * 2 + 3 }, g_clip);
    float fcx = (float)cx + 0.5f;
    float fcy = (float)cy + 0.5f;
    float fr = (float)rad;
    for (i32 py = c.y; py < c.y + c.h; py++) {
        float dy = (float)py + 0.5f - fcy;
        u32 *row = g_backbuf + (usize)py * g_fb_w;
        for (i32 px = c.x; px < c.x + c.w; px++) {
            float dx = (float)px + 0.5f - fcx;
            float d = f_sqrt(dx * dx + dy * dy) - fr;
            float cov = f_clamp01(0.5f - d);
            if (cov > 0.0f) {
                u32 a = (u32)((float)base_a * cov);
                if (a) row[px] = blend_over(row[px], argb, a);
            }
        }
    }
}

static void fill_circle_f(float fcx, float fcy, float fr, u32 argb) {
    if (fr <= 0.1f) return;
    u32 base_a = (argb >> 24) & 0xFFU;
    if (base_a == 0) return;
    i32 x0 = (i32)(fcx - fr) - 1;
    i32 y0 = (i32)(fcy - fr) - 1;
    i32 x1 = (i32)(fcx + fr) + 2;
    i32 y1 = (i32)(fcy + fr) + 2;
    Rect c = rect_intersect((Rect){ x0, y0, x1 - x0, y1 - y0 }, g_clip);
    for (i32 py = c.y; py < c.y + c.h; py++) {
        float dy = (float)py + 0.5f - fcy;
        u32 *row = g_backbuf + (usize)py * g_fb_w;
        for (i32 px = c.x; px < c.x + c.w; px++) {
            float dx = (float)px + 0.5f - fcx;
            float d = f_sqrt(dx * dx + dy * dy) - fr;
            float cov = f_clamp01(0.5f - d);
            if (cov > 0.0f) {
                u32 a = (u32)((float)base_a * cov);
                if (a) row[px] = blend_over(row[px], argb, a);
            }
        }
    }
}

void gfx_stroke_circle(i32 cx, i32 cy, i32 rad, u32 argb) {
    if (rad <= 0) return;
    u32 base_a = (argb >> 24) & 0xFFU;
    if (base_a == 0) return;
    Rect c = rect_intersect((Rect){ cx - rad - 2, cy - rad - 2, rad * 2 + 5, rad * 2 + 5 }, g_clip);
    float fcx = (float)cx + 0.5f;
    float fcy = (float)cy + 0.5f;
    float fr = (float)rad;
    for (i32 py = c.y; py < c.y + c.h; py++) {
        float dy = (float)py + 0.5f - fcy;
        u32 *row = g_backbuf + (usize)py * g_fb_w;
        for (i32 px = c.x; px < c.x + c.w; px++) {
            float dx = (float)px + 0.5f - fcx;
            float d = f_sqrt(dx * dx + dy * dy) - fr;
            if (d < 0.0f) d = -d;
            float cov = f_clamp01(1.0f - d);
            if (cov > 0.0f) {
                u32 a = (u32)((float)base_a * cov);
                if (a) row[px] = blend_over(row[px], argb, a);
            }
        }
    }
}

void gfx_draw_arc(i32 cx, i32 cy, i32 rad, i32 thick, float a0, float a1, u32 argb) {
    if (rad <= 0 || thick <= 0) return;
    u32 base_a = (argb >> 24) & 0xFFU;
    if (base_a == 0) return;
    float span = a1 - a0;
    if (span == 0.0f) return;
    if (span < 0.0f) span += 1.0f;
    if (span > 1.0f) span = 1.0f;
    while (a0 < 0.0f) a0 += 1.0f;
    while (a0 >= 1.0f) a0 -= 1.0f;
    float a_end = a0 + span;
    bool wraps = (a_end > 1.0f);
    if (wraps) a_end -= 1.0f;

    float half = (float)thick * 0.5f;
    i32 pad = thick + 2;
    Rect c = rect_intersect((Rect){ cx - rad - pad, cy - rad - pad, (rad + pad) * 2 + 1, (rad + pad) * 2 + 1 }, g_clip);
    float fcx = (float)cx + 0.5f;
    float fcy = (float)cy + 0.5f;
    float fr = (float)rad;
    const float INV_TP = 1.0f / 6.28318531f;

    for (i32 py = c.y; py < c.y + c.h; py++) {
        float dy = (float)py + 0.5f - fcy;
        u32 *row = g_backbuf + (usize)py * g_fb_w;
        for (i32 px = c.x; px < c.x + c.w; px++) {
            float dx = (float)px + 0.5f - fcx;
            float dist = f_sqrt(dx * dx + dy * dy);
            float d = dist - fr;
            if (d < 0.0f) d = -d;
            float cov = f_clamp01(half + 0.5f - d);
            if (cov <= 0.0f) continue;

            if (span < 0.999f) {
                float ang = f_atan2(dx, -dy) * INV_TP;
                if (ang < 0.0f) ang += 1.0f;
                bool inside = wraps ? (ang >= a0 || ang <= a_end) : (ang >= a0 && ang <= a_end);
                if (!inside) continue;
            }
            u32 a = (u32)((float)base_a * cov);
            if (a) row[px] = blend_over(row[px], argb, a);
        }
    }

    if (span < 0.999f && half >= 0.5f) {
        const float TP = 6.28318531f;
        float t0 = a0 * TP;
        float t1 = (a0 + span) * TP;
        fill_circle_f(fcx + fr * f_sin(t0), fcy - fr * f_cos(t0), half, argb);
        fill_circle_f(fcx + fr * f_sin(t1), fcy - fr * f_cos(t1), half, argb);
    }
}

static bool point_in_poly(const float *px, const float *py, int n, float x, float y) {
    bool inside = false;
    for (int i = 0, j = n - 1; i < n; j = i++) {
        float yi = py[i], yj = py[j];
        if (((yi > y) != (yj > y)) &&
            (x < (px[j] - px[i]) * (y - yi) / (yj - yi) + px[i])) {
            inside = !inside;
        }
    }
    return inside;
}

void gfx_fill_polygon_aa(const float *px, const float *py, int n, i32 ox, i32 oy, u32 argb) {
    if (!px || !py || n < 3) return;
    u32 base_a = (argb >> 24) & 0xFFU;
    if (base_a == 0) return;

    float minx = px[0], maxx = px[0], miny = py[0], maxy = py[0];
    for (int i = 1; i < n; i++) {
        if (px[i] < minx) minx = px[i];
        if (px[i] > maxx) maxx = px[i];
        if (py[i] < miny) miny = py[i];
        if (py[i] > maxy) maxy = py[i];
    }
    i32 x0 = ox + (i32)minx - 1;
    i32 y0 = oy + (i32)miny - 1;
    i32 x1 = ox + (i32)maxx + 2;
    i32 y1 = oy + (i32)maxy + 2;
    Rect c = rect_intersect((Rect){ x0, y0, x1 - x0, y1 - y0 }, g_clip);

    for (i32 ry = c.y; ry < c.y + c.h; ry++) {
        u32 *row = g_backbuf + (usize)ry * g_fb_w;
        float ly = (float)(ry - oy);
        for (i32 rx = c.x; rx < c.x + c.w; rx++) {
            float lx = (float)(rx - ox);
            int hits = 0;
            for (int sy = 0; sy < 4; sy++) {
                float fy = ly + (float)(sy * 2 + 1) * 0.125f;
                for (int sx = 0; sx < 4; sx++) {
                    float fx = lx + (float)(sx * 2 + 1) * 0.125f;
                    if (point_in_poly(px, py, n, fx, fy)) hits++;
                }
            }
            if (hits > 0) {
                u32 a = (base_a * (u32)hits) / 16U;
                if (a) row[rx] = blend_over(row[rx], argb, a);
            }
        }
    }
}

void gfx_draw_line_aa(i32 x0, i32 y0, i32 x1, i32 y1, u32 argb) {
    i32 dx = x1 - x0;
    i32 dy = y1 - y0;
    i32 steps = (dx < 0 ? -dx : dx);
    i32 ady = (dy < 0 ? -dy : dy);
    if (ady > steps) steps = ady;
    u32 a = (argb >> 24) & 0xFFU;
    if (steps == 0) { gfx_blend_px(x0, y0, argb, (u8)a); return; }
    for (i32 i = 0; i <= steps; i++) {
        i32 px = x0 + (dx * i) / steps;
        i32 py = y0 + (dy * i) / steps;
        gfx_blend_px(px, py, argb, (u8)a);
    }
}

void gfx_draw_line(i32 x0, i32 y0, i32 x1, i32 y1, u32 argb, i32 thick) {
    if (thick <= 1) { gfx_draw_line_aa(x0, y0, x1, y1, argb); return; }
    i32 dx = x1 - x0, dy = y1 - y0;
    i32 minx = (x0 < x1 ? x0 : x1) - thick - 1;
    i32 maxx = (x0 > x1 ? x0 : x1) + thick + 1;
    i32 miny = (y0 < y1 ? y0 : y1) - thick - 1;
    i32 maxy = (y0 > y1 ? y0 : y1) + thick + 1;
    Rect c = rect_intersect((Rect){ minx, miny, maxx - minx + 1, maxy - miny + 1 }, g_clip);
    float fdx = (float)dx, fdy = (float)dy;
    float len2 = fdx * fdx + fdy * fdy;
    float half = (float)thick * 0.5f;
    u32 base_a = (argb >> 24) & 0xFFU;
    if (len2 < 0.01f) return;

    for (i32 py = c.y; py < c.y + c.h; py++) {
        u32 *row = g_backbuf + (usize)py * g_fb_w;
        for (i32 px = c.x; px < c.x + c.w; px++) {
            float vx = (float)(px - x0), vy = (float)(py - y0);
            float t = (vx * fdx + vy * fdy) / len2;
            if (t < 0.0f) t = 0.0f;
            if (t > 1.0f) t = 1.0f;
            float cx = t * fdx - vx;
            float cy = t * fdy - vy;
            float d = f_sqrt(cx * cx + cy * cy) - half;
            float cov = f_clamp01(0.6f - d);
            if (cov > 0.0f) {
                u32 a = (u32)((float)base_a * cov);
                if (a) row[px] = blend_over(row[px], argb, a);
            }
        }
    }
}

void gfx_draw_chevron(i32 cx, i32 cy, i32 sz, int dir, u32 argb, i32 thick) {
    i32 h = sz / 2;
    if (dir == 0) { /* left */
        gfx_draw_line(cx + h / 2, cy - h, cx - h / 2, cy, argb, thick);
        gfx_draw_line(cx - h / 2, cy, cx + h / 2, cy + h, argb, thick);
    } else if (dir == 1) { /* right */
        gfx_draw_line(cx - h / 2, cy - h, cx + h / 2, cy, argb, thick);
        gfx_draw_line(cx + h / 2, cy, cx - h / 2, cy + h, argb, thick);
    } else if (dir == 2) { /* up */
        gfx_draw_line(cx - h, cy + h / 2, cx, cy - h / 2, argb, thick);
        gfx_draw_line(cx, cy - h / 2, cx + h, cy + h / 2, argb, thick);
    } else { /* down */
        gfx_draw_line(cx - h, cy - h / 2, cx, cy + h / 2, argb, thick);
        gfx_draw_line(cx, cy + h / 2, cx + h, cy - h / 2, argb, thick);
    }
}

/* ---- Anti-Aliased Typography ---- */

i32 gfx_text_wn(const AaFont *f, const char *s, usize len) {
    i32 w = 0;
    for (usize i = 0; i < len && s[i]; i++) {
        u8 ch = (u8)s[i];
        if (ch < 0x20 || ch > 0x7E) ch = '?';
        w += f->glyphs[ch - 0x20].advance;
    }
    return w;
}

i32 gfx_text_w(const AaFont *f, const char *s) {
    i32 w = 0;
    for (usize i = 0; s[i]; i++) {
        u8 ch = (u8)s[i];
        if (ch < 0x20 || ch > 0x7E) ch = '?';
        w += f->glyphs[ch - 0x20].advance;
    }
    return w;
}

i32 gfx_draw_textn(const AaFont *f, i32 x, i32 y, const char *s, usize len, u32 rgb) {
    i32 pen_x = x;
    i32 baseline = y + f->ascent;
    u32 base_a = ((rgb >> 24) == 0) ? 255U : ((rgb >> 24) & 0xFFU);
    u32 col = rgb & 0x00FFFFFFU;

    for (usize i = 0; i < len && s[i]; i++) {
        u8 ch = (u8)s[i];
        if (ch < 0x20 || ch > 0x7E) ch = '?';
        const AaGlyph *g = &f->glyphs[ch - 0x20];
        if (g->w > 0 && g->h > 0) {
            i32 gx0 = pen_x + g->bearing_x;
            i32 gy0 = baseline - g->bearing_y;
            const u8 *src = f->alpha + g->offset;
            for (u32 row = 0; row < g->h; row++) {
                i32 py = gy0 + (i32)row;
                if (py < g_clip.y || py >= g_clip.y + g_clip.h) continue;
                u32 *dst = g_backbuf + (usize)py * g_fb_w;
                for (u32 colx = 0; colx < g->w; colx++) {
                    i32 px = gx0 + (i32)colx;
                    if (px < g_clip.x || px >= g_clip.x + g_clip.w) continue;
                    u32 ga = src[row * g->w + colx];
                    if (ga) {
                        u32 a = (ga * base_a) / 255U;
                        dst[px] = blend_over(dst[px], col, a);
                    }
                }
            }
        }
        pen_x += g->advance;
    }
    return pen_x;
}

i32 gfx_draw_text(const AaFont *f, i32 x, i32 y, const char *s, u32 rgb) {
    usize n = 0;
    while (s[n]) n++;
    return gfx_draw_textn(f, x, y, s, n, rgb);
}

i32 gfx_draw_text_center(const AaFont *f, Rect r, const char *s, u32 rgb) {
    i32 tw = gfx_text_w(f, s);
    i32 tx = r.x + (r.w - tw) / 2;
    i32 ty = r.y + (r.h - f->line_height) / 2;
    return gfx_draw_text(f, tx, ty, s, rgb);
}

void gfx_draw_text_trunc(const AaFont *f, i32 x, i32 y, i32 max_w, const char *s, u32 rgb) {
    i32 w = gfx_text_w(f, s);
    if (w <= max_w) { gfx_draw_text(f, x, y, s, rgb); return; }
    i32 dot_w = gfx_text_w(f, "..");
    usize n = 0;
    i32 cur = 0;
    while (s[n]) {
        u8 ch = (u8)s[n];
        if (ch < 0x20 || ch > 0x7E) ch = '?';
        i32 adv = f->glyphs[ch - 0x20].advance;
        if (cur + adv + dot_w > max_w) break;
        cur += adv;
        n++;
    }
    i32 px = gfx_draw_textn(f, x, y, s, n, rgb);
    gfx_draw_text(f, px, y, "..", rgb);
}

/* ---- Procedural Vector Icons ---- */

void gfx_draw_olive_logo_sz(i32 cx, i32 cy, i32 size, u32 accent) {
    float s = (float)size / 16.0f;
    i32 rad = (i32)(9.0f * s) + 1;
    float ax = 42.0f * s * s;
    float ay = 14.0f * s * s;
    u32 leaf = accent | 0xFF000000U;
    u32 dark = ARGB(255, 20, 32, 16);

    for (i32 py = cy - rad; py <= cy + rad; py++) {
        for (i32 px = cx - rad; px <= cx + rad; px++) {
            float dx = (float)(px - cx);
            float dy = (float)(py - cy);
            float rx = (dx + dy) * 0.7071f;
            float ry = (dy - dx) * 0.7071f;
            float d = (rx * rx) / ax + (ry * ry) / ay;
            if (d < 1.15f) {
                float cov = f_clamp01((1.15f - d) * 3.0f);
                gfx_blend_px(px, py, leaf, (u8)(cov * 255.0f));
            }
        }
    }
    i32 vein = (i32)(4.0f * s);
    if (vein < 3) vein = 3;
    gfx_draw_line(cx - vein, cy + vein, cx + vein, cy - vein, dark, size >= 28 ? 2 : 1);
    i32 hr = (i32)(1.4f * s);
    if (hr < 1) hr = 1;
    fill_circle_f((float)cx - 2.0f * s, (float)cy - 2.0f * s, (float)hr, ARGB(105, 255, 255, 255));
}

void gfx_draw_olive_logo(i32 cx, i32 cy, u32 accent, u32 berry) {
    (void)berry;
    gfx_draw_olive_logo_sz(cx, cy, 16, accent);
}

void gfx_draw_power_icon_sz(i32 cx, i32 cy, i32 size, u32 rgb) {
    u32 c = rgb | 0xFF000000U;
    float s = (float)size / 14.0f;
    float r = 5.2f * s;
    float hw = 0.9f * s;
    if (hw < 0.85f) hw = 0.85f;
    i32 rad = (i32)(r + hw) + 2;
    i32 gap_y = cy - (i32)(2.0f * s);
    i32 gap_x = (i32)(2.4f * s);
    for (i32 py = cy - rad; py <= cy + rad; py++) {
        for (i32 px = cx - rad; px <= cx + rad; px++) {
            if (py < gap_y && px >= cx - gap_x && px <= cx + gap_x) continue;
            float dx = (float)(px - cx);
            float dy = (float)(py - cy);
            float d = f_sqrt(dx * dx + dy * dy) - r;
            if (d < 0.0f) d = -d;
            float cov = f_clamp01(hw + 0.5f - d);
            if (cov > 0.0f) gfx_blend_px(px, py, c, (u8)(cov * 255.0f));
        }
    }
    i32 thick = (i32)(2.0f * s);
    if (thick < 2) thick = 2;
    gfx_draw_line(cx, cy - (i32)(7.0f * s), cx, cy - (i32)(1.0f * s), c, thick);
}

void gfx_draw_power_icon(i32 cx, i32 cy, u32 rgb) {
    gfx_draw_power_icon_sz(cx, cy, 14, rgb);
}

static void draw_icon_base(i32 x, i32 y, i32 size, i32 r, u32 top, u32 bot) {
    gfx_fill_rrect_vgrad(x, y, size, size, r, top, bot);
    gfx_fill_rrect_vgrad(x + 1, y + 1, size - 2, size / 2, r > 1 ? r - 1 : 0,
                         ARGB(46, 255, 255, 255), ARGB(0, 255, 255, 255));
    gfx_stroke_rrect(x, y, size, size, r, ARGB(60, 255, 255, 255));
    if (size > r * 2 + 2) {
        gfx_hline(x + r, y + size - 2, size - 2 * r, ARGB(40, 0, 0, 0));
    }
}

void gfx_draw_dock_power_icon(i32 x, i32 y, i32 size) {
    i32 r = (i32)((float)size * 0.26f);
    draw_icon_base(x, y, size, r, RGB(255, 110, 100), RGB(196, 48, 44));
    gfx_draw_power_icon_sz(x + size / 2, y + size / 2, (i32)((float)size * 0.44f), RGB(255, 246, 244));
}

void gfx_draw_app_icon(AppId id, i32 x, i32 y, i32 size) {
    float s = (float)size / 48.0f;
    i32 r = (i32)((float)size * 0.26f);
    i32 stroke_t = (i32)(3.0f * s);
    if (stroke_t < 2) stroke_t = 2;

    switch (id) {
    case APP_TERMINAL: {
        draw_icon_base(x, y, size, r, RGB(62, 68, 76), RGB(20, 23, 27));
        i32 x0 = x + (i32)((float)size * 0.24f);
        i32 xm = x + (i32)((float)size * 0.44f);
        i32 yt = y + (i32)((float)size * 0.34f);
        i32 ym = y + (i32)((float)size * 0.50f);
        i32 yb = y + (i32)((float)size * 0.66f);
        gfx_draw_line(x0, yt, xm, ym, g_th->accent, stroke_t);
        gfx_draw_line(xm, ym, x0, yb, g_th->accent, stroke_t);
        i32 ux = x + (i32)((float)size * 0.52f);
        i32 uw = (i32)((float)size * 0.25f);
        i32 uh = (i32)(3.0f * s);
        if (uh < 2) uh = 2;
        gfx_fill_rrect(ux, yb - uh + 1, uw, uh, 1, RGB(236, 242, 232));
        break;
    }
    case APP_MONITOR: {
        draw_icon_base(x, y, size, r, RGB(46, 200, 182), RGB(24, 104, 168));
        static const float pts_x[6] = { 0.14f, 0.34f, 0.43f, 0.55f, 0.64f, 0.86f };
        static const float pts_y[6] = { 0.55f, 0.55f, 0.30f, 0.74f, 0.48f, 0.48f };
        for (int i = 0; i < 5; i++) {
            gfx_draw_line(x + (i32)((float)size * pts_x[i]),
                          y + (i32)((float)size * pts_y[i]),
                          x + (i32)((float)size * pts_x[i + 1]),
                          y + (i32)((float)size * pts_y[i + 1]),
                          RGB(246, 252, 255), stroke_t);
        }
        break;
    }
    case APP_FILES: {
        draw_icon_base(x, y, size, r, RGB(96, 176, 255), RGB(40, 104, 222));
        i32 tx = x + (i32)((float)size * 0.18f);
        i32 ty = y + (i32)((float)size * 0.28f);
        i32 tw = (i32)((float)size * 0.30f);
        i32 th = (i32)((float)size * 0.12f);
        i32 bx = x + (i32)((float)size * 0.18f);
        i32 by = y + (i32)((float)size * 0.36f);
        i32 bw = (i32)((float)size * 0.64f);
        i32 bh = (i32)((float)size * 0.40f);
        i32 fr = (i32)(4.0f * s);
        if (fr < 2) fr = 2;
        gfx_fill_rrect(tx, ty, tw, th + 2, fr, ARGB(210, 196, 224, 255));
        gfx_fill_rrect_vgrad(bx, by, bw, bh, fr, RGB(248, 252, 255), RGB(214, 232, 252));
        gfx_hline(bx + fr, by + 1, bw - 2 * fr, ARGB(255, 255, 255, 255));
        gfx_hline(bx + fr, by + (i32)(6.0f * s), bw - 2 * fr, ARGB(45, 40, 90, 160));
        break;
    }
    case APP_NOTES: {
        draw_icon_base(x, y, size, r, RGB(255, 216, 96), RGB(245, 160, 40));
        i32 px = x + (i32)((float)size * 0.22f);
        i32 py = y + (i32)((float)size * 0.18f);
        i32 pw = (i32)((float)size * 0.56f);
        i32 ph = (i32)((float)size * 0.64f);
        i32 pr = (i32)(4.0f * s);
        if (pr < 2) pr = 2;
        gfx_fill_rrect(px, py, pw, ph, pr, RGB(255, 252, 244));
        gfx_stroke_rrect(px, py, pw, ph, pr, ARGB(40, 120, 80, 20));
        i32 lx = px + (i32)((float)pw * 0.16f);
        i32 lw = (i32)((float)pw * 0.68f);
        for (int i = 0; i < 4; i++) {
            i32 ly = py + (i32)((float)ph * (0.26f + (float)i * 0.18f));
            i32 rw = (i == 3) ? (lw * 2) / 3 : lw;
            gfx_hline(lx, ly, rw, ARGB(95, 150, 110, 40));
        }
        break;
    }
    case APP_CALC: {
        draw_icon_base(x, y, size, r, RGB(78, 78, 86), RGB(34, 34, 40));
        i32 dx = x + (i32)((float)size * 0.18f);
        i32 dy = y + (i32)((float)size * 0.16f);
        i32 dw = (i32)((float)size * 0.64f);
        i32 dh = (i32)((float)size * 0.22f);
        i32 dr = (i32)(3.0f * s);
        if (dr < 2) dr = 2;
        gfx_fill_rrect(dx, dy, dw, dh, dr, ARGB(220, 200, 230, 170));
        i32 gap = (i32)(4.0f * s);
        if (gap < 2) gap = 2;
        i32 kw = (dw - gap) / 2;
        i32 kh = (i32)((float)size * 0.17f);
        i32 gy = dy + dh + gap + 1;
        i32 kr = (i32)(3.0f * s);
        if (kr < 2) kr = 2;
        gfx_fill_rrect(dx, gy, kw, kh, kr, ARGB(220, 172, 176, 184));
        gfx_fill_rrect(dx + kw + gap, gy, kw, kh, kr, ARGB(220, 172, 176, 184));
        gfx_fill_rrect(dx, gy + kh + gap, kw, kh, kr, ARGB(220, 172, 176, 184));
        gfx_fill_rrect(dx + kw + gap, gy + kh + gap, kw, kh, kr, RGB(255, 159, 10));
        break;
    }
    case APP_BROWSER: {
        draw_icon_base(x, y, size, r, RGB(90, 200, 250), RGB(30, 90, 216));
        i32 bcx = x + size / 2;
        i32 bcy = y + size / 2;
        i32 ring_r = (i32)((float)size * 0.30f);
        gfx_stroke_circle(bcx, bcy, ring_r, ARGB(235, 240, 248, 255));
        if (ring_r > 2) gfx_stroke_circle(bcx, bcy, ring_r - 1, ARGB(150, 240, 248, 255));
        float tip = (float)size * 0.24f;
        float side = (float)size * 0.085f;
        float nx[3] = { -side, side, tip };
        float ny[3] = { -side, side, -tip };
        float sx[3] = { -side, side, -tip };
        float sy[3] = { -side, side, tip };
        gfx_fill_polygon_aa(nx, ny, 3, bcx, bcy, RGB(255, 92, 80));
        gfx_fill_polygon_aa(sx, sy, 3, bcx, bcy, RGB(246, 250, 255));
        fill_circle_f((float)bcx + 0.5f, (float)bcy + 0.5f, 2.2f * s, RGB(255, 255, 255));
        break;
    }
    default:
        draw_icon_base(x, y, size, r, g_th->accent_hover, g_th->accent);
        break;
    }
}

void gfx_draw_cursor(i32 x, i32 y, u32 accent) {
    (void)accent;
    static const float outer_x[7] = { 0.0f, 0.0f, 4.6f, 7.6f, 10.5f, 7.6f, 13.6f };
    static const float outer_y[7] = { 0.0f, 18.5f, 14.4f, 21.0f, 19.8f, 13.3f, 13.3f };
    static const float inner_x[7] = { 1.3f, 1.3f, 5.0f, 8.2f, 9.0f, 5.8f, 10.7f };
    static const float inner_y[7] = { 3.1f, 15.6f, 12.3f, 19.3f, 18.9f, 12.0f, 12.0f };

    gfx_fill_polygon_aa(outer_x, outer_y, 7, x + 1, y + 2, ARGB(70, 0, 0, 0));
    gfx_fill_polygon_aa(outer_x, outer_y, 7, x, y, RGB(252, 252, 250));
    gfx_fill_polygon_aa(inner_x, inner_y, 7, x, y, RGB(18, 20, 22));
}
