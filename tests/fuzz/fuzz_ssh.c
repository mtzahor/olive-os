#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <olive/types.h>
#include "netd.h"
#include "ssh.h"

/* Fuzz SSH-2.0 banner, KEXINIT, KEX_ECDH_REPLY, fingerprint, and base64 paths. */

bool net_dns_resolve(const char *host, u32 *out_ip) { (void)host; (void)out_ip; return false; }
bool tcp_connect(TcpConn *c, u32 dst_ip, u16 dst_port, u32 timeout_ms) { (void)c; (void)dst_ip; (void)dst_port; (void)timeout_ms; return false; }
i64  tcp_send(TcpConn *c, const u8 *data, usize len) { (void)c; (void)data; (void)len; return -1; }
i64  tcp_recv(TcpConn *c, u8 *out, usize max_len, u32 timeout_ms) { (void)c; (void)out; (void)max_len; (void)timeout_ms; return -1; }
void tcp_close(TcpConn *c) { (void)c; }
static u64 g_rng = 0xCAFEBABEDEADBEEFULL;
i64  sys_entropy(void *buf, usize len) {
    u8 *p = (u8 *)buf;
    for (usize i = 0; i < len; i++) {
        g_rng = g_rng * 6364136223846793005ULL + 1442695040888963407ULL;
        p[i] = (u8)(g_rng >> 33);
    }
    return (i64)len;
}

typedef struct {
    const uint8_t *data;
    size_t         len;
    size_t         pos;
} FuzzPipe;

static i64 fuzz_send(void *ctx, const u8 *d, usize n) {
    (void)ctx; (void)d;
    return (i64)n;
}

static i64 fuzz_recv(void *ctx, u8 *out, usize n, u32 tmo) {
    (void)tmo;
    FuzzPipe *fp = (FuzzPipe *)ctx;
    if (fp->pos >= fp->len) return 0;
    size_t take = fp->len - fp->pos;
    if (take > n) take = n;
    memcpy(out, fp->data + fp->pos, take);
    fp->pos += take;
    return (i64)take;
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    if (size == 0 || size > 4096) return 0;

    char fp_out[64];
    ssh_hostkey_fingerprint(data, size, fp_out);
    char b64_out[256];
    (void)ssh_b64_encode(data, size < 160 ? size : 160, b64_out, sizeof(b64_out));

    static SshSession s_sess;
    static OliveSshOpenReq s_req;
    static OliveSshOpenResp s_resp;
    memset(&s_req, 0, sizeof(s_req));
    strcpy(s_req.host, "fuzz.local");
    s_req.port = 22;
    strcpy(s_req.user, "olive");
    s_req.auth_mode = OLIVE_SSH_AUTH_PASSWORD;
    strcpy(s_req.password, "pw");
    strcpy(s_req.exec_cmd, "id");

    FuzzPipe fpipe = { .data = data, .len = size, .pos = 0 };
    SshTransport tr = { .ctx = &fpipe, .send_fn = fuzz_send, .recv_fn = fuzz_recv, .close_fn = NULL };
    (void)ssh_client_handshake(&s_sess, &tr, &s_req, &s_resp, NULL);
    ssh_client_close(&s_sess);
    return 0;
}
