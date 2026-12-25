#include "bootsplash.h"
#include "fb.h"

/* Strictly integer/fixed-point (no FPU/SSE in Ring 0). */
static OliveFramebuffer g_sfb;
static bool g_ok = false;

static inline u32 pack_rgb(u32 r, u32 g, u32 b) {
    if (r > 255) r = 255;
    if (g > 255) g = 255;
    if (b > 255) b = 255;
    if (g_sfb.format == OLIVE_FB_RGBX) return r | (g << 8) | (b << 16);
    return b | (g << 8) | (r << 16);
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
    i32 bw = 220;
    i32 bh = 3;
    i32 bx = (w - bw) / 2;
    i32 by = h / 2 + 150;
    for (i32 y = by; y < by + bh; y++) {
        for (i32 x = bx; x < bx + bw; x++) {
            u32 *p = (u32 *)g_sfb.virt_base + (usize)y * g_sfb.pixels_per_scanline + x;
            *p = pack_rgb(36, 46, 38);
        }
    }
    i32 fw = (bw * (i32)(stage > 5 ? 5 : stage)) / 10; /* Stage 1 fills first half (0..50%) */
    for (i32 y = by; y < by + bh; y++) {
        for (i32 x = bx; x < bx + fw; x++) {
            u32 *p = (u32 *)g_sfb.virt_base + (usize)y * g_sfb.pixels_per_scanline + x;
            *p = pack_rgb(162, 206, 94);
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

    /* Deep warm obsidian-emerald backdrop with subtle radial lantern glow */
    i32 w = (i32)g_sfb.width;
    i32 h = (i32)g_sfb.height;
    i32 cx = w / 2;
    i32 cy = h / 2 + 10;
    i32 max_r2 = (w * w) / 4 + (h * h) / 4;
    if (max_r2 < 1) max_r2 = 1;
    u32 *base = (u32 *)g_sfb.virt_base;

    for (i32 y = 0; y < h; y++) {
        i32 dy = y - cy;
        i32 dy2 = dy * dy;
        u32 *row = base + (usize)y * g_sfb.pixels_per_scanline;
        for (i32 x = 0; x < w; x++) {
            i32 dx = x - cx;
            i32 d2 = dx * dx + dy2;
            i32 t = (d2 * 255) / max_r2;
            if (t > 255) t = 255;
            i32 inv = 255 - t;
            i32 glow = (inv * inv) / 255;
            u32 r = (u32)(9 + (glow * 24) / 255);
            u32 g = (u32)(13 + (glow * 31) / 255);
            u32 b = (u32)(11 + (glow * 18) / 255);
            row[x] = pack_rgb(r, g, b);
        }
    }

    /* Soft shadowed earth mound + olive seed */
    i32 gx = cx;
    i32 gy = cy + 92;
    for (i32 dx = -84; dx <= 84; dx++) {
        i32 mh = 8 - (dx * dx) / 900;
        if (mh > 0) {
            for (i32 dy = 0; dy < mh; dy++) {
                u32 fade = (u32)(255 - (dx < 0 ? -dx : dx) * 3);
                if (fade > 255) fade = 0;
                blend_px(gx + dx, gy + dy, 46, 56, 38, fade / 2);
            }
        }
    }
    draw_disc(gx, gy - 3, 5, 118, 148, 72, 255);
    draw_progress(0);
}

void bootsplash_stage(u32 stage) {
    if (!g_ok || fb_is_gui_active()) return;
    i32 cx = (i32)g_sfb.width / 2;
    i32 gy = (i32)g_sfb.height / 2 + 102;

    if (stage >= 1) {
        /* Root flares + lower trunk */
        draw_capsule(cx, gy - 2, cx - 22, gy + 5, 7, 2, 74, 58, 42);
        draw_capsule(cx, gy - 2, cx + 24, gy + 5, 7, 2, 82, 66, 48);
        draw_capsule(cx, gy, cx - 4, gy - 38, 11, 8, 86, 68, 48);
    }
    if (stage >= 2) {
        /* Mid gnarled trunk */
        draw_capsule(cx - 4, gy - 38, cx + 5, gy - 76, 8, 6, 94, 76, 54);
    }
    if (stage >= 3) {
        /* Primary Mediterranean boughs */
        draw_capsule(cx + 3, gy - 70, cx - 34, gy - 102, 5, 2, 92, 74, 52);
        draw_capsule(cx + 5, gy - 76, cx + 4, gy - 118, 5, 2, 98, 78, 56);
        draw_capsule(cx + 5, gy - 72, cx + 42, gy - 100, 5, 2, 90, 72, 50);
    }
    if (stage >= 4) {
        /* Secondary twigs + early sage leaf sprouts */
        draw_capsule(cx - 24, gy - 92, cx - 50, gy - 114, 3, 1, 92, 76, 54);
        draw_capsule(cx + 28, gy - 88, cx + 56, gy - 112, 3, 1, 92, 76, 54);
        draw_leaf(cx - 46, gy - 116, 12, 4, -2, -1, 108, 146, 78);
        draw_leaf(cx - 32, gy - 110, 11, 4, -1, -2, 134, 174, 92);
        draw_leaf(cx + 2,  gy - 126, 13, 4,  0, -2, 148, 188, 98);
        draw_leaf(cx + 46, gy - 114, 12, 4,  2, -1, 102, 138, 72);
    }
    if (stage >= 5) {
        /* Buds filling in right before Ring 3 takes over with the full AA bloom */
        draw_leaf(cx - 56, gy - 102, 11, 4, -3,  0, 92, 126, 68);
        draw_leaf(cx - 18, gy - 122, 12, 4, -1, -2, 152, 192, 102);
        draw_leaf(cx + 18, gy - 122, 12, 4,  1, -2, 156, 196, 104);
        draw_leaf(cx + 58, gy - 102, 11, 4,  3,  0, 94, 128, 70);
        draw_leaf(cx - 6,  gy - 134, 11, 4, -1, -2, 168, 210, 112);
        draw_leaf(cx + 10, gy - 134, 11, 4,  1, -2, 168, 210, 112);
    }
    draw_progress(stage);
}
