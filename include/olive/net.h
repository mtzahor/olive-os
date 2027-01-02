#pragma once

#include <olive/types.h>

/* Well-known capability handle slot for the Ring 3 netd IPC channel */
#define INIT_CAP_NETD       4
#define OLIVE_NET_MAX_FRAME 1600
#define OLIVE_HTTP_VMO_SIZE (512 * 1024)

/* Hardware + probe info returned by SYS_NET_INFO */
typedef struct {
    u8   mac[6];
    u8   link_up;
    u8   has_nic;
    u8   has_rtw89;
    u8   pad[3];
    u16  nic_vid;
    u16  nic_pid;
    u16  rtw_vid;
    u16  rtw_pid;
    u8   rtw_bus;
    u8   rtw_dev;
    u8   rtw_func;
    u8   rtw_rev;
    u64  rtw_bar;
    u32  rtw_chip_reg;
    u32  reserved;
    u64  tx_packets;
    u64  rx_packets;
    char nic_name[32];
    char rtw_status[96];
} OliveNetInfo;

/* netd IPC channel message tags */
#define NET_OP_STATUS   1   /* req: optional VMO cap -> resp: data = OliveNetStatus */
#define NET_OP_PING     2   /* req: data = host/ip string -> resp: words/data = rtt_ms, ip */
#define NET_OP_DNS      3   /* req: data = hostname string -> resp: u32 ip (host order? network bytes) */
#define NET_OP_FETCH      4   /* req: caps[0]=shared VMO, data=URL chunked or inside VMO final_url */
#define NET_OP_DHCP       5   /* req: empty -> re-read SYS_NET_INFO and acquire DHCP lease */
#define NET_OP_SSH_OPEN   6   /* req: caps[0]=OLIVE_SSH_VMO_SIZE VMO (OliveSshOpenReq -> OliveSshOpenResp) */
#define NET_OP_SSH_IO     7   /* req: caps[0]=OLIVE_SSH_VMO_SIZE VMO (OliveSshIoMsg in/out) */
#define NET_OP_SSH_CLOSE  8   /* req: data = u32 session_id */
#define NET_OP_SSH_KEYGEN 9   /* req: caps[0]=OLIVE_SSH_VMO_SIZE VMO (-> OliveSshKeygenResp) */

#define OLIVE_SSH_VMO_SIZE      (16 * 1024)
#define OLIVE_SSH_MAX_SESSIONS  4

#define OLIVE_SSH_AUTH_NONE     0U
#define OLIVE_SSH_AUTH_PASSWORD 1U
#define OLIVE_SSH_AUTH_PUBKEY   2U

#define OLIVE_SSH_OK                    0
#define OLIVE_SSH_ERR_NET              -1
#define OLIVE_SSH_ERR_PROTO            -2
#define OLIVE_SSH_ERR_KEX              -3
#define OLIVE_SSH_ERR_HOSTKEY_UNKNOWN  -4
#define OLIVE_SSH_ERR_HOSTKEY_MISMATCH -5
#define OLIVE_SSH_ERR_AUTH             -6
#define OLIVE_SSH_ERR_CHANNEL          -7
#define OLIVE_SSH_ERR_FULL             -8

typedef struct {
    char host[128];
    u16  port;
    u8   auth_mode;          /* OLIVE_SSH_AUTH_* */
    u8   strict_host_key;    /* 1=fail on unknown key, 0=return HOSTKEY_UNKNOWN with fp/blob */
    u8   want_pty;
    u8   has_privkey;
    u8   has_pinned_hostkey;
    u8   _pad0;
    u16  cols;
    u16  rows;
    char user[64];
    char password[128];
    u8   privkey_seed[32];
    char exec_cmd[256];
    u32  pinned_hostkey_len;
    u8   pinned_hostkey[640];
} OliveSshOpenReq;

typedef struct {
    i32  status;             /* OLIVE_SSH_* */
    i32  session_id;
    char cipher_name[40];
    char hostkey_type[32];
    char hostkey_fp[64];     /* "SHA256:..." */
    u32  hostkey_len;
    u8   hostkey_blob[640];
    char server_banner[96];
    char error_msg[128];
} OliveSshOpenResp;

typedef struct {
    i32  session_id;
    i32  status;
    u16  resize_cols;
    u16  resize_rows;
    u32  tx_len;
    u8   tx_data[2048];
    u32  rx_len;
    u32  rx_err_len;
    u8   rx_data[8192];
    u8   rx_err[2048];
    u8   eof;
    u8   closed;
    u8   has_exit_status;
    u8   _pad0;
    i32  exit_status;
} OliveSshIoMsg;

typedef struct {
    i32  status;
    u8   seed[32];
    u8   pubkey[32];
    char openssh_pub[160];
    char fingerprint[64];
} OliveSshKeygenResp;

typedef union {
    OliveSshOpenReq    open_req;
    OliveSshOpenResp   open_resp;
    OliveSshIoMsg      io;
    OliveSshKeygenResp keygen;
    u32                close_sid;
} OliveSshVmo;

_Static_assert(sizeof(OliveSshVmo) <= OLIVE_SSH_VMO_SIZE, "OliveSshVmo must fit in 16 KiB VMO");

#define OLIVE_WIFI_OP_CONNECT    1
#define OLIVE_WIFI_OP_DISCONNECT 2
#define OLIVE_WIFI_OP_STATUS     3

#define OLIVE_WIFI_STATE_IDLE         0U
#define OLIVE_WIFI_STATE_SCANNING     1U
#define OLIVE_WIFI_STATE_CONNECTING   2U
#define OLIVE_WIFI_STATE_CONNECTED    3U
#define OLIVE_WIFI_STATE_RECONNECTING 4U

typedef struct {
    u32  op;
    u8   hw_found;
    u8   hw_ready;
    u8   connected;
    u8   channel;
    u8   security;   /* 0=OPEN,1=WEP,2=WPA,3=WPA2,4=WPA3,5=WPA2/3 */
    i8   rssi_dbm;
    u8   ap_count;
    u8   state;      /* OLIVE_WIFI_STATE_* */
    char ssid[33];
    char pass[65];
    char status[96];
} OliveWifiCtl;

#define NET_TAG_OK      0x9000U
#define NET_TAG_ERR     0x90FFU

/* Compact status payload fits inside OliveMsg.data (64 bytes) */
typedef struct {
    u32 ip;          /* network byte order (big-endian u32, e.g. 10.0.2.15 => byte 0 is 10) */
    u32 mask;
    u32 gateway;
    u32 dns;
    u8  mac[6];
    u8  link_up;
    u8  dhcp_ok;
    u8  has_nic;
    u8  has_rtw89;
    u8  tls_ready;
    u8  reserved;
    u64 tx_packets;
    u64 rx_packets;
    u64 bytes_rx;
    u64 bytes_tx;
} OliveNetStatus;

/* HTTP response flag bits */
#define OLIVE_HTTP_FLAG_GZIP       (1U << 0)
#define OLIVE_HTTP_FLAG_DEFLATE    (1U << 1)
#define OLIVE_HTTP_FLAG_CHUNKED    (1U << 2)
#define OLIVE_HTTP_FLAG_NOSNIFF    (1U << 3)
#define OLIVE_HTTP_FLAG_REDIRECTED (1U << 4)

/* Shared VMO header for NET_OP_FETCH (client writes final_url + optional req_*, netd writes full response + body[]) */
typedef struct {
    i32  status_code;
    u32  body_len;
    u32  is_https;
    u32  rtt_ms;
    u32  resolved_ip;
    u32  tls_cipher;     /* 0x1301=AES-128-GCM, 0x1303=ChaCha20-Poly1305 */
    char final_url[256];
    char content_type[64];
    char tls_cert_cn[64];
    char error_msg[96];

    /* Optional request parameters (zeroed by default for simple GET callers) */
    char req_method[8];
    char req_cookie[512];
    char req_referer[256];
    char req_content_type[64];
    char req_origin[128];
    u32  req_body_len;

    /* Response telemetry & security headers */
    u32  raw_bytes;
    u32  resp_flags;
    char resp_csp[512];
    char resp_hsts[128];
    char resp_xfo[64];
    char resp_referrer_policy[64];
    char resp_cors_origin[128];
    char resp_set_cookie[512];
    /* Followed immediately by u8 body[body_len] (or POST req_body[req_body_len] on input) */
} OliveHttpResp;

#define OLIVE_HTTP_BODY_OFF   sizeof(OliveHttpResp)
#define OLIVE_HTTP_MAX_BODY   (OLIVE_HTTP_VMO_SIZE - sizeof(OliveHttpResp) - 1)
