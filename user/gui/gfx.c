#define OLIVE_DEFINE_THEMES
#include "gui.h"
#include "icons.h"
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
static u32  g_bb_surf_id = 0;
static u32  g_wp_surf_id = 0;
static bool g_live_blur_on = true;
static u32  g_nl_sw_pct = 0;

#define LIVE_BLUR_MAX_W 320
#define LIVE_BLUR_MAX_H 180
static u32 s_live_a[LIVE_BLUR_MAX_W * LIVE_BLUR_MAX_H];
static u32 s_live_b[LIVE_BLUR_MAX_W * LIVE_BLUR_MAX_H];

void gfx_register_gpu_surfaces(u32 bb_vmo, u32 wp_vmo, u32 w, u32 h) {
    g_bb_surf_id = 0;
    g_wp_surf_id = 0;
    if (!(g_gpu_info.flags & OLIVE_GPU_FLAG_HW_BLIT)) return;
    OliveGpuSurfReg reg;
    if (bb_vmo != 0U) {
        g_memset(&reg, 0, sizeof(reg));
        reg.vmo_cap = bb_vmo;
        reg.width = w;
        reg.height = h;
        reg.pitch_bytes = w * 4U;
        if (sys_gpu_ctl(INIT_CAP_SYSINFO, OLIVE_GPU_OP_SURF_REG, (u64)&reg, 0) == OLIVE_OK) {
            g_bb_surf_id = reg.out_surf_id;
        }
    }
    if (wp_vmo != 0U) {
        g_memset(&reg, 0, sizeof(reg));
        reg.vmo_cap = wp_vmo;
        reg.width = w;
        reg.height = h;
        reg.pitch_bytes = w * 4U;
        if (sys_gpu_ctl(INIT_CAP_SYSINFO, OLIVE_GPU_OP_SURF_REG, (u64)&reg, 0) == OLIVE_OK) {
            g_wp_surf_id = reg.out_surf_id;
        }
    }
}

void gfx_set_live_blur(bool enabled) { g_live_blur_on = enabled; }
bool gfx_live_blur_enabled(void) { return g_live_blur_on; }
void gfx_set_night_light_sw(u32 pct) { g_nl_sw_pct = (pct > 100U) ? 100U : pct; }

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
    if (g_wp_surf_id >= OLIVE_GPU_SURF_USER_BASE && g_bb_surf_id >= OLIVE_GPU_SURF_USER_BASE &&
        (i64)c.w * (i64)c.h >= 32768LL) {
        OliveGpuBlitBatch b;
        b.count = 1U;
        b.flags = OLIVE_GPU_BATCH_FLUSH_SRC | OLIVE_GPU_BATCH_INVAL_DST;
        b.ops[0].op = OLIVE_GPU_BLIT_OP_COPY;
        b.ops[0].dst_surf = g_bb_surf_id;
        b.ops[0].src_surf = g_wp_surf_id;
        b.ops[0].dst_x = (u32)c.x; b.ops[0].dst_y = (u32)c.y;
        b.ops[0].src_x = (u32)c.x; b.ops[0].src_y = (u32)c.y;
        b.ops[0].width = (u32)c.w; b.ops[0].height = (u32)c.h;
        b.ops[0].color_argb = 0U;
        if (sys_gpu_ctl(INIT_CAP_SYSINFO, OLIVE_GPU_OP_BLIT_BATCH, (u64)&b, 0) == OLIVE_OK) {
            return;
        }
    }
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

    /* Fast path: Gen12 BCS0 hardware copy when surface is registered and no SW Night Light tint */
    if (g_nl_sw_pct == 0U && g_fb_format == OLIVE_FB_BGRX &&
        g_bb_surf_id >= OLIVE_GPU_SURF_USER_BASE && (i64)c.w * (i64)c.h >= 16384LL) {
        u32 dst_surf = OLIVE_GPU_SURF_FB0;
        if (dst_fb == g_fb_hw_buf[1]) dst_surf = OLIVE_GPU_SURF_FB1;
        else if (dst_fb != g_fb_hw_buf[0]) dst_surf = 0xFFFFFFFFU;
        if (dst_surf != 0xFFFFFFFFU) {
            OliveGpuBlitBatch b;
            b.count = 1U;
            b.flags = OLIVE_GPU_BATCH_FLUSH_SRC;
            b.ops[0].op = OLIVE_GPU_BLIT_OP_COPY;
            b.ops[0].dst_surf = dst_surf;
            b.ops[0].src_surf = g_bb_surf_id;
            b.ops[0].dst_x = (u32)c.x; b.ops[0].dst_y = (u32)c.y;
            b.ops[0].src_x = (u32)c.x; b.ops[0].src_y = (u32)c.y;
            b.ops[0].width = (u32)c.w; b.ops[0].height = (u32)c.h;
            b.ops[0].color_argb = 0U;
            if (sys_gpu_ctl(INIT_CAP_SYSINFO, OLIVE_GPU_OP_BLIT_BATCH, (u64)&b, 0) == OLIVE_OK) {
                return;
            }
        }
    }

    if (g_nl_sw_pct > 0U && g_fb_format == OLIVE_FB_BGRX) {
        u32 gm = 256U - ((g_nl_sw_pct * 36U) / 100U);
        u32 bm = 256U - ((g_nl_sw_pct * 108U) / 100U);
        for (i32 y = c.y; y < c.y + c.h; y++) {
            volatile u32 *dst = dst_fb + (usize)y * g_fb_stride + c.x;
            const u32 *src = g_backbuf + (usize)y * g_fb_w + c.x;
            for (i32 i = 0; i < c.w; i++) {
                u32 p = src[i];
                u32 g = (((p >> 8) & 0xFFU) * gm) >> 8;
                u32 b = ((p & 0xFFU) * bm) >> 8;
                dst[i] = (p & 0xFFFF0000U) | (g << 8) | b;
            }
        }
        return;
    }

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

void gfx_vline_fade(i32 x, i32 y, i32 h, u32 argb) {
    if (h <= 0 || x < g_clip.x || x >= g_clip.x + g_clip.w) return;
    u32 base_a = (argb >> 24) & 0xFFU;
    if (base_a == 0) return;
    i32 y0 = y > g_clip.y ? y : g_clip.y;
    i32 y1 = (y + h) < (g_clip.y + g_clip.h) ? (y + h) : (g_clip.y + g_clip.h);
    float inv_h = 1.0f / (float)h;
    for (i32 py = y0; py < y1; py++) {
        float t = ((float)(py - y) + 0.5f) * inv_h;
        float env = t < 0.5f ? (t * 2.0f) : ((1.0f - t) * 2.0f);
        u32 a = (u32)((float)base_a * env * env);
        if (a) {
            u32 *px = &g_backbuf[(usize)py * g_fb_w + x];
            *px = blend_over(*px, argb, a);
        }
    }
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
    float wcy = (float)y + (float)h * 0.5f;
    float hw = (float)w * 0.5f;
    float hh = (float)h * 0.5f;
    float fr = (float)r;
    i32 cs = r + spread;

    /* Fill exposed shadow core when off_y > 0 strictly outside casting window */
    if (off_y > 0) {
        u32 core_a = lut[0];
        i32 sy_mid_end = sy + h - r;

        /* Bottom straight shadow band strictly below the window */
        i32 band_y0 = (y + h) > c.y ? (y + h) : c.y;
        i32 band_y1 = (sy + h) < (c.y + c.h) ? (sy + h) : (c.y + c.h);
        for (i32 py = band_y0; py < band_y1; py++) {
            i32 x0 = (py < sy_mid_end) ? x : (x + r);
            i32 x1 = (py < sy_mid_end) ? (x + w) : (x + w - r);
            if (x0 < c.x) x0 = c.x;
            if (x1 > c.x + c.w) x1 = c.x + c.w;
            if (x1 > x0) {
                u32 *row = g_backbuf + (usize)py * g_fb_w;
                for (i32 px = x0; px < x1; px++) row[px] = blend_over(row[px], sh_rgb, core_a);
            }
        }

        /* Side corner gap strictly outside window bottom corners and above corners[2..3] */
        i32 fill_y0 = y + h - r;
        if (fill_y0 < sy + r) fill_y0 = sy + r;
        i32 gap_y0 = fill_y0 > c.y ? fill_y0 : c.y;
        i32 gap_y1 = (y + h) < sy_mid_end ? (y + h) : sy_mid_end;
        if (gap_y1 > c.y + c.h) gap_y1 = c.y + c.h;
        for (i32 py = gap_y0; py < gap_y1; py++) {
            float fy = (float)py + 0.5f;
            u32 *row = g_backbuf + (usize)py * g_fb_w;
            i32 lx0 = x > c.x ? x : c.x;
            i32 lx1 = (x + r) < (c.x + c.w) ? (x + r) : (c.x + c.w);
            for (i32 px = lx0; px < lx1; px++) {
                if (sdf_rrect((float)px + 0.5f, fy, cx, wcy, hw, hh, fr) > 0.0f) {
                    row[px] = blend_over(row[px], sh_rgb, core_a);
                }
            }
            i32 rx0 = (x + w - r) > c.x ? (x + w - r) : c.x;
            i32 rx1 = (x + w) < (c.x + c.w) ? (x + w) : (c.x + c.w);
            for (i32 px = rx0; px < rx1; px++) {
                if (sdf_rrect((float)px + 0.5f, fy, cx, wcy, hw, hh, fr) > 0.0f) {
                    row[px] = blend_over(row[px], sh_rgb, core_a);
                }
            }
        }
    }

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
                if (d <= 0.0f) {
                    if (off_y > 0 && q >= 2 &&
                        sdf_rrect((float)px + 0.5f, fy, cx, wcy, hw, hh, fr) > 0.0f) {
                        row[px] = blend_over(row[px], sh_rgb, lut[0]);
                    }
                    continue;
                }
                if (d >= (float)spread) continue;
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

void gfx_frost_rrect_live(i32 x, i32 y, i32 w, i32 h, i32 r, u32 tint_argb) {
    if (w <= 0 || h <= 0) return;
    if (!g_live_blur_on) {
        gfx_frost_rrect(x, y, w, h, r, tint_argb);
        return;
    }
    Rect c = rect_intersect((Rect){ x, y, w, h }, g_clip);
    if (c.w <= 0 || c.h <= 0) return;

    i32 ds_shift = 2;
    i32 ds = 1 << ds_shift;
    i32 qw = (c.w + ds - 1) >> ds_shift;
    i32 qh = (c.h + ds - 1) >> ds_shift;
    while ((qw > LIVE_BLUR_MAX_W || qh > LIVE_BLUR_MAX_H) && ds_shift < 4) {
        ds_shift++;
        ds = 1 << ds_shift;
        qw = (c.w + ds - 1) >> ds_shift;
        qh = (c.h + ds - 1) >> ds_shift;
    }
    if (qw < 2 || qh < 2 || qw > LIVE_BLUR_MAX_W || qh > LIVE_BLUR_MAX_H) {
        gfx_frost_rrect(x, y, w, h, r, tint_argb);
        return;
    }

    /* 1. Fast 2x2-tap downsample inside each ds x ds cell (zero division) */
    i32 fb_w = (i32)g_fb_w, fb_h = (i32)g_fb_h;
    i32 half_ds = ds >> 1;
    for (i32 qy = 0; qy < qh; qy++) {
        i32 sy_a = c.y + (qy << ds_shift);
        i32 sy_b = sy_a + half_ds;
        if (sy_a < 0) sy_a = 0;
        if (sy_a >= fb_h) sy_a = fb_h - 1;
        if (sy_b < 0) sy_b = 0;
        if (sy_b >= fb_h) sy_b = fb_h - 1;
        const u32 *ra = g_backbuf + (usize)sy_a * g_fb_w;
        const u32 *rb = g_backbuf + (usize)sy_b * g_fb_w;
        u32 *drow = s_live_a + (usize)qy * (usize)qw;
        for (i32 qx = 0; qx < qw; qx++) {
            i32 sx_a = c.x + (qx << ds_shift);
            i32 sx_b = sx_a + half_ds;
            if (sx_a < 0) sx_a = 0;
            if (sx_a >= fb_w) sx_a = fb_w - 1;
            if (sx_b < 0) sx_b = 0;
            if (sx_b >= fb_w) sx_b = fb_w - 1;
            u32 p0 = ra[sx_a], p1 = ra[sx_b], p2 = rb[sx_a], p3 = rb[sx_b];
            u32 rr = (((p0 >> 16) & 0xFFU) + ((p1 >> 16) & 0xFFU) + ((p2 >> 16) & 0xFFU) + ((p3 >> 16) & 0xFFU) + 2U) >> 2;
            u32 gg = (((p0 >> 8) & 0xFFU) + ((p1 >> 8) & 0xFFU) + ((p2 >> 8) & 0xFFU) + ((p3 >> 8) & 0xFFU) + 2U) >> 2;
            u32 bb = ((p0 & 0xFFU) + (p1 & 0xFFU) + (p2 & 0xFFU) + (p3 & 0xFFU) + 2U) >> 2;
            drow[qx] = (rr << 16) | (gg << 8) | bb;
        }
    }

    /* 2. Two-pass separable 5-tap Gaussian blur [1 4 6 4 1] >> 4 (zero division) */
    for (int pass = 0; pass < 2; pass++) {
        for (i32 qy = 0; qy < qh; qy++) {
            const u32 *src = s_live_a + (usize)qy * (usize)qw;
            u32 *dst = s_live_b + (usize)qy * (usize)qw;
            for (i32 qx = 0; qx < qw; qx++) {
                i32 x_m2 = qx - 2; if (x_m2 < 0) x_m2 = 0;
                i32 x_m1 = qx - 1; if (x_m1 < 0) x_m1 = 0;
                i32 x_p1 = qx + 1; if (x_p1 >= qw) x_p1 = qw - 1;
                i32 x_p2 = qx + 2; if (x_p2 >= qw) x_p2 = qw - 1;
                u32 p0 = src[x_m2], p1 = src[x_m1], p2 = src[qx], p3 = src[x_p1], p4 = src[x_p2];
                u32 rr = (((p0 >> 16) & 0xFFU) + (((p1 >> 16) & 0xFFU) << 2) + ((p2 >> 16) & 0xFFU) * 6U +
                          (((p3 >> 16) & 0xFFU) << 2) + ((p4 >> 16) & 0xFFU) + 8U) >> 4;
                u32 gg = (((p0 >> 8) & 0xFFU) + (((p1 >> 8) & 0xFFU) << 2) + ((p2 >> 8) & 0xFFU) * 6U +
                          (((p3 >> 8) & 0xFFU) << 2) + ((p4 >> 8) & 0xFFU) + 8U) >> 4;
                u32 bb = ((p0 & 0xFFU) + ((p1 & 0xFFU) << 2) + (p2 & 0xFFU) * 6U +
                          ((p3 & 0xFFU) << 2) + (p4 & 0xFFU) + 8U) >> 4;
                dst[qx] = (rr << 16) | (gg << 8) | bb;
            }
        }
        for (i32 qy = 0; qy < qh; qy++) {
            i32 y_m2 = qy - 2; if (y_m2 < 0) y_m2 = 0;
            i32 y_m1 = qy - 1; if (y_m1 < 0) y_m1 = 0;
            i32 y_p1 = qy + 1; if (y_p1 >= qh) y_p1 = qh - 1;
            i32 y_p2 = qy + 2; if (y_p2 >= qh) y_p2 = qh - 1;
            const u32 *r0 = s_live_b + (usize)y_m2 * (usize)qw;
            const u32 *r1 = s_live_b + (usize)y_m1 * (usize)qw;
            const u32 *r2 = s_live_b + (usize)qy   * (usize)qw;
            const u32 *r3 = s_live_b + (usize)y_p1 * (usize)qw;
            const u32 *r4 = s_live_b + (usize)y_p2 * (usize)qw;
            u32 *dst = s_live_a + (usize)qy * (usize)qw;
            for (i32 qx = 0; qx < qw; qx++) {
                u32 p0 = r0[qx], p1 = r1[qx], p2 = r2[qx], p3 = r3[qx], p4 = r4[qx];
                u32 rr = (((p0 >> 16) & 0xFFU) + (((p1 >> 16) & 0xFFU) << 2) + ((p2 >> 16) & 0xFFU) * 6U +
                          (((p3 >> 16) & 0xFFU) << 2) + ((p4 >> 16) & 0xFFU) + 8U) >> 4;
                u32 gg = (((p0 >> 8) & 0xFFU) + (((p1 >> 8) & 0xFFU) << 2) + ((p2 >> 8) & 0xFFU) * 6U +
                          (((p3 >> 8) & 0xFFU) << 2) + ((p4 >> 8) & 0xFFU) + 8U) >> 4;
                u32 bb = ((p0 & 0xFFU) + ((p1 & 0xFFU) << 2) + (p2 & 0xFFU) * 6U +
                          ((p3 & 0xFFU) << 2) + (p4 & 0xFFU) + 8U) >> 4;
                dst[qx] = 0xFF000000U | (rr << 16) | (gg << 8) | bb;
            }
        }
    }

    /* 3. Bilinearly upsample + tint + rounded-rect SDF composite (zero division) */
    i32 uv_shift = 8 - ds_shift;
    i32 max_r = (w < h ? w : h) / 2;
    if (r < 0) r = 0;
    if (r > max_r) r = max_r;
    u32 ta = (tint_argb >> 24) & 0xFFU;
    u32 trgb = tint_argb & 0x00FFFFFFU;
    u32 ia = 255U - ta;
    u32 sr_pre = ((trgb >> 16) & 0xFFU) * ta + 128U;
    u32 sg_pre = ((trgb >> 8) & 0xFFU) * ta + 128U;
    u32 sb_pre = (trgb & 0xFFU) * ta + 128U;
    i32 inner_y0 = y + r;
    i32 inner_y1 = y + h - r;
    i32 mid_x0 = x + r; if (mid_x0 < c.x) mid_x0 = c.x;
    i32 mid_x1 = x + w - r; if (mid_x1 > c.x + c.w) mid_x1 = c.x + c.w;
    float cx = (float)x + (float)w * 0.5f;
    float cy = (float)y + (float)h * 0.5f;
    float hw = (float)w * 0.5f;
    float hh = (float)h * 0.5f;
    float fr = (float)r;

    for (i32 py = c.y; py < c.y + c.h; py++) {
        i32 ly = py - c.y;
        i32 fy_q = (ly << uv_shift) - 128;
        if (fy_q < 0) fy_q = 0;
        i32 iy0 = fy_q >> 8;
        if (iy0 >= qh - 1) iy0 = qh - 1;
        i32 iy1 = (iy0 + 1 < qh) ? (iy0 + 1) : iy0;
        u32 wy = (u32)(fy_q & 0xFF);
        if (iy0 == iy1) wy = 0;
        u32 iwy = 256U - wy;
        const u32 *row0 = s_live_a + (usize)iy0 * (usize)qw;
        const u32 *row1 = s_live_a + (usize)iy1 * (usize)qw;
        u32 *dst = g_backbuf + (usize)py * g_fb_w;
        bool in_corner_y = (r > 0) && (py < inner_y0 || py >= inner_y1);
        float fpy = (float)py + 0.5f;

        for (i32 px = c.x; px < c.x + c.w; px++) {
            u32 cov = 255U;
            if (in_corner_y && (px < mid_x0 || px >= mid_x1)) {
                float d = sdf_rrect((float)px + 0.5f, fpy, cx, cy, hw, hh, fr);
                cov = (u32)(f_clamp01(0.5f - d) * 255.0f);
                if (cov == 0U) continue;
            }
            i32 lx = px - c.x;
            i32 fx_q = (lx << uv_shift) - 128;
            if (fx_q < 0) fx_q = 0;
            i32 ix0 = fx_q >> 8;
            if (ix0 >= qw - 1) ix0 = qw - 1;
            i32 ix1 = (ix0 + 1 < qw) ? (ix0 + 1) : ix0;
            u32 wx = (u32)(fx_q & 0xFF);
            if (ix0 == ix1) wx = 0;
            u32 iwx = 256U - wx;
            u32 p00 = row0[ix0], p10 = row0[ix1], p01 = row1[ix0], p11 = row1[ix1];
            u32 w00 = iwx * iwy, w10 = wx * iwy, w01 = iwx * wy, w11 = wx * wy;
            u32 br = (((p00 >> 16) & 0xFFU) * w00 + ((p10 >> 16) & 0xFFU) * w10 +
                      ((p01 >> 16) & 0xFFU) * w01 + ((p11 >> 16) & 0xFFU) * w11) >> 16;
            u32 bg = (((p00 >> 8) & 0xFFU) * w00 + ((p10 >> 8) & 0xFFU) * w10 +
                      ((p01 >> 8) & 0xFFU) * w01 + ((p11 >> 8) & 0xFFU) * w11) >> 16;
            u32 bb = ((p00 & 0xFFU) * w00 + (p10 & 0xFFU) * w10 +
                      (p01 & 0xFFU) * w01 + (p11 & 0xFFU) * w11) >> 16;
            u32 fr_r = (sr_pre + br * ia) >> 8;
            u32 fr_g = (sg_pre + bg * ia) >> 8;
            u32 fr_b = (sb_pre + bb * ia) >> 8;
            u32 fc = 0xFF000000U | (fr_r << 16) | (fr_g << 8) | fr_b;
            dst[px] = (cov >= 255U) ? fc : blend_over(dst[px], fc, cov);
        }
    }
}

void gfx_draw_frost_panel(i32 x, i32 y, i32 w, i32 h, i32 r, u32 tint_argb) {
    gfx_frost_rrect_live(x, y, w, h, r, tint_argb);
    bool light = g_th && g_th->is_light;
    i32 sheen_h = (h * 11) / 20;
    if (sheen_h > 0 && w > 2) {
        gfx_fill_rrect_vgrad(x + 1, y + 1, w - 2, sheen_h, r > 1 ? r - 1 : 0,
                             light ? ARGB(82, 255, 255, 255) : ARGB(32, 255, 255, 255),
                             ARGB(0, 255, 255, 255));
    }
    /* Subtle double-bevel optical glass edge: crisp inner rim + soft dark outer contrast hairline */
    gfx_stroke_rrect(x, y, w, h, r, light ? ARGB(42, 34, 40, 28) : ARGB(92, 0, 0, 0));
    if (w > 4 && h > 4) {
        gfx_stroke_rrect(x + 1, y + 1, w - 2, h - 2, r > 1 ? r - 1 : 0,
                         g_th ? g_th->glass_border : ARGB(56, 255, 255, 255));
    }
    if (w > r * 2 + 4) {
        gfx_hline(x + r, y + 1, w - 2 * r, g_th ? g_th->glass_hi : ARGB(86, 255, 255, 255));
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
    u32 base_a = (argb >> 24) & 0xFFU;
    if (base_a == 0) return;
    if (x0 == x1 && y0 == y1) { gfx_blend_px(x0, y0, argb, (u8)base_a); return; }
    i32 minx = (x0 < x1 ? x0 : x1) - 1;
    i32 maxx = (x0 > x1 ? x0 : x1) + 1;
    i32 miny = (y0 < y1 ? y0 : y1) - 1;
    i32 maxy = (y0 > y1 ? y0 : y1) + 1;
    Rect c = rect_intersect((Rect){ minx, miny, maxx - minx + 1, maxy - miny + 1 }, g_clip);
    float fdx = (float)(x1 - x0), fdy = (float)(y1 - y0);
    float len2 = fdx * fdx + fdy * fdy;
    if (len2 < 0.01f) return;
    for (i32 py = c.y; py < c.y + c.h; py++) {
        u32 *row = g_backbuf + (usize)py * g_fb_w;
        float vy = (float)(py - y0);
        for (i32 px = c.x; px < c.x + c.w; px++) {
            float vx = (float)(px - x0);
            float t = (vx * fdx + vy * fdy) / len2;
            if (t < 0.0f) t = 0.0f;
            if (t > 1.0f) t = 1.0f;
            float cx = t * fdx - vx;
            float cy = t * fdy - vy;
            float d = f_sqrt(cx * cx + cy * cy);
            float cov = f_clamp01(1.05f - d);
            if (cov > 0.0f) {
                u32 a = (u32)((float)base_a * cov);
                if (a) row[px] = blend_over(row[px], argb, a);
            }
        }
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
    /* Graceful botanical twin-leaf olive sprig with berry */
    float s = (float)size / 16.0f;
    i32 rad = (i32)(9.5f * s) + 2;
    u32 leaf = accent | 0xFF000000U;
    u32 leaf_hi = lerp_rgb(leaf, 0xFFFFFFFFU, 58);
    u32 stem_c = g_th && g_th->is_light ? RGB(58, 76, 42) : lerp_rgb(leaf, RGB(20, 32, 16), 92);
    u32 berry_c = g_th && g_th->is_light ? RGB(56, 70, 44) : lerp_rgb(leaf, RGB(34, 48, 28), 140);

    Rect c = rect_intersect((Rect){ cx - rad, cy - rad, rad * 2 + 1, rad * 2 + 1 }, g_clip);
    float fcx = (float)cx + 0.5f;
    float fcy = (float)cy + 0.5f;
    for (i32 py = c.y; py < c.y + c.h; py++) {
        float ly = ((float)py + 0.5f - fcy) / s;
        u32 *row = g_backbuf + (usize)py * g_fb_w;
        for (i32 px = c.x; px < c.x + c.w; px++) {
            float lx = ((float)px + 0.5f - fcx) / s;
            /* Primary upper-right olive leaf */
            float ax = (lx - 1.2f) * 0.72f + (ly + 1.8f) * 0.69f;
            float ay = -(lx - 1.2f) * 0.69f + (ly + 1.8f) * 0.72f;
            float d1 = f_sqrt((ax * ax) / (6.4f * 6.4f) + (ay * ay) / (2.7f * 2.7f)) - 1.0f;
            /* Secondary left olive leaf */
            float bx = (lx + 2.8f) * 0.84f - (ly + 0.6f) * 0.54f;
            float by = (lx + 2.8f) * 0.54f + (ly + 0.6f) * 0.84f;
            float d2 = f_sqrt((bx * bx) / (4.8f * 4.8f) + (by * by) / (2.1f * 2.1f)) - 1.0f;
            float cov1 = f_clamp01((0.08f - d1) * 3.8f);
            float cov2 = f_clamp01((0.08f - d2) * 3.8f);
            if (cov1 > 0.0f) {
                u32 col = ay < 0.0f ? leaf_hi : leaf;
                row[px] = blend_over(row[px], col, (u32)(cov1 * 255.0f));
            }
            if (cov2 > 0.0f) {
                u32 col = by < 0.0f ? leaf_hi : lerp_rgb(leaf, stem_c, 42);
                row[px] = blend_over(row[px], col, (u32)(cov2 * 255.0f));
            }
        }
    }
    /* Delicate stem */
    gfx_draw_line_aa(cx - (i32)(2.6f * s), cy + (i32)(5.6f * s),
                     cx + (i32)(3.2f * s), cy - (i32)(3.6f * s), stem_c);
    /* Small ripe olive berry */
    fill_circle_f(fcx + 1.8f * s, fcy + 3.4f * s, 2.3f * s, berry_c);
    fill_circle_f(fcx + 1.1f * s, fcy + 2.6f * s, 0.75f * s, ARGB(140, 255, 255, 255));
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

/* ---- Supersampled Premultiplied-ARGB Icon Blitter (via user/gui/icons.c) ---- */

static void gfx_blit_icon_scaled(const u32 *src, i32 dx, i32 dy, i32 dst_size) {
    if (!src || dst_size <= 0) return;
    Rect c = rect_intersect((Rect){ dx, dy, dst_size, dst_size }, g_clip);
    if (c.w <= 0 || c.h <= 0) return;

    const float sc = (float)OLIVE_ICON_MASTER_SZ / (float)dst_size;
    for (i32 py = c.y; py < c.y + c.h; py++) {
        float sy0 = (float)(py - dy) * sc;
        float sy1 = (float)(py - dy + 1) * sc;
        i32 iy0 = (i32)sy0;
        i32 iy1 = (i32)sy1;
        if ((float)iy1 < sy1) iy1++;
        if (iy0 < 0) iy0 = 0;
        if (iy1 > OLIVE_ICON_MASTER_SZ) iy1 = OLIVE_ICON_MASTER_SZ;
        u32 *dst = g_backbuf + (usize)py * g_fb_w;

        for (i32 px = c.x; px < c.x + c.w; px++) {
            float sx0 = (float)(px - dx) * sc;
            float sx1 = (float)(px - dx + 1) * sc;
            i32 ix0 = (i32)sx0;
            i32 ix1 = (i32)sx1;
            if ((float)ix1 < sx1) ix1++;
            if (ix0 < 0) ix0 = 0;
            if (ix1 > OLIVE_ICON_MASTER_SZ) ix1 = OLIVE_ICON_MASTER_SZ;

            float sa = 0.0f, sr = 0.0f, sg = 0.0f, sb = 0.0f, wt = 0.0f;
            for (i32 sy = iy0; sy < iy1; sy++) {
                float y_hi = sy1 < (float)(sy + 1) ? sy1 : (float)(sy + 1);
                float y_lo = sy0 > (float)sy ? sy0 : (float)sy;
                float wy = y_hi - y_lo;
                if (wy <= 0.0f) continue;
                const u32 *srow = src + (usize)sy * OLIVE_ICON_MASTER_SZ;
                for (i32 sx = ix0; sx < ix1; sx++) {
                    float x_hi = sx1 < (float)(sx + 1) ? sx1 : (float)(sx + 1);
                    float x_lo = sx0 > (float)sx ? sx0 : (float)sx;
                    float w = (x_hi - x_lo) * wy;
                    if (w <= 0.0f) continue;
                    u32 sp = srow[sx];
                    sa += (float)((sp >> 24) & 0xFFU) * w;
                    sr += (float)((sp >> 16) & 0xFFU) * w;
                    sg += (float)((sp >> 8)  & 0xFFU) * w;
                    sb += (float)( sp        & 0xFFU) * w;
                    wt += w;
                }
            }
            if (wt <= 0.0f) continue;
            float inv_w = 1.0f / wt;
            u32 a = (u32)(sa * inv_w + 0.5f);
            if (a == 0U) continue;
            if (a > 255U) a = 255U;
            u32 r = (u32)(sr * inv_w + 0.5f);
            u32 g = (u32)(sg * inv_w + 0.5f);
            u32 b = (u32)(sb * inv_w + 0.5f);
            if (r > 255U) r = 255U;
            if (g > 255U) g = 255U;
            if (b > 255U) b = 255U;
            if (a >= 255U) {
                dst[px] = 0xFF000000U | (r << 16) | (g << 8) | b;
            } else {
                u32 d = dst[px];
                u32 inv = 255U - a;
                u32 dr = r + (((d >> 16) & 0xFFU) * inv + 127U) / 255U;
                u32 dg = g + (((d >> 8)  & 0xFFU) * inv + 127U) / 255U;
                u32 db = b + (( d        & 0xFFU) * inv + 127U) / 255U;
                if (dr > 255U) dr = 255U;
                if (dg > 255U) dg = 255U;
                if (db > 255U) db = 255U;
                dst[px] = 0xFF000000U | (dr << 16) | (dg << 8) | db;
            }
        }
    }
}

void gfx_invalidate_icon_cache(void) {
    olive_icon_cache_invalidate();
}

void gfx_set_calendar_day(u32 day) {
    olive_icon_set_day(day);
}

void gfx_draw_dock_power_icon(i32 x, i32 y, i32 size) {
    gfx_blit_icon_scaled(olive_icon_get_master(ICON_SLOT_POWER, g_theme_id), x, y, size);
}

void gfx_draw_launcher_icon(i32 x, i32 y, i32 size) {
    gfx_blit_icon_scaled(olive_icon_get_master(ICON_SLOT_LAUNCHER, g_theme_id), x, y, size);
}

void gfx_draw_shield_icon(i32 cx, i32 cy, i32 size, u32 col) {
    float s = (float)size / 32.0f;
    float px[6] = { 0.0f, 12.0f * s, 11.0f * s, 0.0f, -11.0f * s, -12.0f * s };
    float py[6] = { -14.0f * s, -9.0f * s, 4.0f * s, 14.0f * s, 4.0f * s, -9.0f * s };
    gfx_fill_polygon_aa(px, py, 6, cx, cy, col);
    u32 ck = (g_th && g_th->is_light) ? RGB(255, 255, 255) : RGB(24, 30, 22);
    gfx_draw_line(cx - (i32)(4.0f * s), cy + (i32)(1.0f * s),
                  cx - (i32)(1.0f * s), cy + (i32)(4.0f * s), ck, size >= 28 ? 2 : 1);
    gfx_draw_line(cx - (i32)(1.0f * s), cy + (i32)(4.0f * s),
                  cx + (i32)(5.0f * s), cy - (i32)(3.0f * s), ck, size >= 28 ? 2 : 1);
}

void gfx_draw_app_icon(AppId id, i32 x, i32 y, i32 size) {
    int slot = (int)id;
    if (slot < 0 || slot >= APP_COUNT) slot = 0;
    gfx_blit_icon_scaled(olive_icon_get_master(slot, g_theme_id), x, y, size);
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
