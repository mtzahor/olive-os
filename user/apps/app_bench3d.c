#include "app_sdk.h"

/* --------------------------------------------------------------------------
 * Olive OS — Xe 3D Benchmark & Intel Xe-LP Hardware Showcase
 * Multi-threaded SSE2 3D software rasterizer + SDF raymarcher + live Gen12
 * BCS0 blitter push. Runs in its own isolated Ring 3 process (APP_BENCH3D).
 * -------------------------------------------------------------------------- */

#define B3D_MAX_VP_W      960
#define B3D_MAX_VP_H      640
#define B3D_MAX_TRIS      16384
#define B3D_MAX_WORKERS   3
#define B3D_STACK_BYTES   32768U
#define B3D_SPARK_LEN     60
#define B3D_PARTICLES     140
#define B3D_BENCH_STAGE_NS 2400000000ULL /* 2.4s per stage */

typedef struct { float x, y, z; } Vec3;

typedef struct {
    float x0, y0, z0;
    float x1, y1, z1;
    float x2, y2, z2;
    u32   color;     /* pre-shaded RGB (0xFFRRGGBB) */
    i32   min_y;
    i32   max_y;
    u32   pad;
} ScreenTri;

/* All large buffers live in a single dynamic VMO (zero .bss bloat in apps.elf). */
typedef struct {
    float     zbuf[B3D_MAX_VP_W * B3D_MAX_VP_H];
    ScreenTri tris[B3D_MAX_TRIS];
    u8        worker_stacks[B3D_MAX_WORKERS][B3D_STACK_BYTES] __attribute__((aligned(16)));
} BenchWs;

_Static_assert((__builtin_offsetof(BenchWs, worker_stacks) % 16) == 0, "worker_stacks must be 16-byte aligned");
_Static_assert((B3D_STACK_BYTES % 16) == 0, "B3D_STACK_BYTES must be 16-byte aligned");

typedef struct {
    bool   active;
    u32    thr_cap;
    u32    start_ntf;
    u32    done_ntf;
    i32    y0;
    i32    y1;
} WorkerSlot;

typedef struct {
    bool done;
    u32  crystal_fps;
    u32  crystal_ktris;
    u32  storm_fps;
    u32  storm_ktris;
    u32  sdf_fps;
    u32  sdf_mpix;
    u32  hw_fill_mbs;
    u32  hw_copy_mbs;
    u32  hw_engine;
    u32  hw_verified;
    u32  peak_gt_mhz;
    u32  total_score;
} BenchResult;

/* ---------------- Compact runtime state ---------------- */
static u32         g_ws_vmo = 0;
static u64         g_ws_va  = 0;
static usize       g_ws_sz  = 0;
static BenchWs    *g_ws     = NULL;

static WorkerSlot  g_workers[B3D_MAX_WORKERS];
static u32         g_worker_cnt = 0;
static volatile u32 g_w_stop    = 0;
static volatile u32 g_w_mode    = 0; /* 0 = rasterize tris, 1 = raymarch SDF */
static volatile i32 g_vp_x      = 0;
static volatile i32 g_vp_y      = 0;
static volatile i32 g_vp_w      = 640;
static volatile i32 g_vp_h      = 480;
static volatile u32 g_tri_cnt   = 0;
static volatile u32 g_wireframe = 0;
static volatile float g_sdf_time = 0.0f;
static volatile i32 g_sdf_step  = 2;
static volatile float g_cam_rx  = 0.38f;
static volatile float g_cam_ry  = 0.55f;
static volatile float g_cam_dist = 5.4f;
static volatile u32 g_cur_scene = 0; /* 0=Crystal, 1=Storm, 2=SDF, 3=Xe HW */

static bool   g_use_mt      = true;
static u32    g_stress      = 1;     /* 0=1x, 1=2x, 2=4x */
static bool   g_paused        = false;
static bool   g_logged_sdf_mt = false;
static float  g_time        = 0.0f;
static u64    g_last_ns     = 0;
static u64    g_fps_win_ns  = 0;
static u32    g_fps_frames  = 0;
static u32    g_fps         = 0;
static u32    g_frame_us    = 0;
static u32    g_spark[B3D_SPARK_LEN];
static u32    g_spark_pos   = 0;
static u32    g_last_tris   = 0;
static u32    g_ktris_s     = 0;
static u32    g_mpix_s      = 0;

/* Camera orbit interaction */
static bool   g_dragging    = false;
static i32    g_drag_lx     = 0;
static i32    g_drag_ly     = 0;

/* Hardware telemetry */
static OliveSysInfo        g_sys;
static OliveGpuInfo        g_gpu;
static OliveGpuBenchResult g_last_blit;
static OliveGpuRcsBench    g_last_rcs;
static bool                g_has_blit_res = false;
static bool                g_has_rcs_res = false;
static u64                 g_last_gpu_poll_ns = 0;
static u64                 g_last_blit_ns = 0;
static u32                 g_peak_gt_mhz = 0;
static u32                 g_hw_pulse = 0;

/* Automated 4-stage benchmark state */
static bool        g_bench_running = false;
static bool        g_show_results  = false;
static u32         g_bench_stage   = 0;
static u64         g_stage_start_ns = 0;
static u32         g_stage_frames  = 0;
static u64         g_stage_tris    = 0;
static u64         g_stage_pix     = 0;
static u32         g_stage_blits   = 0;
static BenchResult g_result;

/* UI button hit rectangles */
static ARect g_btn_scene[4];
static ARect g_btn_run;
static ARect g_btn_mt;
static ARect g_btn_stress;
static ARect g_btn_wire;
static ARect g_btn_close_res;
static ARect g_vp_rect;

/* ---------------- Math helpers (no libm, SSE2 + app_gfx) ---------------- */
static inline float fminf_b(float a, float b) { return a < b ? a : b; }
static inline float fmaxf_b(float a, float b) { return a > b ? a : b; }
static inline float fclamp_b(float v, float lo, float hi) { return v < lo ? lo : (v > hi ? hi : v); }
static inline float fabsf_b(float x) { return x < 0.0f ? -x : x; }

static inline Vec3 v3(float x, float y, float z) { Vec3 r = { x, y, z }; return r; }
static inline Vec3 v3_add(Vec3 a, Vec3 b) { return v3(a.x + b.x, a.y + b.y, a.z + b.z); }
static inline Vec3 v3_sub(Vec3 a, Vec3 b) { return v3(a.x - b.x, a.y - b.y, a.z - b.z); }
static inline Vec3 v3_mul(Vec3 a, float s) { return v3(a.x * s, a.y * s, a.z * s); }
static inline float v3_dot(Vec3 a, Vec3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
static inline Vec3 v3_cross(Vec3 a, Vec3 b) {
    return v3(a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x);
}
static inline Vec3 v3_norm(Vec3 a) {
    float d2 = v3_dot(a, a);
    if (d2 < 1e-10f) return v3(0.0f, 1.0f, 0.0f);
    float inv = 1.0f / a_sqrtf(d2);
    return v3_mul(a, inv);
}

static inline Vec3 rot_xy(Vec3 p, float rx, float ry) {
    float cy = a_cosf(ry), sy = a_sinf(ry);
    float cx = a_cosf(rx), sx = a_sinf(rx);
    float x1 = p.x * cy + p.z * sy;
    float z1 = -p.x * sy + p.z * cy;
    float y2 = p.y * cx - z1 * sx;
    float z2 = p.y * sx + z1 * cx;
    return v3(x1, y2, z2);
}

static inline u32 pack_rgb_f(float r, float g, float b) {
    i32 ir = (i32)(fclamp_b(r, 0.0f, 1.0f) * 255.0f);
    i32 ig = (i32)(fclamp_b(g, 0.0f, 1.0f) * 255.0f);
    i32 ib = (i32)(fclamp_b(b, 0.0f, 1.0f) * 255.0f);
    return 0xFF000000U | ((u32)ir << 16) | ((u32)ig << 8) | (u32)ib;
}

static inline u32 shade_tri_color(Vec3 n, Vec3 world_p, float base_r, float base_g, float base_b,
                                  float spec_pow, float time) {
    Vec3 view_dir = v3_norm(v3_sub(v3(0.0f, 0.25f, g_cam_dist), world_p));
    /* Three orbiting studio lights: emerald key, warm gold fill, electric cyan rim */
    float a0 = time * 0.85f;
    float a1 = time * -0.58f + 2.1f;
    Vec3 l0 = v3_norm(v3(a_cosf(a0) * 3.0f, 2.2f, a_sinf(a0) * 3.0f + 1.5f));
    Vec3 l1 = v3_norm(v3(a_cosf(a1) * 3.5f, -0.6f, a_sinf(a1) * 2.5f + 2.0f));
    Vec3 l2 = v3_norm(v3(-1.4f, 1.8f, -2.8f));

    float d0 = fmaxf_b(0.0f, v3_dot(n, l0));
    float d1 = fmaxf_b(0.0f, v3_dot(n, l1));
    float d2 = fmaxf_b(0.0f, v3_dot(n, l2));

    Vec3 h0 = v3_norm(v3_add(l0, view_dir));
    Vec3 h1 = v3_norm(v3_add(l1, view_dir));
    float sp0 = fmaxf_b(0.0f, v3_dot(n, h0));
    float sp1 = fmaxf_b(0.0f, v3_dot(n, h1));
    float s0 = sp0 * sp0; s0 = s0 * s0; if (spec_pow > 12.0f) s0 = s0 * s0;
    float s1 = sp1 * sp1; s1 = s1 * s1;

    float fres = 1.0f - fmaxf_b(0.0f, v3_dot(n, view_dir));
    fres = fres * fres * fres;

    float r = base_r * (0.14f + d0 * 0.68f + d1 * 0.48f) + s0 * 0.55f + s1 * 0.48f + fres * 0.14f;
    float g = base_g * (0.16f + d0 * 0.78f + d1 * 0.40f + d2 * 0.30f) + s0 * 0.68f + s1 * 0.42f + fres * 0.34f;
    float b = base_b * (0.18f + d0 * 0.55f + d1 * 0.24f + d2 * 0.52f) + s0 * 0.52f + s1 * 0.28f + fres * 0.46f;
    return pack_rgb_f(r, g, b);
}

/* ---------------- Pixel helpers ---------------- */
static inline void vp_put_px(i32 x, i32 y, u32 rgb) {
    g_px[(usize)y * (usize)g_stride + (usize)x] = rgb;
}

static void draw_line_band(i32 x0, i32 y0, i32 x1, i32 y1, u32 rgb, i32 by0, i32 by1, i32 vx0, i32 vx1) {
    i32 dx = x1 - x0; if (dx < 0) dx = -dx;
    i32 dy = y1 - y0; if (dy < 0) dy = -dy;
    i32 sx = x0 < x1 ? 1 : -1;
    i32 sy = y0 < y1 ? 1 : -1;
    i32 err = dx - dy;
    for (int step = 0; step < 2048; step++) {
        if (y0 >= by0 && y0 < by1 && x0 >= vx0 && x0 < vx1) {
            vp_put_px(x0, y0, rgb);
        }
        if (x0 == x1 && y0 == y1) break;
        i32 e2 = err * 2;
        if (e2 > -dy) { err -= dy; x0 += sx; }
        if (e2 < dx)  { err += dx; y0 += sy; }
    }
}

/* ---------------- Band-parallel background & rasterizer ---------------- */
static void clear_band(i32 by0, i32 by1) {
    i32 vx = g_vp_x, vy = g_vp_y, vw = g_vp_w, vh = g_vp_h;
    if (vw <= 0 || vh <= 0) return;
    u32 scene = g_cur_scene;
    for (i32 y = by0; y < by1; y++) {
        float ny = (float)(y - vy) / (float)vh;
        float top_r = 0.04f, top_g = 0.07f, top_b = 0.10f;
        float bot_r = 0.02f, bot_g = 0.03f, bot_b = 0.05f;
        if (scene == 1) {
            top_r = 0.05f; top_g = 0.04f; top_b = 0.09f;
            bot_r = 0.02f; bot_g = 0.02f; bot_b = 0.05f;
        } else if (scene == 3) {
            top_r = 0.02f; top_g = 0.05f; top_b = 0.11f;
            bot_r = 0.01f; bot_g = 0.02f; bot_b = 0.05f;
        }
        u32 bg = pack_rgb_f(top_r + (bot_r - top_r) * ny,
                            top_g + (bot_g - top_g) * ny,
                            top_b + (bot_b - top_b) * ny);
        u32 *row = g_px + (usize)y * (usize)g_stride + (usize)vx;
        float *zr = g_ws->zbuf + (usize)(y - vy) * (usize)vw;
        for (i32 i = 0; i < vw; i++) {
            row[i] = bg;
            zr[i] = 1e9f;
        }
    }
}

static void raster_tri_band(const ScreenTri *t, i32 by0, i32 by1) {
    i32 vx = g_vp_x, vy = g_vp_y, vw = g_vp_w, vh = g_vp_h;
    if (t->max_y < by0 || t->min_y >= by1) return;

    if (g_wireframe) {
        draw_line_band((i32)t->x0, (i32)t->y0, (i32)t->x1, (i32)t->y1, t->color, by0, by1, vx, vx + vw);
        draw_line_band((i32)t->x1, (i32)t->y1, (i32)t->x2, (i32)t->y2, t->color, by0, by1, vx, vx + vw);
        draw_line_band((i32)t->x2, (i32)t->y2, (i32)t->x0, (i32)t->y0, t->color, by0, by1, vx, vx + vw);
        return;
    }

    float minxf = fminf_b(t->x0, fminf_b(t->x1, t->x2));
    float maxxf = fmaxf_b(t->x0, fmaxf_b(t->x1, t->x2));
    i32 x0 = (i32)minxf;
    i32 x1 = (i32)(maxxf + 1.0f);
    if (x0 < vx) x0 = vx;
    if (x1 > vx + vw - 1) x1 = vx + vw - 1;
    i32 y0 = t->min_y; if (y0 < by0) y0 = by0; if (y0 < vy) y0 = vy;
    i32 y1 = t->max_y; if (y1 >= by1) y1 = by1 - 1; if (y1 >= vy + vh) y1 = vy + vh - 1;
    if (x0 > x1 || y0 > y1) return;

    float area = (t->x1 - t->x0) * (t->y2 - t->y0) - (t->y1 - t->y0) * (t->x2 - t->x0);
    if (fabsf_b(area) < 0.01f) return;
    float inv_a = 1.0f / area;

    /* Edge step increments (incremental barycentric evaluation) */
    float dx0 = t->y1 - t->y2, dy0 = t->x2 - t->x1;
    float dx1 = t->y2 - t->y0, dy1 = t->x0 - t->x2;
    float sx = (float)x0 + 0.5f;
    float sy = (float)y0 + 0.5f;
    float w0_row = ((t->x2 - t->x1) * (sy - t->y1) - (t->y2 - t->y1) * (sx - t->x1)) * inv_a;
    float w1_row = ((t->x0 - t->x2) * (sy - t->y2) - (t->y0 - t->y2) * (sx - t->x2)) * inv_a;
    float dw0_dx = -dx0 * inv_a; /* (t->y2 - t->y1)*(-1) */
    float dw1_dx = -dx1 * inv_a;
    float dw0_dy =  dy0 * inv_a;
    float dw1_dy =  dy1 * inv_a;
    /* Recompute exact incremental slopes from formula:
       e(x,y) = (bx-ax)*(y-ay) - (by-ay)*(x-ax) => de/dx = -(by-ay), de/dy = (bx-ax) */
    dw0_dx = -(t->y2 - t->y1) * inv_a;
    dw1_dx = -(t->y0 - t->y2) * inv_a;
    dw0_dy =  (t->x2 - t->x1) * inv_a;
    dw1_dy =  (t->x0 - t->x2) * inv_a;

    float dz_dx = dw0_dx * (t->z0 - t->z2) + dw1_dx * (t->z1 - t->z2);
    u32 col = t->color;

    for (i32 y = y0; y <= y1; y++) {
        float w0 = w0_row;
        float w1 = w1_row;
        float z = t->z2 + w0 * (t->z0 - t->z2) + w1 * (t->z1 - t->z2);
        u32 *prow = g_px + (usize)y * (usize)g_stride;
        float *zrow = g_ws->zbuf + (usize)(y - vy) * (usize)vw - vx;
        for (i32 x = x0; x <= x1; x++) {
            if (w0 >= 0.0f && w1 >= 0.0f && (w0 + w1) <= 1.0f) {
                if (z < zrow[x]) {
                    zrow[x] = z;
                    prow[x] = col;
                }
            }
            w0 += dw0_dx;
            w1 += dw1_dx;
            z  += dz_dx;
        }
        w0_row += dw0_dy;
        w1_row += dw1_dy;
    }
}

static void draw_poly_band(i32 by0, i32 by1) {
    clear_band(by0, by1);
    u32 cnt = g_tri_cnt;
    const ScreenTri *tris = g_ws->tris;
    for (u32 i = 0; i < cnt; i++) {
        raster_tri_band(&tris[i], by0, by1);
    }
}

/* ---------------- Scene 2: Real-Time SDF Raymarcher ---------------- */
static inline float sdf_smin(float a, float b, float k) {
    float h = fclamp_b(0.5f + 0.5f * (b - a) / k, 0.0f, 1.0f);
    return b * (1.0f - h) + a * h - k * h * (1.0f - h);
}

static float sdf_map(Vec3 p, float t, i32 *out_mat) {
    /* Central rotating torus */
    Vec3 tp = rot_xy(p, t * 0.65f, t * 0.42f);
    float qx = a_sqrtf(tp.x * tp.x + tp.z * tp.z) - 1.15f;
    float d_torus = a_sqrtf(qx * qx + tp.y * tp.y) - 0.30f;

    /* Orbiting smooth-blended metaballs */
    float b0x = a_cosf(t * 1.15f) * 1.45f, b0y = a_sinf(t * 1.55f) * 0.55f, b0z = a_sinf(t * 1.15f) * 1.45f;
    float b1x = a_cosf(-t * 0.90f + 2.1f) * 1.35f, b1y = a_cosf(t * 1.30f) * 0.55f, b1z = a_sinf(-t * 0.90f + 2.1f) * 1.35f;
    float d_b0 = a_sqrtf((p.x - b0x) * (p.x - b0x) + (p.y - b0y) * (p.y - b0y) + (p.z - b0z) * (p.z - b0z)) - 0.48f;
    float d_b1 = a_sqrtf((p.x - b1x) * (p.x - b1x) + (p.y - b1y) * (p.y - b1y) + (p.z - b1z) * (p.z - b1z)) - 0.42f;
    float d_core = a_sqrtf(p.x * p.x + p.y * p.y + p.z * p.z) - 0.52f;

    float d_obj = sdf_smin(d_torus, d_core, 0.38f);
    d_obj = sdf_smin(d_obj, d_b0, 0.42f);
    d_obj = sdf_smin(d_obj, d_b1, 0.42f);

    float d_floor = p.y + 1.55f;
    if (d_floor < d_obj) {
        if (out_mat) *out_mat = 1;
        return d_floor;
    }
    if (out_mat) *out_mat = 2;
    return d_obj;
}

static Vec3 sdf_normal(Vec3 p, float t) {
    const float e = 0.008f;
    float dx = sdf_map(v3(p.x + e, p.y, p.z), t, NULL) - sdf_map(v3(p.x - e, p.y, p.z), t, NULL);
    float dy = sdf_map(v3(p.x, p.y + e, p.z), t, NULL) - sdf_map(v3(p.x, p.y - e, p.z), t, NULL);
    float dz = sdf_map(v3(p.x, p.y, p.z + e), t, NULL) - sdf_map(v3(p.x, p.y, p.z - e), t, NULL);
    return v3_norm(v3(dx, dy, dz));
}

static void draw_sdf_band(i32 by0, i32 by1) {
    i32 vx = g_vp_x, vy = g_vp_y, vw = g_vp_w, vh = g_vp_h;
    if (vw <= 0 || vh <= 0) return;
    i32 sx = g_sdf_step; if (sx < 1) sx = 1;
    i32 sy = (sx == 2) ? 2 : 1;
    float t = g_sdf_time;
    float dist = g_cam_dist * 0.92f;
    Vec3 ro = rot_xy(v3(0.0f, 0.45f, dist), g_cam_rx * 0.55f, g_cam_ry);
    Vec3 fwd = v3_norm(v3_mul(ro, -1.0f));
    Vec3 right = v3_norm(v3_cross(fwd, v3(0.0f, 1.0f, 0.0f)));
    Vec3 up = v3_cross(right, fwd);
    Vec3 ldir = v3_norm(v3(0.65f, 0.72f, 0.42f));
    float aspect = (float)vw / (float)(vh > 0 ? vh : 1);

    for (i32 y = by0; y < by1; y += sy) {
        float py = (1.0f - 2.0f * ((float)(y - vy) + 0.5f) / (float)vh);
        for (i32 x = vx; x < vx + vw; x += sx) {
            float px = (2.0f * ((float)(x - vx) + 0.5f) / (float)vw - 1.0f) * aspect;
            Vec3 rd = v3_norm(v3_add(v3_add(v3_mul(right, px * 0.78f), v3_mul(up, py * 0.78f)), fwd));

            float td = 0.0f;
            i32 mat = 0;
            bool hit = false;
            Vec3 hp = ro;
            for (int step = 0; step < 34; step++) {
                hp = v3_add(ro, v3_mul(rd, td));
                float d = sdf_map(hp, t, &mat);
                if (d < 0.018f) { hit = true; break; }
                td += d;
                if (td > 18.0f) break;
            }

            u32 rgb;
            if (!hit) {
                float g = fclamp_b(rd.y * 0.5f + 0.5f, 0.0f, 1.0f);
                rgb = pack_rgb_f(0.03f + g * 0.05f, 0.06f + g * 0.14f, 0.10f + g * 0.22f);
            } else {
                Vec3 n = sdf_normal(hp, t);
                float diff = fmaxf_b(0.0f, v3_dot(n, ldir));
                /* Soft shadow ray */
                float sh = 1.0f;
                float st = 0.08f;
                for (int k = 0; k < 10; k++) {
                    Vec3 sp = v3_add(hp, v3_mul(ldir, st));
                    float sd = sdf_map(sp, t, NULL);
                    if (sd < 0.01f) { sh = 0.25f; break; }
                    sh = fminf_b(sh, 0.25f + fclamp_b(sd * 3.5f / st, 0.0f, 0.75f));
                    st += fmaxf_b(0.08f, sd);
                    if (st > 5.0f) break;
                }
                Vec3 h = v3_norm(v3_sub(ldir, rd));
                float spec = fmaxf_b(0.0f, v3_dot(n, h));
                spec = spec * spec; spec = spec * spec; spec = spec * spec;
                float fres = 1.0f - fmaxf_b(0.0f, -v3_dot(n, rd));
                fres = fres * fres * fres;

                float r, g, b;
                if (mat == 1) {
                    i32 cx = (i32)(hp.x * 1.4f + 100.0f);
                    i32 cz = (i32)(hp.z * 1.4f + 100.0f);
                    bool chk = ((cx ^ cz) & 1) != 0;
                    float base = chk ? 0.18f : 0.06f;
                    r = base * (0.25f + diff * sh * 0.9f) + fres * 0.10f;
                    g = (base + 0.04f) * (0.25f + diff * sh * 0.95f) + fres * 0.22f;
                    b = (base + 0.06f) * (0.28f + diff * sh * 1.05f) + fres * 0.30f;
                } else {
                    float w = 0.5f + 0.5f * a_sinf(hp.x * 1.6f + t);
                    float br = 0.26f + w * 0.48f;
                    float bg = 0.72f - w * 0.14f;
                    float bb = 0.34f + (1.0f - w) * 0.52f;
                    r = br * (0.14f + diff * sh * 0.85f) + spec * 0.75f + fres * 0.18f;
                    g = bg * (0.16f + diff * sh * 0.90f) + spec * 0.82f + fres * 0.42f;
                    b = bb * (0.18f + diff * sh * 0.92f) + spec * 0.88f + fres * 0.56f;
                }
                float fog = fclamp_b((td - 5.0f) / 13.0f, 0.0f, 1.0f);
                r = r * (1.0f - fog) + 0.03f * fog;
                g = g * (1.0f - fog) + 0.06f * fog;
                b = b * (1.0f - fog) + 0.10f * fog;
                rgb = pack_rgb_f(r, g, b);
            }

            for (i32 dy = 0; dy < sy && y + dy < by1; dy++) {
                u32 *row = g_px + (usize)(y + dy) * (usize)g_stride + (usize)x;
                for (i32 dx = 0; dx < sx && x + dx < vx + vw; dx++) {
                    row[dx] = rgb;
                }
            }
        }
    }
}

/* ---------------- SMP worker thread ---------------- */
static void bench_worker_entry(u64 idx) {
    if (idx >= B3D_MAX_WORKERS) sys_exit(0);
    WorkerSlot *ws = &g_workers[idx];
    for (;;) {
        u64 bits = 0;
        if (sys_notify_wait(ws->start_ntf, &bits) != OLIVE_OK) break;
        if (g_w_stop) break;
        if (g_w_mode == 1U) draw_sdf_band(ws->y0, ws->y1);
        else draw_poly_band(ws->y0, ws->y1);
        sys_notify_signal(ws->done_ntf, 1ULL);
    }
    sys_exit(0);
}

static void start_workers(void) {
    u32 want = 3;
    if (g_sys.cpu_count >= 2 && g_sys.cpu_count - 1 < want) want = g_sys.cpu_count - 1;
    if (g_sys.cpu_count < 2) want = 0;
    g_worker_cnt = 0;
    for (u32 i = 0; i < want; i++) {
        i64 sn = sys_notify_create();
        i64 dn = sys_notify_create();
        if (sn <= 0 || dn <= 0) {
            if (sn > 0) sys_cap_close((u32)sn);
            if (dn > 0) sys_cap_close((u32)dn);
            break;
        }
        g_workers[i].start_ntf = (u32)sn;
        g_workers[i].done_ntf  = (u32)dn;
        u64 stack_top = (u64)(usize)(g_ws->worker_stacks[i] + B3D_STACK_BYTES);
        u32 tcap = 0;
        if (sys_thread_create(bench_worker_entry, stack_top, (u64)i, &tcap) != OLIVE_OK || tcap == 0) {
            sys_cap_close((u32)sn);
            sys_cap_close((u32)dn);
            g_workers[i].start_ntf = 0;
            g_workers[i].done_ntf  = 0;
            break;
        }
        g_workers[i].thr_cap = tcap;
        g_workers[i].active = true;
        g_worker_cnt++;
    }
}

static void stop_workers(void) {
    g_w_stop = 1;
    for (u32 i = 0; i < B3D_MAX_WORKERS; i++) {
        if (g_workers[i].active && g_workers[i].start_ntf) {
            sys_notify_signal(g_workers[i].start_ntf, 1ULL);
        }
    }
    for (u32 i = 0; i < B3D_MAX_WORKERS; i++) {
        if (g_workers[i].active) {
            sys_thread_join(g_workers[i].thr_cap);
            sys_cap_close(g_workers[i].thr_cap);
            sys_cap_close(g_workers[i].start_ntf);
            sys_cap_close(g_workers[i].done_ntf);
            g_workers[i].active = false;
            g_workers[i].thr_cap = 0;
            g_workers[i].start_ntf = 0;
            g_workers[i].done_ntf = 0;
        }
    }
    g_worker_cnt = 0;
    g_w_stop = 0;
}

static void run_bands_parallel(u32 mode) {
    i32 vy = g_vp_y, vh = g_vp_h;
    if (vh <= 0) return;
    g_w_mode = mode;
    u32 n_helpers = (g_use_mt && g_worker_cnt > 0) ? g_worker_cnt : 0;
    u32 n_threads = n_helpers + 1;
    for (u32 i = 0; i < n_helpers; i++) {
        i32 y0 = vy + (vh * (i32)i) / (i32)n_threads;
        i32 y1 = vy + (vh * (i32)(i + 1)) / (i32)n_threads;
        g_workers[i].y0 = y0;
        g_workers[i].y1 = y1;
        sys_notify_signal(g_workers[i].start_ntf, 1ULL);
    }
    i32 my0 = vy + (vh * (i32)n_helpers) / (i32)n_threads;
    i32 my1 = vy + vh;
    if (mode == 1U) draw_sdf_band(my0, my1);
    else draw_poly_band(my0, my1);

    for (u32 i = 0; i < n_helpers; i++) {
        u64 bits = 0;
        sys_notify_wait(g_workers[i].done_ntf, &bits);
    }
}

/* ---------------- Triangle emitter ---------------- */
static void push_tri_3d(Vec3 a, Vec3 b, Vec3 c, float br, float bg, float bb, float spec_pow) {
    if (g_tri_cnt >= B3D_MAX_TRIS) return;
    /* Transform into camera space */
    Vec3 ca = rot_xy(a, g_cam_rx, g_cam_ry);
    Vec3 cb = rot_xy(b, g_cam_rx, g_cam_ry);
    Vec3 cc = rot_xy(c, g_cam_rx, g_cam_ry);
    ca.z -= g_cam_dist;
    cb.z -= g_cam_dist;
    cc.z -= g_cam_dist;
    /* Near-plane clip */
    if (ca.z > -0.35f || cb.z > -0.35f || cc.z > -0.35f) return;

    Vec3 ab = v3_sub(cb, ca);
    Vec3 ac = v3_sub(cc, ca);
    Vec3 n = v3_cross(ab, ac);
    /* Backface cull in camera space (camera looks toward -Z from origin) */
    if (!g_wireframe && v3_dot(n, ca) >= 0.0f) return;
    n = v3_norm(n);

    float fov = (float)g_vp_h * 0.92f;
    float cx = (float)g_vp_x + (float)g_vp_w * 0.5f;
    float cy = (float)g_vp_y + (float)g_vp_h * 0.52f;
    float ia = 1.0f / (-ca.z);
    float ib = 1.0f / (-cb.z);
    float ic = 1.0f / (-cc.z);

    ScreenTri *t = &g_ws->tris[g_tri_cnt];
    t->x0 = cx + ca.x * fov * ia; t->y0 = cy - ca.y * fov * ia; t->z0 = -ca.z;
    t->x1 = cx + cb.x * fov * ib; t->y1 = cy - cb.y * fov * ib; t->z1 = -cb.z;
    t->x2 = cx + cc.x * fov * ic; t->y2 = cy - cc.y * fov * ic; t->z2 = -cc.z;

    i32 vy0 = g_vp_y, vy1 = g_vp_y + g_vp_h - 1;
    i32 miny = (i32)fminf_b(t->y0, fminf_b(t->y1, t->y2));
    i32 maxy = (i32)(fmaxf_b(t->y0, fmaxf_b(t->y1, t->y2)) + 1.0f);
    if (maxy < vy0 || miny > vy1) return;
    t->min_y = miny < vy0 ? vy0 : miny;
    t->max_y = maxy > vy1 ? vy1 : maxy;

    Vec3 mid = v3_mul(v3_add(v3_add(ca, cb), cc), 1.0f / 3.0f);
    mid.z += g_cam_dist;
    t->color = shade_tri_color(n, mid, br, bg, bb, spec_pow, g_time);
    g_tri_cnt++;
}

static void push_quad_3d(Vec3 a, Vec3 b, Vec3 c, Vec3 d, float br, float bg, float bb, float sp) {
    push_tri_3d(a, b, c, br, bg, bb, sp);
    push_tri_3d(a, c, d, br, bg, bb, sp);
}

static void emit_box(Vec3 center, Vec3 half, float rx, float ry, float br, float bg, float bb) {
    static const i8 signs[8][3] = {
        {-1,-1,-1},{ 1,-1,-1},{ 1, 1,-1},{-1, 1,-1},
        {-1,-1, 1},{ 1,-1, 1},{ 1, 1, 1},{-1, 1, 1},
    };
    static const u8 faces[6][4] = {
        {4,5,6,7}, {1,0,3,2}, {5,1,2,6}, {0,4,7,3}, {7,6,2,3}, {0,1,5,4},
    };
    Vec3 v[8];
    for (int i = 0; i < 8; i++) {
        Vec3 lp = v3(signs[i][0] * half.x, signs[i][1] * half.y, signs[i][2] * half.z);
        v[i] = v3_add(center, rot_xy(lp, rx, ry));
    }
    for (int f = 0; f < 6; f++) {
        push_quad_3d(v[faces[f][0]], v[faces[f][1]], v[faces[f][2]], v[faces[f][3]], br, bg, bb, 16.0f);
    }
}

static void emit_octahedron(Vec3 center, float rad, float rx, float ry, float br, float bg, float bb) {
    Vec3 v[6] = {
        v3( rad, 0, 0), v3(-rad, 0, 0),
        v3(0,  rad, 0), v3(0, -rad, 0),
        v3(0, 0,  rad), v3(0, 0, -rad),
    };
    for (int i = 0; i < 6; i++) v[i] = v3_add(center, rot_xy(v[i], rx, ry));
    static const u8 f[8][3] = {
        {0,2,4},{4,2,1},{1,2,5},{5,2,0},
        {4,3,0},{1,3,4},{5,3,1},{0,3,5},
    };
    for (int i = 0; i < 8; i++) {
        push_tri_3d(v[f[i][0]], v[f[i][1]], v[f[i][2]], br, bg, bb, 20.0f);
    }
}

static Vec3 torus_knot_pt(float u, float R, float r) {
    float cu = a_cosf(u), su = a_sinf(u);
    float c3 = a_cosf(1.5f * u), s3 = a_sinf(1.5f * u);
    float rr = R + r * c3;
    return v3(rr * cu, r * s3, rr * su);
}

static void build_scene_crystal(void) {
    int seg_u = (g_stress == 0) ? 48 : (g_stress == 1 ? 76 : 112);
    int seg_v = (g_stress == 0) ? 10 : (g_stress == 1 ? 14 : 20);
    const float R = 1.25f, r = 0.48f, tube = 0.25f;
    const float rot_a = g_time * 0.55f, rot_b = g_time * 0.35f;

    for (int i = 0; i < seg_u; i++) {
        float u0 = (6.28318530f * 2.0f * (float)i) / (float)seg_u;
        float u1 = (6.28318530f * 2.0f * (float)(i + 1)) / (float)seg_u;
        Vec3 c0 = torus_knot_pt(u0, R, r);
        Vec3 c1 = torus_knot_pt(u1, R, r);
        Vec3 t0 = v3_norm(v3_sub(torus_knot_pt(u0 + 0.02f, R, r), c0));
        Vec3 t1 = v3_norm(v3_sub(torus_knot_pt(u1 + 0.02f, R, r), c1));
        Vec3 n0 = v3_norm(v3_cross(t0, v3(0.0f, 1.0f, 0.0f)));
        Vec3 b0 = v3_cross(t0, n0);
        Vec3 n1 = v3_norm(v3_cross(t1, v3(0.0f, 1.0f, 0.0f)));
        Vec3 b1 = v3_cross(t1, n1);

        float hu = 0.5f + 0.5f * a_sinf(u0 * 1.5f + g_time * 1.4f);
        float br = 0.22f + hu * 0.62f;
        float bg = 0.72f - hu * 0.10f;
        float bb = 0.36f + (1.0f - hu) * 0.48f;

        for (int j = 0; j < seg_v; j++) {
            float v0 = (6.28318530f * (float)j) / (float)seg_v;
            float v1 = (6.28318530f * (float)(j + 1)) / (float)seg_v;
            float cv0 = a_cosf(v0) * tube, sv0 = a_sinf(v0) * tube;
            float cv1 = a_cosf(v1) * tube, sv1 = a_sinf(v1) * tube;

            Vec3 p00 = rot_xy(v3_add(c0, v3_add(v3_mul(n0, cv0), v3_mul(b0, sv0))), rot_a, rot_b);
            Vec3 p01 = rot_xy(v3_add(c0, v3_add(v3_mul(n0, cv1), v3_mul(b0, sv1))), rot_a, rot_b);
            Vec3 p10 = rot_xy(v3_add(c1, v3_add(v3_mul(n1, cv0), v3_mul(b1, sv0))), rot_a, rot_b);
            Vec3 p11 = rot_xy(v3_add(c1, v3_add(v3_mul(n1, cv1), v3_mul(b1, sv1))), rot_a, rot_b);
            push_quad_3d(p00, p10, p11, p01, br, bg, bb, 22.0f);
        }
    }

    /* Inner counter-rotating golden olive core */
    emit_octahedron(v3(0.0f, 0.0f, 0.0f), 0.62f, -g_time * 1.1f, -g_time * 0.85f, 0.92f, 0.74f, 0.28f);
    emit_octahedron(v3(0.0f, 0.0f, 0.0f), 0.42f,  g_time * 1.6f,  g_time * 1.2f,  0.42f, 0.92f, 0.78f);

    /* Subtle reflective floor tiles below the crystal */
    for (int gz = -2; gz <= 2; gz++) {
        for (int gx = -2; gx <= 2; gx++) {
            float x0 = (float)gx * 0.95f - 0.45f, x1 = x0 + 0.90f;
            float z0 = (float)gz * 0.95f - 0.45f, z1 = z0 + 0.90f;
            float fy = -1.78f;
            bool ck = ((gx + gz) & 1) == 0;
            push_quad_3d(v3(x0, fy, z1), v3(x1, fy, z1), v3(x1, fy, z0), v3(x0, fy, z0),
                         ck ? 0.14f : 0.07f, ck ? 0.24f : 0.12f, ck ? 0.26f : 0.15f, 8.0f);
        }
    }
}

static void build_scene_storm(void) {
    int count = (g_stress == 0) ? 72 : (g_stress == 1 ? 140 : 240);
    /* Central glowing emerald crystal */
    emit_octahedron(v3(0.0f, 0.0f, 0.0f), 0.78f, g_time * 0.9f, g_time * 0.7f, 0.56f, 0.94f, 0.42f);

    for (int i = 0; i < count; i++) {
        float fi = (float)i;
        float ring = 1.25f + (float)(i % 6) * 0.36f;
        float ang = fi * 0.6180339f * 6.2831853f + g_time * (0.45f + (float)(i % 5) * 0.12f);
        float yy = a_sinf(ang * 1.5f + fi * 0.4f) * (0.85f + (float)(i % 3) * 0.35f);
        Vec3 pos = v3(a_cosf(ang) * ring, yy, a_sinf(ang) * ring);
        float sz = 0.13f + (float)(i % 4) * 0.045f;
        float hue = 0.5f + 0.5f * a_sinf(fi * 0.27f + g_time);
        float r = 0.25f + hue * 0.70f;
        float g = 0.45f + (1.0f - hue) * 0.48f;
        float b = 0.32f + 0.55f * (0.5f + 0.5f * a_cosf(fi * 0.33f));
        if ((i & 1) == 0) {
            emit_octahedron(pos, sz, g_time * 1.8f + fi, g_time * 1.2f + fi * 0.5f, r, g, b);
        } else {
            emit_box(pos, v3(sz * 0.72f, sz * 0.72f, sz * 0.72f),
                     g_time * 1.4f + fi, -g_time * 1.1f + fi, r, g, b);
        }
    }
}

static void build_scene_xe_hw(void) {
    /* Stylized Intel Xe-LP GPU Package + 24 Live Pulsing Execution Units (6x4 grid) */
    emit_box(v3(0.0f, -0.58f, 0.0f), v3(2.45f, 0.10f, 1.85f), 0.0f, 0.0f, 0.10f, 0.22f, 0.26f); /* PCB */
    emit_box(v3(0.0f, -0.44f, 0.0f), v3(1.95f, 0.06f, 1.42f), 0.0f, 0.0f, 0.24f, 0.32f, 0.38f); /* Silicon die */

    float load_boost = (g_hw_pulse > 0) ? ((float)g_hw_pulse / 100.0f) : 0.0f;
    u32 eu_total = (g_gpu.eu_count >= 16 && g_gpu.eu_count <= 96) ? g_gpu.eu_count : 24U;
    float clock_ratio = (g_gpu.gt_mhz_max > 0)
        ? fclamp_b((float)g_gpu.gt_mhz_cur / (float)g_gpu.gt_mhz_max, 0.2f, 1.0f)
        : 0.55f;

    int idx = 0;
    for (int rz = 0; rz < 4; rz++) {
        for (int cx = 0; cx < 6; cx++) {
            float x = ((float)cx - 2.5f) * 0.58f;
            float z = ((float)rz - 1.5f) * 0.58f;
            float wave = 0.5f + 0.5f * a_sinf(g_time * 3.8f + (float)cx * 0.72f + (float)rz * 0.95f);
            float h = 0.16f + (0.28f * clock_ratio + 0.45f * load_boost) * (0.4f + 0.6f * wave);
            float r = 0.18f + wave * 0.28f + load_boost * 0.42f;
            float g = 0.58f + clock_ratio * 0.32f + load_boost * 0.22f;
            float b = 0.88f - load_boost * 0.36f;
            if ((u32)idx >= eu_total) { r = 0.18f; g = 0.22f; b = 0.26f; h = 0.08f; }
            emit_box(v3(x, -0.38f + h, z), v3(0.21f, h, 0.21f), 0.0f, 0.0f, r, g, b);
            idx++;
        }
    }

    /* Orbiting memory-bus crystals representing BCS0 PPGTT transfers */
    int bus_n = (g_stress == 0) ? 8 : (g_stress == 1 ? 14 : 22);
    for (int i = 0; i < bus_n; i++) {
        float a = g_time * (1.8f + load_boost * 2.2f) + (6.2831853f * (float)i) / (float)bus_n;
        Vec3 bp = v3(a_cosf(a) * 2.35f, 0.45f + a_sinf(a * 2.0f) * 0.28f, a_sinf(a) * 1.95f);
        emit_octahedron(bp, 0.11f + load_boost * 0.05f, g_time * 2.5f, a,
                        0.96f, 0.78f - load_boost * 0.20f, 0.28f + load_boost * 0.50f);
    }
}

/* ---------------- Floating particle stars overlay ---------------- */
static void draw_particles_overlay(i32 vx, i32 vy, i32 vw, i32 vh) {
    float fov = (float)vh * 0.92f;
    float cx = (float)vx + (float)vw * 0.5f;
    float cy = (float)vy + (float)vh * 0.52f;
    for (int i = 0; i < B3D_PARTICLES; i++) {
        float fi = (float)i;
        float a = fi * 2.39996f + g_time * (0.18f + (float)(i % 3) * 0.07f);
        float rr = 2.6f + (float)(i % 11) * 0.34f;
        float py = a_sinf(fi * 1.37f + g_time * 0.3f) * 2.1f;
        Vec3 p = rot_xy(v3(a_cosf(a) * rr, py, a_sinf(a) * rr), g_cam_rx * 0.5f, g_cam_ry * 0.5f);
        p.z -= g_cam_dist + 0.5f;
        if (p.z > -0.5f) continue;
        i32 sx = (i32)(cx + p.x * fov / (-p.z));
        i32 sy = (i32)(cy - p.y * fov / (-p.z));
        if (sx >= vx + 1 && sx < vx + vw - 1 && sy >= vy + 1 && sy < vy + vh - 1) {
            u32 c = (i % 3 == 0) ? 0xFF8BE27AU : ((i % 3 == 1) ? 0xFFF2C96BU : 0xFF68CBE8U);
            vp_put_px(sx, sy, c);
            if ((i & 3) == 0) {
                vp_put_px(sx + 1, sy, c);
                vp_put_px(sx, sy + 1, c);
            }
        }
    }
}

/* ---------------- Hardware telemetry & BCS0 push ---------------- */
static void poll_gpu_info(u64 now_ns, bool force) {
    if (!g_shm->has_sysinfo) return;
    if (!force && now_ns - g_last_gpu_poll_ns < 250000000ULL) return;
    g_last_gpu_poll_ns = now_ns;
    OliveGpuInfo gi;
    a_memset(&gi, 0, sizeof(gi));
    if (sys_gpu_info(APP_CAP_SYSINFO, &gi) == OLIVE_OK) {
        a_memcpy(&g_gpu, &gi, sizeof(gi));
        if (g_gpu.gt_mhz_cur > g_peak_gt_mhz) g_peak_gt_mhz = g_gpu.gt_mhz_cur;
    }
}

static void trigger_xe_blit_burst(u64 now_ns) {
    if (!g_shm->has_sysinfo) return;
    OliveGpuBenchResult res;
    a_memset(&res, 0, sizeof(res));
    if (sys_gpu_ctl(APP_CAP_SYSINFO, OLIVE_GPU_OP_BLIT_BENCH, (u64)&res, 0) == OLIVE_OK) {
        a_memcpy(&g_last_blit, &res, sizeof(res));
        g_has_blit_res = true;
        g_hw_pulse = 100U;
        g_last_blit_ns = now_ns;
        OliveGpuRcsBench rres;
        a_memset(&rres, 0, sizeof(rres));
        if (sys_gpu_ctl(APP_CAP_SYSINFO, OLIVE_GPU_OP_RCS_BENCH, (u64)&rres, 0) == OLIVE_OK) {
            a_memcpy(&g_last_rcs, &rres, sizeof(rres));
            g_has_rcs_res = true;
        }
        poll_gpu_info(now_ns, true);
    }
}

/* ---------------- Automated 4-stage benchmark ---------------- */
static void start_benchmark(u64 now_ns) {
    a_memset(&g_result, 0, sizeof(g_result));
    g_show_results = false;
    g_bench_running = true;
    g_bench_stage = 0;
    g_cur_scene = 0;
    g_stage_start_ns = now_ns;
    g_stage_frames = 0;
    g_stage_tris = 0;
    g_stage_pix = 0;
    g_stage_blits = 0;
    g_paused = false;
    g_wireframe = 0;
    g_cam_rx = 0.38f; g_cam_ry = 0.55f; g_cam_dist = 5.4f;
    app_request_redraw();
}

static void finish_stage(u64 now_ns) {
    u64 dt_ns = now_ns - g_stage_start_ns;
    if (dt_ns < 100000000ULL) dt_ns = 100000000ULL;
    u32 fps = (u32)(((u64)g_stage_frames * 1000000000ULL) / dt_ns);
    u32 ktris = (u32)((g_stage_tris * 1000000ULL) / dt_ns);
    u32 mpix = (u32)((g_stage_pix * 1000ULL) / dt_ns);

    if (g_bench_stage == 0) {
        g_result.crystal_fps = fps;
        g_result.crystal_ktris = ktris;
    } else if (g_bench_stage == 1) {
        g_result.storm_fps = fps;
        g_result.storm_ktris = ktris;
    } else if (g_bench_stage == 2) {
        g_result.sdf_fps = fps;
        g_result.sdf_mpix = mpix;
    } else if (g_bench_stage == 3) {
        g_result.hw_fill_mbs = g_last_blit.fill_mb_s;
        g_result.hw_copy_mbs = g_last_blit.copy_mb_s;
        g_result.hw_engine   = g_last_blit.hw_engine;
        g_result.hw_verified = g_last_blit.verified;
        g_result.peak_gt_mhz = g_peak_gt_mhz > 0 ? g_peak_gt_mhz : g_gpu.gt_mhz_cur;
        u32 s3d = g_result.crystal_fps * 18U + g_result.storm_fps * 24U + g_result.sdf_fps * 40U;
        u32 shw = (g_result.hw_fill_mbs + g_result.hw_copy_mbs) / 8U;
        g_result.total_score = s3d + shw;
        g_result.done = true;
        g_bench_running = false;
        g_show_results = true;
        app_toast("Olive Xe 3D Benchmark complete!");
        return;
    }

    g_bench_stage++;
    g_cur_scene = g_bench_stage;
    g_stage_start_ns = now_ns;
    g_stage_frames = 0;
    g_stage_tris = 0;
    g_stage_pix = 0;
    g_stage_blits = 0;
}

/* ---------------- App Callbacks ---------------- */
static void bench3d_init(void) {
    a_memset(&g_sys, 0, sizeof(g_sys));
    a_memset(&g_gpu, 0, sizeof(g_gpu));
    a_memset(&g_last_blit, 0, sizeof(g_last_blit));
    a_memset(&g_result, 0, sizeof(g_result));
    a_memset(g_spark, 0, sizeof(g_spark));
    if (g_shm->has_sysinfo) {
        sys_sysinfo(APP_CAP_SYSINFO, &g_sys);
        sys_gpu_info(APP_CAP_SYSINFO, &g_gpu);
        g_peak_gt_mhz = g_gpu.gt_mhz_cur;
    }

    g_ws_sz = (sizeof(BenchWs) + 4095U) & ~4095ULL;
    i64 vmo = sys_vmo_create(g_ws_sz);
    if (vmo > 0) {
        u64 va = 0;
        if (sys_vmo_map((u32)vmo, 0, VMO_PROT_READ | VMO_PROT_WRITE, &va) == OLIVE_OK) {
            g_ws_vmo = (u32)vmo;
            g_ws_va = va;
            g_ws = (BenchWs *)va;
            a_memset(g_ws, 0, g_ws_sz);
            start_workers();
        } else {
            sys_cap_close((u32)vmo);
        }
    }
    if (g_shm && u_strcmp(g_shm->open_arg, "sdf") == 0) {
        g_cur_scene = 2;
    }
    g_last_ns = sys_get_time_ns();
    g_fps_win_ns = g_last_ns;
    app_set_tick(16);
}

static void bench3d_on_close(void) {
    stop_workers();
    if (g_ws_va && g_ws_sz) {
        sys_vmo_unmap(g_ws_va, g_ws_sz);
        g_ws_va = 0;
    }
    if (g_ws_vmo) {
        sys_cap_close(g_ws_vmo);
        g_ws_vmo = 0;
    }
    g_ws = NULL;
}

static void bench3d_tick(u64 now_ns) {
    if (g_last_ns == 0) g_last_ns = now_ns;
    u64 dt_ns = now_ns - g_last_ns;
    g_last_ns = now_ns;
    if (dt_ns > 100000000ULL) dt_ns = 16666666ULL;

    if (!g_paused) {
        float dt = (float)dt_ns * 1e-9f;
        g_time += dt;
        if (!g_dragging) {
            g_cam_ry += dt * (g_cur_scene == 3 ? 0.48f : 0.24f);
        }
    }
    if (g_hw_pulse > 4U) g_hw_pulse -= 4U;
    else g_hw_pulse = 0;

    poll_gpu_info(now_ns, false);

    /* Actively push real Gen12 BCS0 blitter workloads in Scene 3 or Benchmark Stage 4 */
    if ((g_cur_scene == 3 || (g_bench_running && g_bench_stage == 3)) &&
        now_ns - g_last_blit_ns >= 1100000000ULL) {
        if (!g_bench_running || g_stage_blits < 2) {
            trigger_xe_blit_burst(now_ns);
            g_stage_blits++;
        }
    }

    if (g_bench_running && (now_ns - g_stage_start_ns >= B3D_BENCH_STAGE_NS)) {
        finish_stage(now_ns);
    }

    app_request_redraw();
}

static void draw_pill(i32 x, i32 y, i32 w, i32 h, const char *label, bool active, u32 col) {
    u32 bg = active ? col : g_th->card_bg;
    u32 fg = active ? 0xFF0E1412U : g_th->text_secondary;
    agfx_fill_rrect(x, y, w, h, 7, bg);
    if (!active) agfx_stroke_rrect(x, y, w, h, 7, g_th->border_subtle);
    agfx_draw_text_center(&g_font_ui12, (ARect){ x, y, w, h }, label, fg);
}

static void draw_stat_row(i32 x, i32 y, i32 w, const char *k, const char *v, u32 vcol) {
    agfx_draw_text(&g_font_ui12, x, y, k, g_th->text_muted);
    i32 vw = agfx_text_w(&g_font_mono13, v);
    agfx_draw_text(&g_font_mono13, x + w - vw, y - 1, v, vcol);
}

static void bench3d_draw(i32 w, i32 h) {
    u64 t0 = sys_get_time_ns();
    agfx_fill_rect(0, 0, w, h, g_th->win_bg);

    i32 pad = 12;
    i32 side_w = (w >= 900) ? 248 : 226;
    i32 ctrl_h = 46;
    i32 vpw = w - side_w - pad * 3;
    i32 vph = h - ctrl_h - pad * 3;
    if (vpw > B3D_MAX_VP_W) vpw = B3D_MAX_VP_W;
    if (vph > B3D_MAX_VP_H) vph = B3D_MAX_VP_H;
    if (vpw < 200) vpw = 200;
    if (vph < 160) vph = 160;

    g_vp_x = pad;
    g_vp_y = pad;
    g_vp_w = vpw;
    g_vp_h = vph;
    g_vp_rect = (ARect){ pad, pad, vpw, vph };

    /* 1. Render 3D viewport across SMP worker bands */
    u32 tris_drawn = 0;
    if (g_ws) {
        if (g_cur_scene == 2) {
            g_sdf_time = g_time;
            g_sdf_step = (g_stress == 2) ? 1 : 2;
            run_bands_parallel(1U);
            if (!g_logged_sdf_mt && g_worker_cnt > 0 && g_use_mt) {
                g_logged_sdf_mt = true;
                u_print("[BENCH3D] SDF multi-thread frame OK\n");
            }
        } else {
            g_tri_cnt = 0;
            if (g_cur_scene == 0) build_scene_crystal();
            else if (g_cur_scene == 1) build_scene_storm();
            else build_scene_xe_hw();
            tris_drawn = g_tri_cnt;
            run_bands_parallel(0U);
            draw_particles_overlay(pad, pad, vpw, vph);
        }
    }
    agfx_stroke_rrect(pad, pad, vpw, vph, 10, g_th->border_subtle);

    /* Viewport corner badge */
    static const char *s_names[4] = {
        "1: Olive Crystal Core",
        "2: Geometry Storm",
        "3: Raymarched SDF Shader",
        "4: Intel Xe-LP HW Push",
    };
    agfx_fill_rrect(pad + 10, pad + 10, 224, 26, 7, 0xCC0D1318U);
    agfx_draw_text(&g_font_ui12, pad + 20, pad + 16, s_names[g_cur_scene & 3U], 0xFFE6F2ECU);
    agfx_fill_rrect(pad + 10, pad + vph - 26, 206, 19, 5, 0xAA0D1318U);
    agfx_draw_text(&g_font_ui12, pad + 18, pad + vph - 23, "Drag: Orbit  Scroll: Zoom  B: Bench", 0xFFAAB8C2U);

    /* Active Benchmark progress banner */
    if (g_bench_running) {
        u64 elapsed = (t0 >= g_stage_start_ns) ? (t0 - g_stage_start_ns) : 0;
        float pct = fclamp_b(((float)g_bench_stage + (float)elapsed / (float)B3D_BENCH_STAGE_NS) / 4.0f, 0.0f, 1.0f);
        i32 bw = vpw - 120;
        i32 bx = pad + 60, by = pad + vph - 62;
        agfx_fill_rrect(bx, by, bw, 28, 8, 0xDC0D1318U);
        agfx_fill_rrect(bx + 4, by + 4, (i32)((float)(bw - 8) * pct), 20, 6, 0xFF7FD16AU);
        char prog[64]; usize pp = 0;
        a_append(prog, &pp, sizeof(prog), "Benchmarking Stage ");
        pp += a_fmt_u64(prog + pp, sizeof(prog) - pp, g_bench_stage + 1);
        a_append(prog, &pp, sizeof(prog), "/4  (");
        pp += a_fmt_u64(prog + pp, sizeof(prog) - pp, (u64)(pct * 100.0f));
        a_append(prog, &pp, sizeof(prog), "%)");
        agfx_draw_text_center(&g_font_ui12, (ARect){ bx, by, bw, 28 }, prog, 0xFFFFFFFFU);
    }

    /* Results modal overlay */
    if (g_show_results && g_result.done) {
        i32 ow = vpw - 76; if (ow > 470) ow = 470;
        i32 oh = 286;
        i32 ox = pad + (vpw - ow) / 2;
        i32 oy = pad + (vph - oh) / 2;
        agfx_fill_rrect(ox, oy, ow, oh, 14, 0xEC10171EU);
        agfx_stroke_rrect(ox, oy, ow, oh, 14, 0xFF7FD16AU);
        agfx_draw_text(&g_font_ui14, ox + 20, oy + 16, "Olive Xe 3D Benchmark Results", 0xFFEAF6EEU);

        char num[40];
        i32 ry = oy + 52, rw = ow - 40;
        a_fmt_u64(num, sizeof(num), g_result.crystal_fps);
        draw_stat_row(ox + 20, ry, rw, "Stage 1 — Crystal Core (FPS)", num, 0xFF8BE27AU); ry += 24;
        a_fmt_u64(num, sizeof(num), g_result.storm_fps);
        draw_stat_row(ox + 20, ry, rw, "Stage 2 — Geometry Storm (FPS)", num, 0xFF8BE27AU); ry += 24;
        a_fmt_u64(num, sizeof(num), g_result.sdf_fps);
        draw_stat_row(ox + 20, ry, rw, "Stage 3 — SDF Raymarch (FPS)", num, 0xFF68CBE8U); ry += 24;

        usize np = 0; num[0] = 0;
        np += a_fmt_u64(num + np, sizeof(num) - np, g_result.hw_fill_mbs);
        a_append(num, &np, sizeof(num), " / ");
        np += a_fmt_u64(num + np, sizeof(num) - np, g_result.hw_copy_mbs);
        a_append(num, &np, sizeof(num), " MB/s");
        draw_stat_row(ox + 20, ry, rw, "Stage 4 — BCS0 Fill/Copy", num, 0xFFF2C96BU); ry += 24;

        draw_stat_row(ox + 20, ry, rw, "Hardware Engine",
                      g_result.hw_engine ? "Intel Xe Gen12 BCS0" : "CPU SW Fallback",
                      g_result.hw_engine ? 0xFF8BE27AU : 0xFFAAB8C2U); ry += 26;

        agfx_hline(ox + 20, ry, rw, 0x44FFFFFFU); ry += 12;
        agfx_draw_text(&g_font_ui14, ox + 20, ry + 6, "COMPOSITE SCORE", 0xFFB8C9D4U);
        a_fmt_u64(num, sizeof(num), g_result.total_score);
        i32 sw = agfx_text_w(&g_font_ui14, num);
        agfx_draw_text(&g_font_ui14, ox + ow - 20 - sw, ry + 6, num, 0xFFF2C96BU);

        g_btn_close_res = (ARect){ ox + ow - 116, oy + oh - 44, 96, 30 };
        draw_pill(g_btn_close_res.x, g_btn_close_res.y, g_btn_close_res.w, g_btn_close_res.h,
                  "Close", true, 0xFF7FD16AU);
    }

    /* 2. Bottom control toolbar */
    i32 cy = pad * 2 + vph;
    i32 bx = pad;
    static const char *slbl[4] = { "1 Crystal", "2 Storm", "3 SDF", "4 Xe HW" };
    i32 sw_btn = 78;
    for (int i = 0; i < 4; i++) {
        g_btn_scene[i] = (ARect){ bx, cy + 7, sw_btn, 32 };
        draw_pill(bx, cy + 7, sw_btn, 32, slbl[i], g_cur_scene == (u32)i, g_th->accent);
        bx += sw_btn + 6;
    }
    bx += 6;
    g_btn_run = (ARect){ bx, cy + 7, 94, 32 };
    draw_pill(bx, cy + 7, 94, 32, g_bench_running ? "Running..." : "Run Bench", true,
              g_bench_running ? 0xFFF2C96BU : 0xFF7FD16AU);
    bx += 100;

    char mt_lbl[16]; usize mp = 0; mt_lbl[0] = 0;
    a_append(mt_lbl, &mp, sizeof(mt_lbl), "MT ");
    mp += a_fmt_u64(mt_lbl + mp, sizeof(mt_lbl) - mp, (g_use_mt ? g_worker_cnt : 0) + 1);
    a_append(mt_lbl, &mp, sizeof(mt_lbl), "c");
    g_btn_mt = (ARect){ bx, cy + 7, 56, 32 };
    draw_pill(bx, cy + 7, 56, 32, mt_lbl, g_use_mt && g_worker_cnt > 0, g_th->info);
    bx += 62;

    static const char *st_lbl[3] = { "1x", "2x", "4x" };
    g_btn_stress = (ARect){ bx, cy + 7, 42, 32 };
    draw_pill(bx, cy + 7, 42, 32, st_lbl[g_stress % 3U], g_stress > 0, g_th->warn);
    bx += 48;

    g_btn_wire = (ARect){ bx, cy + 7, 50, 32 };
    draw_pill(bx, cy + 7, 50, 32, "Wire", g_wireframe != 0, g_th->accent);

    /* 3. Frame timing bookkeeping */
    u64 t1 = sys_get_time_ns();
    u64 fus = (t1 >= t0) ? (t1 - t0) / 1000ULL : 1ULL;
    g_frame_us = (u32)fus;
    g_last_tris = tris_drawn;
    g_spark[g_spark_pos] = g_frame_us;
    g_spark_pos = (g_spark_pos + 1U) % B3D_SPARK_LEN;
    g_fps_frames++;
    if (g_bench_running) {
        g_stage_frames++;
        g_stage_tris += tris_drawn;
        g_stage_pix += (u64)vpw * (u64)vph;
    }
    if (t1 - g_fps_win_ns >= 500000000ULL) {
        u64 dt = t1 - g_fps_win_ns;
        g_fps = (u32)(((u64)g_fps_frames * 1000000000ULL) / dt);
        g_ktris_s = (u32)(((u64)g_fps * (u64)g_last_tris) / 1000ULL);
        g_mpix_s  = (u32)(((u64)g_fps * (u64)vpw * (u64)vph) / 1000000ULL);
        g_fps_frames = 0;
        g_fps_win_ns = t1;
    }

    /* 4. Right Telemetry Sidebar */
    i32 sx = pad * 2 + vpw;
    i32 sy = pad;
    i32 cw = side_w;

    /* FPS + Frame-Time Sparkline card */
    aui_card(sx, sy, cw, 126);
    agfx_draw_text(&g_font_ui12, sx + 14, sy + 10, "PERFORMANCE", g_th->text_muted);
    char fps_s[24]; a_fmt_u64(fps_s, sizeof(fps_s), g_fps);
    agfx_draw_text(&g_font_ui14, sx + 14, sy + 30, fps_s, g_th->accent);
    i32 fw = agfx_text_w(&g_font_ui14, fps_s);
    agfx_draw_text(&g_font_ui12, sx + 20 + fw, sy + 33, "FPS", g_th->text_secondary);

    char ms_s[32]; usize msp = 0; ms_s[0] = 0;
    msp += a_fmt_u64(ms_s + msp, sizeof(ms_s) - msp, g_frame_us / 1000U);
    a_append(ms_s, &msp, sizeof(ms_s), ".");
    msp += a_fmt_u64(ms_s + msp, sizeof(ms_s) - msp, (g_frame_us % 1000U) / 100U);
    a_append(ms_s, &msp, sizeof(ms_s), " ms");
    i32 msw = agfx_text_w(&g_font_mono13, ms_s);
    agfx_draw_text(&g_font_mono13, sx + cw - 14 - msw, sy + 31, ms_s, g_th->text_primary);

    /* Sparkline */
    i32 gx = sx + 14, gy = sy + 62, gw = cw - 28, gh = 50;
    agfx_fill_rrect(gx, gy, gw, gh, 6, g_th->term_bg);
    u32 max_us = 33000;
    for (u32 i = 0; i < B3D_SPARK_LEN; i++) if (g_spark[i] > max_us) max_us = g_spark[i];
    for (u32 i = 0; i < B3D_SPARK_LEN; i++) {
        u32 idx = (g_spark_pos + i) % B3D_SPARK_LEN;
        i32 bh = (i32)(((u64)g_spark[idx] * (u64)(gh - 6)) / (u64)max_us);
        if (bh < 2 && g_spark[idx] > 0) bh = 2;
        if (bh > gh - 6) bh = gh - 6;
        i32 px = gx + 3 + (i32)((i * (u32)(gw - 6)) / B3D_SPARK_LEN);
        u32 bc = (g_spark[idx] < 17000) ? g_th->ok : ((g_spark[idx] < 34000) ? g_th->warn : g_th->danger);
        agfx_fill_rect(px, gy + gh - 3 - bh, 2, bh, bc);
    }
    sy += 136;

    /* 3D Pipeline card */
    aui_card(sx, sy, cw, 118);
    agfx_draw_text(&g_font_ui12, sx + 14, sy + 10, "3D PIPELINE", g_th->text_muted);
    char b[40];
    a_fmt_u64(b, sizeof(b), g_last_tris);
    draw_stat_row(sx + 14, sy + 32, cw - 28, "Tris / frame", b, g_th->text_primary);
    a_fmt_u64(b, sizeof(b), g_ktris_s);
    draw_stat_row(sx + 14, sy + 52, cw - 28, "Ktris / sec", b, g_th->accent);
    a_fmt_u64(b, sizeof(b), g_mpix_s);
    draw_stat_row(sx + 14, sy + 72, cw - 28, "MPix / sec", b, g_th->info);
    a_fmt_u64(b, sizeof(b), (g_use_mt ? g_worker_cnt : 0) + 1);
    draw_stat_row(sx + 14, sy + 92, cw - 28, "Render threads", b, g_th->text_primary);
    sy += 128;

    /* Intel Xe GPU Hardware card */
    i32 gcard_h = h - sy - pad;
    if (gcard_h < 160) gcard_h = 160;
    aui_card(sx, sy, cw, gcard_h);
    agfx_draw_text(&g_font_ui12, sx + 14, sy + 10, "INTEL XE GPU", g_th->text_muted);
    bool is_xe = (g_gpu.flags & OLIVE_GPU_FLAG_INTEL_XE) != 0;
    agfx_draw_text_trunc(&g_font_ui12, sx + 14, sy + 28, cw - 28,
                         g_gpu.name[0] ? g_gpu.name : "Software GOP", g_th->text_primary);

    /* Feature pills */
    i32 px = sx + 14, py = sy + 50;
    draw_pill(px, py, 48, 20, "BCS0", (g_gpu.flags & OLIVE_GPU_FLAG_HW_BLIT) != 0, 0xFF7FD16AU);
    draw_pill(px + 52, py, 48, 20, "RCS0", (g_gpu.flags & OLIVE_GPU_FLAG_HW_RCS) != 0, 0xFF9BE15DU);
    draw_pill(px + 104, py, 48, 20, "Pln2", (g_gpu.flags & OLIVE_GPU_FLAG_HW_PLANE2) != 0, 0xFF68CBE8U);
    draw_pill(px + 156, py, 48, 20, "IRQ", (g_gpu.flags & OLIVE_GPU_FLAG_VBLANK_IRQ) != 0, 0xFFF2C96BU);

    /* GT Frequency bar */
    i32 ry = sy + 80;
    char gts[32]; usize gtp = 0; gts[0] = 0;
    gtp += a_fmt_u64(gts + gtp, sizeof(gts) - gtp, g_gpu.gt_mhz_cur);
    a_append(gts, &gtp, sizeof(gts), "/");
    gtp += a_fmt_u64(gts + gtp, sizeof(gts) - gtp, g_gpu.gt_mhz_max);
    a_append(gts, &gtp, sizeof(gts), " MHz");
    draw_stat_row(sx + 14, ry, cw - 28, is_xe ? "GT Clock" : "GPU Clock", gts, g_th->accent);
    float cr = (g_gpu.gt_mhz_max > 0) ? fclamp_b((float)g_gpu.gt_mhz_cur / (float)g_gpu.gt_mhz_max, 0.0f, 1.0f) : 0.0f;
    agfx_fill_rrect(sx + 14, ry + 18, cw - 28, 7, 3, g_th->term_bg);
    if (cr > 0.01f) agfx_fill_rrect(sx + 14, ry + 18, (i32)((float)(cw - 28) * cr), 7, 3, g_th->accent);

    ry += 36;
    if (g_has_blit_res) {
        a_fmt_u64(b, sizeof(b), g_last_blit.fill_mb_s);
        draw_stat_row(sx + 14, ry, cw - 28, "Fill (MB/s)", b, g_th->ok); ry += 20;
        a_fmt_u64(b, sizeof(b), g_last_blit.copy_mb_s);
        draw_stat_row(sx + 14, ry, cw - 28, "Copy (MB/s)", b, g_th->ok); ry += 20;
    } else {
        draw_stat_row(sx + 14, ry, cw - 28, "Fill (MB/s)", "--", g_th->text_muted); ry += 20;
        draw_stat_row(sx + 14, ry, cw - 28, "Copy (MB/s)", "--", g_th->text_muted); ry += 20;
    }
    a_fmt_u64(b, sizeof(b), g_gpu.eu_count);
    draw_stat_row(sx + 14, ry, cw - 28, "EU Cores", b, g_th->text_primary); ry += 20;
    a_fmt_u64(b, sizeof(b), g_gpu.blit_count);
    draw_stat_row(sx + 14, ry, cw - 28, "HW Blits", b, g_th->info);
    if (g_has_rcs_res && ry + 38 < sy + gcard_h) {
        ry += 20;
        a_fmt_u64(b, sizeof(b), g_last_rcs.ops_per_sec);
        draw_stat_row(sx + 14, ry, cw - 28, "RCS0 (ops/s)", b, g_th->accent);
    }
}

static void bench3d_mouse(i32 x, i32 y, i32 dx, i32 dy, u32 buttons, u32 evt_type, u32 btn_code, bool pressed) {
    (void)buttons;
    if (evt_type == OLIVE_EVT_MOUSE_BTN && btn_code == OLIVE_BTN_LEFT) {
        if (pressed) {
            if (g_show_results && apt_in(x, y, g_btn_close_res)) {
                g_show_results = false;
                app_request_redraw();
                return;
            }
            for (int i = 0; i < 4; i++) {
                if (apt_in(x, y, g_btn_scene[i])) {
                    g_bench_running = false;
                    g_show_results = false;
                    g_cur_scene = (u32)i;
                    if (i == 3) trigger_xe_blit_burst(sys_get_time_ns());
                    app_request_redraw();
                    return;
                }
            }
            if (apt_in(x, y, g_btn_run) && !g_bench_running) {
                start_benchmark(sys_get_time_ns());
                return;
            }
            if (apt_in(x, y, g_btn_mt)) {
                g_use_mt = !g_use_mt;
                app_request_redraw();
                return;
            }
            if (apt_in(x, y, g_btn_stress)) {
                g_stress = (g_stress + 1U) % 3U;
                app_request_redraw();
                return;
            }
            if (apt_in(x, y, g_btn_wire)) {
                g_wireframe = !g_wireframe;
                app_request_redraw();
                return;
            }
            if (apt_in(x, y, g_vp_rect)) {
                g_dragging = true;
                g_drag_lx = x;
                g_drag_ly = y;
            }
        } else {
            g_dragging = false;
        }
    } else if (evt_type == OLIVE_EVT_MOUSE_MOVE && g_dragging) {
        i32 mdx = (dx != 0) ? dx : (x - g_drag_lx);
        i32 mdy = (dy != 0) ? dy : (y - g_drag_ly);
        g_drag_lx = x; g_drag_ly = y;
        g_cam_ry += (float)mdx * 0.012f;
        g_cam_rx = fclamp_b(g_cam_rx + (float)mdy * 0.010f, -1.25f, 1.25f);
        app_request_redraw();
    }
}

static void bench3d_scroll(i32 dy) {
    g_cam_dist = fclamp_b(g_cam_dist - (float)dy * 0.35f, 2.8f, 9.5f);
    app_request_redraw();
}

static void bench3d_key(u32 key, u32 mods) {
    (void)mods;
    if (key >= '1' && key <= '4') {
        g_bench_running = false;
        g_show_results = false;
        g_cur_scene = (u32)(key - '1');
        if (g_cur_scene == 3) trigger_xe_blit_burst(sys_get_time_ns());
    } else if (key == 'b' || key == 'B') {
        if (!g_bench_running) start_benchmark(sys_get_time_ns());
    } else if (key == 'w' || key == 'W') {
        g_wireframe = !g_wireframe;
    } else if (key == 'm' || key == 'M') {
        g_use_mt = !g_use_mt;
    } else if (key == 's' || key == 'S') {
        g_stress = (g_stress + 1U) % 3U;
    } else if (key == ' ') {
        g_paused = !g_paused;
    } else if (key == 'r' || key == 'R') {
        g_cam_rx = 0.38f; g_cam_ry = 0.55f; g_cam_dist = 5.4f;
        g_show_results = false;
    }
    app_request_redraw();
}

static const AppCallbacks g_cb = {
    .init      = bench3d_init,
    .draw      = bench3d_draw,
    .on_key    = bench3d_key,
    .on_mouse  = bench3d_mouse,
    .on_scroll = bench3d_scroll,
    .on_tick   = bench3d_tick,
    .on_close  = bench3d_on_close,
};

const AppCallbacks *app_bench3d_cb(void) { return &g_cb; }
