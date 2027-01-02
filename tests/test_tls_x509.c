#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <time.h>
#include <olive/types.h>
#include "netd.h"
#include "tls_test_vectors.h"

/* ---------------- Minimal host stubs for netd/tls13.c ---------------- */
static u8 g_c2s_buf[65536];
static usize g_c2s_len = 0;
static u8 g_s2c_buf[65536];
static usize g_s2c_pos = 0;
static usize g_s2c_len = 0;

/* Loopback mock TLS server config */
typedef struct {
    bool active;
    bool responded;
    const u8 *leaf_der;
    usize leaf_len;
    const u8 *leaf_seed; /* 32B Ed25519 seed */
    bool omit_cert;
    bool omit_cv;
    bool tamper_cv;
    u8 s_key[16];
    u8 s_iv[12];
    u64 s_seq;
    bool app_sent;
} MockSrv;

static MockSrv g_srv;

static void mock_srv_respond_to_client_hello(void);

static u64 g_test_wall_sec = 1800000000ULL;
u64 sys_get_wall_time_sec(void) { return g_test_wall_sec; }

u64 sys_get_time_ns(void) {
    static u64 t = 1000000ULL;
    t += 1000000ULL;
    return t;
}
i64 sys_entropy(u8 *buf, usize len) {
    for (usize i = 0; i < len; i++) buf[i] = (u8)(0x42U + i);
    return (i64)len;
}
bool net_dns_resolve(const char *host, u32 *out_ip) { (void)host; (void)out_ip; return false; }
bool net_parse_ipv4(const char *s, u32 *out_ip) {
    if (!s || !out_ip) return false;
    u32 out = 0;
    const char *p = s;
    for (int i = 0; i < 4; i++) {
        if (*p < '0' || *p > '9') return false;
        u32 v = 0;
        while (*p >= '0' && *p <= '9') {
            v = v * 10U + (u32)(*p - '0');
            if (v > 255U) return false;
            p++;
        }
        out = (out << 8) | v;
        if (i < 3) {
            if (*p != '.') return false;
            p++;
        }
    }
    if (*p != 0) return false;
    *out_ip = out;
    return true;
}
bool tcp_connect(TcpConn *c, u32 ip, u16 port, u32 to) { (void)c; (void)ip; (void)port; (void)to; return true; }
i64 tcp_send(TcpConn *c, const u8 *d, usize l) {
    (void)c;
    if (g_c2s_len + l > sizeof(g_c2s_buf)) return -1;
    memcpy(g_c2s_buf + g_c2s_len, d, l);
    g_c2s_len += l;
    if (g_srv.active && !g_srv.responded && g_c2s_len >= 5) {
        u16 rlen = be16(g_c2s_buf + 3);
        if (g_c2s_len >= (usize)5 + rlen) {
            g_srv.responded = true;
            mock_srv_respond_to_client_hello();
        }
    } else if (g_srv.active && g_srv.responded && !g_srv.app_sent && l >= 22) {
        /* Client sent Finished + app data ping -> reply with encrypted "PONG" */
        if (d[0] == 23) {
            static u64 app_check = 0;
            app_check++;
            if (app_check >= 2) {
                g_srv.app_sent = true;
                u8 pt[5] = { 'P', 'O', 'N', 'G', 23 };
                u8 hdr[5] = { 23, 0x03, 0x03, 0, (u8)(sizeof(pt) + 16) };
                u8 nonce[12]; memcpy(nonce, g_srv.s_iv, 12);
                for (int i = 0; i < 8; i++) nonce[11 - i] ^= (u8)((g_srv.s_seq >> (i * 8)) & 0xFFU);
                u8 ct[32], tag[16];
                aes128_gcm_encrypt(g_srv.s_key, nonce, hdr, 5, pt, sizeof(pt), ct, tag);
                g_srv.s_seq++;
                memcpy(g_s2c_buf + g_s2c_len, hdr, 5); g_s2c_len += 5;
                memcpy(g_s2c_buf + g_s2c_len, ct, sizeof(pt)); g_s2c_len += sizeof(pt);
                memcpy(g_s2c_buf + g_s2c_len, tag, 16); g_s2c_len += 16;
            }
        }
    }
    return (i64)l;
}
i64 tcp_recv(TcpConn *c, u8 *o, usize m, u32 to) {
    (void)c; (void)to;
    if (g_s2c_pos >= g_s2c_len) return 0;
    usize take = g_s2c_len - g_s2c_pos;
    if (take > m) take = m;
    memcpy(o, g_s2c_buf + g_s2c_pos, take);
    g_s2c_pos += take;
    return (i64)take;
}
void tcp_close(TcpConn *c) { (void)c; }

/* ---------------- Minimal Ed25519 signer (test-only) ---------------- */
typedef i64 tgf[16];
static const tgf t_121665 = { 0xDB41, 1, 0 };
static const tgf t_d2 = {
    0xf159,0x26b2,0x9b94,0xebd6,0xb156,0x8283,0x149a,0x00e0,
    0xd130,0xeef3,0x80f2,0x198e,0xfce7,0x56df,0xd9dc,0x2406
};
static const tgf t_bx = {
    0xd51a,0x8f25,0x2d60,0xc956,0xa7b2,0x9525,0xc760,0x692c,
    0xdc5c,0xfdd6,0xe231,0xc0a4,0x53fe,0xcd6e,0x36d3,0x2169
};
static const tgf t_by = {
    0x6658,0x6666,0x6666,0x6666,0x6666,0x6666,0x6666,0x6666,
    0x6666,0x6666,0x6666,0x6666,0x6666,0x6666,0x6666,0x6666
};
static const tgf t_0 = { 0 }, t_1 = { 1 };
static const i64 t_L[32] = {
    0xed,0xd3,0xf5,0x5c,0x1a,0x63,0x12,0x58,
    0xd6,0x9c,0xf7,0xa2,0xde,0xf9,0xde,0x14,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0x10
};

static void t_car(tgf o) {
    for (int i = 0; i < 16; i++) {
        o[i] += (1LL << 16);
        i64 c = o[i] >> 16;
        o[(i + 1) * (i < 15)] += c - 1 + 37 * (c - 1) * (i == 15);
        o[i] -= (i64)((u64)c << 16);
    }
}
static void t_sel(tgf p, tgf q, int b) {
    i64 c = ~(i64)(b - 1);
    for (int i = 0; i < 16; i++) { i64 t = c & (p[i] ^ q[i]); p[i] ^= t; q[i] ^= t; }
}
static void t_pack(u8 o[32], const tgf n) {
    tgf m, t;
    for (int i = 0; i < 16; i++) t[i] = n[i];
    t_car(t); t_car(t); t_car(t);
    for (int j = 0; j < 2; j++) {
        m[0] = t[0] - 0xFFED;
        for (int i = 1; i < 15; i++) { m[i] = t[i] - 0xFFFF - ((m[i - 1] >> 16) & 1); m[i - 1] &= 0xFFFF; }
        m[15] = t[15] - 0x7FFF - ((m[14] >> 16) & 1);
        int b = (int)((m[15] >> 16) & 1);
        m[14] &= 0xFFFF;
        t_sel(t, m, 1 - b);
    }
    for (int i = 0; i < 16; i++) { o[2 * i] = (u8)(t[i] & 0xFF); o[2 * i + 1] = (u8)(t[i] >> 8); }
}
static void t_add(tgf o, const tgf a, const tgf b) { for (int i = 0; i < 16; i++) o[i] = a[i] + b[i]; }
static void t_sub(tgf o, const tgf a, const tgf b) { for (int i = 0; i < 16; i++) o[i] = a[i] - b[i]; }
static void t_mul(tgf o, const tgf a, const tgf b) {
    i64 x[31] = {0};
    for (int i = 0; i < 16; i++) for (int j = 0; j < 16; j++) x[i + j] += a[i] * b[j];
    for (int i = 0; i < 15; i++) x[i] += 38 * x[i + 16];
    for (int i = 0; i < 16; i++) o[i] = x[i];
    t_car(o); t_car(o);
}
static void t_sq(tgf o, const tgf a) { t_mul(o, a, a); }
static void t_inv(tgf o, const tgf in) {
    tgf c; memcpy(c, in, sizeof(tgf));
    for (int a = 253; a >= 0; a--) { t_sq(c, c); if (a != 2 && a != 4) t_mul(c, c, in); }
    memcpy(o, c, sizeof(tgf));
}
static void t_ed_add(tgf p[4], const tgf q[4]) {
    tgf a, b, c, d, t, e, f, g, h;
    t_sub(a, p[1], p[0]); t_sub(t, q[1], q[0]); t_mul(a, a, t);
    t_add(b, p[0], p[1]); t_add(t, q[0], q[1]); t_mul(b, b, t);
    t_mul(c, p[3], q[3]); t_mul(c, c, t_d2);
    t_mul(d, p[2], q[2]); t_add(d, d, d);
    t_sub(e, b, a); t_sub(f, d, c); t_add(g, d, c); t_add(h, b, a);
    t_mul(p[0], e, f); t_mul(p[1], h, g); t_mul(p[2], g, f); t_mul(p[3], e, h);
}
static void t_ed_cswap(tgf p[4], tgf q[4], int b) { for (int i = 0; i < 4; i++) t_sel(p[i], q[i], b); }
static void t_ed_base(tgf p[4], const u8 s[32]) {
    tgf q[4];
    memcpy(q[0], t_bx, sizeof(tgf)); memcpy(q[1], t_by, sizeof(tgf));
    memcpy(q[2], t_1, sizeof(tgf)); t_mul(q[3], t_bx, t_by);
    memcpy(p[0], t_0, sizeof(tgf)); memcpy(p[1], t_1, sizeof(tgf));
    memcpy(p[2], t_1, sizeof(tgf)); memcpy(p[3], t_0, sizeof(tgf));
    for (int i = 255; i >= 0; i--) {
        int b = (s[i >> 3] >> (i & 7)) & 1;
        t_ed_cswap(p, q, b); t_ed_add(q, p); t_ed_add(p, p); t_ed_cswap(p, q, b);
    }
}
static void t_ed_pack(u8 r[32], tgf p[4]) {
    tgf tx, ty, zi;
    t_inv(zi, p[2]); t_mul(tx, p[0], zi); t_mul(ty, p[1], zi);
    u8 xp[32]; t_pack(xp, tx); t_pack(r, ty);
    r[31] ^= (u8)((xp[0] & 1) << 7);
}
static void t_modL(u8 r[32], i64 x[64]) {
    for (int i = 63; i >= 32; i--) {
        i64 carry = 0;
        for (int j = i - 32; j < i - 12; j++) {
            x[j] += carry - 16 * x[i] * t_L[j - (i - 32)];
            carry = (x[j] + 128) >> 8;
            x[j] -= carry * 256;
        }
        x[i - 12] += carry; x[i] = 0;
    }
    i64 carry = 0;
    for (int j = 0; j < 32; j++) {
        x[j] += carry - (x[31] >> 4) * t_L[j];
        carry = x[j] >> 8; x[j] &= 255;
    }
    for (int j = 0; j < 32; j++) x[j] -= carry * t_L[j];
    for (int i = 0; i < 32; i++) { x[i + 1] += x[i] >> 8; r[i] = (u8)(x[i] & 255); }
}
static void test_ed25519_sign(u8 sig[64], const u8 *msg, usize msg_len, const u8 seed[32]) {
    (void)t_121665;
    u8 d[64], h[64], r[64], pk[32];
    sha512_oneshot(seed, 32, d);
    d[0] &= 248; d[31] &= 127; d[31] |= 64;
    tgf p[4];
    t_ed_base(p, d);
    t_ed_pack(pk, p);

    Sha512Ctx sc;
    sha512_init(&sc);
    sha512_update(&sc, d + 32, 32);
    sha512_update(&sc, msg, msg_len);
    sha512_final(&sc, r);
    i64 xr[64]; for (int i = 0; i < 64; i++) xr[i] = r[i];
    t_modL(r, xr);
    t_ed_base(p, r);
    t_ed_pack(sig, p);

    sha512_init(&sc);
    sha512_update(&sc, sig, 32);
    sha512_update(&sc, pk, 32);
    sha512_update(&sc, msg, msg_len);
    sha512_final(&sc, h);
    i64 xh[64]; for (int i = 0; i < 64; i++) xh[i] = h[i];
    t_modL(h, xh);

    i64 xs[64]; memset(xs, 0, sizeof(xs));
    for (int i = 0; i < 32; i++) xs[i] = r[i];
    for (int i = 0; i < 32; i++) for (int j = 0; j < 32; j++) xs[i + j] += (i64)h[i] * (i64)d[j];
    t_modL(sig + 32, xs);
}

/* ---------------- Mock TLS 1.3 server responder ---------------- */
static void srv_send_enc_hs(const u8 key[16], const u8 iv[12], u64 *seq, const u8 *msg, usize len) {
    u8 pt[16384];
    memcpy(pt, msg, len);
    pt[len] = 22;
    usize pt_len = len + 1;
    u8 hdr[5] = { 23, 0x03, 0x03, (u8)((pt_len + 16) >> 8), (u8)((pt_len + 16) & 0xFF) };
    u8 nonce[12]; memcpy(nonce, iv, 12);
    for (int i = 0; i < 8; i++) nonce[11 - i] ^= (u8)((*seq >> (i * 8)) & 0xFFU);
    u8 ct[16384], tag[16];
    aes128_gcm_encrypt(key, nonce, hdr, 5, pt, pt_len, ct, tag);
    (*seq)++;
    memcpy(g_s2c_buf + g_s2c_len, hdr, 5); g_s2c_len += 5;
    memcpy(g_s2c_buf + g_s2c_len, ct, pt_len); g_s2c_len += pt_len;
    memcpy(g_s2c_buf + g_s2c_len, tag, 16); g_s2c_len += 16;
}

static void mock_srv_respond_to_client_hello(void) {
    const u8 *ch = g_c2s_buf + 5;
    usize ch_len = (usize)be16(g_c2s_buf + 3);
    /* Locate client's X25519 key_share inside ClientHello */
    u8 cli_pk[32]; memset(cli_pk, 0, 32);
    usize p = 38 + 1 + ch[38];
    u16 cslen = be16(ch + p); p += 2 + cslen;
    p += 1 + ch[p];
    u16 elen = be16(ch + p); p += 2;
    usize eend = p + elen;
    while (p + 4 <= eend) {
        u16 et = be16(ch + p), el = be16(ch + p + 2); p += 4;
        if (et == 0x0033 && el >= 38) {
            memcpy(cli_pk, ch + p + 6, 32);
            break;
        }
        p += el;
    }

    u8 srv_sk[32], srv_pk[32];
    for (int i = 0; i < 32; i++) srv_sk[i] = (u8)(0x77U + i);
    x25519_base(srv_pk, srv_sk);

    /* Build ServerHello (TLS 1.3 + AES-128-GCM + X25519) */
    u8 sh[128]; usize sp = 0;
    sh[sp++] = 2; sp += 3;
    sh[sp++] = 0x03; sh[sp++] = 0x03;
    for (int i = 0; i < 32; i++) sh[sp++] = (u8)(0x99U + i);
    sh[sp++] = 0; /* sid_len */
    put_be16(sh + sp, 0x1301); sp += 2;
    sh[sp++] = 0; /* comp */
    put_be16(sh + sp, 48); sp += 2; /* exts len */
    put_be16(sh + sp, 0x002B); put_be16(sh + sp + 2, 2); put_be16(sh + sp + 4, 0x0304); sp += 6;
    put_be16(sh + sp, 0x0033); put_be16(sh + sp + 2, 36);
    put_be16(sh + sp + 4, 0x001D); put_be16(sh + sp + 6, 32);
    memcpy(sh + sp + 8, srv_pk, 32); sp += 40;
    usize sh_body = sp - 4;
    sh[1] = (u8)(sh_body >> 16); sh[2] = (u8)(sh_body >> 8); sh[3] = (u8)(sh_body & 0xFF);

    g_s2c_buf[g_s2c_len++] = 22; g_s2c_buf[g_s2c_len++] = 0x03; g_s2c_buf[g_s2c_len++] = 0x03;
    put_be16(g_s2c_buf + g_s2c_len, (u16)sp); g_s2c_len += 2;
    memcpy(g_s2c_buf + g_s2c_len, sh, sp); g_s2c_len += sp;

    Sha256Ctx tr; sha256_init(&tr);
    sha256_update(&tr, ch, ch_len);
    sha256_update(&tr, sh, sp);

    u8 shared[32], zero32[32] = {0}, empty_h[32], early[32], drv[32], hs[32], shs[32], th[32];
    sha256_oneshot(NULL, 0, empty_h);
    x25519_scalarmult(shared, srv_sk, cli_pk);
    hkdf_extract(zero32, zero32, 32, early);
    tls_derive_secret(early, "derived", empty_h, drv);
    hkdf_extract(drv, shared, 32, hs);
    Sha256Ctx tc = tr; sha256_final(&tc, th);
    tls_derive_secret(hs, "s hs traffic", th, shs);
    u8 s_hs_key[16], s_hs_iv[12];
    hkdf_expand_label(shs, "key", NULL, 0, s_hs_key, 16);
    hkdf_expand_label(shs, "iv",  NULL, 0, s_hs_iv, 12);
    u64 s_hs_seq = 0;

    /* EncryptedExtensions (empty) */
    u8 ee[6] = { 8, 0, 0, 2, 0, 0 };
    srv_send_enc_hs(s_hs_key, s_hs_iv, &s_hs_seq, ee, 6);
    sha256_update(&tr, ee, 6);

    /* Certificate */
    if (!g_srv.omit_cert) {
        u8 cm[4096]; usize cp = 0;
        cm[cp++] = 11; cp += 3;
        cm[cp++] = 0; /* context len */
        usize entry_len = 3 + g_srv.leaf_len + 2;
        cm[cp++] = (u8)(entry_len >> 16); cm[cp++] = (u8)(entry_len >> 8); cm[cp++] = (u8)entry_len;
        cm[cp++] = (u8)(g_srv.leaf_len >> 16); cm[cp++] = (u8)(g_srv.leaf_len >> 8); cm[cp++] = (u8)g_srv.leaf_len;
        memcpy(cm + cp, g_srv.leaf_der, g_srv.leaf_len); cp += g_srv.leaf_len;
        cm[cp++] = 0; cm[cp++] = 0;
        usize body = cp - 4;
        cm[1] = (u8)(body >> 16); cm[2] = (u8)(body >> 8); cm[3] = (u8)body;
        srv_send_enc_hs(s_hs_key, s_hs_iv, &s_hs_seq, cm, cp);
        sha256_update(&tr, cm, cp);
    }

    /* CertificateVerify (Ed25519) */
    if (!g_srv.omit_cv && !g_srv.omit_cert) {
        Sha256Ctx pre = tr; u8 ph[32]; sha256_final(&pre, ph);
        u8 cvm[130]; memset(cvm, 0x20, 64);
        memcpy(cvm + 64, "TLS 1.3, server CertificateVerify", 33);
        cvm[97] = 0; memcpy(cvm + 98, ph, 32);
        u8 sig[64];
        test_ed25519_sign(sig, cvm, sizeof(cvm), g_srv.leaf_seed);
        if (g_srv.tamper_cv) sig[0] ^= 0xFF;
        u8 cv[4 + 4 + 64];
        cv[0] = 15; cv[1] = 0; cv[2] = 0; cv[3] = 68;
        put_be16(cv + 4, 0x0807); put_be16(cv + 6, 64);
        memcpy(cv + 8, sig, 64);
        srv_send_enc_hs(s_hs_key, s_hs_iv, &s_hs_seq, cv, sizeof(cv));
        sha256_update(&tr, cv, sizeof(cv));
    }

    /* Server Finished */
    Sha256Ctx pf = tr; u8 pfh[32]; sha256_final(&pf, pfh);
    u8 fk[32], fin[36];
    hkdf_expand_label(shs, "finished", NULL, 0, fk, 32);
    fin[0] = 20; fin[1] = 0; fin[2] = 0; fin[3] = 32;
    hmac_sha256(fk, 32, pfh, 32, fin + 4);
    srv_send_enc_hs(s_hs_key, s_hs_iv, &s_hs_seq, fin, 36);
    sha256_update(&tr, fin, 36);

    /* Compute server app key for PONG reply */
    u8 sfh[32], ms[32], sap[32];
    Sha256Ctx sfc = tr; sha256_final(&sfc, sfh);
    tls_derive_secret(hs, "derived", empty_h, drv);
    hkdf_extract(drv, zero32, 32, ms);
    tls_derive_secret(ms, "s ap traffic", sfh, sap);
    hkdf_expand_label(sap, "key", NULL, 0, g_srv.s_key, 16);
    hkdf_expand_label(sap, "iv",  NULL, 0, g_srv.s_iv, 12);
    g_srv.s_seq = 0;
}

/* ---------------- Test helpers ---------------- */
static int g_fails = 0;
static int g_passes = 0;

static void expect(bool cond, const char *label) {
    if (cond) {
        g_passes++;
        printf("  [OK]   %s\n", label);
    } else {
        g_fails++;
        fprintf(stderr, "  [FAIL] %s\n", label);
    }
}

static usize build_cert_msg(u8 *out, const u8 **certs, const usize *lens, usize cnt) {
    usize p = 0;
    out[p++] = 0; /* empty context */
    usize lpos = p; p += 3;
    for (usize i = 0; i < cnt; i++) {
        out[p++] = (u8)(lens[i] >> 16);
        out[p++] = (u8)(lens[i] >> 8);
        out[p++] = (u8)lens[i];
        memcpy(out + p, certs[i], lens[i]); p += lens[i];
        out[p++] = 0; out[p++] = 0;
    }
    usize llen = p - lpos - 3;
    out[lpos] = (u8)(llen >> 16); out[lpos + 1] = (u8)(llen >> 8); out[lpos + 2] = (u8)llen;
    return p;
}

static bool run_hs_at(const char *host, const TlsTrustAnchor *anchors, usize acnt,
                      const u8 *leaf, usize leaf_len, const u8 *seed,
                      bool omit_cert, bool omit_cv, bool tamper_cv,
                      u64 now_epoch,
                      TlsConn *tls_out, char *err, usize err_cap) {
    memset(g_c2s_buf, 0, sizeof(g_c2s_buf)); g_c2s_len = 0;
    memset(g_s2c_buf, 0, sizeof(g_s2c_buf)); g_s2c_pos = 0; g_s2c_len = 0;
    memset(&g_srv, 0, sizeof(g_srv));
    g_srv.active = true;
    g_srv.leaf_der = leaf; g_srv.leaf_len = leaf_len; g_srv.leaf_seed = seed;
    g_srv.omit_cert = omit_cert; g_srv.omit_cv = omit_cv; g_srv.tamper_cv = tamper_cv;
    TcpConn dummy; memset(&dummy, 0, sizeof(dummy));
    return tls_connect_ex(tls_out, &dummy, host, anchors, acnt, now_epoch, err, err_cap);
}

static bool run_hs(const char *host, const TlsTrustAnchor *anchors, usize acnt,
                   const u8 *leaf, usize leaf_len, const u8 *seed,
                   bool omit_cert, bool omit_cv, bool tamper_cv,
                   TlsConn *tls_out, char *err, usize err_cap) {
    return run_hs_at(host, anchors, acnt, leaf, leaf_len, seed,
                     omit_cert, omit_cv, tamper_cv, 1800000000ULL /* 2027-01-15 UTC */,
                     tls_out, err, err_cap);
}

int main(void) {
    printf("=== Olive OS TLS 1.3 & X.509 Verification Test Suite ===\n");
    expect(crypto_selftest(), "crypto_selftest (SHA-256/384/512, X25519, AEAD, Ed25519)");

    const TlsTrustAnchor anchors[3] = {
        { "Olive Test EC Root",  g_tv_ec_root_dn,  sizeof(g_tv_ec_root_dn),  g_tv_ec_root_spki,  sizeof(g_tv_ec_root_spki) },
        { "Olive Test RSA Root", g_tv_rsa_root_dn, sizeof(g_tv_rsa_root_dn), g_tv_rsa_root_spki, sizeof(g_tv_rsa_root_spki) },
        { "Olive Test Ed Root",  g_tv_ed_root_dn,  sizeof(g_tv_ed_root_dn),  g_tv_ed_root_spki,  sizeof(g_tv_ed_root_spki) },
    };
    const u64 now_2026 = 1800000000ULL /* 2027-01-15 UTC */;
    u8 msg[16384];
    char err[128], cn[64];
    X509PubKey leaf_key;

    /* ---- 1. Valid ECDSA P-256 chain + SAN DNS/wildcard/IPv4 + CertificateVerify ---- */
    {
        const u8 *cs[1] = { g_tv_ec_leaf_der };
        const usize ls[1] = { sizeof(g_tv_ec_leaf_der) };
        usize ml = build_cert_msg(msg, cs, ls, 1);
        expect(tls_verify_cert_chain(msg, ml, "olive.test", anchors, 3, now_2026, &leaf_key, cn, sizeof(cn), err, sizeof(err)),
               "ECDSA P-256 valid chain + exact SAN DNS");
        expect(tls_verify_cert_chain(msg, ml, "app.sub.olive.test", anchors, 3, now_2026, NULL, NULL, 0, err, sizeof(err)),
               "ECDSA P-256 valid wildcard SAN (*.sub.olive.test)");
        expect(tls_verify_cert_chain(msg, ml, "10.0.2.2", anchors, 3, now_2026, NULL, NULL, 0, err, sizeof(err)),
               "ECDSA P-256 valid SAN IPv4 match");
        expect(!tls_verify_cert_chain(msg, ml, "a.b.sub.olive.test", anchors, 3, now_2026, NULL, NULL, 0, err, sizeof(err)),
               "Reject multi-label wildcard mismatch (a.b.sub.olive.test)");
        expect(!tls_verify_cert_chain(msg, ml, "sub.olive.test", anchors, 3, now_2026, NULL, NULL, 0, err, sizeof(err)),
               "Reject bare-domain wildcard mismatch (sub.olive.test)");
        expect(!tls_verify_cert_chain(msg, ml, "evil.test", anchors, 3, now_2026, NULL, NULL, 0, err, sizeof(err)),
               "Reject wrong hostname (evil.test)");
        expect(!tls_verify_cert_chain(msg, ml, "10.0.2.3", anchors, 3, now_2026, NULL, NULL, 0, err, sizeof(err)),
               "Reject wrong IPv4 SAN (10.0.2.3)");

        u8 cv[4 + sizeof(g_tv_ec_cv_sig)];
        put_be16(cv, 0x0403); put_be16(cv + 2, (u16)sizeof(g_tv_ec_cv_sig));
        memcpy(cv + 4, g_tv_ec_cv_sig, sizeof(g_tv_ec_cv_sig));
        expect(tls_verify_cert_verify(cv, sizeof(cv), g_tv_cv_transcript, &leaf_key, err, sizeof(err)),
               "ECDSA P-256 valid CertificateVerify");
        cv[sizeof(cv) - 1] ^= 1;
        expect(!tls_verify_cert_verify(cv, sizeof(cv), g_tv_cv_transcript, &leaf_key, err, sizeof(err)),
               "Reject tampered ECDSA P-256 CertificateVerify");
        cv[sizeof(cv) - 1] ^= 1;
        put_be16(cv, 0x0807); /* wrong scheme for P-256 key */
        expect(!tls_verify_cert_verify(cv, sizeof(cv), g_tv_cv_transcript, &leaf_key, err, sizeof(err)),
               "Reject scheme/key-type mismatch on CertificateVerify");
    }

    /* ---- 2. Valid RSA-2048 3-cert chain + RSA-PSS CertificateVerify + reject PKCS#1 ---- */
    {
        const u8 *cs[2] = { g_tv_rsa_leaf_der, g_tv_rsa_int_der };
        const usize ls[2] = { sizeof(g_tv_rsa_leaf_der), sizeof(g_tv_rsa_int_der) };
        usize ml = build_cert_msg(msg, cs, ls, 2);
        expect(tls_verify_cert_chain(msg, ml, "www.rsa.olive.test", anchors, 3, now_2026, &leaf_key, cn, sizeof(cn), err, sizeof(err)),
               "RSA-2048 3-cert chain (Root->Interm->Leaf) + wildcard SAN");
        expect(!tls_verify_cert_chain(msg, build_cert_msg(msg, cs, ls, 1), "www.rsa.olive.test", anchors, 3, now_2026, NULL, NULL, 0, err, sizeof(err)),
               "Reject RSA chain missing intermediate");

        u8 cv_pss[4 + sizeof(g_tv_rsa_cv_pss_sig)];
        put_be16(cv_pss, 0x0804); put_be16(cv_pss + 2, (u16)sizeof(g_tv_rsa_cv_pss_sig));
        memcpy(cv_pss + 4, g_tv_rsa_cv_pss_sig, sizeof(g_tv_rsa_cv_pss_sig));
        expect(tls_verify_cert_verify(cv_pss, sizeof(cv_pss), g_tv_cv_transcript, &leaf_key, err, sizeof(err)),
               "RSA-PSS-SHA256 valid CertificateVerify");
        cv_pss[10] ^= 1;
        expect(!tls_verify_cert_verify(cv_pss, sizeof(cv_pss), g_tv_cv_transcript, &leaf_key, err, sizeof(err)),
               "Reject tampered RSA-PSS CertificateVerify");

        u8 cv_pk1[4 + sizeof(g_tv_rsa_cv_pkcs1_sig)];
        put_be16(cv_pk1, 0x0401); put_be16(cv_pk1 + 2, (u16)sizeof(g_tv_rsa_cv_pkcs1_sig));
        memcpy(cv_pk1 + 4, g_tv_rsa_cv_pkcs1_sig, sizeof(g_tv_rsa_cv_pkcs1_sig));
        expect(!tls_verify_cert_verify(cv_pk1, sizeof(cv_pk1), g_tv_cv_transcript, &leaf_key, err, sizeof(err)),
               "Reject disallowed RSA-PKCS1-v1.5 (0x0401) in TLS 1.3 CertificateVerify");
    }

    /* ---- 3. Valid Ed25519 chain + CertificateVerify ---- */
    {
        const u8 *cs[1] = { g_tv_ed_leaf_der };
        const usize ls[1] = { sizeof(g_tv_ed_leaf_der) };
        usize ml = build_cert_msg(msg, cs, ls, 1);
        expect(tls_verify_cert_chain(msg, ml, "ed.olive.test", anchors, 3, now_2026, &leaf_key, cn, sizeof(cn), err, sizeof(err)),
               "Ed25519 valid chain");
        u8 cv[4 + sizeof(g_tv_ed_cv_sig)];
        put_be16(cv, 0x0807); put_be16(cv + 2, (u16)sizeof(g_tv_ed_cv_sig));
        memcpy(cv + 4, g_tv_ed_cv_sig, sizeof(g_tv_ed_cv_sig));
        expect(tls_verify_cert_verify(cv, sizeof(cv), g_tv_cv_transcript, &leaf_key, err, sizeof(err)),
               "Ed25519 valid CertificateVerify");
        cv[8] ^= 1;
        expect(!tls_verify_cert_verify(cv, sizeof(cv), g_tv_cv_transcript, &leaf_key, err, sizeof(err)),
               "Reject tampered Ed25519 CertificateVerify");
    }

    /* ---- 4. Bad certificates (all MUST fail closed) ---- */
    {
        const u8 *ss[1] = { g_tv_bad_ss_der };
        const usize ssl[1] = { sizeof(g_tv_bad_ss_der) };
        expect(!tls_verify_cert_chain(msg, build_cert_msg(msg, ss, ssl, 1), "ed.olive.test", anchors, 3, now_2026, NULL, NULL, 0, err, sizeof(err)),
               "Reject untrusted self-signed certificate");

        u8 tampered[sizeof(g_tv_ed_leaf_der)];
        memcpy(tampered, g_tv_ed_leaf_der, sizeof(tampered));
        tampered[60] ^= 0x01;
        const u8 *tc[1] = { tampered };
        const usize tcl[1] = { sizeof(tampered) };
        expect(!tls_verify_cert_chain(msg, build_cert_msg(msg, tc, tcl, 1), "ed.olive.test", anchors, 3, now_2026, NULL, NULL, 0, err, sizeof(err)),
               "Reject tampered leaf certificate TBS");

        const u8 *cn_san[1] = { g_tv_cn_san_der };
        const usize cn_san_l[1] = { sizeof(g_tv_cn_san_der) };
        expect(!tls_verify_cert_chain(msg, build_cert_msg(msg, cn_san, cn_san_l, 1), "olive.test", anchors, 3, now_2026, NULL, NULL, 0, err, sizeof(err)),
               "Reject CN match when SAN overrides CN (RFC 6125)");

        const u8 *nc[2] = { g_tv_nonca_leaf_der, g_tv_nonca_int_der };
        const usize ncl[2] = { sizeof(g_tv_nonca_leaf_der), sizeof(g_tv_nonca_int_der) };
        expect(!tls_verify_cert_chain(msg, build_cert_msg(msg, nc, ncl, 2), "ed.olive.test", anchors, 3, now_2026, NULL, NULL, 0, err, sizeof(err)),
               "Reject non-CA intermediate (cA=FALSE)");

        const u8 *pl[3] = { g_tv_pl_leaf_der, g_tv_pl_int2_der, g_tv_pl_int1_der };
        const usize pll[3] = { sizeof(g_tv_pl_leaf_der), sizeof(g_tv_pl_int2_der), sizeof(g_tv_pl_int1_der) };
        expect(!tls_verify_cert_chain(msg, build_cert_msg(msg, pl, pll, 3), "ed.olive.test", anchors, 3, now_2026, NULL, NULL, 0, err, sizeof(err)),
               "Reject pathLenConstraint:0 violation");

        const u8 *ex[1] = { g_tv_expired_der };
        const usize exl[1] = { sizeof(g_tv_expired_der) };
        expect(!tls_verify_cert_chain(msg, build_cert_msg(msg, ex, exl, 1), "ed.olive.test", anchors, 3, now_2026, NULL, NULL, 0, err, sizeof(err)),
               "Reject expired certificate");

        const u8 *fu[1] = { g_tv_future_der };
        const usize ful[1] = { sizeof(g_tv_future_der) };
        expect(!tls_verify_cert_chain(msg, build_cert_msg(msg, fu, ful, 1), "ed.olive.test", anchors, 3, now_2026, NULL, NULL, 0, err, sizeof(err)),
               "Reject not-yet-valid certificate");

        const u8 *cr[1] = { g_tv_crit_leaf_der };
        const usize crl[1] = { sizeof(g_tv_crit_leaf_der) };
        expect(!tls_verify_cert_chain(msg, build_cert_msg(msg, cr, crl, 1), "ed.olive.test", anchors, 3, now_2026, NULL, NULL, 0, err, sizeof(err)),
               "Reject unknown critical X.509 extension");

        const u8 *ek[1] = { g_tv_eku_leaf_der };
        const usize ekl[1] = { sizeof(g_tv_eku_leaf_der) };
        expect(!tls_verify_cert_chain(msg, build_cert_msg(msg, ek, ekl, 1), "ed.olive.test", anchors, 3, now_2026, NULL, NULL, 0, err, sizeof(err)),
               "Reject certificate missing serverAuth EKU");
    }

    /* ---- 5. Full end-to-end TLS 1.3 handshake tests via tls_connect_ex() ---- */
    {
        static TlsConn tls;
        bool ok = run_hs("ed.olive.test", anchors, 3,
                         g_tv_ed_leaf_der, sizeof(g_tv_ed_leaf_der), g_tv_ed_leaf_seed,
                         false, false, false, &tls, err, sizeof(err));
        expect(ok && tls.open, "tls_connect_ex accepts valid trusted Ed25519 cert + CertificateVerify");
        if (ok && tls.open) {
            expect(tls_send(&tls, (const u8 *)"PING", 4) == 4, "tls_send encrypted app data");
            u8 rx[16];
            i64 rn = tls_recv(&tls, rx, sizeof(rx), 1000);
            expect(rn == 4 && memcmp(rx, "PONG", 4) == 0, "tls_recv decrypts server PONG");
        }

        ok = run_hs("ed.olive.test", anchors, 3,
                    g_tv_bad_ss_der, sizeof(g_tv_bad_ss_der), g_tv_bad_ss_seed,
                    false, false, false, &tls, err, sizeof(err));
        expect(!ok && !tls.open, "tls_connect_ex fails closed on untrusted self-signed cert");

        ok = run_hs("wrong.olive.test", anchors, 3,
                    g_tv_ed_leaf_der, sizeof(g_tv_ed_leaf_der), g_tv_ed_leaf_seed,
                    false, false, false, &tls, err, sizeof(err));
        expect(!ok && !tls.open, "tls_connect_ex fails closed on hostname mismatch");

        ok = run_hs("ed.olive.test", anchors, 3,
                    g_tv_ed_leaf_der, sizeof(g_tv_ed_leaf_der), g_tv_ed_leaf_seed,
                    false, false, true, &tls, err, sizeof(err));
        expect(!ok && !tls.open, "tls_connect_ex fails closed on tampered CertificateVerify");

        ok = run_hs("ed.olive.test", anchors, 3,
                    g_tv_ed_leaf_der, sizeof(g_tv_ed_leaf_der), g_tv_ed_leaf_seed,
                    false, true, false, &tls, err, sizeof(err));
        expect(!ok && !tls.open, "tls_connect_ex fails closed on missing CertificateVerify");

        ok = run_hs("ed.olive.test", anchors, 3,
                    g_tv_ed_leaf_der, sizeof(g_tv_ed_leaf_der), g_tv_ed_leaf_seed,
                    true, false, false, &tls, err, sizeof(err));
        expect(!ok && !tls.open, "tls_connect_ex fails closed on missing Certificate");

        /* Real-time / missing-time fail-closed & expired-cert handshake tests */
        const u8 *ed_ok[1] = { g_tv_ed_leaf_der };
        const usize ed_ok_l[1] = { sizeof(g_tv_ed_leaf_der) };
        expect(!tls_verify_cert_chain(msg, build_cert_msg(msg, ed_ok, ed_ok_l, 1),
                                      "ed.olive.test", anchors, 3, 0, NULL, NULL, 0, err, sizeof(err)),
               "tls_verify_cert_chain fails closed without wall-clock time (0)");
        expect(!tls_verify_cert_chain(msg, build_cert_msg(msg, ed_ok, ed_ok_l, 1),
                                      "ed.olive.test", anchors, 3, 946684800ULL /* 2000-01-01 */, NULL, NULL, 0, err, sizeof(err)),
               "tls_verify_cert_chain fails closed on implausible old time (2000-01-01)");

        ok = run_hs_at("ed.olive.test", anchors, 3,
                       g_tv_ed_leaf_der, sizeof(g_tv_ed_leaf_der), g_tv_ed_leaf_seed,
                       false, false, false, 0, &tls, err, sizeof(err));
        expect(!ok && !tls.open, "tls_connect_ex fails closed without wall-clock time (0)");

        u64 real_now = (u64)time(NULL);
        ok = run_hs_at("ed.olive.test", anchors, 3,
                       g_tv_expired_der, sizeof(g_tv_expired_der), g_tv_ed_leaf_seed,
                       false, false, false, real_now, &tls, err, sizeof(err));
        expect(!ok && !tls.open, "tls_connect_ex fails closed on expired cert (real host time)");

        ok = run_hs_at("ed.olive.test", anchors, 3,
                       g_tv_future_der, sizeof(g_tv_future_der), g_tv_ed_leaf_seed,
                       false, false, false, 1800000000ULL, &tls, err, sizeof(err));
        expect(!ok && !tls.open, "tls_connect_ex fails closed on not-yet-valid cert");

        TcpConn dummy_tcp;
        memset(&dummy_tcp, 0, sizeof(dummy_tcp));
        g_test_wall_sec = 0;
        ok = tls_connect(&tls, &dummy_tcp, "ed.olive.test", err, sizeof(err));
        expect(!ok && !tls.open, "tls_connect fails closed when sys_get_wall_time_sec()==0");
        g_test_wall_sec = 1800000000ULL;

        /* HTTP relative redirect resolution & chunked completeness edge cases */
        char redir_url[256];
        http_resolve_redirect_url(true, "example.com", 443, "/a/b/page.html", "next.html", redir_url, sizeof(redir_url));
        expect(strcmp(redir_url, "https://example.com/a/b/next.html") == 0,
               "http_resolve_redirect_url resolves relative path from current directory");
        http_resolve_redirect_url(false, "example.com", 8080, "/old/dir/", "/new", redir_url, sizeof(redir_url));
        expect(strcmp(redir_url, "http://example.com:8080/new") == 0,
               "http_resolve_redirect_url preserves non-default port for root-relative redirect");
        expect(http_chunked_is_complete((const u8 *)"5\r\nhello\r\n0\r\n\r\n", 15),
               "http_chunked_is_complete accepts complete chunked body");
        expect(!http_chunked_is_complete((const u8 *)"5\r\nhel", 6),
               "http_chunked_is_complete rejects truncated chunked body");

        /* ---- 6. Bounded loop & HelloRetryRequest fast-fail tests ---- */
        {
            static const u8 k_hrr_rnd[32] = {
                0xCF, 0x21, 0xAD, 0x74, 0xE5, 0x9A, 0x61, 0x11,
                0xBE, 0x1D, 0x8C, 0x02, 0x1E, 0x65, 0xB8, 0x91,
                0xC2, 0xA2, 0x11, 0x16, 0x7A, 0xBB, 0x8C, 0x5E,
                0x07, 0x9E, 0x09, 0xE2, 0xC8, 0xA8, 0x33, 0x9C
            };
            g_srv.active = false;
            g_c2s_len = 0;
            g_s2c_pos = 0;
            g_s2c_len = 0;
            /* Build ServerHello record with HRR random (body = 2 + 32 + 1 + 2 + 1 = 38B, hs = 42B) */
            u8 hrr[5 + 42];
            memset(hrr, 0, sizeof(hrr));
            hrr[0] = 22; hrr[1] = 0x03; hrr[2] = 0x03; hrr[3] = 0; hrr[4] = 42;
            hrr[5] = 2;  hrr[6] = 0;    hrr[7] = 0;    hrr[8] = 38;
            hrr[9] = 0x03; hrr[10] = 0x03;
            memcpy(hrr + 11, k_hrr_rnd, 32);
            memcpy(g_s2c_buf, hrr, sizeof(hrr));
            g_s2c_len = sizeof(hrr);
            err[0] = 0;
            ok = tls_connect_ex(&tls, &dummy_tcp, "ed.olive.test", anchors, 3, 1800000000ULL, err, sizeof(err));
            expect(!ok && !tls.open && strstr(err, "HelloRetryRequest") != NULL,
                   "tls_connect_ex fast-fails on HelloRetryRequest random");

            /* Repeated ChangeCipherSpec spam before ServerHello must be bounded */
            g_c2s_len = 0;
            g_s2c_pos = 0;
            g_s2c_len = 0;
            for (int i = 0; i < 5; i++) {
                u8 ccs[6] = { 20, 0x03, 0x03, 0, 1, 1 };
                memcpy(g_s2c_buf + g_s2c_len, ccs, 6);
                g_s2c_len += 6;
            }
            err[0] = 0;
            ok = tls_connect_ex(&tls, &dummy_tcp, "ed.olive.test", anchors, 3, 1800000000ULL, err, sizeof(err));
            expect(!ok && !tls.open && strstr(err, "ChangeCipherSpec") != NULL,
                   "tls_connect_ex bounds repeated ChangeCipherSpec records");

            /* Peer flooding NewSessionTicket records must fail cleanly in tls_recv */
            memset(&tls, 0, sizeof(tls));
            tls.tcp = &dummy_tcp;
            tls.cipher = 0x1301;
            tls.open = true;
            g_s2c_pos = 0;
            g_s2c_len = 0;
            for (int i = 0; i < 20; i++) {
                u8 pt[2] = { 0x04, 22 }; /* inner=22 (NewSessionTicket) */
                u8 hdr[5] = { 23, 0x03, 0x03, 0, (u8)(sizeof(pt) + 16) };
                u8 nonce[12] = {0};
                for (int b = 0; b < 8; b++) nonce[11 - b] ^= (u8)(((u64)i >> (b * 8)) & 0xFFU);
                u8 ct[16], tag[16];
                aes128_gcm_encrypt(tls.server_key, nonce, hdr, 5, pt, sizeof(pt), ct, tag);
                memcpy(g_s2c_buf + g_s2c_len, hdr, 5); g_s2c_len += 5;
                memcpy(g_s2c_buf + g_s2c_len, ct, sizeof(pt)); g_s2c_len += sizeof(pt);
                memcpy(g_s2c_buf + g_s2c_len, tag, 16); g_s2c_len += 16;
            }
            u8 rx[16];
            expect(tls_recv(&tls, rx, sizeof(rx), 1000) == -1,
                   "tls_recv bounds NewSessionTicket flood");

            /* Peer flooding empty app-data records must fail cleanly in tls_recv */
            memset(&tls, 0, sizeof(tls));
            tls.tcp = &dummy_tcp;
            tls.cipher = 0x1301;
            tls.open = true;
            g_s2c_pos = 0;
            g_s2c_len = 0;
            for (int i = 0; i < 20; i++) {
                u8 pt[1] = { 23 }; /* empty inner=23 (application_data) */
                u8 hdr[5] = { 23, 0x03, 0x03, 0, (u8)(sizeof(pt) + 16) };
                u8 nonce[12] = {0};
                for (int b = 0; b < 8; b++) nonce[11 - b] ^= (u8)(((u64)i >> (b * 8)) & 0xFFU);
                u8 ct[16], tag[16];
                aes128_gcm_encrypt(tls.server_key, nonce, hdr, 5, pt, sizeof(pt), ct, tag);
                memcpy(g_s2c_buf + g_s2c_len, hdr, 5); g_s2c_len += 5;
                memcpy(g_s2c_buf + g_s2c_len, ct, sizeof(pt)); g_s2c_len += sizeof(pt);
                memcpy(g_s2c_buf + g_s2c_len, tag, 16); g_s2c_len += 16;
            }
            expect(tls_recv(&tls, rx, sizeof(rx), 1000) == -1,
                   "tls_recv bounds empty application-data flood");
        }
    }

    /* ---- 6. Bugfix regressions: truncated Ed25519 cert sig & >32 SAN entries ---- */
    {
        X509Cert short_sig_cert;
        X509PubKey ed_root_key;
        memset(&short_sig_cert, 0, sizeof(short_sig_cert));
        memset(&ed_root_key, 0, sizeof(ed_root_key));
        expect(x509_parse_spki(g_tv_ed_root_spki, sizeof(g_tv_ed_root_spki), &ed_root_key),
               "Parse Ed25519 root SPKI for short-sig test");
        short_sig_cert.sig_alg = X509_SIG_ED25519;
        short_sig_cert.tbs_der = g_tv_ed_leaf_der;
        short_sig_cert.tbs_len = 16;
        static const u8 tiny_sig[8] = { 1, 2, 3, 4, 5, 6, 7, 8 };
        short_sig_cert.sig_bytes = tiny_sig;
        short_sig_cert.sig_len = sizeof(tiny_sig);
        expect(!x509_verify_cert_sig(&short_sig_cert, &ed_root_key),
               "Reject truncated Ed25519 certificate signature (< 64 bytes)");

        /* Build a DER SAN SEQUENCE containing 40 dNSName entries; match entry #40 */
        u8 san_buf[1024];
        usize sp = 0;
        for (int i = 0; i < 40; i++) {
            char hname[32];
            int hl = snprintf(hname, sizeof(hname), "s%02d.olive.test", i);
            san_buf[sp++] = 0x82;
            san_buf[sp++] = (u8)hl;
            memcpy(san_buf + sp, hname, (usize)hl);
            sp += (usize)hl;
        }
        X509Cert many_san;
        memset(&many_san, 0, sizeof(many_san));
        many_san.san_der = san_buf;
        many_san.san_der_len = sp;
        many_san.san_dns_count = 32;
        expect(x509_verify_hostname(&many_san, "s39.olive.test"),
               "x509_verify_hostname matches SAN entry #40 past old 32-entry cap");
        expect(!x509_verify_hostname(&many_san, "absent.olive.test"),
               "x509_verify_hostname rejects absent host with >32 SAN entries");
    }

    /* ---- 7. RFC 1951 Inflate / RFC 1952 Gzip & security header extraction ---- */
    {
        /* Stored deflate block ("hello") */
        static const u8 stored_def[] = { 0x01, 0x05, 0x00, 0xFA, 0xFF, 'h', 'e', 'l', 'l', 'o' };
        u8 out[64];
        i64 olen = http_inflate(stored_def, sizeof(stored_def), out, sizeof(out));
        expect(olen == 5 && memcmp(out, "hello", 5) == 0,
               "http_inflate decodes stored RFC 1951 block");

        /* Truncated / corrupt deflate must fail cleanly */
        static const u8 bad_def[] = { 0x01, 0x05, 0x00, 0x00, 0x00, 'h' };
        expect(http_inflate(bad_def, sizeof(bad_def), out, sizeof(out)) < 0,
               "http_inflate rejects bad stored block complement");

        /* Valid gzip wrapping "hello" (CRC32=0x3610a686, ISIZE=5) */
        static const u8 gz_hello[] = {
            0x1F, 0x8B, 0x08, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x03,
            0xCB, 0x48, 0xCD, 0xC9, 0xC9, 0x07, 0x00,
            0x86, 0xA6, 0x10, 0x36, 0x05, 0x00, 0x00, 0x00
        };
        olen = http_gunzip(gz_hello, sizeof(gz_hello), out, sizeof(out));
        expect(olen == 5 && memcmp(out, "hello", 5) == 0,
               "http_gunzip decodes fixed-Huffman RFC 1952 stream with CRC32");

        /* Corrupt CRC must be rejected */
        u8 gz_bad[sizeof(gz_hello)];
        memcpy(gz_bad, gz_hello, sizeof(gz_hello));
        gz_bad[17] ^= 0xFF;
        expect(http_gunzip(gz_bad, sizeof(gz_bad), out, sizeof(out)) < 0,
               "http_gunzip rejects corrupted CRC-32");

        /* Multi-header collection (Set-Cookie) */
        static const char multi_hdr[] =
            "HTTP/1.1 200 OK\r\n"
            "Set-Cookie: a=1; Path=/\r\n"
            "Content-Security-Policy: default-src 'self'\r\n"
            "Set-Cookie: b=2; HttpOnly\r\n\r\n";
        char collected[256];
        usize clen = http_collect_headers(multi_hdr, strlen(multi_hdr), "Set-Cookie", collected, sizeof(collected));
        expect(clen > 0 && strstr(collected, "a=1") && strstr(collected, "b=2"),
               "http_collect_headers collects multiple Set-Cookie headers");
    }

    printf("=== TLS/X.509 Summary: %d passed, %d failed ===\n", g_passes, g_fails);
    return g_fails == 0 ? 0 : 1;
}
