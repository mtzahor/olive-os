/* Host tool: encode 1280x800 24/32-bit BMP wallpapers into assets/wallpapers.pak (OLVW).
 * Zero external dependencies. Includes round-trip decoder + PSNR verification.
 * Compile: cc -O2 -Wall -Wextra -Werror tools/pack_wp.c -lm -o build/pack_wp
 */
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef uint8_t  u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef int16_t  i16;
typedef int32_t  i32;

#define OLIVE_WP_MAGIC 0x57564C4FU

typedef struct {
    u32 magic;
    u32 count;
    u32 flags;
    u32 reserved;
} __attribute__((packed)) OliveWpHeader;

typedef struct {
    char name[32];
    char subtitle[40];
    u8   theme_id;
    u8   category;
    u16  width;
    u16  height;
    u16  thumb_w;
    u16  thumb_h;
    u32  thumb_off;
    u32  data_off;
    u32  data_size;
    u32  accent_hint;
    u8   luma_q[64];
    u8   chr_q[64];
} __attribute__((packed)) OliveWpEntry;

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

static const u8 k_base_luma_q[64] = {
    16, 11, 10, 16, 24,  40,  51,  61,
    12, 12, 14, 19, 26,  58,  60,  55,
    14, 13, 16, 24, 40,  57,  69,  56,
    14, 17, 22, 29, 51,  87,  80,  62,
    18, 22, 37, 56, 68, 109, 103,  77,
    24, 35, 55, 64, 81, 104, 113,  92,
    49, 64, 78, 87, 103, 121, 120, 101,
    72, 92, 95, 98, 112, 100, 103,  99,
};

static const u8 k_base_chr_q[64] = {
    17, 18, 24, 47, 99, 99, 99, 99,
    18, 21, 26, 66, 99, 99, 99, 99,
    24, 26, 56, 99, 99, 99, 99, 99,
    47, 66, 99, 99, 99, 99, 99, 99,
    99, 99, 99, 99, 99, 99, 99, 99,
    99, 99, 99, 99, 99, 99, 99, 99,
    99, 99, 99, 99, 99, 99, 99, 99,
    99, 99, 99, 99, 99, 99, 99, 99,
};

static void make_qtable(u8 dst_zz[64], const u8 base_nat[64], int quality) {
    if (quality < 1) quality = 1;
    if (quality > 100) quality = 100;
    int scale = (quality < 50) ? (5000 / quality) : (200 - quality * 2);
    for (int z = 0; z < 64; z++) {
        int val = (base_nat[k_zigzag[z]] * scale + 50) / 100;
        if (val < 1) val = 1;
        if (val > 255) val = 255;
        dst_zz[z] = (u8)val;
    }
}

typedef struct {
    u8    *buf;
    size_t cap;
    size_t bytes;
    u32    bitbuf;
    int    bits;
} BitWriter;

static void bw_put(BitWriter *bw, u32 val, int n) {
    if (n <= 0) return;
    if (bw->bytes + 16 > bw->cap) {
        bw->cap = bw->cap ? bw->cap * 2 : 65536;
        bw->buf = (u8 *)realloc(bw->buf, bw->cap);
    }
    val &= (1U << n) - 1U;
    bw->bitbuf = (bw->bitbuf << n) | val;
    bw->bits += n;
    while (bw->bits >= 8) {
        bw->bits -= 8;
        bw->buf[bw->bytes++] = (u8)((bw->bitbuf >> bw->bits) & 0xFFU);
    }
}

static void bw_flush(BitWriter *bw) {
    if (bw->bits > 0) {
        bw->buf[bw->bytes++] = (u8)((bw->bitbuf << (8 - bw->bits)) & 0xFFU);
        bw->bitbuf = 0;
        bw->bits = 0;
    }
}

typedef struct {
    const u8 *buf;
    size_t    size;
    size_t    pos;
    u32       bitbuf;
    int       bits;
} BitReader;

static u32 br_get(BitReader *br, int n) {
    while (br->bits < n) {
        u8 byte = (br->pos < br->size) ? br->buf[br->pos++] : 0;
        br->bitbuf = (br->bitbuf << 8) | byte;
        br->bits += 8;
    }
    br->bits -= n;
    return (br->bitbuf >> br->bits) & ((1U << n) - 1U);
}

static int val_cat(int v) {
    int a = v < 0 ? -v : v;
    int c = 0;
    while (a > 0) { a >>= 1; c++; }
    return c;
}

static void put_signed(BitWriter *bw, int v, int cat) {
    if (cat == 0) return;
    if (v > 0) bw_put(bw, (u32)v, cat);
    else bw_put(bw, (u32)(v + (1 << cat) - 1), cat);
}

static int get_signed(BitReader *br, int cat) {
    if (cat == 0) return 0;
    u32 bits = br_get(br, cat);
    if (bits >= (1U << (cat - 1))) return (int)bits;
    return (int)bits - ((1 << cat) - 1);
}

static float k_cos[8][8];

static void init_cos(void) {
    const double pi = 3.14159265358979323846;
    for (int k = 0; k < 8; k++) {
        for (int n = 0; n < 8; n++) {
            k_cos[k][n] = (float)cos(((2.0 * n + 1.0) * k * pi) / 16.0);
        }
    }
}

static void fdct8x8(const float in[64], float out[64]) {
    float tmp[64];
    const float inv_sqrt2 = 0.70710678f;
    for (int y = 0; y < 8; y++) {
        for (int u = 0; u < 8; u++) {
            float sum = 0.0f;
            for (int x = 0; x < 8; x++) sum += in[y * 8 + x] * k_cos[u][x];
            tmp[y * 8 + u] = sum * ((u == 0 ? inv_sqrt2 : 1.0f) * 0.5f);
        }
    }
    for (int u = 0; u < 8; u++) {
        for (int v = 0; v < 8; v++) {
            float sum = 0.0f;
            for (int y = 0; y < 8; y++) sum += tmp[y * 8 + u] * k_cos[v][y];
            out[v * 8 + u] = sum * ((v == 0 ? inv_sqrt2 : 1.0f) * 0.5f);
        }
    }
}

static void idct8x8(const float in[64], float out[64]) {
    float tmp[64];
    const float inv_sqrt2 = 0.70710678f;
    for (int y = 0; y < 8; y++) {
        for (int x = 0; x < 8; x++) {
            float sum = 0.0f;
            for (int u = 0; u < 8; u++) {
                sum += in[y * 8 + u] * (u == 0 ? inv_sqrt2 : 1.0f) * k_cos[u][x];
            }
            tmp[y * 8 + x] = sum * 0.5f;
        }
    }
    for (int x = 0; x < 8; x++) {
        for (int y = 0; y < 8; y++) {
            float sum = 0.0f;
            for (int v = 0; v < 8; v++) {
                sum += tmp[v * 8 + x] * (v == 0 ? inv_sqrt2 : 1.0f) * k_cos[v][y];
            }
            out[y * 8 + x] = sum * 0.5f;
        }
    }
}

static void encode_block(BitWriter *bw, const float blk[64], const u8 q_zz[64], int *prev_dc) {
    float coeff[64];
    fdct8x8(blk, coeff);
    int q[64];
    for (int z = 0; z < 64; z++) {
        float val = coeff[k_zigzag[z]] / (float)q_zz[z];
        q[z] = (int)lroundf(val);
        if (q[z] < -2047) q[z] = -2047;
        if (q[z] > 2047) q[z] = 2047;
    }
    int diff = q[0] - *prev_dc;
    *prev_dc = q[0];
    int dcat = val_cat(diff);
    if (dcat > 13) dcat = 13;
    bw_put(bw, (u32)dcat, 4);
    put_signed(bw, diff, dcat);

    int run = 0;
    for (int z = 1; z < 64; z++) {
        int v = q[z];
        if (v == 0) { run++; continue; }
        while (run >= 16) {
            bw_put(bw, 0x7U, 3); /* 111 */
            bw_put(bw, 15, 4);
            bw_put(bw, 0, 4);
            run -= 16;
        }
        int sign = (v < 0) ? 1 : 0;
        int av = v < 0 ? -v : v;
        if (run == 0 && av == 1) {
            bw_put(bw, 0x4U, 3); /* 100 */
            bw_put(bw, (u32)sign, 1);
        } else if (run == 0 && (av == 2 || av == 3)) {
            bw_put(bw, 0x5U, 3); /* 101 */
            bw_put(bw, (u32)sign, 1);
            bw_put(bw, (u32)(av - 2), 1);
        } else if (run >= 1 && run <= 7 && av == 1) {
            bw_put(bw, 0x6U, 3); /* 110 */
            bw_put(bw, (u32)(run - 1), 3);
            bw_put(bw, (u32)sign, 1);
        } else {
            int cat = val_cat(v);
            if (cat > 13) cat = 13;
            bw_put(bw, 0x7U, 3); /* 111 */
            bw_put(bw, (u32)run, 4);
            bw_put(bw, (u32)cat, 4);
            put_signed(bw, v, cat);
        }
        run = 0;
    }
    if (run > 0) bw_put(bw, 0, 1); /* EOB only when remaining coeffs exist */
}

static void decode_block(BitReader *br, float out[64], const u8 q_zz[64], int *prev_dc) {
    float coeff[64];
    memset(coeff, 0, sizeof(coeff));
    int dcat = (int)br_get(br, 4);
    int diff = get_signed(br, dcat);
    int dc = *prev_dc + diff;
    *prev_dc = dc;
    coeff[0] = (float)(dc * (int)q_zz[0]);

    int z = 1;
    while (z < 64) {
        if (br_get(br, 1) == 0) break; /* EOB */
        u32 p2 = br_get(br, 2);
        if (p2 == 0) { /* 100 */
            int s = (int)br_get(br, 1);
            coeff[k_zigzag[z]] = (float)((s ? -1 : 1) * (int)q_zz[z]);
            z++;
        } else if (p2 == 1) { /* 101 */
            int s = (int)br_get(br, 1);
            int m = (int)br_get(br, 1);
            int v = (m ? 3 : 2) * (s ? -1 : 1);
            coeff[k_zigzag[z]] = (float)(v * (int)q_zz[z]);
            z++;
        } else if (p2 == 2) { /* 110 */
            int run = (int)br_get(br, 3) + 1;
            int s = (int)br_get(br, 1);
            z += run;
            if (z < 64) {
                coeff[k_zigzag[z]] = (float)((s ? -1 : 1) * (int)q_zz[z]);
                z++;
            }
        } else { /* 111 */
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

static u8 *load_bmp(const char *path, int *out_w, int *out_h) {
    FILE *fp = fopen(path, "rb");
    if (!fp) { fprintf(stderr, "Cannot open %s\n", path); return NULL; }
    u8 hdr[54];
    if (fread(hdr, 1, 54, fp) != 54 || hdr[0] != 'B' || hdr[1] != 'M') {
        fclose(fp);
        fprintf(stderr, "Not a valid BMP: %s\n", path);
        return NULL;
    }
    u32 data_off = (u32)hdr[10] | ((u32)hdr[11] << 8) | ((u32)hdr[12] << 16) | ((u32)hdr[13] << 24);
    i32 w = (i32)((u32)hdr[18] | ((u32)hdr[19] << 8) | ((u32)hdr[20] << 16) | ((u32)hdr[21] << 24));
    i32 h = (i32)((u32)hdr[22] | ((u32)hdr[23] << 8) | ((u32)hdr[24] << 16) | ((u32)hdr[25] << 24));
    u16 bpp = (u16)((u32)hdr[28] | ((u32)hdr[29] << 8));
    u32 comp = (u32)hdr[30] | ((u32)hdr[31] << 8) | ((u32)hdr[32] << 16) | ((u32)hdr[33] << 24);
    if ((bpp != 24 && bpp != 32) || (comp != 0 && comp != 3)) {
        fclose(fp);
        fprintf(stderr, "Unsupported BMP format bpp=%u comp=%u in %s\n", bpp, comp, path);
        return NULL;
    }
    int top_down = (h < 0);
    if (h < 0) h = -h;
    int bytes_px = bpp / 8;
    int row_stride = ((w * bytes_px) + 3) & ~3;
    u8 *row = (u8 *)malloc((size_t)row_stride);
    u8 *rgb = (u8 *)malloc((size_t)w * (size_t)h * 3);
    fseek(fp, (long)data_off, SEEK_SET);
    for (int y = 0; y < h; y++) {
        if (fread(row, 1, (size_t)row_stride, fp) != (size_t)row_stride) break;
        int dy = top_down ? y : (h - 1 - y);
        for (int x = 0; x < w; x++) {
            u8 b = row[x * bytes_px + 0];
            u8 g = row[x * bytes_px + 1];
            u8 r = row[x * bytes_px + 2];
            size_t idx = ((size_t)dy * (size_t)w + (size_t)x) * 3;
            rgb[idx + 0] = r;
            rgb[idx + 1] = g;
            rgb[idx + 2] = b;
        }
    }
    free(row);
    fclose(fp);
    *out_w = w;
    *out_h = h;
    return rgb;
}

static inline u8 clamp_u8(float v) {
    if (v < 0.0f) return 0;
    if (v > 255.0f) return 255;
    return (u8)lroundf(v);
}

static void make_thumb_rgb565(const u8 *rgb, int w, int h, u16 *dst, int tw, int th) {
    for (int ty = 0; ty < th; ty++) {
        int y0 = (ty * h) / th;
        int y1 = ((ty + 1) * h) / th;
        if (y1 <= y0) y1 = y0 + 1;
        for (int tx = 0; tx < tw; tx++) {
            int x0 = (tx * w) / tw;
            int x1 = ((tx + 1) * w) / tw;
            if (x1 <= x0) x1 = x0 + 1;
            u32 sr = 0, sg = 0, sb = 0, cnt = 0;
            for (int y = y0; y < y1; y++) {
                for (int x = x0; x < x1; x++) {
                    size_t idx = ((size_t)y * (size_t)w + (size_t)x) * 3;
                    sr += rgb[idx + 0];
                    sg += rgb[idx + 1];
                    sb += rgb[idx + 2];
                    cnt++;
                }
            }
            u32 r = sr / cnt, g = sg / cnt, b = sb / cnt;
            dst[ty * tw + tx] = (u16)(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3));
        }
    }
}

static double encode_and_verify(const u8 *rgb, int w, int h,
                                const u8 luma_q[64], const u8 chr_q[64],
                                u8 **out_data, u32 *out_size) {
    int mb_w = (w + 15) / 16;
    int mb_h = (h + 15) / 16;
    BitWriter bw = { 0 };
    int dc_y = 0, dc_cb = 0, dc_cr = 0;

    for (int mby = 0; mby < mb_h; mby++) {
        for (int mbx = 0; mbx < mb_w; mbx++) {
            float yblk[4][64], cbblk[64], crblk[64];
            for (int sy = 0; sy < 2; sy++) {
                for (int sx = 0; sx < 2; sx++) {
                    int b = sy * 2 + sx;
                    for (int py = 0; py < 8; py++) {
                        int y = mby * 16 + sy * 8 + py;
                        if (y >= h) y = h - 1;
                        for (int px = 0; px < 8; px++) {
                            int x = mbx * 16 + sx * 8 + px;
                            if (x >= w) x = w - 1;
                            size_t idx = ((size_t)y * (size_t)w + (size_t)x) * 3;
                            float r = rgb[idx], g = rgb[idx + 1], bl = rgb[idx + 2];
                            yblk[b][py * 8 + px] = (0.299f * r + 0.587f * g + 0.114f * bl) - 128.0f;
                        }
                    }
                    encode_block(&bw, yblk[b], luma_q, &dc_y);
                }
            }
            for (int cy = 0; cy < 8; cy++) {
                for (int cx = 0; cx < 8; cx++) {
                    float scb = 0.0f, scr = 0.0f;
                    for (int dy = 0; dy < 2; dy++) {
                        int y = mby * 16 + cy * 2 + dy;
                        if (y >= h) y = h - 1;
                        for (int dx = 0; dx < 2; dx++) {
                            int x = mbx * 16 + cx * 2 + dx;
                            if (x >= w) x = w - 1;
                            size_t idx = ((size_t)y * (size_t)w + (size_t)x) * 3;
                            float r = rgb[idx], g = rgb[idx + 1], bl = rgb[idx + 2];
                            scb += (-0.168736f * r - 0.331264f * g + 0.5f * bl);
                            scr += (0.5f * r - 0.418688f * g - 0.081312f * bl);
                        }
                    }
                    cbblk[cy * 8 + cx] = scb * 0.25f;
                    crblk[cy * 8 + cx] = scr * 0.25f;
                }
            }
            encode_block(&bw, cbblk, chr_q, &dc_cb);
            encode_block(&bw, crblk, chr_q, &dc_cr);
        }
    }
    bw_flush(&bw);
    *out_data = bw.buf;
    *out_size = (u32)bw.bytes;

    /* Round-trip decode PSNR check */
    BitReader br = { .buf = bw.buf, .size = bw.bytes, .pos = 0, .bitbuf = 0, .bits = 0 };
    dc_y = dc_cb = dc_cr = 0;
    double mse = 0.0;
    for (int mby = 0; mby < mb_h; mby++) {
        for (int mbx = 0; mbx < mb_w; mbx++) {
            float yblk[4][64], cbblk[64], crblk[64];
            for (int b = 0; b < 4; b++) decode_block(&br, yblk[b], luma_q, &dc_y);
            decode_block(&br, cbblk, chr_q, &dc_cb);
            decode_block(&br, crblk, chr_q, &dc_cr);
            for (int py = 0; py < 16; py++) {
                int y = mby * 16 + py;
                if (y >= h) continue;
                for (int px = 0; px < 16; px++) {
                    int x = mbx * 16 + px;
                    if (x >= w) continue;
                    int b = (py >= 8 ? 2 : 0) + (px >= 8 ? 1 : 0);
                    float Y = yblk[b][(py & 7) * 8 + (px & 7)] + 128.0f;
                    float Cb = cbblk[(py >> 1) * 8 + (px >> 1)];
                    float Cr = crblk[(py >> 1) * 8 + (px >> 1)];
                    u8 r = clamp_u8(Y + 1.402f * Cr);
                    u8 g = clamp_u8(Y - 0.344136f * Cb - 0.714136f * Cr);
                    u8 bl = clamp_u8(Y + 1.772f * Cb);
                    size_t idx = ((size_t)y * (size_t)w + (size_t)x) * 3;
                    double dr = (double)r - rgb[idx];
                    double dg = (double)g - rgb[idx + 1];
                    double db = (double)bl - rgb[idx + 2];
                    mse += dr * dr + dg * dg + db * db;
                }
            }
        }
    }
    mse /= (double)w * (double)h * 3.0;
    return (mse < 1e-6) ? 99.0 : (10.0 * log10((255.0 * 255.0) / mse));
}

/* Args: pack_wp <out.pak> <luma_q> <chr_q> <bmp|name|subtitle|theme|cat|accent_hex> ... */
int main(int argc, char **argv) {
    if (argc < 5) {
        fprintf(stderr, "Usage: %s <out.pak> <luma_q> <chr_q> <spec>...\n", argv[0]);
        return 1;
    }
    init_cos();
    const char *out_path = argv[1];
    int luma_qual = atoi(argv[2]);
    int chr_qual = atoi(argv[3]);
    int count = argc - 4;

    OliveWpHeader hdr = { OLIVE_WP_MAGIC, (u32)count, 0, 0 };
    OliveWpEntry *entries = (OliveWpEntry *)calloc((size_t)count, sizeof(OliveWpEntry));
    u16 **thumbs = (u16 **)calloc((size_t)count, sizeof(u16 *));
    u8 **streams = (u8 **)calloc((size_t)count, sizeof(u8 *));
    u32 *stream_sz = (u32 *)calloc((size_t)count, sizeof(u32));

    u32 cur_off = (u32)(sizeof(OliveWpHeader) + (size_t)count * sizeof(OliveWpEntry));
    const int tw = 128, th = 80;

    for (int i = 0; i < count; i++) {
        char spec[512];
        strncpy(spec, argv[4 + i], sizeof(spec) - 1);
        spec[sizeof(spec) - 1] = 0;
        char *parts[6] = { 0 };
        int np = 0;
        char *tok = strtok(spec, "|");
        while (tok && np < 6) { parts[np++] = tok; tok = strtok(NULL, "|"); }
        if (np != 6) {
            fprintf(stderr, "Bad spec: %s\n", argv[4 + i]);
            return 1;
        }
        int w = 0, h = 0;
        u8 *rgb = load_bmp(parts[0], &w, &h);
        if (!rgb) return 1;

        OliveWpEntry *e = &entries[i];
        strncpy(e->name, parts[1], sizeof(e->name) - 1);
        strncpy(e->subtitle, parts[2], sizeof(e->subtitle) - 1);
        e->theme_id = (u8)atoi(parts[3]);
        e->category = (u8)atoi(parts[4]);
        e->accent_hint = (u32)strtoul(parts[5], NULL, 16);
        e->width = (u16)w;
        e->height = (u16)h;
        e->thumb_w = tw;
        e->thumb_h = th;
        make_qtable(e->luma_q, k_base_luma_q, luma_qual);
        make_qtable(e->chr_q, k_base_chr_q, chr_qual);

        thumbs[i] = (u16 *)malloc((size_t)tw * (size_t)th * sizeof(u16));
        make_thumb_rgb565(rgb, w, h, thumbs[i], tw, th);

        double psnr = encode_and_verify(rgb, w, h, e->luma_q, e->chr_q, &streams[i], &stream_sz[i]);
        free(rgb);

        e->thumb_off = cur_off;
        cur_off += (u32)(tw * th * 2);
        e->data_off = cur_off;
        e->data_size = stream_sz[i];
        cur_off += stream_sz[i];

        printf("  [%d] %-24s %dx%d  stream=%7u B  PSNR=%.2f dB\n",
               i, e->name, w, h, stream_sz[i], psnr);
    }

    FILE *fp = fopen(out_path, "wb");
    if (!fp) { fprintf(stderr, "Cannot write %s\n", out_path); return 1; }
    fwrite(&hdr, 1, sizeof(hdr), fp);
    fwrite(entries, sizeof(OliveWpEntry), (size_t)count, fp);
    for (int i = 0; i < count; i++) {
        fwrite(thumbs[i], sizeof(u16), (size_t)tw * (size_t)th, fp);
        fwrite(streams[i], 1, stream_sz[i], fp);
        free(thumbs[i]);
        free(streams[i]);
    }
    fclose(fp);
    free(entries);
    free(thumbs);
    free(streams);
    free(stream_sz);
    printf("Wrote %s (%u bytes, %d wallpapers)\n", out_path, cur_off, count);
    return 0;
}
