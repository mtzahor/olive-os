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

static void ssh_seq_nonce(u32 seqno, u8 nonce[12]) {
    n_memset(nonce, 0, 12);
    put_be32(nonce + 8, seqno);
}

void aes128_ctr_xor(const u8 key[16], u8 iv[16],
                    const u8 *in, usize len, u8 *out) {
    u8 rk[176];
    aes128_expand(key, rk);
    usize off = 0;
    while (off < len) {
        u8 ks[16];
        aes128_encrypt_block(rk, iv, ks);
        for (int j = 15; j >= 0; j--) {
            if (++iv[j] != 0) break;
        }
        usize take = len - off;
        if (take > 16) take = 16;
        for (usize i = 0; i < take; i++) out[off + i] = in[off + i] ^ ks[i];
        off += take;
    }
}

bool ssh_chacha20_poly1305_encrypt(const u8 k_main[32], const u8 k_hdr[32], u32 seqno,
                                   const u8 *plain_body, usize body_len,
                                   u8 *out_wire, usize *out_len) {
    if (!k_main || !k_hdr || !plain_body || !out_wire || !out_len) return false;
    u8 nonce[12], ks[64], otk[64];
    ssh_seq_nonce(seqno, nonce);

    u8 len_be[4];
    put_be32(len_be, (u32)body_len);
    chacha20_block(k_hdr, 0, nonce, ks);
    for (int i = 0; i < 4; i++) out_wire[i] = len_be[i] ^ ks[i];

    chacha20_block(k_main, 0, nonce, otk);
    if (body_len > 0) chacha20_xor(k_main, 1, nonce, plain_body, body_len, out_wire + 4);

    Poly1305Ctx p;
    poly_init(&p, otk);
    poly_update(&p, out_wire, 4 + body_len);
    poly_finish(&p, out_wire + 4 + body_len);
    *out_len = 4 + body_len + 16;
    return true;
}

bool ssh_chacha20_poly1305_decrypt_len(const u8 k_hdr[32], u32 seqno,
                                       const u8 enc_len[4], u32 *out_pkt_len) {
    if (!k_hdr || !enc_len || !out_pkt_len) return false;
    u8 nonce[12], ks[64], len_be[4];
    ssh_seq_nonce(seqno, nonce);
    chacha20_block(k_hdr, 0, nonce, ks);
    for (int i = 0; i < 4; i++) len_be[i] = enc_len[i] ^ ks[i];
    *out_pkt_len = be32(len_be);
    return true;
}

bool ssh_chacha20_poly1305_decrypt_body(const u8 k_main[32], u32 seqno,
                                        const u8 enc_len[4], const u8 *enc_body,
                                        usize body_len, const u8 tag[16],
                                        u8 *plain_out) {
    if (!k_main || !enc_len || !tag || (body_len > 0 && (!enc_body || !plain_out))) return false;
    u8 nonce[12], otk[64], exp_tag[16];
    ssh_seq_nonce(seqno, nonce);
    chacha20_block(k_main, 0, nonce, otk);

    Poly1305Ctx p;
    poly_init(&p, otk);
    poly_update(&p, enc_len, 4);
    if (body_len > 0) poly_update(&p, enc_body, body_len);
    poly_finish(&p, exp_tag);

    u8 diff = 0;
    for (int i = 0; i < 16; i++) diff |= (u8)(exp_tag[i] ^ tag[i]);
    if (diff != 0) return false;
    if (body_len > 0) chacha20_xor(k_main, 1, nonce, enc_body, body_len, plain_out);
    return true;
}

/* ================= SHA-512 & SHA-384 (FIPS 180-4) ================= */

static inline u64 rotr64(u64 x, u64 n) { return (x >> n) | (x << (64 - n)); }

static u64 be64(const u8 *p) {
    u64 v = 0;
    for (int i = 0; i < 8; i++) v = (v << 8) | p[i];
    return v;
}

static void put_be64(u8 *p, u64 v) {
    for (int i = 0; i < 8; i++) p[i] = (u8)(v >> ((7 - i) * 8));
}

static const u64 g_k512[80] = {
    0x428a2f98d728ae22ULL,0x7137449123ef65cdULL,0xb5c0fbcfec4d3b2fULL,0xe9b5dba58189dbbcULL,
    0x3956c25bf348b538ULL,0x59f111f1b605d019ULL,0x923f82a4af194f9bULL,0xab1c5ed5da6d8118ULL,
    0xd807aa98a3030242ULL,0x12835b0145706fbeULL,0x243185be4ee4b28cULL,0x550c7dc3d5ffb4e2ULL,
    0x72be5d74f27b896fULL,0x80deb1fe3b1696b1ULL,0x9bdc06a725c71235ULL,0xc19bf174cf692694ULL,
    0xe49b69c19ef14ad2ULL,0xefbe4786384f25e3ULL,0x0fc19dc68b8cd5b5ULL,0x240ca1cc77ac9c65ULL,
    0x2de92c6f592b0275ULL,0x4a7484aa6ea6e483ULL,0x5cb0a9dcbd41fbd4ULL,0x76f988da831153b5ULL,
    0x983e5152ee66dfabULL,0xa831c66d2db43210ULL,0xb00327c898fb213fULL,0xbf597fc7beef0ee4ULL,
    0xc6e00bf33da88fc2ULL,0xd5a79147930aa725ULL,0x06ca6351e003826fULL,0x142929670a0e6e70ULL,
    0x27b70a8546d22ffcULL,0x2e1b21385c26c926ULL,0x4d2c6dfc5ac42aedULL,0x53380d139d95b3dfULL,
    0x650a73548baf63deULL,0x766a0abb3c77b2a8ULL,0x81c2c92e47edaee6ULL,0x92722c851482353bULL,
    0xa2bfe8a14cf10364ULL,0xa81a664bbc423001ULL,0xc24b8b70d0f89791ULL,0xc76c51a30654be30ULL,
    0xd192e819d6ef5218ULL,0xd69906245565a910ULL,0xf40e35855771202aULL,0x106aa07032bbd1b8ULL,
    0x19a4c116b8d2d0c8ULL,0x1e376c085141ab53ULL,0x2748774cdf8eeb99ULL,0x34b0bcb5e19b48a8ULL,
    0x391c0cb3c5c95a63ULL,0x4ed8aa4ae3418acbULL,0x5b9cca4f7763e373ULL,0x682e6ff3d6b2b8a3ULL,
    0x748f82ee5defb2fcULL,0x78a5636f43172f60ULL,0x84c87814a1f0ab72ULL,0x8cc702081a6439ecULL,
    0x90befffa23631e28ULL,0xa4506cebde82bde9ULL,0xbef9a3f7b2c67915ULL,0xc67178f2e372532bULL,
    0xca273eceea26619cULL,0xd186b8c721c0c207ULL,0xeada7dd6cde0eb1eULL,0xf57d4f7fee6ed178ULL,
    0x06f067aa72176fbaULL,0x0a637dc5a2c898a6ULL,0x113f9804bef90daeULL,0x1b710b35131c471bULL,
    0x28db77f523047d84ULL,0x32caab7b40c72493ULL,0x3c9ebe0a15c9bebcULL,0x431d67c49c100d4cULL,
    0x4cc5d4becb3e42b6ULL,0x597f299cfc657e2aULL,0x5fcb6fab3ad6faecULL,0x6c44198c4a475817ULL,
};

static void sha512_block(Sha512Ctx *ctx, const u8 b[128]) {
    u64 w[80];
    for (int i = 0; i < 16; i++) w[i] = be64(b + i * 8);
    for (int i = 16; i < 80; i++) {
        u64 s0 = rotr64(w[i - 15], 1) ^ rotr64(w[i - 15], 8) ^ (w[i - 15] >> 7);
        u64 s1 = rotr64(w[i - 2], 19) ^ rotr64(w[i - 2], 61) ^ (w[i - 2] >> 6);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    u64 a = ctx->h[0], bb = ctx->h[1], c = ctx->h[2], d = ctx->h[3];
    u64 e = ctx->h[4], f = ctx->h[5], g = ctx->h[6], h = ctx->h[7];
    for (int i = 0; i < 80; i++) {
        u64 S1 = rotr64(e, 14) ^ rotr64(e, 18) ^ rotr64(e, 41);
        u64 ch = (e & f) ^ ((~e) & g);
        u64 t1 = h + S1 + ch + g_k512[i] + w[i];
        u64 S0 = rotr64(a, 28) ^ rotr64(a, 34) ^ rotr64(a, 39);
        u64 maj = (a & bb) ^ (a & c) ^ (bb & c);
        u64 t2 = S0 + maj;
        h = g; g = f; f = e; e = d + t1;
        d = c; c = bb; bb = a; a = t1 + t2;
    }
    ctx->h[0] += a; ctx->h[1] += bb; ctx->h[2] += c; ctx->h[3] += d;
    ctx->h[4] += e; ctx->h[5] += f;  ctx->h[6] += g; ctx->h[7] += h;
}

void sha512_init(Sha512Ctx *ctx) {
    ctx->h[0] = 0x6a09e667f3bcc908ULL; ctx->h[1] = 0xbb67ae8584caa73bULL;
    ctx->h[2] = 0x3c6ef372fe94f82bULL; ctx->h[3] = 0xa54ff53a5f1d36f1ULL;
    ctx->h[4] = 0x510e527fade682d1ULL; ctx->h[5] = 0x9b05688c2b3e6c1fULL;
    ctx->h[6] = 0x1f83d9abfb41bd6bULL; ctx->h[7] = 0x5be0cd19137e2179ULL;
    ctx->bits_lo = 0;
    ctx->bits_hi = 0;
    ctx->buf_len = 0;
}

void sha512_update(Sha512Ctx *ctx, const u8 *data, usize len) {
    u64 add_lo = (u64)len << 3;
    u64 add_hi = (u64)len >> 61;
    u64 new_lo = ctx->bits_lo + add_lo;
    if (new_lo < ctx->bits_lo) ctx->bits_hi++;
    ctx->bits_lo = new_lo;
    ctx->bits_hi += add_hi;

    while (len > 0) {
        usize take = 128 - ctx->buf_len;
        if (take > len) take = len;
        n_memcpy(ctx->buf + ctx->buf_len, data, take);
        ctx->buf_len += (u32)take;
        data += take;
        len -= take;
        if (ctx->buf_len == 128) {
            sha512_block(ctx, ctx->buf);
            ctx->buf_len = 0;
        }
    }
}

void sha512_final(Sha512Ctx *ctx, u8 out[64]) {
    ctx->buf[ctx->buf_len++] = 0x80;
    if (ctx->buf_len > 112) {
        while (ctx->buf_len < 128) ctx->buf[ctx->buf_len++] = 0;
        sha512_block(ctx, ctx->buf);
        ctx->buf_len = 0;
    }
    while (ctx->buf_len < 112) ctx->buf[ctx->buf_len++] = 0;
    put_be64(ctx->buf + 112, ctx->bits_hi);
    put_be64(ctx->buf + 120, ctx->bits_lo);
    sha512_block(ctx, ctx->buf);
    for (int i = 0; i < 8; i++) put_be64(out + i * 8, ctx->h[i]);
}

void sha512_oneshot(const u8 *data, usize len, u8 out[64]) {
    Sha512Ctx ctx;
    sha512_init(&ctx);
    if (len > 0) sha512_update(&ctx, data, len);
    sha512_final(&ctx, out);
}

void sha384_init(Sha512Ctx *ctx) {
    ctx->h[0] = 0xcbbb9d5dc1059ed8ULL; ctx->h[1] = 0x629a292a367cd507ULL;
    ctx->h[2] = 0x9159015a3070dd17ULL; ctx->h[3] = 0x152fecd8f70e5939ULL;
    ctx->h[4] = 0x67332667ffc00b31ULL; ctx->h[5] = 0x8eb44a8768581511ULL;
    ctx->h[6] = 0xdb0c2e0d64f98fa7ULL; ctx->h[7] = 0x47b5481dbefa4fa4ULL;
    ctx->bits_lo = 0;
    ctx->bits_hi = 0;
    ctx->buf_len = 0;
}

void sha384_update(Sha512Ctx *ctx, const u8 *data, usize len) {
    sha512_update(ctx, data, len);
}

void sha384_final(Sha512Ctx *ctx, u8 out[48]) {
    u8 full[64];
    sha512_final(ctx, full);
    n_memcpy(out, full, 48);
}

void sha384_oneshot(const u8 *data, usize len, u8 out[48]) {
    Sha512Ctx ctx;
    sha384_init(&ctx);
    if (len > 0) sha384_update(&ctx, data, len);
    sha384_final(&ctx, out);
}

static usize hash_len_for_id(u32 hash_id) {
    if (hash_id == HASH_ID_SHA256) return 32;
    if (hash_id == HASH_ID_SHA384) return 48;
    if (hash_id == HASH_ID_SHA512) return 64;
    return 0;
}

static void hash_oneshot_id(u32 hash_id, const u8 *data, usize len, u8 *out) {
    if (hash_id == HASH_ID_SHA256) sha256_oneshot(data, len, out);
    else if (hash_id == HASH_ID_SHA384) sha384_oneshot(data, len, out);
    else if (hash_id == HASH_ID_SHA512) sha512_oneshot(data, len, out);
}

/* ================= Big-Integer Montgomery Arithmetic (up to 4096-bit) ================= */

#define BN_MAX_LIMBS 64
typedef unsigned __int128 u128;

static void bn_be_to_limbs(u64 *out, usize nlimbs, const u8 *be, usize be_len) {
    n_memset(out, 0, nlimbs * sizeof(u64));
    for (usize i = 0; i < be_len; i++) {
        usize byte_pos = be_len - 1 - i;
        usize limb = byte_pos / 8;
        usize shift = (byte_pos & 7) * 8;
        if (limb < nlimbs) out[limb] |= ((u64)be[i]) << shift;
    }
}

static void bn_limbs_to_be(u8 *out, usize out_len, const u64 *in, usize nlimbs) {
    n_memset(out, 0, out_len);
    for (usize i = 0; i < out_len; i++) {
        usize byte_pos = out_len - 1 - i;
        usize limb = byte_pos / 8;
        usize shift = (byte_pos & 7) * 8;
        if (limb < nlimbs) out[i] = (u8)((in[limb] >> shift) & 0xFFU);
    }
}

static int bn_cmp(const u64 *a, const u64 *b, usize nl) {
    for (usize i = nl; i > 0; i--) {
        if (a[i - 1] < b[i - 1]) return -1;
        if (a[i - 1] > b[i - 1]) return 1;
    }
    return 0;
}

static bool bn_is_zero(const u64 *a, usize nl) {
    u64 v = 0;
    for (usize i = 0; i < nl; i++) v |= a[i];
    return v == 0;
}

static u64 bn_add(u64 *r, const u64 *a, const u64 *b, usize nl) {
    u128 carry = 0;
    for (usize i = 0; i < nl; i++) {
        u128 s = (u128)a[i] + (u128)b[i] + carry;
        r[i] = (u64)s;
        carry = s >> 64;
    }
    return (u64)carry;
}

static u64 bn_sub(u64 *r, const u64 *a, const u64 *b, usize nl) {
    u128 borrow = 0;
    for (usize i = 0; i < nl; i++) {
        u128 sub = (u128)b[i] + borrow;
        if ((u128)a[i] >= sub) {
            r[i] = (u64)((u128)a[i] - sub);
            borrow = 0;
        } else {
            r[i] = (u64)(((u128)1 << 64) + (u128)a[i] - sub);
            borrow = 1;
        }
    }
    return (u64)borrow;
}

static void bn_mod_add(u64 *r, const u64 *a, const u64 *b, const u64 *m, usize nl) {
    u64 c = bn_add(r, a, b, nl);
    if (c || bn_cmp(r, m, nl) >= 0) (void)bn_sub(r, r, m, nl);
}

static void bn_mod_sub(u64 *r, const u64 *a, const u64 *b, const u64 *m, usize nl) {
    u64 br = bn_sub(r, a, b, nl);
    if (br) (void)bn_add(r, r, m, nl);
}

static u64 mont_n0_inv(u64 n0) {
    u64 inv = 1;
    for (int i = 0; i < 6; i++) inv = inv * (2ULL - n0 * inv);
    return (u64)(0ULL - inv);
}

static void mont_mul(u64 *out, const u64 *a, const u64 *b,
                     const u64 *mod, u64 n0inv, usize nl) {
    u64 t[BN_MAX_LIMBS + 2];
    n_memset(t, 0, (nl + 2) * sizeof(u64));
    for (usize i = 0; i < nl; i++) {
        u128 c = 0;
        for (usize j = 0; j < nl; j++) {
            u128 s = (u128)t[j] + (u128)a[j] * (u128)b[i] + c;
            t[j] = (u64)s;
            c = s >> 64;
        }
        u128 s = (u128)t[nl] + c;
        t[nl] = (u64)s;
        t[nl + 1] = (u64)(s >> 64);

        u64 m = t[0] * n0inv;
        s = (u128)t[0] + (u128)m * (u128)mod[0];
        c = s >> 64;
        for (usize j = 1; j < nl; j++) {
            s = (u128)t[j] + (u128)m * (u128)mod[j] + c;
            t[j - 1] = (u64)s;
            c = s >> 64;
        }
        s = (u128)t[nl] + c;
        t[nl - 1] = (u64)s;
        t[nl] = t[nl + 1] + (u64)(s >> 64);
        t[nl + 1] = 0;
    }
    if (t[nl] || bn_cmp(t, mod, nl) >= 0) {
        (void)bn_sub(out, t, mod, nl);
    } else {
        n_memcpy(out, t, nl * sizeof(u64));
    }
}

static void mont_r2(u64 *r2, const u64 *mod, usize nl) {
    n_memset(r2, 0, nl * sizeof(u64));
    r2[0] = 1;
    usize bits = nl * 64 * 2;
    for (usize i = 0; i < bits; i++) {
        bn_mod_add(r2, r2, r2, mod, nl);
    }
}

static void mont_pow_bn(u64 *out_mont, const u64 *base_mont,
                        const u64 *exp, usize exp_nl,
                        const u64 *mod, u64 n0inv, usize nl) {
    u64 acc[BN_MAX_LIMBS];
    u64 one[BN_MAX_LIMBS];
    n_memset(one, 0, nl * sizeof(u64));
    one[0] = 1;
    u64 r2[BN_MAX_LIMBS];
    mont_r2(r2, mod, nl);
    mont_mul(acc, one, r2, mod, n0inv, nl);

    bool started = false;
    for (usize i = exp_nl; i > 0; i--) {
        u64 w = exp[i - 1];
        for (int bit = 63; bit >= 0; bit--) {
            if (started) {
                u64 sq[BN_MAX_LIMBS];
                mont_mul(sq, acc, acc, mod, n0inv, nl);
                n_memcpy(acc, sq, nl * sizeof(u64));
            }
            if ((w >> bit) & 1ULL) {
                if (!started) {
                    n_memcpy(acc, base_mont, nl * sizeof(u64));
                    started = true;
                } else {
                    u64 pr[BN_MAX_LIMBS];
                    mont_mul(pr, acc, base_mont, mod, n0inv, nl);
                    n_memcpy(acc, pr, nl * sizeof(u64));
                }
            }
        }
    }
    n_memcpy(out_mont, acc, nl * sizeof(u64));
}

/* ================= RSA Verify (PKCS#1 v1.5 & PSS, RFC 8017) ================= */

static bool rsa_modexp(const u8 *n, usize n_len, u64 e,
                       const u8 *sig, usize sig_len, u8 *em_out) {
    if (!n || !sig || !em_out) return false;
    if (n_len < 256 || n_len > 512 || sig_len != n_len) return false;
    if ((n[0] & 0x80U) == 0) return false; /* require canonical modulus MSB */
    if ((n[n_len - 1] & 1U) == 0) return false; /* modulus must be odd */
    if (e < 3 || (e & 1ULL) == 0) return false;

    usize nl = (n_len + 7) / 8;
    if (nl > BN_MAX_LIMBS) return false;
    u64 mod[BN_MAX_LIMBS], s_bn[BN_MAX_LIMBS], r2[BN_MAX_LIMBS];
    u64 s_mont[BN_MAX_LIMBS], res_mont[BN_MAX_LIMBS], res[BN_MAX_LIMBS], one[BN_MAX_LIMBS];
    bn_be_to_limbs(mod, nl, n, n_len);
    bn_be_to_limbs(s_bn, nl, sig, sig_len);
    if (bn_cmp(s_bn, mod, nl) >= 0) return false;

    u64 n0inv = mont_n0_inv(mod[0]);
    mont_r2(r2, mod, nl);
    mont_mul(s_mont, s_bn, r2, mod, n0inv, nl);
    mont_pow_bn(res_mont, s_mont, &e, 1, mod, n0inv, nl);
    n_memset(one, 0, nl * sizeof(u64));
    one[0] = 1;
    mont_mul(res, res_mont, one, mod, n0inv, nl);
    bn_limbs_to_be(em_out, n_len, res, nl);
    return true;
}

bool rsa_pkcs1_verify(const u8 *n, usize n_len, u64 e,
                      const u8 *sig, usize sig_len,
                      u32 hash_id, const u8 *digest, usize digest_len) {
    usize hlen = hash_len_for_id(hash_id);
    if (hlen == 0 || digest_len != hlen || !digest) return false;

    static const u8 pfx_256[19] = {
        0x30,0x31,0x30,0x0d,0x06,0x09,0x60,0x86,0x48,0x01,0x65,0x03,0x04,0x02,0x01,0x05,0x00,0x04,0x20
    };
    static const u8 pfx_384[19] = {
        0x30,0x41,0x30,0x0d,0x06,0x09,0x60,0x86,0x48,0x01,0x65,0x03,0x04,0x02,0x02,0x05,0x00,0x04,0x30
    };
    static const u8 pfx_512[19] = {
        0x30,0x51,0x30,0x0d,0x06,0x09,0x60,0x86,0x48,0x01,0x65,0x03,0x04,0x02,0x03,0x05,0x00,0x04,0x40
    };
    const u8 *pfx = (hash_id == HASH_ID_SHA256) ? pfx_256 :
                    (hash_id == HASH_ID_SHA384) ? pfx_384 : pfx_512;

    u8 em[512];
    if (!rsa_modexp(n, n_len, e, sig, sig_len, em)) return false;

    usize t_len = 19 + hlen;
    if (n_len < t_len + 11) return false;
    usize ps_len = n_len - t_len - 3;

    if (em[0] != 0x00 || em[1] != 0x01) return false;
    for (usize i = 0; i < ps_len; i++) {
        if (em[2 + i] != 0xFF) return false;
    }
    if (em[2 + ps_len] != 0x00) return false;
    if (n_memcmp(em + 3 + ps_len, pfx, 19) != 0) return false;
    if (n_memcmp(em + 3 + ps_len + 19, digest, hlen) != 0) return false;
    return true;
}

static void mgf1(u32 hash_id, const u8 *seed, usize seed_len, u8 *out, usize out_len) {
    usize hlen = hash_len_for_id(hash_id);
    u8 buf[128 + 4];
    u8 dg[64];
    n_memcpy(buf, seed, seed_len);
    u32 ctr = 0;
    usize off = 0;
    while (off < out_len) {
        put_be32(buf + seed_len, ctr++);
        hash_oneshot_id(hash_id, buf, seed_len + 4, dg);
        usize take = out_len - off;
        if (take > hlen) take = hlen;
        n_memcpy(out + off, dg, take);
        off += take;
    }
}

bool rsa_pss_verify(const u8 *n, usize n_len, u64 e,
                    const u8 *sig, usize sig_len,
                    u32 hash_id, const u8 *digest, usize digest_len,
                    bool strict_salt_len) {
    usize hlen = hash_len_for_id(hash_id);
    if (hlen == 0 || digest_len != hlen || !digest) return false;
    if (n_len < hlen + 2) return false;

    u8 em[512];
    if (!rsa_modexp(n, n_len, e, sig, sig_len, em)) return false;

    /* modBits = n_len * 8 (since n[0] & 0x80 is enforced), emBits = modBits - 1, top 1 bit must be 0 */
    if ((em[0] & 0x80U) != 0) return false;
    if (em[n_len - 1] != 0xBC) return false;

    usize db_len = n_len - hlen - 1;
    const u8 *h = em + db_len;
    u8 db[512];
    mgf1(hash_id, h, hlen, db, db_len);
    for (usize i = 0; i < db_len; i++) db[i] ^= em[i];
    db[0] &= 0x7FU;

    usize pos = 0;
    while (pos < db_len && db[pos] == 0x00) pos++;
    if (pos >= db_len || db[pos] != 0x01) return false;
    pos++;
    usize salt_len = db_len - pos;
    if (strict_salt_len && salt_len != hlen) return false;

    /* M' = 8x0x00 || mHash || salt */
    u8 mprime[8 + 64 + 512];
    n_memset(mprime, 0, 8);
    n_memcpy(mprime + 8, digest, hlen);
    if (salt_len > 0) n_memcpy(mprime + 8 + hlen, db + pos, salt_len);

    u8 hprime[64];
    hash_oneshot_id(hash_id, mprime, 8 + hlen + salt_len, hprime);
    return n_memcmp(hprime, h, hlen) == 0;
}

/* ================= ECDSA P-256 & P-384 (FIPS 186-4) ================= */

typedef struct {
    usize nl;          /* 4 for P-256, 6 for P-384 */
    u64 p[6];
    u64 p_n0inv;
    u64 p_r2[6];
    u64 p_one[6];      /* 1 in mont(p) */
    u64 p_minus2[6];
    u64 n[6];
    u64 n_n0inv;
    u64 n_r2[6];
    u64 n_minus2[6];
    u64 b_mont[6];
    u64 gx_mont[6];
    u64 gy_mont[6];
    u64 three_mont[6];
} EcCurve;

typedef struct {
    u64 x[6], y[6], z[6];
    bool inf;
} EcJac;

static void ec_fp_add(const EcCurve *c, u64 *r, const u64 *a, const u64 *b) {
    bn_mod_add(r, a, b, c->p, c->nl);
}
static void ec_fp_sub(const EcCurve *c, u64 *r, const u64 *a, const u64 *b) {
    bn_mod_sub(r, a, b, c->p, c->nl);
}
static void ec_fp_mul(const EcCurve *c, u64 *r, const u64 *a, const u64 *b) {
    mont_mul(r, a, b, c->p, c->p_n0inv, c->nl);
}
static void ec_fp_inv(const EcCurve *c, u64 *r, const u64 *a) {
    mont_pow_bn(r, a, c->p_minus2, c->nl, c->p, c->p_n0inv, c->nl);
}

static void ec_jac_double(const EcCurve *c, EcJac *out, const EcJac *p) {
    if (p->inf || bn_is_zero(p->y, c->nl)) { out->inf = true; return; }
    usize nl = c->nl;
    u64 delta[6], gamma[6], beta[6], alpha[6], t1[6], t2[6], x3[6], y3[6], z3[6];

    ec_fp_mul(c, delta, p->z, p->z);        /* Z^2 */
    ec_fp_mul(c, gamma, p->y, p->y);        /* Y^2 */
    ec_fp_mul(c, beta, p->x, gamma);        /* X*Y^2 */

    ec_fp_sub(c, t1, p->x, delta);          /* X - Z^2 */
    ec_fp_add(c, t2, p->x, delta);          /* X + Z^2 */
    ec_fp_mul(c, alpha, t1, t2);            /* X^2 - Z^4 */
    ec_fp_mul(c, alpha, alpha, c->three_mont); /* 3*(X^2 - Z^4) */

    ec_fp_add(c, t1, beta, beta);
    ec_fp_add(c, t1, t1, t1);               /* 4*beta */
    ec_fp_add(c, t2, t1, t1);               /* 8*beta */
    ec_fp_mul(c, x3, alpha, alpha);         /* alpha^2 */
    ec_fp_sub(c, x3, x3, t2);               /* alpha^2 - 8*beta */

    ec_fp_add(c, z3, p->y, p->z);           /* Y + Z */
    ec_fp_mul(c, z3, z3, z3);               /* (Y + Z)^2 */
    ec_fp_sub(c, z3, z3, gamma);
    ec_fp_sub(c, z3, z3, delta);            /* 2*Y*Z */

    ec_fp_sub(c, t2, t1, x3);               /* 4*beta - X3 */
    ec_fp_mul(c, y3, alpha, t2);            /* alpha*(4*beta - X3) */
    ec_fp_mul(c, t1, gamma, gamma);         /* Y^4 */
    ec_fp_add(c, t1, t1, t1);
    ec_fp_add(c, t1, t1, t1);
    ec_fp_add(c, t1, t1, t1);               /* 8*Y^4 */
    ec_fp_sub(c, y3, y3, t1);

    n_memcpy(out->x, x3, nl * sizeof(u64));
    n_memcpy(out->y, y3, nl * sizeof(u64));
    n_memcpy(out->z, z3, nl * sizeof(u64));
    out->inf = false;
}

static void ec_jac_add(const EcCurve *c, EcJac *out, const EcJac *p, const EcJac *q) {
    if (p->inf) { if (out != q) n_memcpy(out, q, sizeof(*out)); return; }
    if (q->inf) { if (out != p) n_memcpy(out, p, sizeof(*out)); return; }
    usize nl = c->nl;
    u64 z1z1[6], z2z2[6], u1[6], u2[6], s1[6], s2[6], h[6], r[6];
    u64 hh[6], hhh[6], v[6], t1[6], x3[6], y3[6], z3[6];

    ec_fp_mul(c, z1z1, p->z, p->z);
    ec_fp_mul(c, z2z2, q->z, q->z);
    ec_fp_mul(c, u1, p->x, z2z2);
    ec_fp_mul(c, u2, q->x, z1z1);
    ec_fp_mul(c, s1, p->y, q->z);
    ec_fp_mul(c, s1, s1, z2z2);
    ec_fp_mul(c, s2, q->y, p->z);
    ec_fp_mul(c, s2, s2, z1z1);

    if (bn_cmp(u1, u2, nl) == 0) {
        if (bn_cmp(s1, s2, nl) == 0) { ec_jac_double(c, out, p); return; }
        out->inf = true;
        return;
    }

    ec_fp_sub(c, h, u2, u1);
    ec_fp_sub(c, r, s2, s1);
    ec_fp_mul(c, hh, h, h);
    ec_fp_mul(c, hhh, hh, h);
    ec_fp_mul(c, v, u1, hh);

    ec_fp_mul(c, x3, r, r);
    ec_fp_sub(c, x3, x3, hhh);
    ec_fp_add(c, t1, v, v);
    ec_fp_sub(c, x3, x3, t1);

    ec_fp_sub(c, t1, v, x3);
    ec_fp_mul(c, y3, r, t1);
    ec_fp_mul(c, t1, s1, hhh);
    ec_fp_sub(c, y3, y3, t1);

    ec_fp_mul(c, z3, p->z, q->z);
    ec_fp_mul(c, z3, z3, h);

    n_memcpy(out->x, x3, nl * sizeof(u64));
    n_memcpy(out->y, y3, nl * sizeof(u64));
    n_memcpy(out->z, z3, nl * sizeof(u64));
    out->inf = false;
}

static void ec_jac_mul(const EcCurve *c, EcJac *out, const EcJac *base, const u64 *k) {
    EcJac acc;
    n_memset(&acc, 0, sizeof(acc));
    acc.inf = true;
    for (usize i = c->nl; i > 0; i--) {
        u64 w = k[i - 1];
        for (int bit = 63; bit >= 0; bit--) {
            EcJac tmp;
            ec_jac_double(c, &tmp, &acc);
            n_memcpy(&acc, &tmp, sizeof(acc));
            if ((w >> bit) & 1ULL) {
                ec_jac_add(c, &tmp, &acc, base);
                n_memcpy(&acc, &tmp, sizeof(acc));
            }
        }
    }
    n_memcpy(out, &acc, sizeof(*out));
}

static bool ec_parse_der_sig(const u8 *der, usize len, usize coord_bytes, u64 *r_out, u64 *s_out, usize nl) {
    if (!der || len < 8 || der[0] != 0x30) return false;
    usize p = 1;
    usize seq_len = 0;
    if (der[p] < 0x80) { seq_len = der[p++]; }
    else if (der[p] == 0x81 && p + 2 <= len) {
        seq_len = der[p + 1];
        if (seq_len < 0x80) return false;
        p += 2;
    } else return false;
    if (p + seq_len != len) return false;

    u64 *dst[2] = { r_out, s_out };
    for (int k = 0; k < 2; k++) {
        if (p + 2 > len || der[p++] != 0x02) return false;
        usize ilen = der[p++];
        if (ilen == 0 || ilen >= 0x80 || p + ilen > len) return false;
        /* Minimal positive DER INTEGER check */
        if (der[p] & 0x80) return false;
        if (ilen > 1 && der[p] == 0x00 && (der[p + 1] & 0x80) == 0) return false;
        const u8 *bytes = der + p;
        p += ilen;
        if (ilen > 0 && bytes[0] == 0x00) { bytes++; ilen--; }
        if (ilen == 0 || ilen > coord_bytes) return false;
        bn_be_to_limbs(dst[k], nl, bytes, ilen);
    }
    return p == len;
}

static bool ec_verify_generic(const EcCurve *c, const u8 *pub_xy, usize coord_bytes,
                              const u8 *digest, const u8 *der_sig, usize sig_len) {
    usize nl = c->nl;
    u64 qx[6], qy[6], qx_m[6], qy_m[6];
    bn_be_to_limbs(qx, nl, pub_xy, coord_bytes);
    bn_be_to_limbs(qy, nl, pub_xy + coord_bytes, coord_bytes);
    if (bn_cmp(qx, c->p, nl) >= 0 || bn_cmp(qy, c->p, nl) >= 0) return false;

    mont_mul(qx_m, qx, c->p_r2, c->p, c->p_n0inv, nl);
    mont_mul(qy_m, qy, c->p_r2, c->p, c->p_n0inv, nl);

    /* Validate Q is on curve: y^2 == x^3 - 3x + b mod p */
    u64 lhs[6], rhs[6], tx[6];
    ec_fp_mul(c, lhs, qy_m, qy_m);
    ec_fp_mul(c, rhs, qx_m, qx_m);
    ec_fp_mul(c, rhs, rhs, qx_m);
    ec_fp_mul(c, tx, c->three_mont, qx_m);
    ec_fp_sub(c, rhs, rhs, tx);
    ec_fp_add(c, rhs, rhs, c->b_mont);
    if (bn_cmp(lhs, rhs, nl) != 0) return false;

    u64 r[6], s[6];
    if (!ec_parse_der_sig(der_sig, sig_len, coord_bytes, r, s, nl)) return false;
    if (bn_is_zero(r, nl) || bn_cmp(r, c->n, nl) >= 0) return false;
    if (bn_is_zero(s, nl) || bn_cmp(s, c->n, nl) >= 0) return false;

    u64 z[6];
    bn_be_to_limbs(z, nl, digest, coord_bytes);
    if (bn_cmp(z, c->n, nl) >= 0) (void)bn_sub(z, z, c->n, nl);

    u64 s_m[6], w_m[6], z_m[6], r_m[6], u1_m[6], u2_m[6], u1[6], u2[6], one[6];
    n_memset(one, 0, sizeof(one)); one[0] = 1;
    mont_mul(s_m, s, c->n_r2, c->n, c->n_n0inv, nl);
    mont_pow_bn(w_m, s_m, c->n_minus2, nl, c->n, c->n_n0inv, nl);
    mont_mul(z_m, z, c->n_r2, c->n, c->n_n0inv, nl);
    mont_mul(r_m, r, c->n_r2, c->n, c->n_n0inv, nl);
    mont_mul(u1_m, z_m, w_m, c->n, c->n_n0inv, nl);
    mont_mul(u2_m, r_m, w_m, c->n, c->n_n0inv, nl);
    mont_mul(u1, u1_m, one, c->n, c->n_n0inv, nl);
    mont_mul(u2, u2_m, one, c->n, c->n_n0inv, nl);

    EcJac G, Q, P1, P2, R;
    n_memset(&G, 0, sizeof(G)); n_memset(&Q, 0, sizeof(Q));
    n_memcpy(G.x, c->gx_mont, nl * sizeof(u64));
    n_memcpy(G.y, c->gy_mont, nl * sizeof(u64));
    n_memcpy(G.z, c->p_one, nl * sizeof(u64));
    n_memcpy(Q.x, qx_m, nl * sizeof(u64));
    n_memcpy(Q.y, qy_m, nl * sizeof(u64));
    n_memcpy(Q.z, c->p_one, nl * sizeof(u64));

    ec_jac_mul(c, &P1, &G, u1);
    ec_jac_mul(c, &P2, &Q, u2);
    ec_jac_add(c, &R, &P1, &P2);
    if (R.inf || bn_is_zero(R.z, nl)) return false;

    u64 zinv[6], zinv2[6], rx_m[6], rx[6];
    ec_fp_inv(c, zinv, R.z);
    ec_fp_mul(c, zinv2, zinv, zinv);
    ec_fp_mul(c, rx_m, R.x, zinv2);
    mont_mul(rx, rx_m, one, c->p, c->p_n0inv, nl);
    if (bn_cmp(rx, c->n, nl) >= 0) (void)bn_sub(rx, rx, c->n, nl);
    return bn_cmp(rx, r, nl) == 0;
}

static void ec_init_curve(EcCurve *c, usize nl,
                          const u64 *p, const u64 *n,
                          const u64 *b, const u64 *gx, const u64 *gy) {
    n_memset(c, 0, sizeof(*c));
    c->nl = nl;
    n_memcpy(c->p, p, nl * sizeof(u64));
    n_memcpy(c->n, n, nl * sizeof(u64));
    c->p_n0inv = mont_n0_inv(p[0]);
    c->n_n0inv = mont_n0_inv(n[0]);
    mont_r2(c->p_r2, c->p, nl);
    mont_r2(c->n_r2, c->n, nl);

    u64 one[6] = { 1, 0, 0, 0, 0, 0 };
    u64 two[6] = { 2, 0, 0, 0, 0, 0 };
    u64 three[6] = { 3, 0, 0, 0, 0, 0 };
    mont_mul(c->p_one, one, c->p_r2, c->p, c->p_n0inv, nl);
    (void)bn_sub(c->p_minus2, c->p, two, nl);
    (void)bn_sub(c->n_minus2, c->n, two, nl);
    mont_mul(c->b_mont, b, c->p_r2, c->p, c->p_n0inv, nl);
    mont_mul(c->gx_mont, gx, c->p_r2, c->p, c->p_n0inv, nl);
    mont_mul(c->gy_mont, gy, c->p_r2, c->p, c->p_n0inv, nl);
    mont_mul(c->three_mont, three, c->p_r2, c->p, c->p_n0inv, nl);
}

bool ecdsa_p256_verify(const u8 pub_xy[64], const u8 digest[32],
                       const u8 *der_sig, usize sig_len) {
    static bool s_inited = false;
    static EcCurve s_p256;
    if (!s_inited) {
        static const u64 P[4]  = { 0xffffffffffffffffULL, 0x00000000ffffffffULL, 0x0000000000000000ULL, 0xffffffff00000001ULL };
        static const u64 N[4]  = { 0xf3b9cac2fc632551ULL, 0xbce6faada7179e84ULL, 0xffffffffffffffffULL, 0xffffffff00000000ULL };
        static const u64 B[4]  = { 0x3bce3c3e27d2604bULL, 0x651d06b0cc53b0f6ULL, 0xb3ebbd55769886bcULL, 0x5ac635d8aa3a93e7ULL };
        static const u64 GX[4] = { 0xf4a13945d898c296ULL, 0x77037d812deb33a0ULL, 0xf8bce6e563a440f2ULL, 0x6b17d1f2e12c4247ULL };
        static const u64 GY[4] = { 0xcbb6406837bf51f5ULL, 0x2bce33576b315eceULL, 0x8ee7eb4a7c0f9e16ULL, 0x4fe342e2fe1a7f9bULL };
        ec_init_curve(&s_p256, 4, P, N, B, GX, GY);
        s_inited = true;
    }
    return ec_verify_generic(&s_p256, pub_xy, 32, digest, der_sig, sig_len);
}

bool ecdsa_p384_verify(const u8 pub_xy[96], const u8 digest[48],
                       const u8 *der_sig, usize sig_len) {
    static bool s_inited = false;
    static EcCurve s_p384;
    if (!s_inited) {
        static const u64 P[6]  = {
            0x00000000ffffffffULL, 0xffffffff00000000ULL, 0xfffffffffffffffeULL,
            0xffffffffffffffffULL, 0xffffffffffffffffULL, 0xffffffffffffffffULL
        };
        static const u64 N[6]  = {
            0xecec196accc52973ULL, 0x581a0db248b0a77aULL, 0xc7634d81f4372ddfULL,
            0xffffffffffffffffULL, 0xffffffffffffffffULL, 0xffffffffffffffffULL
        };
        static const u64 B[6]  = {
            0x2a85c8edd3ec2aefULL, 0xc656398d8a2ed19dULL, 0x0314088f5013875aULL,
            0x181d9c6efe814112ULL, 0x988e056be3f82d19ULL, 0xb3312fa7e23ee7e4ULL
        };
        static const u64 GX[6] = {
            0x3a545e3872760ab7ULL, 0x5502f25dbf55296cULL, 0x59f741e082542a38ULL,
            0x6e1d3b628ba79b98ULL, 0x8eb1c71ef320ad74ULL, 0xaa87ca22be8b0537ULL
        };
        static const u64 GY[6] = {
            0x7a431d7c90ea0e5fULL, 0x0a60b1ce1d7e819dULL, 0xe9da3113b5f0b8c0ULL,
            0xf8f41dbd289a147cULL, 0x5d9e98bf9292dc29ULL, 0x3617de4a96262c6fULL
        };
        ec_init_curve(&s_p384, 6, P, N, B, GX, GY);
        s_inited = true;
    }
    return ec_verify_generic(&s_p384, pub_xy, 48, digest, der_sig, sig_len);
}

/* ================= Ed25519 Verify (RFC 8032) ================= */

static const gf g_ed_d = {
    0x78a3,0x1359,0x4dca,0x75eb,0xd8ab,0x4141,0x0a4d,0x0070,
    0xe898,0x7779,0x4079,0x8cc7,0xfe73,0x2b6f,0x6cee,0x5203
};
static const gf g_ed_d2 = {
    0xf159,0x26b2,0x9b94,0xebd6,0xb156,0x8283,0x149a,0x00e0,
    0xd130,0xeef3,0x80f2,0x198e,0xfce7,0x56df,0xd9dc,0x2406
};
static const gf g_ed_I = {
    0xa0b0,0x4a0e,0x1b27,0xc4ee,0xe478,0xad2f,0x1806,0x2f43,
    0xd7a7,0x3dfb,0x0099,0x2b4d,0xdf0b,0x4fc1,0x2480,0x2b83
};
static const gf g_ed_bx = {
    0xd51a,0x8f25,0x2d60,0xc956,0xa7b2,0x9525,0xc760,0x692c,
    0xdc5c,0xfdd6,0xe231,0xc0a4,0x53fe,0xcd6e,0x36d3,0x2169
};
static const gf g_ed_by = {
    0x6658,0x6666,0x6666,0x6666,0x6666,0x6666,0x6666,0x6666,
    0x6666,0x6666,0x6666,0x6666,0x6666,0x6666,0x6666,0x6666
};
static const gf g_ed_0 = { 0 };
static const gf g_ed_1 = { 1 };

static const u64 g_ed_L[4] = {
    0x5812631a5cf5d3edULL, 0x14def9dea2f79cd6ULL,
    0x0000000000000000ULL, 0x1000000000000000ULL
};

static const u64 g_ed_p[4] = {
    0xffffffffffffffedULL, 0xffffffffffffffffULL,
    0xffffffffffffffffULL, 0x7fffffffffffffffULL
};

static void ed_pow2523(gf o, const gf i) {
    gf c;
    for (int a = 0; a < 16; a++) c[a] = i[a];
    for (int a = 250; a >= 0; a--) {
        gf_sq(c, c);
        if (a != 1) gf_mul(c, c, i);
    }
    for (int a = 0; a < 16; a++) o[a] = c[a];
}

static bool ed_eq(const gf a, const gf b) {
    u8 c[32], d[32];
    pack25519(c, a);
    pack25519(d, b);
    return n_memcmp(c, d, 32) == 0;
}

static void ed_add(gf p[4], const gf q[4]) {
    gf a, b, c, d, t, e, f, g, h;
    gf_sub(a, p[1], p[0]); gf_sub(t, q[1], q[0]); gf_mul(a, a, t);
    gf_add(b, p[0], p[1]); gf_add(t, q[0], q[1]); gf_mul(b, b, t);
    gf_mul(c, p[3], q[3]); gf_mul(c, c, g_ed_d2);
    gf_mul(d, p[2], q[2]); gf_add(d, d, d);
    gf_sub(e, b, a); gf_sub(f, d, c); gf_add(g, d, c); gf_add(h, b, a);
    gf_mul(p[0], e, f); gf_mul(p[1], h, g);
    gf_mul(p[2], g, f); gf_mul(p[3], e, h);
}

static void ed_cswap(gf p[4], gf q[4], int b) {
    for (int i = 0; i < 4; i++) sel25519(p[i], q[i], b);
}

static void ed_scalarmult(gf p[4], const gf q[4], const u8 s[32]) {
    gf t[4];
    for (int i = 0; i < 4; i++) n_memcpy(t[i], q[i], sizeof(gf));
    n_memcpy(p[0], g_ed_0, sizeof(gf));
    n_memcpy(p[1], g_ed_1, sizeof(gf));
    n_memcpy(p[2], g_ed_1, sizeof(gf));
    n_memcpy(p[3], g_ed_0, sizeof(gf));
    for (int i = 255; i >= 0; i--) {
        int b = (s[i >> 3] >> (i & 7)) & 1;
        ed_cswap(p, t, b);
        ed_add(t, p);
        ed_add(p, p);
        ed_cswap(p, t, b);
    }
}

static void ed_scalarbase(gf p[4], const u8 s[32]) {
    gf q[4];
    n_memcpy(q[0], g_ed_bx, sizeof(gf));
    n_memcpy(q[1], g_ed_by, sizeof(gf));
    n_memcpy(q[2], g_ed_1, sizeof(gf));
    gf_mul(q[3], g_ed_bx, g_ed_by);
    ed_scalarmult(p, q, s);
}

static bool ed_unpackneg(gf r[4], const u8 p[32]) {
    /* Reject non-canonical y >= 2^255 - 19 */
    u64 yl[4];
    n_memset(yl, 0, sizeof(yl));
    for (int i = 0; i < 32; i++) {
        u8 byte = (i == 31) ? (u8)(p[i] & 0x7FU) : p[i];
        yl[i >> 3] |= ((u64)byte) << ((i & 7) * 8);
    }
    if (bn_cmp(yl, g_ed_p, 4) >= 0) return false;

    gf t, chk, num, den, den2, den4, den6;
    n_memcpy(r[2], g_ed_1, sizeof(gf));
    unpack25519(r[1], p);
    gf_sq(num, r[1]);
    gf_mul(den, num, g_ed_d);
    gf_sub(num, num, r[2]);
    gf_add(den, r[2], den);
    gf_sq(den2, den);
    gf_sq(den4, den2);
    gf_mul(den6, den4, den2);
    gf_mul(t, den6, num);
    gf_mul(t, t, den);
    ed_pow2523(t, t);
    gf_mul(t, t, num);
    gf_mul(t, t, den);
    gf_mul(t, t, den);
    gf_mul(r[0], t, den);

    gf_sq(chk, r[0]);
    gf_mul(chk, chk, den);
    if (!ed_eq(chk, num)) gf_mul(r[0], r[0], g_ed_I);
    gf_sq(chk, r[0]);
    gf_mul(chk, chk, den);
    if (!ed_eq(chk, num)) return false;

    u8 xpack[32];
    pack25519(xpack, r[0]);
    int sign = p[31] >> 7;
    if (ed_eq(r[0], g_ed_0) && sign) return false;
    if ((xpack[0] & 1) == sign) gf_sub(r[0], g_ed_0, r[0]);
    gf_mul(r[3], r[0], r[1]);
    return true;
}

static void ed_modL(u8 r[32], const u8 h[64]) {
    i64 x[64];
    for (int i = 0; i < 64; i++) x[i] = h[i];
    static const i64 Lbytes[32] = {
        0xed,0xd3,0xf5,0x5c,0x1a,0x63,0x12,0x58,
        0xd6,0x9c,0xf7,0xa2,0xde,0xf9,0xde,0x14,
        0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0x10
    };
    for (int i = 63; i >= 32; i--) {
        i64 carry = 0;
        for (int j = i - 32; j < i - 12; j++) {
            x[j] += carry - 16 * x[i] * Lbytes[j - (i - 32)];
            carry = (x[j] + 128) >> 8;
            x[j] -= carry * 256;
        }
        x[i - 12] += carry;
        x[i] = 0;
    }
    i64 carry = 0;
    for (int j = 0; j < 32; j++) {
        x[j] += carry - (x[31] >> 4) * Lbytes[j];
        carry = x[j] >> 8;
        x[j] &= 255;
    }
    for (int j = 0; j < 32; j++) x[j] -= carry * Lbytes[j];
    for (int i = 0; i < 32; i++) {
        x[i + 1] += x[i] >> 8;
        r[i] = (u8)(x[i] & 255);
    }
}

bool ed25519_verify(const u8 pub[32], const u8 *msg, usize msg_len,
                    const u8 sig[64]) {
    if (!pub || !sig || (msg_len > 0 && !msg)) return false;

    /* Enforce canonical 0 <= S < L */
    u64 sl[4];
    n_memset(sl, 0, sizeof(sl));
    for (int i = 0; i < 32; i++) sl[i >> 3] |= ((u64)sig[32 + i]) << ((i & 7) * 8);
    if (bn_cmp(sl, g_ed_L, 4) >= 0) return false;

    gf q[4];
    if (!ed_unpackneg(q, pub)) return false;

    Sha512Ctx sc;
    sha512_init(&sc);
    sha512_update(&sc, sig, 32);
    sha512_update(&sc, pub, 32);
    if (msg_len > 0) sha512_update(&sc, msg, msg_len);
    u8 h[64], k[32];
    sha512_final(&sc, h);
    ed_modL(k, h);

    gf p[4], t[4];
    ed_scalarmult(p, q, k);
    ed_scalarbase(t, sig + 32);
    ed_add(p, t);

    gf tx, ty;
    gf_inv(t[2], p[2]);
    gf_mul(tx, p[0], t[2]);
    gf_mul(ty, p[1], t[2]);
    u8 x_out[32], y_out[32];
    pack25519(x_out, tx);
    pack25519(y_out, ty);
    y_out[31] ^= (u8)((x_out[0] & 1) << 7);
    return n_memcmp(y_out, sig, 32) == 0;
}

static void ed_encode_point(u8 out[32], const gf p[4]) {
    gf zinv, tx, ty;
    gf_inv(zinv, p[2]);
    gf_mul(tx, p[0], zinv);
    gf_mul(ty, p[1], zinv);
    u8 xb[32];
    pack25519(xb, tx);
    pack25519(out, ty);
    out[31] ^= (u8)((xb[0] & 1) << 7);
}

static void ed_reduce_scalar_64(u8 out[32], const i64 x_in[64]) {
    i64 x[64];
    for (int i = 0; i < 64; i++) x[i] = x_in[i];
    static const i64 Lbytes[32] = {
        0xed,0xd3,0xf5,0x5c,0x1a,0x63,0x12,0x58,
        0xd6,0x9c,0xf7,0xa2,0xde,0xf9,0xde,0x14,
        0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0x10
    };
    for (int i = 63; i >= 32; i--) {
        i64 carry = 0;
        for (int j = i - 32; j < i - 12; j++) {
            x[j] += carry - 16 * x[i] * Lbytes[j - (i - 32)];
            carry = (x[j] + 128) >> 8;
            x[j] -= carry * 256;
        }
        x[i - 12] += carry;
        x[i] = 0;
    }
    i64 carry = 0;
    for (int j = 0; j < 32; j++) {
        x[j] += carry - (x[31] >> 4) * Lbytes[j];
        carry = x[j] >> 8;
        x[j] &= 255;
    }
    for (int j = 0; j < 32; j++) x[j] -= carry * Lbytes[j];
    for (int i = 0; i < 32; i++) {
        x[i + 1] += x[i] >> 8;
        out[i] = (u8)(x[i] & 255);
    }
}

void ed25519_pubkey(const u8 seed[32], u8 pub[32]) {
    u8 az[64];
    sha512_oneshot(seed, 32, az);
    az[0] &= 248;
    az[31] &= 127;
    az[31] |= 64;
    gf p[4];
    ed_scalarbase(p, az);
    ed_encode_point(pub, p);
}

void ed25519_sign(const u8 seed[32], const u8 pub[32],
                  const u8 *msg, usize msg_len, u8 sig[64]) {
    u8 az[64];
    sha512_oneshot(seed, 32, az);
    az[0] &= 248;
    az[31] &= 127;
    az[31] |= 64;

    Sha512Ctx sc;
    sha512_init(&sc);
    sha512_update(&sc, az + 32, 32);
    if (msg_len > 0) sha512_update(&sc, msg, msg_len);
    u8 hr[64], r[32];
    sha512_final(&sc, hr);
    ed_modL(r, hr);

    gf R[4];
    ed_scalarbase(R, r);
    ed_encode_point(sig, R);

    sha512_init(&sc);
    sha512_update(&sc, sig, 32);
    sha512_update(&sc, pub, 32);
    if (msg_len > 0) sha512_update(&sc, msg, msg_len);
    u8 hk[64], k[32];
    sha512_final(&sc, hk);
    ed_modL(k, hk);

    i64 x[64];
    for (int i = 0; i < 64; i++) x[i] = 0;
    for (int i = 0; i < 32; i++) x[i] = (i64)r[i];
    for (int i = 0; i < 32; i++) {
        for (int j = 0; j < 32; j++) {
            x[i + j] += (i64)k[i] * (i64)az[j];
        }
    }
    ed_reduce_scalar_64(sig + 32, x);
    /* Canonicalize if S >= L */
    u64 sl[4];
    n_memset(sl, 0, sizeof(sl));
    for (int i = 0; i < 32; i++) sl[i >> 3] |= ((u64)sig[32 + i]) << ((i & 7) * 8);
    if (bn_cmp(sl, g_ed_L, 4) >= 0) {
        u64 borrow = 0;
        for (int i = 0; i < 4; i++) {
            u64 d = sl[i] - g_ed_L[i] - borrow;
            borrow = (sl[i] < g_ed_L[i] + borrow) ? 1ULL : 0ULL;
            sl[i] = d;
        }
        for (int i = 0; i < 32; i++) sig[32 + i] = (u8)(sl[i >> 3] >> ((i & 7) * 8));
    }
}

/* ================= Startup Crypto Self-Tests ================= */

bool crypto_selftest(void) {
    /* 1. SHA-256("abc") */
    static const u8 exp_sha[32] = {
        0xba,0x78,0x16,0xbf,0x8f,0x01,0xcf,0xea,0x41,0x41,0x40,0xde,0x5d,0xae,0x22,0x23,
        0xb0,0x03,0x61,0xa3,0x96,0x17,0x7a,0x9c,0xb4,0x10,0xff,0x61,0xf2,0x00,0x15,0xad,
    };
    u8 out[64];
    sha256_oneshot((const u8 *)"abc", 3, out);
    if (n_memcmp(out, exp_sha, 32) != 0) return false;

    /* 1b. SHA-384("abc") & SHA-512("abc") */
    static const u8 exp_sha384[48] = {
        0xcb,0x00,0x75,0x3f,0x45,0xa3,0x5e,0x8b,0xb5,0xa0,0x3d,0x69,0x9a,0xc6,0x50,0x07,
        0x27,0x2c,0x32,0xab,0x0e,0xde,0xd1,0x63,0x1a,0x8b,0x60,0x5a,0x43,0xff,0x5b,0xed,
        0x80,0x86,0x07,0x2b,0xa1,0xe7,0xcc,0x23,0x58,0xba,0xec,0xa1,0x34,0xc8,0x25,0xa7,
    };
    sha384_oneshot((const u8 *)"abc", 3, out);
    if (n_memcmp(out, exp_sha384, 48) != 0) return false;

    static const u8 exp_sha512[64] = {
        0xdd,0xaf,0x35,0xa1,0x93,0x61,0x7a,0xba,0xcc,0x41,0x73,0x49,0xae,0x20,0x41,0x31,
        0x12,0xe6,0xfa,0x4e,0x89,0xa9,0x7e,0xa2,0x0a,0x9e,0xee,0xe6,0x4b,0x55,0xd3,0x9a,
        0x21,0x92,0x99,0x2a,0x27,0x4f,0xc1,0xa8,0x36,0xba,0x3c,0x23,0xa3,0xfe,0xeb,0xbd,
        0x45,0x4d,0x44,0x23,0x64,0x3c,0xe8,0x0e,0x2a,0x9a,0xc9,0x4f,0xa5,0x4c,0xa4,0x9f,
    };
    sha512_oneshot((const u8 *)"abc", 3, out);
    if (n_memcmp(out, exp_sha512, 64) != 0) return false;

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

    /* 5. Ed25519 RFC 8032 Section 7.1 TEST 1 (empty message) + tamper reject */
    static const u8 ed_pub[32] = {
        0xd7,0x5a,0x98,0x01,0x82,0xb1,0x0a,0xb7,0xd5,0x4b,0xfe,0xd3,0xc9,0x64,0x07,0x3a,
        0x0e,0xe1,0x72,0xf3,0xda,0xa6,0x23,0x25,0xaf,0x02,0x1a,0x68,0xf7,0x07,0x51,0x1a,
    };
    static u8 ed_sig[64] = {
        0xe5,0x56,0x43,0x00,0xc3,0x60,0xac,0x72,0x90,0x86,0xe2,0xcc,0x80,0x6e,0x82,0x8a,
        0x84,0x87,0x7f,0x1e,0xb8,0xe5,0xd9,0x74,0xd8,0x73,0xe0,0x65,0x22,0x49,0x01,0x55,
        0x5f,0xb8,0x82,0x15,0x90,0xa3,0x3b,0xac,0xc6,0x1e,0x39,0x70,0x1c,0xf9,0xb4,0x6b,
        0xd2,0x5b,0xf5,0xf0,0x59,0x5b,0xbe,0x24,0x65,0x51,0x41,0x43,0x8e,0x7a,0x10,0x0b,
    };
    if (!ed25519_verify(ed_pub, NULL, 0, ed_sig)) return false;
    ed_sig[0] ^= 1;
    bool bad_ok = ed25519_verify(ed_pub, NULL, 0, ed_sig);
    ed_sig[0] ^= 1;
    if (bad_ok) return false;

    /* 5b. Ed25519 RFC 8032 TEST 1 keygen + sign exact match */
    static const u8 ed_seed[32] = {
        0x9d,0x61,0xb1,0x9d,0xef,0xfd,0x5a,0x60,0xba,0x84,0x4a,0xf4,0x92,0xec,0x2c,0xc4,
        0x44,0x49,0xc5,0x69,0x7b,0x32,0x69,0x19,0x70,0x3b,0xac,0x03,0x1c,0xae,0x7f,0x60,
    };
    u8 gen_pub[32], gen_sig[64];
    ed25519_pubkey(ed_seed, gen_pub);
    if (n_memcmp(gen_pub, ed_pub, 32) != 0) return false;
    ed25519_sign(ed_seed, gen_pub, NULL, 0, gen_sig);
    if (n_memcmp(gen_sig, ed_sig, 64) != 0) return false;

    /* 6. SSH chacha20-poly1305@openssh.com & aes128_ctr_xor roundtrip + tamper */
    u8 km[32], kh[32], swire[64], sdec[32];
    n_memset(km, 0x11, 32); n_memset(kh, 0x22, 32);
    usize swlen = 0; u32 declen = 0;
    if (!ssh_chacha20_poly1305_encrypt(km, kh, 7, msg, mlen, swire, &swlen)) return false;
    if (swlen != 4 + mlen + 16) return false;
    if (!ssh_chacha20_poly1305_decrypt_len(kh, 7, swire, &declen) || declen != mlen) return false;
    if (!ssh_chacha20_poly1305_decrypt_body(km, 7, swire, swire + 4, mlen, swire + 4 + mlen, sdec)) return false;
    if (n_memcmp(sdec, msg, mlen) != 0) return false;
    swire[4 + mlen] ^= 0x01;
    if (ssh_chacha20_poly1305_decrypt_body(km, 7, swire, swire + 4, mlen, swire + 4 + mlen, sdec)) return false;

    u8 iv1[16], iv2[16];
    n_memset(iv1, 0xFF, 16); n_memset(iv2, 0xFF, 16);
    aes128_ctr_xor(k16, iv1, msg, mlen, ct);
    aes128_ctr_xor(k16, iv2, ct, mlen, pt);
    if (n_memcmp(pt, msg, mlen) != 0) return false;

    return true;
}
