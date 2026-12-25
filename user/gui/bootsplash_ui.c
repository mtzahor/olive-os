#include "gui.h"
#include "../olive.h"

/* Ring 3 Growing Olive Tree Boot Splash & Replayable Botanical Finale.
 * Sculptural single-trunk gnarled Mediterranean olive tree with organic bark
 * fissures, seamlessly tapered S-curved boughs, layered lance-shaped silvery-
 * sage foliage, glossy olives, sunlit canopy halo, drifting golden pollen
 * bokeh, clean typography, and silky crossfade into the desktop wallpaper. */

typedef struct {
    float x0, y0, x1, y1, x2, y2, x3, y3;
    float r0, r1;
    float t_start, t_end;
    u8    tier; /* 0=trunk, 1=root/bough, 2=twig */
} Branch;

typedef struct {
    float x, y;
    float angle;
    float len, wid;
    float t_start;
    u8    layer; /* 0=deep shadow, 1=silver sage, 2=sunlit crown */
} Leaf;

typedef struct {
    float x, y, r;
    float t_start;
    bool  dark;
} OliveFruit;

typedef struct {
    float x, y, vx, vy, r, phase;
} Mote;

#define MAX_BRANCHES 32
#define MAX_LEAVES   400
#define MAX_FRUITS   24
#define MAX_MOTES    26

static Branch     s_br[MAX_BRANCHES];
static int        s_nbr = 0;
static Leaf       s_lf[MAX_LEAVES];
static int        s_nlf = 0;
static OliveFruit s_fr[MAX_FRUITS];
static int        s_nfr = 0;
static Mote       s_motes[MAX_MOTES];
static u32        s_rng = 0x7A41C0DEu;
static bool       s_built = false;

static inline u32 xr(void) {
    u32 x = s_rng;
    x ^= x << 13; x ^= x >> 17; x ^= x << 5;
    s_rng = x;
    return x;
}

static inline float rf(float lo, float hi) {
    return lo + ((float)(xr() & 0xFFFFU) / 65535.0f) * (hi - lo);
}

static inline float sp_sqrt(float x) {
    if (x <= 0.0f) return 0.0f;
    float r;
    __asm__ volatile("sqrtss %1, %0" : "=x"(r) : "x"(x));
    return r;
}

static float sp_sin(float x) {
    const float PI = 3.14159265f, TP = 6.28318531f;
    x -= TP * (float)(i32)(x / TP);
    if (x > PI) x -= TP;
    if (x < -PI) x += TP;
    float y = 1.27323954f * x - 0.405284735f * x * (x < 0.0f ? -x : x);
    return 0.225f * (y * (y < 0.0f ? -y : y) - y) + y;
}

static float sp_cos(float x) {
    return sp_sin(x + 1.57079633f);
}

static inline float clamp01(float x) {
    return x < 0.0f ? 0.0f : (x > 1.0f ? 1.0f : x);
}

static inline float ease_out_cubic(float t) {
    t = clamp01(t);
    float u = 1.0f - t;
    return 1.0f - u * u * u;
}

static inline float ease_out_back(float t) {
    t = clamp01(t);
    const float c1 = 1.50f;
    const float c3 = c1 + 1.0f;
    float u = t - 1.0f;
    return 1.0f + c3 * u * u * u + c1 * u * u;
}

static inline u32 blend_px_raw(u32 dst, u32 sr, u32 sg, u32 sb, u32 a) {
    if (a == 0) return dst;
    if (a >= 255) return 0xFF000000U | (sr << 16) | (sg << 8) | sb;
    u32 ia = 255U - a;
    u32 dr = (dst >> 16) & 0xFFU;
    u32 dg = (dst >> 8) & 0xFFU;
    u32 db = dst & 0xFFU;
    u32 nr = (sr * a + dr * ia + 128U) >> 8;
    u32 ng = (sg * a + dg * ia + 128U) >> 8;
    u32 nb = (sb * a + db * ia + 128U) >> 8;
    return 0xFF000000U | (nr << 16) | (ng << 8) | nb;
}

static inline void bez_eval(const Branch *b, float t, float *ox, float *oy) {
    float u = 1.0f - t;
    float u2 = u * u, t2 = t * t;
    *ox = u2 * u * b->x0 + 3.0f * u2 * t * b->x1 + 3.0f * u * t2 * b->x2 + t2 * t * b->x3;
    *oy = u2 * u * b->y0 + 3.0f * u2 * t * b->y1 + 3.0f * u * t2 * b->y2 + t2 * t * b->y3;
}

static void add_branch(float x0, float y0, float x1, float y1, float x2, float y2, float x3, float y3,
                       float r0, float r1, float ts, float te, u8 tier) {
    if (s_nbr >= MAX_BRANCHES) return;
    s_br[s_nbr++] = (Branch){ x0, y0, x1, y1, x2, y2, x3, y3, r0, r1, ts, te, tier };
}

static void add_foliage_cluster(float cx, float cy, float rx, float ry, int count, float t_base) {
    for (int i = 0; i < count && s_nlf < MAX_LEAVES; i++) {
        float ang = rf(0.0f, 6.2831853f);
        float dist = sp_sqrt(rf(0.04f, 1.0f));
        float lx = cx + sp_cos(ang) * rx * dist;
        float ly = cy + sp_sin(ang) * ry * dist;
        float leaf_ang = ang + rf(-0.85f, 0.85f);
        float len = rf(9.0f, 16.5f);
        float wid = len * rf(0.24f, 0.34f);
        float sun = clamp01(((cy - ly) / (ry + 1.0f)) * 0.52f + ((cx - lx) / (rx + 1.0f)) * 0.28f + 0.44f);
        u8 layer = (sun > 0.68f) ? 2 : (sun > 0.36f ? 1 : 0);
        float ts = t_base + rf(0.0f, 0.26f) + (float)layer * 0.04f;
        s_lf[s_nlf++] = (Leaf){ lx, ly, leaf_ang, len, wid, ts, layer };
    }
    if (s_nfr < MAX_FRUITS && (xr() & 1U)) {
        for (int k = 0; k < 2 && s_nfr < MAX_FRUITS; k++) {
            float fx = cx + rf(-rx * 0.52f, rx * 0.52f);
            float fy = cy + rf(-ry * 0.15f, ry * 0.58f);
            s_fr[s_nfr++] = (OliveFruit){ fx, fy, rf(3.0f, 4.1f), t_base + rf(0.18f, 0.34f), (xr() & 3U) != 0 };
        }
    }
}

static void build_tree_geometry(void) {
    if (s_built) return;
    s_built = true;
    s_rng = 0x7A41C0DEu;
    s_nbr = s_nlf = s_nfr = 0;

    float cx = (float)g_fb_w * 0.5f;
    float gy = (float)g_fb_h * 0.5f + ((g_fb_h >= 1000) ? 132.0f : 102.0f);
    float sc = (g_fb_h >= 1000) ? 1.28f : 1.0f;

    /* Graceful flaring Mediterranean roots emerging seamlessly from trunk base */
    add_branch(cx - 2*sc, gy - 6*sc,  cx - 22*sc, gy + 1*sc, cx - 48*sc, gy + 5*sc, cx - 78*sc, gy + 8*sc,  8.8f*sc, 1.5f*sc, 0.00f, 0.22f, 1);
    add_branch(cx + 3*sc, gy - 6*sc,  cx + 26*sc, gy + 1*sc, cx + 52*sc, gy + 5*sc, cx + 82*sc, gy + 8*sc,  9.2f*sc, 1.5f*sc, 0.00f, 0.23f, 1);
    add_branch(cx - 1*sc, gy - 5*sc,  cx - 12*sc, gy + 5*sc, cx - 26*sc, gy + 8*sc, cx - 38*sc, gy + 10*sc, 5.2f*sc, 1.2f*sc, 0.03f, 0.21f, 1);
    add_branch(cx + 3*sc, gy - 5*sc,  cx + 15*sc, gy + 5*sc, cx + 30*sc, gy + 8*sc, cx + 44*sc, gy + 10*sc, 5.4f*sc, 1.2f*sc, 0.03f, 0.22f, 1);

    /* ONE sculptural ancient gnarled olive trunk (exponential taper + S-curve) */
    add_branch(cx, gy - 2*sc, cx - 20*sc, gy - 44*sc, cx + 18*sc, gy - 86*sc, cx + 2*sc, gy - 128*sc, 19.5f*sc, 9.5f*sc, 0.00f, 0.34f, 0);

    /* Asymmetrical wide Mediterranean boughs rooted seamlessly inside the crown fork */
    add_branch(cx - 1*sc, gy - 116*sc, cx - 32*sc, gy - 134*sc, cx - 82*sc, gy - 138*sc, cx - 142*sc, gy - 160*sc, 7.6f*sc, 2.3f*sc, 0.22f, 0.54f, 1);
    add_branch(cx - 1*sc, gy - 118*sc, cx - 18*sc, gy - 160*sc, cx - 50*sc, gy - 190*sc, cx - 78*sc,  gy - 222*sc, 6.8f*sc, 2.1f*sc, 0.25f, 0.56f, 1);
    add_branch(cx + 1*sc, gy - 118*sc, cx + 12*sc, gy - 164*sc, cx + 34*sc, gy - 196*sc, cx + 62*sc,  gy - 228*sc, 7.0f*sc, 2.1f*sc, 0.26f, 0.57f, 1);
    add_branch(cx + 1*sc, gy - 114*sc, cx + 42*sc, gy - 128*sc, cx + 96*sc, gy - 136*sc, cx + 152*sc, gy - 156*sc, 7.6f*sc, 2.3f*sc, 0.23f, 0.55f, 1);

    /* Secondary sculptural twigs fanning into airy canopy clouds */
    add_branch(cx - 72*sc,  gy - 136*sc, cx - 108*sc, gy - 124*sc, cx - 136*sc, gy - 116*sc, cx - 164*sc, gy - 112*sc, 3.2f*sc, 1.0f*sc, 0.38f, 0.62f, 2);
    add_branch(cx - 104*sc, gy - 144*sc, cx - 128*sc, gy - 172*sc, cx - 144*sc, gy - 188*sc, cx - 152*sc, gy - 204*sc, 3.0f*sc, 0.9f*sc, 0.40f, 0.64f, 2);
    add_branch(cx - 46*sc,  gy - 178*sc, cx - 80*sc,  gy - 190*sc, cx - 104*sc, gy - 208*sc, cx - 118*sc, gy - 224*sc, 2.9f*sc, 0.9f*sc, 0.42f, 0.66f, 2);
    add_branch(cx - 32*sc,  gy - 172*sc, cx - 14*sc,  gy - 204*sc, cx - 12*sc,  gy - 232*sc, cx - 20*sc,  gy - 250*sc, 3.0f*sc, 0.9f*sc, 0.43f, 0.67f, 2);
    add_branch(cx + 24*sc,  gy - 176*sc, cx + 10*sc,  gy - 208*sc, cx + 12*sc,  gy - 238*sc, cx + 22*sc,  gy - 254*sc, 3.0f*sc, 0.9f*sc, 0.44f, 0.68f, 2);
    add_branch(cx + 42*sc,  gy - 182*sc, cx + 76*sc,  gy - 192*sc, cx + 104*sc, gy - 208*sc, cx + 122*sc, gy - 224*sc, 2.9f*sc, 0.9f*sc, 0.43f, 0.67f, 2);
    add_branch(cx + 80*sc,  gy - 134*sc, cx + 116*sc, gy - 122*sc, cx + 146*sc, gy - 114*sc, cx + 170*sc, gy - 108*sc, 3.2f*sc, 1.0f*sc, 0.39f, 0.63f, 2);
    add_branch(cx + 110*sc, gy - 142*sc, cx + 134*sc, gy - 168*sc, cx + 152*sc, gy - 186*sc, cx + 162*sc, gy - 200*sc, 3.0f*sc, 0.9f*sc, 0.41f, 0.65f, 2);
    add_branch(cx + 2*sc,   gy - 124*sc, cx - 4*sc,   gy - 166*sc, cx + 12*sc,  gy - 198*sc, cx + 2*sc,   gy - 236*sc, 4.0f*sc, 1.0f*sc, 0.32f, 0.60f, 2);

    /* Lush billowing olive canopy clouds (380 delicate leaves in 3 depth layers) */
    add_foliage_cluster(cx - 140*sc, gy - 150*sc, 62*sc, 34*sc, 42, 0.47f);
    add_foliage_cluster(cx - 158*sc, gy - 118*sc, 42*sc, 24*sc, 26, 0.49f);
    add_foliage_cluster(cx - 108*sc, gy - 202*sc, 54*sc, 30*sc, 36, 0.51f);
    add_foliage_cluster(cx - 54*sc,  gy - 224*sc, 58*sc, 32*sc, 40, 0.53f);
    add_foliage_cluster(cx - 2*sc,   gy - 242*sc, 64*sc, 35*sc, 48, 0.54f);
    add_foliage_cluster(cx + 54*sc,  gy - 224*sc, 58*sc, 32*sc, 40, 0.53f);
    add_foliage_cluster(cx + 114*sc, gy - 202*sc, 54*sc, 30*sc, 36, 0.51f);
    add_foliage_cluster(cx + 144*sc, gy - 150*sc, 62*sc, 34*sc, 42, 0.47f);
    add_foliage_cluster(cx + 162*sc, gy - 116*sc, 42*sc, 24*sc, 26, 0.49f);
    add_foliage_cluster(cx + 2*sc,   gy - 178*sc, 78*sc, 34*sc, 44, 0.45f);

    /* Painter's sort: back shadow -> mid sage -> sunlit golden crown */
    for (int i = 0; i < s_nlf; i++) {
        for (int j = i + 1; j < s_nlf; j++) {
            if (s_lf[j].layer < s_lf[i].layer) {
                Leaf tmp = s_lf[i]; s_lf[i] = s_lf[j]; s_lf[j] = tmp;
            }
        }
    }

    for (int i = 0; i < MAX_MOTES; i++) {
        s_motes[i] = (Mote){
            .x = cx + rf(-300.0f, 300.0f),
            .y = gy + rf(-290.0f, 10.0f),
            .vx = rf(-10.0f, 10.0f),
            .vy = rf(-18.0f, -5.0f),
            .r = rf(1.4f, 3.6f),
            .phase = rf(0.0f, 6.2831853f),
        };
    }
}

static void render_backdrop(u32 *dst, float bloom) {
    i32 w = (i32)g_fb_w;
    i32 h = (i32)g_fb_h;
    float cx = (float)w * 0.5f;
    float cy = (float)h * 0.5f - 10.0f;
    float max_r2 = cx * cx + cy * cy;
    float inv_max = 1.0f / (max_r2 > 1.0f ? max_r2 : 1.0f);
    float hcx = cx;
    float hcy = cy - 76.0f;
    float halo_r2 = 310.0f * 310.0f;
    float inv_halo = 1.0f / halo_r2;

    for (i32 y = 0; y < h; y++) {
        float dy = (float)y - cy;
        float hdy = (float)y - hcy;
        float dy2 = dy * dy;
        float hdy2 = hdy * hdy;
        u32 *row = dst + (usize)y * g_fb_w;
        for (i32 x = 0; x < w; x++) {
            float dx = (float)x - cx;
            float hdx = (float)x - hcx;
            float t = clamp01((dx * dx + dy2) * inv_max);
            float inv = 1.0f - t;
            float g1 = inv * inv;
            float h1 = clamp01(1.0f - (hdx * hdx + hdy2) * inv_halo);
            float halo = h1 * h1 * h1 * (0.28f + 0.72f * bloom);

            float r = 7.0f + g1 * 18.0f + halo * 94.0f;
            float g = 11.0f + g1 * 26.0f + halo * 112.0f;
            float b = 10.0f + g1 * 18.0f + halo * 52.0f;

            u32 hsh = ((u32)x * 73856093U) ^ ((u32)y * 19349663U);
            i32 gr = (i32)((hsh >> 8) & 3U) - 1;
            i32 ri = (i32)r + gr; if (ri < 0) ri = 0; if (ri > 255) ri = 255;
            i32 gi = (i32)g + gr; if (gi < 0) gi = 0; if (gi > 255) gi = 255;
            i32 bi = (i32)b + gr; if (bi < 0) bi = 0; if (bi > 255) bi = 255;
            row[x] = 0xFF000000U | ((u32)ri << 16) | ((u32)gi << 8) | (u32)bi;
        }
    }
}

static void draw_capsule_aa(float x0, float y0, float x1, float y1, float r0, float r1,
                            u32 sr_l, u32 sg_l, u32 sb_l, u32 sr_d, u32 sg_d, u32 sb_d,
                            bool bark_grain) {
    float dx = x1 - x0, dy = y1 - y0;
    float len = sp_sqrt(dx * dx + dy * dy);
    if (len < 0.1f) len = 0.1f;
    float maxr = r0 > r1 ? r0 : r1;
    i32 bx0 = (i32)((x0 < x1 ? x0 : x1) - maxr) - 2;
    i32 bx1 = (i32)((x0 > x1 ? x0 : x1) + maxr) + 2;
    i32 by0 = (i32)((y0 < y1 ? y0 : y1) - maxr) - 2;
    i32 by1 = (i32)((y0 > y1 ? y0 : y1) + maxr) + 2;
    if (bx0 < 0) bx0 = 0;
    if (by0 < 0) by0 = 0;
    if (bx1 >= (i32)g_fb_w) bx1 = (i32)g_fb_w - 1;
    if (by1 >= (i32)g_fb_h) by1 = (i32)g_fb_h - 1;

    float inv_l2 = 1.0f / (len * len);
    float nx = -dy / len, ny = dx / len;
    if (nx * -0.7f + ny * -0.7f < 0.0f) { nx = -nx; ny = -ny; }

    for (i32 py = by0; py <= by1; py++) {
        u32 *row = g_backbuf + (usize)py * g_fb_w;
        float fy = (float)py + 0.5f;
        for (i32 px = bx0; px <= bx1; px++) {
            float vx = (float)px + 0.5f - x0;
            float vy = fy - y0;
            float t = clamp01((vx * dx + vy * dy) * inv_l2);
            float cx = t * dx - vx;
            float cy = t * dy - vy;
            float dist = sp_sqrt(cx * cx + cy * cy);
            float r = r0 + (r1 - r0) * t;
            float cov = clamp01(0.65f - (dist - r));
            if (cov <= 0.0f) continue;

            float side = (-cx * nx - cy * ny) / (r > 0.5f ? r : 0.5f);
            float shade = clamp01(side * 0.52f + 0.52f);
            if (bark_grain) {
                /* Sculpted twisted Mediterranean bark ridges carved along trunk */
                float ridge = sp_sin(side * 9.5f + fy * 0.065f) * 0.16f +
                              sp_sin(side * 19.0f - fy * 0.04f) * 0.07f;
                shade = clamp01(shade + ridge);
            }
            u32 cr = (u32)((float)sr_d + ((float)sr_l - (float)sr_d) * shade);
            u32 cg = (u32)((float)sg_d + ((float)sg_l - (float)sg_d) * shade);
            u32 cb = (u32)((float)sb_d + ((float)sb_l - (float)sb_d) * shade);
            row[px] = blend_px_raw(row[px], cr, cg, cb, (u32)(cov * 255.0f));
        }
    }
}

static void draw_leaf_aa(const Leaf *lf, float scale) {
    if (scale <= 0.04f) return;
    float len = lf->len * scale;
    float wid = lf->wid * scale;
    float ca = sp_cos(lf->angle);
    float sa = sp_sin(lf->angle);
    float bound = len + wid + 2.0f;

    i32 x0 = (i32)(lf->x - bound);
    i32 x1 = (i32)(lf->x + bound);
    i32 y0 = (i32)(lf->y - bound);
    i32 y1 = (i32)(lf->y + bound);
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 >= (i32)g_fb_w) x1 = (i32)g_fb_w - 1;
    if (y1 >= (i32)g_fb_h) y1 = (i32)g_fb_h - 1;

    static const u32 k_lr[3] = { 54, 114, 172 };
    static const u32 k_lg[3] = { 80, 148, 202 };
    static const u32 k_lb[3] = { 48,  88, 102 };
    u32 base_r = k_lr[lf->layer];
    u32 base_g = k_lg[lf->layer];
    u32 base_b = k_lb[lf->layer];
    float inv_l = 1.0f / (len > 0.5f ? len : 0.5f);
    float inv_w = 1.0f / (wid > 0.5f ? wid : 0.5f);

    for (i32 py = y0; py <= y1; py++) {
        u32 *row = g_backbuf + (usize)py * g_fb_w;
        float dy = (float)py + 0.5f - lf->y;
        for (i32 px = x0; px <= x1; px++) {
            float dx = (float)px + 0.5f - lf->x;
            float u = (dx * ca + dy * sa) * inv_l;
            float v = (-dx * sa + dy * ca) * inv_w;
            float au = u < 0.0f ? -u : u;
            if (au > 1.05f) continue;
            float profile = 1.0f - au * au;
            if (profile < 0.0f) profile = 0.0f;
            float av = v < 0.0f ? -v : v;
            float d = av - profile;
            float cov = clamp01(0.35f - d * wid * 0.85f);
            if (cov <= 0.0f) continue;

            float rib = clamp01(1.0f - av * 5.0f) * 26.0f;
            float tip_glow = clamp01(u * 0.5f + 0.5f) * 18.0f;
            u32 r = base_r + (u32)(rib + tip_glow); if (r > 255) r = 255;
            u32 g = base_g + (u32)(rib + tip_glow); if (g > 255) g = 255;
            u32 b = base_b + (u32)(rib * 0.8f + tip_glow * 0.5f); if (b > 255) b = 255;
            row[px] = blend_px_raw(row[px], r, g, b, (u32)(cov * 240.0f));
        }
    }
}

static void draw_fruit_aa(const OliveFruit *fr, float scale) {
    float rad = fr->r * scale;
    if (rad < 0.4f) return;
    u32 col = fr->dark ? RGB(52, 42, 68) : RGB(126, 158, 72);
    gfx_fill_circle((i32)fr->x, (i32)fr->y, (i32)(rad + 0.5f), col);
    if (rad >= 2.0f) {
        gfx_fill_circle((i32)(fr->x - rad * 0.35f), (i32)(fr->y - rad * 0.35f),
                        (i32)(rad * 0.32f + 0.5f), ARGB(130, 240, 248, 226));
    }
}

static void render_scene(const u32 *bg_cache, float p, float time_s, float ui_alpha) {
    g_memcpy(g_backbuf, bg_cache, (usize)g_fb_w * (usize)g_fb_h * 4);

    float cx = (float)g_fb_w * 0.5f;
    float gy = (float)g_fb_h * 0.5f + ((g_fb_h >= 1000) ? 132.0f : 102.0f);

    /* Seamless elliptical mossy ground shadow beneath roots (no harsh seam!) */
    i32 rx = 180, ry = 18;
    for (i32 dy = -ry; dy <= ry; dy++) {
        i32 py = (i32)gy + 10 + dy;
        if (py < 0 || py >= (i32)g_fb_h) continue;
        float ny = (float)dy / (float)ry;
        float ny2 = ny * ny;
        u32 *row = g_backbuf + (usize)py * g_fb_w;
        for (i32 dx = -rx; dx <= rx; dx++) {
            float nx = (float)dx / (float)rx;
            float d2 = nx * nx + ny2;
            if (d2 >= 1.0f) continue;
            float fall = (1.0f - d2) * (1.0f - d2);
            u32 a = (u32)(fall * 130.0f);
            if (a) {
                i32 px = (i32)cx + dx;
                if (px >= 0 && px < (i32)g_fb_w) {
                    row[px] = blend_px_raw(row[px], 34, 42, 30, a);
                }
            }
        }
    }

    /* Grow branches progressively along cubic Beziers */
    for (int i = 0; i < s_nbr; i++) {
        const Branch *b = &s_br[i];
        if (p <= b->t_start) continue;
        float bp = ease_out_cubic((p - b->t_start) / (b->t_end - b->t_start));
        int segs = (b->tier == 0) ? 18 : (b->tier == 1 ? 12 : 7);
        float prev_x, prev_y;
        bez_eval(b, 0.0f, &prev_x, &prev_y);
        u32 rl = b->tier == 0 ? 124 : 114;
        u32 gl = b->tier == 0 ? 104 :  96;
        u32 bl = b->tier == 0 ?  76 :  70;
        u32 rd = b->tier == 0 ?  52 :  50;
        u32 gd = b->tier == 0 ?  42 :  40;
        u32 bd = b->tier == 0 ?  30 :  28;
        for (int s = 1; s <= segs; s++) {
            float t1 = bp * ((float)s / (float)segs);
            float t0 = bp * ((float)(s - 1) / (float)segs);
            float nx, ny;
            bez_eval(b, t1, &nx, &ny);
            float r0, r1;
            if (b->tier == 0) {
                /* Natural exponential flare at base tapering to sinuous trunk waist */
                float u0 = 1.0f - t0, u1 = 1.0f - t1;
                r0 = b->r1 + (b->r0 - b->r1) * (u0 * u0 * 0.72f + u0 * 0.28f);
                r1 = b->r1 + (b->r0 - b->r1) * (u1 * u1 * 0.72f + u1 * 0.28f);
            } else {
                r0 = b->r0 + (b->r1 - b->r0) * t0;
                r1 = b->r0 + (b->r1 - b->r0) * t1;
            }
            draw_capsule_aa(prev_x, prev_y, nx, ny, r0, r1, rl, gl, bl, rd, gd, bd, b->tier == 0);
            prev_x = nx;
            prev_y = ny;
        }
    }

    /* Soft mossy foreground earth mound grounding the root base cleanly */
    i32 mrx = 112, mry = 12;
    for (i32 dy = -mry; dy <= mry; dy++) {
        i32 py = (i32)gy + 11 + dy;
        if (py < 0 || py >= (i32)g_fb_h) continue;
        float ny = (float)dy / (float)mry;
        float ny2 = ny * ny;
        u32 *row = g_backbuf + (usize)py * g_fb_w;
        for (i32 dx = -mrx; dx <= mrx; dx++) {
            float nx = (float)dx / (float)mrx;
            float d2 = nx * nx + ny2;
            if (d2 >= 1.0f) continue;
            float fall = (1.0f - d2) * (1.0f - d2);
            u32 a = (u32)(fall * 215.0f);
            if (a) {
                i32 px = (i32)cx + dx;
                if (px >= 0 && px < (i32)g_fb_w) {
                    row[px] = blend_px_raw(row[px], 16, 22, 16, a);
                }
            }
        }
    }

    /* Unfurl layered olive leaves with springy overshoot */
    for (int i = 0; i < s_nlf; i++) {
        const Leaf *lf = &s_lf[i];
        if (p <= lf->t_start) continue;
        float lp = ease_out_back((p - lf->t_start) / 0.20f);
        draw_leaf_aa(lf, lp);
    }

    /* Ripening glossy olives */
    for (int i = 0; i < s_nfr; i++) {
        const OliveFruit *fr = &s_fr[i];
        if (p <= fr->t_start) continue;
        float fp = ease_out_back((p - fr->t_start) / 0.18f);
        draw_fruit_aa(fr, fp);
    }

    /* Drifting warm firefly / sunlit pollen bokeh */
    float mote_alpha = clamp01((p - 0.18f) * 2.0f) * ui_alpha;
    if (mote_alpha > 0.02f) {
        for (int i = 0; i < MAX_MOTES; i++) {
            const Mote *m = &s_motes[i];
            float mx = m->x + m->vx * time_s + sp_sin(time_s * 1.4f + m->phase) * 8.0f;
            float my = m->y + m->vy * time_s;
            float pulse = 0.55f + 0.45f * sp_sin(time_s * 3.1f + m->phase);
            u32 ga = (u32)(pulse * mote_alpha * 110.0f);
            u32 ca = (u32)(pulse * mote_alpha * 220.0f);
            if (ga > 0) gfx_fill_circle((i32)mx, (i32)my, (i32)(m->r * 2.4f), ARGB(ga, 212, 232, 128));
            if (ca > 0) gfx_fill_circle((i32)mx, (i32)my, (i32)(m->r * 0.9f), ARGB(ca, 248, 252, 200));
        }
    }

    u32 ta = (u32)(clamp01((p - 0.10f) * 2.2f) * ui_alpha * 255.0f);
    if (ta > 8) {
        const char *title = "Olive OS";
        i32 tw = gfx_text_w(&g_font_ui28, title);
        gfx_draw_text(&g_font_ui28, ((i32)g_fb_w - tw) / 2, (i32)gy + 34,
                      title, ARGB(ta, 238, 244, 230));
        const char *sub = "Capability-Isolated Microkernel";
        i32 sw = gfx_text_w(&g_font_ui12, sub);
        gfx_draw_text(&g_font_ui12, ((i32)g_fb_w - sw) / 2, (i32)gy + 70,
                      sub, ARGB((ta * 155U) / 255U, 174, 192, 162));
    }

    i32 bw = 220, bh = 3;
    i32 bx = ((i32)g_fb_w - bw) / 2;
    i32 by = (i32)gy + 96;
    u32 ba = (u32)(ui_alpha * 255.0f);
    if (ba > 8) {
        gfx_fill_rrect(bx, by, bw, bh, 2, ARGB((ba * 90U) / 255U, 60, 74, 58));
        i32 fw = (bw * (i32)(50.0f + clamp01(p) * 50.0f)) / 100;
        if (fw > 2) gfx_fill_rrect(bx, by, fw, bh, 2, ARGB(ba, 168, 212, 96));
    }
}

void bootsplash_play(bool fast_fade) {
    if (!g_backbuf || !g_wallpaper || g_fb_w < 640 || g_fb_h < 480) return;
    build_tree_geometry();

    u_print("[DESKTOP] Boot splash start\n");
    Rect full = { 0, 0, (i32)g_fb_w, (i32)g_fb_h };
    usize total_px = (usize)g_fb_w * (usize)g_fb_h;

    u32 *bg_cache = g_wp_prev;
    if (!bg_cache) return;
    render_backdrop(bg_cache, 1.0f);

    const u64 grow_ns = 1550000000ULL;
    const u64 hold_ns = 260000000ULL;
    const u64 fade_ns = fast_fade ? 220000000ULL : 380000000ULL;
    u64 t0 = sys_get_time_ns();
    bool logged_bloom = false;

    for (;;) {
        u64 elapsed = sys_get_time_ns() - t0;
        if (elapsed >= grow_ns + hold_ns) break;
        float p = clamp01((float)elapsed / (float)grow_ns);
        float time_s = (float)elapsed / 1000000000.0f;
        render_scene(bg_cache, p, time_s, 1.0f);
        gfx_present(full);
        if (!logged_bloom && elapsed >= grow_ns) {
            logged_bloom = true;
            u_print("[DESKTOP] Boot splash bloom\n");
        }
        sys_sleep_ms(12);
    }

    if (!logged_bloom) u_print("[DESKTOP] Boot splash bloom\n");

    g_memcpy(bg_cache, g_backbuf, total_px * 4);
    u64 f0 = sys_get_time_ns();
    for (;;) {
        u64 elapsed = sys_get_time_ns() - f0;
        if (elapsed >= fade_ns) break;
        float f = ease_out_cubic((float)elapsed / (float)fade_ns);
        u32 t256 = (u32)(f * 256.0f);
        gfx_blend_wallpapers(g_backbuf, bg_cache, g_wallpaper, t256, total_px);
        gfx_present(full);
        sys_sleep_ms(10);
    }
    gfx_blit_wallpaper(full);
    gfx_present(full);
}
