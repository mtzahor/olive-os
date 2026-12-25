#include "wifi_crypto.h"
#include "lib/string.h"

/*
 * Freestanding IEEE 802.11i / WPA2-PSK Crypto Module (no FPU/SSE, no heap):
 *   - SHA-1 & HMAC-SHA1
 *   - PBKDF2-HMAC-SHA1 (4096 iter -> 32-byte PMK)
 *   - IEEE 802.11i PRF-384 & PTK derivation
 *   - AES-128 block cipher (encrypt & decrypt)
 *   - RFC 3394 AES-128 Key Unwrap (for EAPOL M3 GTK)
 *   - IEEE 802.11i AES-128-CCMP encrypt & decrypt (non-QoS & QoS 3-address frames)
 */

static inline u32 rotl32(u32 x, u32 n) {
    return (x << n) | (x >> (32U - n));
}

static inline u32 load_be32(const u8 *p) {
    return ((u32)p[0] << 24) | ((u32)p[1] << 16) | ((u32)p[2] << 8) | (u32)p[3];
}

static inline void store_be32(u8 *p, u32 v) {
    p[0] = (u8)((v >> 24) & 0xFFU);
    p[1] = (u8)((v >> 16) & 0xFFU);
    p[2] = (u8)((v >> 8) & 0xFFU);
    p[3] = (u8)(v & 0xFFU);
}

static inline bool ct_equal(const u8 *a, const u8 *b, usize n) {
    u8 diff = 0;
    for (usize i = 0; i < n; i++) diff |= (u8)(a[i] ^ b[i]);
    return diff == 0;
}

/* ==================== SHA-1 & HMAC-SHA1 ==================== */

typedef struct {
    u32 h[5];
    u64 bit_len;
    u8  buf[64];
    usize buf_len;
} Sha1Ctx;

static void sha1_init(Sha1Ctx *c) {
    c->h[0] = 0x67452301U;
    c->h[1] = 0xEFCDAB89U;
    c->h[2] = 0x98BADCFEU;
    c->h[3] = 0x10325476U;
    c->h[4] = 0xC3D2E1F0U;
    c->bit_len = 0;
    c->buf_len = 0;
}

static void sha1_compress(Sha1Ctx *c, const u8 block[64]) {
    u32 w[80];
    for (int i = 0; i < 16; i++) w[i] = load_be32(block + i * 4);
    for (int i = 16; i < 80; i++) {
        w[i] = rotl32(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
    }

    u32 a = c->h[0], b = c->h[1], d = c->h[3], e = c->h[4], cc = c->h[2];
    for (int i = 0; i < 80; i++) {
        u32 f, k;
        if (i < 20) {
            f = (b & cc) | ((~b) & d);
            k = 0x5A827999U;
        } else if (i < 40) {
            f = b ^ cc ^ d;
            k = 0x6ED9EBA1U;
        } else if (i < 60) {
            f = (b & cc) | (b & d) | (cc & d);
            k = 0x8F1BBCDCU;
        } else {
            f = b ^ cc ^ d;
            k = 0xCA62C1D6U;
        }
        u32 tmp = rotl32(a, 5) + f + e + k + w[i];
        e = d;
        d = cc;
        cc = rotl32(b, 30);
        b = a;
        a = tmp;
    }
    c->h[0] += a;
    c->h[1] += b;
    c->h[2] += cc;
    c->h[3] += d;
    c->h[4] += e;
}

static void sha1_update(Sha1Ctx *c, const u8 *data, usize len) {
    c->bit_len += (u64)len * 8ULL;
    while (len > 0) {
        usize take = 64 - c->buf_len;
        if (take > len) take = len;
        memcpy(c->buf + c->buf_len, data, take);
        c->buf_len += take;
        data += take;
        len -= take;
        if (c->buf_len == 64) {
            sha1_compress(c, c->buf);
            c->buf_len = 0;
        }
    }
}

static void sha1_final(Sha1Ctx *c, u8 out[20]) {
    c->buf[c->buf_len++] = 0x80;
    if (c->buf_len > 56) {
        while (c->buf_len < 64) c->buf[c->buf_len++] = 0;
        sha1_compress(c, c->buf);
        c->buf_len = 0;
    }
    while (c->buf_len < 56) c->buf[c->buf_len++] = 0;
    store_be32(c->buf + 56, (u32)(c->bit_len >> 32));
    store_be32(c->buf + 60, (u32)(c->bit_len & 0xFFFFFFFFU));
    sha1_compress(c, c->buf);
    for (int i = 0; i < 5; i++) store_be32(out + i * 4, c->h[i]);
}

void wifi_sha1(const u8 *data, usize len, u8 out[20]) {
    Sha1Ctx c;
    sha1_init(&c);
    if (len > 0) sha1_update(&c, data, len);
    sha1_final(&c, out);
}

static void hmac_sha1_prepare(const u8 *key, usize key_len, Sha1Ctx *ipad_ctx, Sha1Ctx *opad_ctx) {
    u8 k[64];
    memset(k, 0, sizeof(k));
    if (key_len > 64) {
        wifi_sha1(key, key_len, k);
    } else if (key_len > 0) {
        memcpy(k, key, key_len);
    }
    u8 ipad[64], opad[64];
    for (int i = 0; i < 64; i++) {
        ipad[i] = (u8)(k[i] ^ 0x36U);
        opad[i] = (u8)(k[i] ^ 0x5CU);
    }
    sha1_init(ipad_ctx);
    sha1_update(ipad_ctx, ipad, 64);
    sha1_init(opad_ctx);
    sha1_update(opad_ctx, opad, 64);
}

void wifi_hmac_sha1(const u8 *key, usize key_len, const u8 *data, usize data_len, u8 out[20]) {
    Sha1Ctx ic, oc;
    hmac_sha1_prepare(key, key_len, &ic, &oc);
    if (data_len > 0) sha1_update(&ic, data, data_len);
    u8 inner[20];
    sha1_final(&ic, inner);
    sha1_update(&oc, inner, 20);
    sha1_final(&oc, out);
}

void wifi_pbkdf2_sha1(const u8 *pass, usize pass_len,
                      const u8 *ssid, usize ssid_len,
                      u32 iterations, u8 *out, usize out_len) {
    Sha1Ctx ic_base, oc_base;
    hmac_sha1_prepare(pass, pass_len, &ic_base, &oc_base);

    u32 block_idx = 1;
    usize produced = 0;
    while (produced < out_len) {
        u8 idx_be[4];
        store_be32(idx_be, block_idx);

        Sha1Ctx ic = ic_base;
        Sha1Ctx oc = oc_base;
        if (ssid_len > 0) sha1_update(&ic, ssid, ssid_len);
        sha1_update(&ic, idx_be, 4);
        u8 u[20], t[20];
        sha1_final(&ic, u);
        sha1_update(&oc, u, 20);
        sha1_final(&oc, u);
        memcpy(t, u, 20);

        for (u32 iter = 1; iter < iterations; iter++) {
            ic = ic_base;
            oc = oc_base;
            sha1_update(&ic, u, 20);
            sha1_final(&ic, u);
            sha1_update(&oc, u, 20);
            sha1_final(&oc, u);
            for (int j = 0; j < 20; j++) t[j] ^= u[j];
        }

        usize take = out_len - produced;
        if (take > 20) take = 20;
        memcpy(out + produced, t, take);
        produced += take;
        block_idx++;
    }
}

void wifi_prf384(const u8 key[32], const char *label,
                 const u8 *data, usize data_len, u8 out[48]) {
    usize label_len = strlen(label);
    u8 zero = 0;
    u8 buf[60];
    usize pos = 0;
    for (u8 counter = 0; counter < 3; counter++) {
        Sha1Ctx ic, oc;
        hmac_sha1_prepare(key, 32, &ic, &oc);
        sha1_update(&ic, (const u8 *)label, label_len);
        sha1_update(&ic, &zero, 1);
        if (data_len > 0) sha1_update(&ic, data, data_len);
        sha1_update(&ic, &counter, 1);
        u8 inner[20];
        sha1_final(&ic, inner);
        sha1_update(&oc, inner, 20);
        sha1_final(&oc, buf + pos);
        pos += 20;
    }
    memcpy(out, buf, 48);
}

void wifi_derive_ptk(const u8 pmk[32],
                     const u8 aa[6], const u8 spa[6],
                     const u8 anonce[32], const u8 snonce[32],
                     u8 ptk_out[48]) {
    u8 data[76];
    if (memcmp(aa, spa, 6) < 0) {
        memcpy(data + 0, aa, 6);
        memcpy(data + 6, spa, 6);
    } else {
        memcpy(data + 0, spa, 6);
        memcpy(data + 6, aa, 6);
    }
    if (memcmp(anonce, snonce, 32) < 0) {
        memcpy(data + 12, anonce, 32);
        memcpy(data + 44, snonce, 32);
    } else {
        memcpy(data + 12, snonce, 32);
        memcpy(data + 44, anonce, 32);
    }
    wifi_prf384(pmk, "Pairwise key expansion", data, sizeof(data), ptk_out);
}

/* ==================== AES-128 Block Cipher ==================== */

static const u8 g_aes_sbox[256] = {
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
    0x8c,0xa1,0x89,0x0d,0xbf,0xe6,0x42,0x68,0x41,0x99,0x2d,0x0f,0xb0,0x54,0xbb,0x16
};

static const u8 g_aes_inv_sbox[256] = {
    0x52,0x09,0x6a,0xd5,0x30,0x36,0xa5,0x38,0xbf,0x40,0xa3,0x9e,0x81,0xf3,0xd7,0xfb,
    0x7c,0xe3,0x39,0x82,0x9b,0x2f,0xff,0x87,0x34,0x8e,0x43,0x44,0xc4,0xde,0xe9,0xcb,
    0x54,0x7b,0x94,0x32,0xa6,0xc2,0x23,0x3d,0xee,0x4c,0x95,0x0b,0x42,0xfa,0xc3,0x4e,
    0x08,0x2e,0xa1,0x66,0x28,0xd9,0x24,0xb2,0x76,0x5b,0xa2,0x49,0x6d,0x8b,0xd1,0x25,
    0x72,0xf8,0xf6,0x64,0x86,0x68,0x98,0x16,0xd4,0xa4,0x5c,0xcc,0x5d,0x65,0xb6,0x92,
    0x6c,0x70,0x48,0x50,0xfd,0xed,0xb9,0xda,0x5e,0x15,0x46,0x57,0xa7,0x8d,0x9d,0x84,
    0x90,0xd8,0xab,0x00,0x8c,0xbc,0xd3,0x0a,0xf7,0xe4,0x58,0x05,0xb8,0xb3,0x45,0x06,
    0xd0,0x2c,0x1e,0x8f,0xca,0x3f,0x0f,0x02,0xc1,0xaf,0xbd,0x03,0x01,0x13,0x8a,0x6b,
    0x3a,0x91,0x11,0x41,0x4f,0x67,0xdc,0xea,0x97,0xf2,0xcf,0xce,0xf0,0xb4,0xe6,0x73,
    0x96,0xac,0x74,0x22,0xe7,0xad,0x35,0x85,0xe2,0xf9,0x37,0xe8,0x1c,0x75,0xdf,0x6e,
    0x47,0xf1,0x1a,0x71,0x1d,0x29,0xc5,0x89,0x6f,0xb7,0x62,0x0e,0xaa,0x18,0xbe,0x1b,
    0xfc,0x56,0x3e,0x4b,0xc6,0xd2,0x79,0x20,0x9a,0xdb,0xc0,0xfe,0x78,0xcd,0x5a,0xf4,
    0x1f,0xdd,0xa8,0x33,0x88,0x07,0xc7,0x31,0xb1,0x12,0x10,0x59,0x27,0x80,0xec,0x5f,
    0x60,0x51,0x7f,0xa9,0x19,0xb5,0x4a,0x0d,0x2d,0xe5,0x7a,0x9f,0x93,0xc9,0x9c,0xef,
    0xa0,0xe0,0x3b,0x4d,0xae,0x2a,0xf5,0xb0,0xc8,0xeb,0xbb,0x3c,0x83,0x53,0x99,0x61,
    0x17,0x2b,0x04,0x7e,0xba,0x77,0xd6,0x26,0xe1,0x69,0x14,0x63,0x55,0x21,0x0c,0x7d
};

static const u8 g_aes_rcon[11] = {
    0x00, 0x01, 0x02, 0x04, 0x08, 0x10, 0x20, 0x40, 0x80, 0x1B, 0x36
};

static inline u8 gf_mul2(u8 a) {
    return (u8)((a << 1) ^ ((a & 0x80U) ? 0x1BU : 0x00U));
}

static u8 gf_mul(u8 a, u8 b) {
    u8 p = 0;
    for (int i = 0; i < 8; i++) {
        if (b & 1U) p ^= a;
        a = gf_mul2(a);
        b >>= 1;
    }
    return p;
}

static void aes128_key_expand(const u8 key[16], u8 rk[176]) {
    memcpy(rk, key, 16);
    for (int i = 16; i < 176; i += 4) {
        u8 t[4] = { rk[i - 4], rk[i - 3], rk[i - 2], rk[i - 1] };
        if ((i % 16) == 0) {
            u8 tmp = t[0];
            t[0] = (u8)(g_aes_sbox[t[1]] ^ g_aes_rcon[i / 16]);
            t[1] = g_aes_sbox[t[2]];
            t[2] = g_aes_sbox[t[3]];
            t[3] = g_aes_sbox[tmp];
        }
        rk[i + 0] = (u8)(rk[i - 16] ^ t[0]);
        rk[i + 1] = (u8)(rk[i - 15] ^ t[1]);
        rk[i + 2] = (u8)(rk[i - 14] ^ t[2]);
        rk[i + 3] = (u8)(rk[i - 13] ^ t[3]);
    }
}

static void aes_add_rk(u8 s[16], const u8 *rk) {
    for (int i = 0; i < 16; i++) s[i] ^= rk[i];
}

void wifi_aes128_encrypt_block(const u8 key[16], const u8 in[16], u8 out[16]) {
    u8 rk[176];
    aes128_key_expand(key, rk);
    u8 s[16];
    memcpy(s, in, 16);
    aes_add_rk(s, rk);

    for (int r = 1; r <= 10; r++) {
        for (int i = 0; i < 16; i++) s[i] = g_aes_sbox[s[i]];
        /* ShiftRows */
        u8 t;
        t = s[1];  s[1]  = s[5];  s[5]  = s[9];  s[9]  = s[13]; s[13] = t;
        t = s[2];  s[2]  = s[10]; s[10] = t;
        t = s[6];  s[6]  = s[14]; s[14] = t;
        t = s[15]; s[15] = s[11]; s[11] = s[7];  s[7]  = s[3];  s[3]  = t;

        if (r < 10) {
            for (int c = 0; c < 4; c++) {
                u8 *col = s + c * 4;
                u8 a0 = col[0], a1 = col[1], a2 = col[2], a3 = col[3];
                u8 xr = (u8)(a0 ^ a1 ^ a2 ^ a3);
                col[0] ^= (u8)(xr ^ gf_mul2((u8)(a0 ^ a1)));
                col[1] ^= (u8)(xr ^ gf_mul2((u8)(a1 ^ a2)));
                col[2] ^= (u8)(xr ^ gf_mul2((u8)(a2 ^ a3)));
                col[3] ^= (u8)(xr ^ gf_mul2((u8)(a3 ^ a0)));
            }
        }
        aes_add_rk(s, rk + r * 16);
    }
    memcpy(out, s, 16);
}

void wifi_aes128_decrypt_block(const u8 key[16], const u8 in[16], u8 out[16]) {
    u8 rk[176];
    aes128_key_expand(key, rk);
    u8 s[16];
    memcpy(s, in, 16);
    aes_add_rk(s, rk + 10 * 16);

    for (int r = 9; r >= 0; r--) {
        /* InvShiftRows */
        u8 t;
        t = s[13]; s[13] = s[9];  s[9]  = s[5];  s[5]  = s[1];  s[1]  = t;
        t = s[2];  s[2]  = s[10]; s[10] = t;
        t = s[6];  s[6]  = s[14]; s[14] = t;
        t = s[3];  s[3]  = s[7];  s[7]  = s[11]; s[11] = s[15]; s[15] = t;

        for (int i = 0; i < 16; i++) s[i] = g_aes_inv_sbox[s[i]];
        aes_add_rk(s, rk + r * 16);

        if (r > 0) {
            for (int c = 0; c < 4; c++) {
                u8 *col = s + c * 4;
                u8 a0 = col[0], a1 = col[1], a2 = col[2], a3 = col[3];
                col[0] = (u8)(gf_mul(a0, 14) ^ gf_mul(a1, 11) ^ gf_mul(a2, 13) ^ gf_mul(a3, 9));
                col[1] = (u8)(gf_mul(a0, 9)  ^ gf_mul(a1, 14) ^ gf_mul(a2, 11) ^ gf_mul(a3, 13));
                col[2] = (u8)(gf_mul(a0, 13) ^ gf_mul(a1, 9)  ^ gf_mul(a2, 14) ^ gf_mul(a3, 11));
                col[3] = (u8)(gf_mul(a0, 11) ^ gf_mul(a1, 13) ^ gf_mul(a2, 9)  ^ gf_mul(a3, 14));
            }
        }
    }
    memcpy(out, s, 16);
}

/* ==================== RFC 3394 AES-128 Key Unwrap ==================== */

bool wifi_aes_key_unwrap(const u8 kek[16], const u8 *in, usize in_len,
                         u8 *out, usize *out_len) {
    if (!kek || !in || !out || !out_len) return false;
    if (in_len < 24 || (in_len & 7U) != 0 || in_len > 256) return false;

    usize n = (in_len / 8) - 1;
    u8 a[8];
    u8 r[32 * 8];
    memcpy(a, in, 8);
    memcpy(r, in + 8, n * 8);

    u8 blk[16];
    for (i32 j = 5; j >= 0; j--) {
        for (i32 i = (i32)n; i >= 1; i--) {
            u64 t = (u64)n * (u64)j + (u64)i;
            u8 b[16];
            memcpy(b, a, 8);
            for (int k = 0; k < 8; k++) {
                b[7 - k] ^= (u8)(t & 0xFFU);
                t >>= 8;
            }
            memcpy(b + 8, r + (i - 1) * 8, 8);
            wifi_aes128_decrypt_block(kek, b, blk);
            memcpy(a, blk, 8);
            memcpy(r + (i - 1) * 8, blk + 8, 8);
        }
    }

    static const u8 iv_expected[8] = { 0xA6, 0xA6, 0xA6, 0xA6, 0xA6, 0xA6, 0xA6, 0xA6 };
    if (!ct_equal(a, iv_expected, 8)) return false;

    memcpy(out, r, n * 8);
    *out_len = n * 8;
    return true;
}

/* ==================== IEEE 802.11i AES-128-CCMP ==================== */

static usize ccmp_build_aad_nonce(const u8 *hdr, usize hdr_len, u64 pn,
                                  u8 aad[24], u8 nonce[13]) {
    bool is_qos = (hdr[0] & 0x80U) != 0;
    u8 tid = (is_qos && hdr_len >= 26) ? (u8)(hdr[24] & 0x0FU) : 0x00U;

    /* 13-byte nonce: priority/TID, A2, PN5..PN0 */
    nonce[0] = tid;
    memcpy(nonce + 1, hdr + 10, 6);
    nonce[7]  = (u8)((pn >> 40) & 0xFFU);
    nonce[8]  = (u8)((pn >> 32) & 0xFFU);
    nonce[9]  = (u8)((pn >> 24) & 0xFFU);
    nonce[10] = (u8)((pn >> 16) & 0xFFU);
    nonce[11] = (u8)((pn >> 8) & 0xFFU);
    nonce[12] = (u8)(pn & 0xFFU);

    /* AAD for 3-address non-QoS (22B) or QoS (24B) data frames */
    aad[0] = (u8)(hdr[0] & 0x8FU);
    aad[1] = (u8)((hdr[1] & 0xC7U) | 0x40U);
    memcpy(aad + 2, hdr + 4, 18); /* A1, A2, A3 */
    aad[20] = (u8)(hdr[22] & 0x0FU);
    aad[21] = 0x00U;
    if (is_qos && hdr_len >= 26) {
        aad[22] = tid;
        aad[23] = 0x00U;
        return 24;
    }
    return 22;
}

static void ccmp_cbc_mac(const u8 key[16], const u8 nonce[13],
                         const u8 *aad, usize aad_len,
                         const u8 *pt, usize pt_len, u8 t_out[8]) {
    u8 blk[16];
    u8 x[16];

    /* B_0: Flags=0x59 (Adata=1, M'=3 (8B tag), L'=1 (2B len)) */
    blk[0] = 0x59U;
    memcpy(blk + 1, nonce, 13);
    blk[14] = (u8)((pt_len >> 8) & 0xFFU);
    blk[15] = (u8)(pt_len & 0xFFU);
    wifi_aes128_encrypt_block(key, blk, x);

    /* AAD block(s): 2-byte big-endian length followed by aad, zero-padded to 16B */
    usize apos = 0;
    while (apos < aad_len + 2) {
        memset(blk, 0, 16);
        for (usize i = 0; i < 16 && apos + i < aad_len + 2; i++) {
            usize idx = apos + i;
            if (idx == 0) blk[i] = (u8)((aad_len >> 8) & 0xFFU);
            else if (idx == 1) blk[i] = (u8)(aad_len & 0xFFU);
            else blk[i] = aad[idx - 2];
        }
        for (int i = 0; i < 16; i++) blk[i] ^= x[i];
        wifi_aes128_encrypt_block(key, blk, x);
        apos += 16;
    }

    /* Plaintext blocks, zero-padded to 16B */
    usize ppos = 0;
    while (ppos < pt_len) {
        memset(blk, 0, 16);
        usize take = pt_len - ppos;
        if (take > 16) take = 16;
        memcpy(blk, pt + ppos, take);
        for (int i = 0; i < 16; i++) blk[i] ^= x[i];
        wifi_aes128_encrypt_block(key, blk, x);
        ppos += 16;
    }

    memcpy(t_out, x, 8);
}

bool wifi_ccmp_encrypt(const u8 key[16], u64 pn, u8 key_id,
                       const u8 *hdr, usize hdr_len,
                       const u8 *pt, usize pt_len,
                       u8 *out_frame, usize *out_len) {
    if (!key || !hdr || !out_frame || !out_len || hdr_len < 24 || pt_len > 2000) return false;

    u8 aad[24], nonce[13], t[8];
    usize aad_len = ccmp_build_aad_nonce(hdr, hdr_len, pn, aad, nonce);
    ccmp_cbc_mac(key, nonce, aad, aad_len, pt, pt_len, t);

    memcpy(out_frame, hdr, hdr_len);
    out_frame[1] |= 0x40U; /* Protected Frame */

    u8 *ccmp_hdr = out_frame + hdr_len;
    ccmp_hdr[0] = (u8)(pn & 0xFFU);
    ccmp_hdr[1] = (u8)((pn >> 8) & 0xFFU);
    ccmp_hdr[2] = 0x00U;
    ccmp_hdr[3] = (u8)(0x20U | ((key_id & 0x03U) << 6)); /* ExtIV=1 */
    ccmp_hdr[4] = (u8)((pn >> 16) & 0xFFU);
    ccmp_hdr[5] = (u8)((pn >> 24) & 0xFFU);
    ccmp_hdr[6] = (u8)((pn >> 32) & 0xFFU);
    ccmp_hdr[7] = (u8)((pn >> 40) & 0xFFU);

    u8 ctr[16], s[16];
    ctr[0] = 0x01U; /* L'=1 */
    memcpy(ctr + 1, nonce, 13);

    /* Encrypt plaintext with A_1, A_2, ... */
    u8 *ct = out_frame + hdr_len + 8;
    u16 j = 1;
    usize pos = 0;
    while (pos < pt_len) {
        ctr[14] = (u8)((j >> 8) & 0xFFU);
        ctr[15] = (u8)(j & 0xFFU);
        wifi_aes128_encrypt_block(key, ctr, s);
        usize take = pt_len - pos;
        if (take > 16) take = 16;
        for (usize i = 0; i < take; i++) ct[pos + i] = (u8)(pt[pos + i] ^ s[i]);
        pos += 16;
        j++;
    }

    /* MIC = T ^ S_0[0..7] */
    ctr[14] = 0x00U;
    ctr[15] = 0x00U;
    wifi_aes128_encrypt_block(key, ctr, s);
    u8 *mic = ct + pt_len;
    for (int i = 0; i < 8; i++) mic[i] = (u8)(t[i] ^ s[i]);

    *out_len = hdr_len + 8 + pt_len + 8;
    return true;
}

bool wifi_ccmp_decrypt(const u8 key[16],
                       const u8 *frame, usize frame_len, usize hdr_len,
                       u8 *pt_out, usize *pt_len_out,
                       u64 *pn_out, u8 *key_id_out) {
    if (!key || !frame || !pt_out || !pt_len_out || hdr_len < 24) return false;
    if (frame_len < hdr_len + 16) return false;

    const u8 *ccmp_hdr = frame + hdr_len;
    if ((ccmp_hdr[3] & 0x20U) == 0) return false; /* ExtIV required for CCMP */

    u64 pn = (u64)ccmp_hdr[0] |
             ((u64)ccmp_hdr[1] << 8) |
             ((u64)ccmp_hdr[4] << 16) |
             ((u64)ccmp_hdr[5] << 24) |
             ((u64)ccmp_hdr[6] << 32) |
             ((u64)ccmp_hdr[7] << 40);
    u8 key_id = (u8)((ccmp_hdr[3] >> 6) & 0x03U);

    usize pt_len = frame_len - hdr_len - 16;
    const u8 *ct = frame + hdr_len + 8;
    const u8 *mic = ct + pt_len;

    u8 aad[24], nonce[13];
    usize aad_len = ccmp_build_aad_nonce(frame, hdr_len, pn, aad, nonce);

    u8 ctr[16], s[16];
    ctr[0] = 0x01U;
    memcpy(ctr + 1, nonce, 13);

    u16 j = 1;
    usize pos = 0;
    while (pos < pt_len) {
        ctr[14] = (u8)((j >> 8) & 0xFFU);
        ctr[15] = (u8)(j & 0xFFU);
        wifi_aes128_encrypt_block(key, ctr, s);
        usize take = pt_len - pos;
        if (take > 16) take = 16;
        for (usize i = 0; i < take; i++) pt_out[pos + i] = (u8)(ct[pos + i] ^ s[i]);
        pos += 16;
        j++;
    }

    u8 t[8];
    ccmp_cbc_mac(key, nonce, aad, aad_len, pt_out, pt_len, t);

    ctr[14] = 0x00U;
    ctr[15] = 0x00U;
    wifi_aes128_encrypt_block(key, ctr, s);
    u8 exp_mic[8];
    for (int i = 0; i < 8; i++) exp_mic[i] = (u8)(t[i] ^ s[i]);

    if (!ct_equal(mic, exp_mic, 8)) return false;

    *pt_len_out = pt_len;
    if (pn_out) *pn_out = pn;
    if (key_id_out) *key_id_out = key_id;
    return true;
}

/* ==================== Self-Tests (RFC 6070, RFC 3394, PRF-384, CCMP-128) ==================== */

bool wifi_crypto_selftest(void) {
    /* Test 1: RFC 6070 PBKDF2-HMAC-SHA1 ("password", "salt", 4096 iter, 20B) */
    static const u8 p1[] = "password";
    static const u8 s1[] = "salt";
    static const u8 exp_pbkdf2[20] = {
        0x4b,0x00,0x79,0x01,0xb7,0x65,0x48,0x9a,0xbe,0xad,
        0x49,0xd9,0x26,0xf7,0x21,0xd0,0x65,0xa4,0x29,0xc1
    };
    u8 got_pbkdf2[20];
    wifi_pbkdf2_sha1(p1, 8, s1, 4, 4096, got_pbkdf2, 20);
    if (!ct_equal(got_pbkdf2, exp_pbkdf2, 20)) return false;

    /* Test 2: RFC 3394 section 4.1 AES-128 Key Unwrap */
    static const u8 kek[16] = {
        0x00,0x01,0x02,0x03,0x04,0x05,0x06,0x07,
        0x08,0x09,0x0a,0x0b,0x0c,0x0d,0x0e,0x0f
    };
    static const u8 wrapped[24] = {
        0x1f,0xa6,0x8b,0x0a,0x81,0x12,0xb4,0x47,
        0xae,0xf3,0x4b,0xd8,0xfb,0x5a,0x7b,0x82,
        0x9d,0x3e,0x86,0x23,0x71,0xd2,0xcf,0xe5
    };
    static const u8 exp_key[16] = {
        0x00,0x11,0x22,0x33,0x44,0x55,0x66,0x77,
        0x88,0x99,0xaa,0xbb,0xcc,0xdd,0xee,0xff
    };
    u8 unwrap_out[32];
    usize unwrap_len = 0;
    if (!wifi_aes_key_unwrap(kek, wrapped, sizeof(wrapped), unwrap_out, &unwrap_len)) return false;
    if (unwrap_len != 16 || !ct_equal(unwrap_out, exp_key, 16)) return false;
    u8 bad_wrap[24];
    memcpy(bad_wrap, wrapped, 24);
    bad_wrap[10] ^= 0x01U;
    if (wifi_aes_key_unwrap(kek, bad_wrap, sizeof(bad_wrap), unwrap_out, &unwrap_len)) return false;

    /* Test 3: IEEE 802.11i PRF-384 symmetry & determinism */
    u8 pmk[32], aa[6] = {0xaa,0x11,0x22,0x33,0x44,0x55}, spa[6] = {0x55,0x11,0x22,0x33,0x44,0xaa};
    u8 an[32], sn[32], ptk1[48], ptk2[48];
    for (int i = 0; i < 32; i++) {
        pmk[i] = (u8)(i + 1);
        an[i] = (u8)(0xA0 + i);
        sn[i] = (u8)(0x20 + i);
    }
    wifi_derive_ptk(pmk, aa, spa, an, sn, ptk1);
    wifi_derive_ptk(pmk, spa, aa, sn, an, ptk2);
    if (!ct_equal(ptk1, ptk2, 48)) return false;

    /* Test 4: IEEE 802.11-2012 Annex M.6.4 CCMP-128 round-trip + official vector */
    static const u8 tk[16] = {
        0xc9,0x7c,0x1f,0x67,0xce,0x37,0x11,0x85,
        0x51,0x4a,0x8a,0x19,0xf2,0xbd,0xd5,0x2f
    };
    static const u8 hdr[24] = {
        0x08,0x48,0xc3,0x2c,
        0x0f,0xd2,0xe1,0x28,0xa5,0x7c,
        0x50,0x30,0xf1,0x84,0x44,0x08,
        0xab,0xae,0xa5,0xb8,0xfc,0xba,
        0x80,0x33
    };
    static const u8 pt[20] = {
        0xf8,0xba,0x1a,0x55,0xd0,0x2f,0x85,0xae,
        0x96,0x7b,0xb6,0x2f,0xb6,0xcd,0xa8,0xeb,
        0x7e,0x78,0xa0,0x50
    };
    static const u8 exp_ccmp_body[36] = {
        /* 8B CCMP header */
        0x0c,0xe7,0x00,0x20,0x76,0x97,0x03,0xb5,
        /* 20B ciphertext + 8B MIC */
        0xf3,0xd0,0xa2,0xfe,0x9a,0x3d,0xbf,0x23,
        0x42,0xa6,0x43,0xe4,0x32,0x46,0xe8,0x0c,
        0x3c,0x04,0xd0,0x19,0x78,0x45,0xce,0x0b,
        0x16,0xf9,0x76,0x23
    };
    u8 enc[96], dec[64];
    usize enc_len = 0, dec_len = 0;
    u64 pn = 0xB5039776E70CULL;
    if (!wifi_ccmp_encrypt(tk, pn, 0, hdr, 24, pt, 20, enc, &enc_len)) return false;
    if (enc_len != 24 + 36) return false;
    if (!ct_equal(enc + 24, exp_ccmp_body, 36)) return false;

    u64 rx_pn = 0;
    u8 rx_kid = 99;
    if (!wifi_ccmp_decrypt(tk, enc, enc_len, 24, dec, &dec_len, &rx_pn, &rx_kid)) return false;
    if (dec_len != 20 || rx_pn != pn || rx_kid != 0 || !ct_equal(dec, pt, 20)) return false;

    /* Tamper tests: ciphertext, MIC, and AAD */
    u8 bad[96];
    memcpy(bad, enc, enc_len);
    bad[34] ^= 0x01U;
    if (wifi_ccmp_decrypt(tk, bad, enc_len, 24, dec, &dec_len, NULL, NULL)) return false;

    memcpy(bad, enc, enc_len);
    bad[enc_len - 1] ^= 0x80U;
    if (wifi_ccmp_decrypt(tk, bad, enc_len, 24, dec, &dec_len, NULL, NULL)) return false;

    memcpy(bad, enc, enc_len);
    bad[6] ^= 0x04U;
    if (wifi_ccmp_decrypt(tk, bad, enc_len, 24, dec, &dec_len, NULL, NULL)) return false;

    return true;
}
