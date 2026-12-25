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

/* ---- Crypto (SHA-256, HMAC, HKDF, X25519, AES-128-GCM, ChaCha20-Poly1305) ---- */
typedef struct {
    u32 h[8];
    u64 bits;
    u8  buf[64];
    u32 buf_len;
} Sha256Ctx;

void sha256_init(Sha256Ctx *ctx);
void sha256_update(Sha256Ctx *ctx, const u8 *data, usize len);
void sha256_final(Sha256Ctx *ctx, u8 out[32]);
void sha256_oneshot(const u8 *data, usize len, u8 out[32]);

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
    u8   tx_unacked[2048];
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
i64  tls_send(TlsConn *tls, const u8 *data, usize len);
i64  tls_recv(TlsConn *tls, u8 *out, usize max_len, u32 timeout_ms);
void tls_close(TlsConn *tls);
void tls_extract_cert_cn(const u8 *cert_der, usize len, char *cn_out, usize cn_cap);

/* ---- HTTP / HTTPS Client ---- */
bool  http_parse_url(const char *url, bool *is_https, char *host, usize hcap,
                     u16 *port, char *path, usize pcap);
bool  http_find_header_val(const char *hdrs, usize hlen, const char *name, char *out, usize cap);
bool  http_chunked_is_complete(const u8 *src, usize len);
usize http_dechunk(const u8 *src, usize len, u8 *dst, usize cap);
void  http_fetch_url(const char *url, OliveHttpResp *resp);
