#include "netd.h"

/* ---- Freestanding utility helpers ---- */
void n_memset(void *dst, int v, usize n) {
    u8 *p = (u8 *)dst;
    while (n--) *p++ = (u8)v;
}

void n_memcpy(void *dst, const void *src, usize n) {
    u8 *d = (u8 *)dst;
    const u8 *s = (const u8 *)src;
    while (n--) *d++ = *s++;
}

int n_memcmp(const void *a, const void *b, usize n) {
    const u8 *pa = (const u8 *)a, *pb = (const u8 *)b;
    for (usize i = 0; i < n; i++) {
        if (pa[i] != pb[i]) return (int)pa[i] - (int)pb[i];
    }
    return 0;
}

usize n_strlen(const char *s) {
    usize n = 0;
    while (s[n]) n++;
    return n;
}

void n_strcpy_lim(char *dst, const char *src, usize cap) {
    if (!cap) return;
    usize i = 0;
    while (src[i] && i + 1 < cap) { dst[i] = src[i]; i++; }
    dst[i] = 0;
}

int n_strcmp(const char *a, const char *b) {
    while (*a && *a == *b) { a++; b++; }
    return (int)(u8)*a - (int)(u8)*b;
}

static char to_lo(char c) { return (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c; }

int n_strcasecmp_n(const char *a, const char *b, usize n) {
    for (usize i = 0; i < n; i++) {
        char ca = to_lo(a[i]), cb = to_lo(b[i]);
        if (ca != cb || ca == 0) return (int)(u8)ca - (int)(u8)cb;
    }
    return 0;
}

static inline u32 rotr32(u32 x, u32 n) { return (x >> n) | (x << (32 - n)); }
static inline u32 rotl32(u32 x, u32 n) { return (x << n) | (x >> (32 - n)); }

/* ================= SHA-256 (FIPS 180-4) ================= */

static const u32 g_k256[64] = {
    0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,
    0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,
    0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
    0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,
    0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,
    0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
    0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,
    0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2,
};

static void sha256_block(Sha256Ctx *ctx, const u8 b[64]) {
    u32 w[64];
    for (int i = 0; i < 16; i++) w[i] = be32(b + i * 4);
    for (int i = 16; i < 64; i++) {
        u32 s0 = rotr32(w[i - 15], 7) ^ rotr32(w[i - 15], 18) ^ (w[i - 15] >> 3);
        u32 s1 = rotr32(w[i - 2], 17) ^ rotr32(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    u32 a = ctx->h[0], bb = ctx->h[1], c = ctx->h[2], d = ctx->h[3];
    u32 e = ctx->h[4], f = ctx->h[5], g = ctx->h[6], h = ctx->h[7];
    for (int i = 0; i < 64; i++) {
        u32 S1 = rotr32(e, 6) ^ rotr32(e, 11) ^ rotr32(e, 25);
        u32 ch = (e & f) ^ ((~e) & g);
        u32 t1 = h + S1 + ch + g_k256[i] + w[i];
        u32 S0 = rotr32(a, 2) ^ rotr32(a, 13) ^ rotr32(a, 22);
        u32 maj = (a & bb) ^ (a & c) ^ (bb & c);
        u32 t2 = S0 + maj;
        h = g; g = f; f = e; e = d + t1;
        d = c; c = bb; bb = a; a = t1 + t2;
    }
    ctx->h[0] += a; ctx->h[1] += bb; ctx->h[2] += c; ctx->h[3] += d;
    ctx->h[4] += e; ctx->h[5] += f;  ctx->h[6] += g; ctx->h[7] += h;
}

void sha256_init(Sha256Ctx *ctx) {
    ctx->h[0] = 0x6a09e667; ctx->h[1] = 0xbb67ae85;
    ctx->h[2] = 0x3c6ef372; ctx->h[3] = 0xa54ff53a;
    ctx->h[4] = 0x510e527f; ctx->h[5] = 0x9b05688c;
    ctx->h[6] = 0x1f83d9ab; ctx->h[7] = 0x5be0cd19;
    ctx->bits = 0;
    ctx->buf_len = 0;
}

void sha256_update(Sha256Ctx *ctx, const u8 *data, usize len) {
    ctx->bits += (u64)len * 8ULL;
    while (len > 0) {
        usize take = 64 - ctx->buf_len;
        if (take > len) take = len;
        n_memcpy(ctx->buf + ctx->buf_len, data, take);
        ctx->buf_len += (u32)take;
        data += take;
        len -= take;
        if (ctx->buf_len == 64) {
            sha256_block(ctx, ctx->buf);
            ctx->buf_len = 0;
        }
    }
}

void sha256_final(Sha256Ctx *ctx, u8 out[32]) {
    u64 bits = ctx->bits;
    ctx->buf[ctx->buf_len++] = 0x80;
    if (ctx->buf_len > 56) {
        while (ctx->buf_len < 64) ctx->buf[ctx->buf_len++] = 0;
        sha256_block(ctx, ctx->buf);
        ctx->buf_len = 0;
    }
    while (ctx->buf_len < 56) ctx->buf[ctx->buf_len++] = 0;
    put_be32(ctx->buf + 56, (u32)(bits >> 32));
    put_be32(ctx->buf + 60, (u32)(bits & 0xFFFFFFFFU));
    sha256_block(ctx, ctx->buf);
    for (int i = 0; i < 8; i++) put_be32(out + i * 4, ctx->h[i]);
}

void sha256_oneshot(const u8 *data, usize len, u8 out[32]) {
    Sha256Ctx ctx;
    sha256_init(&ctx);
    sha256_update(&ctx, data, len);
    sha256_final(&ctx, out);
}

/* ================= HMAC-SHA256 & HKDF (RFC 8446) ================= */

void hmac_sha256(const u8 *key, usize key_len, const u8 *msg, usize msg_len, u8 out[32]) {
    u8 kpad[64];
    n_memset(kpad, 0, 64);
    if (key_len > 64) sha256_oneshot(key, key_len, kpad);
    else n_memcpy(kpad, key, key_len);

    u8 ipad[64], opad[64];
    for (int i = 0; i < 64; i++) {
        ipad[i] = kpad[i] ^ 0x36;
        opad[i] = kpad[i] ^ 0x5c;
    }
    u8 inner[32];
    Sha256Ctx ctx;
    sha256_init(&ctx);
    sha256_update(&ctx, ipad, 64);
    sha256_update(&ctx, msg, msg_len);
    sha256_final(&ctx, inner);

    sha256_init(&ctx);
    sha256_update(&ctx, opad, 64);
    sha256_update(&ctx, inner, 32);
    sha256_final(&ctx, out);
}

void hkdf_extract(const u8 salt[32], const u8 *ikm, usize ikm_len, u8 prk[32]) {
    hmac_sha256(salt, 32, ikm, ikm_len, prk);
}

void hkdf_expand_label(const u8 secret[32], const char *label,
                       const u8 *ctx, usize ctx_len,
                       u8 *out, usize out_len) {
    u8 info[160];
    usize p = 0;
    put_be16(info + p, (u16)out_len); p += 2;
    usize llen = n_strlen(label);
    info[p++] = (u8)(6 + llen);
    n_memcpy(info + p, "tls13 ", 6); p += 6;
    n_memcpy(info + p, label, llen); p += llen;
    info[p++] = (u8)ctx_len;
    if (ctx_len > 0) { n_memcpy(info + p, ctx, ctx_len); p += ctx_len; }

    u8 t[32];
    u8 ctr = 1;
    usize done = 0;
    usize t_len = 0;
    while (done < out_len) {
        u8 buf[200];
        usize bp = 0;
        if (t_len > 0) { n_memcpy(buf + bp, t, t_len); bp += t_len; }
        n_memcpy(buf + bp, info, p); bp += p;
        buf[bp++] = ctr++;
        hmac_sha256(secret, 32, buf, bp, t);
        t_len = 32;
        usize copy = out_len - done;
        if (copy > 32) copy = 32;
        n_memcpy(out + done, t, copy);
        done += copy;
    }
}

void tls_derive_secret(const u8 secret[32], const char *label,
                       const u8 transcript_hash[32], u8 out[32]) {
    hkdf_expand_label(secret, label, transcript_hash, 32, out, 32);
}

/* ================= X25519 (RFC 7748, TweetNaCl 16-limb field) ================= */

typedef i64 gf[16];
static const gf g_121665 = { 0xDB41, 1, 0 };

static void car25519(gf o) {
    for (int i = 0; i < 16; i++) {
        o[i] += (1LL << 16);
        i64 c = o[i] >> 16;
        o[(i + 1) * (i < 15)] += c - 1 + 37 * (c - 1) * (i == 15);
        o[i] -= (i64)((u64)c << 16);
    }
}

static void sel25519(gf p, gf q, int b) {
    i64 c = ~(i64)(b - 1);
    for (int i = 0; i < 16; i++) {
        i64 t = c & (p[i] ^ q[i]);
        p[i] ^= t;
        q[i] ^= t;
    }
}

static void unpack25519(gf o, const u8 n[32]) {
    for (int i = 0; i < 16; i++) o[i] = (i64)n[2 * i] + ((i64)n[2 * i + 1] << 8);
    o[15] &= 0x7FFF;
}

static void pack25519(u8 o[32], const gf n) {
    gf m, t;
    for (int i = 0; i < 16; i++) t[i] = n[i];
    car25519(t); car25519(t); car25519(t);
    for (int j = 0; j < 2; j++) {
        m[0] = t[0] - 0xFFED;
        for (int i = 1; i < 15; i++) {
            m[i] = t[i] - 0xFFFF - ((m[i - 1] >> 16) & 1);
            m[i - 1] &= 0xFFFF;
        }
        m[15] = t[15] - 0x7FFF - ((m[14] >> 16) & 1);
        int b = (int)((m[15] >> 16) & 1);
        m[14] &= 0xFFFF;
        sel25519(t, m, 1 - b);
    }
    for (int i = 0; i < 16; i++) {
        o[2 * i] = (u8)(t[i] & 0xFF);
        o[2 * i + 1] = (u8)(t[i] >> 8);
    }
}

static void gf_add(gf o, const gf a, const gf b) { for (int i = 0; i < 16; i++) o[i] = a[i] + b[i]; }
static void gf_sub(gf o, const gf a, const gf b) { for (int i = 0; i < 16; i++) o[i] = a[i] - b[i]; }

static void gf_mul(gf o, const gf a, const gf b) {
    i64 t[31];
    for (int i = 0; i < 31; i++) t[i] = 0;
    for (int i = 0; i < 16; i++)
        for (int j = 0; j < 16; j++)
            t[i + j] += a[i] * b[j];
    for (int i = 0; i < 15; i++) t[i] += 38 * t[i + 16];
    for (int i = 0; i < 16; i++) o[i] = t[i];
    car25519(o);
    car25519(o);
}

static void gf_sq(gf o, const gf a) { gf_mul(o, a, a); }

static void gf_inv(gf o, const gf i_in) {
    gf c;
    for (int a = 0; a < 16; a++) c[a] = i_in[a];
    for (int a = 253; a >= 0; a--) {
        gf_sq(c, c);
        if (a != 2 && a != 4) gf_mul(c, c, i_in);
    }
    for (int a = 0; a < 16; a++) o[a] = c[a];
}

void x25519_scalarmult(u8 out[32], const u8 scalar[32], const u8 point[32]) {
    u8 z[32];
    n_memcpy(z, scalar, 32);
    z[0] &= 248;
    z[31] &= 127;
    z[31] |= 64;

    gf x, a, b, c, d, e, f;
    unpack25519(x, point);
    n_memset(a, 0, sizeof(gf)); n_memset(b, 0, sizeof(gf));
    n_memset(c, 0, sizeof(gf)); n_memset(d, 0, sizeof(gf));
    a[0] = 1; d[0] = 1;
    for (int i = 0; i < 16; i++) b[i] = x[i];

    for (int i = 254; i >= 0; i--) {
        int r = (z[i >> 3] >> (i & 7)) & 1;
        sel25519(a, b, r);
        sel25519(c, d, r);
        gf_add(e, a, c); gf_sub(a, a, c);
        gf_add(c, b, d); gf_sub(b, b, d);
        gf_sq(d, e);     gf_sq(f, a);
        gf_mul(a, c, a); gf_mul(c, b, e);
        gf_add(e, a, c); gf_sub(a, a, c);
        gf_sq(b, a);     gf_sub(c, d, f);
        gf_mul(a, c, g_121665);
        gf_add(a, a, d);
        gf_mul(c, c, a);
        gf_mul(a, d, f);
        gf_mul(d, b, x);
        gf_sq(b, e);
        sel25519(a, b, r);
        sel25519(c, d, r);
    }
    gf_inv(c, c);
    gf_mul(a, a, c);
    pack25519(out, a);
}

void x25519_base(u8 out[32], const u8 scalar[32]) {
    u8 base[32];
    n_memset(base, 0, 32);
    base[0] = 9;
    x25519_scalarmult(out, scalar, base);
}

/* ================= AES-128-GCM (FIPS 197 + SP 800-38D) ================= */

static const u8 g_sbox[256] = {
    0x63,0x7c,0x77,0x7b,0xf2,0x6b,0x6f,0xc5,0x30,0x01,0x67,0x2b,0xfe,0xd7,0xab,0x76,
    0xca,0x82,0xc9,0x7d,0xfa,0x59,0x47,0xf0,0xad,0xd4,0xa2,0xaf,0x9c,0xa4,0x72,0xc0,
    0xb7,0xfd,0x93,0x26,0x36,0x3f,0xf7,0xcc,0x34,0xa5,0xe5,0xf1,0x71,0xd8,0x31,0x15,
    0x04,0xc7,0x23,0xc3,0x18,0x96,0x05,0x9a,0x07,0x12,0x80,0xe2,0xeb,0x27,0xb2,0x75,
    0x09,0x83,0x2c,0x1a,0x1b,0x6e,0x5a,0xa0,0x52,0x3b,0xd6,0xb3,0x29,0xe3,0x2f,0x84,
    0x53,0xd1,0x00,0xed,0x20,0xfc,0xb1,0x5b,0x6a,0xcb,0xbe,0x39,0x4a,0x4c,0x58,0xcf,
    0xd0,0xef,0xaa,0xfb,0x43,0x4d,0x33,0x85,0x45,0xf9,0x02,0x7f,0x50,0x3c,0x9f,0xa8,
    0x51,0xa3,0x40,0x8f,0x92,0x9d,0x38,0xf5,0xbc,0xb6,0xda,0x21,0x10,0xff,0xf3,0xd2,
    0xcd,0x0c,0x13,0xec,0x5f,0x97,0x44,0x17,0xc4,0xa7,0x7e,0x3d,0x64,0x5d,0x19,0x73,
    0x60,0x81,0x4f,0xdc,0x22,0x2a,0x90,0x88,0x46,0xee,0xb8,0x14,0xde,0x5e,0x0b,0xdb,
    0xe0,0x32,0x3a,0x0a,0x49,0x06,0x24,0x5c,0xc2,0xd3,0xac,0x62,0x91,0x95,0xe4,0x79,
    0xe7,0xc8,0x37,0x6d,0x8d,0xd5,0x4e,0xa9,0x6c,0x56,0xf4,0xea,0x65,0x7a,0xae,0x08,
    0xba,0x78,0x25,0x2e,0x1c,0xa6,0xb4,0xc6,0xe8,0xdd,0x74,0x1f,0x4b,0xbd,0x8b,0x8a,
    0x70,0x3e,0xb5,0x66,0x48,0x03,0xf6,0x0e,0x61,0x35,0x57,0xb9,0x86,0xc1,0x1d,0x9e,
    0xe1,0xf8,0x98,0x11,0x69,0xd9,0x8e,0x94,0x9b,0x1e,0x87,0xe9,0xce,0x55,0x28,0xdf,
    0x8c,0xa1,0x89,0x0d,0xbf,0xe6,0x42,0x68,0x41,0x99,0x2d,0x0f,0xb0,0x54,0xbb,0x16,
};

static const u8 g_rcon[11] = { 0x00,0x01,0x02,0x04,0x08,0x10,0x20,0x40,0x80,0x1b,0x36 };

static void aes128_expand(const u8 key[16], u8 rk[176]) {
    n_memcpy(rk, key, 16);
    for (int i = 4; i < 44; i++) {
        u8 t[4];
        n_memcpy(t, rk + (i - 1) * 4, 4);
        if ((i % 4) == 0) {
            u8 u = t[0];
            t[0] = g_sbox[t[1]] ^ g_rcon[i / 4];
            t[1] = g_sbox[t[2]];
            t[2] = g_sbox[t[3]];
            t[3] = g_sbox[u];
        }
        for (int j = 0; j < 4; j++) rk[i * 4 + j] = rk[(i - 4) * 4 + j] ^ t[j];
    }
}

static inline u8 gf_xtime(u8 x) { return (u8)((x << 1) ^ ((x & 0x80) ? 0x1B : 0)); }

static void aes128_encrypt_block(const u8 rk[176], const u8 in[16], u8 out[16]) {
    u8 s[16];
    for (int i = 0; i < 16; i++) s[i] = in[i] ^ rk[i];
    for (int r = 1; r <= 10; r++) {
        for (int i = 0; i < 16; i++) s[i] = g_sbox[s[i]];
        /* ShiftRows */
        u8 t;
        t = s[1]; s[1] = s[5]; s[5] = s[9]; s[9] = s[13]; s[13] = t;
        t = s[2]; s[2] = s[10]; s[10] = t; t = s[6]; s[6] = s[14]; s[14] = t;
        t = s[15]; s[15] = s[11]; s[11] = s[7]; s[7] = s[3]; s[3] = t;
        if (r < 10) {
            for (int c = 0; c < 4; c++) {
                u8 *col = s + c * 4;
                u8 xr = col[0] ^ col[1] ^ col[2] ^ col[3];
                u8 c0 = col[0];
                col[0] ^= xr ^ gf_xtime(col[0] ^ col[1]);
                col[1] ^= xr ^ gf_xtime(col[1] ^ col[2]);
                col[2] ^= xr ^ gf_xtime(col[2] ^ col[3]);
                col[3] ^= xr ^ gf_xtime(col[3] ^ c0);
            }
        }
        for (int i = 0; i < 16; i++) s[i] ^= rk[r * 16 + i];
    }
    n_memcpy(out, s, 16);
}

static void ghash_mul(const u8 x[16], const u8 y[16], u8 out[16]) {
    u8 z[16], v[16];
    n_memset(z, 0, 16);
    n_memcpy(v, y, 16);
    for (int i = 0; i < 16; i++) {
        for (int bit = 7; bit >= 0; bit--) {
            if ((x[i] >> bit) & 1) {
                for (int j = 0; j < 16; j++) z[j] ^= v[j];
            }
            u8 lsb = v[15] & 1;
            for (int j = 15; j > 0; j--) v[j] = (u8)((v[j] >> 1) | ((v[j - 1] & 1) << 7));
            v[0] >>= 1;
            if (lsb) v[0] ^= 0xE1;
        }
    }
    n_memcpy(out, z, 16);
}

static void ghash_update(u8 state[16], const u8 h[16], const u8 *data, usize len) {
    while (len > 0) {
        u8 blk[16];
        n_memset(blk, 0, 16);
        usize take = len < 16 ? len : 16;
        n_memcpy(blk, data, take);
        for (int i = 0; i < 16; i++) state[i] ^= blk[i];
        ghash_mul(state, h, state);
        data += take;
        len -= take;
    }
}

static void aes128_gcm_auth(const u8 rk[176], const u8 h[16], const u8 j0[16],
                            const u8 *aad, usize aad_len, const u8 *ct, usize ct_len, u8 tag[16]) {
    u8 s[16];
    n_memset(s, 0, 16);
    ghash_update(s, h, aad, aad_len);
    ghash_update(s, h, ct, ct_len);
    u8 lens[16];
    put_be32(lens, (u32)(((u64)aad_len * 8ULL) >> 32));
    put_be32(lens + 4, (u32)((u64)aad_len * 8ULL));
    put_be32(lens + 8, (u32)(((u64)ct_len * 8ULL) >> 32));
    put_be32(lens + 12, (u32)((u64)ct_len * 8ULL));
    ghash_update(s, h, lens, 16);

    u8 e0[16];
    aes128_encrypt_block(rk, j0, e0);
    for (int i = 0; i < 16; i++) tag[i] = s[i] ^ e0[i];
}

static void aes128_ctr(const u8 rk[176], const u8 j0[16], const u8 *in, usize len, u8 *out) {
    u8 ctr[16];
    n_memcpy(ctr, j0, 16);
    usize off = 0;
    while (off < len) {
        u32 c = be32(ctr + 12) + 1;
        put_be32(ctr + 12, c);
        u8 ks[16];
        aes128_encrypt_block(rk, ctr, ks);
        usize take = len - off;
        if (take > 16) take = 16;
        for (usize i = 0; i < take; i++) out[off + i] = in[off + i] ^ ks[i];
        off += take;
    }
}

bool aes128_gcm_encrypt(const u8 key[16], const u8 nonce[12],
                        const u8 *aad, usize aad_len,
                        const u8 *pt, usize pt_len,
                        u8 *ct, u8 tag[16]) {
    u8 rk[176], zero[16], h[16], j0[16];
    aes128_expand(key, rk);
    n_memset(zero, 0, 16);
    aes128_encrypt_block(rk, zero, h);
    n_memcpy(j0, nonce, 12);
    put_be32(j0 + 12, 1);
    if (pt_len > 0) aes128_ctr(rk, j0, pt, pt_len, ct);
    aes128_gcm_auth(rk, h, j0, aad, aad_len, ct, pt_len, tag);
    return true;
}

bool aes128_gcm_decrypt(const u8 key[16], const u8 nonce[12],
                        const u8 *aad, usize aad_len,
                        const u8 *ct, usize ct_len,
                        const u8 tag[16], u8 *pt) {
    u8 rk[176], zero[16], h[16], j0[16], exp_tag[16];
    aes128_expand(key, rk);
    n_memset(zero, 0, 16);
    aes128_encrypt_block(rk, zero, h);
    n_memcpy(j0, nonce, 12);
    put_be32(j0 + 12, 1);
    aes128_gcm_auth(rk, h, j0, aad, aad_len, ct, ct_len, exp_tag);
    u8 diff = 0;
    for (int i = 0; i < 16; i++) diff |= (u8)(exp_tag[i] ^ tag[i]);
    if (diff != 0) return false;
    if (ct_len > 0) aes128_ctr(rk, j0, ct, ct_len, pt);
    return true;
}

/* ================= ChaCha20-Poly1305 (RFC 8439) ================= */

#define QROUND(a, b, c, d) do { \
    a += b; d ^= a; d = rotl32(d, 16); \
    c += d; b ^= c; b = rotl32(b, 12); \
    a += b; d ^= a; d = rotl32(d, 8);  \
    c += d; b ^= c; b = rotl32(b, 7);  \
} while (0)

static void chacha20_block(const u8 key[32], u32 ctr, const u8 nonce[12], u8 out[64]) {
    u32 st[16] = {
        0x61707865, 0x3320646e, 0x79622d32, 0x6b206574,
        le32(key + 0),  le32(key + 4),  le32(key + 8),  le32(key + 12),
        le32(key + 16), le32(key + 20), le32(key + 24), le32(key + 28),
        ctr, le32(nonce + 0), le32(nonce + 4), le32(nonce + 8),
    };
    u32 x[16];
    for (int i = 0; i < 16; i++) x[i] = st[i];
    for (int i = 0; i < 10; i++) {
        QROUND(x[0], x[4], x[8],  x[12]); QROUND(x[1], x[5], x[9],  x[13]);
        QROUND(x[2], x[6], x[10], x[14]); QROUND(x[3], x[7], x[11], x[15]);
        QROUND(x[0], x[5], x[10], x[15]); QROUND(x[1], x[6], x[11], x[12]);
        QROUND(x[2], x[7], x[8],  x[13]); QROUND(x[3], x[4], x[9],  x[14]);
    }
    for (int i = 0; i < 16; i++) put_le32(out + i * 4, x[i] + st[i]);
}

static void chacha20_xor(const u8 key[32], u32 ctr, const u8 nonce[12],
                         const u8 *in, usize len, u8 *out) {
    usize off = 0;
    while (off < len) {
        u8 ks[64];
        chacha20_block(key, ctr++, nonce, ks);
        usize take = len - off;
        if (take > 64) take = 64;
        for (usize i = 0; i < take; i++) out[off + i] = in[off + i] ^ ks[i];
        off += take;
    }
}

typedef struct {
    u32 r[5], h[5], pad[4];
    u8  buf[16];
    usize leftover;
} Poly1305Ctx;

static void poly_init(Poly1305Ctx *st, const u8 key[32]) {
    st->r[0] = (le32(key + 0)) & 0x3FFFFFF;
    st->r[1] = (le32(key + 3) >> 2) & 0x3FFFF03;
    st->r[2] = (le32(key + 6) >> 4) & 0x3FFC0FF;
    st->r[3] = (le32(key + 9) >> 6) & 0x3F03FFF;
    st->r[4] = (le32(key + 12) >> 8) & 0x00FFFFF;
    for (int i = 0; i < 5; i++) st->h[i] = 0;
    for (int i = 0; i < 4; i++) st->pad[i] = le32(key + 16 + i * 4);
    st->leftover = 0;
}

static void poly_block(Poly1305Ctx *st, const u8 m[16], int final) {
    u32 hibit = final ? 0 : (1U << 24);
    u32 r0 = st->r[0], r1 = st->r[1], r2 = st->r[2], r3 = st->r[3], r4 = st->r[4];
    u32 s1 = r1 * 5, s2 = r2 * 5, s3 = r3 * 5, s4 = r4 * 5;
    u32 h0 = st->h[0] + (le32(m + 0) & 0x3FFFFFF);
    u32 h1 = st->h[1] + ((le32(m + 3) >> 2) & 0x3FFFFFF);
    u32 h2 = st->h[2] + ((le32(m + 6) >> 4) & 0x3FFFFFF);
    u32 h3 = st->h[3] + ((le32(m + 9) >> 6) & 0x3FFFFFF);
    u32 h4 = st->h[4] + ((le32(m + 12) >> 8) | hibit);

    u64 d0 = (u64)h0*r0 + (u64)h1*s4 + (u64)h2*s3 + (u64)h3*s2 + (u64)h4*s1;
    u64 d1 = (u64)h0*r1 + (u64)h1*r0 + (u64)h2*s4 + (u64)h3*s3 + (u64)h4*s2;
    u64 d2 = (u64)h0*r2 + (u64)h1*r1 + (u64)h2*r0 + (u64)h3*s4 + (u64)h4*s3;
    u64 d3 = (u64)h0*r3 + (u64)h1*r2 + (u64)h2*r1 + (u64)h3*r0 + (u64)h4*s4;
    u64 d4 = (u64)h0*r4 + (u64)h1*r3 + (u64)h2*r2 + (u64)h3*r1 + (u64)h4*r0;

    u32 c = (u32)(d0 >> 26); st->h[0] = (u32)d0 & 0x3FFFFFF; d1 += c;
    c = (u32)(d1 >> 26); st->h[1] = (u32)d1 & 0x3FFFFFF; d2 += c;
    c = (u32)(d2 >> 26); st->h[2] = (u32)d2 & 0x3FFFFFF; d3 += c;
    c = (u32)(d3 >> 26); st->h[3] = (u32)d3 & 0x3FFFFFF; d4 += c;
    c = (u32)(d4 >> 26); st->h[4] = (u32)d4 & 0x3FFFFFF; st->h[0] += c * 5;
    c = st->h[0] >> 26;  st->h[0] &= 0x3FFFFFF; st->h[1] += c;
}

static void poly_update(Poly1305Ctx *st, const u8 *m, usize bytes) {
    if (st->leftover) {
        usize want = 16 - st->leftover;
        if (want > bytes) want = bytes;
        n_memcpy(st->buf + st->leftover, m, want);
        bytes -= want; m += want; st->leftover += want;
        if (st->leftover < 16) return;
        poly_block(st, st->buf, 0);
        st->leftover = 0;
    }
    while (bytes >= 16) {
        poly_block(st, m, 0);
        m += 16; bytes -= 16;
    }
    if (bytes) { n_memcpy(st->buf, m, bytes); st->leftover = bytes; }
}

static void poly_finish(Poly1305Ctx *st, u8 mac[16]) {
    if (st->leftover) {
        st->buf[st->leftover++] = 1;
        while (st->leftover < 16) st->buf[st->leftover++] = 0;
        poly_block(st, st->buf, 1);
    }
    u32 h0 = st->h[0], h1 = st->h[1], h2 = st->h[2], h3 = st->h[3], h4 = st->h[4];
    u32 c = h1 >> 26; h1 &= 0x3FFFFFF; h2 += c;
    c = h2 >> 26; h2 &= 0x3FFFFFF; h3 += c;
    c = h3 >> 26; h3 &= 0x3FFFFFF; h4 += c;
    c = h4 >> 26; h4 &= 0x3FFFFFF; h0 += c * 5;
    c = h0 >> 26; h0 &= 0x3FFFFFF; h1 += c;

    u32 g0 = h0 + 5; c = g0 >> 26; g0 &= 0x3FFFFFF;
    u32 g1 = h1 + c; c = g1 >> 26; g1 &= 0x3FFFFFF;
    u32 g2 = h2 + c; c = g2 >> 26; g2 &= 0x3FFFFFF;
    u32 g3 = h3 + c; c = g3 >> 26; g3 &= 0x3FFFFFF;
    u32 g4 = h4 + c - (1U << 26);

    u32 mask = (g4 >> 31) - 1;
    h0 = (h0 & ~mask) | (g0 & mask); h1 = (h1 & ~mask) | (g1 & mask);
    h2 = (h2 & ~mask) | (g2 & mask); h3 = (h3 & ~mask) | (g3 & mask);
    h4 = (h4 & ~mask) | (g4 & mask);

    h0 = ((h0) | (h1 << 26)) & 0xFFFFFFFFU;
    h1 = ((h1 >> 6) | (h2 << 20)) & 0xFFFFFFFFU;
    h2 = ((h2 >> 12) | (h3 << 14)) & 0xFFFFFFFFU;
    h3 = ((h3 >> 18) | (h4 << 8)) & 0xFFFFFFFFU;

    u64 f = (u64)h0 + st->pad[0]; h0 = (u32)f;
    f = (u64)h1 + st->pad[1] + (f >> 32); h1 = (u32)f;
    f = (u64)h2 + st->pad[2] + (f >> 32); h2 = (u32)f;
    f = (u64)h3 + st->pad[3] + (f >> 32); h3 = (u32)f;
    put_le32(mac + 0, h0); put_le32(mac + 4, h1);
    put_le32(mac + 8, h2); put_le32(mac + 12, h3);
}

static void poly_pad16(Poly1305Ctx *st, usize len) {
    usize rem = len & 15;
    if (rem) {
        u8 z[16];
        n_memset(z, 0, 16);
        poly_update(st, z, 16 - rem);
    }
}

static void chacha_poly_tag(const u8 key[32], const u8 nonce[12],
                            const u8 *aad, usize aad_len,
                            const u8 *ct, usize ct_len, u8 tag[16]) {
    u8 otk[64];
    chacha20_block(key, 0, nonce, otk);
    Poly1305Ctx p;
    poly_init(&p, otk);
    if (aad_len) { poly_update(&p, aad, aad_len); poly_pad16(&p, aad_len); }
    if (ct_len)  { poly_update(&p, ct, ct_len);   poly_pad16(&p, ct_len); }
    u8 lens[16];
    put_le64(lens, aad_len);
    put_le64(lens + 8, ct_len);
    poly_update(&p, lens, 16);
    poly_finish(&p, tag);
}

bool chacha20_poly1305_encrypt(const u8 key[32], const u8 nonce[12],
                               const u8 *aad, usize aad_len,
                               const u8 *pt, usize pt_len,
                               u8 *ct, u8 tag[16]) {
    if (pt_len > 0) chacha20_xor(key, 1, nonce, pt, pt_len, ct);
    chacha_poly_tag(key, nonce, aad, aad_len, ct, pt_len, tag);
    return true;
}

bool chacha20_poly1305_decrypt(const u8 key[32], const u8 nonce[12],
                               const u8 *aad, usize aad_len,
                               const u8 *ct, usize ct_len,
                               const u8 tag[16], u8 *pt) {
    u8 exp_tag[16];
    chacha_poly_tag(key, nonce, aad, aad_len, ct, ct_len, exp_tag);
    u8 diff = 0;
    for (int i = 0; i < 16; i++) diff |= (u8)(exp_tag[i] ^ tag[i]);
    if (diff != 0) return false;
    if (ct_len > 0) chacha20_xor(key, 1, nonce, ct, ct_len, pt);
    return true;
}

/* ================= Startup Crypto Self-Tests ================= */

bool crypto_selftest(void) {
    /* 1. SHA-256("abc") */
    static const u8 exp_sha[32] = {
        0xba,0x78,0x16,0xbf,0x8f,0x01,0xcf,0xea,0x41,0x41,0x40,0xde,0x5d,0xae,0x22,0x23,
        0xb0,0x03,0x61,0xa3,0x96,0x17,0x7a,0x9c,0xb4,0x10,0xff,0x61,0xf2,0x00,0x15,0xad,
    };
    u8 out[32];
    sha256_oneshot((const u8 *)"abc", 3, out);
    if (n_memcmp(out, exp_sha, 32) != 0) return false;

    /* 2. X25519 RFC 7748 Section 6.1 vector */
    static const u8 sk[32] = {
        0xa5,0x46,0xe3,0x6b,0xf0,0x52,0x7c,0x9d,0x3b,0x16,0x15,0x4b,0x82,0x46,0x5e,0xdd,
        0x62,0x14,0x4c,0x0a,0xc1,0xfc,0x5a,0x18,0x50,0x6a,0x22,0x44,0xba,0x44,0x9a,0xc4,
    };
    static const u8 pk[32] = {
        0xe6,0xdb,0x68,0x67,0x58,0x30,0x30,0xdb,0x35,0x94,0xc1,0xa4,0x24,0xb1,0x5f,0x7c,
        0x72,0x66,0x24,0xec,0x26,0xb3,0x35,0x3b,0x10,0xa9,0x03,0xa6,0xd0,0xab,0x1c,0x4c,
    };
    static const u8 exp_ss[32] = {
        0xc3,0xda,0x55,0x37,0x9d,0xe9,0xc6,0x90,0x8e,0x94,0xea,0x4d,0xf2,0x8d,0x08,0x4f,
        0x32,0xec,0xcf,0x03,0x49,0x1c,0x71,0xf7,0x54,0xb4,0x07,0x55,0x77,0xa2,0x85,0x52,
    };
    x25519_scalarmult(out, sk, pk);
    if (n_memcmp(out, exp_ss, 32) != 0) return false;

    /* 3. AES-128-GCM roundtrip + tamper reject */
    u8 k16[16], n12[12], tag[16], ct[32], pt[32];
    n_memset(k16, 0x42, 16); n_memset(n12, 0x24, 12);
    const u8 *msg = (const u8 *)"Olive TLS 1.3 GCM!";
    usize mlen = 18;
    aes128_gcm_encrypt(k16, n12, (const u8 *)"aad", 3, msg, mlen, ct, tag);
    if (!aes128_gcm_decrypt(k16, n12, (const u8 *)"aad", 3, ct, mlen, tag, pt)) return false;
    if (n_memcmp(pt, msg, mlen) != 0) return false;
    tag[0] ^= 1;
    if (aes128_gcm_decrypt(k16, n12, (const u8 *)"aad", 3, ct, mlen, tag, pt)) return false;

    /* 4. ChaCha20-Poly1305 roundtrip + tamper reject */
    u8 k32[32];
    n_memset(k32, 0x5A, 32);
    chacha20_poly1305_encrypt(k32, n12, (const u8 *)"aad", 3, msg, mlen, ct, tag);
    if (!chacha20_poly1305_decrypt(k32, n12, (const u8 *)"aad", 3, ct, mlen, tag, pt)) return false;
    if (n_memcmp(pt, msg, mlen) != 0) return false;
    tag[15] ^= 0x80;
    if (chacha20_poly1305_decrypt(k32, n12, (const u8 *)"aad", 3, ct, mlen, tag, pt)) return false;

    return true;
}
