#define OLIVE_DEFINE_THEMES
#include "gui.h"
#include "../olive.h"

u32 *g_backbuf = NULL;
u32 *g_wallpaper = NULL;
u32 *g_wp_prev = NULL;
u32 *g_wallblur = NULL;
u32  g_fb_w = 0;
u32  g_fb_h = 0;
u32  g_fb_stride = 0;
u32  g_fb_format = OLIVE_FB_BGRX;
volatile u32 *g_fb_hw = NULL;

static Rect g_clip = { 0, 0, 0, 0 };
static volatile u32 *g_fb_hw_buf[2] = { NULL, NULL };
static bool g_hw_flip_active = false;
static u32  g_front_buf = 0;
static Rect g_buf_dirty[2] = { { 0, 0, 0, 0 }, { 0, 0, 0, 0 } };

ThemeId g_theme_id = THEME_OBSIDIAN;
const Theme *g_th = &g_themes[THEME_OBSIDIAN];

/* ---- Fast 64-bit / SSE2 Memory Primitives ---- */

void g_memset(void *dst, int v, usize n) {
    u8 *p = (u8 *)dst;
    u8 b = (u8)v;
    u64 q = (u64)b * 0x0101010101010101ULL;
    while (n >= 8) {
        *(u64 *)p = q;
        p += 8;
        n -= 8;
    }
    while (n--) *p++ = b;
}

void g_memcpy(void *dst, const void *src, usize n) {
    u8 *d = (u8 *)dst;
    const u8 *s = (const u8 *)src;
    while (n >= 16) {
        __asm__ volatile(
            "movdqu (%1), %%xmm0\n\t"
            "movdqu %%xmm0, (%0)\n\t"
            :: "r"(d), "r"(s) : "xmm0", "memory"
        );
        d += 16;
        s += 16;
        n -= 16;
    }
    while (n >= 8) {
        *(u64 *)d = *(const u64 *)s;
        d += 8;
        s += 8;
        n -= 8;
    }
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
    if (cap == 1) { buf[0] = 0; return 0; }
    if (val < 0) {
        buf[0] = '-';
        u64 mag = (u64)(-(val + 1)) + 1ULL;
        return 1 + g_fmt_u64(buf + 1, cap - 1, mag);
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

void gfx_init(u32 *backbuf, u32 *wallpaper, u32 *wp_prev, u32 *wall_blur, volatile u32 *hw,
              u32 w, u32 h, u32 stride, u32 fmt) {
    g_backbuf = backbuf;
    g_wallpaper = wallpaper;
    g_wp_prev = wp_prev;
    g_wallblur = wall_blur;
    g_fb_hw = hw;
    g_fb_hw_buf[0] = hw;
    g_fb_hw_buf[1] = NULL;
    g_hw_flip_active = false;
    g_front_buf = 0;
    g_buf_dirty[0] = (Rect){ 0, 0, 0, 0 };
    g_buf_dirty[1] = (Rect){ 0, 0, 0, 0 };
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

/* ---- Fast Separable Frosted Glass Blur (2-pass sliding box w/ reciprocal mul) ---- */

static u32 s_tmp[4096];

void gfx_build_blur(void) {
    if (!g_wallblur || g_fb_w == 0 || g_fb_h == 0) return;
    if (g_fb_w > 4096 || g_fb_h > 4096) return;

    usize total = (usize)g_fb_w * (usize)g_fb_h;
    g_memcpy(g_wallblur, g_wallpaper, total * 4);

    const i32 rad = 18;
    const u32 win = (u32)(rad * 2 + 1);
    const u32 inv = (1U << 16) / win + 1U;
    const i32 w = (i32)g_fb_w;
    const i32 h = (i32)g_fb_h;

    for (int pass = 0; pass < 2; pass++) {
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
                u32 r = (sr * inv) >> 16;
                u32 g = (sg * inv) >> 16;
                u32 b = (sb * inv) >> 16;
                s_tmp[x] = 0xFF000000U | (r << 16) | (g << 8) | b;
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
                u32 r = (sr * inv) >> 16;
                u32 g = (sg * inv) >> 16;
                u32 b = (sb * inv) >> 16;
                s_tmp[y] = 0xFF000000U | (r << 16) | (g << 8) | b;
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

/* Procedural fallback wallpaper (used only if WALLPAPR.PAK is absent) */
static float s_rib1[4096];
static float s_rib2[4096];

void gfx_build_wallpaper(const Theme *th) {
    float fw = (float)g_fb_w;
    float fh = (float)g_fb_h;
    const float PI = 3.14159265f;
    const float TP = 6.28318531f;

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

    bool use_ribbons = (g_fb_w <= 4096) && !th->is_light;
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
    for (u32 y = 0; y < g_fb_h; y++) {
        float fy = (float)y;
        float ty = fy / fh;
        float br = (float)t_r + ((float)b_r - (float)t_r) * ty;
        float bg = (float)t_g + ((float)b_g - (float)t_g) * ty;
        float bb = (float)t_b + ((float)b_b - (float)t_b) * ty;
        float dy1 = fy - g1y, dy2 = fy - g2y, dy3 = fy - g3y;
        float dy1_2 = dy1 * dy1, dy2_2 = dy2 * dy2, dy3_2 = dy3 * dy3;
        u32 *row = g_wallpaper + (usize)y * g_fb_w;
        for (u32 x = 0; x < g_fb_w; x++) {
            float fx = (float)x;
            float u = fx / fw;
            float dx1 = fx - g1x, dx2 = fx - g2x, dx3 = fx - g3x;
            float w1 = 1.0f - (dx1 * dx1 + dy1_2) * inv1;
            float w2 = 1.0f - (dx2 * dx2 + dy2_2) * inv2;
            float w3 = 1.0f - (dx3 * dx3 + dy3_2) * inv3;
            float m1 = th->is_light ? 0.18f : 0.45f;
            w1 = w1 > 0.0f ? w1 * w1 * w1 * m1 : 0.0f;
            w2 = w2 > 0.0f ? w2 * w2 * w2 * (m1 * 0.85f) : 0.0f;
            w3 = w3 > 0.0f ? w3 * w3 * w3 * (m1 * 0.65f) : 0.0f;
            float r = br + (float)c1_r * w1 + (float)c2_r * w2 + (float)c3_r * w3;
            float g = bg + (float)c1_g * w1 + (float)c2_g * w2 + (float)c3_g * w3;
            float b = bb + (float)c1_b * w1 + (float)c2_b * w2 + (float)c3_b * w3;
            if (use_ribbons) {
                float sf = 0.35f + 0.65f * f_sin(PI * u);
                float d1 = fy - s_rib1[x]; if (d1 < 0.0f) d1 = -d1;
                float a1 = 1.0f - d1 * inv_rw;
                if (a1 > 0.0f) {
                    float e1 = a1 * a1 * 0.55f * sf;
                    r += ((float)c1_r + ((float)c4_r - (float)c1_r) * u) * e1;
                    g += ((float)c1_g + ((float)c4_g - (float)c1_g) * u) * e1;
                    b += ((float)c1_b + ((float)c4_b - (float)c1_b) * u) * e1;
                }
                float d2 = fy - s_rib2[x]; if (d2 < 0.0f) d2 = -d2;
                float a2 = 1.0f - d2 * inv_rw;
                if (a2 > 0.0f) {
                    float e2 = a2 * a2 * 0.55f * sf;
                    r += ((float)c2_r + ((float)c3_r - (float)c2_r) * u) * e2;
                    g += ((float)c2_g + ((float)c3_g - (float)c2_g) * u) * e2;
                    b += ((float)c2_b + ((float)c3_b - (float)c2_b) * u) * e2;
                }
            }
            u32 hsh = (x * 73856093U) ^ (y * 19349663U);
            i32 gr = (i32)((hsh >> 8) & 3U) - 1;
            i32 ri = (i32)r + gr; if (ri < 0) ri = 0; if (ri > 255) ri = 255;
            i32 gi = (i32)g + gr; if (gi < 0) gi = 0; if (gi > 255) gi = 255;
            i32 bi = (i32)b + gr; if (bi < 0) bi = 0; if (bi > 255) bi = 255;
            row[x] = RGB(ri, gi, bi);
        }
    }
    gfx_build_blur();
}

void gfx_blit_wallpaper(Rect r) {
    Rect c = rect_intersect(r, (Rect){ 0, 0, (i32)g_fb_w, (i32)g_fb_h });
    if (c.w <= 0 || c.h <= 0) return;
    for (i32 y = c.y; y < c.y + c.h; y++) {
        g_memcpy(g_backbuf + (usize)y * g_fb_w + c.x,
                 g_wallpaper + (usize)y * g_fb_w + c.x,
                 (usize)c.w * 4);
    }
}

void gfx_blend_wallpapers(u32 *dst, const u32 *a, const u32 *b, u32 t256, usize count) {
    if (t256 >= 256) { g_memcpy(dst, b, count * 4); return; }
    if (t256 == 0) { g_memcpy(dst, a, count * 4); return; }
    u32 it = 256U - t256;
    if (count >= 4) {
        u64 it_vec = (u64)(u16)it * 0x0001000100010001ULL;
        u64 t_vec  = (u64)(u16)t256 * 0x0001000100010001ULL;
        u32 alpha_mask = 0xFF000000U;
        usize blocks = count >> 2;
        __asm__ volatile(
            "movq %4, %%xmm4\n\t"
            "punpcklqdq %%xmm4, %%xmm4\n\t"
            "movq %5, %%xmm5\n\t"
            "punpcklqdq %%xmm5, %%xmm5\n\t"
            "pxor %%xmm6, %%xmm6\n\t"
            "movd %6, %%xmm7\n\t"
            "pshufd $0x00, %%xmm7, %%xmm7\n\t"
            "1:\n\t"
            "movdqu (%1), %%xmm0\n\t"
            "movdqu (%2), %%xmm1\n\t"
            "movdqa %%xmm0, %%xmm2\n\t"
            "movdqa %%xmm1, %%xmm3\n\t"
            "punpcklbw %%xmm6, %%xmm0\n\t"
            "punpcklbw %%xmm6, %%xmm1\n\t"
            "pmullw %%xmm4, %%xmm0\n\t"
            "pmullw %%xmm5, %%xmm1\n\t"
            "paddw %%xmm1, %%xmm0\n\t"
            "psrlw $8, %%xmm0\n\t"
            "punpckhbw %%xmm6, %%xmm2\n\t"
            "punpckhbw %%xmm6, %%xmm3\n\t"
            "pmullw %%xmm4, %%xmm2\n\t"
            "pmullw %%xmm5, %%xmm3\n\t"
            "paddw %%xmm3, %%xmm2\n\t"
            "psrlw $8, %%xmm2\n\t"
            "packuswb %%xmm2, %%xmm0\n\t"
            "por %%xmm7, %%xmm0\n\t"
            "movdqu %%xmm0, (%0)\n\t"
            "add $16, %0\n\t"
            "add $16, %1\n\t"
            "add $16, %2\n\t"
            "dec %3\n\t"
            "jnz 1b\n\t"
            : "+r"(dst), "+r"(a), "+r"(b), "+r"(blocks)
            : "r"(it_vec), "r"(t_vec), "r"(alpha_mask)
            : "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", "xmm7", "cc", "memory"
        );
    }
    usize rem = count & 3U;
    for (usize i = 0; i < rem; i++) {
        u32 pa = a[i];
        u32 pb = b[i];
        u32 rb = (((pa & 0x00FF00FFU) * it) + ((pb & 0x00FF00FFU) * t256)) >> 8;
        u32 g  = (((pa & 0x0000FF00U) * it) + ((pb & 0x0000FF00U) * t256)) >> 8;
        dst[i] = 0xFF000000U | (rb & 0x00FF00FFU) | (g & 0x0000FF00U);
    }
}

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

void gfx_blit_rgb565_rrect(i32 x, i32 y, i32 w, i32 h, i32 r, const u16 *src, i32 sw, i32 sh) {
    if (!src || w <= 0 || h <= 0 || sw <= 0 || sh <= 0) return;
    Rect c = rect_intersect((Rect){ x, y, w, h }, g_clip);
    if (c.w <= 0 || c.h <= 0) return;

    float fcx = (float)x + (float)w * 0.5f;
    float fcy = (float)y + (float)h * 0.5f;
    float hw = (float)w * 0.5f;
    float hh = (float)h * 0.5f;
    float fr = (float)(r < 0 ? 0 : r);
    i32 max_r = (w < h ? w : h) / 2;
    if (r > max_r) { r = max_r; fr = (float)r; }

    /* Bilinear RGB565 cover scaling into rounded box */
    float sx_ratio = (float)sw / (float)w;
    float sy_ratio = (float)sh / (float)h;
    float sc = sx_ratio < sy_ratio ? sx_ratio : sy_ratio;
    float ox = ((float)sw - (float)w * sc) * 0.5f;
    float oy = ((float)sh - (float)h * sc) * 0.5f;

    for (i32 py = c.y; py < c.y + c.h; py++) {
        float sy = oy + ((float)(py - y) + 0.5f) * sc - 0.5f;
        if (sy < 0.0f) sy = 0.0f;
        if (sy > (float)(sh - 1)) sy = (float)(sh - 1);
        i32 y0 = (i32)sy;
        i32 y1 = y0 + 1 < sh ? y0 + 1 : y0;
        u32 fy = (u32)((sy - (float)y0) * 256.0f);
        u32 ify = 256U - fy;
        const u16 *r0 = src + (usize)y0 * sw;
        const u16 *r1 = src + (usize)y1 * sw;
        u32 *dst = g_backbuf + (usize)py * g_fb_w;
        bool in_cy = (r > 0) && (py < y + r || py >= y + h - r);
        float pfy = (float)py + 0.5f;

        for (i32 px = c.x; px < c.x + c.w; px++) {
            u32 cov_a = 255U;
            if (in_cy && (px < x + r || px >= x + w - r)) {
                float d = sdf_rrect((float)px + 0.5f, pfy, fcx, fcy, hw, hh, fr);
                float cov = f_clamp01(0.5f - d);
                if (cov <= 0.0f) continue;
                cov_a = (u32)(cov * 255.0f);
            }
            float sx = ox + ((float)(px - x) + 0.5f) * sc - 0.5f;
            if (sx < 0.0f) sx = 0.0f;
            if (sx > (float)(sw - 1)) sx = (float)(sw - 1);
            i32 x0 = (i32)sx;
            i32 x1 = x0 + 1 < sw ? x0 + 1 : x0;
            u32 fx = (u32)((sx - (float)x0) * 256.0f);
            u32 ifx = 256U - fx;

            u16 p00 = r0[x0], p10 = r0[x1], p01 = r1[x0], p11 = r1[x1];
            u32 w00 = (ifx * ify) >> 8, w10 = (fx * ify) >> 8;
            u32 w01 = (ifx * fy) >> 8,  w11 = (fx * fy) >> 8;

            u32 cr = ((((p00 >> 11) & 0x1FU) * 255U / 31U) * w00 +
                      (((p10 >> 11) & 0x1FU) * 255U / 31U) * w10 +
                      (((p01 >> 11) & 0x1FU) * 255U / 31U) * w01 +
                      (((p11 >> 11) & 0x1FU) * 255U / 31U) * w11) >> 8;
            u32 cg = ((((p00 >> 5) & 0x3FU) * 255U / 63U) * w00 +
                      (((p10 >> 5) & 0x3FU) * 255U / 63U) * w10 +
                      (((p01 >> 5) & 0x3FU) * 255U / 63U) * w01 +
                      (((p11 >> 5) & 0x3FU) * 255U / 63U) * w11) >> 8;
            u32 cb = (((p00 & 0x1FU) * 255U / 31U) * w00 +
                      ((p10 & 0x1FU) * 255U / 31U) * w10 +
                      ((p01 & 0x1FU) * 255U / 31U) * w01 +
                      ((p11 & 0x1FU) * 255U / 31U) * w11) >> 8;
            u32 col = 0xFF000000U | (cr << 16) | (cg << 8) | cb;
            dst[px] = (cov_a >= 255U) ? col : blend_over(dst[px], col, cov_a);
        }
    }
}

void gfx_blit_premul_surface(i32 dx, i32 dy, i32 w, i32 h, const u32 *src, i32 src_stride) {
    if (!src || w <= 0 || h <= 0 || src_stride <= 0) return;
    Rect c = rect_intersect((Rect){ dx, dy, w, h }, g_clip);
    if (c.w <= 0 || c.h <= 0) return;
    for (i32 py = c.y; py < c.y + c.h; py++) {
        i32 sy = py - dy;
        const u32 *srow = src + (usize)sy * (usize)src_stride + (c.x - dx);
        u32 *drow = g_backbuf + (usize)py * g_fb_w + c.x;
        for (i32 i = 0; i < c.w; i++) {
            u32 sp = srow[i];
            u32 sa = (sp >> 24) & 0xFFU;
            if (sa == 0) continue;
            if (sa == 255) {
                drow[i] = sp;
                continue;
            }
            u32 dp = drow[i];
            u32 inv = 255U - sa;
            u32 dr = (((dp >> 16) & 0xFFU) * inv + 128U) >> 8;
            u32 dg = (((dp >> 8)  & 0xFFU) * inv + 128U) >> 8;
            u32 db = (( dp        & 0xFFU) * inv + 128U) >> 8;
            u32 sr = ((sp >> 16) & 0xFFU) + dr;
            u32 sg = ((sp >> 8)  & 0xFFU) + dg;
            u32 sb = ( sp        & 0xFFU) + db;
            if (sr > 255U) sr = 255U;
            if (sg > 255U) sg = 255U;
            if (sb > 255U) sb = 255U;
            drow[i] = 0xFF000000U | (sr << 16) | (sg << 8) | sb;
        }
    }
}

static void blit_rect_to_hw(volatile u32 *dst_fb, Rect dirty) {
    if (!dst_fb) return;
    Rect c = rect_intersect(dirty, (Rect){ 0, 0, (i32)g_fb_w, (i32)g_fb_h });
    if (c.w <= 0 || c.h <= 0) return;
    if (g_fb_format == OLIVE_FB_BGRX) {
        bool used_nt = false;
        for (i32 y = c.y; y < c.y + c.h; y++) {
            volatile u32 *dst = dst_fb + (usize)y * g_fb_stride + c.x;
            const u32 *src = g_backbuf + (usize)y * g_fb_w + c.x;
            i32 n = c.w;
            if (n >= 16) {
                while (n > 0 && (((u64)(usize)dst) & 15ULL) != 0ULL) {
                    *dst++ = *src++;
                    n--;
                }
                while (n >= 16) {
                    __asm__ volatile(
                        "movdqu   (%1), %%xmm0\n\t"
                        "movdqu 16(%1), %%xmm1\n\t"
                        "movdqu 32(%1), %%xmm2\n\t"
                        "movdqu 48(%1), %%xmm3\n\t"
                        "movntdq %%xmm0,   (%0)\n\t"
                        "movntdq %%xmm1, 16(%0)\n\t"
                        "movntdq %%xmm2, 32(%0)\n\t"
                        "movntdq %%xmm3, 48(%0)\n\t"
                        :: "r"(dst), "r"(src)
                        : "xmm0", "xmm1", "xmm2", "xmm3", "memory"
                    );
                    dst += 16;
                    src += 16;
                    n -= 16;
                    used_nt = true;
                }
            }
            while (n >= 4) {
                __asm__ volatile(
                    "movdqu (%1), %%xmm0\n\t"
                    "movdqu %%xmm0, (%0)\n\t"
                    :: "r"(dst), "r"(src) : "xmm0", "memory"
                );
                dst += 4;
                src += 4;
                n -= 4;
            }
            while (n--) *dst++ = *src++;
        }
        if (used_nt) {
            __asm__ volatile("sfence" ::: "memory");
        }
    } else {
        for (i32 y = c.y; y < c.y + c.h; y++) {
            volatile u32 *dst = dst_fb + (usize)y * g_fb_stride + c.x;
            const u32 *src = g_backbuf + (usize)y * g_fb_w + c.x;
            for (i32 i = 0; i < c.w; i++) {
                u32 p = src[i];
                dst[i] = (p & 0xFF00FF00U) | ((p & 0x00FF0000U) >> 16) | ((p & 0x000000FFU) << 16);
            }
        }
    }
}

void gfx_present(Rect dirty) {
    blit_rect_to_hw(g_fb_hw_buf[g_front_buf], dirty);
}

void gfx_hw_clear_back_fb(u32 argb) {
    if (!(g_gpu_info.flags & OLIVE_GPU_FLAG_HW_BLIT) || !g_hw_flip_active) return;
    OliveGpuBlitReq req;
    g_memset(&req, 0, sizeof(req));
    req.dst_surf = (1U - g_front_buf) ? OLIVE_GPU_SURF_FB1 : OLIVE_GPU_SURF_FB0;
    req.width = g_fb_w;
    req.height = g_fb_h;
    req.color_argb = argb;
    (void)sys_gpu_ctl(INIT_CAP_SYSINFO, OLIVE_GPU_OP_BLIT_FILL, (u64)&req, 0);
}

void gfx_present_vsync(Rect dirty) {
    if (g_hw_flip_active) {
        gfx_present_frame(dirty);
        return;
    }
    if (g_gpu_info.flags & OLIVE_GPU_FLAG_VBLANK) {
        (void)sys_gpu_ctl(INIT_CAP_SYSINFO, OLIVE_GPU_OP_WAIT_VBLANK, 0, 0);
    }
    gfx_present(dirty);
}

void gfx_enable_hw_flip(volatile u32 *fb1_hw) {
    g_fb_hw_buf[1] = fb1_hw;
    g_hw_flip_active = (fb1_hw != NULL);
    g_front_buf = 0;
    Rect full = { 0, 0, (i32)g_fb_w, (i32)g_fb_h };
    g_buf_dirty[0] = full;
    g_buf_dirty[1] = full;
}

bool gfx_hw_flip_active(void) {
    return g_hw_flip_active;
}

void gfx_present_frame(Rect dirty) {
    if (!g_hw_flip_active) {
        blit_rect_to_hw(g_fb_hw_buf[0], dirty);
        return;
    }
    g_buf_dirty[0] = rect_union(g_buf_dirty[0], dirty);
    g_buf_dirty[1] = rect_union(g_buf_dirty[1], dirty);
    u32 back = 1U - g_front_buf;
    blit_rect_to_hw(g_fb_hw_buf[back], g_buf_dirty[back]);
    g_buf_dirty[back] = (Rect){ 0, 0, 0, 0 };
    if (syscall4(SYS_GPU_CTL, INIT_CAP_SYSINFO, OLIVE_GPU_OP_FLIP, back, 0) == OLIVE_OK) {
        g_front_buf = back;
        g_fb_hw = g_fb_hw_buf[back];
    } else {
        g_hw_flip_active = false;
        g_front_buf = 0;
        g_fb_hw = g_fb_hw_buf[0];
        blit_rect_to_hw(g_fb_hw_buf[0], (Rect){ 0, 0, (i32)g_fb_w, (i32)g_fb_h });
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
        u64 solid64 = ((u64)solid << 32) | solid;
        for (i32 py = c.y; py < c.y + c.h; py++) {
            u32 *row = g_backbuf + (usize)py * g_fb_w + c.x;
            i32 n = c.w;
            while (n >= 2) { *(u64 *)row = solid64; row += 2; n -= 2; }
            if (n) *row = solid;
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

void gfx_stroke_rrect_thick(i32 x, i32 y, i32 w, i32 h, i32 r, i32 thick, u32 argb) {
    for (i32 i = 0; i < thick; i++) {
        gfx_stroke_rrect(x + i, y + i, w - 2 * i, h - 2 * i, r > i ? r - i : 0, argb);
    }
}

/* Fast 9-slice soft Gaussian drop shadow (zero sqrtss along straight edges!) */
void gfx_draw_shadow_ex(i32 x, i32 y, i32 w, i32 h, i32 r, i32 spread, u8 max_alpha, i32 off_y) {
    if (spread <= 0 || max_alpha == 0) return;
    if (spread > 64) spread = 64;
    i32 sy = y + off_y;
    Rect outer = { x - spread, sy - spread, w + spread * 2, h + spread * 2 };
    Rect c = rect_intersect(outer, g_clip);
    if (c.w <= 0 || c.h <= 0) return;

    u32 sh_rgb = g_th ? g_th->glass_shadow : 0x000000;
    u8 lut[65];
    float inv_s = 1.0f / (float)spread;
    for (i32 i = 0; i <= spread; i++) {
        float t = 1.0f - (float)i * inv_s;
        float g = t * t * (0.65f + 0.35f * t); /* smooth silky Gaussian-like falloff */
        lut[i] = (u8)((float)max_alpha * g);
    }

    i32 ix0 = x + r;
    i32 ix1 = x + w - r;
    i32 iy0 = sy + r;
    i32 iy1 = sy + h - r;

    /* Top & bottom straight bands */
    i32 bx0 = ix0 > c.x ? ix0 : c.x;
    i32 bx1 = ix1 < c.x + c.w ? ix1 : c.x + c.w;
    if (bx1 > bx0) {
        for (i32 d = 1; d <= spread; d++) {
            u32 a = lut[d];
            if (!a) break;
            i32 ty = sy - d;
            if (ty >= c.y && ty < c.y + c.h) {
                u32 *row = g_backbuf + (usize)ty * g_fb_w;
                for (i32 px = bx0; px < bx1; px++) row[px] = blend_over(row[px], sh_rgb, a);
            }
            i32 by = sy + h - 1 + d;
            if (by >= c.y && by < c.y + c.h) {
                u32 *row = g_backbuf + (usize)by * g_fb_w;
                for (i32 px = bx0; px < bx1; px++) row[px] = blend_over(row[px], sh_rgb, a);
            }
        }
    }

    /* Left & right straight bands */
    i32 by0 = iy0 > c.y ? iy0 : c.y;
    i32 by1 = iy1 < c.y + c.h ? iy1 : c.y + c.h;
    if (by1 > by0) {
        for (i32 py = by0; py < by1; py++) {
            u32 *row = g_backbuf + (usize)py * g_fb_w;
            for (i32 d = 1; d <= spread; d++) {
                u32 a = lut[d];
                if (!a) break;
                i32 lx = x - d;
                if (lx >= c.x && lx < c.x + c.w) row[lx] = blend_over(row[lx], sh_rgb, a);
                i32 rx = x + w - 1 + d;
                if (rx >= c.x && rx < c.x + c.w) row[rx] = blend_over(row[rx], sh_rgb, a);
            }
        }
    }

    /* 4 corner quadrants using exact SDF */
    float cx = (float)x + (float)w * 0.5f;
    float cy = (float)sy + (float)h * 0.5f;
    float hw = (float)w * 0.5f;
    float hh = (float)h * 0.5f;
    float fr = (float)r;
    i32 cs = r + spread;

    Rect corners[4] = {
        { x - spread, sy - spread, cs, cs },
        { x + w - r,  sy - spread, cs, cs },
        { x - spread, sy + h - r,  cs, cs },
        { x + w - r,  sy + h - r,  cs, cs },
    };
    for (int q = 0; q < 4; q++) {
        Rect qr = rect_intersect(corners[q], c);
        for (i32 py = qr.y; py < qr.y + qr.h; py++) {
            float fy = (float)py + 0.5f;
            u32 *row = g_backbuf + (usize)py * g_fb_w;
            for (i32 px = qr.x; px < qr.x + qr.w; px++) {
                float d = sdf_rrect((float)px + 0.5f, fy, cx, cy, hw, hh, fr);
                if (d <= 0.0f || d >= (float)spread) continue;
                i32 idx = (i32)d;
                if (idx > spread) idx = spread;
                u32 a = lut[idx];
                if (a) row[px] = blend_over(row[px], sh_rgb, a);
            }
        }
    }
}

void gfx_draw_shadow(i32 x, i32 y, i32 w, i32 h, i32 r, i32 spread, u8 max_alpha) {
    gfx_draw_shadow_ex(x, y, w, h, r, spread, max_alpha, 6);
}

void gfx_frost_rrect(i32 x, i32 y, i32 w, i32 h, i32 r, u32 tint_argb) {
    if (w <= 0 || h <= 0) return;
    if (!g_wallblur) {
        gfx_fill_rrect(x, y, w, h, r, (tint_argb & 0x00FFFFFFU) | (232U << 24));
        return;
    }
    i32 max_r = (w < h ? w : h) / 2;
    if (r < 0) r = 0;
    if (r > max_r) r = max_r;

    Rect c = rect_intersect((Rect){ x, y, w, h }, g_clip);
    if (c.w <= 0 || c.h <= 0) return;

    u32 ta = (tint_argb >> 24) & 0xFFU;
    u32 trgb = tint_argb & 0x00FFFFFFU;
    u32 ia = 255U - ta;
    u32 sr_pre = ((trgb >> 16) & 0xFFU) * ta + 128U;
    u32 sg_pre = ((trgb >> 8) & 0xFFU) * ta + 128U;
    u32 sb_pre = (trgb & 0xFFU) * ta + 128U;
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
                u32 bp = blur[px];
                u32 br = (sr_pre + ((bp >> 16) & 0xFFU) * ia) >> 8;
                u32 bg = (sg_pre + ((bp >> 8) & 0xFFU) * ia) >> 8;
                u32 bb = (sb_pre + (bp & 0xFFU) * ia) >> 8;
                dst[px] = 0xFF000000U | (br << 16) | (bg << 8) | bb;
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
    bool light = g_th && g_th->is_light;
    i32 sheen_h = (h * 9) / 20;
    if (sheen_h > 0 && w > 2) {
        gfx_fill_rrect_vgrad(x + 1, y + 1, w - 2, sheen_h, r > 1 ? r - 1 : 0,
                             light ? ARGB(68, 255, 255, 255) : ARGB(26, 255, 255, 255),
                             ARGB(0, 255, 255, 255));
    }
    gfx_stroke_rrect(x, y, w, h, r, g_th ? g_th->glass_border : ARGB(42, 255, 255, 255));
    if (w > r * 2 + 2) {
        gfx_hline(x + r, y, w - 2 * r, g_th ? g_th->glass_hi : ARGB(70, 255, 255, 255));
    }
}

void gfx_draw_glass_panel(i32 x, i32 y, i32 w, i32 h, i32 r, u32 tint_argb, u32 border_argb, u32 top_spec_argb) {
    gfx_fill_rrect(x, y, w, h, r, tint_argb);
    gfx_fill_rrect_vgrad(x + 1, y + 1, w - 2, h / 2, r > 1 ? r - 1 : 0,
                         ARGB(g_th && g_th->is_light ? 44 : 18, 255, 255, 255), ARGB(0, 255, 255, 255));
    gfx_stroke_rrect(x, y, w, h, r, border_argb);
    if (w > r * 2 + 4) {
        gfx_hline(x + r, y, w - 2 * r, top_spec_argb);
    }
}

void ui_card(i32 x, i32 y, i32 w, i32 h) {
    gfx_fill_rrect(x, y, w, h, 12, g_th->card_bg);
    bool light = g_th->is_light;
    i32 sheen_h = (h * 2) / 5;
    if (sheen_h > 0 && w > 2) {
        gfx_fill_rrect_vgrad(x + 1, y + 1, w - 2, sheen_h, 11,
                             light ? ARGB(55, 255, 255, 255) : ARGB(15, 255, 255, 255),
                             ARGB(0, 255, 255, 255));
    }
    gfx_stroke_rrect(x, y, w, h, 12, g_th->border_subtle);
    if (w > 24) {
        gfx_hline(x + 12, y, w - 24, light ? ARGB(180, 255, 255, 255) : ARGB(44, 255, 255, 255));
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
    if (dir == 0) {
        gfx_draw_line(cx + h / 2, cy - h, cx - h / 2, cy, argb, thick);
        gfx_draw_line(cx - h / 2, cy, cx + h / 2, cy + h, argb, thick);
    } else if (dir == 1) {
        gfx_draw_line(cx - h / 2, cy - h, cx + h / 2, cy, argb, thick);
        gfx_draw_line(cx + h / 2, cy, cx - h / 2, cy + h, argb, thick);
    } else if (dir == 2) {
        gfx_draw_line(cx - h, cy + h / 2, cx, cy - h / 2, argb, thick);
        gfx_draw_line(cx, cy - h / 2, cx + h, cy + h / 2, argb, thick);
    } else {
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
    u32 dark = ARGB(255, 22, 34, 16);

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

/* ---- Theme-Harmonized Glass-Enamel Icon System ---- */

typedef struct {
    u32 tile_top;
    u32 tile_bot;
    u32 tile_border;
    u32 tile_spec;
    u32 well_bg;
    u32 paper;
    u32 paper_shade;
    u32 paper_ink;
    u32 ink;
    u32 ink_soft;
    u32 primary;
    u32 primary_deep;
    u32 teal;
    u32 sky;
    u32 gold;
    u32 coral;
    u32 violet;
    u32 sage;
    u8  glow_alpha;
    u8  sheen_alpha;
    u8  is_light;
    u8  pad;
} ThemeIconPalette;

static const ThemeIconPalette g_icon_pal[THEME_COUNT] = {
    [THEME_OBSIDIAN] = { /* Olive Grove — warm botanical dark enamel */
        .tile_top     = RGB(36, 48, 38),
        .tile_bot     = RGB(17, 25, 19),
        .tile_border  = ARGB(68, 212, 234, 186),
        .tile_spec    = ARGB(96, 236, 248, 218),
        .well_bg      = RGB(12, 18, 14),
        .paper        = RGB(240, 244, 232),
        .paper_shade  = RGB(202, 214, 186),
        .paper_ink    = RGB(42, 54, 34),
        .ink          = RGB(238, 244, 228),
        .ink_soft     = RGB(172, 188, 158),
        .primary      = RGB(170, 218, 96),
        .primary_deep = RGB(86, 128, 44),
        .teal         = RGB(74, 200, 168),
        .sky          = RGB(104, 184, 218),
        .gold         = RGB(234, 192, 86),
        .coral        = RGB(232, 118, 96),
        .violet       = RGB(164, 150, 214),
        .sage         = RGB(144, 186, 132),
        .glow_alpha   = 82,
        .sheen_alpha  = 34,
        .is_light     = 0,
    },
    [THEME_SLATE] = { /* Midnight Aurora — crisp alpine indigo glass */
        .tile_top     = RGB(32, 42, 70),
        .tile_bot     = RGB(14, 20, 38),
        .tile_border  = ARGB(72, 186, 216, 255),
        .tile_spec    = ARGB(102, 214, 234, 255),
        .well_bg      = RGB(9, 14, 26),
        .paper        = RGB(236, 244, 255),
        .paper_shade  = RGB(194, 214, 244),
        .paper_ink    = RGB(28, 40, 68),
        .ink          = RGB(236, 242, 252),
        .ink_soft     = RGB(158, 178, 210),
        .primary      = RGB(96, 186, 255),
        .primary_deep = RGB(44, 102, 204),
        .teal         = RGB(64, 214, 200),
        .sky          = RGB(130, 164, 252),
        .gold         = RGB(240, 202, 104),
        .coral        = RGB(240, 112, 122),
        .violet       = RGB(178, 134, 248),
        .sage         = RGB(114, 212, 174),
        .glow_alpha   = 86,
        .sheen_alpha  = 38,
        .is_light     = 0,
    },
    [THEME_AMBER] = { /* Desert Dusk — warm espresso & terracotta bronze */
        .tile_top     = RGB(52, 34, 32),
        .tile_bot     = RGB(24, 14, 16),
        .tile_border  = ARGB(68, 246, 212, 180),
        .tile_spec    = ARGB(94, 255, 230, 198),
        .well_bg      = RGB(18, 11, 11),
        .paper        = RGB(250, 240, 226),
        .paper_shade  = RGB(224, 200, 176),
        .paper_ink    = RGB(56, 36, 26),
        .ink          = RGB(248, 238, 224),
        .ink_soft     = RGB(198, 172, 150),
        .primary      = RGB(244, 172, 78),
        .primary_deep = RGB(166, 86, 40),
        .teal         = RGB(114, 190, 164),
        .sky          = RGB(144, 182, 218),
        .gold         = RGB(248, 208, 104),
        .coral        = RGB(236, 106, 86),
        .violet       = RGB(196, 136, 174),
        .sage         = RGB(154, 192, 118),
        .glow_alpha   = 84,
        .sheen_alpha  = 34,
        .is_light     = 0,
    },
    [THEME_IVORY] = { /* Ivory Terrace — sunlit Mediterranean porcelain glass */
        .tile_top     = RGB(254, 252, 247),
        .tile_bot     = RGB(234, 229, 218),
        .tile_border  = ARGB(46, 56, 62, 44),
        .tile_spec    = ARGB(235, 255, 255, 255),
        .well_bg      = RGB(42, 48, 36),
        .paper        = RGB(255, 254, 250),
        .paper_shade  = RGB(224, 218, 204),
        .paper_ink    = RGB(44, 52, 36),
        .ink          = RGB(36, 44, 30),
        .ink_soft     = RGB(94, 104, 82),
        .primary      = RGB(90, 130, 50),
        .primary_deep = RGB(62, 92, 34),
        .teal         = RGB(44, 142, 124),
        .sky          = RGB(54, 122, 184),
        .gold         = RGB(196, 138, 30),
        .coral        = RGB(202, 76, 62),
        .violet       = RGB(122, 90, 168),
        .sage         = RGB(112, 148, 84),
        .glow_alpha   = 44,
        .sheen_alpha  = 78,
        .is_light     = 1,
    },
};

static const ThemeIconPalette *icon_pal(void) {
    int tid = (int)g_theme_id;
    if (tid < 0 || tid >= THEME_COUNT) tid = 0;
    return &g_icon_pal[tid];
}

/* Blend an SDF-clipped soft radial chromatic bloom inside a rounded squircle tile */
static void draw_tile_glow(i32 x, i32 y, i32 size, i32 r, float fx, float fy, float rad, u32 rgb, u8 max_a) {
    if (max_a == 0 || rad <= 1.0f) return;
    Rect c = rect_intersect((Rect){ x, y, size, size }, g_clip);
    if (c.w <= 0 || c.h <= 0) return;
    float cx = (float)x + (float)size * 0.5f;
    float cy = (float)y + (float)size * 0.5f;
    float hs = (float)size * 0.5f;
    float fr = (float)r;
    float inv_rad = 1.0f / rad;

    for (i32 py = c.y; py < c.y + c.h; py++) {
        float pyf = (float)py + 0.5f;
        float dy = pyf - fy;
        u32 *row = g_backbuf + (usize)py * g_fb_w;
        for (i32 px = c.x; px < c.x + c.w; px++) {
            float pxf = (float)px + 0.5f;
            float dx = pxf - fx;
            float dist = f_sqrt(dx * dx + dy * dy) * inv_rad;
            if (dist >= 1.0f) continue;
            float d = sdf_rrect(pxf, pyf, cx, cy, hs, hs, fr);
            float cov = f_clamp01(0.5f - d);
            if (cov <= 0.0f) continue;
            float t = 1.0f - dist;
            u32 a = (u32)((float)max_a * t * t * cov);
            if (a) row[px] = blend_over(row[px], rgb, a);
        }
    }
}

static void draw_icon_tile(i32 x, i32 y, i32 size, i32 r, u32 glow_rgb, bool tinted) {
    const ThemeIconPalette *p = icon_pal();
    u32 top = tinted ? lerp_rgb(p->tile_top, glow_rgb, p->is_light ? 42 : 52) : p->tile_top;
    u32 bot = tinted ? lerp_rgb(p->tile_bot, glow_rgb, p->is_light ? 22 : 26) : p->tile_bot;
    gfx_fill_rrect_vgrad(x, y, size, size, r, top, bot);
    draw_tile_glow(x, y, size, r,
                   (float)x + (float)size * 0.50f,
                   (float)y + (float)size * 0.34f,
                   (float)size * 0.68f,
                   glow_rgb, p->glow_alpha);
    gfx_fill_rrect_vgrad(x + 1, y + 1, size - 2, (size * 44) / 100, r > 1 ? r - 1 : 0,
                         ARGB(p->sheen_alpha, 255, 255, 255), ARGB(0, 255, 255, 255));
    gfx_stroke_rrect(x, y, size, size, r, p->tile_border);
    if (size > r * 2 + 4) {
        gfx_hline(x + r, y + 1, size - 2 * r, p->tile_spec);
        gfx_hline(x + r, y + size - 2, size - 2 * r, p->is_light ? ARGB(28, 40, 34, 24) : ARGB(52, 0, 0, 0));
    }
}

void gfx_draw_dock_power_icon(i32 x, i32 y, i32 size) {
    const ThemeIconPalette *p = icon_pal();
    i32 r = (i32)((float)size * 0.27f);
    u32 top = p->is_light ? lerp_rgb(p->tile_top, p->coral, 58) : lerp_rgb(p->tile_top, p->coral, 148);
    u32 bot = p->is_light ? lerp_rgb(p->tile_bot, p->coral, 36) : lerp_rgb(p->tile_bot, p->coral, 96);
    gfx_fill_rrect_vgrad(x, y, size, size, r, top, bot);
    draw_tile_glow(x, y, size, r, (float)x + (float)size * 0.5f, (float)y + (float)size * 0.32f,
                   (float)size * 0.65f, p->coral, p->is_light ? 48 : 88);
    gfx_fill_rrect_vgrad(x + 1, y + 1, size - 2, (size * 44) / 100, r > 1 ? r - 1 : 0,
                         ARGB(p->sheen_alpha, 255, 255, 255), ARGB(0, 255, 255, 255));
    gfx_stroke_rrect(x, y, size, size, r, p->is_light ? ARGB(80, 180, 62, 52) : ARGB(84, 255, 192, 182));
    if (size > r * 2 + 4) gfx_hline(x + r, y + 1, size - 2 * r, p->tile_spec);
    gfx_draw_power_icon_sz(x + size / 2, y + size / 2, (i32)((float)size * 0.44f),
                           p->is_light ? p->coral : RGB(255, 246, 242));
}

void gfx_draw_launcher_icon(i32 x, i32 y, i32 size) {
    const ThemeIconPalette *p = icon_pal();
    i32 r = (i32)((float)size * 0.27f);
    draw_icon_tile(x, y, size, r, p->primary, false);
    u32 dot_cols[9] = {
        p->primary, p->teal,   p->sky,
        p->gold,    p->ink,    p->sage,
        p->coral,   p->violet, p->primary,
    };
    i32 d = (i32)((float)size * 0.135f);
    if (d < 4) d = 4;
    i32 gap = (i32)((float)size * 0.085f);
    i32 tot = 3 * d + 2 * gap;
    i32 ox = x + (size - tot) / 2;
    i32 oy = y + (size - tot) / 2;
    for (int gy = 0; gy < 3; gy++) {
        for (int gx = 0; gx < 3; gx++) {
            gfx_fill_rrect(ox + gx * (d + gap), oy + gy * (d + gap), d, d, d / 3 + 1, dot_cols[gy * 3 + gx]);
        }
    }
}

void gfx_draw_shield_icon(i32 cx, i32 cy, i32 size, u32 col) {
    float s = (float)size / 32.0f;
    float px[6] = { 0.0f, 12.0f * s, 11.0f * s, 0.0f, -11.0f * s, -12.0f * s };
    float py[6] = { -14.0f * s, -9.0f * s, 4.0f * s, 14.0f * s, 4.0f * s, -9.0f * s };
    gfx_fill_polygon_aa(px, py, 6, cx, cy, col);
    u32 ck = icon_pal()->is_light ? RGB(255, 255, 255) : RGB(24, 30, 22);
    gfx_draw_line(cx - (i32)(4.0f * s), cy + (i32)(1.0f * s),
                  cx - (i32)(1.0f * s), cy + (i32)(4.0f * s), ck, size >= 28 ? 2 : 1);
    gfx_draw_line(cx - (i32)(1.0f * s), cy + (i32)(4.0f * s),
                  cx + (i32)(5.0f * s), cy - (i32)(3.0f * s), ck, size >= 28 ? 2 : 1);
}

void gfx_draw_app_icon(AppId id, i32 x, i32 y, i32 size) {
    const ThemeIconPalette *p = icon_pal();
    float s = (float)size / 48.0f;
    i32 r = (i32)((float)size * 0.27f);
    i32 stroke_t = (i32)(2.8f * s);
    if (stroke_t < 2) stroke_t = 2;
    i32 cx = x + size / 2;
    i32 cy = y + size / 2;

    switch (id) {
    case APP_TERMINAL: {
        draw_icon_tile(x, y, size, r, p->primary, false);
        /* Recessed inner console well */
        i32 pad = (i32)(7.0f * s);
        gfx_fill_rrect(x + pad, y + pad, size - 2 * pad, size - 2 * pad, (i32)(7.0f * s), p->well_bg);
        gfx_stroke_rrect(x + pad, y + pad, size - 2 * pad, size - 2 * pad, (i32)(7.0f * s),
                         ARGB(54, (p->primary >> 16) & 0xFFU, (p->primary >> 8) & 0xFFU, p->primary & 0xFFU));
        /* Crisp chevron > */
        i32 x0 = x + (i32)(14.5f * s);
        i32 xm = x + (i32)(22.5f * s);
        i32 yt = y + (i32)(18.0f * s);
        i32 ym = y + (i32)(24.5f * s);
        i32 yb = y + (i32)(31.0f * s);
        gfx_draw_line(x0, yt, xm, ym, p->primary, stroke_t);
        gfx_draw_line(xm, ym, x0, yb, p->primary, stroke_t);
        /* Prompt underscore bar */
        i32 uw = (i32)(9.5f * s);
        i32 uh = (i32)(2.8f * s);
        if (uh < 2) uh = 2;
        gfx_fill_rrect(x + (i32)(25.0f * s), yb - uh + 1, uw, uh, 1, p->is_light ? RGB(236, 244, 224) : p->ink);
        break;
    }
    case APP_MONITOR: {
        draw_icon_tile(x, y, size, r, p->teal, true);
        /* Subtle horizontal telemetry grid lines */
        u32 grid = p->is_light ? ARGB(34, 44, 96, 86) : ARGB(34, 255, 255, 255);
        for (int g = 1; g <= 3; g++) {
            gfx_hline(x + (i32)(8 * s), y + (i32)((12.0f + g * 8.0f) * s), size - (i32)(16 * s), grid);
        }
        /* ECG / performance pulse wave */
        static const float pts_x[6] = { 0.16f, 0.34f, 0.43f, 0.55f, 0.65f, 0.84f };
        static const float pts_y[6] = { 0.56f, 0.56f, 0.28f, 0.74f, 0.46f, 0.46f };
        for (int i = 0; i < 5; i++) {
            gfx_draw_line(x + (i32)((float)size * pts_x[i]),
                          y + (i32)((float)size * pts_y[i]),
                          x + (i32)((float)size * pts_x[i + 1]),
                          y + (i32)((float)size * pts_y[i + 1]),
                          p->teal, stroke_t);
        }
        fill_circle_f((float)x + (float)size * 0.43f, (float)y + (float)size * 0.28f, 2.5f * s, p->primary);
        break;
    }
    case APP_FILES: {
        draw_icon_tile(x, y, size, r, p->sky, true);
        i32 fx = x + (i32)(9.0f * s);
        i32 fw = (i32)(30.0f * s);
        i32 fr = (i32)(4.5f * s);
        if (fr < 2) fr = 2;
        /* Back tab */
        gfx_fill_rrect(fx, y + (i32)(13.0f * s), (i32)(13.5f * s), (i32)(8.0f * s), fr, p->sky);
        gfx_fill_rrect(fx, y + (i32)(17.0f * s), fw, (i32)(19.0f * s), fr, lerp_rgb(p->sky, p->paper, 52));
        /* Peek-out paper sheet */
        gfx_fill_rrect(fx + (i32)(3.0f * s), y + (i32)(16.5f * s), fw - (i32)(6.0f * s), (i32)(12.0f * s),
                       fr > 1 ? fr - 1 : 1, p->paper);
        /* Sculpted front pocket */
        u32 ftop = lerp_rgb(p->sky, p->paper, p->is_light ? 40 : 120);
        u32 fbot = lerp_rgb(p->sky, p->tile_bot, p->is_light ? 12 : 48);
        gfx_fill_rrect_vgrad(fx, y + (i32)(20.5f * s), fw, (i32)(17.5f * s), fr, ftop, fbot);
        gfx_hline(fx + fr, y + (i32)(21.5f * s), fw - 2 * fr, ARGB(140, 255, 255, 255));
        /* Minimal latch bar */
        gfx_fill_rrect(cx - (i32)(5.5f * s), y + (i32)(28.0f * s), (i32)(11.0f * s), (i32)(2.6f * s), 1,
                       ARGB(150, 255, 255, 255));
        break;
    }
    case APP_NOTES: {
        draw_icon_tile(x, y, size, r, p->gold, true);
        i32 px = x + (i32)(11.5f * s);
        i32 py = y + (i32)(9.0f * s);
        i32 pw = (i32)(25.0f * s);
        i32 ph = (i32)(30.0f * s);
        i32 pr = (i32)(4.5f * s);
        if (pr < 2) pr = 2;
        gfx_fill_rrect_vgrad(px, py, pw, ph, pr, p->paper, p->paper_shade);
        /* Top binding band */
        gfx_fill_rrect(px, py, pw, (i32)(6.5f * s), pr, p->gold);
        gfx_fill_rect(px, py + (i32)(3.5f * s), pw, (i32)(3.5f * s), p->gold);
        gfx_stroke_rrect(px, py, pw, ph, pr, ARGB(52, 90, 68, 28));
        /* Clean ruled lines */
        i32 lx = px + (i32)(4.5f * s);
        i32 lw = pw - (i32)(9.0f * s);
        for (int i = 0; i < 4; i++) {
            i32 ly = py + (i32)((11.5f + i * 4.8f) * s);
            gfx_hline(lx, ly, (i == 3) ? (lw * 2) / 3 : lw, ARGB(96, 110, 92, 56));
        }
        /* Minimal diagonal stylus pen */
        gfx_draw_line(px + pw - (i32)(2.0f * s), py + ph - (i32)(9.0f * s),
                      px + pw + (i32)(4.5f * s), py + ph - (i32)(16.5f * s), p->coral, stroke_t);
        break;
    }
    case APP_CALC: {
        draw_icon_tile(x, y, size, r, p->sage, false);
        i32 dx = x + (i32)(10.0f * s);
        i32 dy = y + (i32)(9.0f * s);
        i32 dw = size - (i32)(20.0f * s);
        i32 dh = (i32)(9.5f * s);
        i32 dr = (i32)(3.2f * s);
        if (dr < 2) dr = 2;
        /* Recessed LCD readout */
        gfx_fill_rrect(dx, dy, dw, dh, dr, p->well_bg);
        gfx_fill_rrect(dx + dw - (i32)(10.0f * s), dy + (i32)(3.4f * s), (i32)(7.0f * s), (i32)(2.6f * s), 1, p->primary);
        /* 2x2 tactile keycaps */
        i32 gap = (i32)(3.5f * s);
        if (gap < 2) gap = 2;
        i32 kw = (dw - gap) / 2;
        i32 kh = (i32)(8.0f * s);
        i32 gy = dy + dh + gap + 1;
        u32 key_bg = p->is_light ? RGB(214, 210, 198) : ARGB(190, 82, 92, 82);
        gfx_fill_rrect(dx, gy, kw, kh, dr, key_bg);
        gfx_fill_rrect(dx + kw + gap, gy, kw, kh, dr, key_bg);
        gfx_fill_rrect(dx, gy + kh + gap, kw, kh, dr, key_bg);
        gfx_fill_rrect(dx + kw + gap, gy + kh + gap, kw, kh, dr, p->primary);
        /* Tiny + and = marks */
        i32 kx = dx + kw / 2, ky = gy + kh / 2;
        gfx_hline(kx - 2, ky, 5, p->ink);
        gfx_vline(kx, ky - 2, 5, p->ink);
        i32 ex = dx + kw + gap + kw / 2, ey = gy + kh + gap + kh / 2;
        gfx_hline(ex - 3, ey - 1, 6, p->is_light ? RGB(255, 255, 255) : p->well_bg);
        gfx_hline(ex - 3, ey + 2, 6, p->is_light ? RGB(255, 255, 255) : p->well_bg);
        break;
    }
    case APP_BROWSER: {
        draw_icon_tile(x, y, size, r, p->sky, true);
        i32 ring_r = (i32)(15.0f * s);
        gfx_fill_circle(cx, cy, ring_r, p->is_light ? ARGB(34, 54, 122, 184) : ARGB(38, 120, 196, 255));
        gfx_stroke_circle(cx, cy, ring_r, p->is_light ? p->sky : ARGB(220, 224, 240, 255));
        /* Cardinal ticks */
        gfx_vline(cx, cy - ring_r + 1, 3, p->ink_soft);
        gfx_vline(cx, cy + ring_r - 3, 3, p->ink_soft);
        gfx_hline(cx - ring_r + 1, cy, 3, p->ink_soft);
        gfx_hline(cx + ring_r - 3, cy, 3, p->ink_soft);
        /* Dual-tone diamond compass needle */
        float tip = 11.2f * s;
        float side = 3.8f * s;
        float nx[3] = { -side, side, tip };
        float ny[3] = { -side, side, -tip };
        float sx[3] = { -side, side, -tip };
        float sy[3] = { -side, side, tip };
        gfx_fill_polygon_aa(nx, ny, 3, cx, cy, p->coral);
        gfx_fill_polygon_aa(sx, sy, 3, cx, cy, p->is_light ? p->paper_ink : p->paper);
        fill_circle_f((float)cx + 0.5f, (float)cy + 0.5f, 2.0f * s, p->paper);
        break;
    }
    case APP_APPEARANCE: {
        draw_icon_tile(x, y, size, r, p->violet, false);
        float orad = 7.4f * s;
        float dr = 7.2f * s;
        fill_circle_f((float)cx - orad, (float)cy - orad * 0.55f, dr, ARGB(225, (p->primary >> 16) & 0xFFU, (p->primary >> 8) & 0xFFU, p->primary & 0xFFU));
        fill_circle_f((float)cx + orad, (float)cy - orad * 0.55f, dr, ARGB(220, (p->sky >> 16) & 0xFFU, (p->sky >> 8) & 0xFFU, p->sky & 0xFFU));
        fill_circle_f((float)cx - orad * 0.55f, (float)cy + orad * 0.85f, dr, ARGB(220, (p->gold >> 16) & 0xFFU, (p->gold >> 8) & 0xFFU, p->gold & 0xFFU));
        fill_circle_f((float)cx + orad * 0.65f, (float)cy + orad * 0.78f, dr * 0.88f, ARGB(215, (p->violet >> 16) & 0xFFU, (p->violet >> 8) & 0xFFU, p->violet & 0xFFU));
        fill_circle_f((float)cx, (float)cy + 0.5f * s, dr * 0.45f, p->paper);
        break;
    }
    case APP_WIFI: {
        draw_icon_tile(x, y, size, r, p->teal, true);
        i32 by = y + (i32)(33.0f * s);
        i32 at = (i32)(3.0f * s);
        if (at < 2) at = 2;
        gfx_draw_arc(cx, by, (i32)(19.0f * s), at, 0.855f, 0.145f, p->is_light ? lerp_rgb(p->teal, p->primary, 76) : p->primary);
        gfx_draw_arc(cx, by, (i32)(12.5f * s), at, 0.855f, 0.145f, p->teal);
        gfx_draw_arc(cx, by, (i32)(6.2f * s), at, 0.855f, 0.145f, p->ink);
        fill_circle_f((float)cx + 0.5f, (float)by - 1.0f * s, 2.8f * s, p->primary);
        break;
    }
    case APP_INSTALLER: {
        draw_icon_tile(x, y, size, r, p->primary, false);
        /* Drive base tray */
        i32 dw = (i32)(30.0f * s), dh = (i32)(10.0f * s);
        i32 dx = cx - dw / 2, dy = cy + (i32)(7.0f * s);
        gfx_fill_rrect(dx, dy, dw, dh, (i32)(3.5f * s), p->is_light ? p->paper : p->well_bg);
        gfx_stroke_rrect(dx, dy, dw, dh, (i32)(3.5f * s), p->ink_soft);
        fill_circle_f((float)(dx + dw - 6.0f * s), (float)(dy + dh * 0.5f), 2.0f * s, p->primary);
        /* Install arrow descending onto drive */
        i32 at = (i32)(3.4f * s); if (at < 2) at = 2;
        i32 ay0 = cy - (i32)(14.0f * s), ay1 = dy - (i32)(3.5f * s);
        gfx_draw_line(cx, ay0, cx, ay1, p->ink, at);
        gfx_draw_line(cx - (i32)(7.0f * s), ay1 - (i32)(7.0f * s), cx, ay1, p->primary, at);
        gfx_draw_line(cx + (i32)(7.0f * s), ay1 - (i32)(7.0f * s), cx, ay1, p->primary, at);
        break;
    }
    case APP_CLOCK: {
        draw_icon_tile(x, y, size, r, p->gold, false);
        i32 rad = (i32)(15.5f * s);
        gfx_fill_circle(cx, cy, rad, p->is_light ? p->paper : p->well_bg);
        gfx_stroke_circle(cx, cy, rad, p->ink_soft);
        /* 12/3/6/9 ticks */
        gfx_vline(cx, cy - rad + 2, 3, p->ink_soft);
        gfx_vline(cx, cy + rad - 5, 3, p->ink_soft);
        gfx_hline(cx - rad + 2, cy, 3, p->ink_soft);
        gfx_hline(cx + rad - 5, cy, 3, p->ink_soft);
        /* Hands */
        gfx_draw_line(cx, cy, cx, cy - (i32)(rad * 0.62f), p->ink, stroke_t);
        gfx_draw_line(cx, cy, cx + (i32)(rad * 0.48f), cy + (i32)(rad * 0.24f), p->ink_soft, stroke_t);
        gfx_draw_line(cx, cy, cx - (i32)(rad * 0.45f), cy + (i32)(rad * 0.36f), p->gold, 1);
        gfx_fill_circle(cx, cy, 2, p->primary);
        break;
    }
    case APP_PAINT: {
        draw_icon_tile(x, y, size, r, p->coral, true);
        /* Curved pigment sweep behind brush */
        gfx_draw_arc(cx, cy + (i32)(2 * s), (i32)(13 * s), (i32)(3.2f * s), 0.12f, 0.58f, p->gold);
        gfx_draw_line(cx - (i32)(10 * s), cy + (i32)(10 * s),
                      cx + (i32)(9 * s), cy - (i32)(9 * s), p->ink, stroke_t + 1);
        fill_circle_f((float)cx - 10 * s, (float)cy + 10 * s, 4.0f * s, p->primary);
        fill_circle_f((float)cx + 9 * s, (float)cy - 9 * s, 4.0f * s, p->coral);
        break;
    }
    case APP_CALENDAR: {
        draw_icon_tile(x, y, size, r, p->coral, false);
        i32 cw = (i32)(30.0f * s), ch = (i32)(28.0f * s);
        i32 cx0 = cx - cw / 2, cy0 = cy - ch / 2 + (i32)(1.5f * s);
        i32 cr = (i32)(5.0f * s);
        gfx_fill_rrect_vgrad(cx0, cy0, cw, ch, cr, p->paper, p->paper_shade);
        i32 hd = (i32)(8.5f * s);
        gfx_fill_rrect(cx0, cy0, cw, hd + 2, cr, p->coral);
        gfx_fill_rect(cx0, cy0 + hd - 2, cw, 4, p->coral);
        /* Binding rings */
        gfx_fill_rrect(cx0 + (i32)(7 * s), cy0 - (i32)(3 * s), (i32)(3 * s), (i32)(6 * s), 1, p->ink_soft);
        gfx_fill_rrect(cx0 + cw - (i32)(10 * s), cy0 - (i32)(3 * s), (i32)(3 * s), (i32)(6 * s), 1, p->ink_soft);
        i32 tw = gfx_text_w(&g_font_ui15b, "25");
        gfx_draw_text(&g_font_ui15b, cx - tw / 2, cy0 + hd + (ch - hd - g_font_ui15b.line_height) / 2,
                      "25", p->paper_ink);
        break;
    }
    case APP_CONVERTER: {
        draw_icon_tile(x, y, size, r, p->violet, true);
        i32 lx = x + (i32)(size * 0.22f), rx = x + (i32)(size * 0.78f);
        i32 y1 = y + (i32)(size * 0.37f), y2 = y + (i32)(size * 0.63f);
        gfx_draw_line(lx, y1, rx, y1, p->ink, stroke_t);
        gfx_draw_line(rx - (i32)(6 * s), y1 - (i32)(5 * s), rx, y1, p->ink, stroke_t);
        gfx_draw_line(rx, y2, lx, y2, p->primary, stroke_t);
        gfx_draw_line(lx + (i32)(6 * s), y2 + (i32)(5 * s), lx, y2, p->primary, stroke_t);
        break;
    }
    case APP_2048: {
        draw_icon_tile(x, y, size, r, p->gold, true);
        i32 pad = (i32)(10.0f * s), gap = (i32)(3.2f * s);
        i32 cw = (size - 2 * pad - gap) / 2;
        i32 tr = (i32)(3.5f * s);
        gfx_fill_rrect(x + pad, y + pad, cw, cw, tr, lerp_rgb(p->gold, p->paper, 168));
        gfx_fill_rrect(x + pad + cw + gap, y + pad, cw, cw, tr, lerp_rgb(p->gold, p->paper, 88));
        gfx_fill_rrect(x + pad, y + pad + cw + gap, cw, cw, tr, p->gold);
        gfx_fill_rrect(x + pad + cw + gap, y + pad + cw + gap, cw, cw, tr, lerp_rgb(p->gold, p->coral, 132));
        break;
    }
    case APP_MINES: {
        draw_icon_tile(x, y, size, r, p->coral, false);
        i32 sp = (i32)(13 * s);
        gfx_draw_line(cx - sp, cy, cx + sp, cy, p->ink_soft, stroke_t);
        gfx_draw_line(cx, cy - sp, cx, cy + sp, p->ink_soft, stroke_t);
        gfx_draw_line(cx - (i32)(9.5f * s), cy - (i32)(9.5f * s), cx + (i32)(9.5f * s), cy + (i32)(9.5f * s), p->ink_soft, stroke_t);
        gfx_draw_line(cx + (i32)(9.5f * s), cy - (i32)(9.5f * s), cx - (i32)(9.5f * s), cy + (i32)(9.5f * s), p->ink_soft, stroke_t);
        fill_circle_f((float)cx, (float)cy, 8.2f * s, p->is_light ? p->paper_ink : p->well_bg);
        gfx_stroke_circle(cx, cy, (i32)(8.2f * s), p->ink_soft);
        fill_circle_f((float)cx - 2.6f * s, (float)cy - 2.6f * s, 2.5f * s, p->coral);
        break;
    }
    case APP_SNAKE: {
        draw_icon_tile(x, y, size, r, p->primary, true);
        i32 rad = (i32)(4.2f * s);
        if (rad < 3) rad = 3;
        gfx_fill_circle(x + (i32)(size * 0.28f), y + (i32)(size * 0.66f), rad, p->sage);
        gfx_fill_circle(x + (i32)(size * 0.42f), y + (i32)(size * 0.66f), rad, p->sage);
        gfx_fill_circle(x + (i32)(size * 0.49f), y + (i32)(size * 0.50f), rad, p->primary);
        gfx_fill_circle(x + (i32)(size * 0.56f), y + (i32)(size * 0.34f), rad, p->primary);
        gfx_fill_circle(x + (i32)(size * 0.74f), y + (i32)(size * 0.34f), rad > 1 ? rad - 1 : 2, p->coral);
        break;
    }
    case APP_CRASHLAB: {
        draw_icon_tile(x, y, size, r, p->gold, true);
        gfx_draw_shield_icon(cx, cy, (i32)(size * 0.62f), p->is_light ? p->gold : p->paper);
        break;
    }
    case APP_BENCH3D: {
        draw_icon_tile(x, y, size, r, p->teal, false);
        float fcx = (float)cx;
        float fcy = (float)cy + 1.0f * s;
        float rx = 13.0f * s, ry = 7.4f * s, hh = 12.2f * s;
        float tx[4] = { 0.0f, rx, 0.0f, -rx };
        float ty[4] = { -hh - ry, -hh, -hh + ry, -hh };
        gfx_fill_polygon_aa(tx, ty, 4, (i32)fcx, (i32)fcy, p->primary);
        float lx[4] = { -rx, 0.0f, 0.0f, -rx };
        float ly[4] = { -hh, -hh + ry, ry, 0.0f };
        gfx_fill_polygon_aa(lx, ly, 4, (i32)fcx, (i32)fcy, p->teal);
        float rfx[4] = { 0.0f, rx, rx, 0.0f };
        float rfy[4] = { -hh + ry, -hh, 0.0f, ry };
        gfx_fill_polygon_aa(rfx, rfy, 4, (i32)fcx, (i32)fcy, p->gold);
        u32 wire = p->is_light ? RGB(255, 255, 255) : ARGB(210, 244, 255, 232);
        gfx_draw_line_aa((i32)fcx, (i32)(fcy - hh - ry), (i32)(fcx + rx), (i32)(fcy - hh), wire);
        gfx_draw_line_aa((i32)fcx, (i32)(fcy - hh - ry), (i32)(fcx - rx), (i32)(fcy - hh), wire);
        gfx_draw_line_aa((i32)fcx, (i32)(fcy - hh + ry), (i32)fcx, (i32)(fcy + ry), wire);
        break;
    }
    default:
        draw_icon_tile(x, y, size, r, p->primary, true);
        break;
    }
}

void gfx_draw_cursor(i32 x, i32 y, u32 accent) {
    (void)accent;
    static const float outer_x[7] = { 0.0f, 0.0f, 4.6f, 7.6f, 10.5f, 7.6f, 13.6f };
    static const float outer_y[7] = { 0.0f, 18.5f, 14.4f, 21.0f, 19.8f, 13.3f, 13.3f };
    static const float inner_x[7] = { 1.3f, 1.3f, 5.0f, 8.2f, 9.0f, 5.8f, 10.7f };
    static const float inner_y[7] = { 3.1f, 15.6f, 12.3f, 19.3f, 18.9f, 12.0f, 12.0f };

    gfx_fill_polygon_aa(outer_x, outer_y, 7, x + 1, y + 2, ARGB(72, 0, 0, 0));
    gfx_fill_polygon_aa(outer_x, outer_y, 7, x, y, RGB(252, 252, 250));
    gfx_fill_polygon_aa(inner_x, inner_y, 7, x, y, RGB(18, 20, 22));
}

static bool pt_in_poly_f(const float *px, const float *py, int n, float x, float y) {
    bool inside = false;
    for (int i = 0, j = n - 1; i < n; j = i++) {
        if (((py[i] > y) != (py[j] > y)) &&
            (x < (px[j] - px[i]) * (y - py[i]) / (py[j] - py[i] + 1e-6f) + px[i])) {
            inside = !inside;
        }
    }
    return inside;
}

static u32 premul_over(u32 dst, u32 src_rgb, u32 a) {
    if (a == 0) return dst;
    u32 da = (dst >> 24) & 0xFFU;
    u32 dr = (dst >> 16) & 0xFFU;
    u32 dg = (dst >> 8)  & 0xFFU;
    u32 db =  dst        & 0xFFU;
    u32 sr = (((src_rgb >> 16) & 0xFFU) * a + 127U) / 255U;
    u32 sg = (((src_rgb >> 8)  & 0xFFU) * a + 127U) / 255U;
    u32 sb = (( src_rgb        & 0xFFU) * a + 127U) / 255U;
    u32 inv = 255U - a;
    u32 oa = a  + (da * inv + 127U) / 255U;
    u32 or = sr + (dr * inv + 127U) / 255U;
    u32 og = sg + (dg * inv + 127U) / 255U;
    u32 ob = sb + (db * inv + 127U) / 255U;
    if (oa > 255U) oa = 255U;
    if (or > 255U) or = 255U;
    if (og > 255U) og = 255U;
    if (ob > 255U) ob = 255U;
    return (oa << 24) | (or << 16) | (og << 8) | ob;
}

void gfx_build_hw_cursor_64(u32 out_argb[OLIVE_GPU_CURSOR_SZ * OLIVE_GPU_CURSOR_SZ]) {
    static const float outer_x[7] = { 0.0f, 0.0f, 4.6f, 7.6f, 10.5f, 7.6f, 13.6f };
    static const float outer_y[7] = { 0.0f, 18.5f, 14.4f, 21.0f, 19.8f, 13.3f, 13.3f };
    static const float inner_x[7] = { 1.3f, 1.3f, 5.0f, 8.2f, 9.0f, 5.8f, 10.7f };
    static const float inner_y[7] = { 3.1f, 15.6f, 12.3f, 19.3f, 18.9f, 12.0f, 12.0f };

    g_memset(out_argb, 0, OLIVE_GPU_CURSOR_SZ * OLIVE_GPU_CURSOR_SZ * sizeof(u32));
    /* 4x4 supersampled AA into 64x64 premultiplied ARGB for Intel Xe cursor plane */
    for (u32 y = 0; y < 28U; y++) {
        for (u32 x = 0; x < 24U; x++) {
            u32 s_sh = 0, s_out = 0, s_in = 0;
            for (u32 sy = 0; sy < 4U; sy++) {
                float fy = (float)y + ((float)sy + 0.5f) * 0.25f;
                for (u32 sx = 0; sx < 4U; sx++) {
                    float fx = (float)x + ((float)sx + 0.5f) * 0.25f;
                    if (pt_in_poly_f(outer_x, outer_y, 7, fx - 1.0f, fy - 2.0f)) s_sh++;
                    if (pt_in_poly_f(outer_x, outer_y, 7, fx, fy)) s_out++;
                    if (pt_in_poly_f(inner_x, inner_y, 7, fx, fy)) s_in++;
                }
            }
            u32 px = 0;
            if (s_sh)  px = premul_over(px, 0x000000U, (72U * s_sh) / 16U);
            if (s_out) px = premul_over(px, 0xFCFCFAU, (255U * s_out) / 16U);
            if (s_in)  px = premul_over(px, 0x121416U, (255U * s_in) / 16U);
            out_argb[y * OLIVE_GPU_CURSOR_SZ + x] = px;
        }
    }
}
