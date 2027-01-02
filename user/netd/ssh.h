#pragma once

#include <olive/types.h>
#include <olive/net.h>
#include "netd.h"

/* Transport abstraction allowing ssh.c to run over real TcpConn in netd
 * as well as in-memory loopback pipes in host unit tests and fuzzers. */
typedef struct {
    void *ctx;
    i64 (*send_fn)(void *ctx, const u8 *data, usize len);
    i64 (*recv_fn)(void *ctx, u8 *out, usize max_len, u32 timeout_ms);
    void (*close_fn)(void *ctx);
} SshTransport;

#define SSH_CIPHER_NONE      0U
#define SSH_CIPHER_CHACHA20  1U
#define SSH_CIPHER_AES128GCM 2U
#define SSH_CIPHER_AES128CTR 3U

#define SSH_HOSTKEY_NONE     0U
#define SSH_HOSTKEY_ED25519  1U
#define SSH_HOSTKEY_RSA256   2U
#define SSH_HOSTKEY_RSA512   3U
#define SSH_HOSTKEY_ECDSA256 4U

#define SSH_MAX_PKT_SIZE     16384U

typedef struct {
    bool         used;
    bool         open;
    bool         encrypted;
    bool         channel_open;
    bool         eof;
    bool         closed;
    bool         has_exit_status;
    i32          exit_status;
    SshTransport tr;
    TcpConn      tcp;

    u8           cipher_id;      /* SSH_CIPHER_* */
    u8           hostkey_alg;    /* SSH_HOSTKEY_* */
    u32          seq_c2s;
    u32          seq_s2c;

    /* Negotiated keys */
    u8           enc_k_c2s[64];
    u8           enc_k_s2c[64];
    u8           iv_c2s[16];
    u8           iv_s2c[16];
    u8           mac_k_c2s[32];
    u8           mac_k_s2c[32];
    u8           session_id[32];

    /* Channel state */
    u32          local_chan;
    u32          remote_chan;
    u32          local_win;
    u32          remote_win;
    u32          remote_max_pkt;

    /* Scratch packet buffers (never on stack) */
    u8           tx_plain[SSH_MAX_PKT_SIZE];
    u8           tx_wire[SSH_MAX_PKT_SIZE + 128];
    u8           rx_plain[SSH_MAX_PKT_SIZE];
    u8           rx_wire[SSH_MAX_PKT_SIZE + 128];
    u8           kex_ic[1024];
    usize        kex_ic_len;
    u8           kex_is[1024];
    usize        kex_is_len;
    char         server_banner[96];
    char         client_banner[64];
} SshSession;

/* Low-level client API (used by tests & netd) */
i32  ssh_client_handshake(SshSession *s, const SshTransport *tr,
                          const OliveSshOpenReq *req, OliveSshOpenResp *resp,
                          const char *force_cipher);
i32  ssh_client_poll(SshSession *s, OliveSshIoMsg *io, u32 timeout_ms);
i32  ssh_client_send_data(SshSession *s, const u8 *data, usize len);
i32  ssh_client_send_resize(SshSession *s, u16 cols, u16 rows);
void ssh_client_close(SshSession *s);

/* Base64 & fingerprint helpers */
usize ssh_b64_encode(const u8 *in, usize len, char *out, usize cap);
void  ssh_hostkey_fingerprint(const u8 *blob, usize blob_len, char out[64]);

/* High-level netd session manager */
void ssh_keygen_ed25519(OliveSshKeygenResp *resp, const u8 *opt_seed);
i32  ssh_mgr_open(const OliveSshOpenReq *req, OliveSshOpenResp *resp);
i32  ssh_mgr_io(OliveSshIoMsg *io);
void ssh_mgr_close(u32 sid);
bool ssh_selftest(void);

/* Minimal RFC 4253/8731/4252/4254 loopback server helper (tests & selftest) */
typedef struct {
    u8   host_seed[32];
    u8   host_pub[32];
    u8   auth_pubkey[32];
    bool has_auth_pubkey;
    char expected_user[32];
    char expected_pass[64];
    bool corrupt_sig;
    bool use_kbd_interactive;
    const char *forced_cipher; /* NULL = allow client's first match */
    char exec_output[256];
    char last_exec_cmd[128];
    u16  last_cols;
    u16  last_rows;
} SshLoopServerCfg;

bool ssh_loopback_test_one(const SshLoopServerCfg *cfg,
                           const OliveSshOpenReq *req,
                           OliveSshOpenResp *resp,
                           char *out_buf, usize out_cap,
                           i32 *out_exit);
