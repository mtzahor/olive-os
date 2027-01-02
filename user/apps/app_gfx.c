#define OLIVE_DEFINE_THEMES
#include "app_sdk.h"

static ARect g_clip = { 0, 0, 0, 0 };
static u64 g_rng = 0x517CC1B727220A95ULL;

void a_memset(void *dst, int v, usize n) {
    u8 *p = (u8 *)dst;
    u8 b = (u8)v;
    u64 q = (u64)b * 0x0101010101010101ULL;
    while (n >= 8) { *(u64 *)p = q; p += 8; n -= 8; }
    while (n--) *p++ = b;
}

void a_memcpy(void *dst, const void *src, usize n) {
    u8 *d = (u8 *)dst;
    const u8 *s = (const u8 *)src;
    while (n >= 16) {
        __asm__ volatile("movdqu (%1), %%xmm0; movdqu %%xmm0, (%0)" :: "r"(d), "r"(s) : "xmm0", "memory");
        d += 16; s += 16; n -= 16;
    }
    while (n >= 8) { *(u64 *)d = *(const u64 *)s; d += 8; s += 8; n -= 8; }
    while (n--) *d++ = *s++;
}

void a_strcpy(char *dst, const char *src, usize cap) {
    if (!cap) return;
    usize i = 0;
    while (src && src[i] && i + 1 < cap) { dst[i] = src[i]; i++; }
    dst[i] = 0;
}

void a_append(char *buf, usize *pos, usize cap, const char *s) {
    while (s && *s && *pos + 1 < cap) buf[(*pos)++] = *s++;
    if (cap) buf[*pos] = 0;
}

usize a_fmt_u64(char *buf, usize cap, u64 val) {
    char tmp[24];
    int n = 0;
    if (val == 0) tmp[n++] = '0';
    else while (val > 0) { tmp[n++] = (char)('0' + (val % 10)); val /= 10; }
    usize p = 0;
    while (n > 0 && p + 1 < cap) buf[p++] = tmp[--n];
    if (cap) buf[p] = 0;
    return p;
}

usize a_fmt_i64(char *buf, usize cap, i64 val) {
    if (!cap) return 0;
    if (cap == 1) { buf[0] = 0; return 0; }
    if (val < 0) {
        buf[0] = '-';
        u64 mag = (u64)(-(val + 1)) + 1ULL;
        return 1 + a_fmt_u64(buf + 1, cap - 1, mag);
    }
    return a_fmt_u64(buf, cap, (u64)val);
}

usize a_fmt_hex(char *buf, usize cap, u64 val, int width) {
    static const char h[] = "0123456789abcdef";
    usize p = 0;
    for (int i = width - 1; i >= 0 && p + 1 < cap; i--) buf[p++] = h[(val >> (i * 4)) & 0xF];
    if (cap) buf[p] = 0;
    return p;
}

void a_fmt_ipv4(u32 ip, char *buf, usize cap) {
    if (!cap) return;
    usize p = 0;
    for (int i = 0; i < 4; i++) {
        p += a_fmt_u64(buf + p, cap - p, (ip >> (24 - i * 8)) & 0xFFU);
        if (i < 3 && p + 1 < cap) buf[p++] = '.';
    }
    buf[p] = 0;
}

float a_sqrtf(float x) {
    if (x <= 0.0f) return 0.0f;
    float r;
    __asm__ volatile("sqrtss %1, %0" : "=x"(r) : "x"(x));
    return r;
}

float a_sinf(float x) {
    const float PI = 3.14159265f;
    const float TWO_PI = 6.28318530f;
    while (x > PI) x -= TWO_PI;
    while (x < -PI) x += TWO_PI;
    float x2 = x * x;
    return x * (1.0f - x2 * (1.0f / 6.0f - x2 * (1.0f / 120.0f - x2 / 5040.0f)));
}

float a_cosf(float x) {
    return a_sinf(x + 1.57079632f);
}

i64 a_abs64(i64 x) { return x < 0 ? -x : x; }

u32 a_rand(void) {
    u64 x = g_rng ^ sys_get_time_ns();
    x += 0x9E3779B97F4A7C15ULL;
    g_rng = x;
    x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ULL;
    x = (x ^ (x >> 27)) * 0x94D049BB133111EBULL;
    return (u32)((x ^ (x >> 31)) & 0xFFFFFFFFU);
}

static inline float f_clamp01(float x) { return x < 0.0f ? 0.0f : (x > 1.0f ? 1.0f : x); }

static inline u32 premul_pack(u32 a, u32 r, u32 g, u32 b) {
    if (a == 0) return 0;
    if (a >= 255) return 0xFF000000U | (r << 16) | (g << 8) | b;
    u32 pr = (r * a + 127U) / 255U;
    u32 pg = (g * a + 127U) / 255U;
    u32 pb = (b * a + 127U) / 255U;
    return (a << 24) | (pr << 16) | (pg << 8) | pb;
}

static inline u32 premul_over(u32 dst, u32 src_rgb, u32 sa) {
    if (sa == 0) return dst;
    if (sa >= 255) return 0xFF000000U | (src_rgb & 0x00FFFFFFU);
    u32 da = (dst >> 24) & 0xFFU;
    u32 sr = ((src_rgb >> 16) & 0xFFU) * sa;
    u32 sg = ((src_rgb >> 8)  & 0xFFU) * sa;
    u32 sb = ( src_rgb        & 0xFFU) * sa;
    u32 inv = 255U - sa;
    u32 dr = ((dst >> 16) & 0xFFU) * inv;
    u32 dg = ((dst >> 8)  & 0xFFU) * inv;
    u32 db = ( dst        & 0xFFU) * inv;
    u32 out_a = sa + ((da * inv + 127U) / 255U);
    if (out_a > 255U) out_a = 255U;
    u32 r = (sr + dr + 127U) / 255U;
    u32 g = (sg + dg + 127U) / 255U;
    u32 b = (sb + db + 127U) / 255U;
    if (r > 255U) r = 255U;
    if (g > 255U) g = 255U;
    if (b > 255U) b = 255U;
    return (out_a << 24) | (r << 16) | (g << 8) | b;
}

static inline u32 lerp_argb(u32 a, u32 b, u32 t256) {
    u32 it = 256U - t256;
    u32 ca = (((a >> 24) & 0xFFU) * it + ((b >> 24) & 0xFFU) * t256) >> 8;
    u32 cr = (((a >> 16) & 0xFFU) * it + ((b >> 16) & 0xFFU) * t256) >> 8;
    u32 cg = (((a >> 8)  & 0xFFU) * it + ((b >> 8)  & 0xFFU) * t256) >> 8;
    u32 cb = (( a        & 0xFFU) * it + ( b        & 0xFFU) * t256) >> 8;
    return (ca << 24) | (cr << 16) | (cg << 8) | cb;
}

static inline ARect rect_isect(ARect a, ARect b) {
    i32 x0 = a.x > b.x ? a.x : b.x;
    i32 y0 = a.y > b.y ? a.y : b.y;
    i32 x1 = (a.x + a.w) < (b.x + b.w) ? (a.x + a.w) : (b.x + b.w);
    i32 y1 = (a.y + a.h) < (b.y + b.h) ? (a.y + a.h) : (b.y + b.h);
    if (x1 <= x0 || y1 <= y0) return (ARect){ 0, 0, 0, 0 };
    return (ARect){ x0, y0, x1 - x0, y1 - y0 };
}

static inline float sdf_rrect(float px, float py, float cx, float cy, float hw, float hh, float r) {
    float qx = (px > cx ? px - cx : cx - px) - (hw - r);
    float qy = (py > cy ? py - cy : cy - py) - (hh - r);
    float ox = qx > 0.0f ? qx : 0.0f;
    float oy = qy > 0.0f ? qy : 0.0f;
    float ins = qx > qy ? qx : qy;
    if (ins > 0.0f) ins = 0.0f;
    return a_sqrtf(ox * ox + oy * oy) + ins - r;
}

void agfx_set_clip(ARect r) { g_clip = rect_isect(r, (ARect){ 0, 0, g_w, g_h }); }
void agfx_reset_clip(void) { g_clip = (ARect){ 0, 0, g_w, g_h }; }

void agfx_clear(u32 argb) {
    u32 a = (argb >> 24) & 0xFFU;
    u32 p = premul_pack(a, (argb >> 16) & 0xFFU, (argb >> 8) & 0xFFU, argb & 0xFFU);
    u64 p64 = ((u64)p << 32) | p;
    for (i32 y = 0; y < g_h; y++) {
        u32 *row = g_px + (usize)y * (usize)g_stride;
        i32 n = g_w;
        while (n >= 2) { *(u64 *)row = p64; row += 2; n -= 2; }
        if (n) *row = p;
    }
}

void agfx_fill_rect(i32 x, i32 y, i32 w, i32 h, u32 argb) {
    ARect c = rect_isect((ARect){ x, y, w, h }, g_clip);
    if (c.w <= 0 || c.h <= 0) return;
    u32 a = (argb >> 24) & 0xFFU;
    if (a == 0) return;
    if (a == 255) {
        u32 solid = argb | 0xFF000000U;
        u64 s64 = ((u64)solid << 32) | solid;
        for (i32 py = c.y; py < c.y + c.h; py++) {
            u32 *row = g_px + (usize)py * (usize)g_stride + c.x;
            i32 n = c.w;
            while (n >= 2) { *(u64 *)row = s64; row += 2; n -= 2; }
            if (n) *row = solid;
        }
    } else {
        for (i32 py = c.y; py < c.y + c.h; py++) {
            u32 *row = g_px + (usize)py * (usize)g_stride + c.x;
            for (i32 i = 0; i < c.w; i++) row[i] = premul_over(row[i], argb, a);
        }
    }
}

void agfx_hline(i32 x, i32 y, i32 w, u32 argb) { agfx_fill_rect(x, y, w, 1, argb); }
void agfx_vline(i32 x, i32 y, i32 h, u32 argb) { agfx_fill_rect(x, y, 1, h, argb); }

void agfx_fill_rrect(i32 x, i32 y, i32 w, i32 h, i32 r, u32 argb) {
    if (w <= 0 || h <= 0) return;
    u32 base_a = (argb >> 24) & 0xFFU;
    if (base_a == 0) return;
    if (r <= 0) { agfx_fill_rect(x, y, w, h, argb); return; }
    i32 max_r = (w < h ? w : h) / 2;
    if (r > max_r) r = max_r;
    ARect c = rect_isect((ARect){ x, y, w, h }, g_clip);
    if (c.w <= 0 || c.h <= 0) return;

    i32 iy0 = y + r, iy1 = y + h - r;
    if (iy1 > iy0) agfx_fill_rect(x, iy0, w, iy1 - iy0, argb);

    float cx = (float)x + (float)w * 0.5f, cy = (float)y + (float)h * 0.5f;
    float hw = (float)w * 0.5f, hh = (float)h * 0.5f, fr = (float)r;
    for (i32 py = c.y; py < c.y + c.h; py++) {
        if (py >= iy0 && py < iy1) continue;
        float fy = (float)py + 0.5f;
        u32 *row = g_px + (usize)py * (usize)g_stride;
        i32 mx0 = (x + r) > c.x ? (x + r) : c.x;
        i32 mx1 = (x + w - r) < (c.x + c.w) ? (x + w - r) : (c.x + c.w);
        for (i32 px = mx0; px < mx1; px++) row[px] = premul_over(row[px], argb, base_a);
        i32 lx1 = (x + r) < (c.x + c.w) ? (x + r) : (c.x + c.w);
        for (i32 px = c.x; px < lx1; px++) {
            float cov = f_clamp01(0.5f - sdf_rrect((float)px + 0.5f, fy, cx, cy, hw, hh, fr));
            u32 a = (u32)((float)base_a * cov);
            if (a) row[px] = premul_over(row[px], argb, a);
        }
        i32 rx0 = (x + w - r) > c.x ? (x + w - r) : c.x;
        for (i32 px = rx0; px < c.x + c.w; px++) {
            float cov = f_clamp01(0.5f - sdf_rrect((float)px + 0.5f, fy, cx, cy, hw, hh, fr));
            u32 a = (u32)((float)base_a * cov);
            if (a) row[px] = premul_over(row[px], argb, a);
        }
    }
}

void agfx_fill_rrect_vgrad(i32 x, i32 y, i32 w, i32 h, i32 r, u32 top_argb, u32 bot_argb) {
    if (w <= 0 || h <= 0) return;
    i32 max_r = (w < h ? w : h) / 2;
    if (r > max_r) r = max_r;
    ARect c = rect_isect((ARect){ x, y, w, h }, g_clip);
    if (c.w <= 0 || c.h <= 0) return;
    float cx = (float)x + (float)w * 0.5f, cy = (float)y + (float)h * 0.5f;
    float hw = (float)w * 0.5f, hh = (float)h * 0.5f, fr = (float)r;
    for (i32 py = c.y; py < c.y + c.h; py++) {
        u32 t = (h > 1) ? (u32)(((py - y) * 256) / (h - 1)) : 0;
        u32 col = lerp_argb(top_argb, bot_argb, t);
        u32 ba = (col >> 24) & 0xFFU;
        if (!ba) continue;
        float fy = (float)py + 0.5f;
        u32 *row = g_px + (usize)py * (usize)g_stride;
        bool in_cy = (py < y + r || py >= y + h - r);
        for (i32 px = c.x; px < c.x + c.w; px++) {
            if (!in_cy || (px >= x + r && px < x + w - r)) {
                row[px] = premul_over(row[px], col, ba);
            } else {
                float cov = f_clamp01(0.5f - sdf_rrect((float)px + 0.5f, fy, cx, cy, hw, hh, fr));
                u32 a = (u32)((float)ba * cov);
                if (a) row[px] = premul_over(row[px], col, a);
            }
        }
    }
}

void agfx_stroke_rrect_thick(i32 x, i32 y, i32 w, i32 h, i32 r, i32 thick, u32 argb) {
    if (w <= 0 || h <= 0 || thick <= 0) return;
    u32 base_a = (argb >> 24) & 0xFFU;
    if (!base_a) return;
    i32 max_r = (w < h ? w : h) / 2;
    if (r > max_r) r = max_r;
    ARect c = rect_isect((ARect){ x - 1, y - 1, w + 2, h + 2 }, g_clip);
    if (c.w <= 0 || c.h <= 0) return;
    float cx = (float)x + (float)w * 0.5f, cy = (float)y + (float)h * 0.5f;
    float hw = (float)w * 0.5f, hh = (float)h * 0.5f, fr = (float)r;
    float ft = (float)thick;
    for (i32 py = c.y; py < c.y + c.h; py++) {
        float fy = (float)py + 0.5f;
        u32 *row = g_px + (usize)py * (usize)g_stride;
        bool in_band_y = (py >= y + r && py < y + h - r);
        for (i32 px = c.x; px < c.x + c.w; px++) {
            if (in_band_y && px >= x + thick && px < x + w - thick) {
                px = x + w - thick - 1;
                continue;
            }
            float d = sdf_rrect((float)px + 0.5f, fy, cx, cy, hw, hh, fr);
            if (d > 1.0f || d < -(ft + 1.0f)) continue;
            float cov = f_clamp01(0.5f - d) * f_clamp01(d + ft + 0.5f);
            u32 a = (u32)((float)base_a * cov);
            if (a) row[px] = premul_over(row[px], argb, a);
        }
    }
}

void agfx_stroke_rrect(i32 x, i32 y, i32 w, i32 h, i32 r, u32 argb) {
    agfx_stroke_rrect_thick(x, y, w, h, r, 1, argb);
}

void agfx_fill_circle(i32 cx, i32 cy, i32 rad, u32 argb) {
    u32 base_a = (argb >> 24) & 0xFFU;
    if (!base_a || rad <= 0) return;
    ARect c = rect_isect((ARect){ cx - rad - 1, cy - rad - 1, rad * 2 + 3, rad * 2 + 3 }, g_clip);
    float fr = (float)rad;
    for (i32 py = c.y; py < c.y + c.h; py++) {
        float dy = (float)(py - cy);
        u32 *row = g_px + (usize)py * (usize)g_stride;
        for (i32 px = c.x; px < c.x + c.w; px++) {
            float dx = (float)(px - cx);
            float cov = f_clamp01(0.5f - (a_sqrtf(dx * dx + dy * dy) - fr));
            u32 a = (u32)((float)base_a * cov);
            if (a) row[px] = premul_over(row[px], argb, a);
        }
    }
}

void agfx_stroke_circle(i32 cx, i32 cy, i32 rad, u32 argb) {
    u32 base_a = (argb >> 24) & 0xFFU;
    if (!base_a || rad <= 0) return;
    ARect c = rect_isect((ARect){ cx - rad - 2, cy - rad - 2, rad * 2 + 5, rad * 2 + 5 }, g_clip);
    float fr = (float)rad;
    for (i32 py = c.y; py < c.y + c.h; py++) {
        float dy = (float)(py - cy);
        u32 *row = g_px + (usize)py * (usize)g_stride;
        for (i32 px = c.x; px < c.x + c.w; px++) {
            float dx = (float)(px - cx);
            float d = a_sqrtf(dx * dx + dy * dy) - fr;
            if (d < 0.0f) d = -d;
            float cov = f_clamp01(0.8f - d);
            u32 a = (u32)((float)base_a * cov);
            if (a) row[px] = premul_over(row[px], argb, a);
        }
    }
}

void agfx_draw_line_aa(i32 x0, i32 y0, i32 x1, i32 y1, u32 argb) {
    agfx_draw_line(x0, y0, x1, y1, argb, 1);
}

void agfx_draw_line(i32 x0, i32 y0, i32 x1, i32 y1, u32 argb, i32 thick) {
    u32 base_a = (argb >> 24) & 0xFFU;
    if (!base_a) return;
    i32 dx = x1 - x0, dy = y1 - y0;
    i32 minx = (x0 < x1 ? x0 : x1) - thick - 1, maxx = (x0 > x1 ? x0 : x1) + thick + 1;
    i32 miny = (y0 < y1 ? y0 : y1) - thick - 1, maxy = (y0 > y1 ? y0 : y1) + thick + 1;
    ARect c = rect_isect((ARect){ minx, miny, maxx - minx + 1, maxy - miny + 1 }, g_clip);
    float fdx = (float)dx, fdy = (float)dy;
    float len2 = fdx * fdx + fdy * fdy;
    float half = (float)thick * 0.5f;
    if (len2 < 0.01f) { agfx_fill_circle(x0, y0, thick / 2 + 1, argb); return; }
    for (i32 py = c.y; py < c.y + c.h; py++) {
        u32 *row = g_px + (usize)py * (usize)g_stride;
        for (i32 px = c.x; px < c.x + c.w; px++) {
            float vx = (float)(px - x0), vy = (float)(py - y0);
            float t = (vx * fdx + vy * fdy) / len2;
            if (t < 0.0f) t = 0.0f;
            if (t > 1.0f) t = 1.0f;
            float cx = t * fdx - vx, cy = t * fdy - vy;
            float cov = f_clamp01(0.6f - (a_sqrtf(cx * cx + cy * cy) - half));
            u32 a = (u32)((float)base_a * cov);
            if (a) row[px] = premul_over(row[px], argb, a);
        }
    }
}

void agfx_blit_rgb565_rrect(i32 x, i32 y, i32 w, i32 h, i32 r, const u16 *src, i32 sw, i32 sh) {
    if (!src || sw <= 0 || sh <= 0 || w <= 0 || h <= 0) return;
    ARect c = rect_isect((ARect){ x, y, w, h }, g_clip);
    if (c.w <= 0 || c.h <= 0) return;
    float fcx = (float)x + (float)w * 0.5f, fcy = (float)y + (float)h * 0.5f;
    float hw = (float)w * 0.5f, hh = (float)h * 0.5f, fr = (float)r;
    float sx_r = (float)sw / (float)w, sy_r = (float)sh / (float)h;
    float sc = sx_r < sy_r ? sx_r : sy_r;
    float ox = ((float)sw - (float)w * sc) * 0.5f;
    float oy = ((float)sh - (float)h * sc) * 0.5f;
    for (i32 py = c.y; py < c.y + c.h; py++) {
        float sy = oy + ((float)(py - y) + 0.5f) * sc - 0.5f;
        if (sy < 0.0f) sy = 0.0f;
        if (sy > (float)(sh - 1)) sy = (float)(sh - 1);
        i32 y0 = (i32)sy, y1 = y0 + 1 < sh ? y0 + 1 : y0;
        u32 fy = (u32)((sy - (float)y0) * 256.0f), ify = 256U - fy;
        const u16 *r0 = src + (usize)y0 * sw, *r1 = src + (usize)y1 * sw;
        u32 *dst = g_px + (usize)py * (usize)g_stride;
        bool in_cy = (r > 0) && (py < y + r || py >= y + h - r);
        for (i32 px = c.x; px < c.x + c.w; px++) {
            u32 cov_a = 255U;
            if (in_cy && (px < x + r || px >= x + w - r)) {
                float cov = f_clamp01(0.5f - sdf_rrect((float)px + 0.5f, (float)py + 0.5f, fcx, fcy, hw, hh, fr));
                if (cov <= 0.0f) continue;
                cov_a = (u32)(cov * 255.0f);
            }
            float sx = ox + ((float)(px - x) + 0.5f) * sc - 0.5f;
            if (sx < 0.0f) sx = 0.0f;
            if (sx > (float)(sw - 1)) sx = (float)(sw - 1);
            i32 x0 = (i32)sx, x1 = x0 + 1 < sw ? x0 + 1 : x0;
            u32 fx = (u32)((sx - (float)x0) * 256.0f), ifx = 256U - fx;
            u16 p00 = r0[x0], p10 = r0[x1], p01 = r1[x0], p11 = r1[x1];
            u32 w00 = (ifx * ify) >> 8, w10 = (fx * ify) >> 8, w01 = (ifx * fy) >> 8, w11 = (fx * fy) >> 8;
            u32 cr = ((((p00 >> 11) & 31U) * 255U / 31U) * w00 + (((p10 >> 11) & 31U) * 255U / 31U) * w10 +
                      (((p01 >> 11) & 31U) * 255U / 31U) * w01 + (((p11 >> 11) & 31U) * 255U / 31U) * w11) >> 8;
            u32 cg = ((((p00 >> 5) & 63U) * 255U / 63U) * w00 + (((p10 >> 5) & 63U) * 255U / 63U) * w10 +
                      (((p01 >> 5) & 63U) * 255U / 63U) * w01 + (((p11 >> 5) & 63U) * 255U / 63U) * w11) >> 8;
            u32 cb = (((p00 & 31U) * 255U / 31U) * w00 + ((p10 & 31U) * 255U / 31U) * w10 +
                      ((p01 & 31U) * 255U / 31U) * w01 + ((p11 & 31U) * 255U / 31U) * w11) >> 8;
            u32 col = (cr << 16) | (cg << 8) | cb;
            dst[px] = (cov_a >= 255U) ? (0xFF000000U | col) : premul_over(dst[px], col, cov_a);
        }
    }
}

void agfx_blit_argb(i32 x, i32 y, i32 w, i32 h, const u32 *src, i32 sw, i32 sh) {
    if (!src || sw <= 0 || sh <= 0 || w <= 0 || h <= 0) return;
    ARect c = rect_isect((ARect){ x, y, w, h }, g_clip);
    if (c.w <= 0 || c.h <= 0) return;
    for (i32 py = c.y; py < c.y + c.h; py++) {
        i32 sy = ((py - y) * sh) / h;
        if (sy < 0) sy = 0;
        if (sy >= sh) sy = sh - 1;
        const u32 *srow = src + (usize)sy * (usize)sw;
        u32 *drow = g_px + (usize)py * (usize)g_stride;
        for (i32 px = c.x; px < c.x + c.w; px++) {
            i32 sx = ((px - x) * sw) / w;
            if (sx < 0) sx = 0;
            if (sx >= sw) sx = sw - 1;
            u32 sp = srow[sx];
            u32 sa = sp >> 24;
            if (sa == 0) continue;
            if (sa >= 255U) drow[px] = sp;
            else drow[px] = premul_over(drow[px], sp & 0x00FFFFFFU, sa);
        }
    }
}

i32 agfx_text_wn(const AaFont *f, const char *s, usize len) {
    i32 w = 0;
    for (usize i = 0; i < len && s[i]; i++) {
        u8 ch = (u8)s[i];
        if (ch < 0x20 || ch > 0x7E) ch = '?';
        w += f->glyphs[ch - 0x20].advance;
    }
    return w;
}

i32 agfx_text_w(const AaFont *f, const char *s) {
    i32 w = 0;
    for (usize i = 0; s[i]; i++) {
        u8 ch = (u8)s[i];
        if (ch < 0x20 || ch > 0x7E) ch = '?';
        w += f->glyphs[ch - 0x20].advance;
    }
    return w;
}

i32 agfx_draw_textn(const AaFont *f, i32 x, i32 y, const char *s, usize len, u32 rgb) {
    i32 pen_x = x, baseline = y + f->ascent;
    u32 base_a = ((rgb >> 24) == 0) ? 255U : ((rgb >> 24) & 0xFFU);
    u32 col = rgb & 0x00FFFFFFU;
    for (usize i = 0; i < len && s[i]; i++) {
        u8 ch = (u8)s[i];
        if (ch < 0x20 || ch > 0x7E) ch = '?';
        const AaGlyph *g = &f->glyphs[ch - 0x20];
        if (g->w > 0 && g->h > 0) {
            i32 gx0 = pen_x + g->bearing_x, gy0 = baseline - g->bearing_y;
            const u8 *src = f->alpha + g->offset;
            for (u32 row = 0; row < g->h; row++) {
                i32 py = gy0 + (i32)row;
                if (py < g_clip.y || py >= g_clip.y + g_clip.h) continue;
                u32 *dst = g_px + (usize)py * (usize)g_stride;
                for (u32 cx = 0; cx < g->w; cx++) {
                    i32 px = gx0 + (i32)cx;
                    if (px < g_clip.x || px >= g_clip.x + g_clip.w) continue;
                    u32 ga = src[row * g->w + cx];
                    if (ga) dst[px] = premul_over(dst[px], col, (ga * base_a) / 255U);
                }
            }
        }
        pen_x += g->advance;
    }
    return pen_x;
}

i32 agfx_draw_text(const AaFont *f, i32 x, i32 y, const char *s, u32 rgb) {
    return agfx_draw_textn(f, x, y, s, u_strlen(s), rgb);
}

i32 agfx_draw_text_center(const AaFont *f, ARect r, const char *s, u32 rgb) {
    i32 tw = agfx_text_w(f, s);
    return agfx_draw_text(f, r.x + (r.w - tw) / 2, r.y + (r.h - f->line_height) / 2, s, rgb);
}

void agfx_draw_text_trunc(const AaFont *f, i32 x, i32 y, i32 max_w, const char *s, u32 rgb) {
    if (agfx_text_w(f, s) <= max_w) { agfx_draw_text(f, x, y, s, rgb); return; }
    i32 dot_w = agfx_text_w(f, "..");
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
    i32 px = agfx_draw_textn(f, x, y, s, n, rgb);
    agfx_draw_text(f, px, y, "..", rgb);
}

void aui_card(i32 x, i32 y, i32 w, i32 h) {
    bool lt = g_th->is_light;
    agfx_fill_rrect(x, y, w, h, 12, g_th->card_bg);
    i32 sh = (h * 2) / 5;
    if (sh > 2 && w > 4) {
        agfx_fill_rrect_vgrad(x + 1, y + 1, w - 2, sh, 11,
                              lt ? ARGB(64, 255, 255, 255) : ARGB(18, 255, 255, 255),
                              ARGB(0, 255, 255, 255));
    }
    agfx_stroke_rrect(x, y, w, h, 12, g_th->border_subtle);
    if (w > 28) {
        agfx_hline(x + 14, y + 1, w - 28, lt ? ARGB(190, 255, 255, 255) : ARGB(46, 255, 255, 255));
    }
}

void aui_button(ARect r, const char *label, bool primary, bool hovered) {
    u32 base = primary ? (hovered ? g_th->accent_hover : g_th->accent)
                       : (hovered ? g_th->surface_hover : g_th->pill_bg);
    u32 fg = primary ? g_th->accent_text : g_th->text_primary;
    u32 hi = lerp_argb(base, 0xFFFFFFFFU, primary ? 38U : (g_th->is_light ? 48U : 22U));
    u32 lo = lerp_argb(base, 0x00000000U, primary ? 26U : 12U);
    if (primary) hi = (hi & 0x00FFFFFFU) | (0xFFU << 24);
    if (primary) lo = (lo & 0x00FFFFFFU) | (0xFFU << 24);
    agfx_fill_rrect_vgrad(r.x, r.y, r.w, r.h, 8, hi, lo);
    if (!primary) agfx_stroke_rrect(r.x, r.y, r.w, r.h, 8, hovered ? g_th->border_light : g_th->border_subtle);
    if (r.w > 18) agfx_hline(r.x + 9, r.y + 1, r.w - 18, primary ? ARGB(88, 255, 255, 255) : ARGB(g_th->is_light ? 120 : 34, 255, 255, 255));
    agfx_draw_text_center(&g_font_ui12, r, label, fg);
}
