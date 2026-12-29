#include "gui.h"
#include "../olive.h"

/* Ring 3 Growing Olive Tree Boot Splash & Replayable Botanical Finale.
 *
 * GPU- & SMP-Accelerated Rendering Pipeline:
 *   - Hardware double-buffered GGTT page flip + VBlank pacing on Intel Xe-LP
 *     (falls back cleanly to VBlank wait or adaptive 60 Hz pacing on UEFI GOP)
 *   - Optional Gen12 BCS0 hardware back-buffer clear when available
 *   - Up to 4-core SMP parallel band dispatch (16-byte aligned worker stacks
 *     inside a temporary VMO torn down cleanly on exit; zero leaks)
 *   - Dynamic quarter-resolution volumetric lighting & 7 drifting golden
 *     god-rays bilinearly upsampled and additively composited every frame
 *   - Sculptural single-trunk gnarled Mediterranean olive tree with twisted
 *     bark ridges, golden halo rim-lighting, sap growing-tip embers, 480
 *     swaying silver-sage leaves with breeze glint, 26 glossy olives, 28
 *     pale-cream 4-petal olive blossoms, 18 swaying grass blades, 38 soft
 *     Gaussian bokeh pollen orbs, and 12 tumbling drifting petals
 *   - Rising cinematic typography, animated shimmer progress pill (pixel-
 *     aligned with Stage-1 kernel splash), ASCII hardware acceleration badge,
 *     and parallel SSE2-vectorized bloom-lifted crossfade into the desktop. */

#define SPLASH_MAX_WORKERS 3
#define SPLASH_STACK_BYTES 32768U
#define LM_MAX_W           960
#define LM_MAX_H           540

#define MAX_BRANCHES 32
#define MAX_LEAVES   480
#define MAX_FRUITS   28
#define MAX_BLOSSOMS 30
#define MAX_MOTES    38
#define MAX_PETALS   12
#define MAX_GRASS    18
#define NUM_RAYS     7

enum {
    SPLASH_TASK_BASE_BG      = 0,
    SPLASH_TASK_LIGHTMAP     = 1,
    SPLASH_TASK_COMPOSITE_BG = 2,
    SPLASH_TASK_CROSSFADE    = 3,
};

typedef struct {
    u8  worker_stacks[SPLASH_MAX_WORKERS][SPLASH_STACK_BYTES] __attribute__((aligned(16)));
    u32 lightmap[LM_MAX_W * LM_MAX_H];
} SplashWs;

_Static_assert((__builtin_offsetof(SplashWs, worker_stacks) % 16) == 0,
               "worker_stacks must be 16-byte aligned");
_Static_assert((SPLASH_STACK_BYTES % 16) == 0,
               "SPLASH_STACK_BYTES must be 16-byte aligned");

typedef struct {
    bool active;
    u32  thr_cap;
    u32  start_ntf;
    u32  done_ntf;
    i32  y0;
    i32  y1;
} SplashWorker;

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
    float phase;
    float sway_amp;
    u8    layer; /* 0=deep shadow, 1=silver sage, 2=sunlit crown */
} Leaf;

typedef struct {
    float x, y, r;
    float t_start;
    float phase;
    bool  dark;
} OliveFruit;

typedef struct {
    float x, y, sz;
    float rot;
    float t_start;
    float phase;
} Blossom;

typedef struct {
    float x, y, vx, vy, r, phase;
    float depth; /* 0.35 = far soft bokeh, 1.0 = crisp foreground spark */
} Mote;

typedef struct {
    float x, y, vx, vy, sz, rot, vrot, phase;
    bool  cream;
} Petal;

typedef struct {
    float x, h, lean, phase;
} GrassBlade;

/* Tree geometry cache (rebuilt if resolution changes) */
static Branch     s_br[MAX_BRANCHES];
static int        s_nbr = 0;
static Leaf       s_lf[MAX_LEAVES];
static int        s_nlf = 0;
static OliveFruit s_fr[MAX_FRUITS];
static int        s_nfr = 0;
static Blossom    s_bl[MAX_BLOSSOMS];
static int        s_nbl = 0;
static Mote       s_motes[MAX_MOTES];
static Petal      s_petals[MAX_PETALS];
static GrassBlade s_grass[MAX_GRASS];
static u32        s_rng = 0x7A41C0DEu;
static bool       s_built = false;
static u32        s_built_w = 0;
static u32        s_built_h = 0;
static float      s_cx = 0.0f;
static float      s_gy = 0.0f;
static float      s_sc = 1.0f;

/* Active parallel playback state (read-only by workers during each dispatch) */
static SplashWs     *s_ws = NULL;
static SplashWorker  s_workers[SPLASH_MAX_WORKERS];
static u32           s_worker_cnt = 0;
static volatile u32  s_w_stop = 0;
static volatile u32  s_w_task = SPLASH_TASK_BASE_BG;

static i32   s_lm_w = 0;
static i32   s_lm_h = 0;
static u32  *s_bg_base = NULL;
static float s_frame_bloom = 0.0f;
static float s_frame_time = 0.0f;
static float s_sun_x = 0.0f;
static float s_sun_y = 0.0f;
static float s_halo_x = 0.0f;
static float s_halo_y = 0.0f;
static float s_ray_dx[NUM_RAYS];
static float s_ray_dy[NUM_RAYS];
static float s_ray_str[NUM_RAYS];
static u32   s_xfade_t256 = 0;
static u32   s_xfade_lift = 0;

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

static inline float ease_in_out_cubic(float t) {
    t = clamp01(t);
    if (t < 0.5f) return 4.0f * t * t * t;
    float u = -2.0f * t + 2.0f;
    return 1.0f - (u * u * u) * 0.5f;
}

static inline float ease_out_back(float t) {
    t = clamp01(t);
    const float c1 = 1.48f;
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

static inline u32 sat_add_px(u32 dst, u32 ar, u32 ag, u32 ab) {
    u32 r = ((dst >> 16) & 0xFFU) + ar;
    u32 g = ((dst >> 8) & 0xFFU) + ag;
    u32 b = (dst & 0xFFU) + ab;
    if (r > 255U) r = 255U;
    if (g > 255U) g = 255U;
    if (b > 255U) b = 255U;
    return 0xFF000000U | (r << 16) | (g << 8) | b;
}

static inline void bez_eval(const Branch *b, float t, float *ox, float *oy) {
    float u = 1.0f - t;
    float u2 = u * u, t2 = t * t;
    *ox = u2 * u * b->x0 + 3.0f * u2 * t * b->x1 + 3.0f * u * t2 * b->x2 + t2 * t * b->x3;
    *oy = u2 * u * b->y0 + 3.0f * u2 * t * b->y1 + 3.0f * u * t2 * b->y2 + t2 * t * b->y3;
}

static inline float ridge_height(float x, float w, float gy, int layer) {
    float u = (x / (w > 1.0f ? w : 1.0f)) * 6.2831853f;
    if (layer == 0) {
        return gy - 26.0f * s_sc - (sp_sin(u + 0.59f) * 14.0f +
                                    sp_sin(u * 2.0f + 2.16f) * 7.0f +
                                    sp_sin(u * 3.0f + 0.34f) * 3.5f) * s_sc;
    }
    return gy - 6.0f * s_sc - (sp_sin(u + 3.63f) * 10.0f +
                               sp_sin(u * 2.0f + 0.74f) * 5.0f) * s_sc;
}

static void add_branch(float x0, float y0, float x1, float y1, float x2, float y2, float x3, float y3,
                       float r0, float r1, float ts, float te, u8 tier) {
    if (s_nbr >= MAX_BRANCHES) return;
    s_br[s_nbr++] = (Branch){ x0, y0, x1, y1, x2, y2, x3, y3, r0, r1, ts, te, tier };
}

static void add_foliage_cluster(float cx, float cy, float rx, float ry, int count, float t_base, bool top_crown) {
    for (int i = 0; i < count && s_nlf < MAX_LEAVES; i++) {
        float ang = rf(0.0f, 6.2831853f);
        float dist = sp_sqrt(rf(0.03f, 1.0f));
        float lx = cx + sp_cos(ang) * rx * dist;
        float ly = cy + sp_sin(ang) * ry * dist;
        float leaf_ang = ang + rf(-0.82f, 0.82f);
        float len = rf(9.2f, 16.8f) * s_sc;
        float wid = len * rf(0.24f, 0.34f);
        float sun = clamp01(((cy - ly) / (ry + 1.0f)) * 0.54f +
                            ((cx - lx) / (rx + 1.0f)) * 0.18f +
                            ((s_cx - lx) / (300.0f * s_sc)) * 0.12f +
                            (top_crown ? 0.50f : 0.42f));
        u8 layer = (sun > 0.68f) ? 2 : (sun > 0.36f ? 1 : 0);
        float ts = t_base + rf(0.0f, 0.26f) + (float)layer * 0.035f;
        float sway = (0.045f + dist * 0.055f) * (top_crown ? 1.15f : 0.9f);
        s_lf[s_nlf++] = (Leaf){ lx, ly, leaf_ang, len, wid, ts, rf(0.0f, 6.2831853f), sway, layer };
    }
    if (s_nfr < MAX_FRUITS && (xr() & 1U)) {
        for (int k = 0; k < 2 && s_nfr < MAX_FRUITS; k++) {
            float fx = cx + rf(-rx * 0.54f, rx * 0.54f);
            float fy = cy + rf(-ry * 0.12f, ry * 0.56f);
            s_fr[s_nfr++] = (OliveFruit){
                fx, fy, rf(3.0f, 4.3f) * s_sc, t_base + rf(0.18f, 0.34f),
                rf(0.0f, 6.2831853f), (xr() & 3U) != 0
            };
        }
    }
    if (top_crown && s_nbl < MAX_BLOSSOMS) {
        int bcnt = 2 + (int)(xr() & 1U);
        for (int k = 0; k < bcnt && s_nbl < MAX_BLOSSOMS; k++) {
            float bx = cx + rf(-rx * 0.68f, rx * 0.68f);
            float by = cy + rf(-ry * 0.62f, ry * 0.18f);
            s_bl[s_nbl++] = (Blossom){
                bx, by, rf(3.0f, 4.4f) * s_sc, rf(0.0f, 6.2831853f),
                rf(0.64f, 0.86f), rf(0.0f, 6.2831853f)
            };
        }
    }
}

static void build_tree_geometry(void) {
    if (s_built && s_built_w == g_fb_w && s_built_h == g_fb_h) return;
    s_built = true;
    s_built_w = g_fb_w;
    s_built_h = g_fb_h;
    s_rng = 0x7A41C0DEu;
    s_nbr = s_nlf = s_nfr = s_nbl = 0;

    float cx = (float)g_fb_w * 0.5f;
    float gy = (float)g_fb_h * 0.5f + ((g_fb_h >= 1000) ? 132.0f : 102.0f);
    float sc = (float)g_fb_h / 720.0f;
    if (sc < 0.85f) sc = 0.85f;
    if (sc > 1.55f) sc = 1.55f;
    s_cx = cx;
    s_gy = gy;
    s_sc = sc;

    /* Graceful flaring Mediterranean roots emerging seamlessly from trunk base */
    add_branch(cx - 2*sc, gy - 6*sc, cx - 22*sc, gy + 1*sc, cx - 48*sc, gy + 5*sc, cx - 80*sc, gy + 8*sc,  9.0f*sc, 1.4f*sc, 0.00f, 0.22f, 1);
    add_branch(cx + 3*sc, gy - 6*sc, cx + 26*sc, gy + 1*sc, cx + 54*sc, gy + 5*sc, cx + 84*sc, gy + 8*sc,  9.4f*sc, 1.4f*sc, 0.00f, 0.23f, 1);
    add_branch(cx - 1*sc, gy - 5*sc, cx - 12*sc, gy + 5*sc, cx - 26*sc, gy + 8*sc, cx - 40*sc, gy + 10*sc, 5.4f*sc, 1.2f*sc, 0.03f, 0.21f, 1);
    add_branch(cx + 3*sc, gy - 5*sc, cx + 15*sc, gy + 5*sc, cx + 30*sc, gy + 8*sc, cx + 46*sc, gy + 10*sc, 5.6f*sc, 1.2f*sc, 0.03f, 0.22f, 1);

    /* Sculptural ancient gnarled olive trunk (exponential taper + S-curve) */
    add_branch(cx, gy - 2*sc, cx - 20*sc, gy - 44*sc, cx + 18*sc, gy - 86*sc, cx + 2*sc, gy - 128*sc, 19.5f*sc, 9.6f*sc, 0.00f, 0.34f, 0);

    /* Asymmetrical wide Mediterranean boughs rooted cleanly inside the crown fork */
    add_branch(cx - 1*sc, gy - 116*sc, cx - 32*sc, gy - 134*sc, cx - 84*sc, gy - 138*sc, cx - 144*sc, gy - 160*sc, 7.8f*sc, 2.3f*sc, 0.20f, 0.52f, 1);
    add_branch(cx - 1*sc, gy - 118*sc, cx - 18*sc, gy - 160*sc, cx - 50*sc, gy - 190*sc, cx - 80*sc,  gy - 222*sc, 7.0f*sc, 2.1f*sc, 0.23f, 0.54f, 1);
    add_branch(cx + 1*sc, gy - 118*sc, cx + 12*sc, gy - 164*sc, cx + 34*sc, gy - 196*sc, cx + 64*sc,  gy - 228*sc, 7.2f*sc, 2.1f*sc, 0.24f, 0.55f, 1);
    add_branch(cx + 1*sc, gy - 114*sc, cx + 42*sc, gy - 128*sc, cx + 98*sc, gy - 136*sc, cx + 154*sc, gy - 156*sc, 7.8f*sc, 2.3f*sc, 0.21f, 0.53f, 1);

    /* Secondary sculptural twigs fanning into airy canopy clouds */
    add_branch(cx - 72*sc,  gy - 136*sc, cx - 108*sc, gy - 124*sc, cx - 136*sc, gy - 116*sc, cx - 166*sc, gy - 112*sc, 3.2f*sc, 1.0f*sc, 0.36f, 0.60f, 2);
    add_branch(cx - 104*sc, gy - 144*sc, cx - 128*sc, gy - 172*sc, cx - 144*sc, gy - 188*sc, cx - 154*sc, gy - 204*sc, 3.0f*sc, 0.9f*sc, 0.38f, 0.62f, 2);
    add_branch(cx - 46*sc,  gy - 178*sc, cx - 80*sc,  gy - 190*sc, cx - 104*sc, gy - 208*sc, cx - 120*sc, gy - 224*sc, 2.9f*sc, 0.9f*sc, 0.40f, 0.64f, 2);
    add_branch(cx - 32*sc,  gy - 172*sc, cx - 14*sc,  gy - 204*sc, cx - 12*sc,  gy - 232*sc, cx - 20*sc,  gy - 250*sc, 3.0f*sc, 0.9f*sc, 0.41f, 0.65f, 2);
    add_branch(cx + 24*sc,  gy - 176*sc, cx + 10*sc,  gy - 208*sc, cx + 12*sc,  gy - 238*sc, cx + 22*sc,  gy - 254*sc, 3.0f*sc, 0.9f*sc, 0.42f, 0.66f, 2);
    add_branch(cx + 42*sc,  gy - 182*sc, cx + 76*sc,  gy - 192*sc, cx + 104*sc, gy - 208*sc, cx + 124*sc, gy - 224*sc, 2.9f*sc, 0.9f*sc, 0.41f, 0.65f, 2);
    add_branch(cx + 80*sc,  gy - 134*sc, cx + 116*sc, gy - 122*sc, cx + 146*sc, gy - 114*sc, cx + 172*sc, gy - 108*sc, 3.2f*sc, 1.0f*sc, 0.37f, 0.61f, 2);
    add_branch(cx + 110*sc, gy - 142*sc, cx + 134*sc, gy - 168*sc, cx + 152*sc, gy - 186*sc, cx + 164*sc, gy - 200*sc, 3.0f*sc, 0.9f*sc, 0.39f, 0.63f, 2);
    add_branch(cx + 2*sc,   gy - 124*sc, cx - 4*sc,   gy - 166*sc, cx + 12*sc,  gy - 198*sc, cx + 2*sc,   gy - 236*sc, 4.0f*sc, 1.0f*sc, 0.30f, 0.58f, 2);

    /* 11 lush billowing olive canopy clouds (480 delicate lance-shaped leaves) */
    add_foliage_cluster(cx - 142*sc, gy - 150*sc, 64*sc, 34*sc, 46, 0.44f, false);
    add_foliage_cluster(cx - 160*sc, gy - 116*sc, 44*sc, 24*sc, 28, 0.46f, false);
    add_foliage_cluster(cx - 110*sc, gy - 202*sc, 56*sc, 30*sc, 42, 0.48f, true);
    add_foliage_cluster(cx - 56*sc,  gy - 224*sc, 60*sc, 33*sc, 46, 0.50f, true);
    add_foliage_cluster(cx - 2*sc,   gy - 244*sc, 68*sc, 36*sc, 54, 0.51f, true);
    add_foliage_cluster(cx + 56*sc,  gy - 224*sc, 60*sc, 33*sc, 46, 0.50f, true);
    add_foliage_cluster(cx + 114*sc, gy - 202*sc, 56*sc, 30*sc, 42, 0.48f, true);
    add_foliage_cluster(cx + 146*sc, gy - 150*sc, 64*sc, 34*sc, 46, 0.44f, false);
    add_foliage_cluster(cx + 164*sc, gy - 116*sc, 44*sc, 24*sc, 28, 0.46f, false);
    add_foliage_cluster(cx + 2*sc,   gy - 178*sc, 82*sc, 36*sc, 52, 0.42f, false);
    add_foliage_cluster(cx - 6*sc,   gy - 208*sc, 68*sc, 30*sc, 50, 0.47f, true);

    /* Painter's sort: back shadow -> mid sage -> sunlit golden crown */
    for (int i = 0; i < s_nlf; i++) {
        for (int j = i + 1; j < s_nlf; j++) {
            if (s_lf[j].layer < s_lf[i].layer) {
                Leaf tmp = s_lf[i]; s_lf[i] = s_lf[j]; s_lf[j] = tmp;
            }
        }
    }

    /* Depth-layered golden pollen & firefly bokeh orbs */
    for (int i = 0; i < MAX_MOTES; i++) {
        float depth = (i < 16) ? rf(0.32f, 0.58f) : rf(0.66f, 1.0f);
        s_motes[i] = (Mote){
            .x = cx + rf(-340.0f, 340.0f) * sc,
            .y = gy + rf(-300.0f, 8.0f) * sc,
            .vx = rf(-11.0f, 11.0f) * sc,
            .vy = rf(-20.0f, -6.0f) * sc * (0.55f + 0.45f * depth),
            .r = (depth < 0.6f ? rf(4.2f, 9.0f) : rf(1.8f, 3.8f)) * sc,
            .phase = rf(0.0f, 6.2831853f),
            .depth = depth,
        };
    }

    /* Delicate tumbling drifting petals / leaves riding the breeze */
    for (int i = 0; i < MAX_PETALS; i++) {
        s_petals[i] = (Petal){
            .x = cx + rf(-220.0f, 180.0f) * sc,
            .y = gy + rf(-255.0f, -95.0f) * sc,
            .vx = rf(14.0f, 34.0f) * sc,
            .vy = rf(12.0f, 26.0f) * sc,
            .sz = rf(2.8f, 4.8f) * sc,
            .rot = rf(0.0f, 6.2831853f),
            .vrot = rf(-2.4f, 2.4f),
            .phase = rf(0.0f, 6.2831853f),
            .cream = (i & 1) == 0,
        };
    }

    /* Subtle Mediterranean herb/grass blades tucked around the roots */
    for (int i = 0; i < MAX_GRASS; i++) {
        float gx = cx + ((i < 9) ? rf(-96.0f, -22.0f) : rf(22.0f, 98.0f)) * sc;
        s_grass[i] = (GrassBlade){
            .x = gx,
            .h = rf(9.0f, 19.0f) * sc,
            .lean = rf(-5.0f, 5.0f) * sc,
            .phase = rf(0.0f, 6.2831853f),
        };
    }
}

/* ---------------- SMP Parallel Band Tasks ---------------- */

static void task_base_backdrop_band(i32 y0, i32 y1) {
    i32 w = (i32)g_fb_w;
    i32 h = (i32)g_fb_h;
    float fw = (float)w;
    float cx = fw * 0.5f;
    float cy = (float)h * 0.5f - 10.0f;
    float max_r2 = cx * cx + cy * cy;
    float inv_max = 1.0f / (max_r2 > 1.0f ? max_r2 : 1.0f);
    float hcx = cx;
    float hcy = cy - 76.0f;
    float halo_r = ((h >= 1000) ? 400.0f : 300.0f);
    float inv_halo = 1.0f / (halo_r * halo_r);

    for (i32 y = y0; y < y1; y++) {
        float dy = (float)y - cy;
        float hdy = (float)y - hcy;
        float dy2 = dy * dy;
        float hdy2 = hdy * hdy;
        u32 *row = s_bg_base + (usize)y * (usize)w;
        for (i32 x = 0; x < w; x++) {
            float dx = (float)x - cx;
            float hdx = (float)x - hcx;
            float t = clamp01((dx * dx + dy2) * inv_max);
            float inv = 1.0f - t;
            float g1 = inv * inv;

            float h1 = clamp01(1.0f - (hdx * hdx + hdy2) * inv_halo);
            float halo = h1 * h1 * h1;

            float r = 6.0f  + g1 * 13.0f + halo * 26.0f;
            float g = 11.0f + g1 * 20.0f + halo * 34.0f;
            float b = 10.0f + g1 * 15.0f + halo * 16.0f;

            /* Layered Mediterranean rolling hillside silhouettes */
            float far_y = ridge_height((float)x, fw, s_gy, 0);
            float near_y = ridge_height((float)x, fw, s_gy, 1);
            if ((float)y >= far_y && (float)y < near_y) {
                float depth = (float)y - far_y;
                if (depth < 12.0f * s_sc) {
                    float mist = (1.0f - depth / (12.0f * s_sc));
                    mist *= mist;
                    r += mist * 16.0f;
                    g += mist * 22.0f;
                    b += mist * 14.0f;
                } else {
                    r = r * 0.72f + 3.0f;
                    g = g * 0.72f + 5.0f;
                    b = b * 0.72f + 4.0f;
                }
            } else if ((float)y >= near_y) {
                float drop = clamp01(((float)y - near_y) / (210.0f * s_sc));
                r = 10.0f - drop * 4.5f;
                g = 15.0f - drop * 6.5f;
                b = 11.0f - drop * 4.5f;
            }

            /* Fine 4x4 ordered Bayer dithering to eliminate velvet gradient banding */
            static const i8 k_bayer4[16] = {
                -7,  1, -5,  3,
                 5, -3,  7, -1,
                -4,  4, -6,  2,
                 8,  0,  6, -2
            };
            float dither = (float)k_bayer4[((y & 3) << 2) | (x & 3)] * 0.085f + 0.5f;
            i32 ri = (i32)(r + dither); if (ri < 0) ri = 0; if (ri > 255) ri = 255;
            i32 gi = (i32)(g + dither); if (gi < 0) gi = 0; if (gi > 255) gi = 255;
            i32 bi = (i32)(b + dither); if (bi < 0) bi = 0; if (bi > 255) bi = 255;
            row[x] = 0xFF000000U | ((u32)ri << 16) | ((u32)gi << 8) | (u32)bi;
        }
    }
}

static void stamp_twilight_stars(void) {
    if (!s_bg_base) return;
    u32 rng = 0x51A7F00Du;
    i32 w = (i32)g_fb_w;
    i32 max_y = (i32)(s_gy - 96.0f * s_sc);
    if (max_y < 40) max_y = 40;
    for (int i = 0; i < 82; i++) {
        rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5;
        i32 sx = (i32)(rng % (u32)w);
        rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5;
        i32 sy = (i32)(rng % (u32)max_y);
        float horizon_fade = clamp01((float)(max_y - sy) / (90.0f * s_sc));
        u32 a = (u32)((62.0f + (float)(rng & 63U)) * horizon_fade);
        if (a < 10) continue;
        u32 *p = &s_bg_base[(usize)sy * (usize)w + sx];
        *p = blend_px_raw(*p, 212, 228, 206, a);
        if ((i & 7) == 0 && sx > 0 && sx + 1 < w && sy > 0 && sy + 1 < max_y) {
            u32 ga = a / 3U;
            s_bg_base[(usize)sy * (usize)w + sx - 1] = blend_px_raw(s_bg_base[(usize)sy * (usize)w + sx - 1], 200, 222, 194, ga);
            s_bg_base[(usize)sy * (usize)w + sx + 1] = blend_px_raw(s_bg_base[(usize)sy * (usize)w + sx + 1], 200, 222, 194, ga);
            s_bg_base[(usize)(sy - 1) * (usize)w + sx] = blend_px_raw(s_bg_base[(usize)(sy - 1) * (usize)w + sx], 200, 222, 194, ga);
            s_bg_base[(usize)(sy + 1) * (usize)w + sx] = blend_px_raw(s_bg_base[(usize)(sy + 1) * (usize)w + sx], 200, 222, 194, ga);
        }
    }
}

static void task_lightmap_band(i32 ly0, i32 ly1) {
    if (!s_ws) return;
    i32 lw = s_lm_w, lh = s_lm_h;
    float fw = (float)g_fb_w;
    float fh = (float)g_fb_h;
    float sx_step = (lw > 1) ? (fw - 1.0f) / (float)(lw - 1) : 1.0f;
    float sy_step = (lh > 1) ? (fh - 1.0f) / (float)(lh - 1) : 1.0f;

    float bloom = s_frame_bloom;
    float breathe = 1.0f + 0.055f * sp_sin(s_frame_time * 2.15f);
    float halo_pow = (0.16f + 0.84f * bloom) * breathe;
    float halo_r2 = (335.0f * s_sc) * (335.0f * s_sc);
    float inv_halo_r2 = 1.0f / halo_r2;

    float sun_max_d = 690.0f * s_sc;
    float inv_sun_d = 1.0f / sun_max_d;
    float ray_env = (0.14f + 0.86f * bloom) * breathe;

    float text_fade_y0 = s_gy + 10.0f * s_sc;
    float text_fade_span = 115.0f * s_sc;
    float inv_text_span = 1.0f / text_fade_span;

    float mist_cy = s_gy - 14.0f * s_sc;
    float inv_mist_ry = 1.0f / (62.0f * s_sc);
    float inv_mist_rx = 1.0f / (420.0f * s_sc);

    float pool_cy = s_gy + 10.0f * s_sc;
    float inv_pool_ry = 1.0f / (28.0f * s_sc);
    float inv_pool_rx = 1.0f / (175.0f * s_sc);

    for (i32 ly = ly0; ly < ly1; ly++) {
        float y = (float)ly * sy_step;
        float hdy = y - s_halo_y;
        float hdy2 = hdy * hdy;
        float sdy = y - s_sun_y;
        float sdy2 = sdy * sdy;
        float mdy = (y - mist_cy) * inv_mist_ry;
        float mdy2 = mdy * mdy;
        float pdy = (y - pool_cy) * inv_pool_ry;
        float pdy2 = pdy * pdy;

        /* Softly attenuate god-rays behind the lower typography */
        float ray_y_fade = (y <= text_fade_y0) ? 1.0f : clamp01(1.0f - (y - text_fade_y0) * inv_text_span);
        ray_y_fade *= ray_y_fade;

        u32 *row = s_ws->lightmap + (usize)ly * (usize)lw;
        for (i32 lx = 0; lx < lw; lx++) {
            float x = (float)lx * sx_step;
            float hdx = x - s_halo_x;
            float hd = clamp01(1.0f - (hdx * hdx + hdy2) * inv_halo_r2);
            float halo = hd * hd * hd * halo_pow;

            float lr = halo * 58.0f;
            float lg = halo * 76.0f;
            float lb = halo * 34.0f;

            /* 7 animated volumetric golden dawn rays radiating behind the olive canopy */
            if (ray_y_fade > 0.01f && ray_env > 0.02f) {
                float sdx = x - s_sun_x;
                float d2 = sdx * sdx + sdy2;
                float d = sp_sqrt(d2);
                if (d > 10.0f && d < sun_max_d) {
                    float inv_d = 1.0f / d;
                    float ndx = sdx * inv_d;
                    float ndy = sdy * inv_d;
                    float rfall = clamp01(1.0f - d * inv_sun_d);
                    rfall = rfall * (0.48f + 0.52f * rfall) * ray_y_fade;
                    float near_soft = clamp01((d - 10.0f) / (68.0f * s_sc));
                    float ray_sum = 0.0f;
                    for (int k = 0; k < NUM_RAYS; k++) {
                        float dot = ndx * s_ray_dx[k] + ndy * s_ray_dy[k];
                        if (dot > 0.968f) {
                            float u = (dot - 0.968f) * 31.25f; /* / 0.032 */
                            ray_sum += (u * u) * s_ray_str[k];
                        }
                    }
                    if (ray_sum > 0.0f) {
                        float amt = ray_sum * rfall * near_soft * ray_env;
                        lr += amt * 52.0f;
                        lg += amt * 48.0f;
                        lb += amt * 20.0f;
                    }
                }
            }

            /* Warm golden dawn mist hugging the horizon ridge */
            if (mdy2 < 1.0f) {
                float mdx = (x - s_cx) * inv_mist_rx;
                float md = 1.0f - (mdx * mdx + mdy2);
                if (md > 0.0f) {
                    float mist = md * md * (0.12f + 0.55f * bloom);
                    lr += mist * 44.0f;
                    lg += mist * 52.0f;
                    lb += mist * 24.0f;
                }
            }

            /* Subtle warm glow pooling on the earth beneath the roots */
            if (pdy2 < 1.0f) {
                float pdx = (x - s_cx) * inv_pool_rx;
                float pd = 1.0f - (pdx * pdx + pdy2);
                if (pd > 0.0f) {
                    float pool = pd * pd * (0.10f + 0.45f * bloom);
                    lr += pool * 28.0f;
                    lg += pool * 34.0f;
                    lb += pool * 16.0f;
                }
            }

            u32 ir = (u32)lr; if (ir > 255U) ir = 255U;
            u32 ig = (u32)lg; if (ig > 255U) ig = 255U;
            u32 ib = (u32)lb; if (ib > 255U) ib = 255U;
            row[lx] = (ir << 16) | (ig << 8) | ib;
        }
    }
}

static void task_composite_bg_band(i32 y0, i32 y1) {
    if (!s_ws || !s_bg_base) return;
    i32 w = (i32)g_fb_w;
    i32 h = (i32)g_fb_h;
    i32 lw = s_lm_w, lh = s_lm_h;
    const u32 *lm = s_ws->lightmap;

    u32 x_step = (w > 1) ? (((u32)(lw - 1) << 8) / (u32)(w - 1)) : 0U;
    u32 y_step = (h > 1) ? (((u32)(lh - 1) << 8) / (u32)(h - 1)) : 0U;

    for (i32 y = y0; y < y1; y++) {
        u32 uy = (u32)y * y_step;
        i32 iy0 = (i32)(uy >> 8);
        u32 fy = uy & 255U;
        u32 ify = 256U - fy;
        i32 iy1 = (iy0 + 1 < lh) ? iy0 + 1 : iy0;
        const u32 *lr0 = lm + (usize)iy0 * (usize)lw;
        const u32 *lr1 = lm + (usize)iy1 * (usize)lw;

        const u32 *srow = s_bg_base + (usize)y * (usize)w;
        u32 *drow = g_backbuf + (usize)y * (usize)w;

        u32 ux = 0U;
        for (i32 x = 0; x < w; x++) {
            i32 ix0 = (i32)(ux >> 8);
            u32 fx = ux & 255U;
            u32 ifx = 256U - fx;
            i32 ix1 = (ix0 + 1 < lw) ? ix0 + 1 : ix0;
            ux += x_step;

            u32 p00 = lr0[ix0], p10 = lr0[ix1];
            u32 p01 = lr1[ix0], p11 = lr1[ix1];
            u32 w00 = ifx * ify;
            u32 w10 = fx  * ify;
            u32 w01 = ifx * fy;
            u32 w11 = fx  * fy;

            u32 lr = (((p00 >> 16) & 0xFFU) * w00 + ((p10 >> 16) & 0xFFU) * w10 +
                      ((p01 >> 16) & 0xFFU) * w01 + ((p11 >> 16) & 0xFFU) * w11) >> 16;
            u32 lg = (((p00 >> 8)  & 0xFFU) * w00 + ((p10 >> 8)  & 0xFFU) * w10 +
                      ((p01 >> 8)  & 0xFFU) * w01 + ((p11 >> 8)  & 0xFFU) * w11) >> 16;
            u32 lb = (( p00        & 0xFFU) * w00 + ( p10        & 0xFFU) * w10 +
                      ( p01        & 0xFFU) * w01 + ( p11        & 0xFFU) * w11) >> 16;

            drow[x] = sat_add_px(srow[x], lr, lg, lb);
        }
    }
}

static void task_crossfade_band(i32 y0, i32 y1) {
    usize w = (usize)g_fb_w;
    usize off = (usize)y0 * w;
    usize cnt = (usize)(y1 - y0) * w;
    gfx_blend_wallpapers(g_backbuf + off, s_bg_base + off, g_wallpaper + off, s_xfade_t256, cnt);
    if (s_xfade_lift > 0) {
        u32 lr = (s_xfade_lift * 16U) / 255U;
        u32 lg = (s_xfade_lift * 20U) / 255U;
        u32 lb = (s_xfade_lift * 10U) / 255U;
        u32 *p = g_backbuf + off;
        for (usize i = 0; i < cnt; i++) {
            p[i] = sat_add_px(p[i], lr, lg, lb);
        }
    }
}

static void run_worker_task(u32 task, i32 y0, i32 y1) {
    if (y1 <= y0) return;
    switch (task) {
    case SPLASH_TASK_BASE_BG:      task_base_backdrop_band(y0, y1); break;
    case SPLASH_TASK_LIGHTMAP:     task_lightmap_band(y0, y1);      break;
    case SPLASH_TASK_COMPOSITE_BG: task_composite_bg_band(y0, y1);  break;
    case SPLASH_TASK_CROSSFADE:    task_crossfade_band(y0, y1);     break;
    default: break;
    }
}

static void splash_worker_entry(u64 idx) {
    if (idx >= SPLASH_MAX_WORKERS) sys_exit(0);
    SplashWorker *w = &s_workers[idx];
    for (;;) {
        u64 bits = 0;
        if (sys_notify_wait(w->start_ntf, &bits) != OLIVE_OK) break;
        if (__atomic_load_n(&s_w_stop, __ATOMIC_ACQUIRE)) break;
        u32 task = __atomic_load_n(&s_w_task, __ATOMIC_ACQUIRE);
        run_worker_task(task, w->y0, w->y1);
        sys_notify_signal(w->done_ntf, 1ULL);
    }
    sys_exit(0);
}

static void dispatch_parallel(u32 task, i32 total_h) {
    if (total_h <= 0) return;
    u32 n_helpers = s_worker_cnt;
    if (n_helpers == 0 || total_h < 16) {
        run_worker_task(task, 0, total_h);
        return;
    }
    u32 n_threads = n_helpers + 1U;
    __atomic_store_n(&s_w_task, task, __ATOMIC_RELEASE);
    for (u32 i = 0; i < n_helpers; i++) {
        s_workers[i].y0 = (total_h * (i32)i) / (i32)n_threads;
        s_workers[i].y1 = (total_h * (i32)(i + 1U)) / (i32)n_threads;
    }
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    for (u32 i = 0; i < n_helpers; i++) {
        sys_notify_signal(s_workers[i].start_ntf, 1ULL);
    }
    i32 my_y0 = (total_h * (i32)n_helpers) / (i32)n_threads;
    run_worker_task(task, my_y0, total_h);
    for (u32 i = 0; i < n_helpers; i++) {
        u64 bits = 0;
        sys_notify_wait(s_workers[i].done_ntf, &bits);
    }
}

static u32 s_ws_vmo = 0;
static u64 s_ws_va  = 0;

static void splash_pool_start(void) {
    s_ws = NULL;
    s_ws_vmo = 0;
    s_ws_va = 0;
    s_worker_cnt = 0;
    __atomic_store_n(&s_w_stop, 0U, __ATOMIC_SEQ_CST);

    i64 vmo = sys_vmo_create(sizeof(SplashWs));
    if (vmo <= 0) return;
    u64 va = 0;
    if (sys_vmo_map((u32)vmo, 0, VMO_PROT_READ | VMO_PROT_WRITE, &va) != OLIVE_OK || va == 0) {
        sys_cap_close((u32)vmo);
        return;
    }
    s_ws_vmo = (u32)vmo;
    s_ws_va = va;
    s_ws = (SplashWs *)(usize)va;

    u32 want = SPLASH_MAX_WORKERS;
    if (g_sysinfo.cpu_count >= 2 && g_sysinfo.cpu_count - 1U < want) {
        want = g_sysinfo.cpu_count - 1U;
    }
    if (g_sysinfo.cpu_count < 2) want = 0;

    for (u32 i = 0; i < want; i++) {
        i64 sn = sys_notify_create();
        i64 dn = sys_notify_create();
        if (sn <= 0 || dn <= 0) {
            if (sn > 0) sys_cap_close((u32)sn);
            if (dn > 0) sys_cap_close((u32)dn);
            break;
        }
        s_workers[i].start_ntf = (u32)sn;
        s_workers[i].done_ntf = (u32)dn;
        u64 stack_top = (u64)(usize)(s_ws->worker_stacks[i] + SPLASH_STACK_BYTES);
        u32 tcap = 0;
        if (sys_thread_create(splash_worker_entry, stack_top, (u64)i, &tcap) != OLIVE_OK || tcap == 0) {
            sys_cap_close((u32)sn);
            sys_cap_close((u32)dn);
            s_workers[i].start_ntf = 0;
            s_workers[i].done_ntf = 0;
            break;
        }
        s_workers[i].thr_cap = tcap;
        s_workers[i].active = true;
        s_worker_cnt++;
    }
}

static void splash_pool_stop(void) {
    __atomic_store_n(&s_w_stop, 1U, __ATOMIC_SEQ_CST);
    for (u32 i = 0; i < SPLASH_MAX_WORKERS; i++) {
        if (s_workers[i].active && s_workers[i].start_ntf) {
            sys_notify_signal(s_workers[i].start_ntf, 1ULL);
        }
    }
    for (u32 i = 0; i < SPLASH_MAX_WORKERS; i++) {
        if (s_workers[i].active) {
            sys_thread_join(s_workers[i].thr_cap);
            sys_cap_close(s_workers[i].thr_cap);
            sys_cap_close(s_workers[i].start_ntf);
            sys_cap_close(s_workers[i].done_ntf);
            s_workers[i].active = false;
            s_workers[i].thr_cap = 0;
            s_workers[i].start_ntf = 0;
            s_workers[i].done_ntf = 0;
        }
    }
    s_worker_cnt = 0;
    if (s_ws_va) {
        sys_vmo_unmap(s_ws_va, sizeof(SplashWs));
        s_ws_va = 0;
    }
    if (s_ws_vmo) {
        sys_cap_close(s_ws_vmo);
        s_ws_vmo = 0;
    }
    s_ws = NULL;
}

/* ---------------- Botanical & Atmospheric Drawing Primitives ---------------- */

static void draw_soft_glow(float cx, float cy, float rad, u32 r, u32 g, u32 b, float intensity) {
    if (rad < 1.0f || intensity <= 0.005f) return;
    i32 x0 = (i32)(cx - rad) - 1;
    i32 x1 = (i32)(cx + rad) + 1;
    i32 y0 = (i32)(cy - rad) - 1;
    i32 y1 = (i32)(cy + rad) + 1;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 >= (i32)g_fb_w) x1 = (i32)g_fb_w - 1;
    if (y1 >= (i32)g_fb_h) y1 = (i32)g_fb_h - 1;
    float inv_r2 = 1.0f / (rad * rad);
    float fr = (float)r * intensity;
    float fg = (float)g * intensity;
    float fb = (float)b * intensity;

    for (i32 py = y0; py <= y1; py++) {
        float dy = (float)py + 0.5f - cy;
        float dy2 = dy * dy;
        u32 *row = g_backbuf + (usize)py * (usize)g_fb_w;
        for (i32 px = x0; px <= x1; px++) {
            float dx = (float)px + 0.5f - cx;
            float t = 1.0f - (dx * dx + dy2) * inv_r2;
            if (t <= 0.0f) continue;
            float fall = t * t * t;
            u32 ar = (u32)(fr * fall);
            u32 ag = (u32)(fg * fall);
            u32 ab = (u32)(fb * fall);
            if (ar | ag | ab) row[px] = sat_add_px(row[px], ar, ag, ab);
        }
    }
}

static void draw_capsule_aa(float x0, float y0, float x1, float y1, float r0, float r1,
                            u32 sr_l, u32 sg_l, u32 sb_l, u32 sr_d, u32 sg_d, u32 sb_d,
                            bool bark_grain, float rim_bloom) {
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
    if (nx * -0.45f + ny * -0.89f < 0.0f) { nx = -nx; ny = -ny; }

    for (i32 py = by0; py <= by1; py++) {
        u32 *row = g_backbuf + (usize)py * (usize)g_fb_w;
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
            float shade = clamp01(side * 0.52f + 0.50f);
            if (bark_grain) {
                float ridge = sp_sin(side * 9.5f + fy * 0.065f) * 0.16f +
                              sp_sin(side * 19.0f - fy * 0.04f) * 0.07f;
                shade = clamp01(shade + ridge);
            }
            float cr = (float)sr_d + ((float)sr_l - (float)sr_d) * shade;
            float cg = (float)sg_d + ((float)sg_l - (float)sg_d) * shade;
            float cb = (float)sb_d + ((float)sb_l - (float)sb_d) * shade;

            /* Subtle warm golden rim light on upper sun-facing edges */
            if (side > 0.52f && rim_bloom > 0.02f) {
                float rim = (side - 0.52f) * 2.08f;
                rim = rim * rim * rim_bloom;
                cr += rim * 78.0f;
                cg += rim * 84.0f;
                cb += rim * 36.0f;
            }
            /* Subtle sage-lichen tint along lower shadowed bark crevices */
            if (bark_grain && side < -0.35f) {
                float moss = clamp01((-side - 0.35f) * 1.4f) * 0.25f;
                cr = cr * (1.0f - moss) + 64.0f * moss;
                cg = cg * (1.0f - moss) + 86.0f * moss;
                cb = cb * (1.0f - moss) + 52.0f * moss;
            }
            if (cr > 255.0f) cr = 255.0f;
            if (cg > 255.0f) cg = 255.0f;
            if (cb > 255.0f) cb = 255.0f;
            row[px] = blend_px_raw(row[px], (u32)cr, (u32)cg, (u32)cb, (u32)(cov * 255.0f));
        }
    }
}

static void draw_leaf_aa(const Leaf *lf, float scale, float time_s, float breeze_on) {
    if (scale <= 0.04f) return;
    float sway = breeze_on * sp_sin(time_s * 1.85f + lf->phase);
    float lx = lf->x + sway * 2.6f * s_sc;
    float ly = lf->y + sway * 0.9f * s_sc;
    float ang = lf->angle + sway * lf->sway_amp;
    float glint = breeze_on * clamp01(sp_sin(time_s * 2.3f + lf->phase * 1.7f) - 0.35f) * 34.0f;

    float len = lf->len * scale;
    float wid = lf->wid * scale;
    float ca = sp_cos(ang);
    float sa = sp_sin(ang);
    float bound = len + wid + 2.0f;

    i32 x0 = (i32)(lx - bound);
    i32 x1 = (i32)(lx + bound);
    i32 y0 = (i32)(ly - bound);
    i32 y1 = (i32)(ly + bound);
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 >= (i32)g_fb_w) x1 = (i32)g_fb_w - 1;
    if (y1 >= (i32)g_fb_h) y1 = (i32)g_fb_h - 1;

    static const u32 k_lr[3] = { 54, 114, 174 };
    static const u32 k_lg[3] = { 82, 150, 206 };
    static const u32 k_lb[3] = { 50,  90, 104 };
    u32 base_r = k_lr[lf->layer];
    u32 base_g = k_lg[lf->layer];
    u32 base_b = k_lb[lf->layer];
    float inv_l = 1.0f / (len > 0.5f ? len : 0.5f);
    float inv_w = 1.0f / (wid > 0.5f ? wid : 0.5f);

    for (i32 py = y0; py <= y1; py++) {
        u32 *row = g_backbuf + (usize)py * (usize)g_fb_w;
        float dy = (float)py + 0.5f - ly;
        for (i32 px = x0; px <= x1; px++) {
            float dx = (float)px + 0.5f - lx;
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
            float tip_glow = clamp01(u * 0.5f + 0.5f) * 18.0f + glint;
            u32 r = base_r + (u32)(rib + tip_glow); if (r > 255) r = 255;
            u32 g = base_g + (u32)(rib + tip_glow); if (g > 255) g = 255;
            u32 b = base_b + (u32)(rib * 0.85f + tip_glow * 0.65f); if (b > 255) b = 255;
            row[px] = blend_px_raw(row[px], r, g, b, (u32)(cov * 242.0f));
        }
    }
}

static void draw_fruit_aa(const OliveFruit *fr, float scale, float time_s, float breeze_on) {
    float rad = fr->r * scale;
    if (rad < 0.5f) return;
    float sway = breeze_on * sp_sin(time_s * 1.7f + fr->phase) * 1.8f * s_sc;
    float fx = fr->x + sway;
    float fy = fr->y + sway * 0.4f;
    float rx = rad * 0.88f;
    float ry = rad * 1.12f;

    i32 x0 = (i32)(fx - rx) - 2, x1 = (i32)(fx + rx) + 2;
    i32 y0 = (i32)(fy - ry) - 2, y1 = (i32)(fy + ry) + 2;
    if (x0 < 0) x0 = 0; if (y0 < 0) y0 = 0;
    if (x1 >= (i32)g_fb_w) x1 = (i32)g_fb_w - 1;
    if (y1 >= (i32)g_fb_h) y1 = (i32)g_fb_h - 1;

    float inv_rx = 1.0f / (rx > 0.4f ? rx : 0.4f);
    float inv_ry = 1.0f / (ry > 0.4f ? ry : 0.4f);
    u32 br = fr->dark ? 44 : 112;
    u32 bg = fr->dark ? 36 : 148;
    u32 bb = fr->dark ? 62 : 66;

    for (i32 py = y0; py <= y1; py++) {
        float ny = ((float)py + 0.5f - fy) * inv_ry;
        u32 *row = g_backbuf + (usize)py * (usize)g_fb_w;
        for (i32 px = x0; px <= x1; px++) {
            float nx = ((float)px + 0.5f - fx) * inv_rx;
            float d = sp_sqrt(nx * nx + ny * ny);
            float cov = clamp01((1.05f - d) * rad);
            if (cov <= 0.0f) continue;
            float diff = clamp01((-nx * 0.45f - ny * 0.55f) * 0.65f + 0.62f);
            float sdx = nx + 0.34f, sdy = ny + 0.38f;
            float spec = clamp01(1.0f - (sdx * sdx + sdy * sdy) * 5.2f);
            spec = spec * spec * 145.0f;
            u32 r = (u32)((float)br * (0.55f + 0.55f * diff) + spec); if (r > 255) r = 255;
            u32 g = (u32)((float)bg * (0.55f + 0.55f * diff) + spec); if (g > 255) g = 255;
            u32 b = (u32)((float)bb * (0.55f + 0.55f * diff) + spec * 0.9f); if (b > 255) b = 255;
            row[px] = blend_px_raw(row[px], r, g, b, (u32)(cov * 255.0f));
        }
    }
}

static void draw_blossom_petal(float cx, float cy, float rad, u32 r, u32 g, u32 b, u32 max_a) {
    i32 x0 = (i32)(cx - rad) - 1, x1 = (i32)(cx + rad) + 1;
    i32 y0 = (i32)(cy - rad) - 1, y1 = (i32)(cy + rad) + 1;
    if (x0 < 0) x0 = 0; if (y0 < 0) y0 = 0;
    if (x1 >= (i32)g_fb_w) x1 = (i32)g_fb_w - 1;
    if (y1 >= (i32)g_fb_h) y1 = (i32)g_fb_h - 1;
    float inv_r = 1.0f / (rad > 0.4f ? rad : 0.4f);
    for (i32 py = y0; py <= y1; py++) {
        float dy = ((float)py + 0.5f - cy) * inv_r;
        float dy2 = dy * dy;
        u32 *row = g_backbuf + (usize)py * (usize)g_fb_w;
        for (i32 px = x0; px <= x1; px++) {
            float dx = ((float)px + 0.5f - cx) * inv_r;
            float d = sp_sqrt(dx * dx + dy2);
            if (d >= 1.15f) continue;
            float cov = clamp01((1.05f - d) * 1.45f);
            u32 a = (u32)(cov * (float)max_a);
            if (a) row[px] = blend_px_raw(row[px], r, g, b, a);
        }
    }
}

static void draw_blossom(const Blossom *bl, float scale, float time_s, float breeze_on) {
    float sz = bl->sz * scale;
    if (sz < 0.7f) return;
    float sway = breeze_on * sp_sin(time_s * 1.95f + bl->phase) * 2.2f * s_sc;
    float bx = bl->x + sway;
    float by = bl->y + sway * 0.5f;
    float rot = bl->rot + sway * 0.08f;

    /* Delicate 5-petal creamy-ivory olive blossom (alpha-blended, zero white clipping) */
    for (int p = 0; p < 5; p++) {
        float a = rot + (float)p * 1.25663706f;
        float px = bx + sp_cos(a) * sz * 0.68f;
        float py = by + sp_sin(a) * sz * 0.68f;
        draw_blossom_petal(px, py, sz * 0.48f, 238, 234, 204, 215);
    }
    /* Warm golden-amber pollen heart */
    draw_blossom_petal(bx, by, sz * 0.34f, 232, 192, 92, 240);
}

static void draw_grass_blades(float p, float time_s) {
    float g_scale = ease_out_cubic(clamp01((p - 0.10f) / 0.35f));
    if (g_scale <= 0.05f) return;
    for (int i = 0; i < MAX_GRASS; i++) {
        const GrassBlade *gb = &s_grass[i];
        float sway = sp_sin(time_s * 2.0f + gb->phase) * 2.6f * s_sc;
        float x0 = gb->x;
        float y0 = s_gy + 10.0f * s_sc;
        float xm = x0 + (gb->lean + sway) * 0.42f;
        float ym = y0 - gb->h * g_scale * 0.55f;
        float x1 = x0 + gb->lean + sway;
        float y1 = y0 - gb->h * g_scale;
        gfx_draw_line_aa((i32)x0, (i32)y0, (i32)xm, (i32)ym, ARGB(115, 62, 86, 46));
        gfx_draw_line_aa((i32)xm, (i32)ym, (i32)x1, (i32)y1, ARGB(145, 98, 132, 72));
    }
}

static const char *gpu_badge_label(void) {
    bool xe = (g_gpu_info.flags & OLIVE_GPU_FLAG_INTEL_XE) != 0;
    bool vb = (g_gpu_info.flags & OLIVE_GPU_FLAG_VBLANK) != 0;
    bool fl = gfx_hw_flip_active();
    bool bl = (g_gpu_info.flags & OLIVE_GPU_FLAG_HW_BLIT) != 0;
    bool mp = (s_worker_cnt > 0);
    if (xe && fl && vb && bl) return "Intel Xe-LP | HW Page Flip + VBlank + BCS0";
    if (xe && fl && vb)       return "Intel Xe-LP | HW Page Flip + VBlank";
    if (xe && vb)             return "Intel Xe-LP | HW VBlank Sync";
    if (xe && mp)             return "Intel Xe-LP | SMP Accelerated";
    if (xe)                   return "Intel Xe-LP";
    if (mp)                   return "UEFI GOP | SMP Accelerated";
    return "UEFI GOP";
}

static void render_scene(float p, float time_s) {
    float bloom = ease_out_cubic(clamp01((p - 0.06f) / 0.88f));
    float breeze = ease_out_cubic(clamp01((p - 0.50f) / 0.40f));

    /* Update dynamic frame lighting parameters */
    s_frame_bloom = bloom;
    s_frame_time = time_s;
    s_halo_x = s_cx;
    s_halo_y = s_gy - 178.0f * s_sc;
    s_sun_x = s_cx;
    s_sun_y = s_gy - 192.0f * s_sc;

    static const float k_ray_base_ang[NUM_RAYS] = {
        -2.55f, -1.96f, -1.16f, -0.56f, 0.24f, 0.62f, 2.54f
    };
    static const float k_ray_base_str[NUM_RAYS] = {
        0.58f, 0.72f, 0.76f, 0.62f, 0.70f, 0.54f, 0.58f
    };
    for (int k = 0; k < NUM_RAYS; k++) {
        float ang = k_ray_base_ang[k] + 0.055f * sp_sin(time_s * 0.52f + (float)k * 1.37f);
        s_ray_dx[k] = sp_cos(ang);
        s_ray_dy[k] = sp_sin(ang);
        s_ray_str[k] = k_ray_base_str[k] * (0.78f + 0.22f * sp_sin(time_s * 1.1f + (float)k * 2.05f));
    }

    /* 4-core parallel volumetric lightmap + bilinear HDR-style additive composite */
    if (s_ws) {
        dispatch_parallel(SPLASH_TASK_LIGHTMAP, s_lm_h);
        dispatch_parallel(SPLASH_TASK_COMPOSITE_BG, (i32)g_fb_h);
    } else if (s_bg_base) {
        g_memcpy(g_backbuf, s_bg_base, (usize)g_fb_w * (usize)g_fb_h * 4);
    }

    float cx = s_cx;
    float gy = s_gy;

    /* Far depth-layered dreamy pollen bokeh behind the canopy */
    float mote_alpha = clamp01((p - 0.14f) * 2.0f);
    if (mote_alpha > 0.02f) {
        for (int i = 0; i < MAX_MOTES; i++) {
            const Mote *m = &s_motes[i];
            if (m->depth >= 0.62f) continue;
            float mx = m->x + m->vx * time_s + sp_sin(time_s * 1.1f + m->phase) * 9.0f * s_sc;
            float my = m->y + m->vy * time_s;
            float pulse = 0.50f + 0.50f * sp_sin(time_s * 2.4f + m->phase);
            draw_soft_glow(mx, my, m->r * 2.8f, 212, 232, 138, pulse * mote_alpha * 0.26f);
        }
    }

    /* Seamless elliptical ambient-occlusion contact shadow beneath roots */
    i32 rx = (i32)(186.0f * s_sc), ry = (i32)(19.0f * s_sc);
    for (i32 dy = -ry; dy <= ry; dy++) {
        i32 py = (i32)gy + (i32)(10.0f * s_sc) + dy;
        if (py < 0 || py >= (i32)g_fb_h) continue;
        float ny = (float)dy / (float)(ry > 1 ? ry : 1);
        float ny2 = ny * ny;
        u32 *row = g_backbuf + (usize)py * (usize)g_fb_w;
        for (i32 dx = -rx; dx <= rx; dx++) {
            float nx = (float)dx / (float)(rx > 1 ? rx : 1);
            float d2 = nx * nx + ny2;
            if (d2 >= 1.0f) continue;
            float fall = (1.0f - d2) * (1.0f - d2);
            u32 a = (u32)(fall * 138.0f);
            if (a) {
                i32 px = (i32)cx + dx;
                if (px >= 0 && px < (i32)g_fb_w) {
                    row[px] = blend_px_raw(row[px], 26, 34, 22, a);
                }
            }
        }
    }

    /* Grow trunk, roots, boughs & twigs progressively with golden sap tip embers */
    for (int i = 0; i < s_nbr; i++) {
        const Branch *b = &s_br[i];
        if (p <= b->t_start) continue;
        float raw_t = (p - b->t_start) / (b->t_end - b->t_start);
        float bp = ease_out_cubic(raw_t);
        int segs = (b->tier == 0) ? 18 : (b->tier == 1 ? 12 : 7);
        float prev_x, prev_y;
        bez_eval(b, 0.0f, &prev_x, &prev_y);
        u32 rl = b->tier == 0 ? 126 : 116;
        u32 gl = b->tier == 0 ? 106 :  98;
        u32 bl = b->tier == 0 ?  78 :  72;
        u32 rd = b->tier == 0 ?  52 :  50;
        u32 gd = b->tier == 0 ?  42 :  40;
        u32 bd = b->tier == 0 ?  30 :  28;
        float tip_x = prev_x, tip_y = prev_y;
        for (int s = 1; s <= segs; s++) {
            float t1 = bp * ((float)s / (float)segs);
            float t0 = bp * ((float)(s - 1) / (float)segs);
            float nx, ny;
            bez_eval(b, t1, &nx, &ny);
            float r0, r1;
            if (b->tier == 0) {
                float u0 = 1.0f - t0, u1 = 1.0f - t1;
                r0 = b->r1 + (b->r0 - b->r1) * (u0 * u0 * 0.72f + u0 * 0.28f);
                r1 = b->r1 + (b->r0 - b->r1) * (u1 * u1 * 0.72f + u1 * 0.28f);
            } else {
                r0 = b->r0 + (b->r1 - b->r0) * t0;
                r1 = b->r0 + (b->r1 - b->r0) * t1;
            }
            draw_capsule_aa(prev_x, prev_y, nx, ny, r0, r1, rl, gl, bl, rd, gd, bd,
                            b->tier == 0, bloom * 0.85f);
            prev_x = nx;
            prev_y = ny;
            tip_x = nx;
            tip_y = ny;
        }
        /* Luminous sap ember tracing each actively growing branch tip */
        if (raw_t > 0.04f && raw_t < 0.99f) {
            float tip_i = (1.0f - raw_t * 0.5f) * 0.75f;
            draw_soft_glow(tip_x, tip_y, (b->tier == 0 ? 22.0f : 13.0f) * s_sc,
                           218, 240, 128, tip_i);
        }
    }

    /* Soft mossy foreground earth mound + gentle swaying herb blades */
    i32 mrx = (i32)(118.0f * s_sc), mry = (i32)(13.0f * s_sc);
    for (i32 dy = -mry; dy <= mry; dy++) {
        i32 py = (i32)gy + (i32)(11.0f * s_sc) + dy;
        if (py < 0 || py >= (i32)g_fb_h) continue;
        float ny = (float)dy / (float)(mry > 1 ? mry : 1);
        float ny2 = ny * ny;
        u32 *row = g_backbuf + (usize)py * (usize)g_fb_w;
        for (i32 dx = -mrx; dx <= mrx; dx++) {
            float nx = (float)dx / (float)(mrx > 1 ? mrx : 1);
            float d2 = nx * nx + ny2;
            if (d2 >= 1.0f) continue;
            float fall = (1.0f - d2) * (1.0f - d2);
            u32 a = (u32)(fall * 218.0f);
            if (a) {
                i32 px = (i32)cx + dx;
                if (px >= 0 && px < (i32)g_fb_w) {
                    row[px] = blend_px_raw(row[px], 16, 22, 16, a);
                }
            }
        }
    }
    draw_grass_blades(p, time_s);

    /* Unfurl 480 layered olive leaves with live breeze sway & silver glint */
    for (int i = 0; i < s_nlf; i++) {
        const Leaf *lf = &s_lf[i];
        if (p <= lf->t_start) continue;
        float lp = ease_out_back((p - lf->t_start) / 0.21f);
        draw_leaf_aa(lf, lp, time_s, breeze);
    }

    /* Ripening glossy anti-aliased olives */
    for (int i = 0; i < s_nfr; i++) {
        const OliveFruit *fr = &s_fr[i];
        if (p <= fr->t_start) continue;
        float fp = ease_out_back((p - fr->t_start) / 0.18f);
        draw_fruit_aa(fr, fp, time_s, breeze);
    }

    /* Pale-cream 4-petal Mediterranean olive star blossoms */
    for (int i = 0; i < s_nbl; i++) {
        const Blossom *bl = &s_bl[i];
        if (p <= bl->t_start) continue;
        float bp = ease_out_back((p - bl->t_start) / 0.20f);
        draw_blossom(bl, bp, time_s, breeze);
    }

    /* Foreground crisp sparkling firefly / golden pollen motes */
    if (mote_alpha > 0.02f) {
        for (int i = 0; i < MAX_MOTES; i++) {
            const Mote *m = &s_motes[i];
            if (m->depth < 0.62f) continue;
            float mx = m->x + m->vx * time_s + sp_sin(time_s * 1.45f + m->phase) * 8.0f * s_sc;
            float my = m->y + m->vy * time_s;
            float pulse = 0.55f + 0.45f * sp_sin(time_s * 3.1f + m->phase);
            draw_soft_glow(mx, my, m->r * 3.4f, 214, 236, 130, pulse * mote_alpha * 0.46f);
            draw_soft_glow(mx, my, m->r * 1.15f, 252, 252, 212, pulse * mote_alpha * 0.90f);
        }
    }

    /* Drifting tumbling petals & leaves gliding across the sunlit breeze */
    float petal_alpha = clamp01((p - 0.58f) * 2.5f);
    if (petal_alpha > 0.02f) {
        for (int i = 0; i < MAX_PETALS; i++) {
            const Petal *pt = &s_petals[i];
            float dt = time_s - 0.55f;
            if (dt < 0.0f) continue;
            float px = pt->x + pt->vx * dt + sp_sin(dt * 1.7f + pt->phase) * 16.0f * s_sc;
            float py = pt->y + pt->vy * dt;
            float ang = pt->rot + pt->vrot * dt;
            if (py > gy + 20.0f * s_sc) continue;
            u32 pr = pt->cream ? 244 : 158;
            u32 pg = pt->cream ? 242 : 196;
            u32 pb = pt->cream ? 210 : 114;
            draw_soft_glow(px + sp_cos(ang) * pt->sz * 0.5f, py + sp_sin(ang) * pt->sz * 0.5f,
                           pt->sz * 1.55f, pr, pg, pb, petal_alpha * 0.52f);
        }
    }

    /* Cinematic rising typography with soft shadow for crisp contrast */
    float t_in = ease_out_cubic(clamp01((p - 0.10f) / 0.34f));
    u32 ta = (u32)(t_in * 255.0f);
    if (ta > 8) {
        i32 rise = (i32)((1.0f - t_in) * 10.0f);
        const char *title = "Olive OS";
        i32 tw = gfx_text_w(&g_font_ui28, title);
        i32 tx = ((i32)g_fb_w - tw) / 2;
        i32 ty = (i32)gy + 28 + rise;
        gfx_draw_text(&g_font_ui28, tx, ty + 2, title, ARGB((ta * 150U) / 255U, 4, 8, 6));
        gfx_draw_text(&g_font_ui28, tx, ty, title, ARGB(ta, 242, 247, 232));

        float s_in = ease_out_cubic(clamp01((p - 0.18f) / 0.36f));
        u32 sa = (u32)(s_in * 182.0f);
        if (sa > 8) {
            i32 srise = (i32)((1.0f - s_in) * 7.0f);
            const char *sub = "Capability-Isolated Microkernel";
            i32 sw = gfx_text_w(&g_font_ui12, sub);
            gfx_draw_text(&g_font_ui12, ((i32)g_fb_w - sw) / 2, (i32)gy + 66 + srise,
                          sub, ARGB(sa, 184, 204, 172));
        }
    }

    /* Shimmering rounded progress pill (pixel-aligned with Stage-1 kernel bar) */
    i32 bw = 240, bh = 4;
    i32 bx = ((i32)g_fb_w - bw) / 2;
    i32 by = (i32)gy + 96;
    gfx_fill_rrect(bx, by, bw, bh, 2, ARGB(110, 36, 48, 40));
    i32 fw = (bw * (i32)(50.0f + clamp01(p) * 50.0f)) / 100;
    if (fw > 4) {
        for (i32 dx = 0; dx < fw; dx++) {
            float u = (float)dx / (float)(bw > 1 ? bw - 1 : 1);
            u32 cr = (u32)(118.0f + u * 84.0f);
            u32 cg = (u32)(166.0f + u * 62.0f);
            u32 cb = (u32)(74.0f  + u * 52.0f);
            /* Moving specular shimmer sweep */
            float shimmer_pos = (time_s * 1.15f) - (float)(i32)(time_s * 1.15f);
            float sd = (u - shimmer_pos * 1.25f);
            float sh = clamp01(1.0f - (sd < 0.0f ? -sd : sd) * 9.0f);
            sh = sh * sh * 64.0f;
            cr += (u32)sh; if (cr > 255) cr = 255;
            cg += (u32)sh; if (cg > 255) cg = 255;
            cb += (u32)(sh * 0.7f); if (cb > 255) cb = 255;
            i32 top_off = (dx == 0 || dx == fw - 1 || dx == bw - 1) ? 1 : 0;
            i32 hh = bh - top_off * 2;
            if (hh > 0) gfx_vline(bx + dx, by + top_off, hh, ARGB(255, cr, cg, cb));
        }
        float tip_fade = 1.0f - 0.55f * clamp01((p - 0.92f) / 0.08f);
        draw_soft_glow((float)(bx + fw - 1), (float)(by + 2), 11.0f, 206, 236, 128, 0.36f * tip_fade);
    }

    /* Clean ASCII hardware-acceleration badge (no UTF-8 bullets, no version strings) */
    float b_in = ease_out_cubic(clamp01((p - 0.24f) / 0.34f));
    u32 ba = (u32)(b_in * 145.0f);
    if (ba > 8) {
        const char *badge = gpu_badge_label();
        i32 gw = gfx_text_w(&g_font_ui12, badge);
        gfx_draw_text(&g_font_ui12, ((i32)g_fb_w - gw) / 2, by + 16,
                      badge, ARGB(ba, 152, 178, 146));
    }
}

void bootsplash_play(bool fast_fade) {
    if (!g_backbuf || !g_wallpaper || !g_wp_prev || g_fb_w < 640 || g_fb_h < 480) return;

    build_tree_geometry();
    splash_pool_start();

    s_bg_base = g_wp_prev;
    s_lm_w = ((i32)g_fb_w + 3) / 4;
    s_lm_h = ((i32)g_fb_h + 3) / 4;
    if (s_lm_w < 2) s_lm_w = 2;
    if (s_lm_h < 2) s_lm_h = 2;
    if (s_lm_w > LM_MAX_W) s_lm_w = LM_MAX_W;
    if (s_lm_h > LM_MAX_H) s_lm_h = LM_MAX_H;

    /* Clear inactive HW flip buffer via Gen12 BCS0 blitter when active */
    if (g_gpu_info.flags & OLIVE_GPU_FLAG_HW_BLIT) {
        gfx_hw_clear_back_fb(0xFF060B0AU);
    }

    u_print("[DESKTOP] Boot splash start\n");
    Rect full = { 0, 0, (i32)g_fb_w, (i32)g_fb_h };

    /* 4-core parallel base Mediterranean backdrop + twilight starfield */
    dispatch_parallel(SPLASH_TASK_BASE_BG, (i32)g_fb_h);
    stamp_twilight_stars();

    const u64 grow_ns = 1750000000ULL;
    const u64 hold_ns = fast_fade ? 260000000ULL : 620000000ULL;
    const u64 fade_ns = fast_fade ? 240000000ULL : 480000000ULL;
    bool hw_paced = gfx_hw_flip_active() || ((g_gpu_info.flags & OLIVE_GPU_FLAG_VBLANK) != 0);

    u64 t0 = sys_get_time_ns();
    u64 last_wd = t0;
    u32 frames = 0;
    bool logged_bloom = false;

    for (;;) {
        u64 frame_start = sys_get_time_ns();
        u64 elapsed = frame_start - t0;
        if (elapsed >= grow_ns + hold_ns) break;

        float p = clamp01((float)elapsed / (float)grow_ns);
        float time_s = (float)elapsed / 1000000000.0f;
        render_scene(p, time_s);
        gfx_present_vsync(full);
        frames++;

        if (!logged_bloom && elapsed >= grow_ns) {
            logged_bloom = true;
            u_print("[DESKTOP] Boot splash bloom\n");
        }
        if (g_desktop_wd_armed && frame_start - last_wd >= 400000000ULL) {
            sys_watchdog_pet(INIT_CAP_SYSINFO, 0);
            last_wd = frame_start;
        }
        if (!hw_paced) {
            u64 frame_ns = sys_get_time_ns() - frame_start;
            if (frame_ns < 16000000ULL) {
                u64 rem_ms = (16000000ULL - frame_ns) / 1000000ULL;
                if (rem_ms > 0) sys_sleep_ms(rem_ms);
            } else {
                sys_yield();
            }
        }
    }

    if (!logged_bloom) u_print("[DESKTOP] Boot splash bloom\n");

    /* Snapshot full-bloom frame and run parallel SSE2 bloom-lifted crossfade */
    g_memcpy(s_bg_base, g_backbuf, (usize)g_fb_w * (usize)g_fb_h * 4);
    u64 f0 = sys_get_time_ns();
    for (;;) {
        u64 frame_start = sys_get_time_ns();
        u64 elapsed = frame_start - f0;
        if (elapsed >= fade_ns) break;

        float u = (float)elapsed / (float)fade_ns;
        float f = ease_in_out_cubic(u);
        s_xfade_t256 = (u32)(f * 256.0f);
        /* Subtle golden sunrise veil peaking softly mid-crossfade */
        float lift = sp_sin(clamp01(u) * 3.14159265f);
        s_xfade_lift = (u32)(lift * lift * 26.0f);

        dispatch_parallel(SPLASH_TASK_CROSSFADE, (i32)g_fb_h);
        gfx_present_vsync(full);
        frames++;

        if (g_desktop_wd_armed && frame_start - last_wd >= 400000000ULL) {
            sys_watchdog_pet(INIT_CAP_SYSINFO, 0);
            last_wd = frame_start;
        }
        if (!hw_paced) {
            u64 frame_ns = sys_get_time_ns() - frame_start;
            if (frame_ns < 16000000ULL) {
                u64 rem_ms = (16000000ULL - frame_ns) / 1000000ULL;
                if (rem_ms > 0) sys_sleep_ms(rem_ms);
            } else {
                sys_yield();
            }
        }
    }

    gfx_blit_wallpaper(full);
    gfx_present_vsync(full);

    u32 used_workers = s_worker_cnt;
    splash_pool_stop();

    u_print("[DESKTOP] Boot splash done (frames=");
    u_print_u64(frames);
    u_print(", mode=");
    if (gfx_hw_flip_active()) u_print("xe-flip");
    else if (g_gpu_info.flags & OLIVE_GPU_FLAG_VBLANK) u_print("xe-vblank");
    else u_print("gop-sse2");
    u_print(", workers=");
    u_print_u64(used_workers);
    u_print(")\n");
}
