#pragma once

#include <olive/types.h>
#include <olive/net.h>

#define RTW89_MAX_SCAN_APS 32

#define RTW89_SEC_OPEN       0
#define RTW89_SEC_WEP        1
#define RTW89_SEC_WPA        2
#define RTW89_SEC_WPA2       3
#define RTW89_SEC_WPA3       4
#define RTW89_SEC_WPA2_WPA3  5

typedef struct {
    bool valid;
    u8   bssid[6];
    u8   channel;
    u8   security;
    u8   group_cipher;
    i8   rssi_dbm;
    u32  beacons;
    char ssid[33];
} Rtw89ScanAp;

typedef struct {
    bool found;
    u16  vid;
    u16  pid;
    u8   bus;
    u8   dev;
    u8   func;
    u8   rev;
    u8   cv;
    bool has_msix;
    u64  bar;
    u64  bar_size;
    u32  chip_reg;

    /* Power-on telemetry */
    bool pwr_ok;
    u32  pw_ctrl_before;
    u32  pw_ctrl_reg;
    u32  sdio_ctrl_reg;
    u32  pmc_dbg_reg;
    u32  plat_en_reg;
    u32  pwr_state_reg;
    u32  iso_ctrl_reg;

    /* EFUSE telemetry */
    bool efuse_ok;
    bool mac_valid;
    u32  efuse_blocks;
    u32  efuse_ctrl_reg;
    u32  efuse_first4;
    u16  efuse_nz_off;
    u8   efuse_nz_val;
    u8   efuse_ver_byte;
    u32  efuse_p4;
    u8   mac[6];
    u8   rfe_type;
    u8   xtal_k;
    u8   adc_td;

    /* PCIe DMA ring telemetry */
    bool dma_ok;
    u32  dmac_en_reg;
    u32  wde_ini_reg;
    u32  ple_ini_reg;
    u32  ch12_cfg1_reg;
    u32  ch12_stop1_reg;
    u32  ch12_idx_reg;
    u32  ch12_bdram_reg;
    u32  dbg_err_reg;
    u32  dma_busy1_reg;

    /* Firmware loader telemetry */
    bool fw_present;
    bool fw_parsed;
    bool fwdl_ok;
    u8   fw_major;
    u8   fw_minor;
    u8   fw_sub;
    u8   fw_idx;
    u32  fw_sec_count;
    u32  fw_ctrl_pre;
    u32  fw_ctrl_hdr;
    u32  fw_ctrl_reg;
    u32  fwdl_sts;
    u32  fwdl_pkts_sent;
    u64  fw_size;

    /* Stage 2: MAC/BB/RF bring-up, RXQ/RPQ/C2H, 2.4 GHz scan telemetry */
    bool stage2_ok;
    u8   stage2_step;
    char stage2_err[64];
    bool rxq_ok;
    bool c2h_ok;
    bool rf_ok;
    u32  cmac_en_reg;
    u32  scc_wde_ini;
    u32  scc_ple_ini;
    u32  rx_fltr_reg;
    u32  rxq_idx_reg;
    u32  rpq_idx_reg;
    u32  rf18_reg;
    u32  last_c2h_hdr0;
    u32  rxq_pkts;
    u32  c2h_pkts;
    u32  ppdu_pkts;
    u32  wifi_pkts;
    u32  beacon_pkts;
    u32  wifi_crc_err;
    u32  scan_ap_count;
    u8   cur_channel;

    /* Stage 3: TX, 802.11 STA connection, WPA2-PSK/CCMP, data bridge telemetry */
    bool connected;
    bool encrypted;
    u8   link_state;
    u8   assoc_ch;
    u8   assoc_sec;
    u16  assoc_aid;
    u16  tx_rate_hw;
    i8   assoc_rssi;
    u8   assoc_bssid[6];
    char assoc_ssid[33];
    u32  tx_pkts;
    u32  tx_done;
    u32  tx_retry;
    u32  tx_drop;
    u32  last_rpp;
    u32  rx_data_pkts;
    u32  rx_ccmp_err;
    u32  eapol_rx;
    u32  eapol_tx;
    u32  reconnect_count;
    u32  keepalive_tx;
    u32  keepalive_fail;
    u32  ptk_rekeys;
    u32  gtk_rekeys;
    u32  dup_rx_dropped;
    char conn_status[96];

    char status[96];
} Rtw89State;

void rtw89_init(u64 fw_phys, u64 fw_size);
void rtw89_start_bg_thread(void);
const Rtw89State *rtw89_state(void);
void rtw89_fill_net_info(OliveNetInfo *out);
u32  rtw89_status_text(char *buf, usize max_len);
u32  rtw89_wifi_scan_text(char *buf, usize max_len);
bool rtw89_link_up(void);
bool rtw89_wifi_connect(const char *ssid, const char *password, char *err_out, usize err_cap);
void rtw89_wifi_disconnect(void);
void rtw89_wifi_fill_status(OliveWifiCtl *ctl);
i64  rtw89_eth_tx(const u8 *eth_frame, usize len);
i64  rtw89_eth_rx(u8 *eth_out, usize max_len);
bool rtw89_selftest(void);
