#pragma once

#include <olive/types.h>
#include <olive/net.h>

/* ---- Utility helpers ---- */
void  n_memset(void *dst, int v, usize n);
void  n_memcpy(void *dst, const void *src, usize n);
int   n_memcmp(const void *a, const void *b, usize n);
void  n_strcpy_lim(char *dst, const char *src, usize cap);
usize n_strlen(const char *s);
int   n_strcmp(const char *a, const char *b);
int   n_strcasecmp_n(const char *a, const char *b, usize n);

static inline u16 be16(const u8 *p) { return (u16)(((u16)p[0] << 8) | p[1]); }
static inline u32 be32(const u8 *p) {
    return ((u32)p[0] << 24) | ((u32)p[1] << 16) | ((u32)p[2] << 8) | p[3];
}
static inline void put_be16(u8 *p, u16 v) { p[0] = (u8)(v >> 8); p[1] = (u8)v; }
static inline void put_be32(u8 *p, u32 v) {
    p[0] = (u8)(v >> 24); p[1] = (u8)(v >> 16); p[2] = (u8)(v >> 8); p[3] = (u8)v;
}
static inline u32 le32(const u8 *p) {
    return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24);
}
static inline void put_le32(u8 *p, u32 v) {
    p[0] = (u8)v; p[1] = (u8)(v >> 8); p[2] = (u8)(v >> 16); p[3] = (u8)(v >> 24);
}
static inline void put_le64(u8 *p, u64 v) {
    for (int i = 0; i < 8; i++) p[i] = (u8)(v >> (i * 8));
}

/* ---- Crypto (SHA-256/384/512, HMAC, HKDF, X25519, AES-128-GCM, ChaCha20-Poly1305, RSA, ECDSA, Ed25519) ---- */
typedef struct {
    u32 h[8];
    u64 bits;
    u8  buf[64];
    u32 buf_len;
} Sha256Ctx;

typedef struct {
    u64 h[8];
    u64 bits_lo;
    u64 bits_hi;
    u8  buf[128];
    u32 buf_len;
} Sha512Ctx;

#define HASH_ID_SHA256 1U
#define HASH_ID_SHA384 2U
#define HASH_ID_SHA512 3U

void sha256_init(Sha256Ctx *ctx);
void sha256_update(Sha256Ctx *ctx, const u8 *data, usize len);
void sha256_final(Sha256Ctx *ctx, u8 out[32]);
void sha256_oneshot(const u8 *data, usize len, u8 out[32]);

void sha512_init(Sha512Ctx *ctx);
void sha512_update(Sha512Ctx *ctx, const u8 *data, usize len);
void sha512_final(Sha512Ctx *ctx, u8 out[64]);
void sha512_oneshot(const u8 *data, usize len, u8 out[64]);

void sha384_init(Sha512Ctx *ctx);
void sha384_update(Sha512Ctx *ctx, const u8 *data, usize len);
void sha384_final(Sha512Ctx *ctx, u8 out[48]);
void sha384_oneshot(const u8 *data, usize len, u8 out[48]);

void hmac_sha256(const u8 *key, usize key_len, const u8 *msg, usize msg_len, u8 out[32]);
void hkdf_extract(const u8 salt[32], const u8 *ikm, usize ikm_len, u8 prk[32]);
void hkdf_expand_label(const u8 secret[32], const char *label,
                       const u8 *ctx, usize ctx_len,
                       u8 *out, usize out_len);
void tls_derive_secret(const u8 secret[32], const char *label,
                       const u8 transcript_hash[32], u8 out[32]);

void x25519_scalarmult(u8 out[32], const u8 scalar[32], const u8 point[32]);
void x25519_base(u8 out[32], const u8 scalar[32]);

bool aes128_gcm_encrypt(const u8 key[16], const u8 nonce[12],
                        const u8 *aad, usize aad_len,
                        const u8 *pt, usize pt_len,
                        u8 *ct, u8 tag[16]);
bool aes128_gcm_decrypt(const u8 key[16], const u8 nonce[12],
                        const u8 *aad, usize aad_len,
                        const u8 *ct, usize ct_len,
                        const u8 tag[16], u8 *pt);

bool chacha20_poly1305_encrypt(const u8 key[32], const u8 nonce[12],
                               const u8 *aad, usize aad_len,
                               const u8 *pt, usize pt_len,
                               u8 *ct, u8 tag[16]);
bool chacha20_poly1305_decrypt(const u8 key[32], const u8 nonce[12],
                               const u8 *aad, usize aad_len,
                               const u8 *ct, usize ct_len,
                               const u8 tag[16], u8 *pt);

bool rsa_pkcs1_verify(const u8 *n, usize n_len, u64 e,
                      const u8 *sig, usize sig_len,
                      u32 hash_id, const u8 *digest, usize digest_len);
bool rsa_pss_verify(const u8 *n, usize n_len, u64 e,
                    const u8 *sig, usize sig_len,
                    u32 hash_id, const u8 *digest, usize digest_len,
                    bool strict_salt_len);
bool ecdsa_p256_verify(const u8 pub_xy[64], const u8 digest[32],
                       const u8 *der_sig, usize sig_len);
bool ecdsa_p384_verify(const u8 pub_xy[96], const u8 digest[48],
                       const u8 *der_sig, usize sig_len);
bool ed25519_verify(const u8 pub[32], const u8 *msg, usize msg_len,
                    const u8 sig[64]);
void ed25519_pubkey(const u8 seed[32], u8 pub[32]);
void ed25519_sign(const u8 seed[32], const u8 pub[32],
                  const u8 *msg, usize msg_len, u8 sig[64]);
void aes128_ctr_xor(const u8 key[16], u8 iv[16],
                    const u8 *in, usize len, u8 *out);
bool ssh_chacha20_poly1305_encrypt(const u8 k_main[32], const u8 k_hdr[32], u32 seqno,
                                   const u8 *plain_body, usize body_len,
                                   u8 *out_wire, usize *out_len);
bool ssh_chacha20_poly1305_decrypt_len(const u8 k_hdr[32], u32 seqno,
                                       const u8 enc_len[4], u32 *out_pkt_len);
bool ssh_chacha20_poly1305_decrypt_body(const u8 k_main[32], u32 seqno,
                                        const u8 enc_len[4], const u8 *enc_body,
                                        usize body_len, const u8 tag[16],
                                        u8 *plain_out);

bool crypto_selftest(void);

/* ---- Network Stack (Ethernet / ARP / IPv4 / ICMP / UDP / DHCP / DNS / TCP) ---- */
typedef struct {
    u32  ip;       /* network-order bytes stored as big-endian u32 */
    u32  mask;
    u32  gateway;
    u32  dns;
    u8   mac[6];
    bool dhcp_ok;
    bool has_nic;
    bool link_up;
    bool has_rtw89;
    u64  tx_pkts;
    u64  rx_pkts;
    u64  bytes_tx;
    u64  bytes_rx;
} NetState;

extern NetState g_net;

void net_stack_init(const OliveNetInfo *ni);
void net_stack_flush_caches(void);
bool net_dhcp_acquire(void);
void net_poll_once(u64 timeout_ms);
bool net_ping(u32 dst_ip, u32 *out_rtt_ms);
bool net_dns_resolve(const char *host, u32 *out_ip);
bool net_parse_ipv4(const char *s, u32 *out_ip);
void net_fmt_ipv4(u32 ip, char *buf, usize cap);

typedef struct {
    bool used;
    u32  seq;
    u16  len;
    u8   data[1500];
} TcpOooSeg;

typedef struct {
    bool open;
    bool peer_fin;
    bool rst;
    u32  local_ip;
    u32  remote_ip;
    u16  local_port;
    u16  remote_port;
    u32  snd_una;
    u32  snd_nxt;
    u32  rcv_nxt;
    u8   tx_unacked[8192];
    u32  tx_unacked_seq;
    u32  tx_unacked_len;
    u64  last_tx_ns;
    u8   ack_pending;
    u8   rx_buf[65536];
    u32  rx_head;
    u32  rx_tail;
    u32  rx_count;
    TcpOooSeg ooo[8];
} TcpConn;

bool tcp_connect(TcpConn *c, u32 dst_ip, u16 dst_port, u32 timeout_ms);
i64  tcp_send(TcpConn *c, const u8 *data, usize len);
i64  tcp_recv(TcpConn *c, u8 *out, usize max_len, u32 timeout_ms);
void tcp_close(TcpConn *c);

/* ---- X.509 v3 / TLS 1.3 Certificate Verification ---- */
#define X509_KEY_NONE    0U
#define X509_KEY_RSA     1U
#define X509_KEY_P256    2U
#define X509_KEY_P384    3U
#define X509_KEY_ED25519 4U

#define X509_SIG_NONE           0U
#define X509_SIG_RSA_PKCS1_256  1U
#define X509_SIG_RSA_PKCS1_384  2U
#define X509_SIG_RSA_PKCS1_512  3U
#define X509_SIG_ECDSA_256      4U
#define X509_SIG_ECDSA_384      5U
#define X509_SIG_ED25519        6U
#define X509_SIG_RSA_PSS_256    7U
#define X509_SIG_RSA_PSS_384    8U
#define X509_SIG_RSA_PSS_512    9U

#define X509_MAX_SAN_DNS 32
#define X509_MAX_SAN_IP  8

typedef struct {
    u8    type;          /* X509_KEY_* */
    u8    rsa_e_len;
    u64   rsa_e;
    u16   key_len;       /* RSA modulus bytes, 64 for P-256, 96 for P-384, 32 for Ed25519 */
    u8    key_data[512]; /* RSA modulus BE, or EC X||Y BE, or Ed25519 pub */
} X509PubKey;

typedef struct {
    const u8 *raw_der;
    usize     raw_len;
    const u8 *tbs_der;
    usize     tbs_len;
    const u8 *issuer_dn;
    usize     issuer_dn_len;
    const u8 *subject_dn;
    usize     subject_dn_len;
    char      cn[64];
    u64       not_before;
    u64       not_after;
    u8        sig_alg;
    const u8 *sig_bytes;
    usize     sig_len;
    X509PubKey pubkey;
    bool      is_v3;
    bool      has_bc;
    bool      is_ca;
    bool      has_pathlen;
    u32       pathlen;
    bool      has_ku;
    bool      ku_digital_sig;
    bool      ku_key_cert_sign;
    bool      has_eku;
    bool      eku_server_auth;
    u32       san_dns_count;
    const char *san_dns[X509_MAX_SAN_DNS];
    u16       san_dns_len[X509_MAX_SAN_DNS];
    u32       san_ip_count;
    u32       san_ip[X509_MAX_SAN_IP];
    const u8 *san_der;
    usize     san_der_len;
} X509Cert;

#define TLS_MIN_VALID_EPOCH 1704067200ULL /* 2024-01-01T00:00:00Z */

typedef struct {
    const char *name;
    const u8   *subject_dn;
    usize       subject_dn_len;
    const u8   *spki;
    usize       spki_len;
} TlsTrustAnchor;

bool x509_parse_cert(const u8 *der, usize len, X509Cert *out);
bool x509_parse_spki(const u8 *der, usize len, X509PubKey *out);
bool x509_verify_hostname(const X509Cert *leaf, const char *host);
bool x509_verify_cert_sig(const X509Cert *cert, const X509PubKey *issuer_key);
bool tls_verify_cert_chain(const u8 *cert_msg_body, usize body_len,
                           const char *host,
                           const TlsTrustAnchor *anchors, usize anchor_count,
                           u64 now_epoch,
                           X509PubKey *out_leaf_key,
                           char *cn_out, usize cn_cap,
                           char *err_out, usize err_cap);
bool tls_verify_cert_verify(const u8 *cv_body, usize cv_len,
                            const u8 transcript_hash[32],
                            const X509PubKey *leaf_key,
                            char *err_out, usize err_cap);

/* ---- TLS 1.3 Client ---- */
typedef struct {
    TcpConn *tcp;
    u16 cipher; /* 0x1301 or 0x1303 */
    u8  client_key[32];
    u8  client_iv[12];
    u8  server_key[32];
    u8  server_iv[12];
    u64 client_seq;
    u64 server_seq;
    u8  dec_buf[18432];
    usize dec_pos;
    usize dec_len;
    bool open;
    char cert_cn[64];
} TlsConn;

bool tls_connect(TlsConn *tls, TcpConn *tcp, const char *sni_host, char *err_out, usize err_cap);
bool tls_connect_ex(TlsConn *tls, TcpConn *tcp, const char *sni_host,
                    const TlsTrustAnchor *anchors, usize anchor_count,
                    u64 now_epoch, char *err_out, usize err_cap);
i64  tls_send(TlsConn *tls, const u8 *data, usize len);
i64  tls_recv(TlsConn *tls, u8 *out, usize max_len, u32 timeout_ms);
void tls_close(TlsConn *tls);
void tls_extract_cert_cn(const u8 *cert_der, usize len, char *cn_out, usize cn_cap);

/* ---- HTTP / HTTPS Client ---- */
bool  http_parse_url(const char *url, bool *is_https, char *host, usize hcap,
                     u16 *port, char *path, usize pcap);
bool  http_find_header_val(const char *hdrs, usize hlen, const char *name, char *out, usize cap);
usize http_collect_headers(const char *hdrs, usize hlen, const char *name, char *out, usize cap);
bool  http_chunked_is_complete(const u8 *src, usize len);
usize http_dechunk(const u8 *src, usize len, u8 *dst, usize cap);
i64   http_inflate(const u8 *src, usize src_len, u8 *dst, usize dst_cap);
i64   http_gunzip(const u8 *src, usize src_len, u8 *dst, usize dst_cap);
void  http_resolve_redirect_url(bool is_https, const char *host, u16 port, const char *cur_path,
                                const char *loc, char *out_url, usize out_cap);
void  http_fetch_url(const char *url, OliveHttpResp *resp);
