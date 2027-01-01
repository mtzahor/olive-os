#include "rtw89.h"
#include "wifi_crypto.h"
#include "rtw8851b_tables.h"
#include "pci/pci.h"
#include "mm/pmm.h"
#include "mm/vmm.h"
#include "sched/sched.h"
#include "sched/thread.h"
#include "sync/spinlock.h"
#include "time/timer.h"
#include "console/kprintf.h"
#include "lib/string.h"

/*
 * Native Realtek RTL8851BE (10ec:b851, rtw89 family) Stage 1 Bring-Up Driver.
 * Implements:
 *   1. PCIe D0 wake, Bus Master, INTx disable, HIMR00/10 mask, 64 KiB BAR2 mapping.
 *   2. RTL8851B power-on sequence (PMCR write-mask unlock 0x00CC, AFSM/SOPC 0x0004,
 *      WLLPS 0x0090, APFM_ONMAC + IC_PWR_STATE 0x03F0 check, PLATFORM_ENABLE 0x0088).
 *   3. Physical EFUSE dump (0x0030) with EV2EF/ISO_EB2CORE power-cut handling +
 *      AX 2-byte logical EFUSE decoder + permanent PCIe MAC extraction (0x3A2).
 *   4. Multi-Firmware (RTW89_MFW_SIG=0xFF, NORMAL_CE=5 & NORMAL=1) + v0/dyn_hdr parser
 *      (verified on real firmware even when PCIe card is absent).
 *   5. Safe CH12-only 32-bit DMA firmware download engine (stopped cleanly after FWDL;
 *      no unserviced RXQ/TX DMA or interrupts left running).
 */

/* AX-generation MAC / System registers */
#define R_AX_SYS_ISO_CTRL         0x0000
#define   B_AX_ISO_EB2CORE        (1U << 8)
#define   B_AX_PWC_EV2EF_B14      (1U << 14)
#define   B_AX_PWC_EV2EF_B15      (1U << 15)
#define R_AX_SYS_FUNC_EN          0x0002
#define   B_AX_FEN_BBRSTB         (1U << 0)
#define   B_AX_FEN_BB_GLB_RSTN    (1U << 1)
#define R_AX_SYS_PW_CTRL          0x0004
#define   B_AX_APFM_ONMAC         (1U << 8)
#define   B_AX_APFM_SWLPS         (1U << 10)
#define   B_AX_AFSM_WLSUS_EN      (1U << 11)
#define   B_AX_AFSM_PCIE_SUS_EN   (1U << 12)
#define   B_AX_PSUS_OFF_CAPC_EN   (1U << 14)
#define   B_AX_APDM_HPDN          (1U << 15)
#define   B_AX_DIS_WLBT_PDNSUSEN_SOPC (1U << 18)
#define R_AX_SYS_CLK_CTRL         0x0008
#define   B_AX_CPU_CLK_EN         (1U << 14)
#define R_AX_EFUSE_CTRL           0x0030
#define   B_AX_EF_DATA_MASK       0x000000FFU
#define   B_AX_EF_ADDR_SHIFT      16
#define   B_AX_EF_RDY             (1U << 29)
#define R_AX_SYS_SDIO_CTRL        0x0070
#define   B_AX_PCIE_AUXCLK_GATE   (1U << 11)
#define   B_AX_PCIE_DIS_WLSUS_AFT_PDN (1U << 14)
#define   B_AX_PCIE_DIS_L2_CTRL_LDO_HCI (1U << 15)
#define R_AX_HCI_OPT_CTRL         0x0074
#define   BIT_WAKE_CTRL           (1U << 5)
#define R_AX_PLATFORM_ENABLE      0x0088
#define   B_AX_PLATFORM_EN        (1U << 0)
#define   B_AX_WCPU_EN            (1U << 1)
#define   B_AX_APB_WRAP_EN        (1U << 2)
#define   B_AX_AXIDMA_EN          (1U << 3)
#define R_AX_WLLPS_CTRL           0x0090
#define   B_AX_DIS_WLBT_LPSEN_LOPC (1U << 1)
#define R_AX_PMC_DBG_CTRL2        0x00CC
#define   B_AX_SYSON_DIS_PMCR_AX_WRMSK (1U << 2)
#define R_AX_SYS_CFG1             0x00F0
#define   B_AX_CHIP_VER_MASK      (0xFU << 12)
#define R_AX_HALT_H2C_CTRL        0x0160
#define R_AX_HALT_C2H_CTRL        0x0164
#define R_AX_HALT_H2C             0x0168
#define R_AX_HALT_C2H             0x016C
#define R_AX_WCPU_FW_CTRL         0x01E0
#define   B_AX_WCPU_FWDL_EN       (1U << 0)
#define   B_AX_H2C_PATH_RDY       (1U << 1)
#define   B_AX_FWDL_PATH_RDY      (1U << 2)
#define   B_AX_WCPU_FWDL_STS_SHIFT 5
#define   B_AX_WCPU_FWDL_STS_MASK  (0x7U << 5)
#define R_AX_BOOT_REASON          0x01E6
#define R_AX_UDM1                 0x01F4
#define R_AX_UDM2                 0x01F8
#define R_AX_IC_PWR_STATE         0x03F0
#define   B_AX_WLMAC_PWR_STE_MASK (0x3U << 8)
#define R_AX_SEC_CTRL             0x0C00
#define   B_AX_SEC_IDMEM_SIZE_CONFIG_MASK (0x3U << 16)
#define R_AX_FILTER_MODEL_ADDR    0x0C04
#define R_AX_INDIR_ACCESS_ENTRY   0x40000U
#define DMAC_TBL_BASE_ADDR        0x18800000U
#define CMAC_TBL_BASE_ADDR        0x18840000U
#define CCTL_INFO_SIZE            32U
#define ADDR_CAM_ENT_SIZE         0x40U
#define BSSID_CAM_ENT_SIZE        0x08U

/* PCIe DMA / Interrupt registers */
#define R_AX_PCIE_INIT_CFG1       0x1000
#define   B_AX_RST_BDRAM          (1U << 3)
#define   B_AX_PCIE_MAX_TXDMA_MASK (0x7U << 8)
#define   B_AX_TXHCI_EN           (1U << 11)
#define   B_AX_LATENCY_CONTROL    (1U << 12)
#define   B_AX_RXHCI_EN           (1U << 13)
#define   B_AX_PCIE_MAX_RXDMA_MASK (0x7U << 14)
#define   B_AX_RXBD_MODE          (1U << 18)
#define   B_AX_PCIE_TRAIN_KEEP_REG (1U << 19)
#define   B_AX_PCIE_FLR_KEEP_REG   (1U << 20)
#define   B_AX_PCIE_PERST_KEEP_REG (1U << 21)
#define   B_AX_PCIE_TXRST_KEEP_REG (1U << 22)
#define   B_AX_PCIE_RXRST_KEEP_REG (1U << 23)
#define R_AX_PCIE_INIT_CFG2       0x1004
#define   B_AX_WD_ITVL_ACT        (0xFU << 16)
#define   B_AX_WD_ITVL_IDLE       (0xFU << 24)
#define R_AX_PCIE_PS_CTRL         0x1008
#define   B_AX_L1OFF_PWR_OFF_EN   (1U << 5)
#define R_AX_PCIE_DMA_STOP1       0x1010
#define   B_AX_STOP_ACH0          (1U << 8)
#define   B_AX_STOP_ACH1          (1U << 9)
#define   B_AX_STOP_ACH2          (1U << 10)
#define   B_AX_STOP_ACH3          (1U << 11)
#define   B_AX_STOP_CH8           (1U << 16)
#define   B_AX_STOP_CH9           (1U << 17)
#define   B_AX_STOP_CH12          (1U << 18)
#define   B_AX_STOP_WPDMA         (1U << 19)
#define   B_AX_STOP_PCIEIO        (1U << 20)
#define   B_AX_TX_STOP1_MASK_V1   (B_AX_STOP_ACH0 | B_AX_STOP_ACH1 | \
                                   B_AX_STOP_ACH2 | B_AX_STOP_ACH3 | \
                                   B_AX_STOP_CH8  | B_AX_STOP_CH9  | \
                                   B_AX_STOP_CH12)
#define R_AX_TXBD_RWPTR_CLR1      0x1014
#define   B_AX_CLR_CH12_IDX       (1U << 10)
#define   B_AX_CLR_TXBD_V1_MASK   (0x0FU | (1U << 8) | (1U << 9) | (1U << 10))
#define R_AX_RXBD_RWPTR_CLR       0x1018
#define   B_AX_CLR_RXQ_IDX        (1U << 0)
#define   B_AX_CLR_RPQ_IDX        (1U << 1)
#define R_AX_PCIE_DMA_BUSY1       0x101C
#define R_AX_CH12_TXBD_NUM        0x1038
#define R_AX_CH12_TXBD_IDX        0x1080
#define R_AX_PCIE_HIMR00          0x10B0
#define R_AX_PCIE_HISR00          0x10B4
#define R_AX_CH12_TXBD_DESA_L     0x1160
#define R_AX_CH12_TXBD_DESA_H     0x1164
#define R_AX_PCIE_DBG_CTRL        0x11C0
#define   B_AX_EN_STUCK_DBG       (1U << 0)
#define   B_AX_ASFF_FULL_NO_STK   (1U << 1)
#define R_AX_DBG_ERR_FLAG         0x11C4
#define R_AX_LBC_WATCHDOG         0x11D8
#define   B_AX_LBC_EN             (1U << 0)
#define   B_AX_LBC_FLAG           (1U << 1)
#define   B_AX_LBC_TIMER_MASK     (0xFU << 4)
#define R_AX_CH12_BDRAM_CTRL      0x1228
#define   CH12_BDRAM_SIDX         28U
#define   CH12_BDRAM_MAX          4U
#define   CH12_BDRAM_MIN          1U
#define R_AX_PCIE_HIMR10          0x13B0
#define R_AX_PCIE_HISR10          0x13B4
#define R_AX_PCIE_EXP_CTRL        0x13F0
#define   B_AX_SIC_EN_FORCE_CLKREQ (1U << 4)
#define   B_AX_MAX_TAG_NUM_MASK   (0x7U << 16)

/* HCI / DMAC / DLE / HFC registers */
#define R_AX_HCI_FUNC_EN          0x8380
#define   B_AX_HCI_TXDMA_EN       (1U << 0)
#define   B_AX_HCI_RXDMA_EN       (1U << 1)
#define R_AX_DMAC_FUNC_EN         0x8400
#define   B_AX_DISPATCHER_EN      (1U << 18)
#define   B_AX_PKT_BUF_EN         (1U << 22)
#define   B_AX_DLE_PLE_EN         (1U << 23)
#define   B_AX_DLE_WDE_EN         (1U << 26)
#define   B_AX_DMAC_FUNC_EN       (1U << 29)
#define   B_AX_MAC_FUNC_EN        (1U << 30)
#define R_AX_DMAC_CLK_EN          0x8404
#define   B_AX_AXIDMA_CLK_EN      (1U << 9)
#define   B_AX_DISPATCHER_CLK_EN  (1U << 18)
#define   B_AX_DLE_PLE_CLK_EN     (1U << 23)
#define   B_AX_DLE_WDE_CLK_EN     (1U << 26)
#define R_AX_TX_ADDRESS_INFO_MODE_SETTING 0x8810
#define   B_AX_HOST_ADDR_INFO_8B_SEL (1U << 0)
#define R_AX_HCI_FC_CTRL          0x8A00
#define   B_AX_HCI_FC_EN          (1U << 0)
#define   B_AX_HCI_FC_CH12_EN     (1U << 3)
#define   B_AX_HCI_FC_CH12_FULL_COND_MASK (0x3U << 10)
#define R_AX_CH_PAGE_CTRL         0x8A04
#define   B_AX_PREC_PAGE_CH12_MASK (0x1FFU << 16)
#define R_AX_WDE_PKTBUF_CFG       0x8C08
#define   B_AX_WDE_PAGE_SEL_MASK      (0x3U << 0)
#define   B_AX_WDE_START_BOUND_MASK   (0x3FU << 8)
#define   B_AX_WDE_FREE_PAGE_NUM_MASK (0x1FFFU << 16)
#define R_AX_WDE_QTA0_CFG         0x8C40
#define R_AX_WDE_QTA1_CFG         0x8C44
#define R_AX_WDE_QTA3_CFG         0x8C4C
#define R_AX_WDE_QTA4_CFG         0x8C50
#define R_AX_WDE_INI_STATUS       0x8D00
#define   WDE_MGN_INI_RDY         ((1U << 1) | (1U << 0))
#define R_AX_PLE_PKTBUF_CFG       0x9008
#define   B_AX_PLE_PAGE_SEL_MASK      (0x3U << 0)
#define   B_AX_PLE_START_BOUND_MASK   (0x3FU << 8)
#define   B_AX_PLE_FREE_PAGE_NUM_MASK (0x1FFFU << 16)
#define R_AX_PLE_QTA0_CFG         0x9040
#define R_AX_PLE_QTA1_CFG         0x9044
#define R_AX_PLE_QTA2_CFG         0x9048
#define R_AX_PLE_QTA3_CFG         0x904C
#define R_AX_PLE_QTA4_CFG         0x9050
#define R_AX_PLE_QTA5_CFG         0x9054
#define R_AX_PLE_QTA6_CFG         0x9058
#define R_AX_PLE_QTA7_CFG         0x905C
#define R_AX_PLE_QTA8_CFG         0x9060
#define R_AX_PLE_QTA9_CFG         0x9064
#define R_AX_PLE_QTA10_CFG        0x9068
#define R_AX_PLE_INI_STATUS       0x9100
#define   PLE_MGN_INI_RDY         ((1U << 1) | (1U << 0))
#define R_AX_PKTIN_SETTING        0x9A00
#define   B_AX_WD_ADDR_INFO_LENGTH (1U << 1)

/* Firmware download status codes (R_AX_WCPU_FW_CTRL[7:5]) */
#define RTW89_FWDL_INITIAL_STATE   0
#define RTW89_FWDL_ONGOING         1
#define RTW89_FWDL_CHECKSUM_FAIL   2
#define RTW89_FWDL_SECURITY_FAIL   3
#define RTW89_FWDL_CV_NOT_MATCH    4
#define RTW89_FWDL_RSVD0           5
#define RTW89_FWDL_WCPU_FWDL_RDY   6
#define RTW89_FWDL_WCPU_FW_INIT_RDY 7

/* Firmware binary constants */
#define RTW89_MFW_SIG              0xFF
#define RTW89_FW_NORMAL            1
#define RTW89_FW_NORMAL_CE         5
#define RTW89_FW_HDR_SIZE          32
#define RTW89_FW_SEC_HDR_SIZE      16
#define FWDL_SECTION_PER_PKT_LEN   2020
#define MAX_FW_SECTIONS            16

/* Stage 2: MAC/CMAC/BB/RF/XTAL_SI/LTE/SWSI registers */
#define R_AX_SPS_DIG_ON_CTRL0     0x0200
#define R_AX_WLAN_XTAL_SI_CTRL    0x0270
#define   B_AX_WL_XTAL_SI_CMD_POLL (1U << 31)
#define R_AX_WLAN_XTAL_SI_CONFIG  0x0274
#define   B_AX_XTAL_SI_ADDR_NOT_CHK (1U << 0)
#define R_AX_GPIO16_23_FUNC_SEL   0x02D8
#define R_AX_WLRF_CTRL            0x02F0
#define   B_AX_AFC_AFEDIG         (1U << 17)
#define R_AX_LTE_SW_CFG_1         0x0038

#define R_AX_RXQ_RXBD_NUM         0x1020
#define R_AX_RPQ_RXBD_NUM         0x1022
#define R_AX_ACH0_TXBD_NUM        0x1024
#define R_AX_CH8_TXBD_NUM         0x1034
#define R_AX_RXQ_RXBD_IDX         0x1050
#define R_AX_RPQ_RXBD_IDX         0x1054
#define R_AX_ACH0_TXBD_IDX        0x1058
#define R_AX_CH8_TXBD_IDX         0x1078
#define R_AX_RXQ_RXBD_DESA_L      0x1100
#define R_AX_RXQ_RXBD_DESA_H      0x1104
#define R_AX_RPQ_RXBD_DESA_L      0x1108
#define R_AX_RPQ_RXBD_DESA_H      0x110C
#define R_AX_ACH0_TXBD_DESA_L     0x1110
#define R_AX_ACH0_TXBD_DESA_H     0x1114
#define R_AX_CH8_TXBD_DESA_L      0x1150
#define R_AX_CH8_TXBD_DESA_H      0x1154
#define R_AX_ACH0_BDRAM_CTRL      0x1200
#define R_AX_CH8_BDRAM_CTRL       0x1220

#define R_AX_PHYREG_SET           0x8040
#define   PHYREG_SET_XYN_CYCLE    0x0E
#define R_AX_ACH0_PAGE_CTRL       0x8A10
#define R_AX_PUB_PAGE_CTRL1       0x8A90
#define R_AX_PUB_PAGE_CTRL2       0x8A94
#define R_AX_WP_PAGE_CTRL1        0x8AA0
#define R_AX_WP_PAGE_CTRL2        0x8AA4
#define R_AX_WDRLS_CFG            0x9408
#define R_AX_RLSRPT0_CFG0         0x9410
#define R_AX_RLSRPT0_CFG1         0x9414
#define R_AX_MPDU_PROC            0x9C00
#define R_AX_ACTION_FWD0          0x9C04
#define R_AX_TF_FWD               0x9C14
#define R_AX_HW_RPT_FWD           0x9C18
#define R_AX_CUT_AMSDU_CTRL       0x9C40
#define R_AX_SEC_ENG_CTRL         0x9D00
#define R_AX_SEC_MPDU_PROC        0x9D04
#define R_AX_SS_CTRL              0x9E10

#define R_AX_CMAC_FUNC_EN         0xC000
#define R_AX_CK_EN                0xC004
#define R_AX_WMAC_RFMOD           0xC010
#define R_AX_TX_SUB_CARRIER_VALUE 0xC088
#define R_AX_PTCL_RRSR1           0xC090
#define R_AX_PREBKF_CFG_0         0xC338
#define R_AX_PREBKF_CFG_1         0xC33C
#define R_AX_CCA_CFG_0            0xC340
#define R_AX_CTN_TXEN             0xC348
#define R_AX_PORT0_TSF_SYNC       0xC2A0
#define R_AX_PORT_CFG_P0          0xC400
#define R_AX_TBTT_PROHIB_P0       0xC404
#define R_AX_BCN_AREA_P0          0xC408
#define R_AX_BCNERLYINT_CFG_P0    0xC40C
#define R_AX_TBTTERLYINT_CFG_P0   0xC410
#define R_AX_BCN_SPACE_CFG_P0     0xC414
#define R_AX_BCN_CNT_TMR_P0       0xC420
#define R_AX_CCA_CONTROL          0xC390
#define R_AX_SCH_EXT_CTRL         0xC3FC
#define R_AX_PTCL_COMMON_SETTING_0 0xC600
#define R_AX_AGG_LEN_VHT_0        0xC618
#define R_AX_SIFS_SETTING         0xC624
#define R_AX_TXRATE_CHK           0xC628
#define R_AX_PTCLRPT_FULL_HDL     0xC660
#define R_AX_PTCL_FSM_MON         0xC6E8
#define R_AX_RXDMA_CTRL_0         0xC804
#define R_AX_TCR0                 0xCA00
#define R_AX_TXD_FIFO_CTRL        0xCA1C
#define R_AX_RSP_CHK_SIG          0xCC00
#define R_AX_TRXPTCL_RESP_0       0xCC04
#define R_AX_TRXPTCL_RRSR_CTL_0   0xCC08
#define R_AX_MAC_LOOPBACK         0xCC20
#define R_AX_WMAC_NAV_CTL         0xCC80
#define R_AX_RXTRIG_TEST_USER_2   0xCCB0
#define R_AX_RCR                  0xCE00
#define R_AX_DLK_PROTECT_CTL      0xCE02
#define R_AX_PLCP_HDR_FLTR        0xCE04
#define R_AX_RX_FLTR_OPT          0xCE20
#define R_AX_CTRL_FLTR            0xCE24
#define R_AX_MGNT_FLTR            0xCE28
#define R_AX_DATA_FLTR            0xCE2C
#define R_AX_ADDR_CAM_CTRL        0xCE34
#define R_AX_RESPBA_CAM_CTRL      0xCE3C
#define R_AX_PPDU_STAT            0xCE40
#define R_AX_RX_SR_CTRL           0xCE4A
#define R_AX_BSSID_SRC_CTRL       0xCE4B
#define R_AX_PWR_RATE_CTRL        0xD200
#define R_AX_PWR_RATE_OFST_CTRL   0xD204
#define R_AX_PWR_COEXT_CTRL       0xD220
#define R_AX_PWR_UL_CTRL0         0xD240
#define R_AX_PWR_UL_CTRL2         0xD248
#define R_AX_PWR_NORM_FORCE1      0xD260
#define R_AX_PWR_UL_TB_CTRL       0xD288
#define R_AX_PWR_UL_TB_1T         0xD28C
#define R_AX_PWR_UL_TB_2T         0xD290
#define R_AX_PWR_BY_RATE_TABLE0   0xD2C0
#define R_AX_PWR_LMT_TABLE0       0xD2EC
#define R_AX_PWR_RU_LMT_TABLE0    0xD33C
#define R_AX_PWR_MACID_LMT_TABLE0 0xD36C
#define R_AX_PWR_MACID_LMT_TABLE127 0xD568
#define R_AX_LTE_CTRL             0xDAF0
#define R_AX_LTE_WDATA            0xDAF4
#define R_AX_LTE_RDATA            0xDAF8

/* BB CR offsets (relative to 0x10000 on AX chips) */
#define RTW89_PHY_CR_BASE         0x10000U
#define R_SWSI_DATA_V1            0x0370U
#define R_SWSI_BIT_MASK_V1        0x0374U
#define R_SWSI_READ_ADDR_V1       0x0378U
#define R_SWSI_V1                 0x174CU
#define R_RF_DIRECT_BASE_A        0xE000U

#define R_RFE_E_A2                0x0334U
#define R_RFE_O_SEL_A2            0x0338U
#define R_RFE_SEL0_A2             0x033CU
#define R_RFE_SEL32_A2            0x0340U
#define R_UPD_CLK_ADC             0x0700U
#define R_RSTB_ASYNC              0x0704U
#define R_MAC_PIN_SEL             0x0734U
#define R_PMAC_GNT                0x0980U
#define R_MAC_SEL                 0x09A4U
#define R_PD_CTRL                 0x0C3CU
#define R_IOQ_IQK_DPK             0x0C60U
#define R_GNT_BT_WGT_EN           0x0C6CU
#define R_PD_ARBITER_OFF          0x0C80U
#define R_RXHT_MCS_LIMIT          0x0D18U
#define R_P0_EN_SOUND_WO_NDP      0x0D7CU
#define R_RXHE                    0x0D80U
#define R_S0_HW_SI_DIS            0x1200U
#define R_P0_RXCK                 0x12A0U
#define R_ADC_FIFO                0x20FCU
#define R_TXFIR0                  0x2300U
#define R_TXFIR2                  0x2304U
#define R_TXFIR4                  0x2308U
#define R_TXFIR6                  0x230CU
#define R_TXFIR8                  0x2310U
#define R_TXFIRA                  0x2314U
#define R_TXFIRC                  0x2318U
#define R_TXFIRE                  0x231CU
#define R_RXCCA                   0x2344U
#define R_RXSCOBC                 0x23B0U
#define R_RXSCOCCK                0x23B4U
#define R_SEG0CSI_EN_V1           0x42C8U
#define R_BT_DYN_DC_EST_EN_V1     0x4420U
#define R_ASSIGN_SBD_OPT_V1       0x4440U
#define R_DCFO_OPT                0x4494U
#define R_PATH0_G_LNA6_OP1DB_V1   0x4688U
#define R_PATH0_G_TIA0_LNA6_OP1DB_V1 0x4694U
#define R_PATH0_5MDET_V1          0x46F8U
#define R_PATH0_BAND_SEL_V1       0x4738U
#define R_FC0_BW_V1               0x49C0U
#define R_CHBW_MOD_V1             0x49C4U
#define R_PATH0_TX_CFR            0x4B30U
#define R_PATH0_TX_POLAR_CLIPPING 0x4B3CU
#define R_P0_TSSI_TRK             0x5818U
#define R_P0_TRSW                 0x5868U
#define R_RFE_SEL0_BASE           0x5880U
#define R_RFE_SEL32_BASE          0x5884U
#define R_RFE_INV0                0x5890U
#define R_P0_PATH_RST             0x58ACU
#define R_P0_TXPW_RSTB            0x58DCU
#define R_NCTL_CFG                0x8000U
#define R_DRCK                    0xC0C4U
#define R_P0_CFCH_BW0             0xC0D4U
#define R_P0_CFCH_BW1             0xC0D8U
#define R_WDADC                   0xC0E4U
#define R_ADCMOD                  0xC0E8U
#define R_DCIM                    0xC0ECU
#define R_ADDCK0D                 0xC0F0U

/* RF registers */
#define RR_MOD                    0x00U
#define RR_WLSEL                  0x02U
#define RR_RSV1                   0x05U
#define RR_CFGCH                  0x18U
#define RR_CFGCH_V1               0x10018U
#define RR_RCKC                   0x1BU
#define RR_RCKS                   0x1CU
#define RR_LUTWA                  0x33U
#define RR_LUTWD1                 0x3EU
#define RR_LUTWD0                 0x3FU
#define RR_DCK                    0x92U
#define RR_DCK1                   0x93U
#define RR_POW                    0xA0U
#define RR_SX                     0xAFU
#define RR_LDO                    0xB1U
#define RR_VCO                    0xB2U
#define RR_VCI                    0xB3U
#define RR_LPF                    0xB7U
#define RR_SYNFB                  0xC5U
#define RR_IBD                    0xC9U
#define RR_AACK                   0xCAU
#define RR_LCKST                  0xCFU
#define RR_LCK_TRG                0xD3U
#define RR_MMD                    0xD5U
#define RR_SYNLUT                 0xDDU
#define RR_LUTWE2                 0xEEU
#define RR_LUTWE                  0xEFU
#define RFREG_MASK                0xFFFFFU

/* H2C constants */
#define FWCMD_TYPE_H2C             0x0
#define H2C_CAT_MAC                0x1
#define H2C_CAT_OUTSRC             0x2
#define H2C_CL_FW_INFO             0x0
#define H2C_FUNC_LOG_CFG           0x0
#define H2C_CL_MAC_FWDL            0x3
#define H2C_FUNC_MAC_FWHDR_DL      0x0
#define H2C_CL_MAC_FR_EXCHG        0x5
#define H2C_FUNC_MAC_CCTLINFO_UD   0x2
#define H2C_CL_MAC_ADDR_CAM_UPDATE 0x6
#define H2C_FUNC_MAC_ADDR_CAM_UPD  0x0
#define H2C_CL_MAC_MEDIA_RPT       0x8
#define H2C_FUNC_MAC_JOININFO      0x0
#define H2C_FUNC_MAC_FWROLE_MAINTAIN 0x4
#define H2C_CL_MAC_FW_OFLD         0x9
#define H2C_FUNC_MAC_MACID_PAUSE   0x8
#define H2C_CL_OUTSRC_RF_REG_A     0x8
#define H2C_HDR_REC_ACK            (1U << 14)
#define H2C_HDR_DONE_ACK           (1U << 15)

/* TX QSEL and HW rate codes (AX) */
#define RTW89_TX_QSEL_BE_0         0x00U
#define RTW89_TX_QSEL_B0_MGMT      0x12U
#define RTW89_HW_RATE_CCK1         0x00U
#define RTW89_HW_RATE_CCK2         0x01U
#define RTW89_HW_RATE_OFDM6        0x04U
#define RTW89_HW_RATE_OFDM12       0x06U
#define RTW89_HW_RATE_OFDM24       0x08U

/* RX packet types (AX_RXD_RPKT_TYPE_MASK) */
#define RTW89_RX_TYPE_WIFI         0U
#define RTW89_RX_TYPE_PPDU_STAT    1U
#define RTW89_RX_TYPE_C2H          10U

/* EFUSE geometry (RTL8851B physical limit=0x4C0, PCIe MAC=0x400) */
#define EFUSE_PHY_SIZE             1216
#define EFUSE_LOG_SIZE             1536
#define RTL8851B_EFUSE_SEC_CTRL_SIZE 4
#define RTL8851BE_EFUSE_MAC_OFF    0x400
#define RTL8851BE_EFUSE_MAC_ALT    0x3A2
#define RTL8851B_EFUSE_XTAL_K_OFF  0x2B9
#define RTL8851B_EFUSE_RFE_OFF     0x2CA

/* PCIe DMA ring sizes */
#define CH12_BD_COUNT              64
#define RXQ_BD_COUNT               64
#define RPQ_BD_COUNT               32
#define ACH0_BD_COUNT              32
#define CH8_BD_COUNT               32
#define RPQ_BUF_SIZE               1024U
#define RTW89_PCI_TXBD_OPTION_LS   (1U << 14)
#define RTW89_TXWD_BODY_SIZE       24U
#define RTW89_DMA_H2C              12U

typedef struct __attribute__((packed)) {
    u16 length;
    u16 option;
    u32 dma;
} Rtw89TxBd32;

typedef struct __attribute__((packed)) {
    u16 buf_size;
    u16 opt;
    u32 dma;
} Rtw89RxBd32;

typedef struct __attribute__((packed)) {
    u8  sig;
    u8  fw_nr;
    u8  rsvd0[2];
    u8  major;
    u8  minor;
    u8  sub;
    u8  idx;
    u8  rsvd1[8];
} Rtw89MfwHdr;

typedef struct __attribute__((packed)) {
    u8  cv;
    u8  type;
    u8  mp;
    u8  rsvd;
    u32 shift;
    u32 size;
    u8  rsvd2[4];
} Rtw89MfwInfo;

typedef struct {
    u32 dl_addr;
    u32 size;
    u8  type;
    bool checksum;
    const u8 *data;
} Rtw89ParsedSec;

typedef struct {
    bool valid;
    u8   major, minor, sub, idx;
    u32  base_hdr_len;
    u32  hdr_len;
    u32  sec_count;
    const u8 *hdr_ptr;
    Rtw89ParsedSec secs[MAX_FW_SECTIONS];
} Rtw89ParsedFw;

static Rtw89State g_rtw;
static volatile u8 *g_mmio = NULL;
static u64 g_ch12_bd_phys = 0;
static u64 g_ch12_buf_phys = 0;
static u16 g_ch12_host_idx = 0;
static u8  g_h2c_seq = 0;

static u64 g_rxq_bd_phys = 0;
static u64 g_rxq_buf_phys[RXQ_BD_COUNT];
static u16 g_rxq_wp = 0;

static u64 g_rpq_bd_phys = 0;
static u64 g_rpq_buf_phys[RPQ_BD_COUNT];
static u16 g_rpq_wp = 0;

static Spinlock g_rtw_hw_lock = SPINLOCK_INIT;
static volatile u32 g_rtw_op_lock = 0;

static bool rtw89_op_trylock(void) {
    u32 expected = 0;
    return __atomic_compare_exchange_n(&g_rtw_op_lock, &expected, 1U, false,
                                       __ATOMIC_ACQUIRE, __ATOMIC_RELAXED);
}

static void rtw89_op_lock(void) {
    while (!rtw89_op_trylock()) {
        sched_sleep_ms(2);
    }
}

static void rtw89_op_unlock(void) {
    __atomic_store_n(&g_rtw_op_lock, 0U, __ATOMIC_RELEASE);
}

static void rtw89_scrub(void *p, usize n) {
    volatile u8 *vp = (volatile u8 *)p;
    for (usize i = 0; i < n; i++) vp[i] = 0;
}

static u64 g_ach0_bd_phys = 0;
static u64 g_ach0_txwd_phys = 0;
static u64 g_ach0_pkt_phys[ACH0_BD_COUNT / 2];
static u16 g_ach0_wp = 0;

static u64 g_ch8_bd_phys = 0;
static u64 g_ch8_txwd_phys = 0;
static u64 g_ch8_pkt_phys[CH8_BD_COUNT / 2];
static u16 g_ch8_wp = 0;

static u16 g_tx_seq = 1;
static u32 g_rpp_events = 0;
static bool g_vif_created = false;

/* Stage 3 STA session state */
static bool g_sta_active = false;
static volatile bool g_off_channel_scan = false;
static bool g_bg_thread_started = false;
static u8   g_target_bssid[6];
static u8   g_ptk[48]; /* KCK[0..15], KEK[16..31], TK[32..47] */
static u8   g_pending_ptk[48];
static u8   g_rekey_snonce[32];
static bool g_ptk_rekey_pending = false;
static u8   g_gtk[16];
static u8   g_gtk_id = 1;
static bool g_has_gtk = false;
static u64  g_tx_pn = 1;

/* Replay & duplicate-frame tracking */
static u16  g_rx_last_seq[17];
static bool g_rx_last_seq_valid[17];
static u64  g_rx_uc_pn = 0;
static u64  g_rx_mc_pn = 0;
static bool g_rx_uc_pn_valid = false;
static bool g_rx_mc_pn_valid = false;

/* Cached STA config for PMK fast reconnect (NEVER stores plaintext password!) */
typedef struct {
    bool valid;
    bool auto_reconnect;
    bool has_pmk;
    u8   bssid[6];
    u8   channel;
    u8   security;
    u8   group_cipher;
    u8   pmk[32];
    char ssid[33];
} Rtw89StaConfig;

static Rtw89StaConfig g_sta_cfg;

/* Link health & reconnect state */
static u64  g_last_bcn_ns = 0;
static u64  g_last_rx_ns = 0;
static u64  g_last_ka_ns = 0;
static u32  g_keepalive_miss = 0;
static u32  g_reconn_attempt = 0;
static u64  g_next_reconn_ns = 0;
static u32  g_rc_last_done = 0;
static u32  g_rc_last_retry = 0;
static u32  g_rc_last_drop = 0;
static u64  g_rc_last_ns = 0;

/* Adaptive TX rate control ladder */
typedef struct {
    u8  idx;
    u32 clean_ok;
} Rtw89RateCtrl;

static Rtw89RateCtrl g_rate_ctrl = { .idx = 3U, .clean_ok = 0U };

static const u16 g_rate_ladder[5] = {
    RTW89_HW_RATE_CCK1,
    RTW89_HW_RATE_CCK2,
    RTW89_HW_RATE_OFDM6,
    RTW89_HW_RATE_OFDM12,
    RTW89_HW_RATE_OFDM24,
};

static u16 rtw89_rate_ctrl_update(Rtw89RateCtrl *rc, u32 done_delta, u32 retry_delta,
                                  u32 drop_delta, i8 rssi_dbm) {
    u32 total = done_delta + retry_delta + drop_delta;
    if (total >= 4U || drop_delta > 0U) {
        bool high_retry = (total >= 4U) && ((retry_delta * 100U) > (total * 35U));
        if (drop_delta > 0U || high_retry) {
            if (rc->idx > 0U) rc->idx--;
            rc->clean_ok = 0U;
        } else if (drop_delta == 0U && (retry_delta * 100U) < (total * 12U)) {
            rc->clean_ok += done_delta;
            if (rc->clean_ok >= 24U && rc->idx < 4U) {
                i8 min_rssi = (rc->idx == 0U) ? -96 :
                              (rc->idx == 1U) ? -86 :
                              (rc->idx == 2U) ? -70 : -60;
                if (rssi_dbm == 0 || rssi_dbm > min_rssi) {
                    rc->idx++;
                    rc->clean_ok = 0U;
                }
            }
        }
    }
    return g_rate_ladder[rc->idx];
}

static bool rtw89_check_rx_dup(u16 *last_seq, bool *last_valid, u8 tid, u16 seq_ctrl, bool is_retry) {
    if (tid >= 17U) tid = 16U;
    if (is_retry && last_valid[tid] && last_seq[tid] == seq_ctrl) {
        return true;
    }
    last_seq[tid] = seq_ctrl;
    last_valid[tid] = true;
    return false;
}

static u64 rtw89_reconnect_backoff_ms(u32 attempt) {
    static const u64 table[5] = { 1000ULL, 2000ULL, 4000ULL, 8000ULL, 15000ULL };
    if (attempt >= 5U) return table[4];
    return table[attempt];
}

typedef struct {
    u16 len;
    u8  encrypted;
    u8  pad;
    u8  data[512];
} Rtw89SmallPkt;

typedef struct {
    u16 len;
    u8  data[1600];
} Rtw89EthPkt;

#define MGMT_RX_Q_SZ  8
#define EAPOL_RX_Q_SZ 8
#define ETH_RX_Q_SZ   64

static Rtw89SmallPkt g_mgmt_rx_q[MGMT_RX_Q_SZ];
static u32 g_mgmt_rx_head = 0, g_mgmt_rx_tail = 0;

static Rtw89SmallPkt g_eapol_rx_q[EAPOL_RX_Q_SZ];
static u32 g_eapol_rx_head = 0, g_eapol_rx_tail = 0;

static Rtw89EthPkt g_eth_rx_q[ETH_RX_Q_SZ];
static u32 g_eth_rx_head = 0, g_eth_rx_tail = 0;

static u8 g_tx_frame_buf[1700];
static u8 g_tx_msdu_buf[1600];
static u8 g_rx_dec_buf[1700];
static u8 g_rsn_ie[22];

static inline u64 rtw_rdtsc(void) {
    u32 lo, hi;
    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return ((u64)hi << 32) | lo;
}

static inline u16 le16_at(const u8 *p) {
    return (u16)p[0] | ((u16)p[1] << 8);
}

static inline void put_le16(u8 *p, u16 v) {
    p[0] = (u8)(v & 0xFFU);
    p[1] = (u8)((v >> 8) & 0xFFU);
}

static inline void put_le32(u8 *p, u32 v) {
    p[0] = (u8)(v & 0xFFU);
    p[1] = (u8)((v >> 8) & 0xFFU);
    p[2] = (u8)((v >> 16) & 0xFFU);
    p[3] = (u8)((v >> 24) & 0xFFU);
}

static inline u16 be16_at(const u8 *p) {
    return ((u16)p[0] << 8) | (u16)p[1];
}

static inline void put_be16(u8 *p, u16 v) {
    p[0] = (u8)((v >> 8) & 0xFFU);
    p[1] = (u8)(v & 0xFFU);
}

static i8 g_last_rssi_dbm = -95;
static Rtw89ScanAp g_scan_aps[RTW89_MAX_SCAN_APS];
static u32 g_scan_ap_count = 0;
static volatile bool g_scan_busy = false;
static u32 g_rf_h2c_buf[252];

static u8 g_efuse_phy[EFUSE_PHY_SIZE];
static u8 g_efuse_log[EFUSE_LOG_SIZE];
static u8 g_hdr_pkt[2048];

static inline u32 r32(u32 off) { return *(volatile u32 *)(g_mmio + off); }
static inline void w32(u32 off, u32 v) { *(volatile u32 *)(g_mmio + off) = v; }
static inline u16 r16(u32 off) { return *(volatile u16 *)(g_mmio + off); }
static inline void w16(u32 off, u16 v) { *(volatile u16 *)(g_mmio + off) = v; }
static inline u8 r8(u32 off) { return *(volatile u8 *)(g_mmio + off); }
static inline void w8(u32 off, u8 v) { *(volatile u8 *)(g_mmio + off) = v; }

static inline void r32_set(u32 off, u32 bits) { w32(off, r32(off) | bits); }
static inline void r32_clr(u32 off, u32 bits) { w32(off, r32(off) & ~bits); }
static inline void w32_mask(u32 off, u32 mask, u32 val) {
    u32 sh = (u32)__builtin_ctz(mask);
    w32(off, (r32(off) & ~mask) | ((val << sh) & mask));
}
static inline void w8_mask(u32 off, u8 mask, u8 val) {
    u32 sh = (u32)__builtin_ctz((u32)mask);
    w8(off, (u8)((r8(off) & ~mask) | (((u32)val << sh) & mask)));
}

static inline u32 phy_r32(u32 addr) { return r32(RTW89_PHY_CR_BASE + addr); }
static inline void phy_w32(u32 addr, u32 val) { w32(RTW89_PHY_CR_BASE + addr, val); }
static inline void phy_w32_set(u32 addr, u32 bits) { r32_set(RTW89_PHY_CR_BASE + addr, bits); }
static inline void phy_w32_clr(u32 addr, u32 bits) { r32_clr(RTW89_PHY_CR_BASE + addr, bits); }
static inline void phy_w32_mask(u32 addr, u32 mask, u32 val) {
    w32_mask(RTW89_PHY_CR_BASE + addr, mask, val);
}

static inline u32 le32_at(const u8 *p) {
    return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24);
}

static bool poll_mask32(u32 off, u32 mask, u32 expect, u64 timeout_us, u32 *out_val) {
    u64 dl = timer_now_ns() + timeout_us * 1000ULL;
    for (;;) {
        u32 v = r32(off);
        if ((v & mask) == expect) {
            if (out_val) *out_val = v;
            return true;
        }
        if (timer_now_ns() >= dl) {
            if (out_val) *out_val = v;
            return false;
        }
        timer_busy_wait_us(50);
    }
}

static const char *rtw_chip_name(u16 pid) {
    switch (pid) {
    case 0xB851: return "Realtek RTL8851BE (WiFi 6, rtw89)";
    case 0xB852: return "Realtek RTL8852BE (WiFi 6, rtw89)";
    case 0xB85B: return "Realtek RTL8852BE-VS (WiFi 6, rtw89)";
    case 0x8852: return "Realtek RTL8852AE (WiFi 6, rtw89)";
    case 0xC852: return "Realtek RTL8852CE (WiFi 6E, rtw89)";
    default:     return "Realtek Wireless LAN (rtw89 family)";
    }
}

static const char *fwdl_sts_name(u32 sts) {
    switch (sts) {
    case RTW89_FWDL_INITIAL_STATE:    return "INITIAL";
    case RTW89_FWDL_ONGOING:          return "ONGOING";
    case RTW89_FWDL_CHECKSUM_FAIL:    return "CSUM_FAIL";
    case RTW89_FWDL_SECURITY_FAIL:    return "SEC_FAIL";
    case RTW89_FWDL_CV_NOT_MATCH:     return "CV_MISMATCH";
    case RTW89_FWDL_WCPU_FWDL_RDY:    return "FWDL_RDY";
    case RTW89_FWDL_WCPU_FW_INIT_RDY: return "WCPU_READY";
    default:                          return "RSVD";
    }
}

static void rtw89_mask_irqs(void) {
    w32(R_AX_PCIE_HIMR00, 0);
    w32(R_AX_PCIE_HIMR10, 0);
    w32(R_AX_PCIE_HISR00, 0xFFFFFFFFU);
    w32(R_AX_PCIE_HISR10, 0xFFFFFFFFU);
}

/* ---------- 1. RTL8851B Power-On Sequence ---------- */
static bool rtw8851b_pwr_on(void) {
    /* 1. Snapshot initial power control state */
    g_rtw.pw_ctrl_before = r32(R_AX_SYS_PW_CTRL);

    /* 2. Disable PCIe L2 LDO HCI gating and AUXCLK gate */
    r32_set(R_AX_SYS_SDIO_CTRL, B_AX_PCIE_DIS_L2_CTRL_LDO_HCI);
    r32_clr(R_AX_SYS_SDIO_CTRL, B_AX_PCIE_AUXCLK_GATE);
    g_rtw.sdio_ctrl_reg = r32(R_AX_SYS_SDIO_CTRL);

    /* 3. Unlock PMCR write mask so PMC register transitions take effect */
    r32_set(R_AX_PMC_DBG_CTRL2, B_AX_SYSON_DIS_PMCR_AX_WRMSK);
    g_rtw.pmc_dbg_reg = r32(R_AX_PMC_DBG_CTRL2);

    /* 4. Clear AFSM suspend, HPDN, and SWLPS; set SOPC power-down disable */
    r32_clr(R_AX_SYS_PW_CTRL, B_AX_AFSM_WLSUS_EN | B_AX_AFSM_PCIE_SUS_EN |
                              B_AX_APDM_HPDN | B_AX_APFM_SWLPS);
    r32_set(R_AX_SYS_PW_CTRL, B_AX_DIS_WLBT_PDNSUSEN_SOPC);

    /* 5. Disable WL/BT LPS enable for LOPC */
    r32_set(R_AX_WLLPS_CTRL, B_AX_DIS_WLBT_LPSEN_LOPC);

    /* 6. Hold BB in reset and keep EB2CORE isolation set prior to MAC power-on */
    w8(R_AX_SYS_FUNC_EN,
       (u8)(r8(R_AX_SYS_FUNC_EN) & ~(B_AX_FEN_BB_GLB_RSTN | B_AX_FEN_BBRSTB)));
    w16(R_AX_SYS_ISO_CTRL, (u16)(r16(R_AX_SYS_ISO_CTRL) | B_AX_ISO_EB2CORE));

    /* 7. Rising-edge trigger APFM_ONMAC if MAC power state != PWR_ACT (1) */
    u32 pwr_ste = r32(R_AX_IC_PWR_STATE);
    bool mac_rdy = (pwr_ste != 0xFFFFFFFFU) &&
                   (((pwr_ste & B_AX_WLMAC_PWR_STE_MASK) >> 8) == 1U);
    if (!mac_rdy) {
        if (r32(R_AX_SYS_PW_CTRL) & B_AX_APFM_ONMAC) {
            r32_clr(R_AX_SYS_PW_CTRL, B_AX_APFM_ONMAC);
            timer_busy_wait_us(1000);
        }
        r32_set(R_AX_SYS_PW_CTRL, B_AX_APFM_ONMAC);
        u64 dl = timer_now_ns() + 50000000ULL;
        for (;;) {
            u32 pw = r32(R_AX_SYS_PW_CTRL);
            pwr_ste = r32(R_AX_IC_PWR_STATE);
            if ((pw & B_AX_APFM_ONMAC) == 0 ||
                (pwr_ste != 0xFFFFFFFFU &&
                 (((pwr_ste & B_AX_WLMAC_PWR_STE_MASK) >> 8) == 1U))) {
                mac_rdy = true;
                break;
            }
            if (timer_now_ns() >= dl) break;
            timer_busy_wait_us(50);
        }
    }

    /* 8. Enable platform core, APB wrapper, and AXI DMA */
    r32_set(R_AX_PLATFORM_ENABLE, B_AX_PLATFORM_EN | B_AX_APB_WRAP_EN | B_AX_AXIDMA_EN);
    timer_busy_wait_us(500);

    /* 9. Record final power telemetry */
    g_rtw.pwr_state_reg = r32(R_AX_IC_PWR_STATE);
    g_rtw.pw_ctrl_reg = r32(R_AX_SYS_PW_CTRL);
    g_rtw.plat_en_reg = r32(R_AX_PLATFORM_ENABLE);
    g_rtw.pwr_ok = (g_rtw.pw_ctrl_reg != 0xFFFFFFFFU) &&
                   ((((g_rtw.pwr_state_reg & B_AX_WLMAC_PWR_STE_MASK) >> 8) == 1U) || mac_rdy) &&
                   ((g_rtw.plat_en_reg & B_AX_PLATFORM_EN) != 0);
    return g_rtw.pwr_ok;
}

/* ---------- 2. Physical & Logical EFUSE Decoder ---------- */
static bool efuse_read_byte(u32 addr, u8 *out) {
    for (int retry = 0; retry < 3; retry++) {
        u32 cmd = (addr & 0x7FFU) << B_AX_EF_ADDR_SHIFT;
        w32(R_AX_EFUSE_CTRL, cmd & ~B_AX_EF_RDY);
        u32 val = 0;
        if (poll_mask32(R_AX_EFUSE_CTRL, B_AX_EF_RDY, B_AX_EF_RDY, 5000, &val)) {
            *out = (u8)(val & B_AX_EF_DATA_MASK);
            return true;
        }
    }
    return false;
}

static bool mac_is_valid(const u8 mac[6]) {
    bool all_zero = true, all_ff = true;
    for (int i = 0; i < 6; i++) {
        if (mac[i] != 0x00) all_zero = false;
        if (mac[i] != 0xFF) all_ff = false;
    }
    if (all_zero || all_ff) return false;
    if (mac[0] & 0x01) return false; /* multicast bit */
    return true;
}

/* Pure decoder (also exercised directly by rtw89_selftest) */
static u32 rtw89_decode_logical_efuse(const u8 *phy, usize phy_len,
                                      usize sec_ctrl_size,
                                      u8 *log_out, usize log_len) {
    memset(log_out, 0xFF, log_len);
    if (phy_len <= sec_ctrl_size * 2) return 0;
    usize p = sec_ctrl_size;
    usize end = phy_len - sec_ctrl_size;
    u32 blocks = 0;
    while (p + 2 <= end) {
        u8 hdr1 = phy[p++];
        if (hdr1 == 0xFF) break;
        u8 hdr2 = phy[p++];
        if (hdr2 == 0xFF) break;

        u32 blk_idx = (u32)(((hdr2 & 0xF0U) >> 4) | ((hdr1 & 0x0FU) << 4));
        u8  word_en = hdr2 & 0x0FU;
        for (u32 w = 0; w < 4; w++) {
            if (word_en & (1U << w)) continue; /* bit=1 means word absent/skipped */
            if (p + 2 > end) return blocks;
            u32 loff = (blk_idx << 3) + (w << 1);
            if (loff + 1 < log_len) {
                log_out[loff] = phy[p];
                log_out[loff + 1] = phy[p + 1];
            }
            p += 2;
        }
        blocks++;
    }
    return blocks;
}

static void rtw89_efuse_read(void) {
    memset(g_efuse_phy, 0xFF, sizeof(g_efuse_phy));

    /* Enable eFuse power-cut rails (Linux rtw89_enable_efuse_pwr_cut_ddv)
     * Use 16-bit accesses on R_AX_SYS_ISO_CTRL (0x0000) to preserve R_AX_SYS_FUNC_EN (0x0002). */
    r32_set(R_AX_PMC_DBG_CTRL2, B_AX_SYSON_DIS_PMCR_AX_WRMSK);
    w16(R_AX_SYS_ISO_CTRL, (u16)(r16(R_AX_SYS_ISO_CTRL) | B_AX_PWC_EV2EF_B14));
    timer_busy_wait_us(1000);
    w16(R_AX_SYS_ISO_CTRL, (u16)(r16(R_AX_SYS_ISO_CTRL) | B_AX_PWC_EV2EF_B15));
    timer_busy_wait_us(1000);
    w16(R_AX_SYS_ISO_CTRL, (u16)(r16(R_AX_SYS_ISO_CTRL) & (u16)(~B_AX_ISO_EB2CORE)));
    timer_busy_wait_us(1000);

    /* Record isolation state (do NOT write R_AX_EFUSE_CTRL_1/0x0038 on RTL8851B;
     * Linux rtw89_switch_efuse_bank() only writes 0x0038 on RTL8852A). */
    g_rtw.iso_ctrl_reg = r16(R_AX_SYS_ISO_CTRL);
    g_rtw.efuse_nz_off = 0xFFFF;
    g_rtw.efuse_nz_val = 0xFF;
    g_rtw.efuse_ver_byte = 0xFF;

    bool ok = true;
    for (u32 addr = 0; addr < EFUSE_PHY_SIZE; addr++) {
        u8 b = 0xFF;
        if (!efuse_read_byte(addr, &b)) {
            if (addr == 0) {
                /* Diagnostic write of addr=1 to distinguish write-latching vs hardwired-zero */
                w32(R_AX_EFUSE_CTRL, (1U << B_AX_EF_ADDR_SHIFT) & ~B_AX_EF_RDY);
                timer_busy_wait_us(200);
            }
            ok = false;
            break;
        }
        g_efuse_phy[addr] = b;
        if (b != 0xFF && g_rtw.efuse_nz_off == 0xFFFF) {
            g_rtw.efuse_nz_off = (u16)addr;
            g_rtw.efuse_nz_val = b;
        }
    }

    if (ok) {
        (void)efuse_read_byte(0x5EA, &g_rtw.efuse_ver_byte);
        u8 adc_b = 0xFF;
        if (efuse_read_byte(0x5AF, &adc_b) && adc_b != 0xFF) {
            g_rtw.adc_td = adc_b & 0x1FU;
        } else {
            g_rtw.adc_td = 0x19;
        }
    } else {
        g_rtw.adc_td = 0x19;
    }

    g_rtw.efuse_ctrl_reg = r32(R_AX_EFUSE_CTRL);
    g_rtw.efuse_first4 = (u32)g_efuse_phy[0] |
                         ((u32)g_efuse_phy[1] << 8) |
                         ((u32)g_efuse_phy[2] << 16) |
                         ((u32)g_efuse_phy[3] << 24);
    g_rtw.efuse_p4 = (u32)g_efuse_phy[4] |
                     ((u32)g_efuse_phy[5] << 8) |
                     ((u32)g_efuse_phy[6] << 16) |
                     ((u32)g_efuse_phy[7] << 24);

    /* Disable eFuse power-cut rails cleanly in reverse order */
    w16(R_AX_SYS_ISO_CTRL, (u16)(r16(R_AX_SYS_ISO_CTRL) | B_AX_ISO_EB2CORE));
    timer_busy_wait_us(1000);
    w16(R_AX_SYS_ISO_CTRL, (u16)(r16(R_AX_SYS_ISO_CTRL) & (u16)(~B_AX_PWC_EV2EF_B15)));
    timer_busy_wait_us(1000);
    w16(R_AX_SYS_ISO_CTRL, (u16)(r16(R_AX_SYS_ISO_CTRL) & (u16)(~B_AX_PWC_EV2EF_B14)));
    timer_busy_wait_us(1000);

    g_rtw.efuse_ok = ok;
    if (!ok) return;

    g_rtw.efuse_blocks = rtw89_decode_logical_efuse(g_efuse_phy, EFUSE_PHY_SIZE,
                                                    RTL8851B_EFUSE_SEC_CTRL_SIZE,
                                                    g_efuse_log, EFUSE_LOG_SIZE);
    g_rtw.rfe_type = (g_efuse_log[RTL8851B_EFUSE_RFE_OFF] != 0xFF)
                     ? g_efuse_log[RTL8851B_EFUSE_RFE_OFF] : 1;
    g_rtw.xtal_k = g_efuse_log[RTL8851B_EFUSE_XTAL_K_OFF];
    if (RTL8851BE_EFUSE_MAC_OFF + 6 <= EFUSE_LOG_SIZE) {
        memcpy(g_rtw.mac, &g_efuse_log[RTL8851BE_EFUSE_MAC_OFF], 6);
        g_rtw.mac_valid = mac_is_valid(g_rtw.mac);
    }
    if (!g_rtw.mac_valid && RTL8851BE_EFUSE_MAC_ALT + 6 <= EFUSE_LOG_SIZE) {
        memcpy(g_rtw.mac, &g_efuse_log[RTL8851BE_EFUSE_MAC_ALT], 6);
        g_rtw.mac_valid = mac_is_valid(g_rtw.mac);
    }
}

/* ---------- 3. DMAC/HCI/HFC Pre-Init & Safe CH12-Only 32-bit DMA Ring Setup ---------- */
static void rtw8851b_dmac_pre_init(void) {
    /* 1. Enable HCI TX/RX DMA (Linux rtw89_mac_ctrl_hci_dma_trx(true)) */
    r32_set(R_AX_HCI_FUNC_EN, B_AX_HCI_TXDMA_EN | B_AX_HCI_RXDMA_EN);

    /* 2. Enable DMAC core functional blocks (rtw89_mac_hci_func_en_ax) */
    w32(R_AX_DMAC_FUNC_EN,
        B_AX_MAC_FUNC_EN | B_AX_DMAC_FUNC_EN | B_AX_DISPATCHER_EN |
        B_AX_PKT_BUF_EN);

    /* 3. Enable DMAC dispatcher + RTL8851B AXIDMA clocks (rtw89_mac_dmac_func_pre_en_ax) */
    w32(R_AX_DMAC_CLK_EN, B_AX_DISPATCHER_CLK_EN | B_AX_AXIDMA_CLK_EN);

    /* 4. DLE init for RTW89_QTA_DLFW with ext_mode = RTW89_QTA_SCC */
    r32_clr(R_AX_DMAC_FUNC_EN, B_AX_DLE_WDE_EN | B_AX_DLE_PLE_EN);
    r32_set(R_AX_DMAC_CLK_EN, B_AX_DLE_WDE_CLK_EN | B_AX_DLE_PLE_CLK_EN | B_AX_AXIDMA_CLK_EN);

    /* wde_size9 = {RTW89_WDE_PG_64, 0, 1024} -> page_sel=0, start_bound=0, free_pg=0 */
    w32(R_AX_WDE_PKTBUF_CFG,
        r32(R_AX_WDE_PKTBUF_CFG) & ~(B_AX_WDE_PAGE_SEL_MASK |
                                     B_AX_WDE_START_BOUND_MASK |
                                     B_AX_WDE_FREE_PAGE_NUM_MASK));
    /* ple_size8 = {RTW89_PLE_PG_128, 64, 960}, bound = (1024*64)/8192 = 8 */
    u32 ple_cfg = r32(R_AX_PLE_PKTBUF_CFG);
    ple_cfg &= ~(B_AX_PLE_PAGE_SEL_MASK | B_AX_PLE_START_BOUND_MASK |
                 B_AX_PLE_FREE_PAGE_NUM_MASK);
    ple_cfg |= (1U << 0) | (8U << 8) | (64U << 16);
    w32(R_AX_PLE_PKTBUF_CFG, ple_cfg);

    /* wde_qt4 = {0, 0, 0, 0}, ext_wde_min_qt_wcpu = 48 (from wde_qt6) */
    w32(R_AX_WDE_QTA0_CFG, 0);
    w32(R_AX_WDE_QTA1_CFG, 48U);
    w32(R_AX_WDE_QTA3_CFG, 0);
    w32(R_AX_WDE_QTA4_CFG, 0);

    /* ple_qt13 = {0, 0, 16, 48, 0, 0, 0, 0, 0, 0, 0} */
    w32(R_AX_PLE_QTA0_CFG, 0);
    w32(R_AX_PLE_QTA1_CFG, 0);
    w32(R_AX_PLE_QTA2_CFG, (16U << 16) | 16U);
    w32(R_AX_PLE_QTA3_CFG, (48U << 16) | 48U);
    w32(R_AX_PLE_QTA4_CFG, 0);
    w32(R_AX_PLE_QTA5_CFG, 0);
    w32(R_AX_PLE_QTA6_CFG, 0);
    w32(R_AX_PLE_QTA7_CFG, 0);
    w32(R_AX_PLE_QTA8_CFG, 0);
    w32(R_AX_PLE_QTA9_CFG, 0);
    w32(R_AX_PLE_QTA10_CFG, 0);

    r32_set(R_AX_DMAC_FUNC_EN, B_AX_DLE_WDE_EN | B_AX_DLE_PLE_EN);

    (void)poll_mask32(R_AX_WDE_INI_STATUS, WDE_MGN_INI_RDY,
                      WDE_MGN_INI_RDY, 20000, &g_rtw.wde_ini_reg);
    (void)poll_mask32(R_AX_PLE_INI_STATUS, PLE_MGN_INI_RDY,
                      PLE_MGN_INI_RDY, 20000, &g_rtw.ple_ini_reg);
    g_rtw.dmac_en_reg = r32(R_AX_DMAC_FUNC_EN);

    /* 5. Configure HFC for CH12 (rtw89_mac_hfc_init(true, false, true), h2c_prec=40, h2c_full_cond=0) */
    r32_clr(R_AX_HCI_FC_CTRL, B_AX_HCI_FC_EN | B_AX_HCI_FC_CH12_EN);
    w32(R_AX_CH_PAGE_CTRL, (40U << 16) & B_AX_PREC_PAGE_CH12_MASK);
    r32_clr(R_AX_HCI_FC_CTRL, B_AX_HCI_FC_CH12_FULL_COND_MASK);
    r32_set(R_AX_HCI_FC_CTRL, B_AX_HCI_FC_CH12_EN);
}

static bool rtw89_ch12_init(void) {
    if (!g_ch12_bd_phys)  g_ch12_bd_phys  = pmm_alloc_zero_below(0x100000000ULL);
    if (!g_ch12_buf_phys) g_ch12_buf_phys = pmm_alloc_zero_below(0x100000000ULL);
    if (!g_ch12_bd_phys || !g_ch12_buf_phys) return false;

    rtw89_mask_irqs();

    /* PCIe wake / LDO / debug / keep-reg sequence (rtw89_pci_ops_mac_pre_init_ax) */
    r32_clr(R_AX_PCIE_PS_CTRL, B_AX_L1OFF_PWR_OFF_EN);
    r32_clr(R_AX_SYS_PW_CTRL, B_AX_PSUS_OFF_CAPC_EN);
    r32_set(R_AX_SYS_SDIO_CTRL, B_AX_PCIE_DIS_L2_CTRL_LDO_HCI);
    r32_clr(R_AX_SYS_SDIO_CTRL, B_AX_PCIE_DIS_WLSUS_AFT_PDN);
    r32_set(R_AX_HCI_OPT_CTRL, BIT_WAKE_CTRL);
    r32_clr(R_AX_PCIE_EXP_CTRL, B_AX_SIC_EN_FORCE_CLKREQ);

    u32 lbc = (r32(R_AX_LBC_WATCHDOG) & ~B_AX_LBC_TIMER_MASK) |
              (8U << 4) | B_AX_LBC_FLAG | B_AX_LBC_EN;
    w32(R_AX_LBC_WATCHDOG, lbc);

    r32_set(R_AX_PCIE_DBG_CTRL, B_AX_ASFF_FULL_NO_STK | B_AX_EN_STUCK_DBG);
    w32(R_AX_PCIE_EXP_CTRL,
        (r32(R_AX_PCIE_EXP_CTRL) & ~(B_AX_ASFF_FULL_NO_STK | B_AX_EN_STUCK_DBG)) |
        B_AX_EN_STUCK_DBG);
    r32_set(R_AX_PCIE_INIT_CFG1, B_AX_PCIE_TXRST_KEEP_REG | B_AX_PCIE_RXRST_KEEP_REG);

    /* Stop WPDMA + PCIe IO + TX/RX HCI cleanly */
    r32_set(R_AX_PCIE_DMA_STOP1, B_AX_STOP_WPDMA | B_AX_STOP_PCIEIO);
    r32_clr(R_AX_PCIE_INIT_CFG1, B_AX_TXHCI_EN | B_AX_RXHCI_EN);
    timer_busy_wait_us(200);

    /* Clear all AX TX/RX BD pointers */
    r32_set(R_AX_TXBD_RWPTR_CLR1, B_AX_CLR_TXBD_V1_MASK);
    r32_set(R_AX_RXBD_RWPTR_CLR, B_AX_CLR_RXQ_IDX | B_AX_CLR_RPQ_IDX);

    /* rtw89_pci_mode_op() for RTL8851BE */
    u32 cfg1 = r32(R_AX_PCIE_INIT_CFG1);
    cfg1 &= ~(B_AX_RXBD_MODE | B_AX_PCIE_MAX_TXDMA_MASK | B_AX_PCIE_MAX_RXDMA_MASK);
    cfg1 |= (7U << 8) | (3U << 14) | B_AX_LATENCY_CONTROL;
    w32(R_AX_PCIE_INIT_CFG1, cfg1);

    w32(R_AX_PCIE_EXP_CTRL,
        (r32(R_AX_PCIE_EXP_CTRL) & ~B_AX_MAX_TAG_NUM_MASK) | (7U << 16));
    w32(R_AX_PCIE_INIT_CFG2,
        (r32(R_AX_PCIE_INIT_CFG2) & ~(B_AX_WD_ITVL_IDLE | B_AX_WD_ITVL_ACT)) |
        (1U << 24) | (1U << 16));
    r32_set(R_AX_TX_ADDRESS_INFO_MODE_SETTING, B_AX_HOST_ADDR_INFO_8B_SEL);
    r32_clr(R_AX_PKTIN_SETTING, B_AX_WD_ADDR_INFO_LENGTH);

    /* Program CH12 ring registers BEFORE triggering B_AX_RST_BDRAM */
    w16(R_AX_CH12_TXBD_NUM, CH12_BD_COUNT);
    w32(R_AX_CH12_BDRAM_CTRL,
        (CH12_BDRAM_SIDX << 0) | (CH12_BDRAM_MAX << 8) | (CH12_BDRAM_MIN << 16));
    w32(R_AX_CH12_TXBD_DESA_L, (u32)(g_ch12_bd_phys & 0xFFFFFFFFULL));
    w32(R_AX_CH12_TXBD_DESA_H, 0);
    w16(R_AX_CH12_TXBD_IDX, 0);

    /* Latch BDRAM into hardware and wait for self-clear */
    r32_set(R_AX_PCIE_INIT_CFG1, B_AX_RST_BDRAM);
    (void)poll_mask32(R_AX_PCIE_INIT_CFG1, B_AX_RST_BDRAM, 0, 2000, NULL);

    /* Disable all regular TX channels, enable CH12 + PCIe IO + TXHCI (keep STOP_WPDMA=1, RXHCI=0) */
    r32_set(R_AX_PCIE_DMA_STOP1, B_AX_TX_STOP1_MASK_V1);
    r32_clr(R_AX_PCIE_DMA_STOP1, B_AX_STOP_CH12 | B_AX_STOP_PCIEIO);
    r32_set(R_AX_PCIE_INIT_CFG1, B_AX_TXHCI_EN);
    g_ch12_host_idx = 0;

    g_rtw.ch12_bdram_reg = r32(R_AX_CH12_BDRAM_CTRL);
    g_rtw.ch12_cfg1_reg  = r32(R_AX_PCIE_INIT_CFG1);
    g_rtw.ch12_stop1_reg = r32(R_AX_PCIE_DMA_STOP1);
    g_rtw.ch12_idx_reg   = r32(R_AX_CH12_TXBD_IDX);
    g_rtw.dbg_err_reg    = r32(R_AX_DBG_ERR_FLAG);
    g_rtw.dma_busy1_reg  = r32(R_AX_PCIE_DMA_BUSY1);
    g_rtw.dma_ok = true;
    return true;
}

static void rtw89_dma_stop_all(void) {
    r32_set(R_AX_PCIE_DMA_STOP1, B_AX_TX_STOP1_MASK_V1 | B_AX_STOP_WPDMA | B_AX_STOP_PCIEIO);
    r32_clr(R_AX_PCIE_INIT_CFG1, B_AX_TXHCI_EN | B_AX_RXHCI_EN);
    r32_clr(R_AX_HCI_OPT_CTRL, BIT_WAKE_CTRL);
    rtw89_mask_irqs();
}

/* ---------- 4. MFW & Firmware Header Parser ---------- */
static bool rtw89_parse_fw_image(const u8 *blob, usize blob_len, u8 chip_cv, Rtw89ParsedFw *out) {
    memset(out, 0, sizeof(*out));
    if (!blob || blob_len < RTW89_FW_HDR_SIZE) return false;

    const u8 *img = blob;
    usize img_len = blob_len;

    if (blob[0] == RTW89_MFW_SIG) {
        if (blob_len < sizeof(Rtw89MfwHdr)) return false;
        const Rtw89MfwHdr *mfw = (const Rtw89MfwHdr *)blob;
        u32 nr = mfw->fw_nr;
        if (nr == 0 || sizeof(Rtw89MfwHdr) + (usize)nr * sizeof(Rtw89MfwInfo) > blob_len) {
            return false;
        }
        const Rtw89MfwInfo *infos = (const Rtw89MfwInfo *)(blob + sizeof(Rtw89MfwHdr));
        i32 pick = -1;
        i32 pick_cv = -1;
        i32 fallback = -1;
        for (u32 i = 0; i < nr; i++) {
            u8 t = infos[i].type;
            if (t != RTW89_FW_NORMAL_CE && t != RTW89_FW_NORMAL) continue;
            if (fallback < 0) fallback = (i32)i;
            if (infos[i].cv == chip_cv && infos[i].mp == 0) {
                if (t == RTW89_FW_NORMAL_CE) { pick = (i32)i; break; }
                if (pick_cv < 0) pick_cv = (i32)i;
            }
        }
        if (pick < 0) pick = (pick_cv >= 0) ? pick_cv : fallback;
        if (pick < 0) return false;

        u32 shift = infos[pick].shift;
        u32 sz = infos[pick].size;
        if ((usize)shift + (usize)sz > blob_len || sz < RTW89_FW_HDR_SIZE) return false;
        img = blob + shift;
        img_len = sz;
    }

    u32 w1 = le32_at(img + 4);
    u32 w6 = le32_at(img + 24);
    u32 w7 = le32_at(img + 28);

    out->major = (u8)(w1 & 0xFF);
    out->minor = (u8)((w1 >> 8) & 0xFF);
    out->sub   = (u8)((w1 >> 16) & 0xFF);
    out->idx   = (u8)((w1 >> 24) & 0xFF);

    u32 sec_num = (w6 >> 8) & 0xFFU;
    bool dyn_hdr = ((w7 >> 16) & 1U) != 0;
    if (sec_num == 0 || sec_num > MAX_FW_SECTIONS) return false;

    u32 base_hdr_len = RTW89_FW_HDR_SIZE + sec_num * RTW89_FW_SEC_HDR_SIZE;
    if (base_hdr_len > img_len) return false;

    u32 total_hdr_len = base_hdr_len;
    if (dyn_hdr) {
        if (base_hdr_len + 8 > img_len) return false;
        u32 dyn_len = le32_at(img + base_hdr_len);
        if (dyn_len > img_len - base_hdr_len) return false;
        total_hdr_len += dyn_len;
    }

    usize cur_off = total_hdr_len;
    for (u32 i = 0; i < sec_num; i++) {
        const u8 *sh = img + RTW89_FW_HDR_SIZE + i * RTW89_FW_SEC_HDR_SIZE;
        u32 sw0 = le32_at(sh + 0);
        u32 sw1 = le32_at(sh + 4);
        u32 ssz = sw1 & 0x00FFFFFFU;
        if (cur_off + ssz > img_len) return false;
        out->secs[i].dl_addr  = sw0;
        out->secs[i].size     = ssz;
        out->secs[i].type     = (u8)((sw1 >> 24) & 0x0FU);
        out->secs[i].checksum = ((sw1 >> 28) & 1U) != 0;
        out->secs[i].data     = img + cur_off;
        cur_off += ssz;
    }

    out->sec_count = sec_num;
    out->base_hdr_len = base_hdr_len;
    out->hdr_len = total_hdr_len;
    out->hdr_ptr = img;
    out->valid = true;
    return true;
}

/* ---------- 5. WCPU Reset & CH12 Firmware Download ---------- */
static void rtw89_mac_disable_cpu(void) {
    r32_clr(R_AX_PLATFORM_ENABLE, B_AX_WCPU_EN);
    r32_clr(R_AX_WCPU_FW_CTRL, B_AX_WCPU_FWDL_EN | B_AX_H2C_PATH_RDY | B_AX_FWDL_PATH_RDY);
    r32_clr(R_AX_SYS_CLK_CTRL, B_AX_CPU_CLK_EN);
    r32_clr(R_AX_PLATFORM_ENABLE, B_AX_APB_WRAP_EN);
    r32_set(R_AX_PLATFORM_ENABLE, B_AX_APB_WRAP_EN);
    r32_clr(R_AX_PLATFORM_ENABLE, B_AX_PLATFORM_EN);
    r32_set(R_AX_PLATFORM_ENABLE, B_AX_PLATFORM_EN);
}

static void rtw89_mac_enable_cpu(u8 boot_reason, bool dlfw) {
    w32(R_AX_UDM1, 0);
    w32(R_AX_UDM2, 0);
    w32(R_AX_HALT_H2C_CTRL, 0);
    w32(R_AX_HALT_C2H_CTRL, 0);
    w32(R_AX_HALT_H2C, 0);
    w32(R_AX_HALT_C2H, 0);
    r32_set(R_AX_SYS_CLK_CTRL, B_AX_CPU_CLK_EN);

    u32 fw_ctrl = r32(R_AX_WCPU_FW_CTRL);
    fw_ctrl &= ~(B_AX_WCPU_FWDL_EN | B_AX_H2C_PATH_RDY | B_AX_FWDL_PATH_RDY |
                 B_AX_WCPU_FWDL_STS_MASK);
    if (dlfw) fw_ctrl |= B_AX_WCPU_FWDL_EN;
    w32(R_AX_WCPU_FW_CTRL, fw_ctrl);

    w32(R_AX_SEC_CTRL,
        (r32(R_AX_SEC_CTRL) & ~B_AX_SEC_IDMEM_SIZE_CONFIG_MASK) | (2U << 16));

    u8 br = (u8)((r8(R_AX_BOOT_REASON) & ~0x07U) | (boot_reason & 0x07U));
    w8(R_AX_BOOT_REASON, br);
    r32_set(R_AX_PLATFORM_ENABLE, B_AX_WCPU_EN);
}

static void rtw89_fill_fwcmd_txwd(u8 *dst, usize payload_len, bool fwdl) {
    memset(dst, 0, RTW89_TXWD_BODY_SIZE);
    u32 dw0 = (RTW89_DMA_H2C << 16) | (fwdl ? (1U << 20) : 0U);
    u32 dw2 = (u32)(payload_len & 0x3FFFU);
    dst[0]  = (u8)(dw0 & 0xFF);
    dst[1]  = (u8)((dw0 >> 8) & 0xFF);
    dst[2]  = (u8)((dw0 >> 16) & 0xFF);
    dst[3]  = (u8)((dw0 >> 24) & 0xFF);
    dst[8]  = (u8)(dw2 & 0xFF);
    dst[9]  = (u8)((dw2 >> 8) & 0xFF);
    dst[10] = (u8)((dw2 >> 16) & 0xFF);
    dst[11] = (u8)((dw2 >> 24) & 0xFF);
}

static bool ch12_send_pkt(const u8 *data, usize len, bool fwdl) {
    if (len == 0 || RTW89_TXWD_BODY_SIZE + len > PAGE_SIZE) return false;
    u8 *stage = (u8 *)phys_to_virt(g_ch12_buf_phys);
    rtw89_fill_fwcmd_txwd(stage, len, fwdl);
    memcpy(stage + RTW89_TXWD_BODY_SIZE, data, len);

    Rtw89TxBd32 *bds = (Rtw89TxBd32 *)phys_to_virt(g_ch12_bd_phys);
    u16 idx = g_ch12_host_idx;
    bds[idx].length = (u16)(RTW89_TXWD_BODY_SIZE + len);
    bds[idx].option = RTW89_PCI_TXBD_OPTION_LS;
    bds[idx].dma    = (u32)g_ch12_buf_phys;
    __asm__ volatile("mfence" ::: "memory");

    u16 next = (u16)((idx + 1) % CH12_BD_COUNT);
    g_ch12_host_idx = next;
    w16(R_AX_CH12_TXBD_IDX, (u16)(next & 0x0FFFU));

    u64 dl = timer_now_ns() + 50000000ULL;
    for (;;) {
        u32 idx_val = r32(R_AX_CH12_TXBD_IDX);
        u16 hw_idx = (u16)((idx_val >> 16) & 0x0FFFU);
        g_rtw.ch12_idx_reg = idx_val;
        if (hw_idx == next) return true;
        if (timer_now_ns() >= dl) {
            g_rtw.ch12_cfg1_reg  = r32(R_AX_PCIE_INIT_CFG1);
            g_rtw.ch12_stop1_reg = r32(R_AX_PCIE_DMA_STOP1);
            g_rtw.dbg_err_reg    = r32(R_AX_DBG_ERR_FLAG);
            g_rtw.dma_busy1_reg  = r32(R_AX_PCIE_DMA_BUSY1);
            return false;
        }
        timer_busy_wait_us(50);
    }
}

static bool rtw89_fw_download(const Rtw89ParsedFw *fw) {
    if (!g_rtw.dma_ok || !fw->valid) return false;

    g_rtw.fwdl_pkts_sent = 0;
    g_rtw.fw_ctrl_pre = 0;
    g_rtw.fw_ctrl_hdr = 0;

    rtw89_mac_disable_cpu();
    rtw89_mac_enable_cpu(0, true);

    /* Wait for B_AX_H2C_PATH_RDY BEFORE sending FWHDR_DL (Linux fwdl_check_path_ready(true)) */
    u32 val = 0;
    bool h2c_rdy = poll_mask32(R_AX_WCPU_FW_CTRL, B_AX_H2C_PATH_RDY,
                               B_AX_H2C_PATH_RDY, 50000, &val);
    g_rtw.fw_ctrl_pre = val;
    g_rtw.fw_ctrl_reg = val;
    g_rtw.fwdl_sts = (val & B_AX_WCPU_FWDL_STS_MASK) >> B_AX_WCPU_FWDL_STS_SHIFT;
    if (!h2c_rdy) {
        strncpy(g_rtw.status, "WCPU H2C path timeout", sizeof(g_rtw.status) - 1);
        return false;
    }

    /* Send base firmware header ONLY (excluding host-only dyn_hdr) */
    if (8 + fw->base_hdr_len > sizeof(g_hdr_pkt)) {
        strncpy(g_rtw.status, "FW header too large", sizeof(g_rtw.status) - 1);
        return false;
    }
    u32 total_len = (u32)(8 + fw->base_hdr_len);
    u32 h0 = ((u32)(H2C_CAT_MAC & 0x03U) << 0) |
             ((u32)(H2C_CL_MAC_FWDL & 0x3FU) << 2) |
             ((u32)(H2C_FUNC_MAC_FWHDR_DL & 0xFFU) << 8) |
             ((u32)(FWCMD_TYPE_H2C & 0x0FU) << 16) |
             ((u32)g_h2c_seq++ << 24);
    u32 h1 = total_len & 0x3FFFU;
    g_hdr_pkt[0] = (u8)(h0 & 0xFF); g_hdr_pkt[1] = (u8)(h0 >> 8);
    g_hdr_pkt[2] = (u8)(h0 >> 16);  g_hdr_pkt[3] = (u8)(h0 >> 24);
    g_hdr_pkt[4] = (u8)(h1 & 0xFF); g_hdr_pkt[5] = (u8)(h1 >> 8);
    g_hdr_pkt[6] = (u8)(h1 >> 16);  g_hdr_pkt[7] = (u8)(h1 >> 24);
    memcpy(g_hdr_pkt + 8, fw->hdr_ptr, fw->base_hdr_len);
    if (!ch12_send_pkt(g_hdr_pkt, total_len, false)) {
        strncpy(g_rtw.status, "CH12 TX timeout sending FW header", sizeof(g_rtw.status) - 1);
        return false;
    }
    g_rtw.fwdl_pkts_sent++;

    /* Wait for B_AX_FWDL_PATH_RDY AFTER sending FWHDR_DL (Linux fwdl_check_path_ready(false)) */
    bool fwdl_rdy = poll_mask32(R_AX_WCPU_FW_CTRL, B_AX_FWDL_PATH_RDY,
                                B_AX_FWDL_PATH_RDY, 50000, &val);
    g_rtw.fw_ctrl_hdr = val;
    g_rtw.fw_ctrl_reg = val;
    g_rtw.fwdl_sts = (val & B_AX_WCPU_FWDL_STS_MASK) >> B_AX_WCPU_FWDL_STS_SHIFT;
    if (!fwdl_rdy) {
        strncpy(g_rtw.status, "FWDL path timeout after FWHDR", sizeof(g_rtw.status) - 1);
        return false;
    }
    w32(R_AX_HALT_H2C_CTRL, 0);
    w32(R_AX_HALT_C2H_CTRL, 0);

    for (u32 s = 0; s < fw->sec_count; s++) {
        const Rtw89ParsedSec *sec = &fw->secs[s];
        u32 off = 0;
        while (off < sec->size) {
            u32 chunk = sec->size - off;
            if (chunk > FWDL_SECTION_PER_PKT_LEN) chunk = FWDL_SECTION_PER_PKT_LEN;
            if (!ch12_send_pkt(sec->data + off, chunk, true)) {
                strncpy(g_rtw.status, "CH12 TX timeout streaming FW section", sizeof(g_rtw.status) - 1);
                return false;
            }
            g_rtw.fwdl_pkts_sent++;
            off += chunk;
        }
    }

    timer_busy_wait_us(5000);

    bool ready = poll_mask32(R_AX_WCPU_FW_CTRL,
                             B_AX_H2C_PATH_RDY | B_AX_WCPU_FWDL_STS_MASK,
                             B_AX_H2C_PATH_RDY | (RTW89_FWDL_WCPU_FW_INIT_RDY << B_AX_WCPU_FWDL_STS_SHIFT),
                             500000, &val);
    g_rtw.fw_ctrl_reg = val;
    g_rtw.fwdl_sts = (val & B_AX_WCPU_FWDL_STS_MASK) >> B_AX_WCPU_FWDL_STS_SHIFT;
    g_rtw.fwdl_ok = ready;
    if (ready) {
        strncpy(g_rtw.status, "WCPU firmware READY (Stage 1 complete)", sizeof(g_rtw.status) - 1);
    } else {
        strncpy(g_rtw.status, "FW sent - WCPU did not reach READY", sizeof(g_rtw.status) - 1);
    }
    return ready;
}

/* ---------- 6. Stage 2: MAC/BB/RF, Polled RXQ/RPQ/TX DMA, H2C/C2H, 2.4 GHz Scan ---------- */
static bool rtw89_xtal_si_write(u8 offset, u8 val, u8 mask) {
    u32 cmd = ((u32)offset << 0) |
              ((u32)val << 8) |
              ((u32)mask << 16) |
              B_AX_WL_XTAL_SI_CMD_POLL; /* mode 0 = normal write */
    w32(R_AX_WLAN_XTAL_SI_CTRL, cmd);
    return poll_mask32(R_AX_WLAN_XTAL_SI_CTRL, B_AX_WL_XTAL_SI_CMD_POLL, 0, 50000, NULL);
}

static bool rtw89_mac_write_lte(u32 offset, u32 val) {
    u64 dl = timer_now_ns() + 50000000ULL;
    while ((r8(R_AX_LTE_CTRL + 3) & (1U << 5)) == 0) {
        if (timer_now_ns() >= dl) return false;
        timer_busy_wait_us(50);
    }
    w32(R_AX_LTE_WDATA, val);
    w32(R_AX_LTE_CTRL, 0xC00F0000U | offset);
    return true;
}

static bool rf_wait_swsi_idle(void) {
    u64 dl = timer_now_ns() + 200000ULL;
    for (;;) {
        u32 v = phy_r32(R_SWSI_V1);
        if ((v & ((1U << 24) | (1U << 25))) == 0) return true;
        if (timer_now_ns() >= dl) return false;
        timer_busy_wait_us(1);
    }
}

static u32 rf_read(u32 addr, u32 mask) {
    mask &= RFREG_MASK;
    if (!mask) return 0;
    if (addr & (1U << 16)) {
        u32 direct = R_RF_DIRECT_BASE_A + ((addr & 0xFFU) << 2);
        return (phy_r32(direct) & mask) >> __builtin_ctz(mask);
    }
    if (!rf_wait_swsi_idle()) return 0xFFFFFFFFU;
    phy_w32_mask(R_SWSI_READ_ADDR_V1, 0x7FFU, addr & 0xFFU);
    timer_busy_wait_us(2);
    u64 dl = timer_now_ns() + 200000ULL;
    while ((phy_r32(R_SWSI_V1) & (1U << 26)) == 0) {
        if (timer_now_ns() >= dl) return 0xFFFFFFFFU;
        timer_busy_wait_us(1);
    }
    return (phy_r32(R_SWSI_V1) & mask) >> __builtin_ctz(mask);
}

static bool rf_write(u32 addr, u32 mask, u32 data) {
    mask &= RFREG_MASK;
    data &= RFREG_MASK;
    if (!mask) return true;
    if (addr & (1U << 16)) {
        u32 direct = R_RF_DIRECT_BASE_A + ((addr & 0xFFU) << 2);
        phy_w32_mask(direct, mask, data);
        timer_busy_wait_us(1);
        return true;
    }
    if (!rf_wait_swsi_idle()) return false;
    u32 b_msk_en = 0;
    if (mask != RFREG_MASK) {
        b_msk_en = 1U << 31;
        phy_w32_mask(R_SWSI_BIT_MASK_V1, RFREG_MASK, mask);
        data = (data << __builtin_ctz(mask)) & RFREG_MASK;
    }
    u32 val = b_msk_en | ((addr & 0xFFU) << 20) | data;
    phy_w32(R_SWSI_DATA_V1, val);
    return true;
}

static void rtw89_stage2_fail(u8 step, const char *msg) {
    g_rtw.stage2_step = step;
    g_rtw.stage2_ok = false;
    strncpy(g_rtw.stage2_err, msg, sizeof(g_rtw.stage2_err) - 1);
    g_rtw.stage2_err[sizeof(g_rtw.stage2_err) - 1] = 0;
    strncpy(g_rtw.status, msg, sizeof(g_rtw.status) - 1);
}

static bool rtw89_send_h2c(u8 cat, u8 cls, u8 func, bool rack, bool dack,
                           const u8 *payload, usize len) {
    if (8 + len > sizeof(g_hdr_pkt)) return false;
    u32 total_len = (u32)(8 + len);
    u32 h0 = ((u32)(cat & 0x03U) << 0) |
             ((u32)(cls & 0x3FU) << 2) |
             ((u32)(func & 0xFFU) << 8) |
             ((u32)(FWCMD_TYPE_H2C & 0x0FU) << 16) |
             ((u32)g_h2c_seq++ << 24);
    u32 h1 = (total_len & 0x3FFFU) |
             (rack ? H2C_HDR_REC_ACK : 0U) |
             (dack ? H2C_HDR_DONE_ACK : 0U);
    g_hdr_pkt[0] = (u8)(h0 & 0xFF); g_hdr_pkt[1] = (u8)(h0 >> 8);
    g_hdr_pkt[2] = (u8)(h0 >> 16);  g_hdr_pkt[3] = (u8)(h0 >> 24);
    g_hdr_pkt[4] = (u8)(h1 & 0xFF); g_hdr_pkt[5] = (u8)(h1 >> 8);
    g_hdr_pkt[6] = (u8)(h1 >> 16);  g_hdr_pkt[7] = (u8)(h1 >> 24);
    if (len > 0 && payload) memcpy(g_hdr_pkt + 8, payload, len);
    return ch12_send_pkt(g_hdr_pkt, total_len, false);
}

static void rtw8851b_mac_enable_bb_rf(void) {
    w8(R_AX_SYS_FUNC_EN,
       (u8)(r8(R_AX_SYS_FUNC_EN) | B_AX_FEN_BBRSTB | B_AX_FEN_BB_GLB_RSTN));
    r32_set(R_AX_WLRF_CTRL, B_AX_AFC_AFEDIG);
    r32_clr(R_AX_WLRF_CTRL, B_AX_AFC_AFEDIG);
    r32_set(R_AX_WLRF_CTRL, B_AX_AFC_AFEDIG);
    (void)rtw89_xtal_si_write(0x80, 0xC7, 0xFF);
    (void)rtw89_xtal_si_write(0x81, 0xC7, 0xFF);
    w8(R_AX_PHYREG_SET, PHYREG_SET_XYN_CYCLE);
}

static void rtw8851b_mac_disable_bb_rf(void) {
    r32_clr(R_AX_WLRF_CTRL, B_AX_AFC_AFEDIG);
    w8(R_AX_SYS_FUNC_EN,
       (u8)(r8(R_AX_SYS_FUNC_EN) & (u8)(~(B_AX_FEN_BBRSTB | B_AX_FEN_BB_GLB_RSTN))));
    (void)rtw89_xtal_si_write(0x80, 0x00, 0x07);
    (void)rtw89_xtal_si_write(0x81, 0x00, 0x07);
}

static void rtw8851b_analog_rf_pwr(void) {
    r32_clr(R_AX_WLAN_XTAL_SI_CONFIG, B_AX_XTAL_SI_ADDR_NOT_CHK);
    (void)rtw89_xtal_si_write(0x90, 0x04, 0x04);
    (void)rtw89_xtal_si_write(0x90, 0x08, 0x08);
    (void)rtw89_xtal_si_write(0x90, 0x00, 0x10);
    (void)rtw89_xtal_si_write(0x90, 0x01, 0x01);
    (void)rtw89_xtal_si_write(0x90, 0x02, 0x02);
    (void)rtw89_xtal_si_write(0x90, 0x00, 0x80);
    (void)rtw89_xtal_si_write(0xA1, 0x00, 0x02);
    (void)rtw89_xtal_si_write(0x24, 0x00, 0x70);
    (void)rtw89_xtal_si_write(0x26, 0x00, 0x0F);
    (void)rtw89_xtal_si_write(0x15, 0x00, 0x10);
}

static void rtw89_stage2_mac_sys_init(void) {
    /* dmac_func_en_ax */
    w32(R_AX_DMAC_FUNC_EN,
        (1U << 31) | (1U << 30) | (1U << 29) | (1U << 28) | (1U << 27) |
        (1U << 25) | (1U << 24) | (1U << 22) | (1U << 21) | (1U << 20) |
        (1U << 19) | (1U << 18) | (1U << 17) | (1U << 16));
    w32(R_AX_DMAC_CLK_EN,
        (1U << 27) | (1U << 25) | (1U << 24) | (1U << 20) | (1U << 19) |
        (1U << 18) | (1U << 17) | (1U << 16) | (1U << 9));
    /* cmac_func_en_ax(0, true) */
    r32_set(R_AX_CK_EN,
            (1U << 30) | (1U << 5) | (1U << 4) | (1U << 3) |
            (1U << 2) | (1U << 1) | (1U << 0));
    r32_set(R_AX_CMAC_FUNC_EN,
            (1U << 31) | (1U << 30) | (1U << 29) | (1U << 28) |
            (1U << 5) | (1U << 4) | (1U << 3) | (1U << 2) |
            (1U << 1) | (1U << 0));
    /* chip_func_en_ax */
    r32_set(R_AX_SPS_DIG_ON_CTRL0, (0x7U << 13));
    g_rtw.cmac_en_reg = r32(R_AX_CMAC_FUNC_EN);
}

static bool rtw89_stage2_trx_init(void) {
    /* 1. DLE RTW89_QTA_SCC */
    r32_clr(R_AX_DMAC_FUNC_EN, B_AX_DLE_WDE_EN | B_AX_DLE_PLE_EN);
    r32_set(R_AX_DMAC_CLK_EN, B_AX_DLE_WDE_CLK_EN | B_AX_DLE_PLE_CLK_EN | B_AX_AXIDMA_CLK_EN);

    /* wde_size6 = {PG_64, 512, 0} */
    w32(R_AX_WDE_PKTBUF_CFG,
        (r32(R_AX_WDE_PKTBUF_CFG) & ~(B_AX_WDE_PAGE_SEL_MASK |
                                      B_AX_WDE_START_BOUND_MASK |
                                      B_AX_WDE_FREE_PAGE_NUM_MASK)) |
        (512U << 16));
    /* ple_size6 = {PG_128, 496, 16}, start_bound = (512 * 64) / 8192 = 4 */
    w32(R_AX_PLE_PKTBUF_CFG,
        (r32(R_AX_PLE_PKTBUF_CFG) & ~(B_AX_PLE_PAGE_SEL_MASK |
                                      B_AX_PLE_START_BOUND_MASK |
                                      B_AX_PLE_FREE_PAGE_NUM_MASK)) |
        (1U << 0) | (4U << 8) | (496U << 16));

    /* wde_qt6 = {448, 48, 0, 16} */
    w32(R_AX_WDE_QTA0_CFG, (448U << 16) | 448U);
    w32(R_AX_WDE_QTA1_CFG, (48U << 16) | 48U);
    w32(R_AX_WDE_QTA3_CFG, 0);
    w32(R_AX_WDE_QTA4_CFG, (16U << 16) | 16U);

    /* ple_qt18 min, ple_qt58 max */
    w32(R_AX_PLE_QTA0_CFG,  (147U << 16) | 147U);
    w32(R_AX_PLE_QTA1_CFG,  0);
    w32(R_AX_PLE_QTA2_CFG,  (16U << 16) | 16U);
    w32(R_AX_PLE_QTA3_CFG,  (20U << 16) | 20U);
    w32(R_AX_PLE_QTA4_CFG,  (157U << 16) | 17U);
    w32(R_AX_PLE_QTA5_CFG,  (13U << 16) | 13U);
    w32(R_AX_PLE_QTA6_CFG,  (229U << 16) | 89U);
    w32(R_AX_PLE_QTA7_CFG,  0);
    w32(R_AX_PLE_QTA8_CFG,  (172U << 16) | 32U);
    w32(R_AX_PLE_QTA9_CFG,  (14U << 16) | 14U);
    w32(R_AX_PLE_QTA10_CFG, (24U << 16) | 8U);

    r32_set(R_AX_DMAC_FUNC_EN, B_AX_DLE_WDE_EN | B_AX_DLE_PLE_EN);
    bool wde_ok = poll_mask32(R_AX_WDE_INI_STATUS, WDE_MGN_INI_RDY,
                              WDE_MGN_INI_RDY, 20000, &g_rtw.scc_wde_ini);
    bool ple_ok = poll_mask32(R_AX_PLE_INI_STATUS, PLE_MGN_INI_RDY,
                              PLE_MGN_INI_RDY, 20000, &g_rtw.scc_ple_ini);
    if (!wde_ok || !ple_ok) {
        rtw89_stage2_fail(3, "SCC DLE WDE/PLE init timeout");
        return false;
    }

    /* 2. Full HFC RTW89_QTA_SCC (rtw8851b_hfc_chcfg_pcie) */
    r32_clr(R_AX_HCI_FC_CTRL, B_AX_HCI_FC_EN | B_AX_HCI_FC_CH12_EN);
    for (u32 ch = 0; ch < 4; ch++) {
        w32(R_AX_ACH0_PAGE_CTRL + ch * 4U, (343U << 16) | 5U);
    }
    w32(R_AX_ACH0_PAGE_CTRL + 8U * 4U, (344U << 16) | 4U);
    w32(R_AX_ACH0_PAGE_CTRL + 9U * 4U, (344U << 16) | 4U);
    w32(R_AX_PUB_PAGE_CTRL1, 448U);
    w32(R_AX_PUB_PAGE_CTRL2, 448U);
    w32(R_AX_WP_PAGE_CTRL1, 0);
    w32(R_AX_WP_PAGE_CTRL2, 0);
    w32(R_AX_CH_PAGE_CTRL, (40U << 16) | 2U);
    w32_mask(R_AX_HCI_FC_CTRL, (0x3U << 1), 0);  /* POH */
    w32_mask(R_AX_HCI_FC_CTRL, (0x3U << 4), 1);  /* ch011_full_cond = 1 */
    w32_mask(R_AX_HCI_FC_CTRL, (0x3U << 6), 0);  /* wp_ch07_full_cond = 0 */
    w32_mask(R_AX_HCI_FC_CTRL, (0x3U << 8), 0);  /* wp_ch811_full_cond = 0 */
    w32_mask(R_AX_HCI_FC_CTRL, (0x3U << 10), 0); /* h2c_full_cond = 0 */
    r32_set(R_AX_HCI_FC_CTRL, B_AX_HCI_FC_EN | B_AX_HCI_FC_CH12_EN);
    timer_busy_wait_us(10);

    /* 3. STA scheduler */
    w8(R_AX_SS_CTRL, (u8)(r8(R_AX_SS_CTRL) | 1U));
    if (!poll_mask32(R_AX_SS_CTRL, (1U << 31), (1U << 31), 20000, NULL)) {
        rtw89_stage2_fail(3, "STA scheduler init timeout");
        return false;
    }
    r32_set(R_AX_SS_CTRL, (1U << 29));
    r32_clr(R_AX_SS_CTRL, (1U << 28));

    /* 4. MPDU proc */
    w32(R_AX_ACTION_FWD0, 0x02A95A95U);
    w32(R_AX_TF_FWD, 0x0000AA55U);
    r32_set(R_AX_MPDU_PROC, (1U << 0) | (1U << 1));
    w32(R_AX_CUT_AMSDU_CTRL, 0x010E05F0U);

    /* 5. Security engine: keep clocks ON, disable HW TX/RX crypto for software AES-128-CCMP */
    r32_set(R_AX_SEC_ENG_CTRL, (1U << 10) | (1U << 9) | (1U << 8));
    r32_clr(R_AX_SEC_ENG_CTRL,
            (1U << 11) | (1U << 5) | (1U << 4) | (1U << 3) |
            (1U << 2) | (1U << 1) | (1U << 0));
    r32_clr(R_AX_SEC_MPDU_PROC, (1U << 1) | (1U << 0));

    /* 6. CMAC0 init */
    w32_mask(R_AX_PREBKF_CFG_1, 0x7FU, 0x47U);
    r32_set(R_AX_SCH_EXT_CTRL, (1U << 1));
    r32_clr(R_AX_CCA_CFG_0, (1U << 5));
    w32_mask(R_AX_PREBKF_CFG_0, 0x1FU, 0x18U);

    r32_set(R_AX_ADDR_CAM_CTRL, (0x7FU << 16) | (1U << 8) | (1U << 0));
    (void)poll_mask32(R_AX_ADDR_CAM_CTRL, (1U << 8), 0, 20000, NULL);

    /* Scan-permissive RX filters: forward all Mgmt/Ctrl/Data to host without A1/BCN match */
    w32(R_AX_MGNT_FLTR, 0x55555555U);
    w32(R_AX_CTRL_FLTR, 0x55555555U);
    w32(R_AX_DATA_FLTR, 0x55555555U);
    u32 rx_fltr = (3U << 24) | (22U << 16) | (1U << 14) | (1U << 10);
    w32(R_AX_RX_FLTR_OPT, rx_fltr);
    g_rtw.rx_fltr_reg = r32(R_AX_RX_FLTR_OPT);
    w16(R_AX_PLCP_HDR_FLTR, 0x006FU); /* VHT_SU_SIGB_CRC_CHK cleared per rmac_init_ax */

    /* CCA control */
    u32 cca = r32(R_AX_CCA_CONTROL);
    cca |= 0x712100FFU;
    cca &= ~0x8E1E0100U;
    w32(R_AX_CCA_CONTROL, cca);
    r32_set(R_AX_RSP_CHK_SIG, (1U << 19) | (1U << 20) | (1U << 21));
    r32_set(R_AX_TRXPTCL_RESP_0,
            (1U << 28) | (1U << 27) | (1U << 26) | (1U << 25) |
            (1U << 24) | (1U << 23));

    /* NAV control */
    r32_set(R_AX_WMAC_NAV_CTL, (1U << 26) | (1U << 17) | (1U << 16));
    w32_mask(R_AX_WMAC_NAV_CTL, 0xFF00U, 0xC4U);

    /* Spatial reuse */
    w8(R_AX_RX_SR_CTRL, (u8)(r8(R_AX_RX_SR_CTRL) & ~1U));
    w8(R_AX_BSSID_SRC_CTRL, (u8)(r8(R_AX_BSSID_SRC_CTRL) | 1U));

    /* TMAC */
    r32_clr(R_AX_MAC_LOOPBACK, 1U);
    w32_mask(R_AX_TCR0, (0x7FU << 16), 6U);
    w32_mask(R_AX_TXD_FIFO_CTRL, (0xFU << 12), 7U);
    w32_mask(R_AX_TXD_FIFO_CTRL, (0xFU << 8), 7U);

    /* TRXPTCL */
    w32_mask(R_AX_TRXPTCL_RESP_0, 0xFFU, 0x0AU);
    w32_mask(R_AX_TRXPTCL_RESP_0, 0xFF00U, 0x11U);
    r32_set(R_AX_RXTRIG_TEST_USER_2, (1U << 20));
    w32_mask(R_AX_TRXPTCL_RRSR_CTL_0, (1U << 9), 0);
    w32_mask(R_AX_TRXPTCL_RRSR_CTL_0, (0x3U << 10), 2U);

    /* RMAC */
    w32_mask(R_AX_RESPBA_CAM_CTRL, 0x3U, 2U);
    (void)poll_mask32(R_AX_RESPBA_CAM_CTRL, 0x3U, 0, 5000, NULL);
    w8(R_AX_RESPBA_CAM_CTRL, (u8)(r8(R_AX_RESPBA_CAM_CTRL) | (1U << 2)));
    w16(R_AX_DLK_PROTECT_CTL,
        (u16)((r16(R_AX_DLK_PROTECT_CTL) & 0x000FU) | (32U << 8) | (15U << 4)));
    w8(R_AX_RCR, (u8)((r8(R_AX_RCR) & ~0x0FU) | 1U));

    /* CMAC common */
    w32(R_AX_TX_SUB_CARRIER_VALUE, 0);
    w32_mask(R_AX_PTCL_RRSR1, (0xFU << 8), 3U);

    /* PTCL */
    w32_mask(R_AX_SIFS_SETTING, (0xFFU << 24), 4U);
    w32_mask(R_AX_SIFS_SETTING, (0x3FU << 18), 1U);
    r32_set(R_AX_SIFS_SETTING, (1U << 16));
    w32_mask(R_AX_PTCL_FSM_MON, 0x3FU, 0x3FU);
    r32_clr(R_AX_PTCL_FSM_MON, (1U << 6));
    w8(R_AX_PTCL_COMMON_SETTING_0,
       (u8)((r8(R_AX_PTCL_COMMON_SETTING_0) | 0x03U) & (u8)(~0x1CU)));
    w8(R_AX_PTCLRPT_FULL_HDL,
       (u8)((r8(R_AX_PTCLRPT_FULL_HDL) & (u8)(~0x30U)) | 0x10U));
    w32_mask(R_AX_AGG_LEN_VHT_0, 0xFFFFFU, 0x3FF80U);

    /* CMAC DMA (clear RX_FULL_MODE) */
    w8(R_AX_RXDMA_CTRL_0, (u8)(r8(R_AX_RXDMA_CTRL_0) & (u8)(~0x0FU)));

    /* set_host_rpr_ax */
    w32_mask(R_AX_WDRLS_CFG, 0x3U, 0);
    r32_set(R_AX_RLSRPT0_CFG0, 0x0F000000U);
    w32_mask(R_AX_RLSRPT0_CFG1, 0xFFU, 30U);
    w32_mask(R_AX_RLSRPT0_CFG1, 0xFF0000U, 255U);

    /* Enable contention TX queues (AC_BE..VO, MGQ, HIQ, etc.) */
    w16(R_AX_CTN_TXEN, 0xFFFFU);

    return true;
}

static bool rtw89_stage2_pci_rings_init(void) {
    /* Allocate RXQ BD ring + 64 x 4 KiB RX buffer pages */
    if (!g_rxq_bd_phys) g_rxq_bd_phys = pmm_alloc_zero_below(0x100000000ULL);
    if (!g_rxq_bd_phys) { rtw89_stage2_fail(4, "RXQ BD alloc failed"); return false; }
    Rtw89RxBd32 *rxq_bds = (Rtw89RxBd32 *)phys_to_virt(g_rxq_bd_phys);
    for (u32 i = 0; i < RXQ_BD_COUNT; i++) {
        if (!g_rxq_buf_phys[i]) g_rxq_buf_phys[i] = pmm_alloc_zero_below(0x100000000ULL);
        if (!g_rxq_buf_phys[i]) { rtw89_stage2_fail(4, "RXQ buffer alloc failed"); return false; }
        rxq_bds[i].buf_size = PAGE_SIZE;
        rxq_bds[i].opt = 0;
        rxq_bds[i].dma = (u32)g_rxq_buf_phys[i];
    }

    /* Allocate RPQ BD ring + 8 x 4 KiB pages split into 32 x 1024B buffers */
    if (!g_rpq_bd_phys) g_rpq_bd_phys = pmm_alloc_zero_below(0x100000000ULL);
    if (!g_rpq_bd_phys) { rtw89_stage2_fail(4, "RPQ BD alloc failed"); return false; }
    Rtw89RxBd32 *rpq_bds = (Rtw89RxBd32 *)phys_to_virt(g_rpq_bd_phys);
    for (u32 p = 0; p < (RPQ_BD_COUNT / 4U); p++) {
        u64 page = g_rpq_buf_phys[p * 4U];
        if (!page) page = pmm_alloc_zero_below(0x100000000ULL);
        if (!page) { rtw89_stage2_fail(4, "RPQ buffer alloc failed"); return false; }
        for (u32 j = 0; j < 4U; j++) {
            u32 idx = p * 4U + j;
            g_rpq_buf_phys[idx] = page + (u64)j * RPQ_BUF_SIZE;
            rpq_bds[idx].buf_size = (u16)RPQ_BUF_SIZE;
            rpq_bds[idx].opt = 0;
            rpq_bds[idx].dma = (u32)g_rpq_buf_phys[idx];
        }
    }

    /* Allocate ACH0 & CH8 BD rings + TXWD/pkt pages (Stage 3 TX engine) */
    if (!g_ach0_bd_phys)   g_ach0_bd_phys   = pmm_alloc_zero_below(0x100000000ULL);
    if (!g_ach0_txwd_phys) g_ach0_txwd_phys = pmm_alloc_zero_below(0x100000000ULL);
    if (!g_ch8_bd_phys)    g_ch8_bd_phys    = pmm_alloc_zero_below(0x100000000ULL);
    if (!g_ch8_txwd_phys)  g_ch8_txwd_phys  = pmm_alloc_zero_below(0x100000000ULL);
    if (!g_ach0_bd_phys || !g_ach0_txwd_phys || !g_ch8_bd_phys || !g_ch8_txwd_phys) {
        rtw89_stage2_fail(4, "TX ring alloc failed");
        return false;
    }
    for (u32 i = 0; i < (ACH0_BD_COUNT / 2U); i++) {
        if (!g_ach0_pkt_phys[i]) g_ach0_pkt_phys[i] = pmm_alloc_zero_below(0x100000000ULL);
        if (!g_ach0_pkt_phys[i]) { rtw89_stage2_fail(4, "ACH0 pkt alloc failed"); return false; }
    }
    for (u32 i = 0; i < (CH8_BD_COUNT / 2U); i++) {
        if (!g_ch8_pkt_phys[i]) g_ch8_pkt_phys[i] = pmm_alloc_zero_below(0x100000000ULL);
        if (!g_ch8_pkt_phys[i]) { rtw89_stage2_fail(4, "CH8 pkt alloc failed"); return false; }
    }

    __asm__ volatile("mfence" ::: "memory");

    /* Keep all PCIe interrupts masked (polled mode) */
    rtw89_mask_irqs();

    /* Pause DMA cleanly */
    r32_set(R_AX_PCIE_DMA_STOP1, B_AX_STOP_WPDMA | B_AX_STOP_PCIEIO);
    r32_clr(R_AX_PCIE_INIT_CFG1, B_AX_TXHCI_EN | B_AX_RXHCI_EN);
    timer_busy_wait_us(200);

    /* Clear all TX/RX BD R/W pointers */
    r32_set(R_AX_TXBD_RWPTR_CLR1, B_AX_CLR_TXBD_V1_MASK);
    r32_set(R_AX_RXBD_RWPTR_CLR, B_AX_CLR_RXQ_IDX | B_AX_CLR_RPQ_IDX);

    /* Program ACH0, CH8, CH12, RXQ, RPQ rings */
    w16(R_AX_ACH0_TXBD_NUM, ACH0_BD_COUNT);
    w32(R_AX_ACH0_BDRAM_CTRL, (0U << 0) | (5U << 8) | (2U << 16));
    w32(R_AX_ACH0_TXBD_DESA_L, (u32)g_ach0_bd_phys);
    w32(R_AX_ACH0_TXBD_DESA_H, 0);
    w16(R_AX_ACH0_TXBD_IDX, 0);

    w16(R_AX_CH8_TXBD_NUM, CH8_BD_COUNT);
    w32(R_AX_CH8_BDRAM_CTRL, (20U << 0) | (4U << 8) | (1U << 16));
    w32(R_AX_CH8_TXBD_DESA_L, (u32)g_ch8_bd_phys);
    w32(R_AX_CH8_TXBD_DESA_H, 0);
    w16(R_AX_CH8_TXBD_IDX, 0);

    w16(R_AX_CH12_TXBD_NUM, CH12_BD_COUNT);
    w32(R_AX_CH12_BDRAM_CTRL,
        (CH12_BDRAM_SIDX << 0) | (CH12_BDRAM_MAX << 8) | (CH12_BDRAM_MIN << 16));
    w32(R_AX_CH12_TXBD_DESA_L, (u32)g_ch12_bd_phys);
    w32(R_AX_CH12_TXBD_DESA_H, 0);
    w16(R_AX_CH12_TXBD_IDX, 0);

    w16(R_AX_RXQ_RXBD_NUM, RXQ_BD_COUNT);
    w32(R_AX_RXQ_RXBD_DESA_L, (u32)g_rxq_bd_phys);
    w32(R_AX_RXQ_RXBD_DESA_H, 0);
    w16(R_AX_RXQ_RXBD_IDX, 0);

    w16(R_AX_RPQ_RXBD_NUM, RPQ_BD_COUNT);
    w32(R_AX_RPQ_RXBD_DESA_L, (u32)g_rpq_bd_phys);
    w32(R_AX_RPQ_RXBD_DESA_H, 0);
    w16(R_AX_RPQ_RXBD_IDX, 0);

    g_ch12_host_idx = 0;
    g_ach0_wp = 0;
    g_ch8_wp = 0;
    g_rxq_wp = 0;
    g_rpq_wp = 0;

    /* Latch BDRAM */
    r32_set(R_AX_PCIE_INIT_CFG1, B_AX_RST_BDRAM);
    (void)poll_mask32(R_AX_PCIE_INIT_CFG1, B_AX_RST_BDRAM, 0, 2000, NULL);

    /* Ensure 8-byte host addr info mode */
    r32_set(R_AX_TX_ADDRESS_INFO_MODE_SETTING, B_AX_HOST_ADDR_INFO_8B_SEL);
    r32_clr(R_AX_PKTIN_SETTING, B_AX_WD_ADDR_INFO_LENGTH);

    /* Only un-stop allocated channels (ACH0, CH8, CH12) + WPDMA + PCIEIO */
    r32_set(R_AX_PCIE_DMA_STOP1, B_AX_TX_STOP1_MASK_V1);
    r32_clr(R_AX_PCIE_DMA_STOP1,
            B_AX_STOP_ACH0 | B_AX_STOP_CH8 | B_AX_STOP_CH12 |
            B_AX_STOP_WPDMA | B_AX_STOP_PCIEIO);
    r32_set(R_AX_PCIE_INIT_CFG1, B_AX_TXHCI_EN | B_AX_RXHCI_EN);

    g_rtw.rxq_ok = true;
    g_rtw.rxq_idx_reg = r32(R_AX_RXQ_RXBD_IDX);
    g_rtw.rpq_idx_reg = r32(R_AX_RPQ_RXBD_IDX);
    return true;
}

/* ---------- 802.11 RX Descriptor, PPDU RSSI & Beacon/ProbeResp Parser ---------- */
typedef struct {
    bool valid;
    bool fs;
    bool ls;
    bool long_rxd;
    bool crc32_err;
    bool mac_info_valid;
    u8   pkt_type;
    u16  bd_write_size;
    u16  pkt_size;
    usize payload_off;
} Rtw89RxMeta;

static void rtw89_rx_desc_parse(const u8 *buf, usize buf_len, Rtw89RxMeta *out) {
    memset(out, 0, sizeof(*out));
    if (!buf || buf_len < 4 + 16) return;

    u32 bd_info = le32_at(buf);
    out->bd_write_size = (u16)(bd_info & 0x3FFFU);
    out->ls = ((bd_info >> 14) & 1U) != 0;
    out->fs = ((bd_info >> 15) & 1U) != 0;
    if (!out->fs || !out->ls) return;

    u32 dw0 = le32_at(buf + 4);
    u32 dw3 = le32_at(buf + 16);
    out->pkt_size       = (u16)(dw0 & 0x3FFFU);
    u8  shift           = (u8)((dw0 >> 14) & 0x3U);
    out->mac_info_valid = ((dw0 >> 23) & 1U) != 0;
    out->pkt_type       = (u8)((dw0 >> 24) & 0xFU);
    u8  drv_info        = (u8)((dw0 >> 28) & 0x7U);
    out->long_rxd       = ((dw0 >> 31) & 1U) != 0;
    out->crc32_err      = ((dw3 >> 9) & 1U) != 0;

    usize rxd_len = out->long_rxd ? 32U : 16U;
    usize off = 4U + rxd_len + ((usize)shift << 1) + ((usize)drv_info << 3);
    if (off > buf_len || (out->pkt_size > 0 && off + out->pkt_size > buf_len)) return;
    out->payload_off = off;
    out->valid = true;
}

static i8 rtw89_ppdu_parse_rssi(const u8 *ppdu, usize len, bool mac_info_valid) {
    if (!ppdu || len < 8) return -127;
    if (mac_info_valid) {
        u32 rx0 = le32_at(ppdu);
        u32 rx1 = le32_at(ppdu + 4);
        u8 usr_num = (u8)(rx0 & 0x0FU);
        bool rx_cnt_vld = ((rx0 >> 29) & 1U) != 0;
        usize plcp_size = (usize)((rx1 >> 16) & 0xFFU) << 3;
        usize off = 8U + (usize)usr_num * 4U;
        if (usr_num & 1U) off += 4U; /* 8-byte alignment */
        if (rx_cnt_vld) off += 96U;  /* RTW89_PPDU_MAC_RX_CNT_SIZE */
        off += plcp_size;
        if (off + 8 > len) return -127;
        ppdu += off;
        len -= off;
    }
    u32 w0 = le32_at(ppdu);
    u32 w1 = le32_at(ppdu + 4);
    if ((w0 & (1U << 7)) == 0) return -127;
    u8 rssi_a = (u8)(w1 & 0xFFU);
    return (i8)((i32)(rssi_a >> 1) - 110);
}

static bool rtw89_parse_beacon_mgmt(const u8 *frame, usize len, i8 rssi_dbm, u8 rx_ch,
                                    Rtw89ScanAp *aps, u32 *ap_count, u32 max_aps) {
    if (!frame || !aps || !ap_count || len < 36) return false;
    u8 fc0 = frame[0];
    if ((fc0 & 0x0CU) != 0x00U) return false; /* must be Management frame */
    u8 subtype = fc0 & 0xF0U;
    if (subtype != 0x80U && subtype != 0x50U) return false; /* Beacon or ProbeResp */

    const u8 *bssid = frame + 16;
    u16 cap = (u16)frame[34] | ((u16)frame[35] << 8);
    u8 sec = (cap & 0x0010U) ? RTW89_SEC_WEP : RTW89_SEC_OPEN;
    u8 grp_cipher = 4; /* default CCMP-128 */
    u8 ch = rx_ch;
    char ssid[33];
    memset(ssid, 0, sizeof(ssid));
    u32 ssid_len = 0;

    usize off = 36;
    while (off + 2 <= len) {
        u8 id = frame[off];
        u8 elen = frame[off + 1];
        if (off + 2 + elen > len) break;
        const u8 *ie = frame + off + 2;

        if (id == 0) {
            u32 n = elen > 32 ? 32 : elen;
            bool has_nz = false;
            for (u32 i = 0; i < n; i++) {
                u8 c = ie[i];
                if (c != 0) has_nz = true;
                ssid[i] = (c >= 0x20 && c <= 0x7E) ? (char)c : '?';
            }
            if (has_nz) {
                ssid[n] = 0;
                ssid_len = n;
            } else {
                ssid[0] = 0;
                ssid_len = 0;
            }
        } else if (id == 3 && elen >= 1) {
            if (ie[0] >= 1 && ie[0] <= 14) ch = ie[0];
        } else if (id == 48 && elen >= 2) {
            bool has_psk = false;
            bool has_sae = false;
            if (sec < RTW89_SEC_WPA2) sec = RTW89_SEC_WPA2;
            /* Walk RSN IE: group cipher + AKM suite (WPA2-PSK vs WPA3-SAE vs WPA2/3 transition) */
            if (elen >= 6 && ie[2] == 0x00 && ie[3] == 0x0F && ie[4] == 0xAC) {
                grp_cipher = ie[5];
            }
            if (elen >= 8) {
                u16 pc = (u16)ie[6] | ((u16)ie[7] << 8);
                usize p = 8 + (usize)pc * 4;
                if (p + 2 <= elen) {
                    u16 ac = (u16)ie[p] | ((u16)ie[p + 1] << 8);
                    p += 2;
                    for (u16 a = 0; a < ac && p + 4 <= elen; a++, p += 4) {
                        if (ie[p] == 0x00 && ie[p + 1] == 0x0F && ie[p + 2] == 0xAC) {
                            if (ie[p + 3] == 8) {
                                has_sae = true;
                            } else if (ie[p + 3] == 2 || ie[p + 3] == 6) {
                                has_psk = true;
                            }
                        }
                    }
                }
            }
            if (has_psk && has_sae) sec = RTW89_SEC_WPA2_WPA3;
            else if (has_sae)       sec = RTW89_SEC_WPA3;
            else                    sec = RTW89_SEC_WPA2;
        } else if (id == 221 && elen >= 4) {
            if (ie[0] == 0x00 && ie[1] == 0x50 && ie[2] == 0xF2 && ie[3] == 0x01) {
                if (sec < RTW89_SEC_WPA) sec = RTW89_SEC_WPA;
            }
        }
        off += 2 + elen;
    }

    /* Upsert by BSSID */
    i32 slot = -1;
    i32 weakest = -1;
    for (u32 i = 0; i < *ap_count && i < max_aps; i++) {
        if (aps[i].valid && memcmp(aps[i].bssid, bssid, 6) == 0) {
            slot = (i32)i;
            break;
        }
        if (weakest < 0 || aps[i].rssi_dbm < aps[weakest].rssi_dbm) {
            weakest = (i32)i;
        }
    }
    if (slot < 0) {
        if (*ap_count < max_aps) {
            slot = (i32)(*ap_count)++;
            memset(&aps[slot], 0, sizeof(aps[slot]));
            memcpy(aps[slot].bssid, bssid, 6);
            aps[slot].valid = true;
            aps[slot].rssi_dbm = rssi_dbm;
        } else if (weakest >= 0 && rssi_dbm > aps[weakest].rssi_dbm) {
            slot = weakest;
            memset(&aps[slot], 0, sizeof(aps[slot]));
            memcpy(aps[slot].bssid, bssid, 6);
            aps[slot].valid = true;
            aps[slot].rssi_dbm = rssi_dbm;
        } else {
            return true;
        }
    }

    Rtw89ScanAp *ap = &aps[slot];
    ap->beacons++;
    if (ch >= 1 && ch <= 14) ap->channel = ch;
    if (sec > ap->security) ap->security = sec;
    if (grp_cipher != 0) ap->group_cipher = grp_cipher;
    if (rssi_dbm > -120 && rssi_dbm < 0) {
        ap->rssi_dbm = (ap->beacons == 1) ? rssi_dbm : (i8)(((i32)ap->rssi_dbm * 3 + rssi_dbm) / 4);
    }
    if (ssid_len > 0) {
        memcpy(ap->ssid, ssid, ssid_len + 1);
    }
    return true;
}

static void rtw89_q_push_small(Rtw89SmallPkt *q, u32 *head, u32 *tail, u32 cap,
                               const u8 *data, usize len, bool encrypted) {
    if (len == 0 || len > 512) return;
    u32 next = (*head + 1U) % cap;
    if (next == *tail) *tail = (*tail + 1U) % cap; /* drop oldest */
    q[*head].len = (u16)len;
    q[*head].encrypted = encrypted ? 1U : 0U;
    memcpy(q[*head].data, data, len);
    *head = next;
}

static bool rtw89_q_pop_small(Rtw89SmallPkt *q, u32 *head, u32 *tail, u32 cap,
                              u8 *out, usize max_len, usize *out_len, bool *out_enc) {
    if (*tail == *head) return false;
    u16 n = q[*tail].len;
    if (n > max_len) n = (u16)max_len;
    memcpy(out, q[*tail].data, n);
    *out_len = n;
    if (out_enc) *out_enc = q[*tail].encrypted != 0;
    *tail = (*tail + 1U) % cap;
    return true;
}

static void rtw89_q_push_eth(const u8 *data, usize len) {
    if (len < 14 || len > 1600) return;
    u32 next = (g_eth_rx_head + 1U) % ETH_RX_Q_SZ;
    if (next == g_eth_rx_tail) g_eth_rx_tail = (g_eth_rx_tail + 1U) % ETH_RX_Q_SZ;
    g_eth_rx_q[g_eth_rx_head].len = (u16)len;
    memcpy(g_eth_rx_q[g_eth_rx_head].data, data, len);
    g_eth_rx_head = next;
}

static void rtw89_handle_rx_mgmt_sta(const u8 *frame, usize len) {
    if (len < 24) return;
    const u8 *a1 = frame + 4;
    const u8 *a2 = frame + 10;
    static const u8 bcast[6] = { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF };
    bool to_us = (memcmp(a1, g_rtw.mac, 6) == 0);
    bool is_bc = (memcmp(a1, bcast, 6) == 0);
    if (memcmp(a2, g_target_bssid, 6) != 0) return;

    u8 subtype = frame[0] & 0xF0U;
    if (to_us && (subtype == 0xB0U || subtype == 0x10U)) { /* Auth or AssocResp */
        g_last_rx_ns = timer_now_ns();
        rtw89_q_push_small(g_mgmt_rx_q, &g_mgmt_rx_head, &g_mgmt_rx_tail, MGMT_RX_Q_SZ, frame, len, false);
    } else if ((to_us || is_bc) && (subtype == 0xC0U || subtype == 0xA0U)) { /* Deauth or Disassoc */
        u16 reason = (len >= 26) ? le16_at(frame + 24) : 0;
        if (g_rtw.connected) {
            g_rtw.connected = false;
            g_rtw.encrypted = false;
            g_ptk_rekey_pending = false;
            rtw89_scrub(g_pending_ptk, sizeof(g_pending_ptk));
            if (g_sta_cfg.valid && g_sta_cfg.auto_reconnect) {
                g_rtw.link_state = OLIVE_WIFI_STATE_RECONNECTING;
                g_next_reconn_ns = timer_now_ns() + 1000000000ULL;
                g_reconn_attempt = 0;
            } else {
                g_rtw.link_state = OLIVE_WIFI_STATE_IDLE;
            }
            strncpy(g_rtw.conn_status,
                    subtype == 0xC0U ? "Deauthenticated by AP (reconnecting)" : "Disassociated by AP (reconnecting)",
                    sizeof(g_rtw.conn_status) - 1);
            kprintf("[WIFI] Link dropped (subtype=0x%02x reason=%u bcast=%u)\n",
                    subtype, reason, is_bc ? 1U : 0U);
        }
    }
}

typedef struct {
    const u8 *da;
    const u8 *sa;
    u16       ethertype;
    const u8 *pl;
    usize     pl_len;
} Rtw89Subframe;

static u32 rtw89_extract_amsdu_subframes(const u8 *msdu, usize msdu_len,
                                         Rtw89Subframe *out, u32 max_out) {
    u32 count = 0;
    usize off = 0;
    while (off + 14U <= msdu_len && count < max_out) {
        const u8 *da = msdu + off;
        const u8 *sa = msdu + off + 6U;
        u16 sub_len = be16_at(msdu + off + 12U);
        if (sub_len < 8U || off + 14U + (usize)sub_len > msdu_len) break;
        const u8 *llc = msdu + off + 14U;
        if (llc[0] == 0xAA && llc[1] == 0xAA && llc[2] == 0x03 &&
            llc[3] == 0x00 && llc[4] == 0x00 && llc[5] == 0x00) {
            out[count].da = da;
            out[count].sa = sa;
            out[count].ethertype = be16_at(llc + 6U);
            out[count].pl = llc + 8U;
            out[count].pl_len = (usize)sub_len - 8U;
            count++;
        }
        usize next = (off + 14U + (usize)sub_len + 3U) & ~(usize)3U;
        if (next <= off) break;
        off = next;
    }
    return count;
}

static void rtw89_dispatch_rx_subframe(const Rtw89Subframe *sf, bool was_encrypted) {
    if (sf->ethertype == 0x888EU) {
        g_rtw.eapol_rx++;
        rtw89_q_push_small(g_eapol_rx_q, &g_eapol_rx_head, &g_eapol_rx_tail,
                           EAPOL_RX_Q_SZ, sf->pl, sf->pl_len, was_encrypted);
        return;
    }
    if (!g_rtw.connected || (g_rtw.encrypted && !was_encrypted) || 14U + sf->pl_len > 1600U) return;
    u8 eth[1600];
    memcpy(eth, sf->da, 6);
    memcpy(eth + 6, sf->sa, 6);
    put_be16(eth + 12, sf->ethertype);
    if (sf->pl_len > 0) memcpy(eth + 14, sf->pl, sf->pl_len);
    rtw89_q_push_eth(eth, 14U + sf->pl_len);
    g_rtw.rx_data_pkts++;
}

static void rtw89_handle_rx_data_sta(const u8 *frame, usize len) {
    if (len < 24) return;
    u8 fc0 = frame[0];
    u8 fc1 = frame[1];
    u8 sub = fc0 & 0xF0U;
    if (sub != 0x00U && sub != 0x80U) return; /* only Data / QoS Data */
    if ((fc1 & 0x03U) != 0x02U) return;       /* must be FromDS=1, ToDS=0 */

    const u8 *a1 = frame + 4;
    const u8 *a2 = frame + 10;
    const u8 *a3 = frame + 16;
    if (memcmp(a2, g_target_bssid, 6) != 0) return;
    bool is_mc = (a1[0] & 1U) != 0;
    if (!is_mc && memcmp(a1, g_rtw.mac, 6) != 0) return;

    bool is_qos = (fc0 & 0x80U) != 0;
    bool is_htc = (fc1 & 0x80U) != 0;
    bool is_retry = (fc1 & 0x08U) != 0;
    usize hdr_len = 24U + (is_qos ? 2U : 0U) + (is_htc ? 4U : 0U);
    if (len < hdr_len) return;
    u8 tid = is_qos ? (u8)(frame[24] & 0x0FU) : 16U;
    u16 seq_ctrl = le16_at(frame + 22);
    if (!is_mc && rtw89_check_rx_dup(g_rx_last_seq, g_rx_last_seq_valid, tid, seq_ctrl, is_retry)) {
        g_rtw.dup_rx_dropped++;
        return;
    }

    bool is_amsdu = is_qos && ((frame[24] & 0x80U) != 0);
    bool was_encrypted = (fc1 & 0x40U) != 0;

    const u8 *msdu = frame + hdr_len;
    usize msdu_len = len - hdr_len;

    if (was_encrypted) { /* Protected */
        if (!g_rtw.encrypted) return;
        const u8 *key = is_mc ? g_gtk : &g_ptk[32];
        if (is_mc && !g_has_gtk) return;
        if (len > sizeof(g_rx_dec_buf) + 40U) return;
        usize dec_len = 0;
        u64 rx_pn = 0;
        u8  rx_kid = 0;
        if (!wifi_ccmp_decrypt(key, frame, len, hdr_len, g_rx_dec_buf, &dec_len, &rx_pn, &rx_kid)) {
            g_rtw.rx_ccmp_err++;
            return;
        }
        if (is_mc) {
            if (rx_kid != g_gtk_id || (g_rx_mc_pn_valid && rx_pn <= g_rx_mc_pn)) {
                g_rtw.rx_ccmp_err++;
                return;
            }
            g_rx_mc_pn = rx_pn;
            g_rx_mc_pn_valid = true;
        } else {
            if (rx_kid != 0 || (g_rx_uc_pn_valid && rx_pn <= g_rx_uc_pn)) {
                g_rtw.rx_ccmp_err++;
                return;
            }
            g_rx_uc_pn = rx_pn;
            g_rx_uc_pn_valid = true;
        }
        msdu = g_rx_dec_buf;
        msdu_len = dec_len;
    } else if (g_rtw.encrypted) {
        /* Reject unencrypted A-MSDU and non-EAPOL frames when link is encrypted */
        if (is_amsdu || msdu_len < 8 || msdu[0] != 0xAA || msdu[1] != 0xAA || msdu[2] != 0x03 ||
            msdu[3] != 0x00 || msdu[4] != 0x00 || msdu[5] != 0x00 ||
            msdu[6] != 0x88 || msdu[7] != 0x8E) {
            return;
        }
    }

    if (!is_mc) g_last_rx_ns = timer_now_ns();

    if (is_amsdu) {
        Rtw89Subframe sfs[16];
        u32 nsf = rtw89_extract_amsdu_subframes(msdu, msdu_len, sfs, 16U);
        for (u32 i = 0; i < nsf; i++) {
            rtw89_dispatch_rx_subframe(&sfs[i], was_encrypted);
        }
        return;
    }

    if (msdu_len < 8) return;
    if (msdu[0] != 0xAA || msdu[1] != 0xAA || msdu[2] != 0x03 ||
        msdu[3] != 0x00 || msdu[4] != 0x00 || msdu[5] != 0x00) {
        return;
    }
    Rtw89Subframe sf = {
        .da = a1,
        .sa = a3,
        .ethertype = be16_at(msdu + 6),
        .pl = msdu + 8,
        .pl_len = msdu_len - 8,
    };
    rtw89_dispatch_rx_subframe(&sf, was_encrypted);
}

static void rtw89_handle_rx_buf(const u8 *buf, usize buf_len) {
    Rtw89RxMeta m;
    rtw89_rx_desc_parse(buf, buf_len, &m);
    if (!m.valid) return;
    g_rtw.rxq_pkts++;

    const u8 *payload = buf + m.payload_off;
    usize plen = m.pkt_size;
    if (m.pkt_type == RTW89_RX_TYPE_C2H) {
        g_rtw.c2h_pkts++;
        if (plen >= 4) g_rtw.last_c2h_hdr0 = le32_at(payload);
    } else if (m.pkt_type == RTW89_RX_TYPE_PPDU_STAT) {
        g_rtw.ppdu_pkts++;
        i8 rssi = rtw89_ppdu_parse_rssi(payload, plen, m.mac_info_valid);
        if (rssi > -120 && rssi < 0) g_last_rssi_dbm = rssi;
    } else if (m.pkt_type == RTW89_RX_TYPE_WIFI) {
        if (m.crc32_err) {
            g_rtw.wifi_crc_err++;
            return;
        }
        g_rtw.wifi_pkts++;
        if (plen >= 28U) plen -= 4U; /* R_AX_MPDU_PROC B_AX_APPEND_FCS */
        if (plen >= 24 && (payload[0] & 0x0CU) == 0x00U) {
            u8 sub = payload[0] & 0xF0U;
            if (sub == 0x80U || sub == 0x50U) {
                if (rtw89_parse_beacon_mgmt(payload, plen, g_last_rssi_dbm, g_rtw.cur_channel,
                                            g_scan_aps, &g_scan_ap_count, RTW89_MAX_SCAN_APS)) {
                    g_rtw.beacon_pkts++;
                    g_rtw.scan_ap_count = g_scan_ap_count;
                    if (g_sta_active && memcmp(payload + 16, g_target_bssid, 6) == 0) {
                        u64 now_ns = timer_now_ns();
                        g_last_bcn_ns = now_ns;
                        g_last_rx_ns = now_ns;
                        if (g_last_rssi_dbm > -120 && g_last_rssi_dbm < 0) {
                            g_rtw.assoc_rssi = g_last_rssi_dbm;
                        }
                    }
                }
            } else if (g_sta_active) {
                rtw89_handle_rx_mgmt_sta(payload, plen);
            }
        } else if (g_sta_active && plen >= 24 && (payload[0] & 0x0CU) == 0x08U) {
            rtw89_handle_rx_data_sta(payload, plen);
        }
    }
}

static u32 rtw89_poll_rxq_locked(void) {
    if (!g_rtw.rxq_ok || !g_rxq_bd_phys) return 0;
    u32 idx_reg = r32(R_AX_RXQ_RXBD_IDX);
    g_rtw.rxq_idx_reg = idx_reg;
    u16 hw_idx = (u16)((idx_reg >> 16) & 0x0FFFU);
    if (hw_idx >= RXQ_BD_COUNT) return 0;

    Rtw89RxBd32 *bds = (Rtw89RxBd32 *)phys_to_virt(g_rxq_bd_phys);
    u32 processed = 0;
    while (g_rxq_wp != hw_idx && processed < RXQ_BD_COUNT) {
        u16 slot = g_rxq_wp;
        u8 *buf = (u8 *)phys_to_virt(g_rxq_buf_phys[slot]);
        __asm__ volatile("lfence" ::: "memory");
        rtw89_handle_rx_buf(buf, PAGE_SIZE);

        /* Clear rxbd_info dword & recycle BD back to hardware */
        *(volatile u32 *)buf = 0;
        bds[slot].buf_size = PAGE_SIZE;
        bds[slot].opt = 0;
        bds[slot].dma = (u32)g_rxq_buf_phys[slot];
        g_rxq_wp = (u16)((slot + 1U) % RXQ_BD_COUNT);
        processed++;
    }
    if (processed > 0) {
        __asm__ volatile("mfence" ::: "memory");
        w16(R_AX_RXQ_RXBD_IDX, g_rxq_wp);
    }
    return processed;
}

static u32 rtw89_poll_rxq(void) {
    u64 f = spin_lock_irqsave(&g_rtw_hw_lock);
    u32 n = rtw89_poll_rxq_locked();
    spin_unlock_irqrestore(&g_rtw_hw_lock, f);
    return n;
}

static void rtw89_poll_rpq_locked(void) {
    if (!g_rtw.rxq_ok || !g_rpq_bd_phys) return;
    u32 idx_reg = r32(R_AX_RPQ_RXBD_IDX);
    g_rtw.rpq_idx_reg = idx_reg;
    u16 hw_idx = (u16)((idx_reg >> 16) & 0x0FFFU);
    if (hw_idx >= RPQ_BD_COUNT) return;

    Rtw89RxBd32 *bds = (Rtw89RxBd32 *)phys_to_virt(g_rpq_bd_phys);
    u32 processed = 0;
    while (g_rpq_wp != hw_idx && processed < RPQ_BD_COUNT) {
        u16 slot = g_rpq_wp;
        u8 *buf = (u8 *)phys_to_virt(g_rpq_buf_phys[slot]);
        __asm__ volatile("lfence" ::: "memory");

        Rtw89RxMeta m;
        rtw89_rx_desc_parse(buf, RPQ_BUF_SIZE, &m);
        if (m.valid) {
            usize end = m.bd_write_size;
            if (end > RPQ_BUF_SIZE) end = RPQ_BUF_SIZE;
            for (usize off = m.payload_off; off + 4 <= end; off += 4) {
                u32 rpp = le32_at(buf + off);
                g_rtw.last_rpp = rpp;
                u8 sts = (u8)((rpp >> 13) & 0x7U);
                if (sts == 0) g_rtw.tx_done++;
                else if (sts == 1) g_rtw.tx_retry++;
                else g_rtw.tx_drop++;
                g_rpp_events++;
            }
        }

        *(volatile u32 *)buf = 0;
        bds[slot].buf_size = (u16)RPQ_BUF_SIZE;
        bds[slot].opt = 0;
        bds[slot].dma = (u32)g_rpq_buf_phys[slot];
        g_rpq_wp = (u16)((slot + 1U) % RPQ_BD_COUNT);
        processed++;
    }
    if (processed > 0) {
        __asm__ volatile("mfence" ::: "memory");
        w16(R_AX_RPQ_RXBD_IDX, g_rpq_wp);
    }
}

static void rtw89_poll_rpq(void) {
    u64 f = spin_lock_irqsave(&g_rtw_hw_lock);
    rtw89_poll_rpq_locked();
    spin_unlock_irqrestore(&g_rtw_hw_lock, f);
}

/* ---------- Stage 3: POH TXWD Builder, TX Engine & VIF/CAM Setup ---------- */
static void rtw89_fill_txwd_poh(u8 *txwd, u8 ch_dma, u8 qsel, u16 pkt_len, u8 hdr_len,
                                u16 sw_seq, u16 hw_rate, bool dis_fb, u16 wp_seq, u32 pkt_phys) {
    memset(txwd, 0, 64);
    /* txwd_body (24 bytes) */
    u32 body0 = (1U << 22) | /* WD_INFO_EN */
                (((u32)ch_dma & 0xFU) << 16) |
                (((u32)(hdr_len >> 1) & 0x1FU) << 11) |
                (1U << 7);   /* WD_PAGE */
    u32 body2 = (((u32)qsel & 0x3FU) << 17) | ((u32)pkt_len & 0x3FFFU);
    u32 body3 = (u32)sw_seq & 0xFFFU;
    put_le32(txwd + 0, body0);
    put_le32(txwd + 8, body2);
    put_le32(txwd + 12, body3);

    /* txwd_info (24 bytes at +24) */
    u32 info0 = (1U << 30) | /* USE_RATE */
                (((u32)hw_rate & 0x1FFU) << 16) |
                (dis_fb ? (1U << 10) : 0U);
    u32 info1 = (1U << 31) | /* DATA_TXCNT_LMT_SEL */
                (15U << 25); /* DATA_TXCNT_LMT = 15 */
    u32 info4 = (1U << 31);  /* HW_RTS_EN */
    put_le32(txwd + 24, info0);
    put_le32(txwd + 28, info1);
    put_le32(txwd + 40, info4);

    /* tx_wp_info (8 bytes at +48) */
    put_le16(txwd + 48, (u16)((wp_seq & 0x7FFFU) | 0x8000U));

    /* tx_addr_info_32 (8 bytes at +56) */
    put_le16(txwd + 56, pkt_len);
    put_le16(txwd + 58, (u16)(0x8000U | 1U)); /* MSDU_LS | NUM(1) */
    put_le32(txwd + 60, pkt_phys);
}

static bool rtw89_tx_80211_locked(bool is_mgmt, const u8 *frame, usize len, u16 hw_rate,
                                  u32 *out_prev_rpp) {
    if (!g_rtw.stage2_ok || !frame || len < 24 || len > 1900) return false;
    rtw89_poll_rpq_locked();

    u32 bd_count  = is_mgmt ? CH8_BD_COUNT : ACH0_BD_COUNT;
    u32 idx_reg   = is_mgmt ? R_AX_CH8_TXBD_IDX : R_AX_ACH0_TXBD_IDX;
    u64 bd_phys   = is_mgmt ? g_ch8_bd_phys : g_ach0_bd_phys;
    u64 txwd_base = is_mgmt ? g_ch8_txwd_phys : g_ach0_txwd_phys;
    u16 *wp_ptr   = is_mgmt ? &g_ch8_wp : &g_ach0_wp;
    u8  ch_dma    = is_mgmt ? 8U : 0U;
    u8  qsel      = is_mgmt ? RTW89_TX_QSEL_B0_MGMT : RTW89_TX_QSEL_BE_0;
    bool dis_fb   = is_mgmt;

    u16 wp = *wp_ptr;
    u16 next_wp = (u16)((wp + 1U) % bd_count);
    u64 ring_dl = timer_now_ns() + 20000000ULL;
    bool ring_ready = false;
    while (timer_now_ns() < ring_dl) {
        u16 hw_idx = (u16)((r32(idx_reg) >> 16) & 0x0FFFU);
        if (next_wp != hw_idx) { ring_ready = true; break; }
        rtw89_poll_rpq_locked();
        timer_busy_wait_us(50);
    }
    if (!ring_ready) {
        g_rtw.tx_drop++;
        return false;
    }

    u32 pkt_slot = wp;
    u64 pkt_page = is_mgmt ? g_ch8_pkt_phys[pkt_slot >> 1] : g_ach0_pkt_phys[pkt_slot >> 1];
    u64 pkt_phys = pkt_page + (u64)(pkt_slot & 1U) * 2048ULL;
    u8 *pkt_buf  = (u8 *)phys_to_virt(pkt_phys);

    memcpy(pkt_buf, frame, len);
    u16 sw_seq = (u16)(le16_at(pkt_buf + 22) >> 4);
    u8 hdr_len = (u8)((pkt_buf[0] & 0x80U) ? 26U : 24U);

    u64 txwd_phys = txwd_base + (u64)wp * 128ULL;
    u8 *txwd = (u8 *)phys_to_virt(txwd_phys);
    rtw89_fill_txwd_poh(txwd, ch_dma, qsel, (u16)len, hdr_len, sw_seq, hw_rate, dis_fb, wp, (u32)pkt_phys);

    Rtw89TxBd32 *bds = (Rtw89TxBd32 *)phys_to_virt(bd_phys);
    bds[wp].length = 64U;
    bds[wp].option = (u16)RTW89_PCI_TXBD_OPTION_LS;
    bds[wp].dma    = (u32)txwd_phys;

    if (out_prev_rpp) *out_prev_rpp = g_rpp_events;
    __asm__ volatile("mfence" ::: "memory");
    *wp_ptr = next_wp;
    w16(idx_reg, next_wp);
    g_rtw.tx_pkts++;
    return true;
}

static bool rtw89_tx_80211(bool is_mgmt, const u8 *frame, usize len, u16 hw_rate, bool wait_rpp) {
    u32 prev_rpp = 0;
    u64 f = spin_lock_irqsave(&g_rtw_hw_lock);
    bool ok = rtw89_tx_80211_locked(is_mgmt, frame, len, hw_rate, &prev_rpp);
    spin_unlock_irqrestore(&g_rtw_hw_lock, f);
    if (!ok) return false;

    if (wait_rpp) {
        u64 dl = timer_now_ns() + 30000000ULL;
        while (timer_now_ns() < dl) {
            rtw89_poll_rpq();
            (void)rtw89_poll_rxq();
            if (__atomic_load_n(&g_rpp_events, __ATOMIC_RELAXED) != prev_rpp) break;
            timer_busy_wait_us(200);
        }
    }
    return true;
}

static void rtw89_vif_setup(const u8 bssid[6], u16 aid, bool associated) {
    /* 1. Port 0 configuration (R_AX_PORT_CFG_P0) */
    if (r32(R_AX_PORT_CFG_P0) & (1U << 2)) {
        r32_clr(R_AX_PORT_CFG_P0, (1U << 2) | (1U << 16));
        r32_set(R_AX_PORT_CFG_P0, (1U << 5)); /* TSFTR_RST */
        w32(R_AX_BCN_CNT_TMR_P0, 0);
        timer_busy_wait_us(2000);
    }
    r32_clr(R_AX_PORT_CFG_P0, (1U << 0) | (1U << 1)); /* RXBCN/TXBCN RPT off */
    w32_mask(R_AX_PORT_CFG_P0, (0x3U << 10), associated ? 2U : 0U); /* INFRA vs NO_LINK */
    if (associated) {
        r32_set(R_AX_PORT_CFG_P0, (1U << 13) | (1U << 16) | (1U << 4)); /* TBTT_PROHIB, BRK_SETUP, RX_BSSID_FIT */
    } else {
        r32_clr(R_AX_PORT_CFG_P0, (1U << 13) | (1U << 16) | (1U << 4));
    }
    w32_mask(R_AX_BCN_SPACE_CFG_P0, 0xFFFFU, 100U);
    r32_set(R_AX_PORT_CFG_P0, (1U << 2)); /* PORT_FUNC_EN */

    /* 2. Indirect DMAC/CMAC table init for MACID 0 (first time only) */
    if (!g_vif_created && g_rtw.bar_size >= 0x40020ULL) {
        for (u32 i = 0; i < 4; i++) {
            w32(R_AX_FILTER_MODEL_ADDR, DMAC_TBL_BASE_ADDR + (i << 2));
            w32(R_AX_INDIR_ACCESS_ENTRY, 0);
        }
        w32(R_AX_FILTER_MODEL_ADDR, CMAC_TBL_BASE_ADDR);
        w32(R_AX_INDIR_ACCESS_ENTRY + 0,  0x00000004U);
        w32(R_AX_INDIR_ACCESS_ENTRY + 4,  0x400A0004U);
        w32(R_AX_INDIR_ACCESS_ENTRY + 8,  0x00000000U);
        w32(R_AX_INDIR_ACCESS_ENTRY + 12, 0x00000000U);
        w32(R_AX_INDIR_ACCESS_ENTRY + 16, 0x00000000U);
        w32(R_AX_INDIR_ACCESS_ENTRY + 20, 0x0E43000BU);
        w32(R_AX_INDIR_ACCESS_ENTRY + 24, 0x00000000U);
        w32(R_AX_INDIR_ACCESS_ENTRY + 28, 0x000B8109U);
    }

    /* 3. Unpause MACID 0 */
    u8 pause_cmd[32];
    memset(pause_cmd, 0, sizeof(pause_cmd));
    put_le32(pause_cmd + 16, 1U); /* mask_grp[0] = BIT(0) */
    (void)rtw89_send_h2c(H2C_CAT_MAC, H2C_CL_MAC_FW_OFLD, H2C_FUNC_MAC_MACID_PAUSE,
                         false, false, pause_cmd, sizeof(pause_cmd));

    /* 4. Role maintain (CREATE or INFO_CHANGE) */
    u8 role_cmd[4];
    u32 upd_mode = g_vif_created ? 3U : 0U; /* INFO_CHANGE vs CREATE */
    u32 role_w0 = (0U << 0) |               /* macid=0 */
                  (0U << 8) |               /* self_role=CLIENT */
                  (upd_mode << 10) |
                  (1U << 13) |              /* wifi_role=STATION */
                  (0U << 17) |              /* band=0 */
                  (0U << 19);               /* port=0 */
    put_le32(role_cmd, role_w0);
    (void)rtw89_send_h2c(H2C_CAT_MAC, H2C_CL_MAC_MEDIA_RPT, H2C_FUNC_MAC_FWROLE_MAINTAIN,
                         false, true, role_cmd, sizeof(role_cmd));

    /* 5. Join info */
    u8 join_cmd[4];
    u32 join_w0 = (0U << 0) |                       /* macid=0 */
                  ((associated ? 0U : 1U) << 8) |   /* op=dis_conn */
                  ((associated ? 2U : 0U) << 24) |  /* net_type */
                  (1U << 26);                       /* wifi_role=STATION */
    put_le32(join_cmd, join_w0);
    (void)rtw89_send_h2c(H2C_CAT_MAC, H2C_CL_MAC_MEDIA_RPT, H2C_FUNC_MAC_JOININFO,
                         false, true, join_cmd, sizeof(join_cmd));

    /* 6. Address CAM 0 + BSSID CAM 0 (enables HW auto-ACK for unicast frames to our MAC) */
    u8 cam_cmd[60];
    memset(cam_cmd, 0, sizeof(cam_cmd));
    const u8 *sma = g_rtw.mac;
    const u8 *tma = bssid;
    u8 sma_hash = (u8)(sma[0] ^ sma[1] ^ sma[2] ^ sma[3] ^ sma[4] ^ sma[5]);
    u8 tma_hash = (u8)(tma[0] ^ tma[1] ^ tma[2] ^ tma[3] ^ tma[4] ^ tma[5]);

    put_le32(cam_cmd + 4,  (ADDR_CAM_ENT_SIZE << 16));
    put_le32(cam_cmd + 8,  1U | ((associated ? 2U : 0U) << 1) |
                           ((u32)sma_hash << 16) | ((u32)tma_hash << 24));
    put_le32(cam_cmd + 16, (u32)sma[0] | ((u32)sma[1] << 8) |
                           ((u32)sma[2] << 16) | ((u32)sma[3] << 24));
    put_le32(cam_cmd + 20, (u32)sma[4] | ((u32)sma[5] << 8) |
                           ((u32)tma[0] << 16) | ((u32)tma[1] << 24));
    put_le32(cam_cmd + 24, (u32)tma[2] | ((u32)tma[3] << 8) |
                           ((u32)tma[4] << 16) | ((u32)tma[5] << 24));
    put_le32(cam_cmd + 36, (u32)(aid & 0x0FFFU)); /* sec_ent_mode = 0 (NONE) */
    put_le32(cam_cmd + 48, (BSSID_CAM_ENT_SIZE << 16));
    put_le32(cam_cmd + 52, 1U | (0x3FU << 2) | ((u32)bssid[0] << 16) | ((u32)bssid[1] << 24));
    put_le32(cam_cmd + 56, (u32)bssid[2] | ((u32)bssid[3] << 8) |
                           ((u32)bssid[4] << 16) | ((u32)bssid[5] << 24));
    (void)rtw89_send_h2c(H2C_CAT_MAC, H2C_CL_MAC_ADDR_CAM_UPDATE, H2C_FUNC_MAC_ADDR_CAM_UPD,
                         false, true, cam_cmd, sizeof(cam_cmd));

    /* 7. Default CMAC table (macid=0, RF_A, txpwr_mode=0) */
    u8 cmc_cmd[68];
    memset(cmc_cmd, 0, sizeof(cmc_cmd));
    put_le32(cmc_cmd + 0,  (1U << 7));       /* MACID=0, OP=1 */
    put_le32(cmc_cmd + 36, (1U << 21));      /* mask MGQ_RPT_EN=0 */
    put_le32(cmc_cmd + 52, (0x7U << 9));     /* mask TXPWR_MODE=0 */
    put_le32(cmc_cmd + 24, (1U << 16));      /* NTX_PATH_EN = RF_A */
    put_le32(cmc_cmd + 56, 0xFFFF0000U);     /* mask NTX_PATH_EN + PATH_MAP + ANTSEL */
    (void)rtw89_send_h2c(H2C_CAT_MAC, H2C_CL_MAC_FR_EXCHG, H2C_FUNC_MAC_CCTLINFO_UD,
                         false, true, cmc_cmd, sizeof(cmc_cmd));

    g_vif_created = true;
    /* Drain C2H ACKs briefly */
    u64 dl = timer_now_ns() + 15000000ULL;
    while (timer_now_ns() < dl) {
        (void)rtw89_poll_rxq();
        timer_busy_wait_us(500);
    }
}

/* ---------- RTL8851B BB/RF Init, Coex Grant, Calibrations & 2.4 GHz Tuning ---------- */
static void rtw8851b_bb_reset_all(void) {
    phy_w32_mask(R_S0_HW_SI_DIS, (0x7U << 28), 0x7U);
    timer_busy_wait_us(1);
    phy_w32_mask(R_RSTB_ASYNC, (1U << 1), 1U);
    phy_w32_mask(R_RSTB_ASYNC, (1U << 1), 0U);
    phy_w32_mask(R_S0_HW_SI_DIS, (0x7U << 28), 0x0U);
    phy_w32_mask(R_RSTB_ASYNC, (1U << 1), 1U);
}

static void rtw8851b_bb_reset(void) {
    phy_w32_mask(R_P0_TXPW_RSTB, (0x3U << 30), 0x1U);
    phy_w32_set(R_P0_TSSI_TRK, (1U << 30));
    rtw8851b_bb_reset_all();
    phy_w32_mask(R_P0_TXPW_RSTB, (0x3U << 30), 0x3U);
    phy_w32_clr(R_P0_TSSI_TRK, (1U << 30));
}

static void rtw8851b_bb_reset_en(bool en) {
    if (en) {
        phy_w32_mask(R_S0_HW_SI_DIS, (0x7U << 28), 0x0U);
        phy_w32_mask(R_RSTB_ASYNC, (1U << 1), 1U);
        phy_w32_mask(R_RXCCA, (1U << 31), 0U);
        phy_w32_mask(R_PD_CTRL, (1U << 9), 0U);
    } else {
        phy_w32_mask(R_RXCCA, (1U << 31), 1U);
        phy_w32_mask(R_PD_CTRL, (1U << 9), 1U);
        phy_w32_mask(R_S0_HW_SI_DIS, (0x7U << 28), 0x7U);
        timer_busy_wait_us(1);
        phy_w32_mask(R_RSTB_ASYNC, (1U << 1), 0U);
    }
}

static void rtw8851b_bb_gpio_trsw(u8 tx_path_en, u8 trsw_tx, u8 trsw_rx,
                                  u8 trsw_a, u8 trsw_b) {
    u32 sh = 16U + ((u32)tx_path_en * 4U + (u32)trsw_tx * 2U + (u32)trsw_rx) * 2U;
    u32 val = ((trsw_a & 1U) << 1) | (trsw_b & 1U);
    phy_w32_mask(R_P0_TRSW, (0x3U << sh), val);
}

static void rtw8851b_bb_gpio_init(void) {
    phy_w32_set(R_P0_TRSW, (1U << 1));
    phy_w32_clr(R_P0_TRSW, (1U << 2));
    phy_w32_clr(R_P0_TRSW, (0x7U << 5));
    phy_w32(R_RFE_SEL0_BASE, 0x77777777U);
    phy_w32(R_RFE_SEL32_BASE, 0x77777777U);
    phy_w32(R_RFE_E_A2, 0xFFFFFFFFU);
    phy_w32(R_RFE_O_SEL_A2, 0);
    phy_w32(R_RFE_SEL0_A2, 0);
    phy_w32(R_RFE_SEL32_A2, 0);

    rtw8851b_bb_gpio_trsw(0, 0, 0, 0, 1);
    rtw8851b_bb_gpio_trsw(0, 0, 1, 1, 0);
    rtw8851b_bb_gpio_trsw(0, 1, 0, 1, 0);
    rtw8851b_bb_gpio_trsw(0, 1, 1, 1, 0);
    rtw8851b_bb_gpio_trsw(1, 0, 0, 0, 1);
    rtw8851b_bb_gpio_trsw(1, 0, 1, 1, 0);
    rtw8851b_bb_gpio_trsw(1, 1, 0, 1, 0);
    rtw8851b_bb_gpio_trsw(1, 1, 1, 1, 0);
}

static void rtw8851b_set_bb_gpio(u8 gpio_idx, bool inv, u8 src_sel) {
    u32 addr = R_RFE_SEL0_A2 + (u32)(gpio_idx / 16U) * 4U;
    u32 mask = 0x3U << ((gpio_idx % 16U) * 2U);
    phy_w32_mask(addr, mask, 0);
    phy_w32_mask(R_RFE_INV0, (1U << gpio_idx), inv ? 1U : 0U);
    addr = R_RFE_SEL0_BASE + (u32)(gpio_idx / 8U) * 4U;
    mask = 0xFU << ((gpio_idx % 8U) * 4U);
    phy_w32_mask(addr, mask, src_sel);
}

static void rtw8851b_rfe_gpio(void) {
    if (g_rtw.rfe_type <= 50 && (g_rtw.rfe_type % 3) == 2) {
        rtw8851b_set_bb_gpio(16, true, 8);
        rtw8851b_set_bb_gpio(17, false, 8);
        w8_mask(R_AX_GPIO16_23_FUNC_SEL, 0x0FU, 8);
        w8_mask(R_AX_GPIO16_23_FUNC_SEL, 0xF0U, 8);
    }
}

static void rtw8851b_bb_sethw(void) {
    phy_w32_clr(R_P0_EN_SOUND_WO_NDP, (1U << 1));
    for (u32 addr = R_AX_PWR_MACID_LMT_TABLE0; addr <= R_AX_PWR_MACID_LMT_TABLE127; addr += 4U) {
        w32(addr, 0);
    }
    rtw8851b_bb_gpio_init();
    r32_clr(R_AX_PWR_NORM_FORCE1, (1U << 5));
    r32_set(R_AX_PWR_NORM_FORCE1, (1U << 6));
    /* init_txpwr_unit */
    w32(R_AX_PWR_UL_CTRL2, 0x07763333U);
    w32(R_AX_PWR_COEXT_CTRL, 0x01EBF000U);
    w32(R_AX_PWR_UL_CTRL0, 0x0002F8FFU);
    r32_set(R_AX_PWR_UL_TB_CTRL, (1U << 31));
    w32(R_AX_PWR_UL_TB_1T, 0);
    w32(R_AX_PWR_UL_TB_2T, 0x1DU);
}

static void rtw8851b_ctrl_btg_bt_rx(bool en) {
    if (en) {
        phy_w32_mask(R_PATH0_BAND_SEL_V1, (1U << 19), 1);
        phy_w32_mask(R_PATH0_BAND_SEL_V1, (1U << 22), 1);
        phy_w32_mask(R_PATH0_G_LNA6_OP1DB_V1, (0xFFU << 24), 0x20U);
        phy_w32_mask(R_PATH0_G_TIA0_LNA6_OP1DB_V1, 0xFFU, 0x30U);
        phy_w32_mask(R_PMAC_GNT, (0xFU << 17), 0x0U);
        phy_w32_mask(R_CHBW_MOD_V1, (1U << 14), 1);
        phy_w32_mask(R_FC0_BW_V1, (0xFU << 22), 1);
        phy_w32_mask(R_BT_DYN_DC_EST_EN_V1, (1U << 31), 1);
        phy_w32_mask(R_GNT_BT_WGT_EN, (1U << 21), 1);
    } else {
        phy_w32_mask(R_PATH0_BAND_SEL_V1, (1U << 19), 0);
        phy_w32_mask(R_PATH0_BAND_SEL_V1, (1U << 22), 0);
        phy_w32_mask(R_PATH0_G_LNA6_OP1DB_V1, (0xFFU << 24), 0x80U);
        phy_w32_mask(R_PATH0_G_TIA0_LNA6_OP1DB_V1, 0xFFU, 0x80U);
        phy_w32_mask(R_PMAC_GNT, (0xFU << 17), 0xCU);
        phy_w32_mask(R_CHBW_MOD_V1, (1U << 14), 0);
        phy_w32_mask(R_FC0_BW_V1, (0xFU << 22), 0);
        phy_w32_mask(R_BT_DYN_DC_EST_EN_V1, (1U << 31), 1);
        phy_w32_mask(R_GNT_BT_WGT_EN, (1U << 21), 0);
    }
}

static void rtw8851b_bb_cfg_txrx_path(void) {
    phy_w32_mask(R_CHBW_MOD_V1, 0xFU, 1);
    phy_w32_mask(R_FC0_BW_V1, (0xFU << 14), 1);
    phy_w32_mask(R_FC0_BW_V1, (0xFU << 18), 1);
    phy_w32_mask(R_RXHT_MCS_LIMIT, (0x3U << 8), 0);
    phy_w32_mask(R_RXHT_MCS_LIMIT, (0x3U << 21), 0);
    phy_w32_mask(R_RXHE, (0xFFU << 6), 4);
    phy_w32_mask(R_RXHE, (0x7U << 14), 0);
    phy_w32_mask(R_RXHE, (0x7U << 23), 0);
    phy_w32_mask(R_P0_TXPW_RSTB, (0x3U << 30), 1);
    phy_w32_mask(R_P0_TXPW_RSTB, (0x3U << 30), 3);
    phy_w32_mask(R_MAC_SEL, (0x7U << 2), 0);
}

static void rtw8851b_aack(void) {
    u32 tmp05 = rf_read(RR_RSV1, RFREG_MASK);
    u32 tmpd3 = rf_read(RR_LCK_TRG, RFREG_MASK);
    (void)rf_write(RR_MOD, (0xFU << 16), 0x3);
    (void)rf_write(RR_RSV1, RFREG_MASK, 0x0);
    (void)rf_write(RR_LCK_TRG, (1U << 4), 0x0);

    for (int rek = 0; rek < 4; rek++) {
        (void)rf_write(RR_AACK, RFREG_MASK, 0x8201E);
        (void)rf_write(RR_AACK, RFREG_MASK, 0x8201F);
        timer_busy_wait_us(100);
        u64 dl = timer_now_ns() + 2000000ULL;
        while (rf_read(0xD0U, (1U << 16)) == 0 && timer_now_ns() < dl) {
            timer_busy_wait_us(10);
        }
        (void)rf_write(RR_VCI, (1U << 7), 0x1);
        bool all_nz = true;
        for (u32 i = 0; i < 4; i++) {
            (void)rf_write(RR_VCO, (0x3U << 8), i);
            if (rf_read(RR_IBD, 0x1FU) == 0) all_nz = false;
        }
        (void)rf_write(RR_VCI, (1U << 7), 0x0);
        if (all_nz) break;
    }
    (void)rf_write(RR_RSV1, RFREG_MASK, tmp05);
    (void)rf_write(RR_LCK_TRG, RFREG_MASK, tmpd3);
}

static void rtw8851b_rck(void) {
    u32 rf5 = rf_read(RR_RSV1, RFREG_MASK);
    (void)rf_write(RR_RSV1, 1U, 0x0);
    (void)rf_write(RR_MOD, (0xFU << 16), 0x3);
    (void)rf_write(RR_RCKC, RFREG_MASK, 0x00240);
    u64 dl = timer_now_ns() + 100000ULL;
    while (rf_read(RR_RCKS, (1U << 3)) == 0 && timer_now_ns() < dl) {
        timer_busy_wait_us(2);
    }
    u32 rck_val = rf_read(RR_RCKC, (0x1FU << 10));
    (void)rf_write(RR_RCKC, RFREG_MASK, rck_val);
    (void)rf_write(RR_RSV1, RFREG_MASK, rf5);
}

static void rtw8851b_rx_dck(void) {
    u32 rf5 = rf_read(RR_RSV1, RFREG_MASK);
    (void)rf_write(RR_RSV1, 1U, 0x0);
    (void)rf_write(RR_MOD, (0xFU << 16), 0x3);
    (void)rf_write(RR_DCK, 1U, 0x0);
    (void)rf_write(RR_DCK, 1U, 0x1);
    u64 dl = timer_now_ns() + 5000000ULL;
    while (rf_read(RR_DCK, (1U << 8)) == 0 && timer_now_ns() < dl) {
        timer_busy_wait_us(10);
    }
    (void)rf_write(RR_DCK, 1U, 0x0);
    u32 val_i = rf_read(RR_DCK, (0xFU << 16));
    u32 val_q = rf_read(RR_DCK1, (0xFU << 16));
    (void)rf_write(RR_LUTWE2, (1U << 6), 0x1);
    (void)rf_write(RR_LUTWA, RFREG_MASK, 0x3);
    (void)rf_write(RR_LUTWD0, RFREG_MASK, (val_q << 4) | val_i);
    (void)rf_write(RR_LUTWE2, (1U << 6), 0x0);
    (void)rf_write(RR_RSV1, RFREG_MASK, rf5);
}

static bool rtw8851b_set_s0_arfc18(u32 val) {
    u32 bak = rf_read(RR_LDO, RFREG_MASK);
    (void)rf_write(RR_LDO, (0x7U << 6), 0x1);
    (void)rf_write(RR_CFGCH, RFREG_MASK, val);
    u64 dl = timer_now_ns() + 2000000ULL;
    bool ok = false;
    for (;;) {
        if (rf_read(RR_LPF, (1U << 8)) == 0) { ok = true; break; }
        if (timer_now_ns() >= dl) break;
        timer_busy_wait_us(5);
    }
    (void)rf_write(RR_LDO, RFREG_MASK, bak);
    return ok;
}

static void rtw8851b_lck_check(void) {
    if (rf_read(RR_SYNFB, (1U << 15)) == 0) {
        (void)rf_write(RR_MMD, (1U << 8), 0x1);
        (void)rf_write(RR_MMD, (1U << 6), 0x0);
        (void)rf_write(RR_MMD, (1U << 6), 0x1);
        (void)rf_write(RR_MMD, (1U << 8), 0x0);
    }
    timer_busy_wait_us(10);
    if (rf_read(RR_SYNFB, (1U << 15)) == 0) {
        (void)rf_write(RR_LCK_TRG, (1U << 8), 0x1);
        u32 tmp = rf_read(RR_CFGCH, RFREG_MASK);
        (void)rtw8851b_set_s0_arfc18(tmp);
        (void)rf_write(RR_LCK_TRG, (1U << 8), 0x0);
    }
    if (rf_read(RR_SYNFB, (1U << 15)) == 0) {
        u32 tp = rf_read(RR_POW, RFREG_MASK);
        (void)rf_write(RR_POW, RFREG_MASK, tp);
        u32 ts = rf_read(RR_SX, RFREG_MASK);
        (void)rf_write(RR_SX, RFREG_MASK, ts);
        (void)rf_write(RR_SYNLUT, (1U << 4), 0x1);
        (void)rf_write(RR_POW, (0x3U << 2), 0x0);
        (void)rf_write(RR_POW, (0x3U << 2), 0x3);
        (void)rf_write(RR_SYNLUT, (1U << 4), 0x0);
        (void)rf_write(RR_LCK_TRG, (1U << 8), 0x1);
        u32 tmp = rf_read(RR_CFGCH, RFREG_MASK);
        (void)rtw8851b_set_s0_arfc18(tmp);
        (void)rf_write(RR_LCK_TRG, (1U << 8), 0x0);
    }
}

static void rtw8851b_set_txpwr_ref(void) {
    w32_mask(R_AX_PWR_RATE_CTRL, (0x3FFFFU << 10), 0);
    /* OFDM & CCK 0 dB ref: tssi_ofst_cw=0xAC, pwr_cw=0x138, ref=0 */
    phy_w32_mask(0x5804U, 0x07FFFFFFU, 0x02B27000U);
    phy_w32_mask(0x5808U, 0x07FFFFFFU, 0x02B27000U);
}

static void rtw8851b_set_txpwr_2g(void) {
    /* txpwr_factor_mac = 1 (0.5 dBm units): 0x22 = 17.0 dBm, 0x24 = 18.0 dBm */
    for (u32 i = 0; i < 7; i++) {
        w32(R_AX_PWR_BY_RATE_TABLE0 + i * 4U, 0x22222222U);
    }
    w32_mask(R_AX_PWR_RATE_OFST_CTRL, 0xFFFFFU, 0);
    for (u32 i = 0; i < 10; i++) {
        w32(R_AX_PWR_LMT_TABLE0 + i * 4U, 0x24242424U);
    }
    for (u32 i = 0; i < 6; i++) {
        w32(R_AX_PWR_RU_LMT_TABLE0 + i * 4U, 0x24242424U);
    }
    phy_w32_mask(R_DCFO_OPT, (0x3U << 24), 0);
}

static void rtw8851b_set_channel_2g(u8 ch) {
    static const u32 barker_th[14] = {
        0x1CFEA, 0x1D0E1, 0x1D1D7, 0x1D2CD, 0x1D3C3, 0x1D4B9, 0x1D5B0,
        0x1D6A6, 0x1D79C, 0x1D892, 0x1D988, 0x1DA7F, 0x1DB75, 0x1DDC4
    };
    static const u32 cck_th[14] = {
        0x27DE3, 0x27F35, 0x28088, 0x281DA, 0x2832D, 0x2847F, 0x285D2,
        0x28724, 0x28877, 0x289C9, 0x28B1C, 0x28C6E, 0x28DC1, 0x290ED
    };
    if (ch < 1) ch = 1;
    if (ch > 13) ch = 13;

    /* set_channel_help(enter=true) */
    u16 tx_en = r16(R_AX_CTN_TXEN);
    w16(R_AX_CTN_TXEN, 0);
    r32_clr(R_AX_PPDU_STAT, 1U);
    phy_w32_mask(R_P0_TXPW_RSTB, (1U << 30), 0x1);
    phy_w32_mask(R_P0_TSSI_TRK, (1U << 30), 0x1);
    phy_w32_mask(R_ADC_FIFO, (0xFFU << 24), 0xF);
    timer_busy_wait_us(40);
    rtw8851b_bb_reset_en(false);

    /* set_channel_mac (20 MHz, 2.4 GHz) */
    w8_mask(R_AX_WMAC_RFMOD, 0x3U, 0);
    w32(R_AX_TX_SUB_CARRIER_VALUE, 0);
    w8(R_AX_TXRATE_CHK, (u8)((r8(R_AX_TXRATE_CHK) | (1U << 4)) & (u8)(~0x3U)));

    /* set_channel_bb */
    phy_w32_mask(R_RXSCOBC, 0x7FFFFU, barker_th[ch - 1]);
    phy_w32_mask(R_RXSCOCCK, 0x7FFFFU, cck_th[ch - 1]);
    phy_w32_mask(R_PATH0_BAND_SEL_V1, (1U << 17), 1); /* 2G */
    u32 sco = (ch == 1) ? 109U : (ch <= 6) ? 108U : (ch <= 10) ? 107U : 106U;
    phy_w32_mask(R_FC0_BW_V1, 0x7FU, sco);

    /* CCK TXFIR (ch 1..13) */
    phy_w32_mask(R_TXFIR0, 0xFFFFFFU, 0x3D23FFU);
    phy_w32_mask(R_TXFIR2, 0xFFFFFFU, 0x29B354U);
    phy_w32_mask(R_TXFIR4, 0xFFFFFFU, 0x0FC1C8U);
    phy_w32_mask(R_TXFIR6, 0xFFFFFFU, 0xFDB053U);
    phy_w32_mask(R_TXFIR8, 0xFFFFFFU, 0xF86F9AU);
    phy_w32_mask(R_TXFIRA, 0xFFFFFFU, 0xFAEF92U);
    phy_w32_mask(R_TXFIRC, 0xFFFFFFU, 0xFE5FCCU);
    phy_w32_mask(R_TXFIRE, 0xFFFFFFU, 0xFFDFF5U);

    /* ctrl_bw (20 MHz) + bw_setting */
    phy_w32_mask(R_FC0_BW_V1, (0x3U << 30), 0);
    phy_w32_mask(R_CHBW_MOD_V1, (0x3U << 12), 0);
    phy_w32_mask(R_CHBW_MOD_V1, (0xFU << 8), 0);
    u32 adc_bw = (g_rtw.adc_td == 0x11) ? 5U : (g_rtw.adc_td == 0x09) ? 3U : 4U;
    phy_w32_mask(R_P0_CFCH_BW1, (0xFU << 5), adc_bw);
    phy_w32_mask(R_DRCK, (0x1FU << 17), 0xFU);
    phy_w32_mask(R_ADCMOD, (0xFFFFU << 16), 0xAU);
    phy_w32_mask(R_DCIM, (0xFFU << 16), 0x3U);
    phy_w32_mask(R_P0_CFCH_BW0, (0xFU << 7), 0x8U);
    phy_w32_mask(R_P0_CFCH_BW0, (0xFU << 11), 0x2U);
    phy_w32_mask(R_P0_CFCH_BW0, (0x3U << 26), 0x2U);
    phy_w32_mask(R_DCIM, (0x3U << 13), 0x2U);
    phy_w32_mask(R_WDADC, (0x3U << 4), 0x2U);
    phy_w32_mask(R_ADDCK0D, (1U << 16), 0x0U);
    phy_w32_mask(R_P0_RXCK, (0x1FFU << 23), 0x92U);

    /* ctrl_cck_en(true) */
    phy_w32_mask(R_RXCCA, (1U << 31), 0);
    phy_w32_mask(R_PD_ARBITER_OFF, (1U << 31), 0);
    phy_w32_mask(R_UPD_CLK_ADC, (1U << 5), 1);

    /* disable 5G CSI / 5M mask */
    phy_w32_mask(R_SEG0CSI_EN_V1, (1U << 23), 0);
    phy_w32_mask(R_PATH0_5MDET_V1, (1U << 12), 0);
    phy_w32_mask(R_ASSIGN_SBD_OPT_V1, (1U << 31), 0);

    /* encode chan idx (2.4G: raw ch) */
    phy_w32_mask(R_MAC_PIN_SEL, (0xFFU << 16), ch);

    /* set_cfr */
    if (ch == 1 || ch == 13) {
        phy_w32_mask(R_PATH0_TX_CFR, 0x3FFU, 0xF8U);
        phy_w32_mask(R_PATH0_TX_CFR, (0x3FFU << 10), 0x120U);
        phy_w32_mask(R_PATH0_TX_POLAR_CLIPPING, (0xFU << 12), 0x0U);
        phy_w32_mask(R_PATH0_TX_POLAR_CLIPPING, (0xFU << 16), 0x3U);
    } else {
        phy_w32_mask(R_PATH0_TX_CFR, 0x3FFU, 0x120U);
        phy_w32_mask(R_PATH0_TX_CFR, (0x3FFU << 10), 0x3FFU);
        phy_w32_mask(R_PATH0_TX_POLAR_CLIPPING, (0xFU << 12), 0x3U);
        phy_w32_mask(R_PATH0_TX_POLAR_CLIPPING, (0xFU << 16), 0x7U);
    }
    rtw8851b_bb_reset_all();

    /* set_channel_rf (dav=true then dav=false, 20 MHz) */
    u32 r18_clr = (0x3U << 16) | (1U << 15) | (1U << 14) | (1U << 13) | (0x3U << 8) | 0xFFU;
    for (int dav = 1; dav >= 0; dav--) {
        u32 addr = dav ? RR_CFGCH : RR_CFGCH_V1;
        u32 v = rf_read(addr, RFREG_MASK);
        if (v == 0xFFFFFFFFU) continue;
        v = (v & ~r18_clr) | (u32)ch;
        v = (v & ~((1U << 15) | (1U << 14) | (1U << 13) | (1U << 12))) | (1U << 12);
        v &= RFREG_MASK;
        if (dav) {
            if (rtw8851b_set_s0_arfc18(v)) rtw8851b_lck_check();
        } else {
            (void)rf_write(addr, RFREG_MASK, v);
        }
        (void)rf_write(RR_LCKST, 1U, 0);
        (void)rf_write(RR_LCKST, 1U, 1);

        /* _bw_setting(20M) */
        v = rf_read(addr, RFREG_MASK);
        if (v == 0xFFFFFFFFU) continue;
        v = (v & ~(0x3U << 10)) | (0x3U << 10);
        v = (v & ~((1U << 15) | (1U << 14) | (1U << 13) | (1U << 12))) | (1U << 12);
        (void)rf_write(addr, RFREG_MASK, v & RFREG_MASK);
    }
    /* _rxbb_bw(20M) */
    (void)rf_write(RR_LUTWE2, (1U << 2), 0x1);
    (void)rf_write(RR_LUTWA, 0x1FU, 0x12);
    (void)rf_write(RR_LUTWD0, 0x3FU, 0x1B);
    (void)rf_write(RR_LUTWE2, (1U << 2), 0x0);

    /* set_channel_help(enter=false) */
    rtw8851b_set_txpwr_2g();
    w32(R_AX_PPDU_STAT, (1U << 0) | (1U << 1) | (1U << 3) | (1U << 5));
    w32_mask(R_AX_HW_RPT_FWD, 0x3U, 1);
    phy_w32_mask(R_ADC_FIFO, (0xFFU << 24), 0x0);
    phy_w32_mask(R_P0_TXPW_RSTB, (1U << 30), 0x0);
    phy_w32_mask(R_P0_TSSI_TRK, (1U << 30), 0x0);
    rtw8851b_bb_reset_en(true);
    w16(R_AX_CTN_TXEN, tx_en);

    g_rtw.cur_channel = ch;
}

static void rtw89_load_bb_table(const Rtw89Reg2 *tbl, u32 len) {
    for (u32 i = 0; i < len; i++) {
        u32 a = tbl[i].addr;
        u32 d = tbl[i].data;
        if (a == 0xFEU)      timer_busy_wait_us(50000);
        else if (a == 0xFDU) timer_busy_wait_us(5000);
        else if (a == 0xFCU) timer_busy_wait_us(1000);
        else if (a == 0xFBU) timer_busy_wait_us(50);
        else if (a == 0xFAU) timer_busy_wait_us(5);
        else if (a == 0xF9U) timer_busy_wait_us(1);
        else if (d == 0xBABECAFEU) continue;
        else phy_w32(a, d);
    }
}

static void rtw89_load_radioa_table(void) {
    u32 h2c_cnt = 0;
    u8 page = 0;
    for (u32 i = 0; i < rtw8851b_phy_radioa_regs_len; i++) {
        u32 a = rtw8851b_phy_radioa_regs[i].addr;
        u32 d = rtw8851b_phy_radioa_regs[i].data;
        if (a == 0xFEU) {
            timer_busy_wait_us(50000);
            continue;
        }
        (void)rf_write(a, RFREG_MASK, d);
        if (a >= 0x100U) {
            g_rf_h2c_buf[h2c_cnt++] = (a << 20) | (d & RFREG_MASK);
            if (h2c_cnt == 250U) {
                (void)rtw89_send_h2c(H2C_CAT_OUTSRC, H2C_CL_OUTSRC_RF_REG_A, page++,
                                     false, false, (const u8 *)g_rf_h2c_buf, h2c_cnt * 4U);
                h2c_cnt = 0;
            }
        }
    }
    if (h2c_cnt > 0) {
        (void)rtw89_send_h2c(H2C_CAT_OUTSRC, H2C_CL_OUTSRC_RF_REG_A, page,
                             false, false, (const u8 *)g_rf_h2c_buf, h2c_cnt * 4U);
    }
}

static void rtw89_stage2_bb_rf_init(void) {
    /* Reset BB/RF */
    rtw8851b_mac_disable_bb_rf();
    timer_busy_wait_us(500);
    rtw8851b_mac_enable_bb_rf();
    timer_busy_wait_us(500);

    /* Load BB table, sethw, RFE GPIO, reset */
    rtw89_load_bb_table(rtw8851b_phy_bb_regs, rtw8851b_phy_bb_regs_len);
    rtw8851b_bb_sethw();
    rtw8851b_rfe_gpio();
    rtw8851b_bb_reset();

    /* Load RadioA table (and push addr >= 0x100 via H2C) */
    rtw89_load_radioa_table();

    /* Preinit NCTL and load NCTL table */
    phy_w32_set(R_IOQ_IQK_DPK, 0x3U);
    phy_w32_set(R_GNT_BT_WGT_EN, 0x1U);
    phy_w32_set(R_P0_PATH_RST, 0x08000000U);
    phy_w32(R_NCTL_CFG, 0x8U);
    u64 dl = timer_now_ns() + 2000000ULL;
    while (timer_now_ns() < dl) {
        phy_w32(0x8080U, 0x4U);
        timer_busy_wait_us(1);
        if (phy_r32(0x8080U) == 0x4U) break;
        timer_busy_wait_us(10);
    }
    rtw89_load_bb_table(rtw8851b_phy_nctl_regs, rtw8851b_phy_nctl_regs_len);

    /* Coex / Antenna grant to WiFi */
    w8(R_AX_SYS_SDIO_CTRL + 3, (u8)(r8(R_AX_SYS_SDIO_CTRL + 3) | (1U << 2)));
    (void)rtw89_mac_write_lte(R_AX_LTE_SW_CFG_1,
                              (1U << 13) | (1U << 9) | (1U << 12) |
                              (1U << 8)  | (1U << 14) | (1U << 10));
    (void)rf_write(RR_WLSEL, RFREG_MASK, 0x0);
    (void)rf_write(RR_LUTWE, RFREG_MASK, (1U << 17));
    for (u32 g = 0; g < 6; g++) {
        (void)rf_write(RR_LUTWA, RFREG_MASK, g);
        (void)rf_write(RR_LUTWD0, RFREG_MASK, 0x5FFU);
    }
    (void)rf_write(RR_LUTWE, RFREG_MASK, 0x0);
    rtw8851b_ctrl_btg_bt_rx((g_rtw.rfe_type % 3) == 1);

    /* TX/RX path, TX power reference & PPDU status reporting */
    rtw8851b_bb_cfg_txrx_path();
    rtw8851b_set_txpwr_ref();
    w32(R_AX_PPDU_STAT, (1U << 0) | (1U << 1) | (1U << 3) | (1U << 5));
    w32_mask(R_AX_HW_RPT_FWD, 0x3U, 1);

    /* Compact RF calibrations & initial tune to 2.4 GHz channel 1 */
    rtw8851b_aack();
    rtw8851b_rck();
    rtw8851b_set_channel_2g(1);
    rtw8851b_rx_dck();

    g_rtw.rf18_reg = rf_read(RR_CFGCH, RFREG_MASK);
    g_rtw.rf_ok = (g_rtw.rf18_reg != 0 &&
                   g_rtw.rf18_reg != 0xFFFFFFFFU &&
                   (g_rtw.rf18_reg & 0xFFU) == 1U);
}

static void rtw89_dwell_poll_busy(u32 dwell_ms) {
    u64 dl = timer_now_ns() + (u64)dwell_ms * 1000000ULL;
    while (timer_now_ns() < dl) {
        (void)rtw89_poll_rxq();
        rtw89_poll_rpq();
        timer_busy_wait_us(500);
    }
}

static bool rtw89_stage2_init(void) {
    g_rtw.stage2_ok = false;
    g_rtw.stage2_err[0] = 0;

    /* Step 1: Analog RF power + enable BB/RF */
    g_rtw.stage2_step = 1;
    rtw8851b_analog_rf_pwr();
    rtw8851b_mac_enable_bb_rf();

    /* Step 2: MAC sys_init_ax */
    g_rtw.stage2_step = 2;
    rtw89_stage2_mac_sys_init();

    /* Step 3: trx_init_ax (DLE SCC, HFC, STA_SCH, MPDU, SEC, CMAC0, RPR) */
    g_rtw.stage2_step = 3;
    if (!rtw89_stage2_trx_init()) return false;

    /* Step 4: PCIe RXQ/RPQ/ACH0/CH8 rings + mac_post_init */
    g_rtw.stage2_step = 4;
    if (!rtw89_stage2_pci_rings_init()) return false;

    /* Step 5: Live WCPU H2C -> C2H round-trip self-check */
    g_rtw.stage2_step = 5;
    static const u8 log_off[12] = {0};
    if (rtw89_send_h2c(H2C_CAT_MAC, H2C_CL_FW_INFO, H2C_FUNC_LOG_CFG,
                       true, true, log_off, sizeof(log_off))) {
        u64 dl = timer_now_ns() + 100000000ULL;
        while (timer_now_ns() < dl) {
            (void)rtw89_poll_rxq();
            rtw89_poll_rpq();
            if (g_rtw.c2h_pkts > 0) {
                g_rtw.c2h_ok = true;
                break;
            }
            timer_busy_wait_us(200);
        }
    }

    /* Step 6: RTL8851B BB + RF + Coex + Calibration */
    g_rtw.stage2_step = 6;
    rtw89_stage2_bb_rf_init();

    /* Step 7: Fast passive boot scan on channels 1, 6, 11 (130 ms each) */
    g_rtw.stage2_step = 7;
    static const u8 boot_chs[3] = { 1, 6, 11 };
    for (u32 i = 0; i < 3; i++) {
        rtw8851b_set_channel_2g(boot_chs[i]);
        rtw89_dwell_poll_busy(130);
    }
    g_rtw.rxq_idx_reg = r32(R_AX_RXQ_RXBD_IDX);
    g_rtw.rpq_idx_reg = r32(R_AX_RPQ_RXBD_IDX);
    g_rtw.stage2_ok = true;
    strncpy(g_rtw.status,
            g_scan_ap_count > 0 ? "Stage 2 READY (APs detected)" : "Stage 2 READY (radio listening)",
            sizeof(g_rtw.status) - 1);
    return true;
}
/* ---------- Public Entry Points ---------- */
void rtw89_init(u64 fw_phys, u64 fw_size) {
    memset(&g_rtw, 0, sizeof(g_rtw));
    strncpy(g_rtw.status, "Not detected (present on N150 hardware)", sizeof(g_rtw.status) - 1);

    if (fw_phys != 0 && fw_size > 0) {
        g_rtw.fw_present = true;
        g_rtw.fw_size = fw_size;
    }

    const PciDevice *target = NULL;
    u32 n = pci_device_count();
    for (u32 i = 0; i < n; i++) {
        const PciDevice *d = pci_device(i);
        if (!d || d->vendor_id != 0x10EC) continue;
        bool is_rtw = (d->device_id == 0xB851 || d->device_id == 0xB852 ||
                       d->device_id == 0xB85B || d->device_id == 0x8852 ||
                       d->device_id == 0xC852 || (d->class_code == 0x02 && d->subclass == 0x80));
        if (is_rtw) { target = d; break; }
    }

    /* Always verify bundled firmware image even in QEMU (no PCIe WiFi card) */
    Rtw89ParsedFw parsed;
    memset(&parsed, 0, sizeof(parsed));
    u64 bar_sz = 0x40000ULL;
    if (target) {
        u64 raw_sz = (target->bar[2] != 0 && !target->bar_is_io[2]) ? target->bar_size[2] : target->bar_size[0];
        bar_sz = raw_sz;
        if (bar_sz < 0x20000ULL) bar_sz = 0x40000ULL;
        if (bar_sz > 0x100000ULL) bar_sz = 0x100000ULL;
    }
    if (g_rtw.fw_present) {
        const u8 *fw_blob = (const u8 *)phys_to_virt(fw_phys);
        u8 target_cv = 0;
        if (target && target->bar[2] != 0 && !target->bar_is_io[2]) {
            pci_set_power_d0(target);
            pci_disable_aspm(target);
            pci_enable_mmio_busmaster(target);
            pci_disable_intx(target);
            volatile u8 *peek = (volatile u8 *)vmm_map_mmio(target->bar[2], (usize)bar_sz);
            if (peek) {
                g_mmio = peek;
                rtw89_mask_irqs();
                g_rtw.chip_reg = r32(R_AX_SYS_CFG1);
                target_cv = (u8)((g_rtw.chip_reg & B_AX_CHIP_VER_MASK) >> 12);
            }
        }
        if (rtw89_parse_fw_image(fw_blob, (usize)fw_size, target_cv, &parsed)) {
            g_rtw.fw_parsed = true;
            g_rtw.fw_major = parsed.major;
            g_rtw.fw_minor = parsed.minor;
            g_rtw.fw_sub   = parsed.sub;
            g_rtw.fw_idx   = parsed.idx;
            g_rtw.fw_sec_count = parsed.sec_count;
            kprintf("[WIFI] FW image verified: v%u.%u.%u.%u (%u sections, %lu bytes)\n",
                    parsed.major, parsed.minor, parsed.sub, parsed.idx,
                    parsed.sec_count, fw_size);
        } else {
            kprintf("[WIFI] FW image parse FAILED (%lu bytes)\n", fw_size);
        }
    }

    if (!target) {
        kprintf("[WIFI] No Realtek rtw89 (RTL8851BE) PCIe controller present\n");
        return;
    }

    g_rtw.found = true;
    g_rtw.vid = target->vendor_id;
    g_rtw.pid = target->device_id;
    g_rtw.bus = target->bus;
    g_rtw.dev = target->dev;
    g_rtw.func = target->func;
    g_rtw.rev = target->revision;
    g_rtw.has_msix = target->has_msix;
    g_rtw.bar = (target->bar[2] != 0 && !target->bar_is_io[2]) ? target->bar[2] : target->bar[0];
    g_rtw.bar_size = bar_sz;

    if (g_rtw.bar == 0) {
        strncpy(g_rtw.status, "PCIe detected - BAR2 missing", sizeof(g_rtw.status) - 1);
        return;
    }

    pci_set_power_d0(target);
    pci_disable_aspm(target);
    pci_enable_mmio_busmaster(target);
    pci_disable_intx(target);
    if (!g_mmio) {
        g_mmio = (volatile u8 *)vmm_map_mmio(g_rtw.bar, (usize)bar_sz);
        if (!g_mmio) {
            strncpy(g_rtw.status, "MMIO mapping failed", sizeof(g_rtw.status) - 1);
            return;
        }
    }
    rtw89_mask_irqs();

    g_rtw.chip_reg = r32(R_AX_SYS_CFG1);
    g_rtw.cv = (u8)((g_rtw.chip_reg & B_AX_CHIP_VER_MASK) >> 12);
    kprintf("[WIFI] %s at %02x:%02x.%u (%04x:%04x rev=%u) bar=0x%lx chip=0x%08x (Cut %c)\n",
            rtw_chip_name(g_rtw.pid), g_rtw.bus, g_rtw.dev, g_rtw.func,
            g_rtw.vid, g_rtw.pid, g_rtw.rev, g_rtw.bar, g_rtw.chip_reg,
            (char)('A' + (g_rtw.cv & 0x0F)));

    bool pwr = rtw8851b_pwr_on();
    kprintf("[WIFI] Power: %s (0x0004=0x%08x->0x%08x 0x03F0=0x%08x 0x0070=0x%08x 0x0088=0x%08x)\n",
            pwr ? "ON" : "ERR", g_rtw.pw_ctrl_before, g_rtw.pw_ctrl_reg,
            g_rtw.pwr_state_reg, g_rtw.sdio_ctrl_reg, g_rtw.plat_en_reg);

    rtw89_efuse_read();
    if (g_rtw.mac_valid) {
        kprintf("[WIFI] EFUSE MAC=%02x:%02x:%02x:%02x:%02x:%02x (%u blocks)\n",
                g_rtw.mac[0], g_rtw.mac[1], g_rtw.mac[2],
                g_rtw.mac[3], g_rtw.mac[4], g_rtw.mac[5], g_rtw.efuse_blocks);
    } else {
        kprintf("[WIFI] EFUSE read=%u blocks=%u (0x0030=0x%08x iso=0x%08x)\n",
                g_rtw.efuse_ok ? 1U : 0U, g_rtw.efuse_blocks,
                g_rtw.efuse_ctrl_reg, g_rtw.iso_ctrl_reg);
    }

    if (!g_rtw.fw_present) {
        strncpy(g_rtw.status, "Stage 1 ready - awaiting RTW8851B.BIN", sizeof(g_rtw.status) - 1);
    } else if (!parsed.valid) {
        strncpy(g_rtw.status, "FW image parse failed", sizeof(g_rtw.status) - 1);
    } else if (!pwr) {
        strncpy(g_rtw.status, "Power-on incomplete - skipped FWDL", sizeof(g_rtw.status) - 1);
    } else {
        rtw8851b_dmac_pre_init();
        kprintf("[WIFI] DMAC pre-init: dmac=0x%08x wde=0x%08x ple=0x%08x\n",
                g_rtw.dmac_en_reg, g_rtw.wde_ini_reg, g_rtw.ple_ini_reg);
        if (rtw89_ch12_init()) {
            bool fwdl = rtw89_fw_download(&parsed);
            kprintf("[WIFI] FWDL: %s (0x01E0=0x%08x sts=%u:%s)\n",
                    fwdl ? "OK" : "FAIL",
                    g_rtw.fw_ctrl_reg, g_rtw.fwdl_sts, fwdl_sts_name(g_rtw.fwdl_sts));
            if (fwdl) {
                if (rtw89_stage2_init()) {
                    kprintf("[WIFI] Stage 2 READY: c2h=%u rf18=0x%05x rxq=%u wifi=%u bcn=%u aps=%u\n",
                            g_rtw.c2h_pkts, g_rtw.rf18_reg, g_rtw.rxq_pkts,
                            g_rtw.wifi_pkts, g_rtw.beacon_pkts, g_rtw.scan_ap_count);
                } else {
                    kprintf("[WIFI] Stage 2 FAIL at step %u: %s\n",
                            g_rtw.stage2_step, g_rtw.stage2_err);
                    rtw89_dma_stop_all();
                }
            } else {
                rtw89_dma_stop_all();
            }
        } else {
            strncpy(g_rtw.status, "CH12 DMA alloc failed", sizeof(g_rtw.status) - 1);
        }
    }
}

const Rtw89State *rtw89_state(void) {
    return &g_rtw;
}

void rtw89_fill_net_info(OliveNetInfo *out) {
    if (!out) return;
    if (g_rtw.found) {
        out->has_rtw89 = 1;
        out->rtw_vid = g_rtw.vid;
        out->rtw_pid = g_rtw.pid;
        out->rtw_bus = g_rtw.bus;
        out->rtw_dev = g_rtw.dev;
        out->rtw_func = g_rtw.func;
        out->rtw_rev = g_rtw.rev;
        out->rtw_bar = g_rtw.bar;
        out->rtw_chip_reg = g_rtw.chip_reg;
    }
    strncpy(out->rtw_status, g_rtw.status, sizeof(out->rtw_status) - 1);
}

static usize w_str(char *b, usize p, usize c, const char *s) {
    while (*s && p + 1 < c) b[p++] = *s++;
    return p;
}

static usize w_u64(char *b, usize p, usize c, u64 v) {
    char t[24]; int n = 0;
    if (v == 0) t[n++] = '0';
    else while (v > 0) { t[n++] = (char)('0' + (v % 10)); v /= 10; }
    while (n > 0 && p + 1 < c) b[p++] = t[--n];
    return p;
}

static usize w_hex(char *b, usize p, usize c, u64 v, int w) {
    static const char h[] = "0123456789abcdef";
    for (int i = w - 1; i >= 0 && p + 1 < c; i--) b[p++] = h[(v >> (i * 4)) & 0xF];
    return p;
}

static const char *sec_name(u8 sec) {
    switch (sec) {
    case RTW89_SEC_WEP:       return "WEP";
    case RTW89_SEC_WPA:       return "WPA";
    case RTW89_SEC_WPA2:      return "WPA2";
    case RTW89_SEC_WPA3:      return "WPA3";
    case RTW89_SEC_WPA2_WPA3: return "WPA2/3";
    default:                  return "OPEN";
    }
}

static usize w_ap_line(char *buf, usize p, usize max_len, const Rtw89ScanAp *ap) {
    p = w_str(buf, p, max_len, "  CH");
    if (ap->channel < 10) p = w_str(buf, p, max_len, " ");
    p = w_u64(buf, p, max_len, ap->channel);
    p = w_str(buf, p, max_len, "  ");
    i32 rssi = (i32)ap->rssi_dbm;
    if (rssi < 0) { p = w_str(buf, p, max_len, "-"); rssi = -rssi; }
    p = w_u64(buf, p, max_len, (u64)rssi);
    p = w_str(buf, p, max_len, "dBm  ");
    const char *sn = sec_name(ap->security);
    p = w_str(buf, p, max_len, sn);
    usize snl = strlen(sn);
    while (snl++ < 7) p = w_str(buf, p, max_len, " ");
    for (int i = 0; i < 6; i++) {
        if (i) p = w_str(buf, p, max_len, ":");
        p = w_hex(buf, p, max_len, ap->bssid[i], 2);
    }
    p = w_str(buf, p, max_len, "  ");
    p = w_str(buf, p, max_len, ap->ssid[0] ? ap->ssid : "<hidden>");
    p = w_str(buf, p, max_len, "\n");
    return p;
}

/* ---------- Stage 3: 802.11 STA, WPA2-PSK 4-Way Handshake & Ethernet Bridge ---------- */
static void rtw89_build_rsn_ie(u8 out[22], u8 group_cipher) {
    static const u8 base[22] = {
        48, 20,
        0x01, 0x00,
        0x00, 0x0F, 0xAC, 0x04,             /* group cipher (patched below) */
        0x01, 0x00, 0x00, 0x0F, 0xAC, 0x04, /* pairwise CCMP-128 */
        0x01, 0x00, 0x00, 0x0F, 0xAC, 0x02, /* AKM PSK */
        0x00, 0x00                          /* RSN capabilities */
    };
    memcpy(out, base, 22);
    if (group_cipher == 2 || group_cipher == 4) out[7] = group_cipher;
}

static void rtw89_set_channel_2g_safe(u8 ch) {
    u64 f = spin_lock_irqsave(&g_rtw_hw_lock);
    rtw8851b_set_channel_2g(ch);
    spin_unlock_irqrestore(&g_rtw_hw_lock, f);
}

static bool rtw89_send_null_data(bool ps_bit, bool wait_rpp, bool *out_acked) {
    if (!g_rtw.stage2_ok || !g_sta_active) return false;
    u8 null_f[24];
    memset(null_f, 0, sizeof(null_f));
    null_f[0] = 0x48; /* Data: Null Function */
    null_f[1] = (u8)(0x01U | (ps_bit ? 0x10U : 0x00U)); /* ToDS | optional PM */
    put_le16(null_f + 2, 0x013AU);
    memcpy(null_f + 4, g_target_bssid, 6);
    memcpy(null_f + 10, g_rtw.mac, 6);
    memcpy(null_f + 16, g_target_bssid, 6);

    u32 prev_done = g_rtw.tx_done;
    u64 f = spin_lock_irqsave(&g_rtw_hw_lock);
    put_le16(null_f + 22, (u16)(g_tx_seq++ << 4));
    u32 prev_rpp = 0;
    bool ok = rtw89_tx_80211_locked(false, null_f, sizeof(null_f), RTW89_HW_RATE_CCK1, &prev_rpp);
    spin_unlock_irqrestore(&g_rtw_hw_lock, f);
    if (!ok) return false;

    if (wait_rpp) {
        u64 dl = timer_now_ns() + 35000000ULL;
        while (timer_now_ns() < dl) {
            rtw89_poll_rpq();
            (void)rtw89_poll_rxq();
            if (__atomic_load_n(&g_rpp_events, __ATOMIC_RELAXED) != prev_rpp) break;
            timer_busy_wait_us(200);
        }
    }
    if (out_acked) *out_acked = (g_rtw.tx_done > prev_done);
    return true;
}

static void rtw89_send_probe_req(const char *ssid_opt) {
    if (!g_rtw.stage2_ok) return;
    u8 pr[96];
    memset(pr, 0, sizeof(pr));
    pr[0] = 0x40; /* Mgmt: Probe Request */
    put_le16(pr + 2, 0x013AU);
    memset(pr + 4, 0xFF, 6);
    memcpy(pr + 10, g_rtw.mac, 6);
    memset(pr + 16, 0xFF, 6);
    usize p = 24;
    usize sl = (ssid_opt && ssid_opt[0]) ? strlen(ssid_opt) : 0;
    if (sl > 32) sl = 32;
    pr[p++] = 0;
    pr[p++] = (u8)sl;
    if (sl > 0) { memcpy(pr + p, ssid_opt, sl); p += sl; }
    static const u8 sr[10] = { 1, 8, 0x82, 0x84, 0x8B, 0x96, 0x0C, 0x12, 0x18, 0x24 };
    static const u8 er[6]  = { 50, 4, 0x30, 0x48, 0x60, 0x6C };
    memcpy(pr + p, sr, sizeof(sr)); p += sizeof(sr);
    memcpy(pr + p, er, sizeof(er)); p += sizeof(er);

    u64 f = spin_lock_irqsave(&g_rtw_hw_lock);
    put_le16(pr + 22, (u16)(g_tx_seq++ << 4));
    (void)rtw89_tx_80211_locked(true, pr, p, RTW89_HW_RATE_CCK1, NULL);
    spin_unlock_irqrestore(&g_rtw_hw_lock, f);
}

static bool rtw89_send_eapol_key(u16 key_info, const u8 replay[8],
                                 const u8 nonce[32], const u8 *key_data, usize kd_len,
                                 const u8 kck[16], bool encrypt_frame, bool wait_rpp) {
    if (kd_len > 64) return false;
    u8 eapol[4 + 95 + 64];
    memset(eapol, 0, sizeof(eapol));
    usize body_len = 95U + kd_len;
    eapol[0] = 1; /* 802.1X-2001 */
    eapol[1] = 3; /* EAPOL-Key */
    put_be16(eapol + 2, (u16)body_len);
    eapol[4] = 2; /* RSN Key Descriptor */
    put_be16(eapol + 5, key_info);
    if (replay) memcpy(eapol + 9, replay, 8);
    if (nonce)  memcpy(eapol + 17, nonce, 32);
    put_be16(eapol + 97, (u16)kd_len);
    if (kd_len > 0 && key_data) memcpy(eapol + 99, key_data, kd_len);

    usize eapol_len = 4U + body_len;
    if (kck) {
        u8 mic[20];
        wifi_hmac_sha1(kck, 16, eapol, eapol_len, mic);
        memcpy(eapol + 81, mic, 16);
    }

    static const u8 llc[8] = { 0xAA, 0xAA, 0x03, 0x00, 0x00, 0x00, 0x88, 0x8E };
    u32 prev_rpp = 0;
    u64 f = spin_lock_irqsave(&g_rtw_hw_lock);

    u8 hdr[24];
    memset(hdr, 0, sizeof(hdr));
    hdr[0] = 0x08; /* Data */
    hdr[1] = 0x01; /* ToDS */
    put_le16(hdr + 2, 0x013AU);
    memcpy(hdr + 4, g_target_bssid, 6);
    memcpy(hdr + 10, g_rtw.mac, 6);
    memcpy(hdr + 16, g_target_bssid, 6);
    put_le16(hdr + 22, (u16)(g_tx_seq++ << 4));

    memcpy(g_tx_msdu_buf, llc, 8);
    memcpy(g_tx_msdu_buf + 8, eapol, eapol_len);
    usize msdu_len = 8U + eapol_len;

    usize frame_len = 0;
    if (encrypt_frame) {
        if (!wifi_ccmp_encrypt(&g_ptk[32], g_tx_pn++, 0, hdr, 24,
                               g_tx_msdu_buf, msdu_len, g_tx_frame_buf, &frame_len)) {
            spin_unlock_irqrestore(&g_rtw_hw_lock, f);
            return false;
        }
    } else {
        memcpy(g_tx_frame_buf, hdr, 24);
        memcpy(g_tx_frame_buf + 24, g_tx_msdu_buf, msdu_len);
        frame_len = 24U + msdu_len;
    }

    bool ok = rtw89_tx_80211_locked(false, g_tx_frame_buf, frame_len, RTW89_HW_RATE_CCK1, &prev_rpp);
    if (ok) g_rtw.eapol_tx++;
    spin_unlock_irqrestore(&g_rtw_hw_lock, f);
    if (!ok) return false;

    if (wait_rpp) {
        u64 dl = timer_now_ns() + 30000000ULL;
        while (timer_now_ns() < dl) {
            rtw89_poll_rpq();
            (void)rtw89_poll_rxq();
            if (__atomic_load_n(&g_rpp_events, __ATOMIC_RELAXED) != prev_rpp) break;
            timer_busy_wait_us(200);
        }
    }
    return true;
}

static bool rtw89_parse_gtk_kde(const u8 *data, usize len, u8 gtk_out[16], u8 *kid_out) {
    usize off = 0;
    while (off + 2 <= len) {
        u8 id = data[off];
        u8 elen = data[off + 1];
        if (id == 0xDD && elen == 0) break; /* padding */
        if (off + 2 + elen > len) break;
        if (id == 0xDD && elen >= 6 &&
            data[off + 2] == 0x00 && data[off + 3] == 0x0F &&
            data[off + 4] == 0xAC && data[off + 5] == 0x01) {
            u8 kid = (u8)(data[off + 6] & 0x03U);
            usize klen = (usize)(elen - 6U);
            if (klen == 16) {
                memcpy(gtk_out, data + off + 8, 16);
                *kid_out = kid;
                return true;
            }
        }
        off += 2U + elen;
    }
    return false;
}

static bool rtw89_verify_eapol_mic(const u8 *eapol, usize len, const u8 kck[16]) {
    if (len < 99) return false;
    usize eapol_len = 4U + (usize)be16_at(eapol + 2);
    if (eapol_len < 99 || eapol_len > len || eapol_len > 512) return false;
    u8 copy[512];
    memcpy(copy, eapol, eapol_len);
    memset(copy + 81, 0, 16);
    u8 mic[20];
    wifi_hmac_sha1(kck, 16, copy, eapol_len, mic);
    u8 diff = 0;
    for (int i = 0; i < 16; i++) diff |= (u8)(mic[i] ^ eapol[81 + i]);
    return diff == 0;
}

static void rtw89_gen_snonce(const u8 bssid[6], const u8 anonce[32], u8 snonce[32]) {
    u8 seed[48];
    for (int i = 0; i < 4; i++) {
        u64 t = rtw_rdtsc() ^ (timer_now_ns() * (u64)(i + 3));
        memcpy(seed + i * 8, &t, 8);
    }
    memcpy(seed + 32, bssid, 6);
    memcpy(seed + 38, anonce, 10);
    u8 h0[20], h1[20];
    wifi_sha1(seed, sizeof(seed), h0);
    wifi_sha1(anonce, 32, h1);
    memcpy(snonce, h0, 20);
    memcpy(snonce + 20, h1, 12);
    rtw89_scrub(seed, sizeof(seed));
}

static void rtw89_handle_session_eapol(const u8 *eapol, usize len, bool was_encrypted) {
    if (!g_rtw.connected || !g_rtw.encrypted || len < 99) return;
    if (eapol[1] != 3 || eapol[4] != 2) return;
    usize eapol_len = 4U + (usize)be16_at(eapol + 2);
    if (eapol_len < 99 || eapol_len > len) return;
    u16 ki = be16_at(eapol + 5);
    bool is_pairwise = (ki & 0x0008U) != 0;

    /* Case 1: Retransmitted unencrypted Pairwise M3 (AP missed our initial M4) */
    if (!was_encrypted && is_pairwise && (ki & 0x13C8U) == 0x13C8U) {
        if (!rtw89_verify_eapol_mic(eapol, eapol_len, &g_ptk[0])) return;
        u16 kdl = be16_at(eapol + 97);
        if (99U + kdl <= eapol_len && kdl >= 24 && kdl <= 256) {
            u8 unwrapped[256];
            usize uw_len = 0;
            if (wifi_aes_key_unwrap(&g_ptk[16], eapol + 99, kdl, unwrapped, &uw_len)) {
                u8 new_gtk[16], new_kid = 1;
                if (rtw89_parse_gtk_kde(unwrapped, uw_len, new_gtk, &new_kid)) {
                    u64 f = spin_lock_irqsave(&g_rtw_hw_lock);
                    memcpy(g_gtk, new_gtk, 16);
                    g_gtk_id = new_kid;
                    g_has_gtk = true;
                    g_rx_mc_pn_valid = false;
                    spin_unlock_irqrestore(&g_rtw_hw_lock, f);
                }
                rtw89_scrub(unwrapped, sizeof(unwrapped));
            }
        }
        (void)rtw89_send_eapol_key(0x030AU, eapol + 9, NULL, NULL, 0, &g_ptk[0], false, true);
        return;
    }

    if (!was_encrypted) return;

    /* Case 2: In-session PTK 4-Way Rekey M1 (Pairwise=1, Ack=1, MIC=0) */
    if (is_pairwise && (ki & 0x0188U) == 0x0088U) {
        if (!g_sta_cfg.has_pmk) return;
        rtw89_gen_snonce(g_target_bssid, eapol + 17, g_rekey_snonce);
        wifi_derive_ptk(g_sta_cfg.pmk, g_target_bssid, g_rtw.mac, eapol + 17, g_rekey_snonce, g_pending_ptk);
        g_ptk_rekey_pending = true;
        /* Sign M2 with pending KCK, encrypt under CURRENT PTK TK */
        (void)rtw89_send_eapol_key(0x010AU, eapol + 9, g_rekey_snonce, g_rsn_ie, 22,
                                   &g_pending_ptk[0], true, true);
        return;
    }

    /* Case 3: In-session PTK 4-Way Rekey M3 (Pairwise=1, Install=1, Ack=1, MIC=1, Secure=1, EncKD=1) */
    if (is_pairwise && (ki & 0x13C8U) == 0x13C8U && g_ptk_rekey_pending) {
        if (!rtw89_verify_eapol_mic(eapol, eapol_len, &g_pending_ptk[0])) return;
        u8 new_gtk[16], new_kid = 1;
        bool got_gtk = false;
        u16 kdl = be16_at(eapol + 97);
        if (99U + kdl <= eapol_len && kdl >= 24 && kdl <= 256) {
            u8 unwrapped[256];
            usize uw_len = 0;
            if (wifi_aes_key_unwrap(&g_pending_ptk[16], eapol + 99, kdl, unwrapped, &uw_len)) {
                got_gtk = rtw89_parse_gtk_kde(unwrapped, uw_len, new_gtk, &new_kid);
                rtw89_scrub(unwrapped, sizeof(unwrapped));
            }
        }
        /* Sign M4 with pending KCK, encrypt under CURRENT PTK TK before switching */
        (void)rtw89_send_eapol_key(0x030AU, eapol + 9, NULL, NULL, 0,
                                   &g_pending_ptk[0], true, true);
        u64 f = spin_lock_irqsave(&g_rtw_hw_lock);
        memcpy(g_ptk, g_pending_ptk, sizeof(g_ptk));
        g_tx_pn = 1;
        g_rx_uc_pn_valid = false;
        if (got_gtk) {
            memcpy(g_gtk, new_gtk, 16);
            g_gtk_id = new_kid;
            g_has_gtk = true;
            g_rx_mc_pn_valid = false;
        }
        rtw89_scrub(g_pending_ptk, sizeof(g_pending_ptk));
        g_ptk_rekey_pending = false;
        g_rtw.ptk_rekeys++;
        spin_unlock_irqrestore(&g_rtw_hw_lock, f);
        return;
    }

    /* Case 4: Group Key M1 (Pairwise=0, MIC=1, Ack=1, Secure=1, EncryptedKeyData=1) */
    if (!is_pairwise && (ki & 0x1380U) == 0x1380U) {
        u16 kdl = be16_at(eapol + 97);
        if (99U + kdl > eapol_len || kdl < 24 || kdl > 256) return;
        if (!rtw89_verify_eapol_mic(eapol, eapol_len, &g_ptk[0])) return;
        u8 unwrapped[256];
        usize uw_len = 0;
        if (!wifi_aes_key_unwrap(&g_ptk[16], eapol + 99, kdl, unwrapped, &uw_len)) return;
        u8 new_gtk[16], new_kid = 1;
        bool parsed_gtk = rtw89_parse_gtk_kde(unwrapped, uw_len, new_gtk, &new_kid);
        rtw89_scrub(unwrapped, sizeof(unwrapped));
        if (parsed_gtk) {
            u64 f = spin_lock_irqsave(&g_rtw_hw_lock);
            memcpy(g_gtk, new_gtk, 16);
            g_gtk_id = new_kid;
            g_has_gtk = true;
            g_rx_mc_pn_valid = false;
            g_rtw.gtk_rekeys++;
            spin_unlock_irqrestore(&g_rtw_hw_lock, f);
        }
        (void)rtw89_send_eapol_key(0x0302U, eapol + 9, NULL, NULL, 0, &g_ptk[0], true, false);
    }
}

static void rtw89_set_conn_msg(char *err_out, usize err_cap, const char *msg) {
    strncpy(g_rtw.conn_status, msg, sizeof(g_rtw.conn_status) - 1);
    g_rtw.conn_status[sizeof(g_rtw.conn_status) - 1] = 0;
    if (err_out && err_cap > 0) {
        strncpy(err_out, msg, err_cap - 1);
        err_out[err_cap - 1] = 0;
    }
}

static void rtw89_fmt_tx_stats(char *out, usize cap, const char *pfx) {
    usize p = 0;
    p = w_str(out, p, cap, pfx);
    p = w_str(out, p, cap, " (tx_done=");
    p = w_u64(out, p, cap, g_rtw.tx_done);
    p = w_str(out, p, cap, " retry=");
    p = w_u64(out, p, cap, g_rtw.tx_retry);
    p = w_str(out, p, cap, " drop=");
    p = w_u64(out, p, cap, g_rtw.tx_drop);
    p = w_str(out, p, cap, ")");
    out[p] = 0;
}

static i32 rtw89_find_best_ap(const char *ssid) {
    i32 best = -1;
    for (u32 i = 0; i < g_scan_ap_count && i < RTW89_MAX_SCAN_APS; i++) {
        if (!g_scan_aps[i].valid) continue;
        if (strcmp(g_scan_aps[i].ssid, ssid) != 0) continue;
        if (best < 0 || g_scan_aps[i].rssi_dbm > g_scan_aps[best].rssi_dbm) {
            best = (i32)i;
        }
    }
    return best;
}

static void rtw89_flush_sta_queues_locked(void) {
    g_mgmt_rx_head = g_mgmt_rx_tail = 0;
    g_eapol_rx_head = g_eapol_rx_tail = 0;
    g_eth_rx_head = g_eth_rx_tail = 0;
    memset(g_rx_last_seq_valid, 0, sizeof(g_rx_last_seq_valid));
    g_rx_uc_pn_valid = false;
    g_rx_mc_pn_valid = false;
}

bool rtw89_link_up(void) {
    return g_rtw.found && g_rtw.stage2_ok && g_rtw.connected;
}

static void rtw89_disconnect_unlocked(bool clear_cfg) {
    if (g_rtw.connected) {
        u8 deauth[26];
        memset(deauth, 0, sizeof(deauth));
        deauth[0] = 0xC0; /* Deauth */
        put_le16(deauth + 2, 0x013AU);
        memcpy(deauth + 4, g_target_bssid, 6);
        memcpy(deauth + 10, g_rtw.mac, 6);
        memcpy(deauth + 16, g_target_bssid, 6);
        put_le16(deauth + 22, (u16)(g_tx_seq++ << 4));
        put_le16(deauth + 24, 3); /* Reason: STA leaving */
        (void)rtw89_tx_80211(true, deauth, sizeof(deauth), RTW89_HW_RATE_CCK1, false);
    }
    u64 f = spin_lock_irqsave(&g_rtw_hw_lock);
    g_rtw.connected = false;
    g_rtw.encrypted = false;
    g_sta_active = false;
    g_has_gtk = false;
    g_ptk_rekey_pending = false;
    rtw89_scrub(g_ptk, sizeof(g_ptk));
    rtw89_scrub(g_pending_ptk, sizeof(g_pending_ptk));
    rtw89_scrub(g_gtk, sizeof(g_gtk));
    g_rtw.assoc_aid = 0;
    rtw89_flush_sta_queues_locked();
    if (clear_cfg) {
        rtw89_scrub(&g_sta_cfg, sizeof(g_sta_cfg));
        g_rtw.assoc_ssid[0] = 0;
        memset(g_rtw.assoc_bssid, 0, 6);
        g_rtw.link_state = OLIVE_WIFI_STATE_IDLE;
        g_reconn_attempt = 0;
        strncpy(g_rtw.conn_status, "Disconnected", sizeof(g_rtw.conn_status) - 1);
    }
    spin_unlock_irqrestore(&g_rtw_hw_lock, f);
}

void rtw89_wifi_disconnect(void) {
    rtw89_op_lock();
    rtw89_disconnect_unlocked(true);
    rtw89_op_unlock();
}

void rtw89_wifi_fill_status(OliveWifiCtl *ctl) {
    if (!ctl) return;
    memset(ctl->pass, 0, sizeof(ctl->pass));
    memset(ctl->ssid, 0, sizeof(ctl->ssid));
    memset(ctl->status, 0, sizeof(ctl->status));
    ctl->hw_found = g_rtw.found ? 1U : 0U;
    ctl->hw_ready = (g_rtw.found && g_rtw.stage2_ok) ? 1U : 0U;
    ctl->connected = g_rtw.connected ? 1U : 0U;
    ctl->state = g_rtw.link_state;
    ctl->channel = g_rtw.connected ? g_rtw.assoc_ch : g_rtw.cur_channel;
    ctl->security = g_rtw.connected ? g_rtw.assoc_sec : (g_sta_cfg.valid ? g_sta_cfg.security : 0U);
    ctl->rssi_dbm = g_rtw.connected ? g_rtw.assoc_rssi : 0;
    ctl->ap_count = (u8)(g_scan_ap_count > 255U ? 255U : g_scan_ap_count);
    if (g_rtw.connected) {
        strncpy(ctl->ssid, g_rtw.assoc_ssid, sizeof(ctl->ssid) - 1);
        strncpy(ctl->status, "Connected", sizeof(ctl->status) - 1);
    } else if (g_rtw.link_state == OLIVE_WIFI_STATE_RECONNECTING && g_sta_cfg.ssid[0]) {
        strncpy(ctl->ssid, g_sta_cfg.ssid, sizeof(ctl->ssid) - 1);
        strncpy(ctl->status, g_rtw.conn_status[0] ? g_rtw.conn_status : "Reconnecting...", sizeof(ctl->status) - 1);
    } else if (!g_rtw.found) {
        strncpy(ctl->status, "No Wi-Fi adapter detected", sizeof(ctl->status) - 1);
    } else if (!g_rtw.stage2_ok) {
        strncpy(ctl->status, g_rtw.stage2_err[0] ? g_rtw.stage2_err : "Wi-Fi initializing", sizeof(ctl->status) - 1);
    } else if (g_rtw.conn_status[0]) {
        strncpy(ctl->status, g_rtw.conn_status, sizeof(ctl->status) - 1);
    } else {
        strncpy(ctl->status, "Ready", sizeof(ctl->status) - 1);
    }
}

static bool rtw89_scan_channels_unlocked(bool restore_if_connected, bool allow_active);

static bool rtw89_connect_ap_unlocked(const Rtw89ScanAp *ap, bool use_wpa2, const u8 pmk[32],
                                      bool is_reconnect, char *err_out, usize err_cap) {
    /* Reset per-connection telemetry */
    if (!is_reconnect) {
        g_rtw.tx_pkts = g_rtw.tx_done = g_rtw.tx_retry = g_rtw.tx_drop = 0;
        g_rtw.eapol_rx = g_rtw.eapol_tx = g_rtw.rx_data_pkts = g_rtw.rx_ccmp_err = 0;
        g_rtw.last_rpp = 0;
        g_rtw.keepalive_tx = g_rtw.keepalive_fail = 0;
        g_rtw.ptk_rekeys = g_rtw.gtk_rekeys = g_rtw.dup_rx_dropped = 0;
    }
    u64 hf = spin_lock_irqsave(&g_rtw_hw_lock);
    g_has_gtk = false;
    g_ptk_rekey_pending = false;
    rtw89_scrub(g_ptk, sizeof(g_ptk));
    rtw89_scrub(g_pending_ptk, sizeof(g_pending_ptk));
    memcpy(g_target_bssid, ap->bssid, 6);
    memcpy(g_rtw.assoc_bssid, ap->bssid, 6);
    strncpy(g_rtw.assoc_ssid, ap->ssid, sizeof(g_rtw.assoc_ssid) - 1);
    g_rtw.assoc_ch = ap->channel;
    g_rtw.assoc_sec = ap->security;
    g_rtw.assoc_rssi = ap->rssi_dbm;
    g_rtw.assoc_aid = 0;
    g_tx_pn = 1;
    g_rate_ctrl.idx = (ap->rssi_dbm > -72) ? 3U : 2U;
    g_rate_ctrl.clean_ok = 0U;
    g_rtw.tx_rate_hw = g_rate_ladder[g_rate_ctrl.idx];
    g_rtw.link_state = is_reconnect ? OLIVE_WIFI_STATE_RECONNECTING : OLIVE_WIFI_STATE_CONNECTING;
    g_keepalive_miss = 0;
    rtw89_flush_sta_queues_locked();
    g_sta_active = true;
    spin_unlock_irqrestore(&g_rtw_hw_lock, hf);

    /* Step 2: Tune channel & configure Port 0 / MACID 0 / CAM */
    rtw89_set_channel_2g_safe(ap->channel);
    rtw89_vif_setup(ap->bssid, 0, false);

    /* Step 3: 802.11 Open Authentication */
    bool auth_ok = false;
    char msg[96];
    for (int attempt = 0; attempt < 3 && !auth_ok; attempt++) {
        u8 auth[30];
        memset(auth, 0, sizeof(auth));
        auth[0] = 0xB0; /* Auth */
        put_le16(auth + 2, 0x013AU);
        memcpy(auth + 4, ap->bssid, 6);
        memcpy(auth + 10, g_rtw.mac, 6);
        memcpy(auth + 16, ap->bssid, 6);
        put_le16(auth + 22, (u16)(g_tx_seq++ << 4));
        put_le16(auth + 24, 0); /* Open System */
        put_le16(auth + 26, 1); /* Seq 1 */
        put_le16(auth + 28, 0); /* Status 0 */
        (void)rtw89_tx_80211(true, auth, sizeof(auth), RTW89_HW_RATE_CCK1, true);

        u64 dl = timer_now_ns() + 400000000ULL;
        while (timer_now_ns() < dl) {
            (void)rtw89_poll_rxq();
            rtw89_poll_rpq();
            u8 rx[512];
            usize rx_len = 0;
            for (;;) {
                u64 qf = spin_lock_irqsave(&g_rtw_hw_lock);
                bool got = rtw89_q_pop_small(g_mgmt_rx_q, &g_mgmt_rx_head, &g_mgmt_rx_tail,
                                             MGMT_RX_Q_SZ, rx, sizeof(rx), &rx_len, NULL);
                spin_unlock_irqrestore(&g_rtw_hw_lock, qf);
                if (!got) break;
                if ((rx[0] & 0xF0U) == 0xB0U && rx_len >= 30 && le16_at(rx + 26) == 2) {
                    u16 st = le16_at(rx + 28);
                    if (st == 0) {
                        auth_ok = true;
                        break;
                    }
                    usize p = w_str(msg, 0, sizeof(msg), "Auth rejected (status=");
                    p = w_u64(msg, p, sizeof(msg), st);
                    p = w_str(msg, p, sizeof(msg), ")");
                    msg[p] = 0;
                    g_sta_active = false;
                    rtw89_set_conn_msg(err_out, err_cap, msg);
                    return false;
                }
            }
            if (auth_ok) break;
            sched_sleep_ms(2);
        }
    }
    if (!auth_ok) {
        rtw89_fmt_tx_stats(msg, sizeof(msg), "Auth timeout");
        g_sta_active = false;
        rtw89_set_conn_msg(err_out, err_cap, msg);
        return false;
    }

    /* Step 4: 802.11 Association Request */
    rtw89_build_rsn_ie(g_rsn_ie, ap->group_cipher);
    u8 assoc[128];
    memset(assoc, 0, sizeof(assoc));
    assoc[0] = 0x00; /* AssocReq */
    put_le16(assoc + 2, 0x013AU);
    memcpy(assoc + 4, ap->bssid, 6);
    memcpy(assoc + 10, g_rtw.mac, 6);
    memcpy(assoc + 16, ap->bssid, 6);
    put_le16(assoc + 24, use_wpa2 ? 0x0431U : 0x0421U); /* ESS | ShortSlot | (Privacy) */
    put_le16(assoc + 26, 10U); /* Listen interval */
    usize ap_pos = 28;
    usize ssid_len = strlen(ap->ssid);
    assoc[ap_pos++] = 0;
    assoc[ap_pos++] = (u8)ssid_len;
    memcpy(assoc + ap_pos, ap->ssid, ssid_len);
    ap_pos += ssid_len;
    static const u8 supp_rates[10] = { 1, 8, 0x82, 0x84, 0x8B, 0x96, 0x0C, 0x12, 0x18, 0x24 };
    static const u8 ext_rates[6]   = { 50, 4, 0x30, 0x48, 0x60, 0x6C };
    memcpy(assoc + ap_pos, supp_rates, sizeof(supp_rates)); ap_pos += sizeof(supp_rates);
    memcpy(assoc + ap_pos, ext_rates, sizeof(ext_rates));   ap_pos += sizeof(ext_rates);
    if (use_wpa2) {
        memcpy(assoc + ap_pos, g_rsn_ie, 22);
        ap_pos += 22;
    }

    bool assoc_ok = false;
    u16 aid = 0;
    for (int attempt = 0; attempt < 3 && !assoc_ok; attempt++) {
        put_le16(assoc + 22, (u16)(g_tx_seq++ << 4));
        (void)rtw89_tx_80211(true, assoc, ap_pos, RTW89_HW_RATE_CCK1, true);

        u64 dl = timer_now_ns() + 400000000ULL;
        while (timer_now_ns() < dl) {
            (void)rtw89_poll_rxq();
            rtw89_poll_rpq();
            u8 rx[512];
            usize rx_len = 0;
            for (;;) {
                u64 qf = spin_lock_irqsave(&g_rtw_hw_lock);
                bool got = rtw89_q_pop_small(g_mgmt_rx_q, &g_mgmt_rx_head, &g_mgmt_rx_tail,
                                             MGMT_RX_Q_SZ, rx, sizeof(rx), &rx_len, NULL);
                spin_unlock_irqrestore(&g_rtw_hw_lock, qf);
                if (!got) break;
                if ((rx[0] & 0xF0U) == 0x10U && rx_len >= 30) {
                    u16 st = le16_at(rx + 26);
                    if (st == 0) {
                        aid = (u16)(le16_at(rx + 28) & 0x3FFFU);
                        assoc_ok = true;
                        break;
                    }
                    usize p = w_str(msg, 0, sizeof(msg), "Assoc rejected (status=");
                    p = w_u64(msg, p, sizeof(msg), st);
                    p = w_str(msg, p, sizeof(msg), ")");
                    msg[p] = 0;
                    g_sta_active = false;
                    rtw89_set_conn_msg(err_out, err_cap, msg);
                    return false;
                }
            }
            if (assoc_ok) break;
            sched_sleep_ms(2);
        }
    }
    if (!assoc_ok) {
        rtw89_fmt_tx_stats(msg, sizeof(msg), "Assoc timeout");
        g_sta_active = false;
        rtw89_set_conn_msg(err_out, err_cap, msg);
        return false;
    }

    g_rtw.assoc_aid = aid;
    rtw89_vif_setup(ap->bssid, aid, true);

    u64 now_ok = timer_now_ns();
    g_last_bcn_ns = now_ok;
    g_last_rx_ns = now_ok;
    g_last_ka_ns = now_ok;
    g_keepalive_miss = 0;
    g_rc_last_done = g_rtw.tx_done;
    g_rc_last_retry = g_rtw.tx_retry;
    g_rc_last_drop = g_rtw.tx_drop;
    g_rc_last_ns = now_ok;

    /* Step 5: OPEN network is immediately connected */
    if (!use_wpa2) {
        g_rtw.connected = true;
        g_rtw.encrypted = false;
        g_rtw.link_state = OLIVE_WIFI_STATE_CONNECTED;
        usize p = w_str(msg, 0, sizeof(msg), "Connected OPEN CH");
        p = w_u64(msg, p, sizeof(msg), ap->channel);
        p = w_str(msg, p, sizeof(msg), " AID=");
        p = w_u64(msg, p, sizeof(msg), aid);
        msg[p] = 0;
        rtw89_set_conn_msg(err_out, err_cap, msg);
        return true;
    }

    /* Step 6: WPA2-PSK 4-Way Handshake */
    u8 anonce[32], snonce[32], replay_m1[8];
    bool got_m1 = false, got_m3 = false;
    u64 hs_dl = timer_now_ns() + 4500000000ULL;
    while (timer_now_ns() < hs_dl && !got_m1) {
        (void)rtw89_poll_rxq();
        rtw89_poll_rpq();
        u8 ep[512];
        usize ep_len = 0;
        for (;;) {
            u64 qf = spin_lock_irqsave(&g_rtw_hw_lock);
            bool got = rtw89_q_pop_small(g_eapol_rx_q, &g_eapol_rx_head, &g_eapol_rx_tail,
                                         EAPOL_RX_Q_SZ, ep, sizeof(ep), &ep_len, NULL);
            spin_unlock_irqrestore(&g_rtw_hw_lock, qf);
            if (!got) break;
            if (ep_len < 99 || ep[1] != 3 || ep[4] != 2) continue;
            u16 ki = be16_at(ep + 5);
            if ((ki & 0x0188U) == 0x0088U) {
                memcpy(replay_m1, ep + 9, 8);
                memcpy(anonce, ep + 17, 32);
                got_m1 = true;
                break;
            }
        }
        if (!got_m1) sched_sleep_ms(2);
    }
    if (!got_m1) {
        rtw89_fmt_tx_stats(msg, sizeof(msg), "WPA2 M1 timeout");
        g_sta_active = false;
        rtw89_set_conn_msg(err_out, err_cap, msg);
        return false;
    }

    rtw89_gen_snonce(ap->bssid, anonce, snonce);
    wifi_derive_ptk(pmk, ap->bssid, g_rtw.mac, anonce, snonce, g_ptk);

    /* Send M2 (unencrypted) */
    (void)rtw89_send_eapol_key(0x010AU, replay_m1, snonce, g_rsn_ie, 22, &g_ptk[0], false, true);

    /* Wait for M3 (resend M2 if AP retransmits M1) */
    hs_dl = timer_now_ns() + 4500000000ULL;
    while (timer_now_ns() < hs_dl && !got_m3) {
        (void)rtw89_poll_rxq();
        rtw89_poll_rpq();
        u8 ep[512];
        usize ep_len = 0;
        for (;;) {
            u64 qf = spin_lock_irqsave(&g_rtw_hw_lock);
            bool got = rtw89_q_pop_small(g_eapol_rx_q, &g_eapol_rx_head, &g_eapol_rx_tail,
                                         EAPOL_RX_Q_SZ, ep, sizeof(ep), &ep_len, NULL);
            spin_unlock_irqrestore(&g_rtw_hw_lock, qf);
            if (!got) break;
            if (ep_len < 99 || ep[1] != 3 || ep[4] != 2) continue;
            u16 ki = be16_at(ep + 5);
            if ((ki & 0x0188U) == 0x0088U) {
                (void)rtw89_send_eapol_key(0x010AU, ep + 9, snonce, g_rsn_ie, 22, &g_ptk[0], false, true);
                continue;
            }
            if ((ki & 0x13C8U) == 0x13C8U) {
                if (!rtw89_verify_eapol_mic(ep, ep_len, &g_ptk[0])) {
                    g_sta_active = false;
                    rtw89_scrub(g_ptk, sizeof(g_ptk));
                    rtw89_set_conn_msg(err_out, err_cap, "WPA2 M3 MIC fail (check password)");
                    return false;
                }
                u16 kdl = be16_at(ep + 97);
                usize eapol_len = 4U + (usize)be16_at(ep + 2);
                if (99U + kdl <= eapol_len && 99U + kdl <= ep_len && kdl >= 24 && kdl <= 256) {
                    u8 unwrapped[256];
                    usize uw_len = 0;
                    if (wifi_aes_key_unwrap(&g_ptk[16], ep + 99, kdl, unwrapped, &uw_len)) {
                        if (rtw89_parse_gtk_kde(unwrapped, uw_len, g_gtk, &g_gtk_id)) {
                            g_has_gtk = true;
                        }
                        rtw89_scrub(unwrapped, sizeof(unwrapped));
                    }
                }
                /* Send M4 (unencrypted!) */
                (void)rtw89_send_eapol_key(0x030AU, ep + 9, NULL, NULL, 0, &g_ptk[0], false, true);
                got_m3 = true;
                break;
            }
        }
        if (!got_m3) sched_sleep_ms(2);
    }
    if (!got_m3) {
        rtw89_fmt_tx_stats(msg, sizeof(msg), "WPA2 M3 timeout");
        g_sta_active = false;
        rtw89_scrub(g_ptk, sizeof(g_ptk));
        rtw89_set_conn_msg(err_out, err_cap, msg);
        return false;
    }

    /* Brief settle so M4 finishes leaving hardware before enabling SW CCMP */
    u64 settle = timer_now_ns() + 20000000ULL;
    while (timer_now_ns() < settle) {
        (void)rtw89_poll_rxq();
        rtw89_poll_rpq();
        timer_busy_wait_us(500);
    }
    u64 cf = spin_lock_irqsave(&g_rtw_hw_lock);
    g_tx_pn = 1;
    g_rx_uc_pn_valid = false;
    g_rx_mc_pn_valid = false;
    g_rtw.connected = true;
    g_rtw.encrypted = true;
    g_rtw.link_state = OLIVE_WIFI_STATE_CONNECTED;
    spin_unlock_irqrestore(&g_rtw_hw_lock, cf);

    usize p = w_str(msg, 0, sizeof(msg), "Connected WPA2-PSK CH");
    p = w_u64(msg, p, sizeof(msg), ap->channel);
    p = w_str(msg, p, sizeof(msg), " AID=");
    p = w_u64(msg, p, sizeof(msg), aid);
    p = w_str(msg, p, sizeof(msg), g_has_gtk ? " GTK=OK" : " GTK=NO");
    msg[p] = 0;
    rtw89_set_conn_msg(err_out, err_cap, msg);
    return true;
}

bool rtw89_wifi_connect(const char *ssid, const char *password, char *err_out, usize err_cap) {
    if (!g_rtw.found || !g_rtw.stage2_ok) {
        rtw89_set_conn_msg(err_out, err_cap, "WiFi hardware not ready (Stage 2 required)");
        return false;
    }
    if (!ssid || ssid[0] == 0) {
        rtw89_set_conn_msg(err_out, err_cap, "Empty SSID");
        return false;
    }
    rtw89_op_lock();
    if (g_sta_active || g_rtw.connected) rtw89_disconnect_unlocked(true);

    /* Step 1: Locate AP by SSID (auto-scan ch 1-13 if not yet seen) */
    i32 idx = rtw89_find_best_ap(ssid);
    if (idx < 0) {
        (void)rtw89_scan_channels_unlocked(false, true);
        idx = rtw89_find_best_ap(ssid);
    }
    if (idx < 0) {
        rtw89_set_conn_msg(err_out, err_cap, "AP not found in 2.4 GHz scan");
        g_rtw.link_state = OLIVE_WIFI_STATE_IDLE;
        rtw89_op_unlock();
        return false;
    }

    Rtw89ScanAp ap = g_scan_aps[idx];
    if (ap.security == RTW89_SEC_WPA3) {
        rtw89_set_conn_msg(err_out, err_cap, "WPA3-SAE only not supported (use WPA2 or WPA2/3)");
        g_rtw.link_state = OLIVE_WIFI_STATE_IDLE;
        rtw89_op_unlock();
        return false;
    }
    if (ap.security == RTW89_SEC_WEP) {
        rtw89_set_conn_msg(err_out, err_cap, "WEP not supported");
        g_rtw.link_state = OLIVE_WIFI_STATE_IDLE;
        rtw89_op_unlock();
        return false;
    }
    bool use_wpa2 = (ap.security == RTW89_SEC_WPA2 || ap.security == RTW89_SEC_WPA2_WPA3);
    u8 pmk[32];
    memset(pmk, 0, sizeof(pmk));
    if (use_wpa2) {
        usize plen = password ? strlen(password) : 0;
        if (plen < 8 || plen > 63) {
            rtw89_set_conn_msg(err_out, err_cap, "WPA2 password must be 8-63 characters");
            g_rtw.link_state = OLIVE_WIFI_STATE_IDLE;
            rtw89_op_unlock();
            return false;
        }
        wifi_pbkdf2_sha1((const u8 *)password, plen,
                         (const u8 *)ap.ssid, strlen(ap.ssid), 4096, pmk, 32);
    }

    bool ok = rtw89_connect_ap_unlocked(&ap, use_wpa2, pmk, false, err_out, err_cap);
    if (ok) {
        /* Cache derived PMK (NOT plaintext password) for fast auto-reconnect & PTK rekey */
        memset(&g_sta_cfg, 0, sizeof(g_sta_cfg));
        g_sta_cfg.valid = true;
        g_sta_cfg.auto_reconnect = true;
        g_sta_cfg.has_pmk = use_wpa2;
        memcpy(g_sta_cfg.bssid, ap.bssid, 6);
        g_sta_cfg.channel = ap.channel;
        g_sta_cfg.security = ap.security;
        g_sta_cfg.group_cipher = ap.group_cipher;
        if (use_wpa2) memcpy(g_sta_cfg.pmk, pmk, 32);
        strncpy(g_sta_cfg.ssid, ap.ssid, sizeof(g_sta_cfg.ssid) - 1);
        g_reconn_attempt = 0;
    } else {
        g_rtw.link_state = OLIVE_WIFI_STATE_IDLE;
    }
    rtw89_scrub(pmk, sizeof(pmk));
    rtw89_op_unlock();
    return ok;
}

i64 rtw89_eth_tx(const u8 *eth_frame, usize len) {
    if (!g_rtw.connected || g_off_channel_scan || !eth_frame || len < 14 || len > 1518) return -1;

    u64 f = spin_lock_irqsave(&g_rtw_hw_lock);
    if (!g_rtw.connected || g_off_channel_scan) {
        spin_unlock_irqrestore(&g_rtw_hw_lock, f);
        return -1;
    }
    u8 hdr[24];
    memset(hdr, 0, sizeof(hdr));
    hdr[0] = 0x08; /* Data */
    hdr[1] = 0x01; /* ToDS */
    put_le16(hdr + 2, 0x013AU);
    memcpy(hdr + 4, g_rtw.assoc_bssid, 6);
    memcpy(hdr + 10, g_rtw.mac, 6);
    memcpy(hdr + 16, eth_frame, 6); /* A3 = DA */
    put_le16(hdr + 22, (u16)(g_tx_seq++ << 4));

    g_tx_msdu_buf[0] = 0xAA; g_tx_msdu_buf[1] = 0xAA; g_tx_msdu_buf[2] = 0x03;
    g_tx_msdu_buf[3] = 0x00; g_tx_msdu_buf[4] = 0x00; g_tx_msdu_buf[5] = 0x00;
    g_tx_msdu_buf[6] = eth_frame[12];
    g_tx_msdu_buf[7] = eth_frame[13];
    usize pl_len = len - 14U;
    if (pl_len > 0) memcpy(g_tx_msdu_buf + 8, eth_frame + 14, pl_len);
    usize msdu_len = 8U + pl_len;

    usize frame_len = 0;
    if (g_rtw.encrypted) {
        if (!wifi_ccmp_encrypt(&g_ptk[32], g_tx_pn++, 0, hdr, 24,
                               g_tx_msdu_buf, msdu_len, g_tx_frame_buf, &frame_len)) {
            spin_unlock_irqrestore(&g_rtw_hw_lock, f);
            return -1;
        }
    } else {
        memcpy(g_tx_frame_buf, hdr, 24);
        memcpy(g_tx_frame_buf + 24, g_tx_msdu_buf, msdu_len);
        frame_len = 24U + msdu_len;
    }

    u16 rate = (eth_frame[0] & 1U) ? RTW89_HW_RATE_CCK1 : g_rtw.tx_rate_hw;
    bool ok = rtw89_tx_80211_locked(false, g_tx_frame_buf, frame_len, rate, NULL);
    spin_unlock_irqrestore(&g_rtw_hw_lock, f);
    return ok ? (i64)len : -1;
}

static void rtw89_drain_eapol_queue_unlocked(void) {
    if (!g_rtw.connected || !g_rtw.encrypted) return;
    u8 ep[512];
    usize ep_len = 0;
    bool was_enc = false;
    for (;;) {
        u64 f = spin_lock_irqsave(&g_rtw_hw_lock);
        bool got = rtw89_q_pop_small(g_eapol_rx_q, &g_eapol_rx_head, &g_eapol_rx_tail,
                                     EAPOL_RX_Q_SZ, ep, sizeof(ep), &ep_len, &was_enc);
        spin_unlock_irqrestore(&g_rtw_hw_lock, f);
        if (!got) break;
        rtw89_handle_session_eapol(ep, ep_len, was_enc);
    }
}

static void rtw89_drain_eapol_queue(void) {
    if (!g_rtw.connected || !g_rtw.encrypted || g_off_channel_scan) return;
    if (!rtw89_op_trylock()) return;
    rtw89_drain_eapol_queue_unlocked();
    rtw89_op_unlock();
}

i64 rtw89_eth_rx(u8 *eth_out, usize max_len) {
    if (!g_rtw.stage2_ok || !eth_out) return 0;
    (void)rtw89_poll_rxq();
    rtw89_poll_rpq();
    if (!g_off_channel_scan) rtw89_drain_eapol_queue();

    u64 f = spin_lock_irqsave(&g_rtw_hw_lock);
    if (g_eth_rx_tail == g_eth_rx_head) {
        spin_unlock_irqrestore(&g_rtw_hw_lock, f);
        return 0;
    }
    Rtw89EthPkt *pkt = &g_eth_rx_q[g_eth_rx_tail];
    usize n = pkt->len;
    if (n > max_len) n = max_len;
    memcpy(eth_out, pkt->data, n);
    g_eth_rx_tail = (g_eth_rx_tail + 1U) % ETH_RX_Q_SZ;
    spin_unlock_irqrestore(&g_rtw_hw_lock, f);
    return (i64)n;
}

static usize format_scan_list(char *buf, usize p, usize max_len, u32 limit) {
    if (g_scan_ap_count == 0) {
        p = w_str(buf, p, max_len, "  (no 2.4 GHz APs heard yet)\n");
        return p;
    }
    /* Copy indices and sort by descending RSSI */
    u8 order[RTW89_MAX_SCAN_APS];
    u32 n = g_scan_ap_count;
    if (n > RTW89_MAX_SCAN_APS) n = RTW89_MAX_SCAN_APS;
    for (u32 i = 0; i < n; i++) order[i] = (u8)i;
    for (u32 i = 0; i < n; i++) {
        for (u32 j = i + 1; j < n; j++) {
            if (g_scan_aps[order[j]].rssi_dbm > g_scan_aps[order[i]].rssi_dbm) {
                u8 tmp = order[i]; order[i] = order[j]; order[j] = tmp;
            }
        }
    }
    if (limit > 0 && n > limit) n = limit;
    for (u32 i = 0; i < n; i++) {
        p = w_ap_line(buf, p, max_len, &g_scan_aps[order[i]]);
    }
    return p;
}

static bool rtw89_scan_channels_unlocked(bool restore_if_connected, bool allow_active) {
    bool was_connected = restore_if_connected && g_rtw.connected;
    u8 saved_ch = g_rtw.assoc_ch;
    u8 saved_state = g_rtw.link_state;

    if (!was_connected && saved_state != OLIVE_WIFI_STATE_RECONNECTING) {
        g_rtw.link_state = OLIVE_WIFI_STATE_SCANNING;
    }
    if (was_connected) {
        g_off_channel_scan = true;
        (void)rtw89_send_null_data(true, true, NULL);
    }
    g_scan_busy = true;
    for (u8 ch = 1; ch <= 13; ch++) {
        rtw89_set_channel_2g_safe(ch);
        if (allow_active) rtw89_send_probe_req(NULL);
        u64 dwell_ns = was_connected ? 85000000ULL : 120000000ULL;
        u64 dl = timer_now_ns() + dwell_ns;
        while (timer_now_ns() < dl) {
            (void)rtw89_poll_rxq();
            rtw89_poll_rpq();
            sched_sleep_ms(4);
        }
        /* Brief home-channel check-in every 3 channels when connected */
        if (was_connected && (ch % 3U) == 0U && ch < 13U && saved_ch >= 1U && saved_ch <= 13U) {
            rtw89_set_channel_2g_safe(saved_ch);
            g_off_channel_scan = false;
            (void)rtw89_send_null_data(false, true, NULL);
            u64 home_dl = timer_now_ns() + 35000000ULL;
            while (timer_now_ns() < home_dl) {
                (void)rtw89_poll_rxq();
                rtw89_poll_rpq();
                rtw89_drain_eapol_queue_unlocked();
                sched_sleep_ms(4);
            }
            if (g_rtw.connected) {
                g_off_channel_scan = true;
                (void)rtw89_send_null_data(true, true, NULL);
            }
        }
    }
    if (was_connected && saved_ch >= 1U && saved_ch <= 13U) {
        rtw89_set_channel_2g_safe(saved_ch);
        g_off_channel_scan = false;
        (void)rtw89_send_null_data(false, true, NULL);
        g_last_bcn_ns = timer_now_ns();
    } else {
        g_off_channel_scan = false;
    }
    g_rtw.rxq_idx_reg = r32(R_AX_RXQ_RXBD_IDX);
    g_rtw.rpq_idx_reg = r32(R_AX_RPQ_RXBD_IDX);
    g_scan_busy = false;
    if (g_rtw.connected) g_rtw.link_state = OLIVE_WIFI_STATE_CONNECTED;
    else if (saved_state != OLIVE_WIFI_STATE_RECONNECTING) g_rtw.link_state = saved_state;
    return true;
}

static void rtw89_bg_poll_thread(void *arg) {
    (void)arg;
    for (;;) {
        if (!g_rtw.stage2_ok) {
            sched_sleep_ms(50);
            continue;
        }
        (void)rtw89_poll_rxq();
        rtw89_poll_rpq();

        if (!g_off_channel_scan) {
            rtw89_drain_eapol_queue();
        }

        u64 now = timer_now_ns();

        /* Adaptive TX rate control update (~250 ms cadence) */
        if (g_rtw.connected && (now - g_rc_last_ns) >= 250000000ULL) {
            u32 dd = g_rtw.tx_done - g_rc_last_done;
            u32 rd = g_rtw.tx_retry - g_rc_last_retry;
            u32 dr = g_rtw.tx_drop - g_rc_last_drop;
            g_rc_last_done = g_rtw.tx_done;
            g_rc_last_retry = g_rtw.tx_retry;
            g_rc_last_drop = g_rtw.tx_drop;
            g_rc_last_ns = now;
            g_rtw.tx_rate_hw = rtw89_rate_ctrl_update(&g_rate_ctrl, dd, rd, dr, g_rtw.assoc_rssi);
        }

        /* Keepalive & beacon-loss supervision */
        if (g_rtw.connected && !g_off_channel_scan && !g_scan_busy) {
            bool need_ka = ((now - g_last_rx_ns) >= 4000000000ULL ||
                            (now - g_last_bcn_ns) >= 3000000000ULL ||
                            (now - g_last_ka_ns) >= 12000000000ULL);
            if (need_ka && (now - g_last_ka_ns) >= 2000000000ULL && rtw89_op_trylock()) {
                if (g_rtw.connected && !g_off_channel_scan) {
                    bool acked = false;
                    g_rtw.keepalive_tx++;
                    g_last_ka_ns = now;
                    (void)rtw89_send_null_data(false, true, &acked);
                    if (acked) {
                        g_keepalive_miss = 0;
                        g_last_rx_ns = timer_now_ns();
                    } else {
                        g_keepalive_miss++;
                        g_rtw.keepalive_fail++;
                    }
                    if (g_keepalive_miss >= 4U ||
                        ((timer_now_ns() - g_last_bcn_ns) >= 15000000000ULL &&
                         (timer_now_ns() - g_last_rx_ns) >= 10000000000ULL)) {
                        u64 f = spin_lock_irqsave(&g_rtw_hw_lock);
                        g_rtw.connected = false;
                        g_rtw.encrypted = false;
                        g_ptk_rekey_pending = false;
                        rtw89_scrub(g_pending_ptk, sizeof(g_pending_ptk));
                        if (g_sta_cfg.valid && g_sta_cfg.auto_reconnect) {
                            g_rtw.link_state = OLIVE_WIFI_STATE_RECONNECTING;
                            g_next_reconn_ns = timer_now_ns() + 1000000000ULL;
                            g_reconn_attempt = 0;
                        } else {
                            g_rtw.link_state = OLIVE_WIFI_STATE_IDLE;
                        }
                        spin_unlock_irqrestore(&g_rtw_hw_lock, f);
                        strncpy(g_rtw.conn_status, "Link lost (reconnecting...)",
                                sizeof(g_rtw.conn_status) - 1);
                        kprintf("[WIFI] Link lost (keepalive/beacon timeout) - auto-reconnecting\n");
                    }
                }
                rtw89_op_unlock();
            }
        }

        /* Automatic PMK-cached reconnect with exponential backoff + mesh failover */
        if (g_rtw.link_state == OLIVE_WIFI_STATE_RECONNECTING &&
            g_sta_cfg.valid && g_sta_cfg.auto_reconnect && now >= g_next_reconn_ns) {
            if (rtw89_op_trylock()) {
                if (g_rtw.link_state == OLIVE_WIFI_STATE_RECONNECTING &&
                    g_sta_cfg.valid && g_sta_cfg.auto_reconnect) {
                    Rtw89ScanAp cand;
                    memset(&cand, 0, sizeof(cand));
                    bool have_cand = false;
                    if (g_reconn_attempt == 0U) {
                        cand.valid = true;
                        memcpy(cand.bssid, g_sta_cfg.bssid, 6);
                        cand.channel = g_sta_cfg.channel;
                        cand.security = g_sta_cfg.security;
                        cand.group_cipher = g_sta_cfg.group_cipher;
                        cand.rssi_dbm = -65;
                        strncpy(cand.ssid, g_sta_cfg.ssid, sizeof(cand.ssid) - 1);
                        have_cand = true;
                    } else {
                        (void)rtw89_scan_channels_unlocked(false, true);
                        i32 best = rtw89_find_best_ap(g_sta_cfg.ssid);
                        if (best >= 0) {
                            cand = g_scan_aps[best];
                            have_cand = true;
                        }
                    }
                    bool ok = false;
                    if (have_cand) {
                        char err[96];
                        ok = rtw89_connect_ap_unlocked(&cand, g_sta_cfg.has_pmk,
                                                       g_sta_cfg.pmk, true, err, sizeof(err));
                    }
                    if (ok) {
                        g_rtw.reconnect_count++;
                        g_reconn_attempt = 0;
                        memcpy(g_sta_cfg.bssid, cand.bssid, 6);
                        g_sta_cfg.channel = cand.channel;
                        g_sta_cfg.group_cipher = cand.group_cipher;
                        kprintf("[WIFI] Reconnected (#%u) CH%u\n",
                                g_rtw.reconnect_count, cand.channel);
                    } else {
                        g_reconn_attempt++;
                        u64 backoff_ms = rtw89_reconnect_backoff_ms(g_reconn_attempt);
                        g_next_reconn_ns = timer_now_ns() + backoff_ms * 1000000ULL;
                        g_rtw.link_state = OLIVE_WIFI_STATE_RECONNECTING;
                    }
                }
                rtw89_op_unlock();
            }
        }

        sched_sleep_ms(g_rtw.connected ? 10 : 25);
    }
}

void rtw89_start_bg_thread(void) {
    if (g_bg_thread_started || !g_rtw.found || !g_rtw.stage2_ok) return;
    g_bg_thread_started = true;
    (void)thread_create_kernel("kernel/wifi-poll", rtw89_bg_poll_thread, NULL);
}

u32 rtw89_wifi_scan_text(char *buf, usize max_len) {
    if (!buf || max_len < 2) return 0;
    usize p = 0;
    if (!g_rtw.found) {
        p = w_str(buf, p, max_len, "WiFi scan: RTL8851BE not present on this bus\n");
        buf[p] = 0;
        return (u32)p;
    }
    if (!g_rtw.stage2_ok) {
        p = w_str(buf, p, max_len, "WiFi scan unavailable (Stage 2 not ready, step=");
        p = w_u64(buf, p, max_len, g_rtw.stage2_step);
        p = w_str(buf, p, max_len, ": ");
        p = w_str(buf, p, max_len, g_rtw.stage2_err[0] ? g_rtw.stage2_err : g_rtw.status);
        p = w_str(buf, p, max_len, ")\n");
        buf[p] = 0;
        return (u32)p;
    }
    if (!rtw89_op_trylock()) {
        p = w_str(buf, p, max_len, "WiFi busy (scan or connect in progress)\n");
        buf[p] = 0;
        return (u32)p;
    }
    (void)rtw89_scan_channels_unlocked(true, true);

    p = w_str(buf, p, max_len, "WiFi 2.4 GHz Scan (ch 1-13): ");
    p = w_u64(buf, p, max_len, g_scan_ap_count);
    p = w_str(buf, p, max_len, " AP(s)\n  RX: rxq=");
    p = w_u64(buf, p, max_len, g_rtw.rxq_pkts);
    p = w_str(buf, p, max_len, " wifi=");
    p = w_u64(buf, p, max_len, g_rtw.wifi_pkts);
    p = w_str(buf, p, max_len, " bcn=");
    p = w_u64(buf, p, max_len, g_rtw.beacon_pkts);
    p = w_str(buf, p, max_len, " ppdu=");
    p = w_u64(buf, p, max_len, g_rtw.ppdu_pkts);
    p = w_str(buf, p, max_len, " c2h=");
    p = w_u64(buf, p, max_len, g_rtw.c2h_pkts);
    p = w_str(buf, p, max_len, " crc=");
    p = w_u64(buf, p, max_len, g_rtw.wifi_crc_err);
    p = w_str(buf, p, max_len, "\n");
    p = format_scan_list(buf, p, max_len, 0);
    rtw89_op_unlock();
    buf[p] = 0;
    return (u32)p;
}

u32 rtw89_status_text(char *buf, usize max_len) {
    if (!buf || max_len < 2) return 0;
    usize p = 0;
    if (!g_rtw.found) {
        p = w_str(buf, p, max_len, "WiFi: Realtek rtw89/RTL8851BE not present on this bus\n");
        if (g_rtw.fw_parsed) {
            p = w_str(buf, p, max_len, "  FW bundled: v");
            p = w_u64(buf, p, max_len, g_rtw.fw_major);
            p = w_str(buf, p, max_len, ".");
            p = w_u64(buf, p, max_len, g_rtw.fw_minor);
            p = w_str(buf, p, max_len, ".");
            p = w_u64(buf, p, max_len, g_rtw.fw_sub);
            p = w_str(buf, p, max_len, ".");
            p = w_u64(buf, p, max_len, g_rtw.fw_idx);
            p = w_str(buf, p, max_len, " (");
            p = w_u64(buf, p, max_len, g_rtw.fw_sec_count);
            p = w_str(buf, p, max_len, " sec, verified)\n");
        } else {
            p = w_str(buf, p, max_len, "  (Probe enabled for Intel N150 hardware: 10ec:b851)\n");
        }
        buf[p] = 0;
        return (u32)p;
    }

    p = w_str(buf, p, max_len, "WiFi: ");
    p = w_str(buf, p, max_len, rtw_chip_name(g_rtw.pid));
    p = w_str(buf, p, max_len, "\n  PCI: ");
    p = w_hex(buf, p, max_len, g_rtw.bus, 2);
    p = w_str(buf, p, max_len, ":");
    p = w_hex(buf, p, max_len, g_rtw.dev, 2);
    p = w_str(buf, p, max_len, ".");
    p = w_hex(buf, p, max_len, g_rtw.func, 1);
    p = w_str(buf, p, max_len, "  ID=");
    p = w_hex(buf, p, max_len, g_rtw.vid, 4);
    p = w_str(buf, p, max_len, ":");
    p = w_hex(buf, p, max_len, g_rtw.pid, 4);
    p = w_str(buf, p, max_len, "  BAR=0x");
    p = w_hex(buf, p, max_len, g_rtw.bar, g_rtw.bar > 0xFFFFFFFFULL ? 12 : 8);
    p = w_str(buf, p, max_len, "  CHIP=0x");
    p = w_hex(buf, p, max_len, g_rtw.chip_reg, 8);
    p = w_str(buf, p, max_len, " (Cut ");
    if (p + 1 < max_len) buf[p++] = (char)('A' + (g_rtw.cv & 0x0F));
    p = w_str(buf, p, max_len, g_rtw.has_msix ? ") [MSI-X]\n" : ")\n");

    p = w_str(buf, p, max_len, "  Power: ");
    p = w_str(buf, p, max_len, g_rtw.pwr_ok ? "ON" : "ERR");
    p = w_str(buf, p, max_len, " (0x0004=0x");
    p = w_hex(buf, p, max_len, g_rtw.pw_ctrl_before, 8);
    p = w_str(buf, p, max_len, "->0x");
    p = w_hex(buf, p, max_len, g_rtw.pw_ctrl_reg, 8);
    p = w_str(buf, p, max_len, " 0x03F0=0x");
    p = w_hex(buf, p, max_len, g_rtw.pwr_state_reg, 8);
    p = w_str(buf, p, max_len, " 0x0070=0x");
    p = w_hex(buf, p, max_len, g_rtw.sdio_ctrl_reg, 8);
    p = w_str(buf, p, max_len, ")\n");

    p = w_str(buf, p, max_len, "  EFUSE: ");
    if (g_rtw.mac_valid) {
        p = w_str(buf, p, max_len, "MAC=");
        for (int i = 0; i < 6; i++) {
            if (i) p = w_str(buf, p, max_len, ":");
            p = w_hex(buf, p, max_len, g_rtw.mac[i], 2);
        }
        p = w_str(buf, p, max_len, " (");
        p = w_u64(buf, p, max_len, g_rtw.efuse_blocks);
        p = w_str(buf, p, max_len, " blocks)\n");
    } else if (g_rtw.efuse_ok) {
        p = w_str(buf, p, max_len, "decoded, MAC blank (");
        p = w_u64(buf, p, max_len, g_rtw.efuse_blocks);
        p = w_str(buf, p, max_len, " blks, 0x30=0x");
        p = w_hex(buf, p, max_len, g_rtw.efuse_ctrl_reg, 8);
        p = w_str(buf, p, max_len, " nz=");
        p = w_hex(buf, p, max_len, g_rtw.efuse_nz_off, 4);
        p = w_str(buf, p, max_len, ":");
        p = w_hex(buf, p, max_len, g_rtw.efuse_nz_val, 2);
        p = w_str(buf, p, max_len, " v5ea=");
        p = w_hex(buf, p, max_len, g_rtw.efuse_ver_byte, 2);
        p = w_str(buf, p, max_len, " p4=");
        p = w_hex(buf, p, max_len, g_rtw.efuse_p4, 8);
        p = w_str(buf, p, max_len, ")\n");
    } else {
        p = w_str(buf, p, max_len, "timeout (0x0030=0x");
        p = w_hex(buf, p, max_len, g_rtw.efuse_ctrl_reg, 8);
        p = w_str(buf, p, max_len, " iso=0x");
        p = w_hex(buf, p, max_len, g_rtw.iso_ctrl_reg, 8);
        p = w_str(buf, p, max_len, ")\n");
    }

    p = w_str(buf, p, max_len, "  Firmware: ");
    if (!g_rtw.fw_present) {
        p = w_str(buf, p, max_len, "not bundled (run 'make fetch-fw && make')\n");
    } else if (!g_rtw.fw_parsed) {
        p = w_str(buf, p, max_len, "parse error (");
        p = w_u64(buf, p, max_len, g_rtw.fw_size);
        p = w_str(buf, p, max_len, " bytes)\n");
    } else {
        p = w_str(buf, p, max_len, "v");
        p = w_u64(buf, p, max_len, g_rtw.fw_major);
        p = w_str(buf, p, max_len, ".");
        p = w_u64(buf, p, max_len, g_rtw.fw_minor);
        p = w_str(buf, p, max_len, ".");
        p = w_u64(buf, p, max_len, g_rtw.fw_sub);
        p = w_str(buf, p, max_len, ".");
        p = w_u64(buf, p, max_len, g_rtw.fw_idx);
        p = w_str(buf, p, max_len, " -> ");
        if (g_rtw.dma_ok) {
            p = w_str(buf, p, max_len, "FWDL_STS=");
            p = w_u64(buf, p, max_len, g_rtw.fwdl_sts);
            p = w_str(buf, p, max_len, " (");
            p = w_str(buf, p, max_len, fwdl_sts_name(g_rtw.fwdl_sts));
            p = w_str(buf, p, max_len, ") pkts=");
            p = w_u64(buf, p, max_len, g_rtw.fwdl_pkts_sent);
            p = w_str(buf, p, max_len, " 0x01E0=");
            p = w_hex(buf, p, max_len, g_rtw.fw_ctrl_pre, 4);
            p = w_str(buf, p, max_len, "->");
            p = w_hex(buf, p, max_len, g_rtw.fw_ctrl_hdr, 4);
            p = w_str(buf, p, max_len, "->");
            p = w_hex(buf, p, max_len, g_rtw.fw_ctrl_reg, 8);
            p = w_str(buf, p, max_len, "\n");
            if (!g_rtw.fwdl_ok && g_rtw.status[0]) {
                p = w_str(buf, p, max_len, "    -> ");
                p = w_str(buf, p, max_len, g_rtw.status);
                p = w_str(buf, p, max_len, "\n    dma: cfg1=");
                p = w_hex(buf, p, max_len, g_rtw.ch12_cfg1_reg, 8);
                p = w_str(buf, p, max_len, " stop1=");
                p = w_hex(buf, p, max_len, g_rtw.ch12_stop1_reg, 8);
                p = w_str(buf, p, max_len, " idx=");
                p = w_hex(buf, p, max_len, g_rtw.ch12_idx_reg, 8);
                p = w_str(buf, p, max_len, " bdram=");
                p = w_hex(buf, p, max_len, g_rtw.ch12_bdram_reg, 8);
                p = w_str(buf, p, max_len, "\n    mac: dmac=");
                p = w_hex(buf, p, max_len, g_rtw.dmac_en_reg, 8);
                p = w_str(buf, p, max_len, " wde=");
                p = w_hex(buf, p, max_len, g_rtw.wde_ini_reg, 8);
                p = w_str(buf, p, max_len, " ple=");
                p = w_hex(buf, p, max_len, g_rtw.ple_ini_reg, 8);
                p = w_str(buf, p, max_len, " err=");
                p = w_hex(buf, p, max_len, g_rtw.dbg_err_reg, 8);
                p = w_str(buf, p, max_len, " busy=");
                p = w_hex(buf, p, max_len, g_rtw.dma_busy1_reg, 8);
                p = w_str(buf, p, max_len, "\n");
            }
        } else {
            p = w_str(buf, p, max_len, g_rtw.status);
            p = w_str(buf, p, max_len, "\n");
        }
    }
    if (g_rtw.fwdl_ok) {
        p = w_str(buf, p, max_len, "  Stage 2: ");
        if (g_rtw.stage2_ok) {
            p = w_str(buf, p, max_len, "READY  rfe=");
            p = w_u64(buf, p, max_len, g_rtw.rfe_type);
            p = w_str(buf, p, max_len, " rf18=0x");
            p = w_hex(buf, p, max_len, g_rtw.rf18_reg, 5);
            p = w_str(buf, p, max_len, g_rtw.c2h_ok ? " c2h=OK\n" : " c2h=NONE\n");
            p = w_str(buf, p, max_len, "  Radio RX: rxq=");
            p = w_u64(buf, p, max_len, g_rtw.rxq_pkts);
            p = w_str(buf, p, max_len, " wifi=");
            p = w_u64(buf, p, max_len, g_rtw.wifi_pkts);
            p = w_str(buf, p, max_len, " bcn=");
            p = w_u64(buf, p, max_len, g_rtw.beacon_pkts);
            p = w_str(buf, p, max_len, " ppdu=");
            p = w_u64(buf, p, max_len, g_rtw.ppdu_pkts);
            p = w_str(buf, p, max_len, " c2h=");
            p = w_u64(buf, p, max_len, g_rtw.c2h_pkts);
            p = w_str(buf, p, max_len, " crc=");
            p = w_u64(buf, p, max_len, g_rtw.wifi_crc_err);
            p = w_str(buf, p, max_len, "\n");
            p = w_str(buf, p, max_len, "  RXQ_IDX=0x");
            p = w_hex(buf, p, max_len, g_rtw.rxq_idx_reg, 8);
            p = w_str(buf, p, max_len, " RPQ_IDX=0x");
            p = w_hex(buf, p, max_len, g_rtw.rpq_idx_reg, 8);
            p = w_str(buf, p, max_len, " FLTR=0x");
            p = w_hex(buf, p, max_len, g_rtw.rx_fltr_reg, 8);
            p = w_str(buf, p, max_len, "\n");
            if (g_scan_ap_count > 0) {
                p = w_str(buf, p, max_len, "  Nearby APs:\n");
                p = format_scan_list(buf, p, max_len, 6);
            }
            p = w_str(buf, p, max_len, "  Stage 3: ");
            if (g_rtw.connected) {
                p = w_str(buf, p, max_len, "CONNECTED ");
                p = w_str(buf, p, max_len, g_rtw.assoc_ssid);
                p = w_str(buf, p, max_len, " CH");
                p = w_u64(buf, p, max_len, g_rtw.assoc_ch);
                p = w_str(buf, p, max_len, g_rtw.encrypted ? " WPA2-PSK AID=" : " OPEN AID=");
                p = w_u64(buf, p, max_len, g_rtw.assoc_aid);
                p = w_str(buf, p, max_len, "\n");
            } else {
                p = w_str(buf, p, max_len, "IDLE");
                if (g_rtw.conn_status[0]) {
                    p = w_str(buf, p, max_len, " (");
                    p = w_str(buf, p, max_len, g_rtw.conn_status);
                    p = w_str(buf, p, max_len, ")");
                }
                p = w_str(buf, p, max_len, "\n");
            }
            p = w_str(buf, p, max_len, "  TX: sent=");
            p = w_u64(buf, p, max_len, g_rtw.tx_pkts);
            p = w_str(buf, p, max_len, " ack=");
            p = w_u64(buf, p, max_len, g_rtw.tx_done);
            p = w_str(buf, p, max_len, " retry=");
            p = w_u64(buf, p, max_len, g_rtw.tx_retry);
            p = w_str(buf, p, max_len, " drop=");
            p = w_u64(buf, p, max_len, g_rtw.tx_drop);
            p = w_str(buf, p, max_len, " rpp=0x");
            p = w_hex(buf, p, max_len, g_rtw.last_rpp, 8);
            p = w_str(buf, p, max_len, "\n  DATA: rx=");
            p = w_u64(buf, p, max_len, g_rtw.rx_data_pkts);
            p = w_str(buf, p, max_len, " eapol=");
            p = w_u64(buf, p, max_len, g_rtw.eapol_tx);
            p = w_str(buf, p, max_len, "/");
            p = w_u64(buf, p, max_len, g_rtw.eapol_rx);
            p = w_str(buf, p, max_len, " ccmp_err=");
            p = w_u64(buf, p, max_len, g_rtw.rx_ccmp_err);
            p = w_str(buf, p, max_len, " dup=");
            p = w_u64(buf, p, max_len, g_rtw.dup_rx_dropped);
            p = w_str(buf, p, max_len, "\n  FSM: state=");
            p = w_u64(buf, p, max_len, g_rtw.link_state);
            p = w_str(buf, p, max_len, " rate=0x");
            p = w_hex(buf, p, max_len, g_rtw.tx_rate_hw, 2);
            p = w_str(buf, p, max_len, " reconn=");
            p = w_u64(buf, p, max_len, g_rtw.reconnect_count);
            p = w_str(buf, p, max_len, " ka=");
            p = w_u64(buf, p, max_len, g_rtw.keepalive_tx);
            p = w_str(buf, p, max_len, "/");
            p = w_u64(buf, p, max_len, g_rtw.keepalive_fail);
            p = w_str(buf, p, max_len, " rekey=");
            p = w_u64(buf, p, max_len, g_rtw.ptk_rekeys);
            p = w_str(buf, p, max_len, "/");
            p = w_u64(buf, p, max_len, g_rtw.gtk_rekeys);
            p = w_str(buf, p, max_len, "\n");
        } else {
            p = w_str(buf, p, max_len, "FAIL step=");
            p = w_u64(buf, p, max_len, g_rtw.stage2_step);
            p = w_str(buf, p, max_len, " (");
            p = w_str(buf, p, max_len, g_rtw.stage2_err);
            p = w_str(buf, p, max_len, ")\n");
        }
    }
    buf[p] = 0;
    return (u32)p;
}

/* ---------- 6. Pure-Logic Self-Test (EFUSE Decoder + MFW NORMAL_CE/dyn_hdr Parser) ---------- */
bool rtw89_selftest(void) {
    /* Test 1: Encode MAC de:ad:be:ef:88:51 at logical offset 0x400 (blk_idx=0x80, word_en=0x08)
     * wrapped with RTL8851B 4-byte sec_ctrl header and trailing 4-byte sec_ctrl tail. */
    static const u8 synth_phy[] = {
        0xFF, 0xFF, 0xFF, 0xFF,
        0x08, 0x08,
        0xDE, 0xAD,
        0xBE, 0xEF,
        0x88, 0x51,
        0xFF, 0xFF, 0xFF, 0xFF
    };
    u8 log_buf[EFUSE_LOG_SIZE];
    u32 blks = rtw89_decode_logical_efuse(synth_phy, sizeof(synth_phy),
                                          RTL8851B_EFUSE_SEC_CTRL_SIZE,
                                          log_buf, sizeof(log_buf));
    if (blks != 1) return false;
    static const u8 expect_mac[6] = { 0xDE, 0xAD, 0xBE, 0xEF, 0x88, 0x51 };
    if (memcmp(&log_buf[RTL8851BE_EFUSE_MAC_OFF], expect_mac, 6) != 0) return false;
    if (!mac_is_valid(expect_mac)) return false;

    /* Test 2: Synthetic MFW (sig=0xFF) with NORMAL_CE (type=5), cv=0, dyn_hdr=1 (64B), 3 sections */
    u8 mfw_blob[16 + 16 + 32 + 48 + 64 + 24];
    memset(mfw_blob, 0, sizeof(mfw_blob));
    mfw_blob[0] = RTW89_MFW_SIG;
    mfw_blob[1] = 1;
    mfw_blob[16 + 0] = 0;                    /* cv = 0 */
    mfw_blob[16 + 1] = RTW89_FW_NORMAL_CE;   /* type = 5 */
    mfw_blob[16 + 2] = 0;                    /* mp = 0 */
    mfw_blob[16 + 4] = 32;                   /* shift = 32 */
    mfw_blob[16 + 8] = 168;                  /* size = 32+48+64+24 */
    /* FwHdr at offset 32: v0.29.41.5, sec_num=3, dyn_hdr=1 */
    mfw_blob[32 + 4] = 0;
    mfw_blob[32 + 5] = 29;
    mfw_blob[32 + 6] = 41;
    mfw_blob[32 + 7] = 5;
    mfw_blob[32 + 25] = 3;                   /* sec_num = 3 */
    mfw_blob[32 + 30] = 1;                   /* w7 BIT(16) = dyn_hdr */
    /* Section headers at 64 (3 * 16 = 48 bytes) */
    mfw_blob[64 + 3] = 0xB8; mfw_blob[64 + 4] = 10; mfw_blob[64 + 7] = 0x02;
    mfw_blob[80 + 3] = 0xB8; mfw_blob[80 + 4] = 8;  mfw_blob[80 + 7] = 0x01;
    mfw_blob[96 + 3] = 0xB8; mfw_blob[96 + 4] = 6;  mfw_blob[96 + 7] = 0x09;
    /* DynHdr at 112: len = 64, cnt = 1 */
    mfw_blob[112 + 0] = 64;
    mfw_blob[112 + 4] = 1;

    Rtw89ParsedFw pf;
    if (!rtw89_parse_fw_image(mfw_blob, sizeof(mfw_blob), 0, &pf)) return false;
    if (!pf.valid || pf.major != 0 || pf.minor != 29 || pf.sub != 41 || pf.idx != 5) return false;
    if (pf.sec_count != 3 || pf.base_hdr_len != 80 || pf.hdr_len != 144) return false;
    if (pf.secs[0].size != 10 || pf.secs[1].size != 8 || pf.secs[2].size != 6) return false;

    /* Test 3: Verify 24-byte TXWD body encoding for CH12 FWCMD/FWDL packets */
    u8 txwd[RTW89_TXWD_BODY_SIZE];
    rtw89_fill_fwcmd_txwd(txwd, 88, false);
    if (le32_at(txwd + 0) != 0x000C0000U || le32_at(txwd + 8) != 88U) return false;
    if (le32_at(txwd + 4) != 0 || le32_at(txwd + 12) != 0 ||
        le32_at(txwd + 16) != 0 || le32_at(txwd + 20) != 0) return false;

    rtw89_fill_fwcmd_txwd(txwd, 2020, true);
    if (le32_at(txwd + 0) != 0x001C0000U || le32_at(txwd + 8) != 2020U) return false;
    if (le32_at(txwd + 4) != 0 || le32_at(txwd + 12) != 0 ||
        le32_at(txwd + 16) != 0 || le32_at(txwd + 20) != 0) return false;

    /* Test 4: Verify RXBD info + long RX descriptor offset/type + PPDU RSSI parser */
    u8 rx_buf[128];
    memset(rx_buf, 0, sizeof(rx_buf));
    /* rxbd_info: FS=1, LS=1, write_size=80 */
    u32 bd_info = (1U << 15) | (1U << 14) | 80U;
    rx_buf[0] = (u8)(bd_info & 0xFF); rx_buf[1] = (u8)(bd_info >> 8);
    rx_buf[2] = (u8)(bd_info >> 16);  rx_buf[3] = (u8)(bd_info >> 24);
    /* rxdesc_long: pkt_size=34, shift=1 (+2B), pkt_type=0 (WIFI), drv_info=1 (+8B), long=1 (+32B) */
    u32 dw0 = 34U | (1U << 14) | (RTW89_RX_TYPE_WIFI << 24) | (1U << 28) | (1U << 31);
    rx_buf[4] = (u8)(dw0 & 0xFF); rx_buf[5] = (u8)(dw0 >> 8);
    rx_buf[6] = (u8)(dw0 >> 16);  rx_buf[7] = (u8)(dw0 >> 24);
    Rtw89RxMeta meta;
    rtw89_rx_desc_parse(rx_buf, sizeof(rx_buf), &meta);
    if (!meta.valid || !meta.fs || !meta.ls || !meta.long_rxd) return false;
    if (meta.pkt_type != RTW89_RX_TYPE_WIFI || meta.pkt_size != 34U) return false;
    if (meta.payload_off != (4U + 32U + 2U + 8U)) return false;

    u8 ppdu_buf[8] = { 0x80, 0x01, 0x00, 0x00, 100, 0x00, 0x00, 0x00 };
    if (rtw89_ppdu_parse_rssi(ppdu_buf, sizeof(ppdu_buf), false) != -60) return false;

    /* Test 5: Verify 802.11 Beacon IE parser (SSID, DS channel, BSSID, RSN WPA2-PSK) */
    static const u8 bcn[] = {
        /* 24-byte 802.11 Mgmt Beacon header */
        0x80, 0x00, 0x00, 0x00,
        0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
        0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF,
        0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF,
        0x00, 0x00,
        /* 12-byte fixed fields (timestamp + interval + cap=ESS+Privacy) */
        0,0,0,0,0,0,0,0, 0x64,0x00, 0x11,0x00,
        /* IE 0: SSID "OliveNet" */
        0x00, 8, 'O','l','i','v','e','N','e','t',
        /* IE 3: DS Parameter Set ch=6 */
        0x03, 1, 6,
        /* IE 48: RSN WPA2-PSK (CCMP, PSK 00:0F:AC:02) */
        0x30, 20,
        0x01, 0x00,
        0x00, 0x0F, 0xAC, 0x04,
        0x01, 0x00, 0x00, 0x0F, 0xAC, 0x04,
        0x01, 0x00, 0x00, 0x0F, 0xAC, 0x02,
        0x00, 0x00
    };
    Rtw89ScanAp test_aps[4];
    u32 test_cnt = 0;
    if (!rtw89_parse_beacon_mgmt(bcn, sizeof(bcn), -54, 1, test_aps, &test_cnt, 4)) return false;
    if (test_cnt != 1) return false;
    if (strcmp(test_aps[0].ssid, "OliveNet") != 0) return false;
    if (test_aps[0].channel != 6 || test_aps[0].security != RTW89_SEC_WPA2) return false;
    if (test_aps[0].rssi_dbm != -54) return false;
    static const u8 expect_bssid[6] = { 0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF };
    if (memcmp(test_aps[0].bssid, expect_bssid, 6) != 0) return false;

    /* Test 6: PPDU RSSI with mac_info_valid=1 (rxinfo 8B + 1 usr 4B + 4B align + 96B rx_cnt + 16B PLCP) */
    u8 ppdu_mac[136];
    memset(ppdu_mac, 0, sizeof(ppdu_mac));
    put_le32(ppdu_mac + 0, 1U | (1U << 29)); /* usr_num=1, rx_cnt_vld=1 */
    put_le32(ppdu_mac + 4, (2U << 16));      /* plcp_len=2 => 16B */
    /* phy_sts starts at 8 + 4 + 4 + 96 + 16 = 128 */
    put_le32(ppdu_mac + 128, 0x80U);         /* rssi_avg_valid=1 */
    put_le32(ppdu_mac + 132, 130U);          /* (130>>1) - 110 = 65 - 110 = -45 dBm */
    if (rtw89_ppdu_parse_rssi(ppdu_mac, sizeof(ppdu_mac), true) != -45) return false;

    /* Test 7: WPA2/WPA3 transition RSN IE (AKM 02 PSK + AKM 08 SAE, group cipher 04) */
    static const u8 bcn_wpa23[] = {
        0x80, 0x00, 0x00, 0x00,
        0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
        0x11, 0x22, 0x33, 0x44, 0x55, 0x66,
        0x11, 0x22, 0x33, 0x44, 0x55, 0x66,
        0x00, 0x00,
        0,0,0,0,0,0,0,0, 0x64,0x00, 0x11,0x00,
        0x00, 6, 'T','z','a','h','o','r',
        0x03, 1, 2,
        0x30, 24,
        0x01, 0x00,
        0x00, 0x0F, 0xAC, 0x04,
        0x01, 0x00, 0x00, 0x0F, 0xAC, 0x04,
        0x02, 0x00, 0x00, 0x0F, 0xAC, 0x02, 0x00, 0x0F, 0xAC, 0x08,
        0x00, 0x00
    };
    test_cnt = 0;
    if (!rtw89_parse_beacon_mgmt(bcn_wpa23, sizeof(bcn_wpa23), -45, 2, test_aps, &test_cnt, 4)) return false;
    if (test_cnt != 1 || test_aps[0].security != RTW89_SEC_WPA2_WPA3 || test_aps[0].group_cipher != 4) return false;

    /* Test 8: POH 64-byte TXWD builder verification for CH8 Mgmt & ACH0 Data */
    u8 txwd64[64];
    rtw89_fill_txwd_poh(txwd64, 8U, RTW89_TX_QSEL_B0_MGMT, 30U, 24U, 7U, RTW89_HW_RATE_CCK1, true, 5U, 0x12345000U);
    if (le32_at(txwd64 + 0) != ((1U << 22) | (8U << 16) | (12U << 11) | (1U << 7))) return false;
    if (le32_at(txwd64 + 8) != ((RTW89_TX_QSEL_B0_MGMT << 17) | 30U)) return false;
    if (le32_at(txwd64 + 12) != 7U) return false;
    if (le32_at(txwd64 + 24) != ((1U << 30) | (1U << 10))) return false;
    if (le16_at(txwd64 + 48) != (0x8000U | 5U)) return false;
    if (le16_at(txwd64 + 56) != 30U || le16_at(txwd64 + 58) != 0x8001U || le32_at(txwd64 + 60) != 0x12345000U) return false;

    /* Test 9: Ethernet II -> 802.11 CCMP encrypt -> CCMP decrypt -> Ethernet II round-trip */
    static const u8 tk_rt[16] = { 1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16 };
    static const u8 eth_in[18] = {
        0xFF,0xFF,0xFF,0xFF,0xFF,0xFF, 0xF4,0x28,0x9D,0x87,0x2E,0xD5, 0x08,0x06, 0x00,0x01,0x08,0x00
    };
    u8 hdr_rt[24] = { 0x08,0x01, 0x3A,0x01, 1,2,3,4,5,6, 0xF4,0x28,0x9D,0x87,0x2E,0xD5, 0xFF,0xFF,0xFF,0xFF,0xFF,0xFF, 0x10,0x00 };
    u8 msdu_rt[12] = { 0xAA,0xAA,0x03,0x00,0x00,0x00, 0x08,0x06, 0x00,0x01,0x08,0x00 };
    u8 enc_rt[80], dec_rt[32];
    usize enc_l = 0, dec_l = 0;
    if (!wifi_ccmp_encrypt(tk_rt, 42ULL, 0, hdr_rt, 24, msdu_rt, 12, enc_rt, &enc_l)) return false;
    if (!wifi_ccmp_decrypt(tk_rt, enc_rt, enc_l, 24, dec_rt, &dec_l, NULL, NULL)) return false;
    if (dec_l != 12 || memcmp(dec_rt, msdu_rt, 12) != 0) return false;
    if (dec_rt[6] != eth_in[12] || dec_rt[7] != eth_in[13] || memcmp(dec_rt + 8, eth_in + 14, 4) != 0) return false;

    /* Test 10: EAPOL-Key MIC verification ignores 4-byte trailing FCS/padding */
    u8 ep_fcs[103];
    memset(ep_fcs, 0, sizeof(ep_fcs));
    ep_fcs[0] = 1; ep_fcs[1] = 3;
    put_be16(ep_fcs + 2, 95U); /* eapol_len = 99 bytes */
    ep_fcs[4] = 2;
    put_be16(ep_fcs + 5, 0x13CAU);
    ep_fcs[16] = 0x5A;
    u8 ep_mic[20];
    wifi_hmac_sha1(tk_rt, 16, ep_fcs, 99U, ep_mic);
    memcpy(ep_fcs + 81, ep_mic, 16);
    ep_fcs[99] = 0xDE; ep_fcs[100] = 0xAD; ep_fcs[101] = 0xBE; ep_fcs[102] = 0xEF;
    if (!rtw89_verify_eapol_mic(ep_fcs, sizeof(ep_fcs), tk_rt)) return false;
    ep_fcs[16] ^= 0x01U;
    if (rtw89_verify_eapol_mic(ep_fcs, sizeof(ep_fcs), tk_rt)) return false;

    /* Test 11: Multi-subframe A-MSDU extraction (2 subframes + 4-byte padding) */
    {
        u8 amsdu[64];
        memset(amsdu, 0, sizeof(amsdu));
        /* Subframe 0: DA/SA + len=9 (8 LLC + 1 payload) + 1 byte pad => 24 bytes */
        memset(amsdu + 0, 0x11, 6);
        memset(amsdu + 6, 0x22, 6);
        put_be16(amsdu + 12, 9U);
        amsdu[14] = 0xAA; amsdu[15] = 0xAA; amsdu[16] = 0x03;
        put_be16(amsdu + 20, 0x0806U);
        amsdu[22] = 0x5A;
        /* Subframe 1 starts at offset 24: len=10 => ends at 48 */
        memset(amsdu + 24, 0x33, 6);
        memset(amsdu + 30, 0x44, 6);
        put_be16(amsdu + 36, 10U);
        amsdu[38] = 0xAA; amsdu[39] = 0xAA; amsdu[40] = 0x03;
        put_be16(amsdu + 44, 0x0800U);
        amsdu[46] = 0xBE; amsdu[47] = 0xEF;
        Rtw89Subframe sfs[4];
        if (rtw89_extract_amsdu_subframes(amsdu, 48U, sfs, 4U) != 2U) return false;
        if (sfs[0].ethertype != 0x0806U || sfs[0].pl_len != 1U || sfs[0].pl[0] != 0x5A) return false;
        if (sfs[1].ethertype != 0x0800U || sfs[1].pl_len != 2U || sfs[1].pl[0] != 0xBE || sfs[1].pl[1] != 0xEF) return false;
    }

    /* Test 12: 802.11 (seq, frag) duplicate retry filter */
    {
        u16 lseq[17]; bool lval[17];
        memset(lseq, 0, sizeof(lseq));
        memset(lval, 0, sizeof(lval));
        if (rtw89_check_rx_dup(lseq, lval, 0, 0x0120U, false)) return false;
        if (!rtw89_check_rx_dup(lseq, lval, 0, 0x0120U, true)) return false;
        if (rtw89_check_rx_dup(lseq, lval, 0, 0x0120U, false)) return false;
        if (rtw89_check_rx_dup(lseq, lval, 0, 0x0130U, true)) return false;
    }

    /* Test 13: Adaptive TX rate controller */
    {
        Rtw89RateCtrl rc = { .idx = 3U, .clean_ok = 0U };
        if (rtw89_rate_ctrl_update(&rc, 4, 0, 1, -60) != RTW89_HW_RATE_OFDM6) return false;
        if (rtw89_rate_ctrl_update(&rc, 2, 4, 0, -60) != RTW89_HW_RATE_CCK2) return false;
        if (rtw89_rate_ctrl_update(&rc, 24, 0, 0, -55) != RTW89_HW_RATE_OFDM6) return false;
        if (rtw89_rate_ctrl_update(&rc, 24, 0, 0, -55) != RTW89_HW_RATE_OFDM12) return false;
        if (rtw89_rate_ctrl_update(&rc, 24, 0, 0, -55) != RTW89_HW_RATE_OFDM24) return false;
    }

    /* Test 14: Exponential reconnect backoff schedule */
    if (rtw89_reconnect_backoff_ms(0) != 1000ULL) return false;
    if (rtw89_reconnect_backoff_ms(1) != 2000ULL) return false;
    if (rtw89_reconnect_backoff_ms(2) != 4000ULL) return false;
    if (rtw89_reconnect_backoff_ms(3) != 8000ULL) return false;
    if (rtw89_reconnect_backoff_ms(4) != 15000ULL) return false;
    if (rtw89_reconnect_backoff_ms(9) != 15000ULL) return false;
    return true;
}
