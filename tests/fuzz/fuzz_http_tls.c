#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <olive/types.h>
#include "netd.h"
#include "olive.h"

/* Minimal network/syscall stubs so http.c and tls13.c link unmodified */
u64  sys_get_time_ns(void) { return 0; }
u64  sys_get_wall_time_sec(void) { return 1798200000ULL; }
i64  sys_entropy(u8 *buf, usize len) { memset(buf, 0x42, len); return (i64)len; }
bool net_dns_resolve(const char *host, u32 *out_ip) { (void)host; (void)out_ip; return false; }
bool net_parse_ipv4(const char *s, u32 *out_ip) { (void)s; (void)out_ip; return false; }
bool tcp_connect(TcpConn *c, u32 ip, u16 port, u32 to) { (void)c; (void)ip; (void)port; (void)to; return false; }
i64  tcp_send(TcpConn *c, const u8 *d, usize l) { (void)c; (void)d; (void)l; return -1; }
i64  tcp_recv(TcpConn *c, u8 *o, usize m, u32 to) { (void)c; (void)o; (void)m; (void)to; return 0; }
void tcp_close(TcpConn *c) { (void)c; }

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    if (size == 0) return 0;

    /* 1. URL parser */
    char url[512];
    usize ulen = size < sizeof(url) - 1 ? size : sizeof(url) - 1;
    memcpy(url, data, ulen);
    url[ulen] = 0;
    bool is_https = false;
    char host[128], path[192];
    u16 port = 0;
    (void)http_parse_url(url, &is_https, host, sizeof(host), &port, path, sizeof(path));

    /* 2. Header scanner */
    char val[128];
    (void)http_find_header_val((const char *)data, size, "Content-Length", val, sizeof(val));
    (void)http_find_header_val((const char *)data, size, "Transfer-Encoding", val, sizeof(val));
    (void)http_find_header_val((const char *)data, size, "Location", val, sizeof(val));

    /* 3. Chunked transfer-encoding parser (completeness + dechunk) */
    (void)http_chunked_is_complete(data, size);
    u8 dst[4096];
    (void)http_dechunk(data, size, dst, sizeof(dst));
    (void)http_dechunk(data, size, dst, 0);

    /* 3b. RFC 1951 Inflate & RFC 1952 Gzip decompression */
    (void)http_inflate(data, size, dst, sizeof(dst));
    (void)http_gunzip(data, size, dst, sizeof(dst));
    (void)http_gunzip(data, size, dst, 0);

    /* 4. TLS X.509 CN extractor (including tiny/zero cap edge cases) */
    char cn[64];
    tls_extract_cert_cn(data, size, cn, sizeof(cn));
    tls_extract_cert_cn(data, size, cn, 1);
    tls_extract_cert_cn(data, size, cn, 0);

    /* 5. X.509 DER parser, hostname matcher, chain validator, and CertificateVerify */
    static X509Cert s_cert;
    if (x509_parse_cert(data, size, &s_cert)) {
        (void)x509_verify_hostname(&s_cert, "example.com");
        (void)x509_verify_hostname(&s_cert, "10.0.2.2");
    }
    char err[64];
    X509PubKey lk;
    TlsTrustAnchor dummy_anchor = { "fuzz", data, size > 16 ? 16 : size, data, size > 32 ? 32 : size };
    (void)tls_verify_cert_chain(data, size, "example.com", &dummy_anchor, 1, 1798200000ULL, &lk, cn, sizeof(cn), err, sizeof(err));
    u8 fake_hash[32];
    memset(fake_hash, 0x5A, sizeof(fake_hash));
    (void)tls_verify_cert_verify(data, size, fake_hash, &s_cert.pubkey, err, sizeof(err));
    return 0;
}
