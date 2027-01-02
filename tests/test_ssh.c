#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <olive/types.h>
#include "netd.h"
#include "ssh.h"

/* Host ASan/UBSan test suite for Olive OS SSH-2.0 crypto & protocol client. */

/* Minimal stubs for net_stack symbols referenced by ssh_mgr_* (never called in loopback tests) */
bool net_dns_resolve(const char *host, u32 *out_ip) { (void)host; (void)out_ip; return false; }
bool tcp_connect(TcpConn *c, u32 dst_ip, u16 dst_port, u32 timeout_ms) { (void)c; (void)dst_ip; (void)dst_port; (void)timeout_ms; return false; }
i64  tcp_send(TcpConn *c, const u8 *data, usize len) { (void)c; (void)data; (void)len; return -1; }
i64  tcp_recv(TcpConn *c, u8 *out, usize max_len, u32 timeout_ms) { (void)c; (void)out; (void)max_len; (void)timeout_ms; return -1; }
void tcp_close(TcpConn *c) { (void)c; }
static u64 g_rng = 0x123456789ABCDEF0ULL;
i64  sys_entropy(void *buf, usize len) {
    u8 *p = (u8 *)buf;
    for (usize i = 0; i < len; i++) {
        g_rng = g_rng * 6364136223846793005ULL + 1442695040888963407ULL;
        p[i] = (u8)(g_rng >> 33);
    }
    return (i64)len;
}

int main(void) {
    /* 1. Full netd crypto self-tests (incl. RFC 8032 Ed25519 sign/verify, SSH ChaCha20, AES-128-CTR) */
    assert(crypto_selftest());
    printf("[SSH-TEST] Crypto self-tests (incl. Ed25519 sign & OpenSSH ChaCha20): PASS\n");

    /* 2. Startup SSH-2.0 loopback self-test (all 3 ciphers, pubkey + password, negative sig & MITM) */
    assert(ssh_selftest());
    printf("[SSH-TEST] SSH-2.0 loopback self-test: PASS\n");

    /* 3. Keygen deterministic output & SHA256 fingerprint format */
    static const u8 seed[32] = {
        0x9d,0x61,0xb1,0x9d,0xef,0xfd,0x5a,0x60,0xba,0x84,0x4a,0xf4,0x92,0xec,0x2c,0xc4,
        0x44,0x49,0xc5,0x69,0x7b,0x32,0x69,0x19,0x70,0x3b,0xac,0x03,0x1c,0xae,0x7f,0x60,
    };
    OliveSshKeygenResp kg;
    ssh_keygen_ed25519(&kg, seed);
    assert(kg.status == OLIVE_SSH_OK);
    assert(strncmp(kg.openssh_pub, "ssh-ed25519 ", 12) == 0);
    assert(strncmp(kg.fingerprint, "SHA256:", 7) == 0);
    assert(strchr(kg.fingerprint, '=') == NULL); /* unpadded base64 per OpenSSH */

    /* 4. Extra negative cases: wrong password & strict unknown host key */
    static SshLoopServerCfg cfg;
    static OliveSshOpenReq req;
    static OliveSshOpenResp resp;
    memset(&cfg, 0, sizeof(cfg));
    memset(&req, 0, sizeof(req));
    memset(cfg.host_seed, 0x33, 32);
    ed25519_pubkey(cfg.host_seed, cfg.host_pub);
    strcpy(cfg.expected_user, "olive");
    strcpy(cfg.expected_pass, "correct-horse");
    strcpy(cfg.exec_output, "ok\n");
    cfg.forced_cipher = "aes128-gcm@openssh.com";

    strcpy(req.host, "10.0.2.2");
    req.port = 22;
    strcpy(req.user, "olive");
    strcpy(req.password, "wrong-password");
    req.auth_mode = OLIVE_SSH_AUTH_PASSWORD;
    strcpy(req.exec_cmd, "echo ok");

    char out[64];
    i32 ec = -1;
    assert(!ssh_loopback_test_one(&cfg, &req, &resp, out, sizeof(out), &ec));
    assert(resp.status == OLIVE_SSH_ERR_AUTH);

    strcpy(req.password, "correct-horse");
    req.strict_host_key = 1;
    assert(!ssh_loopback_test_one(&cfg, &req, &resp, out, sizeof(out), &ec));
    assert(resp.status == OLIVE_SSH_ERR_HOSTKEY_UNKNOWN);
    assert(strncmp(resp.hostkey_fp, "SHA256:", 7) == 0);
    assert(resp.hostkey_len > 0);

    /* Pin accepted host key and verify reconnect succeeds */
    req.has_pinned_hostkey = 1;
    req.pinned_hostkey_len = resp.hostkey_len;
    memcpy(req.pinned_hostkey, resp.hostkey_blob, resp.hostkey_len);
    assert(ssh_loopback_test_one(&cfg, &req, &resp, out, sizeof(out), &ec));
    assert(ec == 0 && strcmp(out, "ok\n") == 0);

    printf("[SSH-TEST] All SSH-2.0 protocol, cipher, auth & security tests PASSED\n");
    return 0;
}
