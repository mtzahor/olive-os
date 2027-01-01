#include "netd.h"
#include "trust_store.h"
#include "../olive.h"

/* Static BSS record scratch buffers (keeps stack tiny) */
static u8 g_rec_raw[18432];
static u8 g_rec_pt[18432];
static u8 g_hs_buf[18432];
static u8 g_ch_buf[512];
static u8 g_tls_tx_buf[16448];

/* Returns: 1 = full read, 0 = clean EOF before any bytes, -1 = truncated EOF, -2 = timeout */
static int tcp_read_exact(TcpConn *tcp, u8 *out, usize len, u32 timeout_ms) {
    usize got = 0;
    u64 dl = sys_get_time_ns() + (u64)timeout_ms * 1000000ULL;
    while (got < len) {
        u64 now = sys_get_time_ns();
        if (now >= dl) return -2;
        u64 rem_ms = (dl - now + 999999ULL) / 1000000ULL;
        if (rem_ms > 1500ULL) rem_ms = 1500ULL;
        if (rem_ms == 0ULL) rem_ms = 1ULL;
        i64 n = tcp_recv(tcp, out + got, len - got, (u32)rem_ms);
        if (n > 0) got += (usize)n;
        else if (n == 0) return (got == 0) ? 0 : -1;
        else if (n == -2) continue;
        else return -1;
    }
    return 1;
}

/* Returns: 1 = ok, 0 = clean EOF before header, -1 = framing/truncated error, -2 = timeout */
static int tls_read_record(TcpConn *tcp, u8 out_hdr[5], u8 *out_type, u8 *out_payload, usize *out_len, usize cap, u32 timeout_ms) {
    u8 hdr[5];
    int rc = tcp_read_exact(tcp, hdr, 5, timeout_ms);
    if (rc != 1) return rc;
    if (out_hdr) n_memcpy(out_hdr, hdr, 5);
    *out_type = hdr[0];
    u16 rlen = be16(hdr + 3);
    if (rlen > cap) return -1;
    if (rlen > 0) {
        int prc = tcp_read_exact(tcp, out_payload, rlen, timeout_ms);
        if (prc != 1) return (prc == 0) ? -1 : prc;
    }
    *out_len = rlen;
    return 1;
}

static void tls_build_nonce(const u8 iv[12], u64 seq, u8 out[12]) {
    n_memcpy(out, iv, 12);
    for (int i = 0; i < 8; i++) {
        out[11 - i] ^= (u8)((seq >> (i * 8)) & 0xFFU);
    }
}

static bool tls_aead_encrypt(u16 cipher, const u8 *key, const u8 iv[12], u64 seq,
                             const u8 *aad, usize aad_len,
                             const u8 *pt, usize pt_len,
                             u8 *ct, u8 tag[16]) {
    u8 nonce[12];
    tls_build_nonce(iv, seq, nonce);
    if (cipher == 0x1301) return aes128_gcm_encrypt(key, nonce, aad, aad_len, pt, pt_len, ct, tag);
    if (cipher == 0x1303) return chacha20_poly1305_encrypt(key, nonce, aad, aad_len, pt, pt_len, ct, tag);
    return false;
}

static bool tls_aead_decrypt(u16 cipher, const u8 *key, const u8 iv[12], u64 seq,
                             const u8 *aad, usize aad_len,
                             const u8 *ct, usize ct_len,
                             const u8 tag[16], u8 *pt) {
    u8 nonce[12];
    tls_build_nonce(iv, seq, nonce);
    if (cipher == 0x1301) return aes128_gcm_decrypt(key, nonce, aad, aad_len, ct, ct_len, tag, pt);
    if (cipher == 0x1303) return chacha20_poly1305_decrypt(key, nonce, aad, aad_len, ct, ct_len, tag, pt);
    return false;
}

static bool tls_write_encrypted(TcpConn *tcp, u16 cipher, const u8 *key, const u8 iv[12], u64 *seq,
                                u8 inner_type, const u8 *data, usize len) {
    if (len > 16384) return false;
    usize pt_len = len + 1;
    if (len > 0) n_memcpy(g_rec_pt, data, len);
    g_rec_pt[len] = inner_type;

    u8 hdr[5] = { 23, 0x03, 0x03, (u8)((pt_len + 16) >> 8), (u8)((pt_len + 16) & 0xFF) };
    n_memcpy(g_tls_tx_buf, hdr, 5);
    if (!tls_aead_encrypt(cipher, key, iv, *seq, hdr, 5, g_rec_pt, pt_len,
                          g_tls_tx_buf + 5, g_tls_tx_buf + 5 + pt_len)) {
        return false;
    }
    (*seq)++;

    usize total_tx = 5 + pt_len + 16;
    if (tcp_send(tcp, g_tls_tx_buf, total_tx) != (i64)total_tx) return false;
    return true;
}

/* Returns: 1 = ok, -1 = decrypt/EOF/record error, -2 = timeout */
static int tls_read_encrypted(TcpConn *tcp, u16 cipher, const u8 *key, const u8 iv[12], u64 *seq,
                              u8 *out_inner_type, u8 *out_pt, usize *out_len, u32 timeout_ms) {
    u64 dl = sys_get_time_ns() + (u64)timeout_ms * 1000000ULL;
    int ccs_skipped = 0;
    for (;;) {
        u64 now = sys_get_time_ns();
        if (now >= dl) return -2;
        u64 rem_ms = (dl - now + 999999ULL) / 1000000ULL;
        if (rem_ms == 0) rem_ms = 1;
        u8 hdr[5] = {0};
        u8 rtype = 0;
        usize rlen = 0;
        int rc = tls_read_record(tcp, hdr, &rtype, g_rec_raw, &rlen, sizeof(g_rec_raw), (u32)rem_ms);
        if (rc == -2) return -2;
        if (rc != 1) return -1;
        if (rtype == 20) { /* middlebox compatibility ChangeCipherSpec */
            if (++ccs_skipped > 4) return -1;
            continue;
        }
        if (rtype != 23 || rlen < 17) return -1;

        usize ct_len = rlen - 16;
        if (!tls_aead_decrypt(cipher, key, iv, *seq, hdr, 5, g_rec_raw, ct_len, g_rec_raw + ct_len, out_pt)) {
            return -1;
        }
        (*seq)++;
        /* Strip zero padding and extract inner content type byte */
        while (ct_len > 0 && out_pt[ct_len - 1] == 0) ct_len--;
        if (ct_len == 0) return -1;
        *out_inner_type = out_pt[ct_len - 1];
        *out_len = ct_len - 1;
        return 1;
    }
}

/* Extract X.509 leaf certificate Subject Common Name via strict DER parser. */
void tls_extract_cert_cn(const u8 *cert_der, usize len, char *cn_out, usize cn_cap) {
    if (!cn_out || cn_cap == 0) return;
    cn_out[0] = 0;
    if (!cert_der || len < 9) return;
    const u8 *scan = cert_der;
    usize scan_len = len;
    if (len >= 8) {
        usize ctx_len = cert_der[0];
        if (ctx_len + 7 < len) {
            usize list_len = ((usize)cert_der[ctx_len + 1] << 16) |
                             ((usize)cert_der[ctx_len + 2] << 8) | cert_der[ctx_len + 3];
            usize leaf_off = ctx_len + 4;
            if (leaf_off + 3 <= len && list_len >= 3 && leaf_off + list_len <= len) {
                usize leaf_len = ((usize)cert_der[leaf_off] << 16) |
                                 ((usize)cert_der[leaf_off + 1] << 8) | cert_der[leaf_off + 2];
                if (leaf_len > 0 && leaf_off + 3 + leaf_len <= len) {
                    scan = cert_der + leaf_off + 3;
                    scan_len = leaf_len;
                }
            }
        }
    }
    static X509Cert s_cn_cert;
    if (x509_parse_cert(scan, scan_len, &s_cn_cert) && s_cn_cert.cn[0]) {
        n_strcpy_lim(cn_out, s_cn_cert.cn, cn_cap);
    }
}

bool tls_connect(TlsConn *tls, TcpConn *tcp, const char *sni_host, char *err_out, usize err_cap) {
    return tls_connect_ex(tls, tcp, sni_host,
                          tls_default_trust_anchors(),
                          tls_default_trust_anchor_count(),
                          sys_get_wall_time_sec(), err_out, err_cap);
}

bool tls_connect_ex(TlsConn *tls, TcpConn *tcp, const char *sni_host,
                    const TlsTrustAnchor *anchors, usize anchor_count,
                    u64 now_epoch, char *err_out, usize err_cap) {
    n_memset(tls, 0, sizeof(*tls));
    tls->tcp = tcp;
    if (!sni_host || !sni_host[0]) {
        n_strcpy_lim(err_out, "Missing hostname for TLS verification", err_cap);
        return false;
    }
    if (now_epoch < TLS_MIN_VALID_EPOCH) {
        n_strcpy_lim(err_out, "Missing or invalid wall-clock time for TLS", err_cap);
        return false;
    }

    /* 1. Generate ephemeral X25519 key pair & client random */
    u8 client_random[32], eph_sk[32], eph_pk[32];
    sys_entropy(client_random, 32);
    sys_entropy(eph_sk, 32);
    x25519_base(eph_pk, eph_sk);

    /* 2. Build ClientHello (RFC 8446) */
    usize p = 0;
    g_ch_buf[p++] = 1; /* Handshake: ClientHello */
    usize len_pos = p; p += 3;
    g_ch_buf[p++] = 0x03; g_ch_buf[p++] = 0x03; /* legacy_version = TLS 1.2 */
    n_memcpy(g_ch_buf + p, client_random, 32); p += 32;
    g_ch_buf[p++] = 0; /* legacy_session_id length = 0 */

    /* Cipher suites: AES-128-GCM-SHA256 (0x1301), ChaCha20-Poly1305-SHA256 (0x1303) */
    put_be16(g_ch_buf + p, 4); p += 2;
    put_be16(g_ch_buf + p, 0x1301); p += 2;
    put_be16(g_ch_buf + p, 0x1303); p += 2;

    /* Compression methods: null only */
    g_ch_buf[p++] = 1; g_ch_buf[p++] = 0;

    usize ext_len_pos = p; p += 2;

    /* SNI extension (skip if IPv4 literal per RFC 6066) */
    u32 tmp_ip = 0;
    if (sni_host && sni_host[0] && !net_parse_ipv4(sni_host, &tmp_ip)) {
        usize hl = n_strlen(sni_host);
        if (hl < 120) {
            put_be16(g_ch_buf + p, 0x0000); p += 2;
            put_be16(g_ch_buf + p, (u16)(hl + 5)); p += 2;
            put_be16(g_ch_buf + p, (u16)(hl + 3)); p += 2;
            g_ch_buf[p++] = 0; /* host_name */
            put_be16(g_ch_buf + p, (u16)hl); p += 2;
            n_memcpy(g_ch_buf + p, sni_host, hl); p += hl;
        }
    }
    /* supported_versions (0x002B): TLS 1.3 only (0x0304) */
    put_be16(g_ch_buf + p, 0x002B); p += 2;
    put_be16(g_ch_buf + p, 3); p += 2;
    g_ch_buf[p++] = 2;
    put_be16(g_ch_buf + p, 0x0304); p += 2;

    /* supported_groups (0x000A): x25519 (0x001D) */
    put_be16(g_ch_buf + p, 0x000A); p += 2;
    put_be16(g_ch_buf + p, 4); p += 2;
    put_be16(g_ch_buf + p, 2); p += 2;
    put_be16(g_ch_buf + p, 0x001D); p += 2;

    /* signature_algorithms (0x000D): strictly TLS 1.3 verified schemes */
    put_be16(g_ch_buf + p, 0x000D); p += 2;
    put_be16(g_ch_buf + p, 12); p += 2;
    put_be16(g_ch_buf + p, 10); p += 2;
    put_be16(g_ch_buf + p, 0x0807); p += 2; /* ed25519 */
    put_be16(g_ch_buf + p, 0x0403); p += 2; /* ecdsa_secp256r1_sha256 */
    put_be16(g_ch_buf + p, 0x0503); p += 2; /* ecdsa_secp384r1_sha384 */
    put_be16(g_ch_buf + p, 0x0804); p += 2; /* rsa_pss_rsae_sha256 */
    put_be16(g_ch_buf + p, 0x0805); p += 2; /* rsa_pss_rsae_sha384 */

    /* signature_algorithms_cert (0x0032): allow PKCS#1 v1.5 inside X.509 cert chains */
    put_be16(g_ch_buf + p, 0x0032); p += 2;
    put_be16(g_ch_buf + p, 18); p += 2;
    put_be16(g_ch_buf + p, 16); p += 2;
    put_be16(g_ch_buf + p, 0x0807); p += 2;
    put_be16(g_ch_buf + p, 0x0403); p += 2;
    put_be16(g_ch_buf + p, 0x0503); p += 2;
    put_be16(g_ch_buf + p, 0x0804); p += 2;
    put_be16(g_ch_buf + p, 0x0805); p += 2;
    put_be16(g_ch_buf + p, 0x0401); p += 2;
    put_be16(g_ch_buf + p, 0x0501); p += 2;
    put_be16(g_ch_buf + p, 0x0601); p += 2;

    /* key_share (0x0033): x25519 ephemeral pubkey */
    put_be16(g_ch_buf + p, 0x0033); p += 2;
    put_be16(g_ch_buf + p, 38); p += 2;
    put_be16(g_ch_buf + p, 36); p += 2;
    put_be16(g_ch_buf + p, 0x001D); p += 2;
    put_be16(g_ch_buf + p, 32); p += 2;
    n_memcpy(g_ch_buf + p, eph_pk, 32); p += 32;

    put_be16(g_ch_buf + ext_len_pos, (u16)(p - ext_len_pos - 2));
    usize hs_body = p - len_pos - 3;
    g_ch_buf[len_pos]     = (u8)(hs_body >> 16);
    g_ch_buf[len_pos + 1] = (u8)(hs_body >> 8);
    g_ch_buf[len_pos + 2] = (u8)(hs_body & 0xFF);

    Sha256Ctx transcript;
    sha256_init(&transcript);
    sha256_update(&transcript, g_ch_buf, p);

    g_tls_tx_buf[0] = 22;
    g_tls_tx_buf[1] = 0x03;
    g_tls_tx_buf[2] = 0x01;
    g_tls_tx_buf[3] = (u8)(p >> 8);
    g_tls_tx_buf[4] = (u8)(p & 0xFF);
    n_memcpy(g_tls_tx_buf + 5, g_ch_buf, p);
    if (tcp_send(tcp, g_tls_tx_buf, 5 + p) != (i64)(5 + p)) {
        n_strcpy_lim(err_out, "Failed to send ClientHello", err_cap);
        return false;
    }

    /* 3. Receive ServerHello (allow up to 2 middlebox CCS records within 5s) */
    u8 rtype = 0;
    usize rlen = 0;
    u64 sh_dl = sys_get_time_ns() + 5000000000ULL;
    int sh_ccs = 0;
    int sh_rc = -1;
    for (;;) {
        u64 now = sys_get_time_ns();
        if (now >= sh_dl) { sh_rc = -2; break; }
        u64 rem_ms = (sh_dl - now + 999999ULL) / 1000000ULL;
        if (rem_ms == 0) rem_ms = 1;
        sh_rc = tls_read_record(tcp, NULL, &rtype, g_rec_raw, &rlen, sizeof(g_rec_raw), (u32)rem_ms);
        if (sh_rc != 1) break;
        if (rtype == 20) {
            if (++sh_ccs > 2) {
                n_strcpy_lim(err_out, "Too many ChangeCipherSpec records", err_cap);
                return false;
            }
            continue;
        }
        break;
    }
    if (sh_rc != 1 || rtype != 22 || rlen < 42 || g_rec_raw[0] != 2) {
        n_strcpy_lim(err_out, "Invalid ServerHello", err_cap);
        return false;
    }
    static const u8 k_hrr_random[32] = {
        0xCF, 0x21, 0xAD, 0x74, 0xE5, 0x9A, 0x61, 0x11,
        0xBE, 0x1D, 0x8C, 0x02, 0x1E, 0x65, 0xB8, 0x91,
        0xC2, 0xA2, 0x11, 0x16, 0x7A, 0xBB, 0x8C, 0x5E,
        0x07, 0x9E, 0x09, 0xE2, 0xC8, 0xA8, 0x33, 0x9C
    };
    if (n_memcmp(g_rec_raw + 6, k_hrr_random, 32) == 0) {
        n_strcpy_lim(err_out, "Server requested HelloRetryRequest", err_cap);
        return false;
    }
    usize sh_ml = ((usize)g_rec_raw[1] << 16) | ((usize)g_rec_raw[2] << 8) | g_rec_raw[3];
    if (4 + sh_ml != rlen) {
        n_strcpy_lim(err_out, "Malformed ServerHello length", err_cap);
        return false;
    }
    sha256_update(&transcript, g_rec_raw, rlen);

    usize sp = 38; /* type(1)+len(3)+ver(2)+random(32) */
    if (sp >= rlen) { n_strcpy_lim(err_out, "Truncated ServerHello", err_cap); return false; }
    u8 sid_len = g_rec_raw[sp++];
    sp += sid_len;
    if (sp + 3 > rlen) { n_strcpy_lim(err_out, "Truncated ServerHello cipher", err_cap); return false; }
    u16 cipher = be16(g_rec_raw + sp); sp += 2;
    sp++; /* compression */
    if (cipher != 0x1301 && cipher != 0x1303) {
        n_strcpy_lim(err_out, "Unsupported TLS 1.3 cipher", err_cap);
        return false;
    }
    u8 srv_pk[32];
    bool got_share = false;
    bool got_v13 = false;
    if (sp + 2 <= rlen) {
        u16 elen = be16(g_rec_raw + sp); sp += 2;
        usize eend = sp + elen;
        if (eend > rlen) eend = rlen;
        while (sp + 4 <= eend) {
            u16 et = be16(g_rec_raw + sp);
            u16 el = be16(g_rec_raw + sp + 2);
            sp += 4;
            if (sp + el > eend) break;
            if (et == 0x002B && el == 2 && be16(g_rec_raw + sp) == 0x0304) got_v13 = true;
            if (et == 0x0033 && el == 36 && be16(g_rec_raw + sp) == 0x001D && be16(g_rec_raw + sp + 2) == 32) {
                n_memcpy(srv_pk, g_rec_raw + sp + 4, 32);
                got_share = true;
            }
            sp += el;
        }
    }
    if (!got_v13 || !got_share) {
        n_strcpy_lim(err_out, "Server did not negotiate TLS 1.3 + X25519", err_cap);
        return false;
    }

    /* 4. Derive TLS 1.3 handshake key schedule */
    u8 shared[32], zero32[32], empty_hash[32];
    u8 early_sec[32], derived[32], hs_sec[32], c_hs_sec[32], s_hs_sec[32];
    u8 ch_sh_hash[32];
    n_memset(zero32, 0, 32);
    sha256_oneshot(NULL, 0, empty_hash);
    x25519_scalarmult(shared, eph_sk, srv_pk);
    u8 ss_or = 0;
    for (int i = 0; i < 32; i++) ss_or |= shared[i];
    if (ss_or == 0) {
        n_strcpy_lim(err_out, "Invalid low-order X25519 peer key", err_cap);
        return false;
    }

    hkdf_extract(zero32, zero32, 32, early_sec);
    tls_derive_secret(early_sec, "derived", empty_hash, derived);
    hkdf_extract(derived, shared, 32, hs_sec);

    Sha256Ctx t_copy = transcript;
    sha256_final(&t_copy, ch_sh_hash);
    tls_derive_secret(hs_sec, "c hs traffic", ch_sh_hash, c_hs_sec);
    tls_derive_secret(hs_sec, "s hs traffic", ch_sh_hash, s_hs_sec);

    usize key_len = (cipher == 0x1301) ? 16 : 32;
    u8 c_hs_key[32], c_hs_iv[12], s_hs_key[32], s_hs_iv[12];
    n_memset(c_hs_key, 0, 32); n_memset(s_hs_key, 0, 32);
    hkdf_expand_label(c_hs_sec, "key", NULL, 0, c_hs_key, key_len);
    hkdf_expand_label(c_hs_sec, "iv",  NULL, 0, c_hs_iv, 12);
    hkdf_expand_label(s_hs_sec, "key", NULL, 0, s_hs_key, key_len);
    hkdf_expand_label(s_hs_sec, "iv",  NULL, 0, s_hs_iv, 12);

    u64 c_hs_seq = 0, s_hs_seq = 0;

    /* 5. Receive & strictly verify EncryptedExtensions -> Certificate -> CertificateVerify -> Finished */
    usize hs_len = 0;
    bool got_ee = false;
    bool got_cert_req = false;
    u8   cert_req_ctx[64];
    u8   cert_req_ctx_len = 0;
    bool got_cert = false;
    bool got_cv = false;
    bool got_srv_fin = false;
    u8 pre_fin_hash[32];
    u8 srv_fin_verify[32];
    static X509PubKey s_leaf_key;
    n_memset(&s_leaf_key, 0, sizeof(s_leaf_key));

    u64 hs_dl = sys_get_time_ns() + 8000000000ULL;
    int hs_records = 0;
    while (!got_srv_fin) {
        u64 now = sys_get_time_ns();
        if (now >= hs_dl || ++hs_records > 32) {
            n_strcpy_lim(err_out, "TLS handshake timed out", err_cap);
            return false;
        }
        u64 rem_ms = (hs_dl - now + 999999ULL) / 1000000ULL;
        if (rem_ms > 5000ULL) rem_ms = 5000ULL;
        if (rem_ms == 0ULL) rem_ms = 1ULL;
        u8 inner = 0;
        usize pt_len = 0;
        if (tls_read_encrypted(tcp, cipher, s_hs_key, s_hs_iv, &s_hs_seq, &inner, g_rec_pt, &pt_len, (u32)rem_ms) != 1) {
            n_strcpy_lim(err_out, "TLS handshake decrypt failed", err_cap);
            return false;
        }
        if (inner == 21) {
            n_strcpy_lim(err_out, "Server sent TLS alert", err_cap);
            return false;
        }
        if (inner != 22) continue;
        if (hs_len + pt_len > sizeof(g_hs_buf)) {
            n_strcpy_lim(err_out, "Handshake buffer overflow", err_cap);
            return false;
        }
        n_memcpy(g_hs_buf + hs_len, g_rec_pt, pt_len);
        hs_len += pt_len;

        usize off = 0;
        while (off + 4 <= hs_len) {
            u8 ht = g_hs_buf[off];
            usize ml = ((usize)g_hs_buf[off + 1] << 16) | ((usize)g_hs_buf[off + 2] << 8) | g_hs_buf[off + 3];
            if (off + 4 + ml > hs_len) break;
            const u8 *msg = g_hs_buf + off;
            if (ht == 8) { /* EncryptedExtensions */
                if (got_ee || got_cert || got_cv) {
                    u8 al[2] = { 2, 10 };
                    (void)tls_write_encrypted(tcp, cipher, c_hs_key, c_hs_iv, &c_hs_seq, 21, al, 2);
                    n_strcpy_lim(err_out, "Unexpected EncryptedExtensions", err_cap);
                    return false;
                }
                got_ee = true;
            } else if (ht == 11) { /* Certificate */
                if (!got_ee || got_cert) {
                    u8 al[2] = { 2, 10 };
                    (void)tls_write_encrypted(tcp, cipher, c_hs_key, c_hs_iv, &c_hs_seq, 21, al, 2);
                    n_strcpy_lim(err_out, "Unexpected Certificate message", err_cap);
                    return false;
                }
                if (!tls_verify_cert_chain(msg + 4, ml, sni_host, anchors, anchor_count,
                                           now_epoch, &s_leaf_key,
                                           tls->cert_cn, sizeof(tls->cert_cn),
                                           err_out, err_cap)) {
                    u8 al[2] = { 2, 42 }; /* fatal bad_certificate */
                    (void)tls_write_encrypted(tcp, cipher, c_hs_key, c_hs_iv, &c_hs_seq, 21, al, 2);
                    return false;
                }
                got_cert = true;
            } else if (ht == 15) { /* CertificateVerify */
                if (!got_cert || got_cv) {
                    u8 al[2] = { 2, 10 };
                    (void)tls_write_encrypted(tcp, cipher, c_hs_key, c_hs_iv, &c_hs_seq, 21, al, 2);
                    n_strcpy_lim(err_out, "Unexpected CertificateVerify", err_cap);
                    return false;
                }
                Sha256Ctx pre_cv = transcript;
                u8 pre_cv_hash[32];
                sha256_final(&pre_cv, pre_cv_hash);
                if (!tls_verify_cert_verify(msg + 4, ml, pre_cv_hash, &s_leaf_key, err_out, err_cap)) {
                    u8 al[2] = { 2, 51 }; /* fatal decrypt_error */
                    (void)tls_write_encrypted(tcp, cipher, c_hs_key, c_hs_iv, &c_hs_seq, 21, al, 2);
                    return false;
                }
                got_cv = true;
            } else if (ht == 20 && ml == 32) { /* Finished */
                if (!got_ee || !got_cert || !got_cv) {
                    u8 al[2] = { 2, 10 }; /* fatal unexpected_message */
                    (void)tls_write_encrypted(tcp, cipher, c_hs_key, c_hs_iv, &c_hs_seq, 21, al, 2);
                    n_strcpy_lim(err_out, "Incomplete TLS certificate handshake", err_cap);
                    return false;
                }
                Sha256Ctx pf = transcript;
                sha256_final(&pf, pre_fin_hash);
                n_memcpy(srv_fin_verify, msg + 4, 32);
                got_srv_fin = true;
            } else if (ht == 13) { /* CertificateRequest (RFC 8446: send empty Client Certificate) */
                if (!got_ee || got_cert) {
                    u8 al[2] = { 2, 10 };
                    (void)tls_write_encrypted(tcp, cipher, c_hs_key, c_hs_iv, &c_hs_seq, 21, al, 2);
                    n_strcpy_lim(err_out, "Unexpected CertificateRequest", err_cap);
                    return false;
                }
                got_cert_req = true;
                cert_req_ctx_len = 0;
                if (ml >= 1) {
                    u8 cl = msg[4];
                    if (1U + cl <= ml && cl <= sizeof(cert_req_ctx)) {
                        cert_req_ctx_len = cl;
                        if (cl > 0) n_memcpy(cert_req_ctx, msg + 5, cl);
                    }
                }
            } else {
                u8 al[2] = { 2, 10 };
                (void)tls_write_encrypted(tcp, cipher, c_hs_key, c_hs_iv, &c_hs_seq, 21, al, 2);
                n_strcpy_lim(err_out, "Unexpected TLS handshake message", err_cap);
                return false;
            }
            sha256_update(&transcript, msg, 4 + ml);
            off += 4 + ml;
            if (got_srv_fin) break;
        }
        if (off > 0) {
            hs_len -= off;
            if (hs_len > 0) n_memcpy(g_hs_buf, g_hs_buf + off, hs_len);
        }
    }

    /* Verify server Finished HMAC */
    u8 s_fin_key[32], exp_s_fin[32];
    hkdf_expand_label(s_hs_sec, "finished", NULL, 0, s_fin_key, 32);
    hmac_sha256(s_fin_key, 32, pre_fin_hash, 32, exp_s_fin);
    if (n_memcmp(exp_s_fin, srv_fin_verify, 32) != 0) {
        n_strcpy_lim(err_out, "Server Finished MAC mismatch", err_cap);
        return false;
    }

    /* 6. Derive application traffic keys from transcript through server Finished */
    u8 sf_hash[32], master_sec[32], c_ap_sec[32], s_ap_sec[32];
    Sha256Ctx sf = transcript;
    sha256_final(&sf, sf_hash);

    tls_derive_secret(hs_sec, "derived", empty_hash, derived);
    hkdf_extract(derived, zero32, 32, master_sec);
    tls_derive_secret(master_sec, "c ap traffic", sf_hash, c_ap_sec);
    tls_derive_secret(master_sec, "s ap traffic", sf_hash, s_ap_sec);

    hkdf_expand_label(c_ap_sec, "key", NULL, 0, tls->client_key, key_len);
    hkdf_expand_label(c_ap_sec, "iv",  NULL, 0, tls->client_iv, 12);
    hkdf_expand_label(s_ap_sec, "key", NULL, 0, tls->server_key, key_len);
    hkdf_expand_label(s_ap_sec, "iv",  NULL, 0, tls->server_iv, 12);

    /* 7. If server sent CertificateRequest, send empty Certificate (RFC 8446 §4.4.2) */
    if (got_cert_req) {
        u8 ccert[4 + 1 + 64 + 3];
        usize cbody = 1U + (usize)cert_req_ctx_len + 3U;
        ccert[0] = 11; /* Certificate */
        ccert[1] = (u8)(cbody >> 16);
        ccert[2] = (u8)(cbody >> 8);
        ccert[3] = (u8)(cbody & 0xFFU);
        ccert[4] = cert_req_ctx_len;
        if (cert_req_ctx_len > 0) n_memcpy(ccert + 5, cert_req_ctx, cert_req_ctx_len);
        usize zp = 5U + (usize)cert_req_ctx_len;
        ccert[zp] = 0; ccert[zp + 1] = 0; ccert[zp + 2] = 0; /* empty certificate_list */
        usize clen = 4U + cbody;
        if (!tls_write_encrypted(tcp, cipher, c_hs_key, c_hs_iv, &c_hs_seq, 22, ccert, clen)) {
            n_strcpy_lim(err_out, "Failed to send empty client Certificate", err_cap);
            return false;
        }
        sha256_update(&transcript, ccert, clen);
    }

    /* 8. Send client Finished encrypted under client handshake key */
    u8 c_fin_hash[32];
    Sha256Ctx cf_ctx = transcript;
    sha256_final(&cf_ctx, c_fin_hash);
    u8 c_fin_key[32], c_fin_msg[36];
    hkdf_expand_label(c_hs_sec, "finished", NULL, 0, c_fin_key, 32);
    c_fin_msg[0] = 20; c_fin_msg[1] = 0; c_fin_msg[2] = 0; c_fin_msg[3] = 32;
    hmac_sha256(c_fin_key, 32, c_fin_hash, 32, c_fin_msg + 4);
    if (!tls_write_encrypted(tcp, cipher, c_hs_key, c_hs_iv, &c_hs_seq, 22, c_fin_msg, 36)) {
        n_strcpy_lim(err_out, "Failed to send client Finished", err_cap);
        return false;
    }

    tls->cipher = cipher;
    tls->open = true;
    return true;
}

i64 tls_send(TlsConn *tls, const u8 *data, usize len) {
    if (!tls->open) return -1;
    usize sent = 0;
    while (sent < len) {
        usize chunk = len - sent;
        if (chunk > 8192) chunk = 8192;
        if (!tls_write_encrypted(tls->tcp, tls->cipher, tls->client_key, tls->client_iv,
                                 &tls->client_seq, 23, data + sent, chunk)) {
            return -1;
        }
        sent += chunk;
    }
    return (i64)sent;
}

/* Returns: >0 bytes, 0 ONLY on clean close_notify, -1 on alert/AEAD/EOF error, -2 on timeout */
i64 tls_recv(TlsConn *tls, u8 *out, usize max_len, u32 timeout_ms) {
    if (!tls->open) return 0;
    u64 dl = sys_get_time_ns() + (u64)timeout_ms * 1000000ULL;
    int skipped = 0;
    while (tls->dec_pos >= tls->dec_len) {
        u64 now = sys_get_time_ns();
        if (now >= dl) return -2;
        u64 rem_ms = (dl - now + 999999ULL) / 1000000ULL;
        if (rem_ms == 0ULL) rem_ms = 1ULL;
        u8 inner = 0;
        usize pt_len = 0;
        int rc = tls_read_encrypted(tls->tcp, tls->cipher, tls->server_key, tls->server_iv,
                                    &tls->server_seq, &inner, tls->dec_buf, &pt_len, (u32)rem_ms);
        if (rc == -2) return -2;
        if (rc != 1) {
            tls->open = false;
            return -1;
        }
        if (inner == 22) { /* ignore NewSessionTicket, bounded */
            if (++skipped >= 16) return -1;
            continue;
        }
        if (inner == 21) {
            tls->open = false;
            if (pt_len >= 2 && tls->dec_buf[1] == 0) return 0; /* clean close_notify */
            return -1; /* fatal or unexpected TLS alert */
        }
        if (inner == 23) {
            if (pt_len == 0) {
                if (++skipped >= 16) return -1;
                continue;
            }
            tls->dec_pos = 0;
            tls->dec_len = pt_len;
        } else {
            if (++skipped >= 16) return -1;
        }
    }
    usize avail = tls->dec_len - tls->dec_pos;
    usize take = avail < max_len ? avail : max_len;
    n_memcpy(out, tls->dec_buf + tls->dec_pos, take);
    tls->dec_pos += take;
    return (i64)take;
}

void tls_close(TlsConn *tls) {
    if (tls->open) {
        u8 alert[2] = { 1, 0 }; /* warning, close_notify */
        (void)tls_write_encrypted(tls->tcp, tls->cipher, tls->client_key, tls->client_iv,
                                  &tls->client_seq, 21, alert, 2);
        tls->open = false;
    }
}
