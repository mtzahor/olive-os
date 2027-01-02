#include "ssh.h"
#include "../olive.h"

/* Freestanding RFC 4253 / 8731 / 4252 / 4254 SSH-2.0 client implementation.
 * Supported:
 *   KEX:     curve25519-sha256, curve25519-sha256@libssh.org
 *   HostKey: ssh-ed25519, rsa-sha2-256, rsa-sha2-512, ecdsa-sha2-nistp256
 *   Cipher:  chacha20-poly1305@openssh.com, aes128-gcm@openssh.com, aes128-ctr
 *   MAC:     hmac-sha2-256 (for aes128-ctr)
 *   Auth:    publickey (ssh-ed25519), password, keyboard-interactive
 */

#define SSH_MSG_DISCONNECT          1
#define SSH_MSG_IGNORE              2
#define SSH_MSG_UNIMPLEMENTED       3
#define SSH_MSG_DEBUG               4
#define SSH_MSG_SERVICE_REQUEST     5
#define SSH_MSG_SERVICE_ACCEPT      6
#define SSH_MSG_EXT_INFO            7
#define SSH_MSG_KEXINIT             20
#define SSH_MSG_NEWKEYS             21
#define SSH_MSG_KEX_ECDH_INIT       30
#define SSH_MSG_KEX_ECDH_REPLY      31
#define SSH_MSG_USERAUTH_REQUEST    50
#define SSH_MSG_USERAUTH_FAILURE    51
#define SSH_MSG_USERAUTH_SUCCESS    52
#define SSH_MSG_USERAUTH_BANNER     53
#define SSH_MSG_USERAUTH_INFO_REQ   60
#define SSH_MSG_USERAUTH_INFO_RESP  61
#define SSH_MSG_GLOBAL_REQUEST      80
#define SSH_MSG_REQUEST_FAILURE     82
#define SSH_MSG_CHANNEL_OPEN        90
#define SSH_MSG_CHANNEL_OPEN_CONF   91
#define SSH_MSG_CHANNEL_OPEN_FAIL   92
#define SSH_MSG_CHANNEL_WIN_ADJUST  93
#define SSH_MSG_CHANNEL_DATA        94
#define SSH_MSG_CHANNEL_EXT_DATA    95
#define SSH_MSG_CHANNEL_EOF         96
#define SSH_MSG_CHANNEL_CLOSE       97
#define SSH_MSG_CHANNEL_REQUEST     98
#define SSH_MSG_CHANNEL_SUCCESS     99
#define SSH_MSG_CHANNEL_FAILURE     100

#define SSH_CLIENT_BANNER "SSH-2.0-OliveSSH"
#define SSH_INIT_WIN      (128U * 1024U)
#define SSH_LOCAL_MAX_PKT 8192U

static const char *const k_kex_list = "curve25519-sha256,curve25519-sha256@libssh.org";
static const char *const k_hk_list  = "ssh-ed25519,rsa-sha2-256,rsa-sha2-512,ecdsa-sha2-nistp256";
static const char *const k_enc_list = "chacha20-poly1305@openssh.com,aes128-gcm@openssh.com,aes128-ctr";
static const char *const k_mac_list = "hmac-sha2-256";
static const char *const k_cmp_list = "none";

static void ssh_scrub(void *p, usize n) {
    volatile u8 *b = (volatile u8 *)p;
    while (n--) *b++ = 0;
}

/* ==================== Wire Buffer Helpers ==================== */

typedef struct {
    u8   *buf;
    usize cap;
    usize len;
    bool  err;
} WBuf;

typedef struct {
    const u8 *buf;
    usize     len;
    usize     pos;
    bool      err;
} RBuf;

static void wb_init(WBuf *w, u8 *buf, usize cap) { w->buf = buf; w->cap = cap; w->len = 0; w->err = false; }
static void wb_u8(WBuf *w, u8 v) {
    if (w->err || w->len + 1 > w->cap) { w->err = true; return; }
    w->buf[w->len++] = v;
}
static void wb_bool(WBuf *w, bool v) { wb_u8(w, v ? 1 : 0); }
static void wb_u32(WBuf *w, u32 v) {
    if (w->err || w->len + 4 > w->cap) { w->err = true; return; }
    put_be32(w->buf + w->len, v); w->len += 4;
}
static void wb_raw(WBuf *w, const u8 *d, usize n) {
    if (w->err || n > w->cap || w->len + n > w->cap) { w->err = true; return; }
    if (n > 0) n_memcpy(w->buf + w->len, d, n);
    w->len += n;
}
static void wb_str(WBuf *w, const u8 *d, usize n) {
    wb_u32(w, (u32)n);
    wb_raw(w, d, n);
}
static void wb_cstr(WBuf *w, const char *s) {
    wb_str(w, (const u8 *)s, n_strlen(s));
}
static void wb_mpint_be(WBuf *w, const u8 *d, usize n) {
    usize i = 0;
    while (i < n && d[i] == 0) i++;
    if (i == n) { wb_u32(w, 0); return; }
    bool pad = (d[i] & 0x80) != 0;
    wb_u32(w, (u32)(n - i + (pad ? 1U : 0U)));
    if (pad) wb_u8(w, 0);
    wb_raw(w, d + i, n - i);
}

static void rb_init(RBuf *r, const u8 *buf, usize len) { r->buf = buf; r->len = len; r->pos = 0; r->err = false; }
static u8 rb_u8(RBuf *r) {
    if (r->err || r->pos + 1 > r->len) { r->err = true; return 0; }
    return r->buf[r->pos++];
}
static u32 rb_u32(RBuf *r) {
    if (r->err || r->pos + 4 > r->len) { r->err = true; return 0; }
    u32 v = be32(r->buf + r->pos); r->pos += 4; return v;
}
static const u8 *rb_raw(RBuf *r, usize n) {
    if (r->err || n > r->len - r->pos) { r->err = true; return NULL; }
    const u8 *p = r->buf + r->pos; r->pos += n; return p;
}
static const u8 *rb_str(RBuf *r, usize *out_len) {
    u32 n = rb_u32(r);
    if (r->err) { if (out_len) *out_len = 0; return NULL; }
    const u8 *p = rb_raw(r, n);
    if (out_len) *out_len = p ? (usize)n : 0;
    return p;
}

static bool name_list_eq_bytes(const u8 *s, usize slen, const char *c) {
    usize clen = n_strlen(c);
    return slen == clen && n_memcmp(s, c, clen) == 0;
}

static bool name_list_contains(const u8 *list, usize list_len, const char *name) {
    usize i = 0;
    while (i < list_len) {
        usize st = i;
        while (i < list_len && list[i] != ',') i++;
        if (name_list_eq_bytes(list + st, i - st, name)) return true;
        if (i < list_len && list[i] == ',') i++;
    }
    return false;
}

static const char *negotiate_first(const char *client_csv, const u8 *srv_list, usize srv_len) {
    const char *p = client_csv;
    static char hit[48];
    while (*p) {
        const char *st = p;
        while (*p && *p != ',') p++;
        usize n = (usize)(p - st);
        if (n > 0 && n < sizeof(hit)) {
            n_memcpy(hit, st, n); hit[n] = 0;
            if (name_list_contains(srv_list, srv_len, hit)) return hit;
        }
        if (*p == ',') p++;
    }
    return NULL;
}

/* ==================== Base64 & Fingerprint ==================== */

usize ssh_b64_encode(const u8 *in, usize len, char *out, usize cap) {
    static const char tbl[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    if (!out || cap == 0) return 0;
    usize op = 0;
    for (usize i = 0; i < len; i += 3) {
        u32 a = in[i];
        u32 b = (i + 1 < len) ? in[i + 1] : 0;
        u32 c = (i + 2 < len) ? in[i + 2] : 0;
        u32 triple = (a << 16) | (b << 8) | c;
        if (op + 1 < cap) out[op++] = tbl[(triple >> 18) & 63];
        if (op + 1 < cap) out[op++] = tbl[(triple >> 12) & 63];
        if (op + 1 < cap) out[op++] = (i + 1 < len) ? tbl[(triple >> 6) & 63] : '=';
        if (op + 1 < cap) out[op++] = (i + 2 < len) ? tbl[triple & 63] : '=';
    }
    out[op] = 0;
    return op;
}

void ssh_hostkey_fingerprint(const u8 *blob, usize blob_len, char out[64]) {
    u8 h[32];
    sha256_oneshot(blob, blob_len, h);
    n_memcpy(out, "SHA256:", 7);
    usize n = ssh_b64_encode(h, 32, out + 7, 64 - 7);
    while (n > 0 && out[7 + n - 1] == '=') { out[7 + n - 1] = 0; n--; }
}

/* ==================== Transport Exact Read/Write ==================== */

static bool tr_send_all(const SshTransport *tr, const u8 *buf, usize len) {
    usize off = 0;
    while (off < len) {
        i64 n = tr->send_fn(tr->ctx, buf + off, len - off);
        if (n <= 0) return false;
        off += (usize)n;
    }
    return true;
}

static bool tr_recv_exact(const SshTransport *tr, u8 *buf, usize len, u32 timeout_ms) {
    usize off = 0;
    while (off < len) {
        i64 n = tr->recv_fn(tr->ctx, buf + off, len - off, timeout_ms);
        if (n <= 0) return false;
        off += (usize)n;
    }
    return true;
}

/* ==================== Binary Packet Layer (RFC 4253 / 5647 / OpenSSH) ==================== */

static void ssh_iv_inc_be64(u8 iv[12]) {
    for (int i = 11; i >= 4; i--) {
        if (++iv[i] != 0) break;
    }
}

static bool ssh_send_pkt_role(SshSession *s, const u8 *payload, usize plen, bool is_client) {
    if (!s || plen == 0 || plen > SSH_MAX_PKT_SIZE - 64U) return false;
    u32 *seq = is_client ? &s->seq_c2s : &s->seq_s2c;
    const u8 *enc_k = is_client ? s->enc_k_c2s : s->enc_k_s2c;
    u8 *iv = is_client ? s->iv_c2s : s->iv_s2c;
    const u8 *mac_k = is_client ? s->mac_k_c2s : s->mac_k_s2c;

    u8 block_align = (s->encrypted && (s->cipher_id == SSH_CIPHER_AES128GCM || s->cipher_id == SSH_CIPHER_AES128CTR)) ? 16 : 8;
    usize hdr_covered = (s->encrypted && (s->cipher_id == SSH_CIPHER_CHACHA20 || s->cipher_id == SSH_CIPHER_AES128GCM)) ? 0 : 4;
    usize base_len = hdr_covered + 1 + plen;
    usize pad_len = block_align - (base_len % block_align);
    if (pad_len < 4) pad_len += block_align;
    u32 pkt_len = (u32)(1 + plen + pad_len);

    u8 *plain = s->tx_plain;
    put_be32(plain, pkt_len);
    plain[4] = (u8)pad_len;
    n_memcpy(plain + 5, payload, plen);
    if (s->encrypted) {
        u8 pr[64];
        sys_entropy(pr, pad_len < sizeof(pr) ? pad_len : sizeof(pr));
        for (usize i = 0; i < pad_len; i++) plain[5 + plen + i] = pr[i % sizeof(pr)];
    } else {
        n_memset(plain + 5 + plen, 0, pad_len);
    }

    usize wire_len = 0;
    if (!s->encrypted) {
        wire_len = 4 + pkt_len;
        n_memcpy(s->tx_wire, plain, wire_len);
    } else if (s->cipher_id == SSH_CIPHER_CHACHA20) {
        if (!ssh_chacha20_poly1305_encrypt(enc_k, enc_k + 32, *seq, plain + 4, pkt_len, s->tx_wire, &wire_len)) {
            return false;
        }
    } else if (s->cipher_id == SSH_CIPHER_AES128GCM) {
        n_memcpy(s->tx_wire, plain, 4);
        aes128_gcm_encrypt(enc_k, iv, plain, 4, plain + 4, pkt_len, s->tx_wire + 4, s->tx_wire + 4 + pkt_len);
        ssh_iv_inc_be64(iv);
        wire_len = 4 + pkt_len + 16;
    } else if (s->cipher_id == SSH_CIPHER_AES128CTR) {
        u8 mac_in[4 + SSH_MAX_PKT_SIZE];
        if (4 + 4 + pkt_len > sizeof(mac_in)) return false;
        put_be32(mac_in, *seq);
        n_memcpy(mac_in + 4, plain, 4 + pkt_len);
        hmac_sha256(mac_k, 32, mac_in, 4 + 4 + pkt_len, s->tx_wire + 4 + pkt_len);
        aes128_ctr_xor(enc_k, iv, plain, 4 + pkt_len, s->tx_wire);
        wire_len = 4 + pkt_len + 32;
    } else {
        return false;
    }

    (*seq)++;
    return tr_send_all(&s->tr, s->tx_wire, wire_len);
}

/* Returns: 1 = packet received (*out_len set), 0 = timeout, -1 = error/closed */
static i32 ssh_recv_pkt_role(SshSession *s, const u8 **out_pl, usize *out_len, bool is_client, u32 timeout_ms) {
    if (!s || !out_pl || !out_len) return -1;
    u32 *seq = is_client ? &s->seq_s2c : &s->seq_c2s;
    const u8 *enc_k = is_client ? s->enc_k_s2c : s->enc_k_c2s;
    u8 *iv = is_client ? s->iv_s2c : s->iv_c2s;
    const u8 *mac_k = is_client ? s->mac_k_s2c : s->mac_k_c2s;

    u8 hdr[4];
    i64 got = s->tr.recv_fn(s->tr.ctx, hdr, 1, timeout_ms);
    if (got == -2) return 0; /* timeout */
    if (got <= 0) return -1;
    if (!tr_recv_exact(&s->tr, hdr + 1, 3, 5000)) return -1;

    u32 pkt_len = 0;
    u8 plain_hdr[4];
    u8 ctr_iv_start[16];
    if (!s->encrypted) {
        pkt_len = be32(hdr);
        n_memcpy(plain_hdr, hdr, 4);
    } else if (s->cipher_id == SSH_CIPHER_CHACHA20) {
        if (!ssh_chacha20_poly1305_decrypt_len(enc_k + 32, *seq, hdr, &pkt_len)) return -1;
        put_be32(plain_hdr, pkt_len);
    } else if (s->cipher_id == SSH_CIPHER_AES128GCM) {
        pkt_len = be32(hdr);
        n_memcpy(plain_hdr, hdr, 4);
    } else if (s->cipher_id == SSH_CIPHER_AES128CTR) {
        n_memcpy(ctr_iv_start, iv, 16);
        u8 tmp_iv[16];
        n_memcpy(tmp_iv, iv, 16);
        aes128_ctr_xor(enc_k, tmp_iv, hdr, 4, plain_hdr);
        pkt_len = be32(plain_hdr);
    } else {
        return -1;
    }

    if (pkt_len < 5 || pkt_len > SSH_MAX_PKT_SIZE - 64U) return -1;

    if (!s->encrypted) {
        if (!tr_recv_exact(&s->tr, s->rx_plain + 4, pkt_len, 5000)) return -1;
        n_memcpy(s->rx_plain, plain_hdr, 4);
    } else if (s->cipher_id == SSH_CIPHER_CHACHA20) {
        if (!tr_recv_exact(&s->tr, s->rx_wire + 4, pkt_len + 16, 5000)) return -1;
        n_memcpy(s->rx_wire, hdr, 4);
        if (!ssh_chacha20_poly1305_decrypt_body(enc_k, *seq, hdr, s->rx_wire + 4, pkt_len,
                                                s->rx_wire + 4 + pkt_len, s->rx_plain + 4)) {
            return -1;
        }
    } else if (s->cipher_id == SSH_CIPHER_AES128GCM) {
        if (!tr_recv_exact(&s->tr, s->rx_wire + 4, pkt_len + 16, 5000)) return -1;
        if (!aes128_gcm_decrypt(enc_k, iv, hdr, 4, s->rx_wire + 4, pkt_len,
                                s->rx_wire + 4 + pkt_len, s->rx_plain + 4)) {
            return -1;
        }
        ssh_iv_inc_be64(iv);
    } else if (s->cipher_id == SSH_CIPHER_AES128CTR) {
        if (!tr_recv_exact(&s->tr, s->rx_wire + 4, pkt_len + 32, 5000)) return -1;
        n_memcpy(s->rx_wire, hdr, 4);
        n_memcpy(iv, ctr_iv_start, 16);
        aes128_ctr_xor(enc_k, iv, s->rx_wire, 4 + pkt_len, s->rx_plain);
        u8 mac_in[4 + SSH_MAX_PKT_SIZE];
        put_be32(mac_in, *seq);
        n_memcpy(mac_in + 4, s->rx_plain, 4 + pkt_len);
        u8 exp_mac[32];
        hmac_sha256(mac_k, 32, mac_in, 4 + 4 + pkt_len, exp_mac);
        u8 diff = 0;
        for (int i = 0; i < 32; i++) diff |= (u8)(exp_mac[i] ^ s->rx_wire[4 + pkt_len + i]);
        if (diff != 0) return -1;
    }

    u8 pad_len = s->rx_plain[4];
    if ((u32)pad_len + 1U > pkt_len) return -1;
    usize plen = pkt_len - 1U - (usize)pad_len;
    (*seq)++;
    *out_pl = s->rx_plain + 5;
    *out_len = plen;
    return 1;
}

static bool ssh_send_pkt(SshSession *s, const u8 *payload, usize plen) {
    return ssh_send_pkt_role(s, payload, plen, true);
}

static i32 ssh_recv_pkt(SshSession *s, const u8 **out_pl, usize *out_len, u32 timeout_ms) {
    return ssh_recv_pkt_role(s, out_pl, out_len, true, timeout_ms);
}

/* ==================== Key Derivation (RFC 4253 §7.2) ==================== */

static void ssh_derive_key(const u8 *k_mpint, usize k_mpint_len,
                           const u8 hash_h[32], char letter,
                           const u8 session_id[32], u8 *out, usize need) {
    u8 buf[32];
    Sha256Ctx sc;
    sha256_init(&sc);
    sha256_update(&sc, k_mpint, k_mpint_len);
    sha256_update(&sc, hash_h, 32);
    sha256_update(&sc, (const u8 *)&letter, 1);
    sha256_update(&sc, session_id, 32);
    sha256_final(&sc, buf);
    usize done = need < 32 ? need : 32;
    n_memcpy(out, buf, done);
    while (done < need) {
        sha256_init(&sc);
        sha256_update(&sc, k_mpint, k_mpint_len);
        sha256_update(&sc, hash_h, 32);
        sha256_update(&sc, out, done);
        sha256_final(&sc, buf);
        usize take = need - done;
        if (take > 32) take = 32;
        n_memcpy(out + done, buf, take);
        done += take;
    }
}

/* ==================== Host Key Signature Verification ==================== */

static bool ecdsa_raw_rs_to_der(const u8 *r_bytes, usize r_len,
                                const u8 *s_bytes, usize s_len,
                                u8 *der, usize *der_len) {
    while (r_len > 0 && r_bytes[0] == 0) { r_bytes++; r_len--; }
    while (s_len > 0 && s_bytes[0] == 0) { s_bytes++; s_len--; }
    if (r_len == 0 || s_len == 0 || r_len > 33 || s_len > 33) return false;
    bool rpad = (r_bytes[0] & 0x80) != 0;
    bool spad = (s_bytes[0] & 0x80) != 0;
    usize tr = r_len + (rpad ? 1U : 0U);
    usize ts = s_len + (spad ? 1U : 0U);
    usize seq_len = 2 + tr + 2 + ts;
    usize p = 0;
    der[p++] = 0x30;
    der[p++] = (u8)seq_len;
    der[p++] = 0x02;
    der[p++] = (u8)tr;
    if (rpad) der[p++] = 0;
    n_memcpy(der + p, r_bytes, r_len); p += r_len;
    der[p++] = 0x02;
    der[p++] = (u8)ts;
    if (spad) der[p++] = 0;
    n_memcpy(der + p, s_bytes, s_len); p += s_len;
    *der_len = p;
    return true;
}

static bool ssh_verify_hostkey_sig(const u8 *hk_blob, usize hk_len,
                                   const u8 *sig_blob, usize sig_len,
                                   const u8 hash_h[32], char hk_type_out[32]) {
    RBuf hk, sg;
    rb_init(&hk, hk_blob, hk_len);
    rb_init(&sg, sig_blob, sig_len);
    usize kt_len = 0, st_len = 0;
    const u8 *kt = rb_str(&hk, &kt_len);
    const u8 *st = rb_str(&sg, &st_len);
    if (hk.err || sg.err || !kt || !st) return false;

    if (name_list_eq_bytes(kt, kt_len, "ssh-ed25519") &&
        name_list_eq_bytes(st, st_len, "ssh-ed25519")) {
        usize pl = 0, sl = 0;
        const u8 *pk = rb_str(&hk, &pl);
        const u8 *sb = rb_str(&sg, &sl);
        if (hk.err || sg.err || pl != 32 || sl != 64) return false;
        n_strcpy_lim(hk_type_out, "ssh-ed25519", 32);
        return ed25519_verify(pk, hash_h, 32, sb);
    }

    if (name_list_eq_bytes(kt, kt_len, "ssh-rsa") &&
        (name_list_eq_bytes(st, st_len, "rsa-sha2-256") ||
         name_list_eq_bytes(st, st_len, "rsa-sha2-512"))) {
        usize el = 0, nl = 0, sl = 0;
        const u8 *eb = rb_str(&hk, &el);
        const u8 *nb = rb_str(&hk, &nl);
        const u8 *sb = rb_str(&sg, &sl);
        if (hk.err || sg.err || !eb || !nb || !sb || el == 0 || el > 8 || nl < 64 || nl > 513) return false;
        u64 e = 0;
        for (usize i = 0; i < el; i++) e = (e << 8) | eb[i];
        while (nl > 0 && nb[0] == 0) { nb++; nl--; }
        bool is512 = name_list_eq_bytes(st, st_len, "rsa-sha2-512");
        n_strcpy_lim(hk_type_out, is512 ? "rsa-sha2-512" : "rsa-sha2-256", 32);
        u8 dig[64];
        if (is512) {
            sha512_oneshot(hash_h, 32, dig);
            return rsa_pkcs1_verify(nb, nl, e, sb, sl, HASH_ID_SHA512, dig, 64);
        }
        sha256_oneshot(hash_h, 32, dig);
        return rsa_pkcs1_verify(nb, nl, e, sb, sl, HASH_ID_SHA256, dig, 32);
    }

    if (name_list_eq_bytes(kt, kt_len, "ecdsa-sha2-nistp256") &&
        name_list_eq_bytes(st, st_len, "ecdsa-sha2-nistp256")) {
        usize cl = 0, ql = 0, sl = 0;
        const u8 *curve = rb_str(&hk, &cl);
        const u8 *q = rb_str(&hk, &ql);
        const u8 *sb = rb_str(&sg, &sl);
        if (hk.err || sg.err || !curve || !name_list_eq_bytes(curve, cl, "nistp256") ||
            ql != 65 || q[0] != 0x04) {
            return false;
        }
        RBuf rs; rb_init(&rs, sb, sl);
        usize rl = 0, ssl = 0;
        const u8 *rb = rb_str(&rs, &rl);
        const u8 *ssb = rb_str(&rs, &ssl);
        if (rs.err || !rb || !ssb) return false;
        u8 der[96]; usize der_len = 0;
        if (!ecdsa_raw_rs_to_der(rb, rl, ssb, ssl, der, &der_len)) return false;
        u8 dig[32];
        sha256_oneshot(hash_h, 32, dig);
        n_strcpy_lim(hk_type_out, "ecdsa-sha2-nistp256", 32);
        return ecdsa_p256_verify(q + 1, dig, der, der_len);
    }

    return false;
}

/* ==================== Banner Exchange ==================== */

static bool ssh_exchange_banners(SshSession *s, bool is_client) {
    n_strcpy_lim(s->client_banner, SSH_CLIENT_BANNER, sizeof(s->client_banner));
    u8 line[128];
    usize l = n_strlen(SSH_CLIENT_BANNER);
    n_memcpy(line, SSH_CLIENT_BANNER, l);
    line[l++] = '\r'; line[l++] = '\n';
    if (!tr_send_all(&s->tr, line, l)) return false;

    /* Read lines until one starts with "SSH-2.0-" (skip pre-banner lines per RFC 4253 §4.2) */
    for (int tries = 0; tries < 16; tries++) {
        u8 b[96];
        usize p = 0;
        bool got_nl = false;
        while (p + 1 < sizeof(b)) {
            u8 ch = 0;
            if (!tr_recv_exact(&s->tr, &ch, 1, 5000)) return false;
            if (ch == '\n') { got_nl = true; break; }
            if (ch != '\r') b[p++] = ch;
        }
        if (!got_nl) return false;
        b[p] = 0;
        if (p >= 8 && n_memcmp(b, "SSH-2.0-", 8) == 0) {
            if (is_client) n_strcpy_lim(s->server_banner, (const char *)b, sizeof(s->server_banner));
            else n_strcpy_lim(s->client_banner, (const char *)b, sizeof(s->client_banner));
            return true;
        }
    }
    return false;
}

static bool ssh_build_kexinit(u8 *out, usize cap, usize *out_len, const char *force_cipher) {
    WBuf w; wb_init(&w, out, cap);
    wb_u8(&w, SSH_MSG_KEXINIT);
    u8 cookie[16]; sys_entropy(cookie, 16);
    wb_raw(&w, cookie, 16);
    wb_cstr(&w, k_kex_list);
    wb_cstr(&w, k_hk_list);
    const char *enc = (force_cipher && force_cipher[0]) ? force_cipher : k_enc_list;
    wb_cstr(&w, enc);
    wb_cstr(&w, enc);
    wb_cstr(&w, k_mac_list);
    wb_cstr(&w, k_mac_list);
    wb_cstr(&w, k_cmp_list);
    wb_cstr(&w, k_cmp_list);
    wb_cstr(&w, "");
    wb_cstr(&w, "");
    wb_bool(&w, false);
    wb_u32(&w, 0);
    if (w.err) return false;
    *out_len = w.len;
    return true;
}

static u8 cipher_name_to_id(const char *name) {
    if (n_strcmp(name, "chacha20-poly1305@openssh.com") == 0) return SSH_CIPHER_CHACHA20;
    if (n_strcmp(name, "aes128-gcm@openssh.com") == 0) return SSH_CIPHER_AES128GCM;
    if (n_strcmp(name, "aes128-ctr") == 0) return SSH_CIPHER_AES128CTR;
    return SSH_CIPHER_NONE;
}

static void ssh_set_err(OliveSshOpenResp *resp, i32 code, const char *msg) {
    if (!resp) return;
    resp->status = code;
    n_strcpy_lim(resp->error_msg, msg, sizeof(resp->error_msg));
}

/* ==================== Client Handshake (KEX + HostKey + UserAuth + Channel) ==================== */

static i32 ssh_recv_ignoring_noise(SshSession *s, const u8 **pl, usize *plen, u32 timeout_ms) {
    for (int i = 0; i < 16; i++) {
        i32 r = ssh_recv_pkt(s, pl, plen, timeout_ms);
        if (r <= 0) return r;
        if (*plen == 0) continue;
        u8 mt = (*pl)[0];
        if (mt == SSH_MSG_IGNORE || mt == SSH_MSG_DEBUG ||
            mt == SSH_MSG_EXT_INFO || mt == SSH_MSG_USERAUTH_BANNER) {
            continue;
        }
        if (mt == SSH_MSG_GLOBAL_REQUEST) {
            /* Reply with REQUEST_FAILURE if want_reply=1 */
            RBuf gr; rb_init(&gr, *pl + 1, *plen - 1);
            usize nl = 0; (void)rb_str(&gr, &nl);
            if (!gr.err && rb_u8(&gr) != 0) {
                u8 fail = SSH_MSG_REQUEST_FAILURE;
                (void)ssh_send_pkt(s, &fail, 1);
            }
            continue;
        }
        return 1;
    }
    return -1;
}

i32 ssh_client_handshake(SshSession *s, const SshTransport *tr,
                         const OliveSshOpenReq *req, OliveSshOpenResp *resp,
                         const char *force_cipher) {
    n_memset(s, 0, sizeof(*s));
    n_memset(resp, 0, sizeof(*resp));
    s->tr = *tr;
    s->open = true;

    if (!ssh_exchange_banners(s, true)) {
        ssh_set_err(resp, OLIVE_SSH_ERR_PROTO, "SSH banner exchange failed");
        return resp->status;
    }
    n_strcpy_lim(resp->server_banner, s->server_banner, sizeof(resp->server_banner));

    /* 1. KEXINIT */
    if (!ssh_build_kexinit(s->kex_ic, sizeof(s->kex_ic), &s->kex_ic_len, force_cipher) ||
        !ssh_send_pkt(s, s->kex_ic, s->kex_ic_len)) {
        ssh_set_err(resp, OLIVE_SSH_ERR_KEX, "Failed to send KEXINIT");
        return resp->status;
    }
    const u8 *pl = NULL; usize plen = 0;
    if (ssh_recv_ignoring_noise(s, &pl, &plen, 8000) <= 0 || plen < 17 || pl[0] != SSH_MSG_KEXINIT) {
        ssh_set_err(resp, OLIVE_SSH_ERR_KEX, "Invalid server KEXINIT");
        return resp->status;
    }
    if (plen > sizeof(s->kex_is)) {
        ssh_set_err(resp, OLIVE_SSH_ERR_KEX, "Server KEXINIT too large");
        return resp->status;
    }
    n_memcpy(s->kex_is, pl, plen);
    s->kex_is_len = plen;

    RBuf ki; rb_init(&ki, pl + 17, plen - 17);
    usize l_kex = 0, l_hk = 0, l_enc_cs = 0, l_enc_sc = 0;
    const u8 *s_kex = rb_str(&ki, &l_kex);
    const u8 *s_hk  = rb_str(&ki, &l_hk);
    const u8 *s_ecs = rb_str(&ki, &l_enc_cs);
    const u8 *s_esc = rb_str(&ki, &l_enc_sc);
    if (ki.err || !s_kex || !s_hk || !s_ecs || !s_esc) {
        ssh_set_err(resp, OLIVE_SSH_ERR_KEX, "Malformed KEXINIT lists");
        return resp->status;
    }
    if (!negotiate_first(k_kex_list, s_kex, l_kex) ||
        !negotiate_first(k_hk_list, s_hk, l_hk)) {
        ssh_set_err(resp, OLIVE_SSH_ERR_KEX, "No compatible KEX/hostkey algorithm");
        return resp->status;
    }
    const char *enc_use = (force_cipher && force_cipher[0]) ? force_cipher : k_enc_list;
    const char *neg_c = negotiate_first(enc_use, s_ecs, l_enc_cs);
    const char *neg_s = negotiate_first(enc_use, s_esc, l_enc_sc);
    if (!neg_c || !neg_s || n_strcmp(neg_c, neg_s) != 0) {
        ssh_set_err(resp, OLIVE_SSH_ERR_KEX, "No compatible cipher suite");
        return resp->status;
    }
    s->cipher_id = cipher_name_to_id(neg_c);
    if (s->cipher_id == SSH_CIPHER_NONE) {
        ssh_set_err(resp, OLIVE_SSH_ERR_KEX, "Unsupported cipher");
        return resp->status;
    }
    n_strcpy_lim(resp->cipher_name, neg_c, sizeof(resp->cipher_name));

    /* 2. Curve25519 ECDH KEX */
    u8 eph_sk[32], eph_pk[32];
    sys_entropy(eph_sk, 32);
    x25519_base(eph_pk, eph_sk);

    u8 ki_msg[64];
    WBuf kw; wb_init(&kw, ki_msg, sizeof(ki_msg));
    wb_u8(&kw, SSH_MSG_KEX_ECDH_INIT);
    wb_str(&kw, eph_pk, 32);
    if (kw.err || !ssh_send_pkt(s, ki_msg, kw.len)) {
        ssh_scrub(eph_sk, 32);
        ssh_set_err(resp, OLIVE_SSH_ERR_KEX, "Failed to send KEX_ECDH_INIT");
        return resp->status;
    }

    if (ssh_recv_ignoring_noise(s, &pl, &plen, 8000) <= 0 || plen < 2 || pl[0] != SSH_MSG_KEX_ECDH_REPLY) {
        ssh_scrub(eph_sk, 32);
        ssh_set_err(resp, OLIVE_SSH_ERR_KEX, "Invalid KEX_ECDH_REPLY");
        return resp->status;
    }
    RBuf kr; rb_init(&kr, pl + 1, plen - 1);
    usize hk_len = 0, qs_len = 0, sig_len = 0;
    const u8 *hk_blob = rb_str(&kr, &hk_len);
    const u8 *qs      = rb_str(&kr, &qs_len);
    const u8 *sig_b   = rb_str(&kr, &sig_len);
    if (kr.err || !hk_blob || !qs || !sig_b || qs_len != 32 || hk_len == 0 || hk_len > sizeof(resp->hostkey_blob)) {
        ssh_scrub(eph_sk, 32);
        ssh_set_err(resp, OLIVE_SSH_ERR_KEX, "Malformed KEX_ECDH_REPLY");
        return resp->status;
    }

    u8 ss[32];
    x25519_scalarmult(ss, eph_sk, qs);
    ssh_scrub(eph_sk, 32);
    u8 ss_or = 0;
    for (int i = 0; i < 32; i++) ss_or |= ss[i];
    if (ss_or == 0) {
        ssh_scrub(ss, 32);
        ssh_set_err(resp, OLIVE_SSH_ERR_KEX, "Invalid peer X25519 public key");
        return resp->status;
    }

    /* Compute mpint K and exchange hash H */
    u8 k_mpint[40];
    WBuf kmw; wb_init(&kmw, k_mpint, sizeof(k_mpint));
    wb_mpint_be(&kmw, ss, 32);
    ssh_scrub(ss, 32);

    u8 hbuf[4];
    Sha256Ctx hs;
    sha256_init(&hs);
    put_be32(hbuf, (u32)n_strlen(s->client_banner)); sha256_update(&hs, hbuf, 4);
    sha256_update(&hs, (const u8 *)s->client_banner, n_strlen(s->client_banner));
    put_be32(hbuf, (u32)n_strlen(s->server_banner)); sha256_update(&hs, hbuf, 4);
    sha256_update(&hs, (const u8 *)s->server_banner, n_strlen(s->server_banner));
    put_be32(hbuf, (u32)s->kex_ic_len); sha256_update(&hs, hbuf, 4);
    sha256_update(&hs, s->kex_ic, s->kex_ic_len);
    put_be32(hbuf, (u32)s->kex_is_len); sha256_update(&hs, hbuf, 4);
    sha256_update(&hs, s->kex_is, s->kex_is_len);
    put_be32(hbuf, (u32)hk_len); sha256_update(&hs, hbuf, 4);
    sha256_update(&hs, hk_blob, hk_len);
    put_be32(hbuf, 32); sha256_update(&hs, hbuf, 4);
    sha256_update(&hs, eph_pk, 32);
    put_be32(hbuf, 32); sha256_update(&hs, hbuf, 4);
    sha256_update(&hs, qs, 32);
    sha256_update(&hs, k_mpint, kmw.len);
    u8 hash_h[32];
    sha256_final(&hs, hash_h);
    n_memcpy(s->session_id, hash_h, 32);

    /* Copy host key + fingerprint before checks so TOFU prompt can display it */
    resp->hostkey_len = (u32)hk_len;
    n_memcpy(resp->hostkey_blob, hk_blob, hk_len);
    ssh_hostkey_fingerprint(hk_blob, hk_len, resp->hostkey_fp);

    /* Cryptographically verify host key signature (FAIL CLOSED!) */
    if (!ssh_verify_hostkey_sig(hk_blob, hk_len, sig_b, sig_len, hash_h, resp->hostkey_type)) {
        ssh_scrub(k_mpint, sizeof(k_mpint));
        ssh_set_err(resp, OLIVE_SSH_ERR_KEX, "Host key signature verification failed");
        return resp->status;
    }

    /* Enforce known_hosts pin / TOFU */
    if (req->has_pinned_hostkey) {
        if (req->pinned_hostkey_len != hk_len ||
            n_memcmp(req->pinned_hostkey, hk_blob, hk_len) != 0) {
            ssh_scrub(k_mpint, sizeof(k_mpint));
            ssh_set_err(resp, OLIVE_SSH_ERR_HOSTKEY_MISMATCH, "REMOTE HOST IDENTIFICATION HAS CHANGED");
            return resp->status;
        }
    } else if (req->strict_host_key) {
        ssh_scrub(k_mpint, sizeof(k_mpint));
        ssh_set_err(resp, OLIVE_SSH_ERR_HOSTKEY_UNKNOWN, "Unknown host key");
        return resp->status;
    }

    /* 3. NEWKEYS */
    u8 nk = SSH_MSG_NEWKEYS;
    if (!ssh_send_pkt(s, &nk, 1) ||
        ssh_recv_ignoring_noise(s, &pl, &plen, 8000) <= 0 || plen < 1 || pl[0] != SSH_MSG_NEWKEYS) {
        ssh_scrub(k_mpint, sizeof(k_mpint));
        ssh_set_err(resp, OLIVE_SSH_ERR_KEX, "NEWKEYS exchange failed");
        return resp->status;
    }

    if (s->cipher_id == SSH_CIPHER_CHACHA20) {
        ssh_derive_key(k_mpint, kmw.len, hash_h, 'C', s->session_id, s->enc_k_c2s, 64);
        ssh_derive_key(k_mpint, kmw.len, hash_h, 'D', s->session_id, s->enc_k_s2c, 64);
    } else if (s->cipher_id == SSH_CIPHER_AES128GCM) {
        ssh_derive_key(k_mpint, kmw.len, hash_h, 'A', s->session_id, s->iv_c2s, 12);
        ssh_derive_key(k_mpint, kmw.len, hash_h, 'B', s->session_id, s->iv_s2c, 12);
        ssh_derive_key(k_mpint, kmw.len, hash_h, 'C', s->session_id, s->enc_k_c2s, 16);
        ssh_derive_key(k_mpint, kmw.len, hash_h, 'D', s->session_id, s->enc_k_s2c, 16);
    } else {
        ssh_derive_key(k_mpint, kmw.len, hash_h, 'A', s->session_id, s->iv_c2s, 16);
        ssh_derive_key(k_mpint, kmw.len, hash_h, 'B', s->session_id, s->iv_s2c, 16);
        ssh_derive_key(k_mpint, kmw.len, hash_h, 'C', s->session_id, s->enc_k_c2s, 16);
        ssh_derive_key(k_mpint, kmw.len, hash_h, 'D', s->session_id, s->enc_k_s2c, 16);
        ssh_derive_key(k_mpint, kmw.len, hash_h, 'E', s->session_id, s->mac_k_c2s, 32);
        ssh_derive_key(k_mpint, kmw.len, hash_h, 'F', s->session_id, s->mac_k_s2c, 32);
    }
    ssh_scrub(k_mpint, sizeof(k_mpint));
    s->encrypted = true;

    /* 4. ssh-userauth service */
    u8 msg[1024];
    WBuf mw; wb_init(&mw, msg, sizeof(msg));
    wb_u8(&mw, SSH_MSG_SERVICE_REQUEST);
    wb_cstr(&mw, "ssh-userauth");
    if (!ssh_send_pkt(s, msg, mw.len) ||
        ssh_recv_ignoring_noise(s, &pl, &plen, 8000) <= 0 || pl[0] != SSH_MSG_SERVICE_ACCEPT) {
        ssh_set_err(resp, OLIVE_SSH_ERR_AUTH, "ssh-userauth rejected");
        return resp->status;
    }

    bool authed = false;

    /* 4a. Public-key Ed25519 authentication */
    if (!authed && req->auth_mode == OLIVE_SSH_AUTH_PUBKEY && req->has_privkey) {
        u8 pub[32], pk_blob[64];
        ed25519_pubkey(req->privkey_seed, pub);
        WBuf pb; wb_init(&pb, pk_blob, sizeof(pk_blob));
        wb_cstr(&pb, "ssh-ed25519");
        wb_str(&pb, pub, 32);

        u8 to_sign[512];
        WBuf sw; wb_init(&sw, to_sign, sizeof(to_sign));
        wb_str(&sw, s->session_id, 32);
        wb_u8(&sw, SSH_MSG_USERAUTH_REQUEST);
        wb_cstr(&sw, req->user);
        wb_cstr(&sw, "ssh-connection");
        wb_cstr(&sw, "publickey");
        wb_bool(&sw, true);
        wb_cstr(&sw, "ssh-ed25519");
        wb_str(&sw, pk_blob, pb.len);
        u8 raw_sig[64], sig_wire[96];
        ed25519_sign(req->privkey_seed, pub, to_sign, sw.len, raw_sig);
        WBuf sgw; wb_init(&sgw, sig_wire, sizeof(sig_wire));
        wb_cstr(&sgw, "ssh-ed25519");
        wb_str(&sgw, raw_sig, 64);

        wb_init(&mw, msg, sizeof(msg));
        wb_u8(&mw, SSH_MSG_USERAUTH_REQUEST);
        wb_cstr(&mw, req->user);
        wb_cstr(&mw, "ssh-connection");
        wb_cstr(&mw, "publickey");
        wb_bool(&mw, true);
        wb_cstr(&mw, "ssh-ed25519");
        wb_str(&mw, pk_blob, pb.len);
        wb_str(&mw, sig_wire, sgw.len);
        if (!mw.err && ssh_send_pkt(s, msg, mw.len) &&
            ssh_recv_ignoring_noise(s, &pl, &plen, 8000) > 0 && plen >= 1) {
            if (pl[0] == SSH_MSG_USERAUTH_SUCCESS) authed = true;
        }
        ssh_scrub(raw_sig, sizeof(raw_sig));
    }

    /* 4b. Password authentication (+ keyboard-interactive fallback) */
    if (!authed && req->auth_mode == OLIVE_SSH_AUTH_PASSWORD) {
        wb_init(&mw, msg, sizeof(msg));
        wb_u8(&mw, SSH_MSG_USERAUTH_REQUEST);
        wb_cstr(&mw, req->user);
        wb_cstr(&mw, "ssh-connection");
        wb_cstr(&mw, "password");
        wb_bool(&mw, false);
        wb_cstr(&mw, req->password);
        if (!mw.err && ssh_send_pkt(s, msg, mw.len) &&
            ssh_recv_ignoring_noise(s, &pl, &plen, 8000) > 0 && plen >= 1) {
            if (pl[0] == SSH_MSG_USERAUTH_SUCCESS) {
                authed = true;
            } else if (pl[0] == SSH_MSG_USERAUTH_FAILURE) {
                /* Try keyboard-interactive once if server advertises it */
                RBuf fr; rb_init(&fr, pl + 1, plen - 1);
                usize ml = 0; const u8 *meths = rb_str(&fr, &ml);
                if (!fr.err && meths && name_list_contains(meths, ml, "keyboard-interactive")) {
                    wb_init(&mw, msg, sizeof(msg));
                    wb_u8(&mw, SSH_MSG_USERAUTH_REQUEST);
                    wb_cstr(&mw, req->user);
                    wb_cstr(&mw, "ssh-connection");
                    wb_cstr(&mw, "keyboard-interactive");
                    wb_cstr(&mw, "");
                    wb_cstr(&mw, "");
                    if (!mw.err && ssh_send_pkt(s, msg, mw.len)) {
                        for (int ki_i = 0; ki_i < 4; ki_i++) {
                            if (ssh_recv_ignoring_noise(s, &pl, &plen, 8000) <= 0 || plen < 1) break;
                            if (pl[0] == SSH_MSG_USERAUTH_SUCCESS) { authed = true; break; }
                            if (pl[0] == SSH_MSG_USERAUTH_INFO_REQ) {
                                RBuf ir; rb_init(&ir, pl + 1, plen - 1);
                                usize d1 = 0, d2 = 0, d3 = 0;
                                (void)rb_str(&ir, &d1); (void)rb_str(&ir, &d2); (void)rb_str(&ir, &d3);
                                u32 np = ir.err ? 0 : rb_u32(&ir);
                                wb_init(&mw, msg, sizeof(msg));
                                wb_u8(&mw, SSH_MSG_USERAUTH_INFO_RESP);
                                wb_u32(&mw, np);
                                for (u32 pi = 0; pi < np; pi++) wb_cstr(&mw, req->password);
                                if (mw.err || !ssh_send_pkt(s, msg, mw.len)) break;
                            } else {
                                break;
                            }
                        }
                    }
                }
            }
        }
        ssh_scrub(msg, sizeof(msg));
    }

    if (!authed && req->auth_mode == OLIVE_SSH_AUTH_NONE) {
        wb_init(&mw, msg, sizeof(msg));
        wb_u8(&mw, SSH_MSG_USERAUTH_REQUEST);
        wb_cstr(&mw, req->user);
        wb_cstr(&mw, "ssh-connection");
        wb_cstr(&mw, "none");
        if (!mw.err && ssh_send_pkt(s, msg, mw.len) &&
            ssh_recv_ignoring_noise(s, &pl, &plen, 8000) > 0 && plen >= 1 &&
            pl[0] == SSH_MSG_USERAUTH_SUCCESS) {
            authed = true;
        }
    }

    if (!authed) {
        ssh_set_err(resp, OLIVE_SSH_ERR_AUTH, "Authentication failed");
        return resp->status;
    }

    /* 5. Open session channel */
    s->local_chan = 0;
    s->local_win = SSH_INIT_WIN;
    wb_init(&mw, msg, sizeof(msg));
    wb_u8(&mw, SSH_MSG_CHANNEL_OPEN);
    wb_cstr(&mw, "session");
    wb_u32(&mw, s->local_chan);
    wb_u32(&mw, s->local_win);
    wb_u32(&mw, SSH_LOCAL_MAX_PKT);
    if (mw.err || !ssh_send_pkt(s, msg, mw.len) ||
        ssh_recv_ignoring_noise(s, &pl, &plen, 8000) <= 0 || plen < 17 ||
        pl[0] != SSH_MSG_CHANNEL_OPEN_CONF) {
        ssh_set_err(resp, OLIVE_SSH_ERR_CHANNEL, "Failed to open SSH session channel");
        return resp->status;
    }
    RBuf co; rb_init(&co, pl + 1, plen - 1);
    (void)rb_u32(&co); /* recipient_chan */
    s->remote_chan = rb_u32(&co);
    s->remote_win = rb_u32(&co);
    s->remote_max_pkt = rb_u32(&co);
    if (co.err || s->remote_max_pkt == 0) {
        ssh_set_err(resp, OLIVE_SSH_ERR_CHANNEL, "Invalid channel confirmation");
        return resp->status;
    }
    if (s->remote_max_pkt > 2048U) s->remote_max_pkt = 2048U;
    s->channel_open = true;

    /* 6. Optional PTY + shell or exec */
    if (req->want_pty && !req->exec_cmd[0]) {
        u32 cols = req->cols ? req->cols : 80U;
        u32 rows = req->rows ? req->rows : 24U;
        wb_init(&mw, msg, sizeof(msg));
        wb_u8(&mw, SSH_MSG_CHANNEL_REQUEST);
        wb_u32(&mw, s->remote_chan);
        wb_cstr(&mw, "pty-req");
        wb_bool(&mw, true);
        wb_cstr(&mw, "xterm-256color");
        wb_u32(&mw, cols);
        wb_u32(&mw, rows);
        wb_u32(&mw, 0);
        wb_u32(&mw, 0);
        wb_str(&mw, (const u8 *)"", 0);
        if (!mw.err && ssh_send_pkt(s, msg, mw.len)) {
            (void)ssh_recv_ignoring_noise(s, &pl, &plen, 5000);
        }
    }

    if (req->exec_cmd[0]) {
        wb_init(&mw, msg, sizeof(msg));
        wb_u8(&mw, SSH_MSG_CHANNEL_REQUEST);
        wb_u32(&mw, s->remote_chan);
        wb_cstr(&mw, "exec");
        wb_bool(&mw, true);
        wb_cstr(&mw, req->exec_cmd);
    } else {
        wb_init(&mw, msg, sizeof(msg));
        wb_u8(&mw, SSH_MSG_CHANNEL_REQUEST);
        wb_u32(&mw, s->remote_chan);
        wb_cstr(&mw, "shell");
        wb_bool(&mw, true);
    }
    if (mw.err || !ssh_send_pkt(s, msg, mw.len)) {
        ssh_set_err(resp, OLIVE_SSH_ERR_CHANNEL, "Failed to start remote shell/exec");
        return resp->status;
    }
    if (ssh_recv_ignoring_noise(s, &pl, &plen, 8000) <= 0 || pl[0] != SSH_MSG_CHANNEL_SUCCESS) {
        ssh_set_err(resp, OLIVE_SSH_ERR_CHANNEL, "Remote rejected shell/exec request");
        return resp->status;
    }

    resp->status = OLIVE_SSH_OK;
    return OLIVE_SSH_OK;
}

i32 ssh_client_send_data(SshSession *s, const u8 *data, usize len) {
    if (!s || !s->channel_open || s->closed) return OLIVE_SSH_ERR_CHANNEL;
    usize sent = 0;
    u8 msg[2100];
    while (sent < len) {
        usize chunk = len - sent;
        if (chunk > 2000U) chunk = 2000U;
        if (chunk > s->remote_max_pkt) chunk = s->remote_max_pkt;
        WBuf mw; wb_init(&mw, msg, sizeof(msg));
        wb_u8(&mw, SSH_MSG_CHANNEL_DATA);
        wb_u32(&mw, s->remote_chan);
        wb_str(&mw, data + sent, chunk);
        if (mw.err || !ssh_send_pkt(s, msg, mw.len)) return OLIVE_SSH_ERR_NET;
        sent += chunk;
    }
    return OLIVE_SSH_OK;
}

i32 ssh_client_send_resize(SshSession *s, u16 cols, u16 rows) {
    if (!s || !s->channel_open || s->closed) return OLIVE_SSH_ERR_CHANNEL;
    u8 msg[64];
    WBuf mw; wb_init(&mw, msg, sizeof(msg));
    wb_u8(&mw, SSH_MSG_CHANNEL_REQUEST);
    wb_u32(&mw, s->remote_chan);
    wb_cstr(&mw, "window-change");
    wb_bool(&mw, false);
    wb_u32(&mw, cols);
    wb_u32(&mw, rows);
    wb_u32(&mw, 0);
    wb_u32(&mw, 0);
    if (mw.err || !ssh_send_pkt(s, msg, mw.len)) return OLIVE_SSH_ERR_NET;
    return OLIVE_SSH_OK;
}

i32 ssh_client_poll(SshSession *s, OliveSshIoMsg *io, u32 timeout_ms) {
    if (!s || !io) return OLIVE_SSH_ERR_PROTO;
    io->rx_len = 0;
    io->rx_err_len = 0;
    if (s->closed) { io->closed = 1; io->status = OLIVE_SSH_OK; return OLIVE_SSH_OK; }

    if (io->resize_cols > 0 && io->resize_rows > 0) {
        (void)ssh_client_send_resize(s, io->resize_cols, io->resize_rows);
    }
    if (io->tx_len > 0) {
        u32 tl = io->tx_len > sizeof(io->tx_data) ? (u32)sizeof(io->tx_data) : io->tx_len;
        i32 rc = ssh_client_send_data(s, io->tx_data, tl);
        if (rc != OLIVE_SSH_OK) { io->status = rc; io->closed = 1; return rc; }
    }

    for (int iter = 0; iter < 8; iter++) {
        const u8 *pl = NULL; usize plen = 0;
        i32 r = ssh_recv_pkt(s, &pl, &plen, iter == 0 ? timeout_ms : 0);
        if (r == 0) break;
        if (r < 0) { s->closed = true; break; }
        if (plen == 0) continue;
        u8 mt = pl[0];
        if (mt == SSH_MSG_CHANNEL_DATA && plen >= 9) {
            RBuf rb; rb_init(&rb, pl + 1, plen - 1);
            (void)rb_u32(&rb);
            usize dl = 0; const u8 *d = rb_str(&rb, &dl);
            if (!rb.err && d && dl > 0) {
                usize room = sizeof(io->rx_data) - io->rx_len;
                if (dl > room) dl = room;
                if (dl > 0) {
                    n_memcpy(io->rx_data + io->rx_len, d, dl);
                    io->rx_len += (u32)dl;
                }
                if (s->local_win > dl) s->local_win -= (u32)dl;
                if (s->local_win < SSH_INIT_WIN / 2U) {
                    u8 wa[12]; WBuf w; wb_init(&w, wa, sizeof(wa));
                    wb_u8(&w, SSH_MSG_CHANNEL_WIN_ADJUST);
                    wb_u32(&w, s->remote_chan);
                    wb_u32(&w, SSH_INIT_WIN / 2U);
                    if (!w.err) (void)ssh_send_pkt(s, wa, w.len);
                    s->local_win += SSH_INIT_WIN / 2U;
                }
                if (io->rx_len >= sizeof(io->rx_data)) break;
            }
        } else if (mt == SSH_MSG_CHANNEL_EXT_DATA && plen >= 13) {
            RBuf rb; rb_init(&rb, pl + 1, plen - 1);
            (void)rb_u32(&rb); (void)rb_u32(&rb);
            usize dl = 0; const u8 *d = rb_str(&rb, &dl);
            if (!rb.err && d && dl > 0) {
                usize room = sizeof(io->rx_err) - io->rx_err_len;
                if (dl > room) dl = room;
                if (dl > 0) {
                    n_memcpy(io->rx_err + io->rx_err_len, d, dl);
                    io->rx_err_len += (u32)dl;
                }
            }
        } else if (mt == SSH_MSG_CHANNEL_REQUEST && plen >= 10) {
            RBuf rb; rb_init(&rb, pl + 1, plen - 1);
            (void)rb_u32(&rb);
            usize rl = 0; const u8 *rn = rb_str(&rb, &rl);
            u8 want = rb_u8(&rb);
            if (!rb.err && rn && name_list_eq_bytes(rn, rl, "exit-status")) {
                s->exit_status = (i32)rb_u32(&rb);
                s->has_exit_status = true;
            }
            if (want) {
                u8 rep[5]; WBuf w; wb_init(&w, rep, sizeof(rep));
                wb_u8(&w, SSH_MSG_CHANNEL_FAILURE);
                wb_u32(&w, s->remote_chan);
                (void)ssh_send_pkt(s, rep, w.len);
            }
        } else if (mt == SSH_MSG_CHANNEL_EOF) {
            s->eof = true;
        } else if (mt == SSH_MSG_CHANNEL_CLOSE) {
            u8 cc[5]; WBuf w; wb_init(&w, cc, sizeof(cc));
            wb_u8(&w, SSH_MSG_CHANNEL_CLOSE);
            wb_u32(&w, s->remote_chan);
            (void)ssh_send_pkt(s, cc, w.len);
            s->closed = true;
            break;
        } else if (mt == SSH_MSG_DISCONNECT) {
            s->closed = true;
            break;
        }
    }

    io->eof = s->eof ? 1 : 0;
    io->closed = s->closed ? 1 : 0;
    io->has_exit_status = s->has_exit_status ? 1 : 0;
    io->exit_status = s->exit_status;
    io->status = OLIVE_SSH_OK;
    return OLIVE_SSH_OK;
}

void ssh_client_close(SshSession *s) {
    if (!s) return;
    if (s->channel_open && !s->closed) {
        u8 cc[5]; WBuf w; wb_init(&w, cc, sizeof(cc));
        wb_u8(&w, SSH_MSG_CHANNEL_CLOSE);
        wb_u32(&w, s->remote_chan);
        (void)ssh_send_pkt(s, cc, w.len);
    }
    if (s->open) {
        u8 dc[16]; WBuf w; wb_init(&w, dc, sizeof(dc));
        wb_u8(&w, SSH_MSG_DISCONNECT);
        wb_u32(&w, 11); /* SSH_DISCONNECT_BY_APPLICATION */
        wb_cstr(&w, "bye");
        wb_cstr(&w, "");
        if (!w.err) (void)ssh_send_pkt(s, dc, w.len);
    }
    if (s->tr.close_fn) s->tr.close_fn(s->tr.ctx);
    ssh_scrub(s->enc_k_c2s, sizeof(s->enc_k_c2s));
    ssh_scrub(s->enc_k_s2c, sizeof(s->enc_k_s2c));
    ssh_scrub(s->mac_k_c2s, sizeof(s->mac_k_c2s));
    ssh_scrub(s->mac_k_s2c, sizeof(s->mac_k_s2c));
    n_memset(s, 0, sizeof(*s));
}

/* ==================== Keygen & Netd Session Manager ==================== */

void ssh_keygen_ed25519(OliveSshKeygenResp *resp, const u8 *opt_seed) {
    if (!resp) return;
    n_memset(resp, 0, sizeof(*resp));
    if (opt_seed) n_memcpy(resp->seed, opt_seed, 32);
    else sys_entropy(resp->seed, 32);
    ed25519_pubkey(resp->seed, resp->pubkey);

    u8 blob[64]; WBuf w; wb_init(&w, blob, sizeof(blob));
    wb_cstr(&w, "ssh-ed25519");
    wb_str(&w, resp->pubkey, 32);
    ssh_hostkey_fingerprint(blob, w.len, resp->fingerprint);
    n_strcpy_lim(resp->openssh_pub, "ssh-ed25519 ", sizeof(resp->openssh_pub));
    usize p = n_strlen(resp->openssh_pub);
    p += ssh_b64_encode(blob, w.len, resp->openssh_pub + p, sizeof(resp->openssh_pub) - p);
    n_strcpy_lim(resp->openssh_pub + p, " olive@olive", sizeof(resp->openssh_pub) - p);
    resp->status = OLIVE_SSH_OK;
}

static i64 tcp_tr_send(void *ctx, const u8 *data, usize len) { return tcp_send((TcpConn *)ctx, data, len); }
static i64 tcp_tr_recv(void *ctx, u8 *out, usize max_len, u32 tmo) { return tcp_recv((TcpConn *)ctx, out, max_len, tmo); }
static void tcp_tr_close(void *ctx) { tcp_close((TcpConn *)ctx); }

static SshSession g_ssh_sessions[OLIVE_SSH_MAX_SESSIONS];

i32 ssh_mgr_open(const OliveSshOpenReq *req, OliveSshOpenResp *resp) {
    n_memset(resp, 0, sizeof(*resp));
    if (!req || !req->host[0] || !req->user[0]) {
        ssh_set_err(resp, OLIVE_SSH_ERR_PROTO, "Missing SSH host or user");
        return resp->status;
    }
    i32 slot = -1;
    for (i32 i = 0; i < OLIVE_SSH_MAX_SESSIONS; i++) {
        if (!g_ssh_sessions[i].used) { slot = i; break; }
    }
    if (slot < 0) {
        ssh_set_err(resp, OLIVE_SSH_ERR_FULL, "Max SSH sessions open");
        return resp->status;
    }
    u32 ip = 0;
    if (!net_dns_resolve(req->host, &ip)) {
        ssh_set_err(resp, OLIVE_SSH_ERR_NET, "DNS resolution failed");
        return resp->status;
    }
    SshSession *s = &g_ssh_sessions[slot];
    n_memset(s, 0, sizeof(*s));
    u16 port = req->port ? req->port : 22U;
    if (!tcp_connect(&s->tcp, ip, port, 8000)) {
        ssh_set_err(resp, OLIVE_SSH_ERR_NET, "TCP connection failed");
        return resp->status;
    }
    SshTransport tr = { .ctx = &s->tcp, .send_fn = tcp_tr_send, .recv_fn = tcp_tr_recv, .close_fn = tcp_tr_close };
    i32 rc = ssh_client_handshake(s, &tr, req, resp, NULL);
    if (rc != OLIVE_SSH_OK) {
        ssh_client_close(s);
        return rc;
    }
    s->used = true;
    resp->session_id = slot;
    return OLIVE_SSH_OK;
}

i32 ssh_mgr_io(OliveSshIoMsg *io) {
    if (!io || io->session_id < 0 || io->session_id >= OLIVE_SSH_MAX_SESSIONS ||
        !g_ssh_sessions[io->session_id].used) {
        if (io) { io->closed = 1; io->status = OLIVE_SSH_ERR_CHANNEL; }
        return OLIVE_SSH_ERR_CHANNEL;
    }
    SshSession *s = &g_ssh_sessions[io->session_id];
    i32 rc = ssh_client_poll(s, io, 15);
    if (io->closed) {
        ssh_client_close(s);
    }
    return rc;
}

void ssh_mgr_close(u32 sid) {
    if (sid < OLIVE_SSH_MAX_SESSIONS && g_ssh_sessions[sid].used) {
        ssh_client_close(&g_ssh_sessions[sid]);
    }
}

/* ==================== Loopback RFC Test / Startup Selftest ==================== */

typedef struct {
    u8    buf[32768];
    usize head;
    usize tail;
    bool  closed;
} LoopPipe;

static void lp_init(LoopPipe *p) { p->head = 0; p->tail = 0; p->closed = false; }
static i64 lp_send(void *ctx, const u8 *d, usize n) {
    LoopPipe *p = (LoopPipe *)ctx;
    usize avail = sizeof(p->buf) - p->tail;
    if (n > avail) n = avail;
    if (n == 0) return -1;
    n_memcpy(p->buf + p->tail, d, n);
    p->tail += n;
    return (i64)n;
}
static i64 lp_recv(void *ctx, u8 *out, usize n, u32 tmo) {
    (void)tmo;
    LoopPipe *p = (LoopPipe *)ctx;
    usize avail = p->tail - p->head;
    if (avail == 0) return p->closed ? 0 : -2;
    if (n > avail) n = avail;
    n_memcpy(out, p->buf + p->head, n);
    p->head += n;
    return (i64)n;
}

typedef struct {
    LoopPipe *c2s;
    LoopPipe *s2c;
} BiPipe;

static i64 bp_c_send(void *ctx, const u8 *d, usize n) { return lp_send(((BiPipe *)ctx)->c2s, d, n); }
static i64 bp_c_recv(void *ctx, u8 *o, usize n, u32 t) { return lp_recv(((BiPipe *)ctx)->s2c, o, n, t); }
static i64 bp_s_send(void *ctx, const u8 *d, usize n) { return lp_send(((BiPipe *)ctx)->s2c, d, n); }
static i64 bp_s_recv(void *ctx, u8 *o, usize n, u32 t) { return lp_recv(((BiPipe *)ctx)->c2s, o, n, t); }

/* Minimal synchronous-step loopback server driving handshake alongside client */
bool ssh_loopback_test_one(const SshLoopServerCfg *cfg,
                           const OliveSshOpenReq *req,
                           OliveSshOpenResp *resp,
                           char *out_buf, usize out_cap,
                           i32 *out_exit) {
    static LoopPipe s_c2s, s_s2c;
    static SshSession s_cli, s_srv;
    lp_init(&s_c2s); lp_init(&s_s2c);
    BiPipe bp = { .c2s = &s_c2s, .s2c = &s_s2c };
    SshTransport ctr = { .ctx = &bp, .send_fn = bp_c_send, .recv_fn = bp_c_recv, .close_fn = NULL };
    SshTransport str = { .ctx = &bp, .send_fn = bp_s_send, .recv_fn = bp_s_recv, .close_fn = NULL };

    n_memset(&s_cli, 0, sizeof(s_cli));
    n_memset(&s_srv, 0, sizeof(s_srv));
    n_memset(resp, 0, sizeof(*resp));
    s_cli.tr = ctr; s_cli.open = true;
    s_srv.tr = str; s_srv.open = true;

    const char *cb = SSH_CLIENT_BANNER;
    const char *sb = "SSH-2.0-OliveTestSrv";
    n_strcpy_lim(s_cli.client_banner, cb, sizeof(s_cli.client_banner));
    n_strcpy_lim(s_cli.server_banner, sb, sizeof(s_cli.server_banner));
    n_strcpy_lim(s_srv.client_banner, cb, sizeof(s_srv.client_banner));
    n_strcpy_lim(s_srv.server_banner, sb, sizeof(s_srv.server_banner));
    n_strcpy_lim(resp->server_banner, sb, sizeof(resp->server_banner));

    /* Pre-seed server banner -> c2s? No: client reads from s2c, server reads from c2s */
    u8 bl[40];
    usize b1 = n_strlen(sb); n_memcpy(bl, sb, b1); bl[b1++] = '\r'; bl[b1++] = '\n';
    (void)lp_send(&s_s2c, bl, b1);
    usize b2 = n_strlen(cb); n_memcpy(bl, cb, b2); bl[b2++] = '\r'; bl[b2++] = '\n';
    (void)lp_send(&s_c2s, bl, b2);

    /* Consume banners and build KEXINIT on both sides */
    if (!ssh_build_kexinit(s_cli.kex_ic, sizeof(s_cli.kex_ic), &s_cli.kex_ic_len, cfg->forced_cipher)) return false;
    if (!ssh_build_kexinit(s_srv.kex_is, sizeof(s_srv.kex_is), &s_srv.kex_is_len, cfg->forced_cipher)) return false;
    const char *cipher_name = cfg->forced_cipher ? cfg->forced_cipher : "chacha20-poly1305@openssh.com";
    u8 cid = cipher_name_to_id(cipher_name);
    s_cli.cipher_id = cid; s_srv.cipher_id = cid;
    n_strcpy_lim(resp->cipher_name, cipher_name, sizeof(resp->cipher_name));

    /* Run ECDH directly over loopback pipe */
    u8 c_sk[32], c_pk[32], s_sk[32], s_pk[32], ss_c[32], ss_s[32];
    sys_entropy(c_sk, 32); x25519_base(c_pk, c_sk);
    sys_entropy(s_sk, 32); x25519_base(s_pk, s_sk);
    x25519_scalarmult(ss_c, c_sk, s_pk);
    x25519_scalarmult(ss_s, s_sk, c_pk);
    if (n_memcmp(ss_c, ss_s, 32) != 0) return false;

    u8 k_mp[40]; WBuf kmw; wb_init(&kmw, k_mp, sizeof(k_mp)); wb_mpint_be(&kmw, ss_c, 32);

    u8 hk_blob[64]; WBuf hbw; wb_init(&hbw, hk_blob, sizeof(hk_blob));
    wb_cstr(&hbw, "ssh-ed25519");
    wb_str(&hbw, cfg->host_pub, 32);

    u8 hbuf[4]; Sha256Ctx hs;
    sha256_init(&hs);
    put_be32(hbuf, (u32)n_strlen(cb)); sha256_update(&hs, hbuf, 4); sha256_update(&hs, (const u8 *)cb, n_strlen(cb));
    put_be32(hbuf, (u32)n_strlen(sb)); sha256_update(&hs, hbuf, 4); sha256_update(&hs, (const u8 *)sb, n_strlen(sb));
    put_be32(hbuf, (u32)s_cli.kex_ic_len); sha256_update(&hs, hbuf, 4); sha256_update(&hs, s_cli.kex_ic, s_cli.kex_ic_len);
    put_be32(hbuf, (u32)s_srv.kex_is_len); sha256_update(&hs, hbuf, 4); sha256_update(&hs, s_srv.kex_is, s_srv.kex_is_len);
    put_be32(hbuf, (u32)hbw.len); sha256_update(&hs, hbuf, 4); sha256_update(&hs, hk_blob, hbw.len);
    put_be32(hbuf, 32); sha256_update(&hs, hbuf, 4); sha256_update(&hs, c_pk, 32);
    put_be32(hbuf, 32); sha256_update(&hs, hbuf, 4); sha256_update(&hs, s_pk, 32);
    sha256_update(&hs, k_mp, kmw.len);
    u8 hash_h[32]; sha256_final(&hs, hash_h);

    u8 raw_sig[64], sig_wire[96];
    ed25519_sign(cfg->host_seed, cfg->host_pub, hash_h, 32, raw_sig);
    if (cfg->corrupt_sig) raw_sig[0] ^= 0x40;
    WBuf sgw; wb_init(&sgw, sig_wire, sizeof(sig_wire));
    wb_cstr(&sgw, "ssh-ed25519"); wb_str(&sgw, raw_sig, 64);

    resp->hostkey_len = (u32)hbw.len;
    n_memcpy(resp->hostkey_blob, hk_blob, hbw.len);
    ssh_hostkey_fingerprint(hk_blob, hbw.len, resp->hostkey_fp);

    if (!ssh_verify_hostkey_sig(hk_blob, hbw.len, sig_wire, sgw.len, hash_h, resp->hostkey_type)) {
        ssh_set_err(resp, OLIVE_SSH_ERR_KEX, "Host key signature verification failed");
        return false;
    }
    if (req->has_pinned_hostkey) {
        if (req->pinned_hostkey_len != hbw.len || n_memcmp(req->pinned_hostkey, hk_blob, hbw.len) != 0) {
            ssh_set_err(resp, OLIVE_SSH_ERR_HOSTKEY_MISMATCH, "REMOTE HOST IDENTIFICATION HAS CHANGED");
            return false;
        }
    } else if (req->strict_host_key) {
        ssh_set_err(resp, OLIVE_SSH_ERR_HOSTKEY_UNKNOWN, "Unknown host key");
        return false;
    }

    /* Derive matching keys on client and server */
    n_memcpy(s_cli.session_id, hash_h, 32);
    n_memcpy(s_srv.session_id, hash_h, 32);
    SshSession *both[2] = { &s_cli, &s_srv };
    for (int bi = 0; bi < 2; bi++) {
        SshSession *ss_p = both[bi];
        if (cid == SSH_CIPHER_CHACHA20) {
            ssh_derive_key(k_mp, kmw.len, hash_h, 'C', hash_h, ss_p->enc_k_c2s, 64);
            ssh_derive_key(k_mp, kmw.len, hash_h, 'D', hash_h, ss_p->enc_k_s2c, 64);
        } else if (cid == SSH_CIPHER_AES128GCM) {
            ssh_derive_key(k_mp, kmw.len, hash_h, 'A', hash_h, ss_p->iv_c2s, 12);
            ssh_derive_key(k_mp, kmw.len, hash_h, 'B', hash_h, ss_p->iv_s2c, 12);
            ssh_derive_key(k_mp, kmw.len, hash_h, 'C', hash_h, ss_p->enc_k_c2s, 16);
            ssh_derive_key(k_mp, kmw.len, hash_h, 'D', hash_h, ss_p->enc_k_s2c, 16);
        } else {
            ssh_derive_key(k_mp, kmw.len, hash_h, 'A', hash_h, ss_p->iv_c2s, 16);
            ssh_derive_key(k_mp, kmw.len, hash_h, 'B', hash_h, ss_p->iv_s2c, 16);
            ssh_derive_key(k_mp, kmw.len, hash_h, 'C', hash_h, ss_p->enc_k_c2s, 16);
            ssh_derive_key(k_mp, kmw.len, hash_h, 'D', hash_h, ss_p->enc_k_s2c, 16);
            ssh_derive_key(k_mp, kmw.len, hash_h, 'E', hash_h, ss_p->mac_k_c2s, 32);
            ssh_derive_key(k_mp, kmw.len, hash_h, 'F', hash_h, ss_p->mac_k_s2c, 32);
        }
        ss_p->encrypted = true;
    }

    /* Reset pipes for encrypted UserAuth + Channel Data roundtrip */
    lp_init(&s_c2s); lp_init(&s_s2c);

    bool auth_ok = false;
    u8 msg[512];
    const u8 *pl = NULL; usize plen = 0;

    if (req->auth_mode == OLIVE_SSH_AUTH_PUBKEY && req->has_privkey) {
        u8 upub[32], ublob[64];
        ed25519_pubkey(req->privkey_seed, upub);
        WBuf pb; wb_init(&pb, ublob, sizeof(ublob));
        wb_cstr(&pb, "ssh-ed25519"); wb_str(&pb, upub, 32);
        u8 ts[256]; WBuf tw; wb_init(&tw, ts, sizeof(ts));
        wb_str(&tw, hash_h, 32); wb_u8(&tw, SSH_MSG_USERAUTH_REQUEST);
        wb_cstr(&tw, req->user); wb_cstr(&tw, "ssh-connection");
        wb_cstr(&tw, "publickey"); wb_bool(&tw, true);
        wb_cstr(&tw, "ssh-ed25519"); wb_str(&tw, ublob, pb.len);
        u8 usig[64]; ed25519_sign(req->privkey_seed, upub, ts, tw.len, usig);
        u8 usig_w[96]; WBuf usw; wb_init(&usw, usig_w, sizeof(usig_w));
        wb_cstr(&usw, "ssh-ed25519"); wb_str(&usw, usig, 64);

        WBuf mw; wb_init(&mw, msg, sizeof(msg));
        wb_u8(&mw, SSH_MSG_USERAUTH_REQUEST); wb_cstr(&mw, req->user);
        wb_cstr(&mw, "ssh-connection"); wb_cstr(&mw, "publickey"); wb_bool(&mw, true);
        wb_cstr(&mw, "ssh-ed25519"); wb_str(&mw, ublob, pb.len); wb_str(&mw, usig_w, usw.len);
        if (!ssh_send_pkt_role(&s_cli, msg, mw.len, true)) return false;
        if (ssh_recv_pkt_role(&s_srv, &pl, &plen, false, 100) <= 0 || pl[0] != SSH_MSG_USERAUTH_REQUEST) return false;
        auth_ok = cfg->has_auth_pubkey &&
                  n_memcmp(upub, cfg->auth_pubkey, 32) == 0 &&
                  ed25519_verify(cfg->auth_pubkey, ts, tw.len, usig);
    } else if (req->auth_mode == OLIVE_SSH_AUTH_PASSWORD) {
        WBuf mw; wb_init(&mw, msg, sizeof(msg));
        wb_u8(&mw, SSH_MSG_USERAUTH_REQUEST); wb_cstr(&mw, req->user);
        wb_cstr(&mw, "ssh-connection"); wb_cstr(&mw, "password"); wb_bool(&mw, false);
        wb_cstr(&mw, req->password);
        if (!ssh_send_pkt_role(&s_cli, msg, mw.len, true)) return false;
        if (ssh_recv_pkt_role(&s_srv, &pl, &plen, false, 100) <= 0 || pl[0] != SSH_MSG_USERAUTH_REQUEST) return false;
        auth_ok = (n_strcmp(req->user, cfg->expected_user) == 0 &&
                   n_strcmp(req->password, cfg->expected_pass) == 0);
    }

    if (!auth_ok) {
        ssh_set_err(resp, OLIVE_SSH_ERR_AUTH, "Authentication failed");
        return false;
    }

    /* Send encrypted CHANNEL_DATA + exit-status + EOF + CLOSE from server -> client poll */
    s_cli.channel_open = true; s_cli.local_win = SSH_INIT_WIN; s_cli.remote_max_pkt = 2048;
    s_srv.channel_open = true; s_srv.local_win = SSH_INIT_WIN; s_srv.remote_max_pkt = 2048;

    WBuf dw; wb_init(&dw, msg, sizeof(msg));
    wb_u8(&dw, SSH_MSG_CHANNEL_DATA); wb_u32(&dw, 0);
    wb_cstr(&dw, cfg->exec_output);
    if (!ssh_send_pkt_role(&s_srv, msg, dw.len, false)) return false;

    wb_init(&dw, msg, sizeof(msg));
    wb_u8(&dw, SSH_MSG_CHANNEL_REQUEST); wb_u32(&dw, 0);
    wb_cstr(&dw, "exit-status"); wb_bool(&dw, false); wb_u32(&dw, 0);
    if (!ssh_send_pkt_role(&s_srv, msg, dw.len, false)) return false;

    u8 eofm[5]; WBuf ew; wb_init(&ew, eofm, sizeof(eofm));
    wb_u8(&ew, SSH_MSG_CHANNEL_EOF); wb_u32(&ew, 0);
    (void)ssh_send_pkt_role(&s_srv, eofm, ew.len, false);

    eofm[0] = SSH_MSG_CHANNEL_CLOSE;
    (void)ssh_send_pkt_role(&s_srv, eofm, ew.len, false);

    static OliveSshIoMsg s_io;
    n_memset(&s_io, 0, sizeof(s_io));
    if (ssh_client_poll(&s_cli, &s_io, 100) != OLIVE_SSH_OK) return false;
    if (out_buf && out_cap > 0) {
        usize n = s_io.rx_len < out_cap - 1 ? s_io.rx_len : out_cap - 1;
        n_memcpy(out_buf, s_io.rx_data, n);
        out_buf[n] = 0;
    }
    if (out_exit) *out_exit = s_io.exit_status;
    resp->status = OLIVE_SSH_OK;
    return s_io.closed && s_io.has_exit_status && s_io.exit_status == 0;
}

bool ssh_selftest(void) {
    static const u8 hseed[32] = { 0x12,0x34,0x56,0x78,0x9a,0xbc,0xde,0xf0, 1,2,3,4,5,6,7,8, 9,10,11,12,13,14,15,16, 17,18,19,20,21,22,23,24 };
    static const u8 cseed[32] = { 0x9d,0x61,0xb1,0x9d,0xef,0xfd,0x5a,0x60, 0xba,0x84,0x4a,0xf4,0x92,0xec,0x2c,0xc4, 0x44,0x49,0xc5,0x69,0x7b,0x32,0x69,0x19, 0x70,0x3b,0xac,0x03,0x1c,0xae,0x7f,0x60 };
    static const char *const ciphers[3] = {
        "chacha20-poly1305@openssh.com",
        "aes128-gcm@openssh.com",
        "aes128-ctr",
    };

    static SshLoopServerCfg cfg;
    static OliveSshOpenReq req;
    static OliveSshOpenResp resp;
    n_memset(&cfg, 0, sizeof(cfg));
    n_memset(&req, 0, sizeof(req));
    n_memcpy(cfg.host_seed, hseed, 32);
    ed25519_pubkey(cfg.host_seed, cfg.host_pub);
    ed25519_pubkey(cseed, cfg.auth_pubkey);
    cfg.has_auth_pubkey = true;
    n_strcpy_lim(cfg.expected_user, "olive", sizeof(cfg.expected_user));
    n_strcpy_lim(cfg.expected_pass, "secret", sizeof(cfg.expected_pass));
    n_strcpy_lim(cfg.exec_output, "olive-ssh-ok\n", sizeof(cfg.exec_output));

    n_strcpy_lim(req.host, "127.0.0.1", sizeof(req.host));
    req.port = 22;
    n_strcpy_lim(req.user, "olive", sizeof(req.user));
    n_strcpy_lim(req.exec_cmd, "echo olive-ssh-ok", sizeof(req.exec_cmd));

    char out[64]; i32 ec = -1;
    for (int i = 0; i < 3; i++) {
        cfg.forced_cipher = ciphers[i];
        cfg.corrupt_sig = false;
        req.auth_mode = (i == 0) ? OLIVE_SSH_AUTH_PUBKEY : OLIVE_SSH_AUTH_PASSWORD;
        req.has_privkey = (i == 0) ? 1 : 0;
        if (i == 0) n_memcpy(req.privkey_seed, cseed, 32);
        n_strcpy_lim(req.password, "secret", sizeof(req.password));
        out[0] = 0; ec = -1;
        if (!ssh_loopback_test_one(&cfg, &req, &resp, out, sizeof(out), &ec)) return false;
        if (ec != 0 || n_strcmp(out, "olive-ssh-ok\n") != 0) return false;
    }

    /* Negative: corrupt host key signature MUST fail closed */
    cfg.forced_cipher = ciphers[0];
    cfg.corrupt_sig = true;
    if (ssh_loopback_test_one(&cfg, &req, &resp, out, sizeof(out), &ec)) return false;
    if (resp.status != OLIVE_SSH_ERR_KEX) return false;

    /* Negative: MITM pinned host key mismatch MUST fail closed */
    cfg.corrupt_sig = false;
    req.has_pinned_hostkey = 1;
    req.pinned_hostkey_len = 51;
    n_memset(req.pinned_hostkey, 0xAA, 51);
    if (ssh_loopback_test_one(&cfg, &req, &resp, out, sizeof(out), &ec)) return false;
    if (resp.status != OLIVE_SSH_ERR_HOSTKEY_MISMATCH) return false;

    return true;
}
