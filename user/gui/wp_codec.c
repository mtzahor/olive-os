#include "gui.h"
#include "../olive.h"

/* OLVW wallpaper archive decoder (4:2:0 YCbCr 8x8 DCT + 5-prefix VLC).
 * Uses VMO allocation so desktop.elf keeps a tiny BSS footprint. */

static const u8 k_zigzag[64] = {
     0,  1,  8, 16,  9,  2,  3, 10,
    17, 24, 32, 25, 18, 11,  4,  5,
    12, 19, 26, 33, 40, 48, 41, 34,
    27, 20, 13,  6,  7, 14, 21, 28,
    35, 42, 49, 56, 57, 50, 43, 36,
    29, 22, 15, 23, 30, 37, 44, 51,
    58, 59, 52, 45, 38, 31, 39, 46,
    53, 60, 61, 54, 47, 55, 62, 63,
};

/* Precomputed scaled cosine matrix: c[u][x] = 0.5 * (u==0 ? 1/sqrt(2) : 1) * cos((2x+1)u*pi/16) */
static const float k_idct_cos[8][8] = {
    {  0.353553f,  0.353553f,  0.353553f,  0.353553f,  0.353553f,  0.353553f,  0.353553f,  0.353553f },
    {  0.490393f,  0.415735f,  0.277785f,  0.097545f, -0.097545f, -0.277785f, -0.415735f, -0.490393f },
    {  0.461940f,  0.191342f, -0.191342f, -0.461940f, -0.461940f, -0.191342f,  0.191342f,  0.461940f },
    {  0.415735f, -0.097545f, -0.490393f, -0.277785f,  0.277785f,  0.490393f,  0.097545f, -0.415735f },
    {  0.353553f, -0.353553f, -0.353553f,  0.353553f,  0.353553f, -0.353553f, -0.353553f,  0.353553f },
    {  0.277785f, -0.490393f,  0.097545f,  0.415735f, -0.415735f, -0.097545f,  0.490393f, -0.277785f },
    {  0.191342f, -0.461940f,  0.461940f, -0.191342f, -0.191342f,  0.461940f, -0.461940f,  0.191342f },
    {  0.097545f, -0.277785f,  0.415735f, -0.490393f,  0.490393f, -0.415735f,  0.277785f, -0.097545f },
};

static const u8 *g_pak_base = NULL;
static u64 g_pak_size = 0;
static int g_wp_count = 0;
static const OliveWpEntry *g_wp_entries = NULL;

/* Reusable decode scratch VMO for native image size (up to 1280x800 ARGB) */
static u32 *g_dec_tmp = NULL;
static usize g_dec_tmp_cap = 0;

typedef struct {
    const u8 *buf;
    usize     size;
    usize     pos;
    u32       bitbuf;
    int       bits;
} BitReader;

static inline u32 br_get(BitReader *br, int n) {
    while (br->bits < n) {
        u8 b = (br->pos < br->size) ? br->buf[br->pos++] : 0;
        br->bitbuf = (br->bitbuf << 8) | b;
        br->bits += 8;
    }
    br->bits -= n;
    return (br->bitbuf >> br->bits) & ((1U << n) - 1U);
}

static inline int get_signed(BitReader *br, int cat) {
    if (cat == 0) return 0;
    u32 bits = br_get(br, cat);
    if (bits >= (1U << (cat - 1))) return (int)bits;
    return (int)bits - ((1 << cat) - 1);
}

static void idct8x8(const float in[64], float out[64]) {
    float tmp[64];
    for (int y = 0; y < 8; y++) {
        const float *r = in + y * 8;
        float *t = tmp + y * 8;
        for (int x = 0; x < 8; x++) {
            t[x] = r[0] * k_idct_cos[0][x] + r[1] * k_idct_cos[1][x] +
                   r[2] * k_idct_cos[2][x] + r[3] * k_idct_cos[3][x] +
                   r[4] * k_idct_cos[4][x] + r[5] * k_idct_cos[5][x] +
                   r[6] * k_idct_cos[6][x] + r[7] * k_idct_cos[7][x];
        }
    }
    for (int x = 0; x < 8; x++) {
        for (int y = 0; y < 8; y++) {
            out[y * 8 + x] =
                tmp[0 * 8 + x] * k_idct_cos[0][y] + tmp[1 * 8 + x] * k_idct_cos[1][y] +
                tmp[2 * 8 + x] * k_idct_cos[2][y] + tmp[3 * 8 + x] * k_idct_cos[3][y] +
                tmp[4 * 8 + x] * k_idct_cos[4][y] + tmp[5 * 8 + x] * k_idct_cos[5][y] +
                tmp[6 * 8 + x] * k_idct_cos[6][y] + tmp[7 * 8 + x] * k_idct_cos[7][y];
        }
    }
}

static void decode_block(BitReader *br, float out[64], const u8 q_zz[64], int *prev_dc) {
    float coeff[64];
    for (int i = 0; i < 64; i++) coeff[i] = 0.0f;

    int dcat = (int)br_get(br, 4);
    int diff = get_signed(br, dcat);
    int dc = *prev_dc + diff;
    *prev_dc = dc;
    coeff[0] = (float)(dc * (int)q_zz[0]);

    int z = 1;
    while (z < 64) {
        if (br_get(br, 1) == 0) break; /* EOB */
        u32 p2 = br_get(br, 2);
        if (p2 == 0) {
            int s = (int)br_get(br, 1);
            coeff[k_zigzag[z]] = (float)((s ? -1 : 1) * (int)q_zz[z]);
            z++;
        } else if (p2 == 1) {
            int s = (int)br_get(br, 1);
            int m = (int)br_get(br, 1);
            int v = (m ? 3 : 2) * (s ? -1 : 1);
            coeff[k_zigzag[z]] = (float)(v * (int)q_zz[z]);
            z++;
        } else if (p2 == 2) {
            int run = (int)br_get(br, 3) + 1;
            int s = (int)br_get(br, 1);
            z += run;
            if (z < 64) {
                coeff[k_zigzag[z]] = (float)((s ? -1 : 1) * (int)q_zz[z]);
                z++;
            }
        } else {
            int run = (int)br_get(br, 4);
            int cat = (int)br_get(br, 4);
            if (run == 15 && cat == 0) { z += 16; continue; }
            int v = get_signed(br, cat);
            z += run;
            if (z < 64) {
                coeff[k_zigzag[z]] = (float)(v * (int)q_zz[z]);
                z++;
            }
        }
    }
    idct8x8(coeff, out);
}

static inline i32 clamp_i32(i32 v) {
    if (v < 0) return 0;
    if (v > 255) return 255;
    return v;
}

static void wp_append(char *buf, usize *pos, usize cap, const char *s) {
    while (*s && *pos + 1 < cap) buf[(*pos)++] = *s++;
    if (cap) buf[*pos] = 0;
}

static void wp_append_u64(char *buf, usize *pos, usize cap, u64 v) {
    char tmp[24];
    int n = 0;
    if (v == 0) tmp[n++] = '0';
    else while (v > 0) { tmp[n++] = (char)('0' + (v % 10)); v /= 10; }
    while (n > 0 && *pos + 1 < cap) buf[(*pos)++] = tmp[--n];
    if (cap) buf[*pos] = 0;
}

void wp_init(void) {
    g_pak_base = NULL;
    g_pak_size = 0;
    g_wp_count = 0;
    g_wp_entries = NULL;
    u64 sz = 0;
    if (sys_boot_mod_info(INIT_CAP_SYSINFO, OLIVE_MOD_WALLPAPERS, &sz) != OLIVE_OK || sz < sizeof(OliveWpHeader)) {
        u_print("[WP] No WALLPAPR.PAK boot module, using procedural fallback\n");
        return;
    }
    i64 vmo = sys_vmo_create((usize)sz);
    if (vmo <= 0) return;
    u64 va = 0;
    if (sys_vmo_map((u32)vmo, 0, VMO_PROT_READ | VMO_PROT_WRITE, &va) != OLIVE_OK) {
        sys_cap_close((u32)vmo);
        return;
    }
    if (sys_boot_mod_read(INIT_CAP_SYSINFO, OLIVE_MOD_WALLPAPERS, (void *)va, (usize)sz) != (i64)sz) {
        sys_vmo_unmap(va, (usize)sz);
        sys_cap_close((u32)vmo);
        return;
    }
    const OliveWpHeader *hdr = (const OliveWpHeader *)va;
    if (hdr->magic != OLIVE_WP_MAGIC || hdr->count == 0 || hdr->count > OLIVE_WP_MAX_COUNT) {
        sys_vmo_unmap(va, (usize)sz);
        sys_cap_close((u32)vmo);
        return;
    }
    if (sizeof(OliveWpHeader) + (usize)hdr->count * sizeof(OliveWpEntry) > sz) {
        sys_vmo_unmap(va, (usize)sz);
        sys_cap_close((u32)vmo);
        return;
    }
    g_pak_base = (const u8 *)va;
    g_pak_size = sz;
    g_wp_count = (int)hdr->count;
    g_wp_entries = (const OliveWpEntry *)(g_pak_base + sizeof(OliveWpHeader));

    char msg[96];
    usize mp = 0;
    msg[0] = 0;
    wp_append(msg, &mp, sizeof(msg), "[WP] Loaded WALLPAPR.PAK (");
    wp_append_u64(msg, &mp, sizeof(msg), (u64)g_wp_count);
    wp_append(msg, &mp, sizeof(msg), " wallpapers, ");
    wp_append_u64(msg, &mp, sizeof(msg), sz / 1024);
    wp_append(msg, &mp, sizeof(msg), " KiB)\n");
    u_print(msg);
}

int wp_count(void) {
    return g_wp_count;
}

const OliveWpEntry *wp_meta(int idx) {
    if (!g_wp_entries || idx < 0 || idx >= g_wp_count) return NULL;
    return &g_wp_entries[idx];
}

void wp_draw_thumb(int idx, i32 x, i32 y, i32 w, i32 h, i32 r) {
    const OliveWpEntry *e = wp_meta(idx);
    if (!e || e->thumb_w == 0 || e->thumb_h == 0) {
        gfx_fill_rrect_vgrad(x, y, w, h, r, g_th->wp_top, g_th->wp_base);
        return;
    }
    usize bytes = (usize)e->thumb_w * (usize)e->thumb_h * 2;
    if ((u64)e->thumb_off + bytes > g_pak_size) return;
    const u16 *src = (const u16 *)(g_pak_base + e->thumb_off);
    gfx_blit_rgb565_rrect(x, y, w, h, r, src, (i32)e->thumb_w, (i32)e->thumb_h);
}

static void bilinear_cover_scale(const u32 *src, u32 sw, u32 sh, u32 *dst, u32 dw, u32 dh) {
    /* Aspect-preserving cover crop centered */
    float scale_x = (float)sw / (float)dw;
    float scale_y = (float)sh / (float)dh;
    float sc = scale_x < scale_y ? scale_x : scale_y;
    float crop_w = (float)dw * sc;
    float crop_h = (float)dh * sc;
    float ox = ((float)sw - crop_w) * 0.5f;
    float oy = ((float)sh - crop_h) * 0.5f;

    for (u32 y = 0; y < dh; y++) {
        float sy = oy + ((float)y + 0.5f) * sc - 0.5f;
        if (sy < 0.0f) sy = 0.0f;
        if (sy > (float)(sh - 1)) sy = (float)(sh - 1);
        u32 y0 = (u32)sy;
        u32 y1 = y0 + 1 < sh ? y0 + 1 : y0;
        u32 fy = (u32)((sy - (float)y0) * 256.0f);
        u32 ify = 256U - fy;
        const u32 *r0 = src + (usize)y0 * sw;
        const u32 *r1 = src + (usize)y1 * sw;
        u32 *out = dst + (usize)y * dw;
        for (u32 x = 0; x < dw; x++) {
            float sx = ox + ((float)x + 0.5f) * sc - 0.5f;
            if (sx < 0.0f) sx = 0.0f;
            if (sx > (float)(sw - 1)) sx = (float)(sw - 1);
            u32 x0 = (u32)sx;
            u32 x1 = x0 + 1 < sw ? x0 + 1 : x0;
            u32 fx = (u32)((sx - (float)x0) * 256.0f);
            u32 ifx = 256U - fx;

            u32 p00 = r0[x0], p10 = r0[x1], p01 = r1[x0], p11 = r1[x1];
            u32 w00 = (ifx * ify) >> 8;
            u32 w10 = (fx * ify) >> 8;
            u32 w01 = (ifx * fy) >> 8;
            u32 w11 = (fx * fy) >> 8;
            u32 cr = (((p00 >> 16) & 0xFFU) * w00 + ((p10 >> 16) & 0xFFU) * w10 +
                      ((p01 >> 16) & 0xFFU) * w01 + ((p11 >> 16) & 0xFFU) * w11) >> 8;
            u32 cg = (((p00 >> 8) & 0xFFU) * w00 + ((p10 >> 8) & 0xFFU) * w10 +
                      ((p01 >> 8) & 0xFFU) * w01 + ((p11 >> 8) & 0xFFU) * w11) >> 8;
            u32 cb = ((p00 & 0xFFU) * w00 + (p10 & 0xFFU) * w10 +
                      (p01 & 0xFFU) * w01 + (p11 & 0xFFU) * w11) >> 8;
            out[x] = 0xFF000000U | (cr << 16) | (cg << 8) | cb;
        }
    }
}

bool wp_decode_to(int idx, u32 *dst_argb, u32 dst_w, u32 dst_h) {
    const OliveWpEntry *e = wp_meta(idx);
    if (!e || !dst_argb || dst_w == 0 || dst_h == 0) return false;
    if ((u64)e->data_off + e->data_size > g_pak_size) return false;

    u32 sw = e->width;
    u32 sh = e->height;
    if (sw == 0 || sh == 0 || sw > 4096U || sh > 4096U) return false;
    bool direct = (sw == dst_w && sh == dst_h);
    u32 *target = dst_argb;

    if (!direct) {
        static u32 g_dec_tmp_vmo = 0;
        usize need = (usize)sw * (usize)sh * 4;
        if (g_dec_tmp_cap < need) {
            i64 vmo = sys_vmo_create(need);
            if (vmo <= 0) return false;
            u64 va = 0;
            if (sys_vmo_map((u32)vmo, 0, VMO_PROT_READ | VMO_PROT_WRITE, &va) != OLIVE_OK) {
                sys_cap_close((u32)vmo);
                return false;
            }
            if (g_dec_tmp) sys_vmo_unmap((u64)g_dec_tmp, g_dec_tmp_cap);
            if (g_dec_tmp_vmo) sys_cap_close(g_dec_tmp_vmo);
            g_dec_tmp_vmo = (u32)vmo;
            g_dec_tmp = (u32 *)va;
            g_dec_tmp_cap = need;
        }
        target = g_dec_tmp;
        if (!target) return false;
    }

    BitReader br = {
        .buf = g_pak_base + e->data_off,
        .size = e->data_size,
        .pos = 0,
        .bitbuf = 0,
        .bits = 0,
    };

    u32 mb_w = (sw + 15) / 16;
    u32 mb_h = (sh + 15) / 16;
    int dc_y = 0, dc_cb = 0, dc_cr = 0;

    for (u32 mby = 0; mby < mb_h; mby++) {
        for (u32 mbx = 0; mbx < mb_w; mbx++) {
            float yblk[4][64], cbblk[64], crblk[64];
            decode_block(&br, yblk[0], e->luma_q, &dc_y);
            decode_block(&br, yblk[1], e->luma_q, &dc_y);
            decode_block(&br, yblk[2], e->luma_q, &dc_y);
            decode_block(&br, yblk[3], e->luma_q, &dc_y);
            decode_block(&br, cbblk, e->chr_q, &dc_cb);
            decode_block(&br, crblk, e->chr_q, &dc_cr);

            for (u32 py = 0; py < 16; py++) {
                u32 y = mby * 16 + py;
                if (y >= sh) continue;
                u32 *row = target + (usize)y * sw;
                const float *cby = cbblk + (py >> 1) * 8;
                const float *cry = crblk + (py >> 1) * 8;
                const float *yb0 = yblk[py >= 8 ? 2 : 0] + (py & 7) * 8;
                const float *yb1 = yblk[py >= 8 ? 3 : 1] + (py & 7) * 8;
                u32 max_px = (mbx * 16 + 16 <= sw) ? 16 : (sw - mbx * 16);

                for (u32 px = 0; px < max_px; px++) {
                    u32 x = mbx * 16 + px;
                    float Y = (px >= 8 ? yb1[px & 7] : yb0[px & 7]) + 128.0f;
                    float Cb = cby[px >> 1];
                    float Cr = cry[px >> 1];
                    /* Subtle 1-LSB film dithering eliminates subtle sky banding */
                    u32 hsh = (x * 73856093U) ^ (y * 19349663U);
                    i32 d = (i32)((hsh >> 9) & 1U);
                    i32 r = clamp_i32((i32)(Y + 1.402f * Cr + 0.5f) - (d & (y & 1)));
                    i32 g = clamp_i32((i32)(Y - 0.344136f * Cb - 0.714136f * Cr + 0.5f));
                    i32 b = clamp_i32((i32)(Y + 1.772f * Cb + 0.5f) + (d & ((y + 1) & 1)));
                    row[x] = 0xFF000000U | ((u32)r << 16) | ((u32)g << 8) | (u32)b;
                }
            }
        }
    }

    if (!direct) {
        bilinear_cover_scale(target, sw, sh, dst_argb, dst_w, dst_h);
    }
    return true;
}
