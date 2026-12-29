#include "bootsplash.h"
#include "fb.h"

/* Strictly integer/fixed-point (no FPU/SSE in Ring 0).
 * Geometry and palette are harmonized with user/gui/bootsplash_ui.c so the
 * handoff from Ring 0 Stage-1 into Ring 3 Stage-2 is seamless. */
static OliveFramebuffer g_sfb;
static bool g_ok = false;

static inline u32 pack_rgb(u32 r, u32 g, u32 b) {
    if (r > 255) r = 255;
    if (g > 255) g = 255;
    if (b > 255) b = 255;
    if (g_sfb.format == OLIVE_FB_RGBX) return r | (g << 8) | (b << 16);
    return b | (g << 8) | (r << 16);
}

static inline i32 splash_gy(i32 h) {
    return h / 2 + (h >= 1000 ? 132 : 102);
}

static inline i32 isin256(i32 x_mod_256) {
    /* Smooth parabolic sine approximation returning -256..256 */
    i32 t = x_mod_256 & 255;
    i32 neg = 0;
    if (t >= 128) { t -= 128; neg = 1; }
    i32 s = (t * (128 - t) * 4) / 16; /* peak 1024 / 4 = 256 at t=64 */
    if (s > 256) s = 256;
    return neg ? -s : s;
}

static inline i32 ridge_y(i32 x, i32 w, i32 gy, i32 layer) {
    i32 sc = (w > 0) ? w : 1;
    i32 u = (x * 256) / sc;
    if (layer == 0) {
        /* Far misty Mediterranean ridge */
        i32 wave = (isin256(u + 24) * 14 + isin256(u * 2 + 88) * 7 + isin256(u * 3 + 14) * 3) / 256;
        return gy - 26 - wave;
    }
    /* Near olive-grove terrace ridge */
    i32 wave = (isin256(u + 148) * 10 + isin256(u * 2 + 30) * 5) / 256;
    return gy - 6 - wave;
}

static inline void blend_px(i32 x, i32 y, u32 r, u32 g, u32 b, u32 a) {
    if (x < 0 || y < 0 || (u32)x >= g_sfb.width || (u32)y >= g_sfb.height) return;
    if (a == 0) return;
    u32 *p = (u32 *)g_sfb.virt_base + (usize)y * g_sfb.pixels_per_scanline + x;
    if (a >= 255) { *p = pack_rgb(r, g, b); return; }
    u32 d = *p;
    u32 dr, dg, db;
    if (g_sfb.format == OLIVE_FB_RGBX) {
        dr = d & 0xFFU; dg = (d >> 8) & 0xFFU; db = (d >> 16) & 0xFFU;
    } else {
        db = d & 0xFFU; dg = (d >> 8) & 0xFFU; dr = (d >> 16) & 0xFFU;
    }
    u32 ia = 255U - a;
    u32 nr = (r * a + dr * ia) / 255U;
    u32 ng = (g * a + dg * ia) / 255U;
    u32 nb = (b * a + db * ia) / 255U;
    *p = pack_rgb(nr, ng, nb);
}

static u32 isqrt32(u32 n) {
    u32 res = 0;
    u32 bit = 1U << 30;
    while (bit > n) bit >>= 2;
    while (bit != 0) {
        if (n >= res + bit) { n -= res + bit; res = (res >> 1) + bit; }
        else res >>= 1;
        bit >>= 2;
    }
    return res;
}

static void draw_disc(i32 cx, i32 cy, i32 rad, u32 r, u32 g, u32 b, u32 a) {
    if (rad <= 0) return;
    i32 r2 = rad * rad;
    for (i32 dy = -rad; dy <= rad; dy++) {
        for (i32 dx = -rad; dx <= rad; dx++) {
            i32 d2 = dx * dx + dy * dy;
            if (d2 <= r2) blend_px(cx + dx, cy + dy, r, g, b, a);
        }
    }
}

static void draw_glow_disc(i32 cx, i32 cy, i32 rad, u32 r, u32 g, u32 b, u32 max_a) {
    if (rad <= 0 || max_a == 0) return;
    i32 r2 = rad * rad;
    for (i32 dy = -rad; dy <= rad; dy++) {
        i32 dy2 = dy * dy;
        for (i32 dx = -rad; dx <= rad; dx++) {
            i32 d2 = dx * dx + dy2;
            if (d2 >= r2) continue;
            u32 inv = (u32)(r2 - d2);
            u32 f = (inv * 255U) / (u32)r2;
            u32 fall = (f * f) / 255U;
            u32 a = (fall * max_a) / 255U;
            if (a) blend_px(cx + dx, cy + dy, r, g, b, a);
        }
    }
}

static void draw_capsule(i32 x0, i32 y0, i32 x1, i32 y1, i32 rad0, i32 rad1,
                         u32 r, u32 g, u32 b) {
    i32 dx = x1 - x0;
    i32 dy = y1 - y0;
    i32 dist = (i32)isqrt32((u32)(dx * dx + dy * dy));
    i32 steps = dist > 0 ? dist : 1;
    for (i32 i = 0; i <= steps; i++) {
        i32 px = x0 + (dx * i) / steps;
        i32 py = y0 + (dy * i) / steps;
        i32 rad = rad0 + ((rad1 - rad0) * i) / steps;
        if (rad < 1) rad = 1;
        draw_disc(px, py, rad, r, g, b, 255);
    }
}

/* Angled elliptical leaf cluster (pure integer) */
static void draw_leaf(i32 cx, i32 cy, i32 len, i32 wid, i32 dir_x, i32 dir_y,
                      u32 r, u32 g, u32 b) {
    i32 dlen = (i32)isqrt32((u32)(dir_x * dir_x + dir_y * dir_y));
    if (dlen == 0) dlen = 1;
    i32 ux = (dir_x * 256) / dlen;
    i32 uy = (dir_y * 256) / dlen;
    i32 vx = -uy, vy = ux;
    i32 bound = len + wid + 2;
    for (i32 py = cy - bound; py <= cy + bound; py++) {
        for (i32 px = cx - bound; px <= cx + bound; px++) {
            i32 dx = px - cx, dy = py - cy;
            i32 lx = (dx * ux + dy * uy) / 256;
            i32 ly = (dx * vx + dy * vy) / 256;
            if (len < 1 || wid < 1) continue;
            i32 e = (lx * lx * 256) / (len * len) + (ly * ly * 256) / (wid * wid);
            if (e <= 256) {
                u32 a = e > 200 ? (u32)((256 - e) * 255 / 56) : 255U;
                blend_px(px, py, r, g, b, a);
            }
        }
    }
}

static void draw_progress(u32 stage) {
    i32 w = (i32)g_sfb.width;
    i32 h = (i32)g_sfb.height;
    i32 gy = splash_gy(h);
    i32 bw = 240;
    i32 bh = 4;
    i32 bx = (w - bw) / 2;
    i32 by = gy + 96;
    if (bx < 0 || by < 0 || bx + bw > w || by + bh > h) return;

    /* Rounded dark trough matching Stage 2 progress pill */
    for (i32 dy = 0; dy < bh; dy++) {
        for (i32 dx = 0; dx < bw; dx++) {
            bool corner = ((dy == 0 || dy == bh - 1) && (dx == 0 || dx == bw - 1));
            if (corner) continue;
            u32 *p = (u32 *)g_sfb.virt_base + (usize)(by + dy) * g_sfb.pixels_per_scanline + (bx + dx);
            *p = pack_rgb(36, 48, 40);
        }
    }

    /* Stage 1 smoothly fills first half (0..50%) in warm olive-gold gradient */
    u32 st = stage > 5U ? 5U : stage;
    i32 fw = (bw * (i32)st) / 10;
    if (fw < 6 && st > 0) fw = 6;
    for (i32 dy = 0; dy < bh; dy++) {
        for (i32 dx = 0; dx < fw; dx++) {
            bool corner = ((dy == 0 || dy == bh - 1) && (dx == 0 || dx == bw - 1));
            if (corner) continue;
            u32 t = (u32)((dx * 255) / (bw > 1 ? bw - 1 : 1));
            u32 cr = 118U + (t * 68U) / 255U;
            u32 cg = 166U + (t * 54U) / 255U;
            u32 cb = 74U  + (t * 42U) / 255U;
            u32 *p = (u32 *)g_sfb.virt_base + (usize)(by + dy) * g_sfb.pixels_per_scanline + (bx + dx);
            *p = pack_rgb(cr, cg, cb);
        }
    }
}

void bootsplash_init(const OliveFramebuffer *fb) {
    if (!fb || fb->virt_base == 0 || fb->width < 640 || fb->height < 480) {
        g_ok = false;
        return;
    }
    g_sfb = *fb;
    g_ok = true;
    fb_set_splash_mode(true);

    i32 w = (i32)g_sfb.width;
    i32 h = (i32)g_sfb.height;
    i32 cx = w / 2;
    i32 cy = h / 2 - 10;
    i32 gy = splash_gy(h);
    i32 hcx = cx;
    i32 hcy = cy - 76;

    i64 max_r2 = ((i64)w * (i64)w) / 4 + ((i64)h * (i64)h) / 4;
    if (max_r2 < 1) max_r2 = 1;
    i32 halo_rad = (h >= 1000) ? 400 : 300;
    i64 halo_r2 = (i64)halo_rad * (i64)halo_rad;
    u32 *base = (u32 *)g_sfb.virt_base;

    /* Precompute ridge heights once per column */
    for (i32 y = 0; y < h; y++) {
        i64 dy = (i64)(y - cy);
        i64 dy2 = dy * dy;
        i64 hdy = (i64)(y - hcy);
        i64 hdy2 = hdy * hdy;
        u32 *row = base + (usize)y * g_sfb.pixels_per_scanline;

        for (i32 x = 0; x < w; x++) {
            i64 dx = (i64)(x - cx);
            i64 d2 = dx * dx + dy2;
            i32 t = (i32)((d2 * 255) / max_r2);
            if (t > 255) t = 255;
            i32 inv = 255 - t;
            i32 g1 = (inv * inv) / 255;

            /* Subtle warm dawn canopy glow matching Stage-2 initial bloom */
            i64 hdx = (i64)(x - hcx);
            i64 hd2 = hdx * hdx + hdy2;
            u32 halo = 0;
            if (hd2 < halo_r2) {
                u32 ht = (u32)(((halo_r2 - hd2) * 255) / halo_r2);
                halo = (ht * ht) / 255U;
                halo = (halo * ht) / 255U;
            }

            i32 r = 6  + (g1 * 13) / 255 + (i32)((halo * 26U) / 255U);
            i32 g = 11 + (g1 * 20) / 255 + (i32)((halo * 34U) / 255U);
            i32 b = 10 + (g1 * 15) / 255 + (i32)((halo * 16U) / 255U);

            /* Subtle Mediterranean rolling hills near the horizon */
            i32 far_y = ridge_y(x, w, gy, 0);
            i32 near_y = ridge_y(x, w, gy, 1);
            if (y >= far_y && y < near_y) {
                i32 depth = y - far_y;
                if (depth < 8) {
                    /* Soft misty horizon crest */
                    i32 mist = (8 - depth) * 2;
                    r += mist; g += mist + 1; b += mist;
                } else {
                    r = (r * 3 + 12) / 4;
                    g = (g * 3 + 18) / 4;
                    b = (b * 3 + 14) / 4;
                }
            } else if (y >= near_y) {
                i32 drop = y - near_y;
                if (drop > 180) drop = 180;
                r = 10 - (drop * 4) / 180;
                g = 15 - (drop * 6) / 180;
                b = 11 - (drop * 4) / 180;
            }

            /* 1-LSB deterministic dither to avoid gradient banding */
            u32 hsh = ((u32)x * 73856093U) ^ ((u32)y * 19349663U);
            i32 gr = (i32)((hsh >> 8) & 1U);
            r += gr; g += gr; b += gr;
            if (r < 0) r = 0; if (r > 255) r = 255;
            if (g < 0) g = 0; if (g > 255) g = 255;
            if (b < 0) b = 0; if (b > 255) b = 255;
            row[x] = pack_rgb((u32)r, (u32)g, (u32)b);
        }
    }

    /* Subtle twilight stars in the upper sky */
    u32 rng = 0x51A7F00Du;
    for (i32 i = 0; i < 64; i++) {
        rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5;
        i32 sx = (i32)(rng % (u32)w);
        rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5;
        i32 max_sy = gy - 110;
        if (max_sy < 40) max_sy = 40;
        i32 sy = (i32)(rng % (u32)max_sy);
        u32 br = 55U + (rng & 63U);
        blend_px(sx, sy, br + 20U, br + 28U, br + 24U, br);
    }

    /* Soft shadowed earth mound + glowing olive seed anchored at unified gy */
    for (i32 dx = -104; dx <= 104; dx++) {
        i32 mh = 10 - (dx * dx) / 1100;
        if (mh > 0) {
            i32 ax = dx < 0 ? -dx : dx;
            u32 fade = (ax < 104) ? (u32)((104 - ax) * 200 / 104) : 0U;
            for (i32 dy = 0; dy < mh; dy++) {
                blend_px(cx + dx, gy + 2 + dy, 22, 30, 20, fade);
            }
        }
    }
    draw_glow_disc(cx, gy - 4, 18, 178, 214, 108, 72);
    draw_disc(cx, gy - 3, 5, 134, 172, 82, 255);
    draw_progress(0);
}

void bootsplash_stage(u32 stage) {
    if (!g_ok || fb_is_gui_active()) return;
    i32 h = (i32)g_sfb.height;
    i32 cx = (i32)g_sfb.width / 2;
    i32 gy = splash_gy(h);
    i32 sc = (h >= 1000) ? 128 : 100; /* 1.28x on 1080p+, 1.0x on 720p */
    #define S(v) (((v) * sc) / 100)

    if (stage >= 1) {
        draw_capsule(cx, gy - S(2), cx - S(26), gy + S(6), S(7), S(2), 78, 62, 44);
        draw_capsule(cx, gy - S(2), cx + S(28), gy + S(6), S(7), S(2), 88, 72, 50);
        draw_capsule(cx, gy, cx - S(5), gy - S(40), S(12), S(8), 92, 74, 52);
    }
    if (stage >= 2) {
        draw_capsule(cx - S(5), gy - S(40), cx + S(4), gy - S(82), S(8), S(6), 102, 84, 58);
    }
    if (stage >= 3) {
        draw_capsule(cx + S(2), gy - S(76), cx - S(38), gy - S(108), S(5), S(2), 98, 80, 56);
        draw_capsule(cx + S(4), gy - S(82), cx + S(4),  gy - S(124), S(5), S(2), 106, 86, 60);
        draw_capsule(cx + S(4), gy - S(78), cx + S(46), gy - S(106), S(5), S(2), 96, 78, 54);
    }
    if (stage >= 4) {
        draw_capsule(cx - S(26), gy - S(96), cx - S(56), gy - S(120), S(3), S(1), 98, 82, 58);
        draw_capsule(cx + S(30), gy - S(92), cx + S(62), gy - S(118), S(3), S(1), 98, 82, 58);
        draw_leaf(cx - S(52), gy - S(122), S(13), S(4), -2, -1, 108, 148, 82);
        draw_leaf(cx - S(34), gy - S(116), S(12), S(4), -1, -2, 134, 176, 96);
        draw_leaf(cx + S(2),  gy - S(132), S(14), S(4),  0, -2, 152, 192, 104);
        draw_leaf(cx + S(52), gy - S(120), S(13), S(4),  2, -1, 104, 142, 76);
    }
    if (stage >= 5) {
        draw_leaf(cx - S(62), gy - S(108), S(12), S(4), -3,  0, 94, 132, 72);
        draw_leaf(cx - S(18), gy - S(128), S(13), S(4), -1, -2, 154, 194, 106);
        draw_leaf(cx + S(18), gy - S(128), S(13), S(4),  1, -2, 158, 198, 108);
        draw_leaf(cx + S(64), gy - S(108), S(12), S(4),  3,  0, 96, 134, 74);
        draw_leaf(cx - S(6),  gy - S(140), S(12), S(4), -1, -2, 172, 214, 116);
        draw_leaf(cx + S(10), gy - S(140), S(12), S(4),  1, -2, 172, 214, 116);
        draw_glow_disc(cx, gy - S(138), S(26), 192, 224, 118, 40);
    }
    #undef S
    draw_progress(stage);
}
