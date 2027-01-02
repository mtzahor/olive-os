#include "gpu/intel_xe.h"
#include "gpu/intel_xe_internal.h"
#include "pci/pci.h"
#include "mm/pmm.h"
#include "mm/vmm.h"
#include "mm/heap.h"
#include "time/timer.h"
#include "sched/sched.h"
#include "acpi/apic.h"
#include "arch/x86_64/idt.h"
#include "smp/smp.h"
#include "console/kprintf.h"
#include "sync/spinlock.h"
#include "arch/x86_64/cpu.h"
#include "lib/string.h"

/* --------------------------------------------------------------------------
 * Intel Gen12 Xe-LP / Display Ver 12 & 13 Register Offsets (BAR0 GTTMMADR)
 * -------------------------------------------------------------------------- */
#define XE_PCI_VENDOR_INTEL         0x8086U
#define XE_PCI_CFG_MGGC0            0x50U
#define XE_PCI_CFG_GEN11_BDSM_LO    0xC0U
#define XE_PCI_CFG_GEN11_BDSM_HI    0xC4U

#define XE_MMIO_SIZE                (2U * 1024U * 1024U)
#define XE_GGTT_BAR0_OFF            0x800000ULL

/* Forcewake & GT */
#define XE_REG_FORCEWAKE_GT_GEN9     0x00A188U
#define XE_REG_FORCEWAKE_ACK_GT_GEN9 0x130044U
#define XE_REG_MIRROR_FUSE3          0x009118U
#define XE_REG_EU_DISABLE0           0x009134U
#define XE_REG_RP_STATE_CAP          0x145998U /* MCHBAR_MIRROR_BASE_SNB + 0x5998 */
#define XE_REG_RPSTAT1               0x1381B4U
#define XE_REG_GFX_FLSH_CNTL_GEN6    0x101008U
#define XE_GUC_GGTT_TOP              0xFEE00000ULL

/* Pipe / Transcoder (per pipe 0..3, stride 0x1000) */
#define XE_REG_TRANS_HTOTAL(p)      (0x60000U + ((u32)(p) * 0x1000U))
#define XE_REG_TRANS_VTOTAL(p)      (0x6000CU + ((u32)(p) * 0x1000U))
#define XE_REG_PIPESRC(p)           (0x6001CU + ((u32)(p) * 0x1000U))
#define XE_REG_PIPEDSL(p)           (0x70000U + ((u32)(p) * 0x1000U))
#define XE_REG_TRANSCONF(p)         (0x70008U + ((u32)(p) * 0x1000U))
#define XE_REG_PIPE_FRMCOUNT(p)     (0x70040U + ((u32)(p) * 0x1000U))

#define XE_TRANSCONF_ENABLE         (1U << 31)
#define XE_TRANSCONF_STATE_ENABLE   (1U << 30)
#define XE_PIPEDSL_LINE_MASK        0x00001FFFU

/* Universal Primary Plane 1 (per pipe 0..3, stride 0x1000) */
#define XE_REG_PLANE_CTL_1(p)       (0x70180U + ((u32)(p) * 0x1000U))
#define XE_REG_PLANE_STRIDE_1(p)    (0x70188U + ((u32)(p) * 0x1000U))
#define XE_REG_PLANE_SIZE_1(p)      (0x70190U + ((u32)(p) * 0x1000U))
#define XE_REG_PLANE_SURF_1(p)      (0x7019CU + ((u32)(p) * 0x1000U))
#define XE_REG_PLANE_SURFLIVE_1(p)  (0x701ACU + ((u32)(p) * 0x1000U))
#define XE_REG_PLANE_WM_1(p, lvl)   (0x70240U + ((u32)(p) * 0x1000U) + ((u32)(lvl) * 4U))
#define XE_REG_PLANE_BUF_CFG_1(p)   (0x7027CU + ((u32)(p) * 0x1000U))

#define XE_PLANE_CTL_ENABLE         (1U << 31)
#define XE_PLANE_CTL_TILED_MASK     (0x7U << 10)
#define XE_PLANE_SURF_ADDR_MASK     0xFFFFF000U
#define XE_PLANE_STRIDE_MASK        0x00000FFFU /* Display Ver 13 */

/* Hardware Cursor Plane (per pipe 0..3, stride 0x1000) */
#define XE_REG_CUR_CTL(p)           (0x70080U + ((u32)(p) * 0x1000U))
#define XE_REG_CUR_BASE(p)          (0x70084U + ((u32)(p) * 0x1000U))
#define XE_REG_CUR_POS(p)           (0x70088U + ((u32)(p) * 0x1000U))
#define XE_REG_CUR_WM(p, lvl)       (0x70140U + ((u32)(p) * 0x1000U) + ((u32)(lvl) * 4U))
#define XE_REG_CUR_WM_TRANS(p)      (0x70168U + ((u32)(p) * 0x1000U))
#define XE_REG_CUR_BUF_CFG(p)       (0x7017CU + ((u32)(p) * 0x1000U))

#define XE_CUR_MODE_64_ARGB_AX      0x00000027U
#define XE_CUR_GAMMA_ENABLE         (1U << 26)
#define XE_CUR_PIPE_CSC_ENABLE      (1U << 24)
#define XE_CUR_POS_X_SIGN           (1U << 15)
#define XE_CUR_POS_Y_SIGN           (1U << 31)
#define XE_CUR_POS_COORD_MASK       0x00001FFFU

/* Backlight PWM (BXT / CNP / TGL / ADL / TWL) */
#define XE_REG_BLC_PWM_CTL0         0x0C8250U
#define XE_REG_BLC_PWM_CTL1         0x0C8350U
#define XE_BLC_OFF_CTL              0x00U
#define XE_BLC_OFF_FREQ             0x04U
#define XE_BLC_OFF_DUTY             0x08U
#define XE_BLC_PWM_ENABLE           (1U << 31)
#define XE_BLC_PWM_POLARITY         (1U << 29)

#define XE_GGTT_PAGE_PRESENT        1ULL
#define XE_GGTT_PHYS_MASK           0x000FFFFFFFFFF000ULL
#define XE_MAX_FLIP_BYTES           (32U * 1024U * 1024U)
#define XE_CUR_PAGES                4U /* 64 * 64 * 4 = 16 KiB */
#define XE_CUR_DDB_BLOCKS           16U

/* Universal Overlay Plane 2 (per pipe 0..3, stride 0x1000) */
#define XE_REG_PLANE_COLOR_CTL_1(p) (0x701CCU + ((u32)(p) * 0x1000U))
#define XE_REG_PLANE_CTL_2(p)       (0x70280U + ((u32)(p) * 0x1000U))
#define XE_REG_PLANE_STRIDE_2(p)    (0x70288U + ((u32)(p) * 0x1000U))
#define XE_REG_PLANE_POS_2(p)       (0x7028CU + ((u32)(p) * 0x1000U))
#define XE_REG_PLANE_SIZE_2(p)      (0x70290U + ((u32)(p) * 0x1000U))
#define XE_REG_PLANE_SURF_2(p)      (0x7029CU + ((u32)(p) * 0x1000U))
#define XE_REG_PLANE_OFFSET_2(p)    (0x702A4U + ((u32)(p) * 0x1000U))
#define XE_REG_PLANE_SURFLIVE_2(p)  (0x702ACU + ((u32)(p) * 0x1000U))
#define XE_REG_PLANE_COLOR_CTL_2(p) (0x702CCU + ((u32)(p) * 0x1000U))
#define XE_REG_PLANE_WM_2(p, lvl)   (0x70340U + ((u32)(p) * 0x1000U) + ((u32)(lvl) * 4U))
#define XE_REG_PLANE_WM_TRANS_2(p)  (0x70368U + ((u32)(p) * 0x1000U))
#define XE_REG_PLANE_BUF_CFG_2(p)   (0x7037CU + ((u32)(p) * 0x1000U))

#define XE_PLANE_CTL_FORMAT_XRGB_8888       (4U << 24)
#define XE_PLANE_CTL_ORDER_RGBX             (1U << 20)
#define XE_PLANE_COLOR_PIPE_CSC_ENABLE      (1U << 23)
#define XE_PLANE_COLOR_ALPHA_MASK           (3U << 4)
#define XE_PLANE_COLOR_ALPHA_DISABLE        (0U << 4)
#define XE_PLANE_COLOR_ALPHA_SW_PREMULTIPLY (2U << 4)
#define XE_PLANE_COLOR_ALPHA_HW_PREMULTIPLY (3U << 4)
#define XE_OVL_DDB_BLOCKS                128U
#define XE_OVL_GGTT_PAGES                4096U /* 16 MiB reusable window */

/* Display Ver 13 Pipe/Plane Scaler 1 (per pipe, stride 0x800) */
#define XE_REG_PS_WIN_POS_1(p)      (0x68170U + ((u32)(p) * 0x800U))
#define XE_REG_PS_WIN_SZ_1(p)       (0x68174U + ((u32)(p) * 0x800U))
#define XE_REG_PS_CTRL_1(p)         (0x68180U + ((u32)(p) * 0x800U))
#define XE_PS_SCALER_EN             (1U << 31)
#define XE_PS_PLANE_SEL(idx)        (((u32)(idx) + 1U) << 25)

/* Pipe Color Space Conversion (per pipe, stride 0x100) */
#define XE_REG_PIPE_CSC_COEFF_RY_GY(p) (0x49010U + ((u32)(p) * 0x100U))
#define XE_REG_PIPE_CSC_COEFF_BY(p)    (0x49014U + ((u32)(p) * 0x100U))
#define XE_REG_PIPE_CSC_COEFF_RU_GU(p) (0x49018U + ((u32)(p) * 0x100U))
#define XE_REG_PIPE_CSC_COEFF_BU(p)    (0x4901CU + ((u32)(p) * 0x100U))
#define XE_REG_PIPE_CSC_COEFF_RV_GV(p) (0x49020U + ((u32)(p) * 0x100U))
#define XE_REG_PIPE_CSC_COEFF_BV(p)    (0x49024U + ((u32)(p) * 0x100U))
#define XE_REG_PIPE_CSC_MODE(p)        (0x49028U + ((u32)(p) * 0x100U))
#define XE_REG_PIPE_CSC_PREOFF_HI(p)   (0x49030U + ((u32)(p) * 0x100U))
#define XE_REG_PIPE_CSC_PREOFF_ME(p)   (0x49034U + ((u32)(p) * 0x100U))
#define XE_REG_PIPE_CSC_PREOFF_LO(p)   (0x49038U + ((u32)(p) * 0x100U))
#define XE_REG_PIPE_CSC_POSTOFF_HI(p)  (0x49040U + ((u32)(p) * 0x100U))
#define XE_REG_PIPE_CSC_POSTOFF_ME(p)  (0x49044U + ((u32)(p) * 0x100U))
#define XE_REG_PIPE_CSC_POSTOFF_LO(p)  (0x49048U + ((u32)(p) * 0x100U))
#define XE_ICL_CSC_ENABLE              (1U << 31)

/* Gen11+/Gen12 Display Interrupts */
#define XE_REG_GFX_MSTR_IRQ         0x190010U
#define XE_REG_DISPLAY_INT_CTL      0x044200U
#define XE_REG_DE_PIPE_ISR(p)       (0x044400U + ((u32)(p) * 0x10U))
#define XE_REG_DE_PIPE_IMR(p)       (0x044404U + ((u32)(p) * 0x10U))
#define XE_REG_DE_PIPE_IIR(p)       (0x044408U + ((u32)(p) * 0x10U))
#define XE_REG_DE_PIPE_IER(p)       (0x04440CU + ((u32)(p) * 0x10U))
#define XE_GEN11_MASTER_IRQ         (1U << 31)
#define XE_GEN11_DISPLAY_IRQ        (1U << 16)
#define XE_GEN11_DISPLAY_IRQ_ENABLE (1U << 31)
#define XE_GEN8_PIPE_VBLANK         (1U << 0)

/* --------------------------------------------------------------------------
 * PCI Device Table (Twin Lake N150, Alder Lake-N/P/S, Raptor Lake, Tiger Lake)
 * -------------------------------------------------------------------------- */
typedef struct {
    u16 dev_id;
    u16 eu_count;
    const char *name;
} XeDevEntry;

static const XeDevEntry g_xe_devs[] = {
    /* Twin Lake (Intel N150) */
    { 0x46D4, 24, "Intel UHD Graphics (Twin Lake N150 Xe-LP)" },
    { 0x46D3, 32, "Intel UHD Graphics (Twin Lake Xe-LP)" },
    { 0x46D5, 24, "Intel UHD Graphics (Twin Lake Xe-LP)" },
    /* Alder Lake-N */
    { 0x46D0, 32, "Intel UHD Graphics (Alder Lake-N Xe-LP)" },
    { 0x46D1, 24, "Intel UHD Graphics (Alder Lake-N N100)" },
    { 0x46D2, 16, "Intel UHD Graphics (Alder Lake-N Xe-LP)" },
    /* Alder Lake-P / U / S */
    { 0x4626, 96, "Intel Iris Xe Graphics (Alder Lake-P)" },
    { 0x4628, 96, "Intel Iris Xe Graphics (Alder Lake-P)" },
    { 0x462A, 64, "Intel UHD Graphics (Alder Lake-P)" },
    { 0x4680, 32, "Intel UHD Graphics 770 (Alder Lake-S)" },
    { 0x4682, 24, "Intel UHD Graphics 730 (Alder Lake-S)" },
    { 0x4688, 32, "Intel UHD Graphics (Alder Lake-S)" },
    { 0x468A, 16, "Intel UHD Graphics (Alder Lake-S)" },
    { 0x468B, 16, "Intel UHD Graphics (Alder Lake-S)" },
    { 0x4690, 32, "Intel UHD Graphics 770 (Alder Lake-S)" },
    { 0x4692, 24, "Intel UHD Graphics 730 (Alder Lake-S)" },
    { 0x4693, 16, "Intel UHD Graphics 710 (Alder Lake-S)" },
    { 0x46A0, 96, "Intel Iris Xe Graphics (Alder Lake-P)" },
    { 0x46A1, 96, "Intel Iris Xe Graphics (Alder Lake-P)" },
    { 0x46A2, 96, "Intel Iris Xe Graphics (Alder Lake-P)" },
    { 0x46A3, 48, "Intel UHD Graphics (Alder Lake-P)" },
    { 0x46A6, 96, "Intel Iris Xe Graphics (Alder Lake-P)" },
    { 0x46A8, 80, "Intel Iris Xe Graphics (Alder Lake-P)" },
    { 0x46AA, 64, "Intel Iris Xe Graphics (Alder Lake-P)" },
    { 0x46B0, 96, "Intel Iris Xe Graphics (Alder Lake-P)" },
    { 0x46B1, 80, "Intel Iris Xe Graphics (Alder Lake-P)" },
    { 0x46B2, 96, "Intel Iris Xe Graphics (Alder Lake-P)" },
    { 0x46B3, 48, "Intel UHD Graphics (Alder Lake-P)" },
    { 0x46C0, 96, "Intel Iris Xe Graphics (Alder Lake-P)" },
    { 0x46C1, 80, "Intel Iris Xe Graphics (Alder Lake-P)" },
    { 0x46C2, 96, "Intel Iris Xe Graphics (Alder Lake-P)" },
    { 0x46C3, 48, "Intel UHD Graphics (Alder Lake-P)" },
    /* Raptor Lake-P / U / S */
    { 0xA720, 96, "Intel Iris Xe Graphics (Raptor Lake-P)" },
    { 0xA721, 64, "Intel UHD Graphics (Raptor Lake-U)" },
    { 0xA780, 32, "Intel UHD Graphics 770 (Raptor Lake-S)" },
    { 0xA782, 24, "Intel UHD Graphics 730 (Raptor Lake-S)" },
    { 0xA783, 16, "Intel UHD Graphics 710 (Raptor Lake-S)" },
    { 0xA788, 32, "Intel UHD Graphics (Raptor Lake-S)" },
    { 0xA78B, 32, "Intel UHD Graphics (Raptor Lake-S)" },
    { 0xA7A0, 96, "Intel Iris Xe Graphics (Raptor Lake-P)" },
    { 0xA7A1, 96, "Intel Iris Xe Graphics (Raptor Lake-U)" },
    { 0xA7A8, 64, "Intel UHD Graphics (Raptor Lake-P)" },
    { 0xA7A9, 64, "Intel UHD Graphics (Raptor Lake-U)" },
    { 0xA7AA, 80, "Intel Iris Xe Graphics (Raptor Lake-P)" },
    { 0xA7AB, 96, "Intel Iris Xe Graphics (Raptor Lake-P)" },
    { 0xA7AC, 80, "Intel Iris Xe Graphics (Raptor Lake-P)" },
    { 0xA7AD, 64, "Intel UHD Graphics (Raptor Lake-U)" },
    /* Tiger Lake / Rocket Lake */
    { 0x9A40, 80, "Intel Iris Xe Graphics (Tiger Lake)" },
    { 0x9A49, 96, "Intel Iris Xe Graphics (Tiger Lake)" },
    { 0x9A59, 48, "Intel UHD Graphics (Tiger Lake)" },
    { 0x9A60, 32, "Intel UHD Graphics (Tiger Lake)" },
    { 0x9A68, 16, "Intel UHD Graphics (Tiger Lake)" },
    { 0x9A70, 32, "Intel UHD Graphics (Tiger Lake)" },
    { 0x9A78, 48, "Intel UHD Graphics (Tiger Lake)" },
    { 0x4C8A, 32, "Intel UHD Graphics 750 (Rocket Lake)" },
    { 0x4C8B, 24, "Intel UHD Graphics 730 (Rocket Lake)" },
    { 0x4C8C, 16, "Intel UHD Graphics (Rocket Lake)" },
    { 0x4C90, 32, "Intel UHD Graphics (Rocket Lake)" },
    { 0x4C9A, 32, "Intel UHD Graphics (Rocket Lake)" },
};

static const XeDevEntry *xe_lookup_device(u16 dev_id) {
    for (usize i = 0; i < sizeof(g_xe_devs) / sizeof(g_xe_devs[0]); i++) {
        if (g_xe_devs[i].dev_id == dev_id) return &g_xe_devs[i];
    }
    return NULL;
}

static bool xe_is_gen12_prefix(u16 dev_id) {
    u8 hi = (u8)(dev_id >> 8);
    return (hi == 0x46U || hi == 0xA7U || hi == 0x9AU || hi == 0x4CU);
}

/* --------------------------------------------------------------------------
 * Pure Helpers (shared with deterministic self-test)
 * -------------------------------------------------------------------------- */
static inline u64 xe_encode_ggtt_pte(u64 phys) {
    return (phys & XE_GGTT_PHYS_MASK) | XE_GGTT_PAGE_PRESENT;
}

static void xe_decode_mggc0(u16 mggc0, u32 *out_ggtt_table_mb, u32 *out_stolen_mb) {
    u32 ggms = (u32)((mggc0 >> 6) & 0x3U);
    u32 ggtt_mb = 0;
    if (ggms == 1U) ggtt_mb = 2U;
    else if (ggms == 2U) ggtt_mb = 4U;
    else if (ggms == 3U) ggtt_mb = 8U;

    u32 gms = (u32)((mggc0 >> 8) & 0xFFU);
    u32 stolen_mb = 0;
    if (gms >= 1U && gms <= 0x10U) stolen_mb = gms * 32U;
    else if (gms >= 0xF0U && gms <= 0xFEU) stolen_mb = (gms - 0xEFU) * 4U;

    if (out_ggtt_table_mb) *out_ggtt_table_mb = ggtt_mb;
    if (out_stolen_mb) *out_stolen_mb = stolen_mb;
}

static bool xe_plane_stride_linear(u32 stride_bytes, u32 *out_units) {
    if (stride_bytes == 0 || (stride_bytes & 63U) != 0) return false;
    u32 units = stride_bytes / 64U;
    if (units > XE_PLANE_STRIDE_MASK) return false;
    if (out_units) *out_units = units;
    return true;
}

static u32 xe_encode_cur_pos(i32 x, i32 y) {
    u32 reg = 0;
    if (x < 0) {
        u32 ax = (u32)(-x);
        if (ax > XE_CUR_POS_COORD_MASK) ax = XE_CUR_POS_COORD_MASK;
        reg |= XE_CUR_POS_X_SIGN | ax;
    } else {
        u32 ax = (u32)x;
        if (ax > XE_CUR_POS_COORD_MASK) ax = XE_CUR_POS_COORD_MASK;
        reg |= ax;
    }
    if (y < 0) {
        u32 ay = (u32)(-y);
        if (ay > XE_CUR_POS_COORD_MASK) ay = XE_CUR_POS_COORD_MASK;
        reg |= XE_CUR_POS_Y_SIGN | (ay << 16);
    } else {
        u32 ay = (u32)y;
        if (ay > XE_CUR_POS_COORD_MASK) ay = XE_CUR_POS_COORD_MASK;
        reg |= (ay << 16);
    }
    return reg;
}

static bool xe_calc_cursor_ddb(u32 plane_buf_cfg, u32 plane_wm0_reg,
                               u32 *out_new_plane_cfg, u32 *out_cur_cfg) {
    u32 p_start = plane_buf_cfg & 0xFFFU;
    u32 p_end = (plane_buf_cfg >> 16) & 0xFFFU;
    if (p_end <= p_start) return false;
    u32 total = p_end - p_start + 1U;
    if (total < 64U) return false;

    u32 wm0_blocks = (plane_wm0_reg & (1U << 31)) ? (plane_wm0_reg & 0x7FFU) : 0U;
    u32 new_p_end = p_end - XE_CUR_DDB_BLOCKS;
    if (new_p_end <= p_start) return false;
    u32 new_total = new_p_end - p_start + 1U;
    if (new_total <= wm0_blocks + 8U) return false;

    if (out_new_plane_cfg) *out_new_plane_cfg = (new_p_end << 16) | p_start;
    if (out_cur_cfg) *out_cur_cfg = (p_end << 16) | (new_p_end + 1U);
    return true;
}

static u32 xe_calc_backlight_duty(u32 freq, u32 pct, bool inverted) {
    if (pct < 5U) pct = 5U;
    if (pct > 100U) pct = 100U;
    u32 raw = (u32)(((u64)freq * (u64)pct + 50ULL) / 100ULL);
    if (raw > freq) raw = freq;
    return inverted ? (freq > raw ? freq - raw : 0U) : raw;
}

static u32 xe_calc_backlight_pct(u32 freq, u32 duty, bool inverted) {
    if (freq == 0) return 100U;
    if (duty > freq) duty = freq;
    u32 eff = inverted ? (freq - duty) : duty;
    u32 pct = (u32)(((u64)eff * 100ULL + (u64)(freq / 2U)) / (u64)freq);
    if (pct < 5U) pct = 5U;
    if (pct > 100U) pct = 100U;
    return pct;
}

static bool xe_calc_os_ggtt_base(u64 stolen_bytes, u64 surf0_end, u64 ggtt_va_bytes,
                                 u64 *out_base, u64 *out_limit) {
    u64 base = (surf0_end > stolen_bytes) ? surf0_end : stolen_bytes;
    base = ALIGN_UP(base + 16ULL * 1024ULL * 1024ULL, 16ULL * 1024ULL * 1024ULL);
    u64 limit = (ggtt_va_bytes < XE_GUC_GGTT_TOP) ? ggtt_va_bytes : XE_GUC_GGTT_TOP;
    if (base >= limit) return false;
    if (out_base) *out_base = base;
    if (out_limit) *out_limit = limit;
    return true;
}

static u32 xe_popcount32(u32 v) {
    u32 c = 0;
    while (v) {
        c += v & 1U;
        v >>= 1;
    }
    return c;
}

/* --------------------------------------------------------------------------
 * Driver Runtime State
 * -------------------------------------------------------------------------- */
typedef struct {
    Spinlock lock;
    OliveGpuInfo info;

    volatile u8  *mmio;
    volatile u64 *ggtt;
    usize ggtt_entries;
    usize ggtt_next_pte;
    usize ggtt_limit_pte;
    u32   ggtt_table_mb;

    u32   pipe;
    u32   vtotal;
    u32   pipesrc_w;
    u32   pipesrc_h;
    u32   orig_surf_reg;
    u32   surf0_ggtt;
    u32   surf1_ggtt;
    u64   bdsm_phys;

    /* Diagnostics snapshot for N150 live debug */
    u32   diag_pctl;
    u32   diag_pstr;
    u32   diag_surflive;
    u32   diag_pddb;
    u32   diag_cddb;
    const char *flip_diag;
    const char *cur_diag;

    /* Flip backbuffer pages (non-contiguous 4 KiB frames) */
    u64  *fb1_pages;
    usize fb1_page_count;

    /* Hardware cursor 64x64 ARGB pages (4 frames) */
    u32   cur_ggtt;
    u64   cur_pages[XE_CUR_PAGES];
    u32   cur_ctl_saved;
    bool  cur_enabled;
    i32   cur_x;
    i32   cur_y;

    /* Backlight PWM */
    u32   blc_base;
    u32   blc_freq;
    bool  blc_inverted;
    bool  display_blanked;
    u32   blc_saved_ctl;
    u32   blc_saved_duty;
    bool  cur_saved_enabled;

    /* Last observed hardware frame counter */
    u32   last_hw_frmcnt;
    bool  flip_in_progress;

    /* Display Ver 13 Universal Plane 2 overlay + Scaler 1 */
    usize ovl_ggtt_pte;
    u32   ovl_ggtt;
    u32   ovl_surf_id;
    u32   ovl_owner_pid;
    bool  ovl_active;
    bool  ovl_scaler_owned;
    u32   p1_color_ctl_saved;
    u32   ovl_color_ctl_base;
    bool  p1_is_rgbx;
    const char *ovl_diag;

    /* Pipe CSC hardware color / Night Light */
    u32   orig_csc_mode;
    u32   night_light_pct;
    u32   contrast_pct;
    bool  color_ready;

    /* PCI MSI interrupt-driven VBlank */
    bool  msi_armed;
    Thread *vblank_waiters;
} IntelXeState;

static IntelXeState g_xe = {
    .lock = SPINLOCK_INIT,
};

static inline u32 xe_r32(u32 reg) {
    return *(volatile u32 *)(g_xe.mmio + reg);
}

static inline void xe_w32(u32 reg, u32 val) {
    *(volatile u32 *)(g_xe.mmio + reg) = val;
}

static inline void xe_mfence(void) {
    __asm__ volatile("mfence" ::: "memory");
}

static inline void xe_sfence(void) {
    __asm__ volatile("sfence" ::: "memory");
}

void xe_clflush_range(void *va, usize len) {
    u8 *p = (u8 *)ALIGN_DOWN((u64)va, 64ULL);
    u8 *end = (u8 *)va + len;
    if (cpu_features()->has_clflushopt) {
        xe_sfence();
        for (; p < end; p += 64) {
            __asm__ volatile("clflushopt (%0)" :: "r"(p) : "memory");
        }
        xe_mfence();
    } else {
        xe_mfence();
        for (; p < end; p += 64) {
            __asm__ volatile("clflush (%0)" :: "r"(p) : "memory");
        }
        xe_mfence();
    }
}

static void xe_ggtt_flush(void) {
    if (!g_xe.mmio) return;
    xe_mfence();
    xe_w32(XE_REG_GFX_FLSH_CNTL_GEN6, 1U);
    (void)xe_r32(XE_REG_GFX_FLSH_CNTL_GEN6);
    xe_mfence();
}

bool xe_fw_gt_get(void) {
    if (!g_xe.mmio) return false;
    xe_w32(XE_REG_FORCEWAKE_GT_GEN9, (1U << 16) | 1U);
    for (int i = 0; i < 500; i++) {
        u32 ack = xe_r32(XE_REG_FORCEWAKE_ACK_GT_GEN9);
        if (ack != 0xFFFFFFFFU && (ack & 1U)) return true;
        timer_busy_wait_us(10);
    }
    return false;
}

void xe_fw_gt_put(void) {
    if (!g_xe.mmio) return;
    xe_w32(XE_REG_FORCEWAKE_GT_GEN9, (1U << 16));
    (void)xe_r32(XE_REG_FORCEWAKE_ACK_GT_GEN9);
}

u32 xe_mmio_r32(u32 reg) {
    return g_xe.mmio ? xe_r32(reg) : 0xFFFFFFFFU;
}

void xe_mmio_w32(u32 reg, u32 val) {
    if (g_xe.mmio) xe_w32(reg, val);
}

void xe_ggtt_map_pages(usize pte_idx, const u64 *pages, usize count) {
    if (!g_xe.ggtt || !pages || count == 0 || pte_idx + count > g_xe.ggtt_entries) return;
    for (usize i = 0; i < count; i++) {
        g_xe.ggtt[pte_idx + i] = xe_encode_ggtt_pte(pages[i]);
    }
    (void)g_xe.ggtt[pte_idx + count - 1];
    xe_ggtt_flush();
}

u64 xe_ggtt_read_pte(usize pte_idx) {
    if (!g_xe.ggtt || pte_idx >= g_xe.ggtt_entries) return 0;
    return g_xe.ggtt[pte_idx];
}

static bool xe_ggtt_alloc_init(u64 stolen_bytes, u64 surf0_end) {
    u64 ggtt_va_bytes = (u64)g_xe.ggtt_entries * (u64)PAGE_SIZE;
    u64 base = 0, limit = 0;
    if (!xe_calc_os_ggtt_base(stolen_bytes, surf0_end, ggtt_va_bytes, &base, &limit)) {
        return false;
    }
    g_xe.ggtt_next_pte = (usize)(base / PAGE_SIZE);
    g_xe.ggtt_limit_pte = (usize)(limit / PAGE_SIZE);
    return g_xe.ggtt_next_pte < g_xe.ggtt_limit_pte;
}

usize xe_ggtt_alloc(usize pages, usize align_pages) {
    if (!g_xe.ggtt || pages == 0 || g_xe.ggtt_next_pte >= g_xe.ggtt_limit_pte) return 0;
    if (align_pages == 0) align_pages = 1;
    usize pte = ALIGN_UP(g_xe.ggtt_next_pte, align_pages);
    if (pte + pages > g_xe.ggtt_limit_pte || pte + pages < pte) return 0;
    g_xe.ggtt_next_pte = pte + pages;
    return pte;
}

static void xe_update_vblank_counter(void) {
    if (!g_xe.mmio || !(g_xe.info.flags & OLIVE_GPU_FLAG_VBLANK)) return;
    u32 cur = xe_r32(XE_REG_PIPE_FRMCOUNT(g_xe.pipe));
    if (cur != 0xFFFFFFFFU) {
        u32 delta = cur - g_xe.last_hw_frmcnt;
        if (delta > 0 && delta < 100000U) {
            g_xe.info.vblank_count += delta;
        }
        g_xe.last_hw_frmcnt = cur;
    }
    u32 dsl = xe_r32(XE_REG_PIPEDSL(g_xe.pipe));
    if (dsl != 0xFFFFFFFFU) {
        g_xe.info.scanline = dsl & XE_PIPEDSL_LINE_MASK;
    }
}

static bool xe_wait_vblank_locked(u32 timeout_ms) {
    if (!g_xe.mmio || !(g_xe.info.flags & OLIVE_GPU_FLAG_VBLANK)) return false;
    u32 start_frm = xe_r32(XE_REG_PIPE_FRMCOUNT(g_xe.pipe));
    u32 start_dsl = xe_r32(XE_REG_PIPEDSL(g_xe.pipe)) & XE_PIPEDSL_LINE_MASK;
    u64 t0 = timer_now_ns();
    u64 limit_ns = (u64)timeout_ms * 1000000ULL;
    bool saw_dsl_wrap = false;
    u32 prev_dsl = start_dsl;

    for (;;) {
        u32 frm = xe_r32(XE_REG_PIPE_FRMCOUNT(g_xe.pipe));
        u32 dsl = xe_r32(XE_REG_PIPEDSL(g_xe.pipe)) & XE_PIPEDSL_LINE_MASK;
        if (frm != 0xFFFFFFFFU && frm != start_frm) {
            u32 delta = frm - g_xe.last_hw_frmcnt;
            if (delta > 0 && delta < 100000U) g_xe.info.vblank_count += delta;
            else g_xe.info.vblank_count++;
            g_xe.last_hw_frmcnt = frm;
            g_xe.info.scanline = dsl;
            return true;
        }
        if (dsl < prev_dsl && prev_dsl >= g_xe.info.height / 2U) {
            saw_dsl_wrap = true;
        }
        prev_dsl = dsl;
        if (saw_dsl_wrap) {
            g_xe.info.vblank_count++;
            g_xe.info.scanline = dsl;
            return true;
        }
        if (timer_now_ns() - t0 >= limit_ns) {
            g_xe.info.scanline = dsl;
            return false;
        }
        cpu_pause();
    }
}

static bool xe_wait_vblank_init(u32 timeout_ms) {
    u32 start_frm = xe_r32(XE_REG_PIPE_FRMCOUNT(g_xe.pipe));
    u32 start_dsl = xe_r32(XE_REG_PIPEDSL(g_xe.pipe)) & XE_PIPEDSL_LINE_MASK;
    u64 t0 = timer_now_ns();
    u64 limit_ns = (u64)timeout_ms * 1000000ULL;
    bool advanced = false;

    for (;;) {
        u32 frm = xe_r32(XE_REG_PIPE_FRMCOUNT(g_xe.pipe));
        u32 dsl = xe_r32(XE_REG_PIPEDSL(g_xe.pipe)) & XE_PIPEDSL_LINE_MASK;
        if (frm != 0xFFFFFFFFU && frm != start_frm) {
            g_xe.last_hw_frmcnt = frm;
            g_xe.info.scanline = dsl;
            advanced = true;
            break;
        }
        if (dsl != 0x1FFFU && dsl != start_dsl) {
            g_xe.info.scanline = dsl;
            advanced = true;
            break;
        }
        if (timer_now_ns() - t0 >= limit_ns) break;
        timer_busy_wait_us(100);
    }
    return advanced;
}

static void xe_probe_backlight(void) {
    static const u32 bases[2] = { XE_REG_BLC_PWM_CTL0, XE_REG_BLC_PWM_CTL1 };
    for (int i = 0; i < 2; i++) {
        u32 b = bases[i];
        u32 ctl = xe_r32(b + XE_BLC_OFF_CTL);
        u32 freq = xe_r32(b + XE_BLC_OFF_FREQ);
        u32 duty = xe_r32(b + XE_BLC_OFF_DUTY);
        if (ctl == 0xFFFFFFFFU || freq == 0xFFFFFFFFU || duty == 0xFFFFFFFFU) continue;
        if ((ctl & XE_BLC_PWM_ENABLE) != 0 && freq >= 16U && duty <= freq) {
            g_xe.blc_base = b;
            g_xe.blc_freq = freq;
            g_xe.blc_inverted = (ctl & XE_BLC_PWM_POLARITY) != 0;
            g_xe.info.brightness_pct = xe_calc_backlight_pct(freq, duty, g_xe.blc_inverted);
            g_xe.info.flags |= OLIVE_GPU_FLAG_BACKLIGHT;
            return;
        }
    }
}

static void xe_init_hw_flip(const OliveFramebuffer *fb) {
    g_xe.flip_diag = "novbl";
    if (!(g_xe.info.flags & OLIVE_GPU_FLAG_VBLANK) || !g_xe.ggtt) return;
    if (fb->width == 0 || fb->height == 0 || fb->pixels_per_scanline == 0) {
        g_xe.flip_diag = "nofb";
        return;
    }

    u32 plane_ctl = xe_r32(XE_REG_PLANE_CTL_1(g_xe.pipe));
    u32 hw_stride_raw = xe_r32(XE_REG_PLANE_STRIDE_1(g_xe.pipe));
    u32 surflive = xe_r32(XE_REG_PLANE_SURFLIVE_1(g_xe.pipe));
    g_xe.diag_pctl = plane_ctl;
    g_xe.diag_pstr = hw_stride_raw;
    g_xe.diag_surflive = surflive;

    if (plane_ctl == 0xFFFFFFFFU || !(plane_ctl & XE_PLANE_CTL_ENABLE)) {
        g_xe.flip_diag = "pdis";
        return;
    }
    /* Only fastboot-flip linear (untiled) GOP framebuffers */
    if ((plane_ctl & XE_PLANE_CTL_TILED_MASK) != 0) {
        g_xe.flip_diag = "tiled";
        return;
    }

    u32 stride_bytes = fb->pixels_per_scanline * 4U;
    u32 hw_stride_units = hw_stride_raw & XE_PLANE_STRIDE_MASK;
    u32 expect_units = 0;
    if (!xe_plane_stride_linear(stride_bytes, &expect_units) || hw_stride_units != expect_units) {
        g_xe.flip_diag = "strd";
        return;
    }

    u64 fb_bytes_64 = ALIGN_UP((u64)fb->height * (u64)stride_bytes, PAGE_SIZE);
    if (fb_bytes_64 == 0 || fb_bytes_64 > XE_MAX_FLIP_BYTES) {
        g_xe.flip_diag = "size";
        return;
    }
    usize fb_bytes = (usize)fb_bytes_64;
    usize fb_pages = fb_bytes / PAGE_SIZE;

    u32 surf0_ggtt = surflive & XE_PLANE_SURF_ADDR_MASK;
    if (g_xe.info.gmadr_phys == 0 || fb->phys_base < g_xe.info.gmadr_phys) {
        g_xe.flip_diag = "gmadr";
        return;
    }
    u64 fb_gmadr_off = fb->phys_base - g_xe.info.gmadr_phys;
    if (fb_gmadr_off >= (1ULL << 32) || (u32)fb_gmadr_off != surf0_ggtt) {
        g_xe.flip_diag = "surf";
        return;
    }

    g_xe.orig_surf_reg = xe_r32(XE_REG_PLANE_SURF_1(g_xe.pipe));
    g_xe.surf0_ggtt = surf0_ggtt;

    if (g_xe.ggtt_next_pte == 0) {
        u64 stolen_bytes = (u64)g_xe.info.stolen_mb * 1024ULL * 1024ULL;
        (void)xe_ggtt_alloc_init(stolen_bytes, (u64)surf0_ggtt + fb_bytes_64);
    }
    usize free_pte = xe_ggtt_alloc(fb_pages, 256);
    if (free_pte == 0) {
        g_xe.flip_diag = "ggtt";
        return;
    }

    u64 *pages = (u64 *)kzalloc(fb_pages * sizeof(u64));
    if (!pages) {
        g_xe.flip_diag = "nomem";
        return;
    }

    const u8 *front_src = (fb->virt_base != 0) ? (const u8 *)fb->virt_base : NULL;
    for (usize i = 0; i < fb_pages; i++) {
        u64 pa = pmm_alloc_zero();
        if (pa == 0) {
            for (usize j = 0; j < i; j++) pmm_free_frame(pages[j]);
            kfree(pages);
            g_xe.flip_diag = "nomem";
            return;
        }
        void *kva = phys_to_virt(pa);
        if (front_src && (i * PAGE_SIZE) < fb->size_bytes) {
            usize copy = fb->size_bytes - i * PAGE_SIZE;
            if (copy > PAGE_SIZE) copy = PAGE_SIZE;
            memcpy(kva, front_src + i * PAGE_SIZE, copy);
        }
        xe_clflush_range(kva, PAGE_SIZE);
        pages[i] = pa;
    }

    for (usize i = 0; i < fb_pages; i++) {
        g_xe.ggtt[free_pte + i] = xe_encode_ggtt_pte(pages[i]);
    }
    (void)g_xe.ggtt[free_pte + fb_pages - 1];
    xe_ggtt_flush();

    g_xe.fb1_pages = pages;
    g_xe.fb1_page_count = fb_pages;
    g_xe.surf1_ggtt = (u32)(free_pte * PAGE_SIZE);
    g_xe.info.active_buf = 0;
    g_xe.info.flags |= OLIVE_GPU_FLAG_HW_FLIP;
    g_xe.flip_diag = "ok";
}

static void xe_init_hw_cursor(void) {
    g_xe.cur_diag = "novbl";
    if (!(g_xe.info.flags & OLIVE_GPU_FLAG_VBLANK) || !g_xe.ggtt) return;

    u32 cur_cfg = xe_r32(XE_REG_CUR_BUF_CFG(g_xe.pipe));
    u32 p_cfg = xe_r32(XE_REG_PLANE_BUF_CFG_1(g_xe.pipe));
    g_xe.diag_cddb = cur_cfg;
    g_xe.diag_pddb = p_cfg;
    if (cur_cfg == 0xFFFFFFFFU) {
        g_xe.cur_diag = "inv";
        return;
    }

    u32 c_start = cur_cfg & 0xFFFU;
    u32 c_end = (cur_cfg >> 16) & 0xFFFU;
    bool cur_has_ddb = (c_end > c_start) && ((c_end - c_start + 1U) >= 8U);

    if (!cur_has_ddb) {
        u32 max_wm_blocks = 0;
        for (u32 lvl = 0; lvl <= 7U; lvl++) {
            u32 wm = xe_r32(XE_REG_PLANE_WM_1(g_xe.pipe, lvl));
            if (wm != 0xFFFFFFFFU && (wm & (1U << 31))) {
                u32 b = wm & 0x7FFU;
                if (b > max_wm_blocks) max_wm_blocks = b;
            }
        }
        u32 fake_wm = (max_wm_blocks > 0) ? ((1U << 31) | max_wm_blocks) : 0U;
        u32 new_p_cfg = 0, new_c_cfg = 0;
        if (!xe_calc_cursor_ddb(p_cfg, fake_wm, &new_p_cfg, &new_c_cfg)) {
            g_xe.cur_diag = "ddb";
            return;
        }

        /* Shrink primary plane DDB first, arm SURF, wait 1 VBlank barrier */
        xe_w32(XE_REG_PLANE_BUF_CFG_1(g_xe.pipe), new_p_cfg);
        u32 surf_cur = xe_r32(XE_REG_PLANE_SURF_1(g_xe.pipe));
        xe_w32(XE_REG_PLANE_SURF_1(g_xe.pipe), surf_cur);
        (void)xe_wait_vblank_locked(25);

        /* Assign carved 16 blocks to cursor plane & program minimal level-0 WM */
        xe_w32(XE_REG_CUR_BUF_CFG(g_xe.pipe), new_c_cfg);
        xe_w32(XE_REG_CUR_WM(g_xe.pipe, 0), (1U << 31) | (2U << 14) | 4U);
        for (u32 lvl = 1; lvl <= 7; lvl++) {
            xe_w32(XE_REG_CUR_WM(g_xe.pipe, lvl), 0);
        }
        xe_w32(XE_REG_CUR_WM_TRANS(g_xe.pipe), 0);
        g_xe.diag_pddb = new_p_cfg;
        g_xe.diag_cddb = new_c_cfg;
    }

    if (g_xe.ggtt_next_pte == 0) {
        u64 stolen_bytes = (u64)g_xe.info.stolen_mb * 1024ULL * 1024ULL;
        u64 surf0_end = (u64)g_xe.surf0_ggtt + (u64)g_xe.info.height * (u64)g_xe.info.stride_pixels * 4ULL;
        (void)xe_ggtt_alloc_init(stolen_bytes, surf0_end);
    }
    usize cur_pte = xe_ggtt_alloc(XE_CUR_PAGES, 16);
    if (cur_pte == 0) {
        g_xe.cur_diag = "ggtt";
        return;
    }

    for (u32 i = 0; i < XE_CUR_PAGES; i++) {
        u64 pa = pmm_alloc_zero();
        if (pa == 0) {
            for (u32 j = 0; j < i; j++) {
                pmm_free_frame(g_xe.cur_pages[j]);
                g_xe.cur_pages[j] = 0;
            }
            g_xe.cur_diag = "nomem";
            return;
        }
        xe_clflush_range(phys_to_virt(pa), PAGE_SIZE);
        g_xe.cur_pages[i] = pa;
        g_xe.ggtt[cur_pte + i] = xe_encode_ggtt_pte(pa);
    }
    (void)g_xe.ggtt[cur_pte + XE_CUR_PAGES - 1];
    xe_ggtt_flush();

    g_xe.cur_ggtt = (u32)(cur_pte * PAGE_SIZE);
    u32 old_ctl = xe_r32(XE_REG_CUR_CTL(g_xe.pipe));
    g_xe.cur_ctl_saved = (old_ctl != 0xFFFFFFFFU) ? (old_ctl & (XE_CUR_GAMMA_ENABLE | XE_CUR_PIPE_CSC_ENABLE)) : 0U;
    xe_w32(XE_REG_CUR_CTL(g_xe.pipe), 0);
    g_xe.cur_enabled = false;
    g_xe.info.flags |= OLIVE_GPU_FLAG_HW_CURSOR;
    g_xe.cur_diag = "ok";
}

static bool xe_calc_overlay_ddb(u32 p1_cfg, u32 max_wm_blocks, u32 *out_p1_cfg, u32 *out_p2_cfg) {
    u32 p_start = p1_cfg & 0xFFFU;
    u32 p_end = (p1_cfg >> 16) & 0xFFFU;
    if (p_end <= p_start) return false;
    u32 p_total = p_end - p_start + 1U;
    u32 min_p1 = (max_wm_blocks + 64U > 256U) ? (max_wm_blocks + 64U) : 256U;
    if (p_total < min_p1 + XE_OVL_DDB_BLOCKS) return false;
    u32 new_p_end = p_end - XE_OVL_DDB_BLOCKS;
    *out_p1_cfg = (new_p_end << 16) | p_start;
    *out_p2_cfg = (p_end << 16) | (new_p_end + 1U);
    return true;
}

/* Display Ver 10-13 PLANE_COLOR_CTL alpha & pipe-CSC encoder. */
static u32 xe_encode_plane2_color_ctl(u32 p1_saved, bool opaque, bool pipe_csc) {
    u32 cctl = p1_saved & ~XE_PLANE_COLOR_ALPHA_MASK;
    cctl |= opaque ? XE_PLANE_COLOR_ALPHA_DISABLE : XE_PLANE_COLOR_ALPHA_SW_PREMULTIPLY;
    if (pipe_csc) cctl |= XE_PLANE_COLOR_PIPE_CSC_ENABLE;
    return cctl;
}

/* Pure integer Q16 (65536 == 1.0) -> Intel Pipe CSC 16-bit sign-exp-mantissa format. */
static u16 xe_encode_csc_coeff(i32 q16) {
    u16 sign = 0U;
    u64 abs_q = 0U;
    if (q16 < 0) {
        sign = 0x8000U;
        abs_q = (u64)(-(i64)q16);
    } else {
        abs_q = (u64)q16;
    }
    if (abs_q == 0ULL) return 0x0000U;

    u16 exp = 0U;
    u64 scale = 512ULL;
    if (abs_q < 8192ULL) {
        exp = 3U; scale = 4096ULL;
    } else if (abs_q < 16384ULL) {
        exp = 2U; scale = 2048ULL;
    } else if (abs_q < 32768ULL) {
        exp = 1U; scale = 1024ULL;
    } else if (abs_q < 65536ULL) {
        exp = 0U; scale = 512ULL;
    } else if (abs_q < 131072ULL) {
        exp = 7U; scale = 256ULL;
    } else {
        exp = 6U; scale = 128ULL;
    }

    u64 mant = (abs_q * scale + 32768ULL) / 65536ULL;
    u32 raw = (u32)(mant << 3);
    if (raw > 0xFF8U) raw = 0xFF8U;
    return (u16)(sign | (u16)(exp << 12) | (u16)(raw & 0xFF8U));
}

static void xe_irq_handler(InterruptFrame *frame) {
    (void)frame;
    if (!g_xe.mmio) {
        apic_eoi();
        return;
    }
    u32 mstr = xe_r32(XE_REG_GFX_MSTR_IRQ);
    if (mstr != 0xFFFFFFFFU && (mstr & XE_GEN11_DISPLAY_IRQ)) {
        u32 pipe = g_xe.pipe;
        u32 iir = xe_r32(XE_REG_DE_PIPE_IIR(pipe));
        if (iir != 0xFFFFFFFFU && (iir & XE_GEN8_PIPE_VBLANK)) {
            xe_w32(XE_REG_DE_PIPE_IIR(pipe), iir);
            u64 flags = spin_lock_irqsave(&g_xe.lock);
            g_xe.info.irq_vblank_count++;
            g_xe.info.flags |= OLIVE_GPU_FLAG_VBLANK_IRQ;
            xe_update_vblank_counter();
            Thread *w = g_xe.vblank_waiters;
            g_xe.vblank_waiters = NULL;
            spin_unlock_irqrestore(&g_xe.lock, flags);
            while (w) {
                Thread *next = w->wait_next;
                w->wait_next = NULL;
                sched_wake(w);
                w = next;
            }
        }
    }
    apic_eoi();
}

static void xe_init_hw_overlay(void) {
    g_xe.ovl_diag = "novbl";
    if (!(g_xe.info.flags & OLIVE_GPU_FLAG_VBLANK) || !g_xe.ggtt) return;

    u32 p1_ctl = xe_r32(XE_REG_PLANE_CTL_1(g_xe.pipe));
    if (p1_ctl == 0xFFFFFFFFU || !(p1_ctl & XE_PLANE_CTL_ENABLE)) {
        g_xe.ovl_diag = "p1dis";
        return;
    }
    g_xe.p1_is_rgbx = (p1_ctl & XE_PLANE_CTL_ORDER_RGBX) != 0U;
    u32 p1_cctl = xe_r32(XE_REG_PLANE_COLOR_CTL_1(g_xe.pipe));
    g_xe.p1_color_ctl_saved = (p1_cctl != 0xFFFFFFFFU) ? p1_cctl : 0U;

    u32 p1_cfg = xe_r32(XE_REG_PLANE_BUF_CFG_1(g_xe.pipe));
    if (p1_cfg == 0xFFFFFFFFU) {
        g_xe.ovl_diag = "inv";
        return;
    }
    u32 max_wm = 0;
    for (u32 lvl = 0; lvl <= 7U; lvl++) {
        u32 wm = xe_r32(XE_REG_PLANE_WM_1(g_xe.pipe, lvl));
        if (wm != 0xFFFFFFFFU && (wm & (1U << 31))) {
            u32 b = wm & 0x7FFU;
            if (b > max_wm) max_wm = b;
        }
    }
    u32 new_p1 = 0, new_p2 = 0;
    if (!xe_calc_overlay_ddb(p1_cfg, max_wm, &new_p1, &new_p2)) {
        g_xe.ovl_diag = "ddb";
        return;
    }

    if (g_xe.ggtt_next_pte == 0) {
        u64 stolen_bytes = (u64)g_xe.info.stolen_mb * 1024ULL * 1024ULL;
        u64 surf0_end = (u64)g_xe.surf0_ggtt + (u64)g_xe.info.height * (u64)g_xe.info.stride_pixels * 4ULL;
        (void)xe_ggtt_alloc_init(stolen_bytes, surf0_end);
    }
    usize ovl_pte = xe_ggtt_alloc(XE_OVL_GGTT_PAGES, 256);
    if (ovl_pte == 0) {
        g_xe.ovl_diag = "ggtt";
        return;
    }

    /* Shrink Plane 1 DDB first, arm SURF, wait 1 VBlank barrier */
    xe_w32(XE_REG_PLANE_BUF_CFG_1(g_xe.pipe), new_p1);
    u32 surf_cur = xe_r32(XE_REG_PLANE_SURF_1(g_xe.pipe));
    xe_w32(XE_REG_PLANE_SURF_1(g_xe.pipe), surf_cur);
    (void)xe_wait_vblank_locked(25);

    /* Configure Plane 2 DDB & minimal level-0 watermark, keep disabled initially */
    xe_w32(XE_REG_PLANE_BUF_CFG_2(g_xe.pipe), new_p2);
    xe_w32(XE_REG_PLANE_WM_2(g_xe.pipe, 0), (1U << 31) | (2U << 14) | 32U);
    for (u32 lvl = 1; lvl <= 7U; lvl++) {
        xe_w32(XE_REG_PLANE_WM_2(g_xe.pipe, lvl), 0U);
    }
    xe_w32(XE_REG_PLANE_WM_TRANS_2(g_xe.pipe), 0U);
    xe_w32(XE_REG_PLANE_CTL_2(g_xe.pipe), 0U);
    xe_w32(XE_REG_PLANE_SURF_2(g_xe.pipe), 0U);

    g_xe.ovl_ggtt_pte = ovl_pte;
    g_xe.ovl_ggtt = (u32)(ovl_pte * PAGE_SIZE);
    g_xe.info.flags |= OLIVE_GPU_FLAG_HW_PLANE2;
    g_xe.ovl_diag = "ok";
}

static void xe_init_hw_color(void) {
    if (!g_xe.mmio || g_xe.info.active_pipe >= 4U) return;
    u32 mode = xe_r32(XE_REG_PIPE_CSC_MODE(g_xe.pipe));
    if (mode == 0xFFFFFFFFU) return;
    g_xe.orig_csc_mode = mode;
    g_xe.night_light_pct = 0U;
    g_xe.contrast_pct = 100U;
    g_xe.color_ready = true;
    g_xe.info.flags |= OLIVE_GPU_FLAG_HW_COLOR;
}

static void xe_init_vblank_irq(const PciDevice *xe_dev) {
    if (!xe_dev || !xe_dev->has_msi || !(g_xe.info.flags & OLIVE_GPU_FLAG_VBLANK) || !g_xe.mmio) {
        return;
    }
    idt_register_handler(IRQ_VEC_GPU, xe_irq_handler);
    if (!pci_enable_msi(xe_dev, IRQ_VEC_GPU, smp_bsp_apic_id())) {
        return;
    }
    u32 pipe = g_xe.pipe;
    xe_w32(XE_REG_DE_PIPE_IIR(pipe), 0xFFFFFFFFU);
    xe_w32(XE_REG_DE_PIPE_IMR(pipe), ~XE_GEN8_PIPE_VBLANK);
    xe_w32(XE_REG_DE_PIPE_IER(pipe), XE_GEN8_PIPE_VBLANK);
    xe_w32(XE_REG_DISPLAY_INT_CTL, XE_GEN11_DISPLAY_IRQ_ENABLE);
    xe_w32(XE_REG_GFX_MSTR_IRQ, XE_GEN11_MASTER_IRQ);
    (void)xe_r32(XE_REG_GFX_MSTR_IRQ);
    g_xe.msi_armed = true;
}

/* --------------------------------------------------------------------------
 * Public API
 * -------------------------------------------------------------------------- */
void intel_xe_init(const OliveFramebuffer *fb) {
    memset(&g_xe, 0, sizeof(g_xe));
    spin_init(&g_xe.lock);
    g_xe.info.active_pipe = 0xFFU;
    g_xe.info.refresh_hz = 60U;

    if (fb) {
        g_xe.info.width = fb->width;
        g_xe.info.height = fb->height;
        g_xe.info.stride_pixels = fb->pixels_per_scanline;
    }

    /* Search PCI devices for Intel Gen12 display controller; never toggle PCI CMD */
    const PciDevice *xe_dev = NULL;
    const PciDevice *any_gpu = NULL;
    u32 count = pci_device_count();
    for (u32 i = 0; i < count; i++) {
        const PciDevice *d = pci_device(i);
        if (!d || d->class_code != 0x03U) continue;
        if (!any_gpu) any_gpu = d;
        if (d->vendor_id == XE_PCI_VENDOR_INTEL &&
            (xe_lookup_device(d->device_id) != NULL || xe_is_gen12_prefix(d->device_id))) {
            xe_dev = d;
            break;
        }
    }

    if (!xe_dev) {
        strncpy(g_xe.info.name, "UEFI GOP Framebuffer", sizeof(g_xe.info.name) - 1);
        strncpy(g_xe.info.driver, "uefi-gop", sizeof(g_xe.info.driver) - 1);
        if (any_gpu) {
            g_xe.info.vendor_id = any_gpu->vendor_id;
            g_xe.info.device_id = any_gpu->device_id;
            g_xe.info.pci_bus = any_gpu->bus;
            g_xe.info.pci_dev = any_gpu->dev;
            g_xe.info.pci_func = any_gpu->func;
        }
        kprintf("[GPU]  No Intel Xe GPU found (using UEFI GOP %ux%u)\n",
                g_xe.info.width, g_xe.info.height);
        return;
    }

    const XeDevEntry *entry = xe_lookup_device(xe_dev->device_id);
    strncpy(g_xe.info.name, entry ? entry->name : "Intel Gen12 Xe-LP Graphics",
            sizeof(g_xe.info.name) - 1);
    strncpy(g_xe.info.driver, "intel-xe", sizeof(g_xe.info.driver) - 1);
    g_xe.info.vendor_id = xe_dev->vendor_id;
    g_xe.info.device_id = xe_dev->device_id;
    g_xe.info.pci_bus = xe_dev->bus;
    g_xe.info.pci_dev = xe_dev->dev;
    g_xe.info.pci_func = xe_dev->func;
    g_xe.info.eu_count = entry ? entry->eu_count : 0U;
    g_xe.info.gttmmadr_phys = xe_dev->bar[0];
    g_xe.info.gmadr_phys = xe_dev->bar[2];
    g_xe.info.flags |= OLIVE_GPU_FLAG_INTEL_XE;

    if (xe_dev->bar[0] == 0 || xe_dev->bar[2] == 0) {
        kprintf("[GPU]  Intel Xe %04x:%04x missing BAR0/BAR2 (falling back to GOP)\n",
                xe_dev->vendor_id, xe_dev->device_id);
        return;
    }

    u16 mggc0 = pci_cfg_read16(xe_dev->bus, xe_dev->dev, xe_dev->func, XE_PCI_CFG_MGGC0);
    u32 bdsm_lo = pci_cfg_read32(xe_dev->bus, xe_dev->dev, xe_dev->func, XE_PCI_CFG_GEN11_BDSM_LO);
    u32 bdsm_hi = pci_cfg_read32(xe_dev->bus, xe_dev->dev, xe_dev->func, XE_PCI_CFG_GEN11_BDSM_HI);
    g_xe.bdsm_phys = (((u64)bdsm_hi << 32) | (u64)bdsm_lo) & ~0xFFFFFULL;

    u32 ggtt_tbl_mb = 0, stolen_mb = 0;
    xe_decode_mggc0(mggc0, &ggtt_tbl_mb, &stolen_mb);
    if (ggtt_tbl_mb < 2U) ggtt_tbl_mb = 4U;
    if (ggtt_tbl_mb > 8U) ggtt_tbl_mb = 8U;
    g_xe.ggtt_table_mb = ggtt_tbl_mb;
    g_xe.info.ggtt_mb = ggtt_tbl_mb * 512U; /* 8 bytes per PTE -> 1 MiB table covers 512 MiB VA */
    g_xe.info.stolen_mb = stolen_mb;

    g_xe.mmio = (volatile u8 *)vmm_map_mmio(xe_dev->bar[0], XE_MMIO_SIZE);
    g_xe.ggtt = (volatile u64 *)vmm_map_mmio(xe_dev->bar[0] + XE_GGTT_BAR0_OFF,
                                             (usize)ggtt_tbl_mb * 1024U * 1024U);
    g_xe.ggtt_entries = ((usize)ggtt_tbl_mb * 1024U * 1024U) / sizeof(u64);

    /* Probe GT fuses and frequencies under bounded forcewake */
    if (xe_fw_gt_get()) {
        g_xe.info.flags |= OLIVE_GPU_FLAG_FORCEWAKE;
        u32 fuse3 = xe_r32(XE_REG_MIRROR_FUSE3);
        u32 eu_dis = xe_r32(XE_REG_EU_DISABLE0);
        if (fuse3 != 0 && fuse3 != 0xFFFFFFFFU && eu_dis != 0xFFFFFFFFU) {
            u32 active_eu_per_dss = 16U - xe_popcount32(eu_dis & 0xFFFFU);
            u32 dss_en = xe_popcount32((~fuse3) & 0xFFU);
            if (dss_en > 0 && active_eu_per_dss > 0) {
                u32 probed_eu = active_eu_per_dss * dss_en;
                if (probed_eu >= 8U && probed_eu <= 128U && g_xe.info.eu_count == 0) {
                    g_xe.info.eu_count = probed_eu;
                }
            }
        }
        u32 rpstat = xe_r32(XE_REG_RPSTAT1);
        if (rpstat != 0xFFFFFFFFU) {
            u32 cagf = (rpstat >> 11) & 0x1FFU;
            u32 cur_mhz = (cagf * 50U) / 3U;
            if (cur_mhz >= 50U && cur_mhz <= 3000U) g_xe.info.gt_mhz_cur = cur_mhz;
        }
        u32 rpcap = xe_r32(XE_REG_RP_STATE_CAP);
        if (rpcap != 0xFFFFFFFFU) {
            u32 rp0 = rpcap & 0xFFU;
            u32 max_mhz = rp0 * 50U;
            if (max_mhz > 3000U) max_mhz = (rp0 * 50U) / 3U;
            if (max_mhz >= 100U && max_mhz <= 3000U) g_xe.info.gt_mhz_max = max_mhz;
        }
        xe_fw_gt_put();
    }

    /* Detect active UEFI GOP display pipe without disturbing transcoder/DDI/PLL */
    u32 best_pipe = 0xFFU;
    for (u32 p = 0; p < 4U; p++) {
        u32 tconf = xe_r32(XE_REG_TRANSCONF(p));
        u32 pctl = xe_r32(XE_REG_PLANE_CTL_1(p));
        if (tconf == 0xFFFFFFFFU || pctl == 0xFFFFFFFFU) continue;
        if (!(tconf & XE_TRANSCONF_ENABLE) || !(tconf & XE_TRANSCONF_STATE_ENABLE)) continue;
        if (!(pctl & XE_PLANE_CTL_ENABLE)) continue;

        u32 psize = xe_r32(XE_REG_PLANE_SIZE_1(p));
        u32 pw = (psize & 0x1FFFU) + 1U;
        u32 ph = ((psize >> 16) & 0x1FFFU) + 1U;
        if (fb && pw == fb->width && ph == fb->height) {
            best_pipe = p;
            break;
        }
        if (best_pipe == 0xFFU) best_pipe = p;
    }

    if (best_pipe < 4U) {
        g_xe.pipe = best_pipe;
        g_xe.info.active_pipe = (u8)best_pipe;
        u32 vtot = xe_r32(XE_REG_TRANS_VTOTAL(best_pipe));
        if (vtot != 0xFFFFFFFFU) {
            g_xe.vtotal = ((vtot >> 16) & 0x1FFFU) + 1U;
        }
        u32 psrc = xe_r32(XE_REG_PIPESRC(best_pipe));
        if (psrc != 0xFFFFFFFFU && psrc != 0) {
            u32 sw = ((psrc >> 16) & 0x1FFFU) + 1U;
            u32 sh = (psrc & 0x1FFFU) + 1U;
            if (sw >= 320U && sh >= 200U && sw <= 7680U && sh <= 4320U) {
                g_xe.pipesrc_w = sw;
                g_xe.pipesrc_h = sh;
            }
        }
        if (g_xe.pipesrc_w == 0 && fb) {
            g_xe.pipesrc_w = fb->width;
            g_xe.pipesrc_h = fb->height;
        }
        if (xe_wait_vblank_init(25)) {
            g_xe.info.flags |= OLIVE_GPU_FLAG_VBLANK;
        }
        if (fb) {
            xe_init_hw_flip(fb);
        }
        xe_init_hw_cursor();
        xe_init_hw_overlay();
        xe_init_hw_color();
        xe_bcs_init(fb, g_xe.surf0_ggtt, g_xe.fb1_pages, g_xe.fb1_page_count);
        if (xe_bcs_ready()) {
            g_xe.info.flags |= OLIVE_GPU_FLAG_HW_BLIT;
        }
        xe_rcs_init();
        if (xe_rcs_ready()) {
            g_xe.info.flags |= OLIVE_GPU_FLAG_HW_RCS;
        }
        xe_init_vblank_irq(xe_dev);
    }

    xe_probe_backlight();

    kprintf("[GPU]  %s (%04x:%04x) Pipe=%c %ux%u GGTT=%uMiB Stolen=%uMiB EU=%u FLIP=%u CUR=%u VBL=%u BLC=%u%%\n",
            g_xe.info.name,
            g_xe.info.vendor_id, g_xe.info.device_id,
            g_xe.info.active_pipe < 4U ? (char)('A' + g_xe.info.active_pipe) : '-',
            g_xe.info.width, g_xe.info.height,
            g_xe.info.ggtt_mb, g_xe.info.stolen_mb, g_xe.info.eu_count,
            (g_xe.info.flags & OLIVE_GPU_FLAG_HW_FLIP) ? 1U : 0U,
            (g_xe.info.flags & OLIVE_GPU_FLAG_HW_CURSOR) ? 1U : 0U,
            (g_xe.info.flags & OLIVE_GPU_FLAG_VBLANK) ? 1U : 0U,
            g_xe.info.brightness_pct);
}

bool intel_xe_selftest(void) {
    /* 1. PCI ID table lookup (Twin Lake N150 & Alder Lake-N) */
    const XeDevEntry *n150 = xe_lookup_device(0x46D4);
    if (!n150 || n150->eu_count != 24U) return false;
    const XeDevEntry *n100 = xe_lookup_device(0x46D1);
    if (!n100 || n100->eu_count != 24U) return false;
    if (xe_lookup_device(0x1111) != NULL) return false;
    if (!xe_is_gen12_prefix(0x46D4) || !xe_is_gen12_prefix(0xA7A0) || xe_is_gen12_prefix(0x1234)) {
        return false;
    }

    /* 2. GGTT PTE encoder */
    u64 pte = xe_encode_ggtt_pte(0x0000000123456000ULL | 0xFFFULL);
    if (pte != (0x0000000123456000ULL | XE_GGTT_PAGE_PRESENT)) return false;

    /* 3. MGGC0 decode (GGMS=3 -> 8 MiB table, GMS=2 -> 64 MiB stolen) */
    u32 ggtt_mb = 0, stolen_mb = 0;
    xe_decode_mggc0((u16)((2U << 8) | (3U << 6)), &ggtt_mb, &stolen_mb);
    if (ggtt_mb != 8U || stolen_mb != 64U) return false;
    xe_decode_mggc0((u16)((0xF1U << 8) | (1U << 6)), &ggtt_mb, &stolen_mb);
    if (ggtt_mb != 2U || stolen_mb != 8U) return false;

    /* 4. Linear PLANE_STRIDE alignment (64-byte chunks, Display Ver 13 12-bit mask) */
    u32 su = 0;
    if (!xe_plane_stride_linear(1920U * 4U, &su) || su != 120U) return false;
    if (!xe_plane_stride_linear(3840U * 4U, &su) || su != 240U) return false;
    if (xe_plane_stride_linear(1920U * 4U + 4U, &su)) return false;
    if (xe_plane_stride_linear(0, &su)) return false;

    /* 4b. OS-owned GGTT base calculation (capped below GuC WOPCM top 0xFEE00000) */
    u64 gbase = 0, glim = 0;
    if (!xe_calc_os_ggtt_base(64ULL * 1024ULL * 1024ULL, 16ULL * 1024ULL * 1024ULL,
                              4096ULL * 1024ULL * 1024ULL, &gbase, &glim)) {
        return false;
    }
    if (gbase != 80ULL * 1024ULL * 1024ULL || glim != XE_GUC_GGTT_TOP) return false;

    /* 5. CUR_POS sign-magnitude encoding */
    if (xe_encode_cur_pos(100, 200) != ((200U << 16) | 100U)) return false;
    if (xe_encode_cur_pos(-12, -7) != (XE_CUR_POS_Y_SIGN | (7U << 16) | XE_CUR_POS_X_SIGN | 12U)) {
        return false;
    }

    /* 6. Safe cursor DDB carve */
    u32 np = 0, nc = 0;
    if (!xe_calc_cursor_ddb((511U << 16) | 0U, (1U << 31) | 40U, &np, &nc)) return false;
    if (np != (495U << 16) || nc != ((511U << 16) | 496U)) return false;
    if (xe_calc_cursor_ddb((31U << 16) | 0U, 0, &np, &nc)) return false; /* too small */

    /* 7. Backlight PWM duty math + safe [5%, 100%] clamp */
    if (xe_calc_backlight_duty(1000U, 0U, false) != 50U) return false;
    if (xe_calc_backlight_duty(1000U, 150U, false) != 1000U) return false;
    if (xe_calc_backlight_duty(1000U, 75U, false) != 750U) return false;
    if (xe_calc_backlight_duty(1000U, 75U, true) != 250U) return false;
    if (xe_calc_backlight_pct(1000U, 250U, true) != 75U) return false;
    if (xe_calc_backlight_pct(1000U, 600U, false) != 60U) return false;

    /* 8. Gen12 BCS0 Execlist command/LRC encoders */
    if (!xe_bcs_selftest()) return false;

    /* 9. Display Ver 13 Universal Plane 2 DDB carve */
    u32 ov1 = 0, ov2 = 0;
    if (!xe_calc_overlay_ddb((511U << 16) | 0U, 40U, &ov1, &ov2)) return false;
    if (ov1 != (383U << 16) || ov2 != ((511U << 16) | 384U)) return false;
    if (xe_calc_overlay_ddb((300U << 16) | 0U, 200U, &ov1, &ov2)) return false;

    /* 10. Display Ver 13 Pipe CSC fixed-point coefficient encoding */
    if (xe_encode_csc_coeff(0) != 0x0000U) return false;
    if (xe_encode_csc_coeff(32768) != 0x0800U) return false;   /* 0.5 */
    if (xe_encode_csc_coeff(56283) != 0x0DC0U) return false;   /* 219/255 */
    if (xe_encode_csc_coeff(65536) != 0x7800U) return false;   /* 1.0 */
    if (xe_encode_csc_coeff(-65536) != 0xF800U) return false;  /* -1.0 */

    /* 10b. Display Ver 13 PLANE_COLOR_CTL alpha mode & CSC encoding */
    u32 cc_premul = xe_encode_plane2_color_ctl(0x00000030U, false, false);
    if ((cc_premul & XE_PLANE_COLOR_ALPHA_MASK) != (2U << 4)) return false;
    if ((cc_premul & XE_PLANE_COLOR_PIPE_CSC_ENABLE) != 0U) return false;
    u32 cc_opaque = xe_encode_plane2_color_ctl(0x00000030U, true, false);
    if ((cc_opaque & XE_PLANE_COLOR_ALPHA_MASK) != 0U) return false;
    u32 cc_csc = xe_encode_plane2_color_ctl(0x00000000U, false, true);
    if ((cc_csc & XE_PLANE_COLOR_ALPHA_MASK) != (2U << 4)) return false;
    if ((cc_csc & XE_PLANE_COLOR_PIPE_CSC_ENABLE) == 0U) return false;

    /* 11. Gen12 RCS0 Execlist & GPGPU_WALKER encoders */
    if (!xe_rcs_selftest()) return false;

    return true;
}

void intel_xe_get_info(OliveGpuInfo *out) {
    if (!out) return;
    u64 flags = spin_lock_irqsave(&g_xe.lock);
    xe_update_vblank_counter();
    if ((g_xe.info.flags & OLIVE_GPU_FLAG_FORCEWAKE) && g_xe.mmio) {
        u32 rpstat = xe_r32(XE_REG_RPSTAT1);
        if (rpstat != 0xFFFFFFFFU) {
            u32 cagf = (rpstat >> 11) & 0x1FFU;
            u32 cur_mhz = (cagf * 50U) / 3U;
            if (cur_mhz >= 50U && cur_mhz <= 3000U) g_xe.info.gt_mhz_cur = cur_mhz;
        }
    }
    g_xe.info.blit_count = xe_bcs_blit_count();
    g_xe.info.blit_fill_mbs = xe_bcs_last_fill_mbs();
    g_xe.info.blit_copy_mbs = xe_bcs_last_copy_mbs();
    g_xe.info.batch_count = xe_bcs_batch_count();
    g_xe.info.vmo_zero_pages = xe_bcs_vmo_zero_pages();
    g_xe.info.active_user_surfs = xe_bcs_active_user_surfs();
    g_xe.info.plane2_active = g_xe.ovl_active ? 1U : 0U;
    g_xe.info.night_light_pct = g_xe.night_light_pct;
    g_xe.info.rcs_submit_count = xe_rcs_submit_count();
    g_xe.info.rcs_ops_sec = xe_rcs_last_ops_sec();
    if (xe_bcs_ready()) g_xe.info.flags |= OLIVE_GPU_FLAG_HW_BLIT;
    if (xe_rcs_ready()) g_xe.info.flags |= OLIVE_GPU_FLAG_HW_RCS;
    *out = g_xe.info;
    spin_unlock_irqrestore(&g_xe.lock, flags);
}

static void sb_append(char *buf, usize *pos, usize cap, const char *s) {
    while (*s && *pos + 1 < cap) buf[(*pos)++] = *s++;
    if (cap) buf[*pos] = 0;
}

static void sb_u64(char *buf, usize *pos, usize cap, u64 v) {
    char tmp[24];
    int n = 0;
    if (v == 0) tmp[n++] = '0';
    else while (v > 0) { tmp[n++] = (char)('0' + (v % 10)); v /= 10; }
    while (n > 0 && *pos + 1 < cap) buf[(*pos)++] = tmp[--n];
    if (cap) buf[*pos] = 0;
}

static void sb_hex(char *buf, usize *pos, usize cap, u64 v, int width) {
    static const char h[] = "0123456789abcdef";
    for (int i = width - 1; i >= 0 && *pos + 1 < cap; i--) {
        buf[(*pos)++] = h[(v >> (i * 4)) & 0xFU];
    }
    if (cap) buf[*pos] = 0;
}

static void sb_hex_compact(char *buf, usize *pos, usize cap, u64 v) {
    static const char h[] = "0123456789abcdef";
    char tmp[16];
    int n = 0;
    if (v == 0) { tmp[n++] = '0'; }
    else {
        while (v > 0) { tmp[n++] = h[v & 0xFU]; v >>= 4; }
    }
    while (n > 0 && *pos + 1 < cap) buf[(*pos)++] = tmp[--n];
    if (cap) buf[*pos] = 0;
}

usize intel_xe_status_text(char *buf, usize cap) {
    if (!buf || cap < 2) return 0;
    OliveGpuInfo gi;
    intel_xe_get_info(&gi);
    usize p = 0;
    buf[0] = 0;

    sb_append(buf, &p, cap, "  Adapter:  ");
    sb_append(buf, &p, cap, gi.name);
    sb_append(buf, &p, cap, "\n  Driver:   ");
    sb_append(buf, &p, cap, gi.driver);
    sb_append(buf, &p, cap, " (");
    sb_hex(buf, &p, cap, gi.vendor_id, 4);
    sb_append(buf, &p, cap, ":");
    sb_hex(buf, &p, cap, gi.device_id, 4);
    sb_append(buf, &p, cap, " @ ");
    sb_hex(buf, &p, cap, gi.pci_bus, 2);
    sb_append(buf, &p, cap, ":");
    sb_hex(buf, &p, cap, gi.pci_dev, 2);
    sb_append(buf, &p, cap, ".");
    sb_u64(buf, &p, cap, gi.pci_func);
    sb_append(buf, &p, cap, ")\n  Mode:     ");
    sb_u64(buf, &p, cap, gi.width);
    sb_append(buf, &p, cap, "x");
    sb_u64(buf, &p, cap, gi.height);
    sb_append(buf, &p, cap, " @ ");
    sb_u64(buf, &p, cap, gi.refresh_hz);
    sb_append(buf, &p, cap, "Hz  Pipe=");
    if (gi.active_pipe < 4U) {
        char pstr[2] = { (char)('A' + gi.active_pipe), 0 };
        sb_append(buf, &p, cap, pstr);
    } else {
        sb_append(buf, &p, cap, "GOP");
    }
    if (g_xe.pipesrc_w > 0 && (g_xe.pipesrc_w != gi.width || g_xe.pipesrc_h != gi.height)) {
        sb_append(buf, &p, cap, "  Src=");
        sb_u64(buf, &p, cap, g_xe.pipesrc_w);
        sb_append(buf, &p, cap, "x");
        sb_u64(buf, &p, cap, g_xe.pipesrc_h);
    }
    sb_append(buf, &p, cap, "\n  Display:  VBlank=");
    sb_append(buf, &p, cap, (gi.flags & OLIVE_GPU_FLAG_VBLANK) ? "HW" : "off");
    sb_append(buf, &p, cap, "  Flip=");
    sb_append(buf, &p, cap, (gi.flags & OLIVE_GPU_FLAG_HW_FLIP) ? "HW" : "SW");
    sb_append(buf, &p, cap, "  Cur=");
    sb_append(buf, &p, cap, (gi.flags & OLIVE_GPU_FLAG_HW_CURSOR) ? "HW64" : "SW");
    sb_append(buf, &p, cap, "  Blit=");
    sb_append(buf, &p, cap, (gi.flags & OLIVE_GPU_FLAG_HW_BLIT) ? "HW" : "SW");
    sb_append(buf, &p, cap, "  P2=");
    sb_append(buf, &p, cap, (gi.flags & OLIVE_GPU_FLAG_HW_PLANE2) ? (gi.plane2_active ? "ON" : "rdy") : "off");
    sb_append(buf, &p, cap, "  IRQ=");
    sb_append(buf, &p, cap, (gi.flags & OLIVE_GPU_FLAG_VBLANK_IRQ) ? "MSI" : "poll");
    sb_append(buf, &p, cap, "  RCS=");
    sb_append(buf, &p, cap, (gi.flags & OLIVE_GPU_FLAG_HW_RCS) ? "HW" : "off");
    sb_append(buf, &p, cap, "\n  Panel:    BLC=");
    if (gi.flags & OLIVE_GPU_FLAG_BACKLIGHT) {
        sb_u64(buf, &p, cap, gi.brightness_pct);
        sb_append(buf, &p, cap, "%");
    } else {
        sb_append(buf, &p, cap, "n/a");
    }
    sb_append(buf, &p, cap, "  scanline=");
    sb_u64(buf, &p, cap, gi.scanline);
    sb_append(buf, &p, cap, "\n  Counters: vblanks=");
    sb_u64(buf, &p, cap, gi.vblank_count);
    sb_append(buf, &p, cap, "  flips=");
    sb_u64(buf, &p, cap, gi.flip_count);
    sb_append(buf, &p, cap, "\n");

    if (gi.flags & OLIVE_GPU_FLAG_INTEL_XE) {
        sb_append(buf, &p, cap, "  GT/EU:    ");
        sb_u64(buf, &p, cap, gi.eu_count);
        sb_append(buf, &p, cap, " EU  GT=");
        sb_u64(buf, &p, cap, gi.gt_mhz_cur);
        sb_append(buf, &p, cap, "/");
        sb_u64(buf, &p, cap, gi.gt_mhz_max);
        sb_append(buf, &p, cap, " MHz\n  Memory:   GGTT=");
        sb_u64(buf, &p, cap, gi.ggtt_mb);
        sb_append(buf, &p, cap, " MiB  Stolen=");
        sb_u64(buf, &p, cap, gi.stolen_mb);
        sb_append(buf, &p, cap, " MiB\n  BAR0/2:   0x");
        sb_hex_compact(buf, &p, cap, gi.gttmmadr_phys);
        sb_append(buf, &p, cap, " / 0x");
        sb_hex_compact(buf, &p, cap, gi.gmadr_phys);
        sb_append(buf, &p, cap, "\n  Diag:     f=");
        sb_append(buf, &p, cap, g_xe.flip_diag ? g_xe.flip_diag : "-");
        sb_append(buf, &p, cap, " c=");
        sb_append(buf, &p, cap, g_xe.cur_diag ? g_xe.cur_diag : "-");
        sb_append(buf, &p, cap, " ctl=");
        sb_hex(buf, &p, cap, g_xe.diag_pctl, 8);
        sb_append(buf, &p, cap, " s=");
        sb_hex_compact(buf, &p, cap, g_xe.diag_surflive);
        sb_append(buf, &p, cap, " cc=");
        sb_hex_compact(buf, &p, cap, g_xe.p1_color_ctl_saved);
        sb_append(buf, &p, cap, "\n");
        xe_bcs_diag_text(buf, &p, cap);
        xe_rcs_diag_text(buf, &p, cap);
    }
    return p;
}

i64 intel_xe_wait_vblank(void) {
    if (!(g_xe.info.flags & OLIVE_GPU_FLAG_VBLANK)) {
        sched_sleep_ms(16);
        return OLIVE_OK;
    }
    if ((g_xe.info.flags & OLIVE_GPU_FLAG_VBLANK_IRQ) && sched_is_running()) {
        Thread *cur = sched_current();
        if (cur) {
            u64 flags = spin_lock_irqsave(&g_xe.lock);
            u64 before = g_xe.info.irq_vblank_count;
            cur->wait_next = g_xe.vblank_waiters;
            g_xe.vblank_waiters = cur;
            sched_sleep_release(&g_xe.lock, 25);
            /* Re-acquire lock (IF is already 0) and unlink cur if timer fired before IRQ */
            spin_lock(&g_xe.lock);
            Thread **pp = &g_xe.vblank_waiters;
            while (*pp) {
                if (*pp == cur) {
                    *pp = cur->wait_next;
                    cur->wait_next = NULL;
                    break;
                }
                pp = &(*pp)->wait_next;
            }
            u64 after = g_xe.info.irq_vblank_count;
            spin_unlock_irqrestore(&g_xe.lock, flags);
            if (after != before) return OLIVE_OK;
        }
    }
    u32 start_frm = xe_r32(XE_REG_PIPE_FRMCOUNT(g_xe.pipe));
    u64 t0 = timer_now_ns();
    while (timer_now_ns() - t0 < 25000000ULL) {
        u32 frm = xe_r32(XE_REG_PIPE_FRMCOUNT(g_xe.pipe));
        if (frm != 0xFFFFFFFFU && frm != start_frm) {
            u64 flags = spin_lock_irqsave(&g_xe.lock);
            u32 delta = frm - g_xe.last_hw_frmcnt;
            if (delta > 0 && delta < 100000U) g_xe.info.vblank_count += delta;
            else g_xe.info.vblank_count++;
            g_xe.last_hw_frmcnt = frm;
            u32 dsl = xe_r32(XE_REG_PIPEDSL(g_xe.pipe));
            if (dsl != 0xFFFFFFFFU) g_xe.info.scanline = dsl & XE_PIPEDSL_LINE_MASK;
            spin_unlock_irqrestore(&g_xe.lock, flags);
            return OLIVE_OK;
        }
        if (timer_now_ns() - t0 < 12000000ULL) sched_sleep_ms(1);
        else cpu_pause();
    }
    return OLIVE_ERR_AGAIN;
}

bool intel_xe_flip_buf_pages(const u64 **out_pages, usize *out_page_count) {
    if (!(g_xe.info.flags & OLIVE_GPU_FLAG_HW_FLIP) || !g_xe.fb1_pages || g_xe.fb1_page_count == 0) {
        return false;
    }
    if (out_pages) *out_pages = g_xe.fb1_pages;
    if (out_page_count) *out_page_count = g_xe.fb1_page_count;
    return true;
}

i64 intel_xe_page_flip(u32 buf_idx) {
    if (buf_idx > 1U) return OLIVE_ERR_INVAL;

    u64 flags = spin_lock_irqsave(&g_xe.lock);
    if (!(g_xe.info.flags & OLIVE_GPU_FLAG_HW_FLIP)) {
        spin_unlock_irqrestore(&g_xe.lock, flags);
        return OLIVE_ERR_NOTFOUND;
    }
    if (g_xe.flip_in_progress) {
        spin_unlock_irqrestore(&g_xe.lock, flags);
        return OLIVE_ERR_AGAIN;
    }
    g_xe.flip_in_progress = true;
    u32 pipe = g_xe.pipe;
    u32 surf0 = g_xe.surf0_ggtt;
    u32 target = (buf_idx == 0U) ? g_xe.surf0_ggtt : g_xe.surf1_ggtt;
    u32 low_bits = g_xe.orig_surf_reg & ~XE_PLANE_SURF_ADDR_MASK;
    xe_sfence();
    xe_w32(XE_REG_PLANE_SURF_1(pipe), target | low_bits);
    (void)xe_r32(XE_REG_PLANE_SURF_1(pipe));
    spin_unlock_irqrestore(&g_xe.lock, flags);

    u64 t0 = timer_now_ns();
    bool flipped = false;
    for (;;) {
        u32 live = xe_r32(XE_REG_PLANE_SURFLIVE_1(pipe)) & XE_PLANE_SURF_ADDR_MASK;
        if (live == target) {
            flipped = true;
            break;
        }
        u64 elapsed = timer_now_ns() - t0;
        if (elapsed >= 25000000ULL) break;
        if (elapsed < 10000000ULL) sched_sleep_ms(1);
        else cpu_pause();
    }

    flags = spin_lock_irqsave(&g_xe.lock);
    g_xe.flip_in_progress = false;
    if (!flipped) {
        /* Fail-safe: revert immediately to GOP front buffer and disable HW flip */
        xe_w32(XE_REG_PLANE_SURF_1(pipe), surf0 | low_bits);
        (void)xe_r32(XE_REG_PLANE_SURF_1(pipe));
        g_xe.info.flags &= ~OLIVE_GPU_FLAG_HW_FLIP;
        g_xe.info.active_buf = 0;
        spin_unlock_irqrestore(&g_xe.lock, flags);
        kprintf("[GPU]  WARNING: page-flip timeout, reverted to GOP front buffer\n");
        return OLIVE_ERR_AGAIN;
    }

    g_xe.info.active_buf = buf_idx;
    g_xe.info.flip_count++;
    xe_update_vblank_counter();
    spin_unlock_irqrestore(&g_xe.lock, flags);
    return OLIVE_OK;
}

i64 intel_xe_cursor_set_image(const u32 argb[OLIVE_GPU_CURSOR_SZ * OLIVE_GPU_CURSOR_SZ]) {
    if (!(g_xe.info.flags & OLIVE_GPU_FLAG_HW_CURSOR) || !argb) return OLIVE_ERR_NOTFOUND;
    u64 flags = spin_lock_irqsave(&g_xe.lock);
    const u8 *src = (const u8 *)argb;
    for (u32 i = 0; i < XE_CUR_PAGES; i++) {
        void *dst = phys_to_virt(g_xe.cur_pages[i]);
        memcpy(dst, src + i * PAGE_SIZE, PAGE_SIZE);
        xe_clflush_range(dst, PAGE_SIZE);
    }
    xe_sfence();
    if (g_xe.cur_enabled) {
        xe_w32(XE_REG_CUR_CTL(g_xe.pipe), XE_CUR_MODE_64_ARGB_AX | g_xe.cur_ctl_saved);
        xe_w32(XE_REG_CUR_POS(g_xe.pipe), xe_encode_cur_pos(g_xe.cur_x, g_xe.cur_y));
        xe_w32(XE_REG_CUR_BASE(g_xe.pipe), g_xe.cur_ggtt);
    }
    spin_unlock_irqrestore(&g_xe.lock, flags);
    return OLIVE_OK;
}

i64 intel_xe_cursor_move(i32 x, i32 y) {
    if (!(g_xe.info.flags & OLIVE_GPU_FLAG_HW_CURSOR)) return OLIVE_ERR_NOTFOUND;
    u64 flags = spin_lock_irqsave(&g_xe.lock);
    i32 hx = x, hy = y;
    if (g_xe.pipesrc_w > 0 && g_xe.info.width > 0 &&
        (g_xe.pipesrc_w != g_xe.info.width || g_xe.pipesrc_h != g_xe.info.height)) {
        hx = (i32)(((i64)x * (i64)g_xe.pipesrc_w) / (i64)g_xe.info.width);
        hy = (i32)(((i64)y * (i64)g_xe.pipesrc_h) / (i64)g_xe.info.height);
    }
    g_xe.cur_x = hx;
    g_xe.cur_y = hy;
    xe_w32(XE_REG_CUR_POS(g_xe.pipe), xe_encode_cur_pos(hx, hy));
    if (g_xe.cur_enabled) {
        xe_w32(XE_REG_CUR_BASE(g_xe.pipe), g_xe.cur_ggtt);
    }
    spin_unlock_irqrestore(&g_xe.lock, flags);
    return OLIVE_OK;
}

i64 intel_xe_cursor_enable(bool enable) {
    if (!(g_xe.info.flags & OLIVE_GPU_FLAG_HW_CURSOR)) return OLIVE_ERR_NOTFOUND;
    u64 flags = spin_lock_irqsave(&g_xe.lock);
    g_xe.cur_enabled = enable;
    if (enable) {
        xe_w32(XE_REG_CUR_CTL(g_xe.pipe), XE_CUR_MODE_64_ARGB_AX | g_xe.cur_ctl_saved);
        xe_w32(XE_REG_CUR_POS(g_xe.pipe), xe_encode_cur_pos(g_xe.cur_x, g_xe.cur_y));
        xe_w32(XE_REG_CUR_BASE(g_xe.pipe), g_xe.cur_ggtt);
    } else {
        xe_w32(XE_REG_CUR_CTL(g_xe.pipe), 0);
        xe_w32(XE_REG_CUR_BASE(g_xe.pipe), g_xe.cur_ggtt);
    }
    spin_unlock_irqrestore(&g_xe.lock, flags);
    return OLIVE_OK;
}

i64 intel_xe_set_brightness(u32 pct) {
    if (!(g_xe.info.flags & OLIVE_GPU_FLAG_BACKLIGHT) || !g_xe.mmio) return OLIVE_ERR_NOTFOUND;
    if (pct < 5U) pct = 5U;
    if (pct > 100U) pct = 100U;
    u64 flags = spin_lock_irqsave(&g_xe.lock);
    u32 duty = xe_calc_backlight_duty(g_xe.blc_freq, pct, g_xe.blc_inverted);
    g_xe.blc_saved_duty = duty;
    if (!g_xe.display_blanked) {
        xe_w32(g_xe.blc_base + XE_BLC_OFF_DUTY, duty);
        (void)xe_r32(g_xe.blc_base + XE_BLC_OFF_DUTY);
    }
    g_xe.info.brightness_pct = pct;
    spin_unlock_irqrestore(&g_xe.lock, flags);
    return OLIVE_OK;
}

void intel_xe_set_display_blank(bool blank) {
    u64 flags = spin_lock_irqsave(&g_xe.lock);
    if (blank == g_xe.display_blanked) {
        spin_unlock_irqrestore(&g_xe.lock, flags);
        return;
    }
    g_xe.display_blanked = blank;
    if (!g_xe.mmio) {
        spin_unlock_irqrestore(&g_xe.lock, flags);
        return;
    }
    if (blank) {
        if (g_xe.info.flags & OLIVE_GPU_FLAG_BACKLIGHT) {
            g_xe.blc_saved_ctl = xe_r32(g_xe.blc_base + XE_BLC_OFF_CTL);
            g_xe.blc_saved_duty = xe_r32(g_xe.blc_base + XE_BLC_OFF_DUTY);
            xe_w32(g_xe.blc_base + XE_BLC_OFF_DUTY, g_xe.blc_inverted ? g_xe.blc_freq : 0U);
            xe_w32(g_xe.blc_base + XE_BLC_OFF_CTL, g_xe.blc_saved_ctl & ~XE_BLC_PWM_ENABLE);
            (void)xe_r32(g_xe.blc_base + XE_BLC_OFF_CTL);
        }
        if (g_xe.info.flags & OLIVE_GPU_FLAG_HW_CURSOR) {
            g_xe.cur_saved_enabled = g_xe.cur_enabled;
            if (g_xe.cur_enabled) {
                g_xe.cur_enabled = false;
                xe_w32(XE_REG_CUR_CTL(g_xe.pipe), 0U);
                xe_w32(XE_REG_CUR_BASE(g_xe.pipe), g_xe.cur_ggtt);
            }
        }
    } else {
        if (g_xe.info.flags & OLIVE_GPU_FLAG_BACKLIGHT) {
            u32 ctl = g_xe.blc_saved_ctl ? g_xe.blc_saved_ctl : xe_r32(g_xe.blc_base + XE_BLC_OFF_CTL);
            xe_w32(g_xe.blc_base + XE_BLC_OFF_CTL, ctl | XE_BLC_PWM_ENABLE);
            xe_w32(g_xe.blc_base + XE_BLC_OFF_DUTY, g_xe.blc_saved_duty);
            (void)xe_r32(g_xe.blc_base + XE_BLC_OFF_DUTY);
        }
        if ((g_xe.info.flags & OLIVE_GPU_FLAG_HW_CURSOR) && g_xe.cur_saved_enabled) {
            g_xe.cur_enabled = true;
            xe_w32(XE_REG_CUR_CTL(g_xe.pipe), XE_CUR_MODE_64_ARGB_AX | g_xe.cur_ctl_saved);
            xe_w32(XE_REG_CUR_POS(g_xe.pipe), xe_encode_cur_pos(g_xe.cur_x, g_xe.cur_y));
            xe_w32(XE_REG_CUR_BASE(g_xe.pipe), g_xe.cur_ggtt);
        }
    }
    spin_unlock_irqrestore(&g_xe.lock, flags);
}

bool intel_xe_is_blanked(void) {
    return g_xe.display_blanked;
}

bool intel_xe_has_plane2(void) {
    return (g_xe.info.flags & OLIVE_GPU_FLAG_HW_PLANE2) != 0U;
}

static void xe_plane2_disable_locked(void) {
    if (!g_xe.mmio || g_xe.info.active_pipe >= 4U) return;
    if (g_xe.ovl_scaler_owned) {
        xe_w32(XE_REG_PS_CTRL_1(g_xe.pipe), 0U);
        g_xe.ovl_scaler_owned = false;
    }
    xe_w32(XE_REG_PLANE_CTL_2(g_xe.pipe), 0U);
    xe_w32(XE_REG_PLANE_SURF_2(g_xe.pipe), 0U);
    g_xe.ovl_active = false;
    g_xe.ovl_surf_id = 0U;
    g_xe.ovl_owner_pid = 0U;
}

void intel_xe_plane2_detach_surf(u32 surf_id) {
    if (!surf_id) return;
    u64 flags = spin_lock_irqsave(&g_xe.lock);
    if (g_xe.ovl_active && g_xe.ovl_surf_id == surf_id) {
        xe_plane2_disable_locked();
        spin_unlock_irqrestore(&g_xe.lock, flags);
        (void)intel_xe_wait_vblank();
        return;
    }
    spin_unlock_irqrestore(&g_xe.lock, flags);
}

i64 intel_xe_plane_set(u32 owner_pid, const OliveGpuPlaneReq *req) {
    if (!req) return OLIVE_ERR_INVAL;
    if (!(g_xe.info.flags & OLIVE_GPU_FLAG_HW_PLANE2) || !g_xe.ggtt) return OLIVE_ERR_NOTFOUND;

    if (!req->enable) {
        u64 flags = spin_lock_irqsave(&g_xe.lock);
        if (!g_xe.ovl_active || owner_pid == 0U || g_xe.ovl_owner_pid == owner_pid) {
            xe_plane2_disable_locked();
        }
        spin_unlock_irqrestore(&g_xe.lock, flags);
        return OLIVE_OK;
    }

    VmoObj *vmo = NULL;
    u32 first_page = 0, page_count = 0, sw = 0, sh = 0, pitch = 0;
    if (!xe_bcs_lookup_user_surf_pages(req->surf_id, owner_pid, &vmo, &first_page,
                                       &page_count, &sw, &sh, &pitch)) {
        return OLIVE_ERR_INVAL;
    }
    if (page_count == 0U || page_count > XE_OVL_GGTT_PAGES || (pitch & 63U) != 0U ||
        req->src_w < 8U || req->src_h < 8U || req->dst_w < 8U || req->dst_h < 8U ||
        req->src_x >= sw || req->src_y >= sh ||
        req->src_w > sw - req->src_x || req->src_h > sh - req->src_y) {
        cap_obj_unref(&vmo->header);
        return OLIVE_ERR_INVAL;
    }

    /* Flush touched source rows so Display Engine scans fresh DRAM */
    u64 off0 = (u64)req->src_y * (u64)pitch;
    u64 off1 = (u64)(req->src_y + req->src_h) * (u64)pitch;
    u32 p0 = (u32)(off0 / PAGE_SIZE);
    u32 p1 = (u32)((off1 - 1ULL) / PAGE_SIZE);
    if (p1 >= page_count) p1 = page_count - 1U;
    for (u32 p = p0; p <= p1; p++) {
        u64 pa = vmo->frames[first_page + p];
        if (pa) xe_clflush_range(phys_to_virt(pa), PAGE_SIZE);
    }

    u64 flags = spin_lock_irqsave(&g_xe.lock);
    i32 dx = req->dst_x, dy = req->dst_y;
    u32 dw = req->dst_w, dh = req->dst_h;
    if (g_xe.pipesrc_w > 0U && g_xe.info.width > 0U &&
        (g_xe.pipesrc_w != g_xe.info.width || g_xe.pipesrc_h != g_xe.info.height)) {
        dx = (i32)(((i64)dx * (i64)g_xe.pipesrc_w) / (i64)g_xe.info.width);
        dy = (i32)(((i64)dy * (i64)g_xe.pipesrc_h) / (i64)g_xe.info.height);
        dw = (u32)(((u64)dw * (u64)g_xe.pipesrc_w) / (u64)g_xe.info.width);
        dh = (u32)(((u64)dh * (u64)g_xe.pipesrc_h) / (u64)g_xe.info.height);
    }
    if (dx < 0 || dy < 0 || (u32)dx >= g_xe.pipesrc_w || (u32)dy >= g_xe.pipesrc_h ||
        dw < 8U || dh < 8U || (u32)dx + dw > g_xe.pipesrc_w || (u32)dy + dh > g_xe.pipesrc_h) {
        spin_unlock_irqrestore(&g_xe.lock, flags);
        cap_obj_unref(&vmo->header);
        return OLIVE_ERR_INVAL;
    }

    if (!g_xe.ovl_active || g_xe.ovl_surf_id != req->surf_id) {
        for (u32 i = 0; i < page_count; i++) {
            g_xe.ggtt[g_xe.ovl_ggtt_pte + i] = xe_encode_ggtt_pte(vmo->frames[first_page + i]);
        }
        (void)g_xe.ggtt[g_xe.ovl_ggtt_pte + page_count - 1U];
        xe_ggtt_flush();
    }

    u32 pipe = g_xe.pipe;
    u32 ctl = XE_PLANE_CTL_ENABLE | XE_PLANE_CTL_FORMAT_XRGB_8888;
    if (g_xe.p1_is_rgbx) ctl |= XE_PLANE_CTL_ORDER_RGBX;

    bool opaque = (req->flags & OLIVE_GPU_PLANE_OPAQUE) != 0U;
    bool want_csc = g_xe.color_ready && (g_xe.night_light_pct > 0U || g_xe.contrast_pct != 100U);
    g_xe.ovl_color_ctl_base = xe_encode_plane2_color_ctl(g_xe.p1_color_ctl_saved, opaque, false);
    u32 cctl = xe_encode_plane2_color_ctl(g_xe.p1_color_ctl_saved, opaque, want_csc);
    xe_w32(XE_REG_PLANE_COLOR_CTL_2(pipe), cctl);
    xe_w32(XE_REG_PLANE_STRIDE_2(pipe), pitch / 64U);
    xe_w32(XE_REG_PLANE_OFFSET_2(pipe), ((req->src_y & 0x1FFFU) << 16) | (req->src_x & 0x1FFFU));
    xe_w32(XE_REG_PLANE_SIZE_2(pipe), (((req->src_h - 1U) & 0x1FFFU) << 16) | ((req->src_w - 1U) & 0x1FFFU));

    bool want_scale = (dw != req->src_w || dh != req->src_h) &&
                      (dw >= req->src_w && dh >= req->src_h) &&
                      (dw <= req->src_w * 4U && dh <= req->src_h * 4U);
    if (want_scale) {
        u32 ps_cur = xe_r32(XE_REG_PS_CTRL_1(pipe));
        if (g_xe.ovl_scaler_owned || !(ps_cur & XE_PS_SCALER_EN)) {
            /* PS_WIN_POS: [28:16]=X, [11:0]=Y; PS_WIN_SZ: [28:16]=W, [11:0]=H */
            xe_w32(XE_REG_PLANE_POS_2(pipe), 0U);
            xe_w32(XE_REG_PS_WIN_POS_1(pipe), (((u32)dx & 0x1FFFU) << 16) | ((u32)dy & 0xFFFU));
            xe_w32(XE_REG_PS_WIN_SZ_1(pipe), ((dw & 0x1FFFU) << 16) | (dh & 0xFFFU));
            xe_w32(XE_REG_PS_CTRL_1(pipe), XE_PS_SCALER_EN | XE_PS_PLANE_SEL(1));
            g_xe.ovl_scaler_owned = true;
        } else {
            want_scale = false;
        }
    }
    if (!want_scale) {
        if (g_xe.ovl_scaler_owned) {
            xe_w32(XE_REG_PS_CTRL_1(pipe), 0U);
            g_xe.ovl_scaler_owned = false;
        }
        /* PLANE_POS: [28:16]=Y, [12:0]=X */
        xe_w32(XE_REG_PLANE_POS_2(pipe), (((u32)dy & 0x1FFFU) << 16) | ((u32)dx & 0x1FFFU));
    }

    xe_w32(XE_REG_PLANE_CTL_2(pipe), ctl);
    xe_w32(XE_REG_PLANE_SURF_2(pipe), g_xe.ovl_ggtt);
    g_xe.ovl_active = true;
    g_xe.ovl_surf_id = req->surf_id;
    g_xe.ovl_owner_pid = owner_pid;
    spin_unlock_irqrestore(&g_xe.lock, flags);
    cap_obj_unref(&vmo->header);
    return OLIVE_OK;
}

i64 intel_xe_set_color(const OliveGpuColorCfg *cfg) {
    if (!cfg) return OLIVE_ERR_INVAL;
    if (!g_xe.color_ready || !g_xe.mmio) return OLIVE_ERR_NOTFOUND;
    u32 nl = cfg->night_light_pct > 100U ? 100U : cfg->night_light_pct;
    u32 ct = cfg->contrast_pct;
    if (ct == 0U) ct = 100U;
    if (ct < 50U) ct = 50U;
    if (ct > 150U) ct = 150U;

    u64 flags = spin_lock_irqsave(&g_xe.lock);
    u32 pipe = g_xe.pipe;
    if (nl == 0U && ct == 100U) {
        xe_w32(XE_REG_PIPE_CSC_MODE(pipe), g_xe.orig_csc_mode & ~XE_ICL_CSC_ENABLE);
        xe_w32(XE_REG_PLANE_COLOR_CTL_1(pipe), g_xe.p1_color_ctl_saved);
        if (g_xe.ovl_active) {
            xe_w32(XE_REG_PLANE_COLOR_CTL_2(pipe), g_xe.ovl_color_ctl_base);
        }
    } else {
        /* Warm diagonal matrix in Q16: R=1.0, G=1.0-0.14*nl, B=1.0-0.42*nl, scaled by ct */
        i32 rq = (i32)((65536LL * (i64)ct) / 100LL);
        i32 g_base = 65536 - (i32)((9175LL * (i64)nl) / 100LL);
        i32 b_base = 65536 - (i32)((27525LL * (i64)nl) / 100LL);
        i32 gq = (i32)(((i64)g_base * (i64)ct) / 100LL);
        i32 bq = (i32)(((i64)b_base * (i64)ct) / 100LL);
        u16 cr = xe_encode_csc_coeff(rq);
        u16 cg = xe_encode_csc_coeff(gq);
        u16 cb = xe_encode_csc_coeff(bq);

        xe_w32(XE_REG_PIPE_CSC_COEFF_RY_GY(pipe), ((u32)cr << 16));
        xe_w32(XE_REG_PIPE_CSC_COEFF_BY(pipe), 0U);
        xe_w32(XE_REG_PIPE_CSC_COEFF_RU_GU(pipe), (u32)cg);
        xe_w32(XE_REG_PIPE_CSC_COEFF_BU(pipe), 0U);
        xe_w32(XE_REG_PIPE_CSC_COEFF_RV_GV(pipe), 0U);
        xe_w32(XE_REG_PIPE_CSC_COEFF_BV(pipe), ((u32)cb << 16));
        xe_w32(XE_REG_PIPE_CSC_PREOFF_HI(pipe), 0U);
        xe_w32(XE_REG_PIPE_CSC_PREOFF_ME(pipe), 0U);
        xe_w32(XE_REG_PIPE_CSC_PREOFF_LO(pipe), 0U);
        xe_w32(XE_REG_PIPE_CSC_POSTOFF_HI(pipe), 0U);
        xe_w32(XE_REG_PIPE_CSC_POSTOFF_ME(pipe), 0U);
        xe_w32(XE_REG_PIPE_CSC_POSTOFF_LO(pipe), 0U);
        xe_w32(XE_REG_PIPE_CSC_MODE(pipe), g_xe.orig_csc_mode | XE_ICL_CSC_ENABLE);
        xe_w32(XE_REG_PLANE_COLOR_CTL_1(pipe), g_xe.p1_color_ctl_saved | XE_PLANE_COLOR_PIPE_CSC_ENABLE);
        if (g_xe.ovl_active) {
            xe_w32(XE_REG_PLANE_COLOR_CTL_2(pipe), g_xe.ovl_color_ctl_base | XE_PLANE_COLOR_PIPE_CSC_ENABLE);
        }
    }
    /* Arm double-buffered PLANE_COLOR_CTL updates on active planes */
    u32 surf1_arm = (g_xe.info.flags & OLIVE_GPU_FLAG_HW_FLIP)
        ? ((g_xe.info.active_buf ? g_xe.surf1_ggtt : g_xe.surf0_ggtt) |
           (g_xe.orig_surf_reg & ~XE_PLANE_SURF_ADDR_MASK))
        : xe_r32(XE_REG_PLANE_SURF_1(pipe));
    xe_w32(XE_REG_PLANE_SURF_1(pipe), surf1_arm);
    if (g_xe.ovl_active) {
        xe_w32(XE_REG_PLANE_SURF_2(pipe), g_xe.ovl_ggtt);
    }
    g_xe.night_light_pct = nl;
    g_xe.contrast_pct = ct;
    spin_unlock_irqrestore(&g_xe.lock, flags);
    return OLIVE_OK;
}

void intel_xe_on_process_exit(u32 pid) {
    if (pid == 0U) return;
    xe_bcs_on_process_exit(pid);
    u64 flags = spin_lock_irqsave(&g_xe.lock);
    if (g_xe.ovl_active && g_xe.ovl_owner_pid == pid) {
        xe_plane2_disable_locked();
    }
    spin_unlock_irqrestore(&g_xe.lock, flags);
}
