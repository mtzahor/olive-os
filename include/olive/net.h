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
#define NET_OP_FETCH    4   /* req: caps[0]=shared VMO, data=URL chunked or inside VMO final_url */
#define NET_OP_DHCP     5   /* req: empty -> re-read SYS_NET_INFO and acquire DHCP lease */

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

/* Shared VMO header for NET_OP_FETCH (client writes final_url, netd writes full response + body[]) */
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
    /* Followed immediately by u8 body[body_len] */
} OliveHttpResp;

#define OLIVE_HTTP_BODY_OFF   sizeof(OliveHttpResp)
#define OLIVE_HTTP_MAX_BODY   (OLIVE_HTTP_VMO_SIZE - sizeof(OliveHttpResp) - 1)
