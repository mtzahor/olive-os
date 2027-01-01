#include "gpu/intel_xe.h"
#include "gpu/intel_xe_internal.h"
#include <olive/syscall.h>
#include "mm/pmm.h"
#include "mm/heap.h"
#include "time/timer.h"
#include "console/kprintf.h"
#include "sync/spinlock.h"
#include "arch/x86_64/cpu.h"
#include "lib/string.h"

/* --------------------------------------------------------------------------
 * Intel Gen12 BCS0 (Blitter Command Streamer) Execlist Constants
 * -------------------------------------------------------------------------- */
#define BCS0_BASE                  0x22000U
#define BCS_RING_TAIL              (BCS0_BASE + 0x030U)
#define BCS_RING_HEAD              (BCS0_BASE + 0x034U)
#define BCS_RING_START             (BCS0_BASE + 0x038U)
#define BCS_RING_CTL               (BCS0_BASE + 0x03CU)
#define BCS_RING_ACTHD_UDW         (BCS0_BASE + 0x05CU)
#define BCS_RING_ACTHD             (BCS0_BASE + 0x074U)
#define BCS_RING_HWS_PGA           (BCS0_BASE + 0x080U)
#define BCS_EXECLIST_STATUS_LO     (BCS0_BASE + 0x234U)
#define BCS_EXECLIST_STATUS_HI     (BCS0_BASE + 0x238U)
#define BCS_RING_MODE_GEN7         (BCS0_BASE + 0x29CU)
#define BCS_EXECLIST_SQ_LO0        (BCS0_BASE + 0x510U)
#define BCS_EXECLIST_SQ_HI0        (BCS0_BASE + 0x514U)
#define BCS_EXECLIST_SQ_LO1        (BCS0_BASE + 0x518U)
#define BCS_EXECLIST_SQ_HI1        (BCS0_BASE + 0x51CU)
#define BCS_EXECLIST_CONTROL       (BCS0_BASE + 0x550U)

#define XE_REG_GUC_STATUS          0x00C000U

#define BCS_GFX_RUN_LIST_ENABLE    ((1U << 31) | (1U << 15))
#define BCS_EL_CTRL_LOAD           1U

/* MI / 2D Blitter Commands */
#define MI_NOOP                    0x00000000U
#define MI_BATCH_BUFFER_END        (0x0AU << 23)
#define MI_LOAD_REGISTER_IMM       (0x22U << 23)
#define MI_LRI_FORCE_POSTED        (1U << 12)
#define MI_LRI_LRM_CS_MMIO         (1U << 19)
#define MI_FLUSH_DW                (0x26U << 23)
#define MI_FLUSH_DW_OP_STOREDW     (1U << 14)
#define MI_FLUSH_DW_TLB_INVAL      (1U << 18)
#define MI_FLUSH_DW_USE_GTT        (1U << 2)

#define XY_COLOR_BLT_CMD           ((2U << 29) | (0x50U << 22))
#define XY_FAST_COPY_BLT_CMD       ((2U << 29) | (0x42U << 22))
#define BLT_WRITE_RGBA             (3U << 20)
#define BLT_DEPTH_32               (3U << 24)
#define BLT_ROP_COLOR_COPY         (0xF0U << 16)

/* PPGTT 48-bit PTE flags */
#define XE_PPGTT_PRESENT           (1ULL << 0)
#define XE_PPGTT_RW                (1ULL << 1)
#define XE_PPGTT_ADDR_MASK         0x000FFFFFFFFFF000ULL

/* BCS0 Virtual Address Map (inside dedicated 48-bit PPGTT) */
#define XE_PPGTT_FB0_VA            0x000010000000ULL
#define XE_PPGTT_FB1_VA            0x000012000000ULL
#define XE_PPGTT_TESTA_VA          0x000014000000ULL
#define XE_PPGTT_TESTB_VA          0x000014010000ULL
#define XE_PPGTT_BENCHA_VA         0x000016000000ULL
#define XE_PPGTT_BENCHB_VA         0x000017000000ULL
#define XE_PPGTT_ZERO_VA           0x000018000000ULL
#define XE_PPGTT_ZERO_MAX_PAGES    1024U /* 4 MiB scratch window */
#define XE_PPGTT_USER_BASE_VA      0x000020000000ULL
#define XE_PPGTT_USER_STRIDE       0x000002000000ULL /* 32 MiB per user slot */

#define BCS_RING_PAGES             4U       /* 16 KiB */
#define BCS_RING_BYTES             (BCS_RING_PAGES * PAGE_SIZE)
#define BCS_RING_DWORDS            (BCS_RING_BYTES / 4U)
#define BCS_LRC_PAGES              3U       /* PPHWSP + reg state + tail guard */
#define BCS_HWSP_FENCE_OFF         0x100U
#define BCS_TEST_W                 64U
#define BCS_TEST_H                 64U
#define BCS_TEST_PAGES             4U       /* 16 KiB */
#define BCS_BENCH_W                512U
#define BCS_BENCH_H                512U
#define BCS_BENCH_BYTES            (BCS_BENCH_W * BCS_BENCH_H * 4U) /* 1 MiB */
#define BCS_BENCH_PAGES            (BCS_BENCH_BYTES / PAGE_SIZE)    /* 256 */

#define BCS_SW_CTX_ID              1U
#define BCS_COPY_ENGINE_CLASS      1ULL

/* --------------------------------------------------------------------------
 * Pure Command & Context Encoders (also exercised by xe_bcs_selftest())
 * -------------------------------------------------------------------------- */
static u64 xe_bcs_encode_lrc_desc(u32 ctx_ggtt, u32 sw_ctx_id, u32 sw_counter) {
    /* Bits [31:12]=LRCA (aligned), [0]=valid, [4:3]=3 (64b/48b PPGTT), [5]=LLC/L3,
     * [8]=privilege, [47:37]=SW_CTX_ID, [60:55]=SW_COUNTER, [63:61]=COPY_ENGINE(1) */
    u64 desc = (u64)(ctx_ggtt & 0xFFFFF000U);
    desc |= (1ULL << 0);
    desc |= (3ULL << 3);
    desc |= (1ULL << 5);
    desc |= (1ULL << 8);
    desc |= ((u64)(sw_ctx_id & 0x7FFU) << 37);
    desc |= ((u64)(sw_counter & 0x3FU) << 55);
    desc |= (BCS_COPY_ENGINE_CLASS << 61);
    return desc;
}

static inline u32 lri_cmd(u32 num_regs) {
    return MI_LOAD_REGISTER_IMM | MI_LRI_FORCE_POSTED | MI_LRI_LRM_CS_MMIO | (2U * num_regs - 1U);
}

/* Populate Gen12 XCS context image Page 1 following Linux gen12_xcs_offsets.
 * Returns the dword index of the RING_TAIL value slot. */
static usize xe_bcs_build_lrc_page1(u32 *reg, u32 ring_ggtt, u32 ring_bytes, u64 pml4_phys) {
    memset(reg, 0, PAGE_SIZE);
    usize i = 0;

    /* Block 1: NOP(1) + LRI(13) */
    reg[i++] = MI_NOOP;
    reg[i++] = lri_cmd(13);

    reg[i++] = BCS0_BASE + 0x244U; /* CTX_CONTEXT_CONTROL */
    reg[i++] = (0x0009U << 16) | 0x0009U; /* INHIBIT_SYN_CTX_SWITCH | RESTORE_INHIBIT */

    reg[i++] = BCS0_BASE + 0x034U; /* RING_HEAD */
    reg[i++] = 0U;

    reg[i++] = BCS0_BASE + 0x030U; /* RING_TAIL */
    usize tail_slot = i;
    reg[i++] = 0U;

    reg[i++] = BCS0_BASE + 0x038U; /* RING_START */
    reg[i++] = ring_ggtt & 0xFFFFF000U;

    reg[i++] = BCS0_BASE + 0x03CU; /* RING_CTL */
    reg[i++] = (ring_bytes - PAGE_SIZE) | 1U; /* size in 4K pages - 1 encoded + enable */

    reg[i++] = BCS0_BASE + 0x168U; reg[i++] = 0U;
    reg[i++] = BCS0_BASE + 0x140U; reg[i++] = 0U;
    reg[i++] = BCS0_BASE + 0x110U; reg[i++] = 0U;
    reg[i++] = BCS0_BASE + 0x1C0U; reg[i++] = 0U;
    reg[i++] = BCS0_BASE + 0x1C4U; reg[i++] = 0U;
    reg[i++] = BCS0_BASE + 0x1C8U; reg[i++] = 0U;
    reg[i++] = BCS0_BASE + 0x180U; reg[i++] = 0U;
    reg[i++] = BCS0_BASE + 0x2B4U; reg[i++] = 0U;

    for (int n = 0; n < 4; n++) reg[i++] = MI_NOOP;

    /* Block 2: NOP(1) + LRI(9) -> 48-bit PPGTT PML4 stored in PDP0 (0x22270/0x22274) */
    reg[i++] = MI_NOOP;
    reg[i++] = lri_cmd(9);

    reg[i++] = BCS0_BASE + 0x3A8U; reg[i++] = 0U;
    reg[i++] = BCS0_BASE + 0x28CU; reg[i++] = 0U;
    reg[i++] = BCS0_BASE + 0x288U; reg[i++] = 0U;
    reg[i++] = BCS0_BASE + 0x284U; reg[i++] = 0U;
    reg[i++] = BCS0_BASE + 0x280U; reg[i++] = 0U;
    reg[i++] = BCS0_BASE + 0x27CU; reg[i++] = 0U;
    reg[i++] = BCS0_BASE + 0x278U; reg[i++] = 0U;
    reg[i++] = BCS0_BASE + 0x274U; reg[i++] = (u32)(pml4_phys >> 32); /* CTX_PDP0_UDW */
    reg[i++] = BCS0_BASE + 0x270U; reg[i++] = (u32)(pml4_phys & 0xFFFFFFFFU); /* CTX_PDP0_LDW */

    for (int n = 0; n < 12; n++) reg[i++] = MI_NOOP;
    reg[i++] = MI_BATCH_BUFFER_END;

    return tail_slot;
}

static usize xe_bcs_emit_color_blt(u32 *cs, u64 dst_va, u32 pitch_bytes,
                                   u32 x1, u32 y1, u32 x2, u32 y2, u32 color) {
    cs[0] = XY_COLOR_BLT_CMD | BLT_WRITE_RGBA | 5U; /* 7 - 2 */
    cs[1] = BLT_DEPTH_32 | BLT_ROP_COLOR_COPY | (pitch_bytes & 0xFFFFU);
    cs[2] = (y1 << 16) | (x1 & 0xFFFFU);
    cs[3] = (y2 << 16) | (x2 & 0xFFFFU);
    cs[4] = (u32)(dst_va & 0xFFFFFFFFU);
    cs[5] = (u32)(dst_va >> 32);
    cs[6] = color;
    return 7U;
}

static usize xe_bcs_emit_fast_copy(u32 *cs, u64 dst_va, u32 dst_pitch,
                                   u32 dx1, u32 dy1, u32 dx2, u32 dy2,
                                   u64 src_va, u32 src_pitch, u32 sx1, u32 sy1) {
    cs[0] = XY_FAST_COPY_BLT_CMD | 8U; /* 10 - 2 */
    cs[1] = BLT_DEPTH_32 | (dst_pitch & 0xFFFFU);
    cs[2] = (dy1 << 16) | (dx1 & 0xFFFFU);
    cs[3] = (dy2 << 16) | (dx2 & 0xFFFFU);
    cs[4] = (u32)(dst_va & 0xFFFFFFFFU);
    cs[5] = (u32)(dst_va >> 32);
    cs[6] = (sy1 << 16) | (sx1 & 0xFFFFU);
    cs[7] = src_pitch & 0xFFFFU;
    cs[8] = (u32)(src_va & 0xFFFFFFFFU);
    cs[9] = (u32)(src_va >> 32);
    return 10U;
}

static usize xe_bcs_emit_flush_dw(u32 *cs, u32 fence_ggtt, u32 seqno, bool inval_tlb) {
    cs[0] = MI_FLUSH_DW | MI_FLUSH_DW_OP_STOREDW | (inval_tlb ? MI_FLUSH_DW_TLB_INVAL : 0U) | 3U; /* 5 - 2 */
    cs[1] = (fence_ggtt & ~3U) | MI_FLUSH_DW_USE_GTT;
    cs[2] = 0U;
    cs[3] = seqno;
    cs[4] = 0U;
    return 5U;
}

static bool xe_bcs_validate_surf_reg(const OliveGpuSurfReg *req, usize vmo_pages,
                                     u32 *out_first_page, u32 *out_need_pages) {
    if (!req || !out_first_page || !out_need_pages) return false;
    if ((req->byte_offset & (PAGE_SIZE - 1U)) != 0U) return false;
    if (req->width == 0U || req->width > 7680U || req->height == 0U || req->height > 4320U) {
        return false;
    }
    u64 min_pitch = (u64)req->width * 4ULL;
    if ((u64)req->pitch_bytes < min_pitch || req->pitch_bytes > 32768U || (req->pitch_bytes & 3U) != 0U) {
        return false;
    }
    if ((req->flags & OLIVE_GPU_SURF_FLAG_SCANOUT) != 0U && (req->pitch_bytes & 63U) != 0U) {
        return false;
    }
    u64 need_bytes = ALIGN_UP((u64)req->height * (u64)req->pitch_bytes, PAGE_SIZE);
    if (need_bytes == 0ULL || need_bytes > XE_PPGTT_USER_STRIDE) return false;
    usize first_page = (usize)req->byte_offset / PAGE_SIZE;
    usize need_pages = (usize)(need_bytes / PAGE_SIZE);
    if (first_page >= vmo_pages || need_pages > vmo_pages - first_page) return false;
    *out_first_page = (u32)first_page;
    *out_need_pages = (u32)need_pages;
    return true;
}

/* --------------------------------------------------------------------------
 * Runtime State
 * -------------------------------------------------------------------------- */
typedef struct {
    bool    used;
    u32     owner_pid;
    VmoObj *vmo;
    u64     ppgtt_va;
    u32     first_page;
    u32     page_count;
    u32     width;
    u32     height;
    u32     pitch_bytes;
    u32     flags;
} XeUserSurf;

typedef struct {
    Spinlock lock;
    bool initialized;
    bool ready;
    bool tlb_inval_pending;

    u64  pml4_phys;
    u32  hwsp_ggtt;
    u64  hwsp_phys;
    u32  ring_ggtt;
    u64  ring_pages[BCS_RING_PAGES];
    u32  ring_tail_bytes;
    u32  ctx_ggtt;
    u64  lrc_pages[BCS_LRC_PAGES];
    usize tail_slot;
    u32  sw_counter;
    u32  seqno;

    u32  fb_w;
    u32  fb_h;
    u32  fb_pitch;
    bool has_fb0;
    bool has_fb1;

    u64  testa_pages[BCS_TEST_PAGES];
    u64  testb_pages[BCS_TEST_PAGES];
    u64 *bencha_pages;
    u64 *benchb_pages;

    XeUserSurf user_surfs[OLIVE_GPU_SURF_USER_MAX];
    u32  active_user_surfs;

    u64  blit_count;
    u64  batch_count;
    u64  vmo_zero_pages;
    u32  last_fill_mbs;
    u32  last_copy_mbs;

    /* Diagnostics */
    const char *diag_state;
    u32  diag_head;
    u32  diag_tail;
    u32  diag_acthd;
    u32  diag_status;
    u32  diag_guc;
} XeBcsState;

static XeBcsState g_bcs = {
    .lock = SPINLOCK_INIT,
    .diag_state = "off",
};

/* --------------------------------------------------------------------------
 * 4-Level 48-Bit PPGTT Builder
 * -------------------------------------------------------------------------- */
static u64 ppgtt_ensure_table(u64 *parent, u32 idx) {
    u64 e = parent[idx];
    if (e & XE_PPGTT_PRESENT) {
        return e & XE_PPGTT_ADDR_MASK;
    }
    u64 next = pmm_alloc_zero();
    if (!next) return 0;
    xe_clflush_range(phys_to_virt(next), PAGE_SIZE);
    parent[idx] = next | XE_PPGTT_PRESENT | XE_PPGTT_RW;
    xe_clflush_range(&parent[idx], 8);
    return next;
}

static bool ppgtt_map_page(u64 va, u64 pa) {
    u64 *pml4 = (u64 *)phys_to_virt(g_bcs.pml4_phys);
    u64 pdpt_p = ppgtt_ensure_table(pml4, (u32)((va >> 39) & 0x1FFU));
    if (!pdpt_p) return false;
    u64 pd_p = ppgtt_ensure_table((u64 *)phys_to_virt(pdpt_p), (u32)((va >> 30) & 0x1FFU));
    if (!pd_p) return false;
    u64 pt_p = ppgtt_ensure_table((u64 *)phys_to_virt(pd_p), (u32)((va >> 21) & 0x1FFU));
    if (!pt_p) return false;
    u64 *pt = (u64 *)phys_to_virt(pt_p);
    u32 idx = (u32)((va >> 12) & 0x1FFU);
    pt[idx] = (pa & XE_PPGTT_ADDR_MASK) | XE_PPGTT_PRESENT | XE_PPGTT_RW;
    xe_clflush_range(&pt[idx], 8);
    return true;
}

static bool ppgtt_map_pages(u64 base_va, const u64 *pages, usize count) {
    for (usize i = 0; i < count; i++) {
        if (!ppgtt_map_page(base_va + (u64)i * PAGE_SIZE, pages[i])) return false;
    }
    return true;
}

static void ppgtt_unmap_page(u64 va) {
    if (!g_bcs.pml4_phys) return;
    u64 *pml4 = (u64 *)phys_to_virt(g_bcs.pml4_phys);
    u64 e0 = pml4[(va >> 39) & 0x1FFU];
    if (!(e0 & XE_PPGTT_PRESENT)) return;
    u64 *pdpt = (u64 *)phys_to_virt(e0 & XE_PPGTT_ADDR_MASK);
    u64 e1 = pdpt[(va >> 30) & 0x1FFU];
    if (!(e1 & XE_PPGTT_PRESENT)) return;
    u64 *pd = (u64 *)phys_to_virt(e1 & XE_PPGTT_ADDR_MASK);
    u64 e2 = pd[(va >> 21) & 0x1FFU];
    if (!(e2 & XE_PPGTT_PRESENT)) return;
    u64 *pt = (u64 *)phys_to_virt(e2 & XE_PPGTT_ADDR_MASK);
    u32 idx = (u32)((va >> 12) & 0x1FFU);
    if (pt[idx] != 0ULL) {
        pt[idx] = 0ULL;
        xe_clflush_range(&pt[idx], 8);
    }
}

static void ppgtt_unmap_pages(u64 base_va, usize count) {
    for (usize i = 0; i < count; i++) {
        ppgtt_unmap_page(base_va + (u64)i * PAGE_SIZE);
    }
}

u64 xe_bcs_pml4_phys(void) {
    return g_bcs.pml4_phys;
}

bool xe_bcs_ppgtt_map_pages(u64 base_va, const u64 *pages, usize count) {
    if (!g_bcs.pml4_phys || !pages || count == 0) return false;
    u64 flags = spin_lock_irqsave(&g_bcs.lock);
    bool ok = ppgtt_map_pages(base_va, pages, count);
    if (ok) g_bcs.tlb_inval_pending = true;
    spin_unlock_irqrestore(&g_bcs.lock, flags);
    return ok;
}

void xe_bcs_ppgtt_unmap_pages(u64 base_va, usize count) {
    if (!g_bcs.pml4_phys || count == 0) return;
    u64 flags = spin_lock_irqsave(&g_bcs.lock);
    ppgtt_unmap_pages(base_va, count);
    g_bcs.tlb_inval_pending = true;
    spin_unlock_irqrestore(&g_bcs.lock, flags);
}

static void bcs_clflush_surf_rows(const XeUserSurf *s, u32 y, u32 h) {
    if (!s || !s->vmo || !s->vmo->frames || h == 0U) return;
    u64 off0 = (u64)y * (u64)s->pitch_bytes;
    u64 off1 = (u64)(y + h) * (u64)s->pitch_bytes;
    if (off1 <= off0) return;
    u32 p0 = (u32)(off0 / PAGE_SIZE);
    u32 p1 = (u32)((off1 - 1ULL) / PAGE_SIZE);
    if (p1 >= s->page_count) p1 = s->page_count - 1U;
    for (u32 p = p0; p <= p1; p++) {
        u64 pa = s->vmo->frames[s->first_page + p];
        if (pa) xe_clflush_range(phys_to_virt(pa), PAGE_SIZE);
    }
}

static void ring_write_dw(u32 val) {
    u32 byte_off = g_bcs.ring_tail_bytes;
    u32 page_idx = byte_off / PAGE_SIZE;
    u32 page_off = byte_off & (PAGE_SIZE - 1U);
    u32 *p = (u32 *)((u8 *)phys_to_virt(g_bcs.ring_pages[page_idx]) + page_off);
    *p = val;
    g_bcs.ring_tail_bytes = (byte_off + 4U) & (BCS_RING_BYTES - 1U);
}

static bool bcs_submit_locked(const u32 *cmds, usize dword_count, u32 timeout_ms) {
    u32 start_tail = g_bcs.ring_tail_bytes;
    for (usize i = 0; i < dword_count; i++) {
        ring_write_dw(cmds[i]);
    }
    /* Pad to 8-byte boundary */
    if (g_bcs.ring_tail_bytes & 4U) {
        ring_write_dw(MI_NOOP);
    }

    u32 fence_seq = ++g_bcs.seqno;
    u32 fdw[5];
    bool inval = g_bcs.tlb_inval_pending;
    g_bcs.tlb_inval_pending = false;
    xe_bcs_emit_flush_dw(fdw, g_bcs.hwsp_ggtt + BCS_HWSP_FENCE_OFF, fence_seq, inval);
    for (int i = 0; i < 5; i++) ring_write_dw(fdw[i]);
    if (g_bcs.ring_tail_bytes & 4U) ring_write_dw(MI_NOOP);

    /* Flush all ring pages touched */
    u32 cur = start_tail & ~(PAGE_SIZE - 1U);
    for (u32 i = 0; i < BCS_RING_PAGES; i++) {
        xe_clflush_range(phys_to_virt(g_bcs.ring_pages[i]), PAGE_SIZE);
    }
    (void)cur;

    /* Update LRC Page 1 RING_TAIL and flush */
    u32 *reg = (u32 *)phys_to_virt(g_bcs.lrc_pages[1]);
    reg[g_bcs.tail_slot] = g_bcs.ring_tail_bytes;
    xe_clflush_range(&reg[g_bcs.tail_slot], 64);

    /* Submit via Gen12 Execlist Submission Queue */
    g_bcs.sw_counter = (g_bcs.sw_counter + 1U) & 0x3FU;
    if (g_bcs.sw_counter == 0) g_bcs.sw_counter = 1U;
    u64 desc = xe_bcs_encode_lrc_desc(g_bcs.ctx_ggtt, BCS_SW_CTX_ID, g_bcs.sw_counter);

    bool fw = xe_fw_gt_get();
    xe_mmio_w32(BCS_EXECLIST_SQ_LO0, (u32)(desc & 0xFFFFFFFFU));
    xe_mmio_w32(BCS_EXECLIST_SQ_HI0, (u32)(desc >> 32));
    xe_mmio_w32(BCS_EXECLIST_SQ_LO1, 0U);
    xe_mmio_w32(BCS_EXECLIST_SQ_HI1, 0U);
    xe_mmio_w32(BCS_EXECLIST_CONTROL, BCS_EL_CTRL_LOAD);
    if (fw) xe_fw_gt_put();

    /* Bounded poll on HWSP fence seqno */
    volatile u32 *fence_ptr = (volatile u32 *)((u8 *)phys_to_virt(g_bcs.hwsp_phys) + BCS_HWSP_FENCE_OFF);
    u64 t0 = timer_now_ns();
    u64 limit_ns = (u64)timeout_ms * 1000000ULL;
    for (;;) {
        __asm__ volatile("clflush (%0); mfence" :: "r"((const void *)fence_ptr) : "memory");
        u32 got = *fence_ptr;
        if (got == fence_seq || (i32)(got - fence_seq) >= 0) {
            return true;
        }
        if (timer_now_ns() - t0 >= limit_ns) break;
        cpu_pause();
    }

    /* Capture failure diagnostics safely */
    if (xe_fw_gt_get()) {
        g_bcs.diag_head = xe_mmio_r32(BCS_RING_HEAD);
        g_bcs.diag_tail = xe_mmio_r32(BCS_RING_TAIL);
        g_bcs.diag_acthd = xe_mmio_r32(BCS_RING_ACTHD);
        g_bcs.diag_status = xe_mmio_r32(BCS_EXECLIST_STATUS_LO);
        g_bcs.diag_guc = xe_mmio_r32(XE_REG_GUC_STATUS);
        xe_fw_gt_put();
    }
    return false;
}

static bool alloc_page_array(u64 *out, usize count) {
    for (usize i = 0; i < count; i++) {
        u64 pa = pmm_alloc_zero();
        if (!pa) {
            for (usize j = 0; j < i; j++) { pmm_free_frame(out[j]); out[j] = 0; }
            return false;
        }
        xe_clflush_range(phys_to_virt(pa), PAGE_SIZE);
        out[i] = pa;
    }
    return true;
}

static bool resolve_surf_ex(u32 surf_id, u32 owner_pid, u64 *out_va, u32 *out_w,
                            u32 *out_h, u32 *out_pitch, const XeUserSurf **out_user) {
    if (out_user) *out_user = NULL;
    if (surf_id == OLIVE_GPU_SURF_FB0 && g_bcs.has_fb0) {
        *out_va = XE_PPGTT_FB0_VA; *out_w = g_bcs.fb_w; *out_h = g_bcs.fb_h; *out_pitch = g_bcs.fb_pitch;
        return true;
    }
    if (surf_id == OLIVE_GPU_SURF_FB1 && g_bcs.has_fb1) {
        *out_va = XE_PPGTT_FB1_VA; *out_w = g_bcs.fb_w; *out_h = g_bcs.fb_h; *out_pitch = g_bcs.fb_pitch;
        return true;
    }
    if (surf_id == OLIVE_GPU_SURF_BENCH && g_bcs.bencha_pages) {
        *out_va = XE_PPGTT_BENCHA_VA; *out_w = BCS_BENCH_W; *out_h = BCS_BENCH_H; *out_pitch = BCS_BENCH_W * 4U;
        return true;
    }
    if (surf_id >= OLIVE_GPU_SURF_USER_BASE &&
        surf_id < OLIVE_GPU_SURF_USER_BASE + OLIVE_GPU_SURF_USER_MAX) {
        u32 idx = surf_id - OLIVE_GPU_SURF_USER_BASE;
        const XeUserSurf *u = &g_bcs.user_surfs[idx];
        if (!u->used || !u->vmo) return false;
        if (owner_pid != 0U && u->owner_pid != owner_pid) return false;
        *out_va = u->ppgtt_va;
        *out_w = u->width;
        *out_h = u->height;
        *out_pitch = u->pitch_bytes;
        if (out_user) *out_user = u;
        return true;
    }
    return false;
}

/* --------------------------------------------------------------------------
 * Public Internal API
 * -------------------------------------------------------------------------- */
bool xe_bcs_selftest(void) {
    /* 1. Gen12 LRC descriptor encoding */
    u64 d = xe_bcs_encode_lrc_desc(0x05100000U | 0xFFFU, 7U, 3U);
    if ((d & 0xFFFFF000U) != 0x05100000U) return false;
    if ((d & 1ULL) == 0 || ((d >> 3) & 3ULL) != 3ULL) return false;
    if (((d >> 37) & 0x7FFULL) != 7ULL) return false;
    if (((d >> 55) & 0x3FULL) != 3ULL) return false;
    if (((d >> 61) & 7ULL) != BCS_COPY_ENGINE_CLASS) return false;

    /* 2. LRC Page 1 builder (exact gen12_xcs_offsets layout) */
    u32 page1[1024];
    usize tslot = xe_bcs_build_lrc_page1(page1, 0x05010000U, BCS_RING_BYTES, 0x0000000123456000ULL);
    if (page1[0] != MI_NOOP) return false;
    if (page1[1] != lri_cmd(13)) return false;
    if (page1[tslot - 1] != BCS_RING_TAIL) return false;
    if (page1[tslot] != 0U) return false;
    if (page1[tslot + 2] != 0x05010000U) return false;

    /* 3. XY_COLOR_BLT packet */
    u32 cs[16];
    if (xe_bcs_emit_color_blt(cs, 0x14000000ULL, 256U, 0, 0, 64, 64, 0xFFA8C66CU) != 7U) return false;
    if (cs[0] != (XY_COLOR_BLT_CMD | BLT_WRITE_RGBA | 5U)) return false;
    if (cs[1] != (BLT_DEPTH_32 | BLT_ROP_COLOR_COPY | 256U)) return false;
    if (cs[6] != 0xFFA8C66CU) return false;

    /* 4. XY_FAST_COPY_BLT packet */
    if (xe_bcs_emit_fast_copy(cs, 0x14010000ULL, 256U, 0, 0, 64, 64, 0x14000000ULL, 256U, 0, 0) != 10U) {
        return false;
    }
    if (cs[0] != (XY_FAST_COPY_BLT_CMD | 8U)) return false;
    if (cs[8] != 0x14000000U || cs[9] != 0U) return false;

    /* 5. MI_FLUSH_DW packet (with & without TLB invalidate) */
    if (xe_bcs_emit_flush_dw(cs, 0x05000100U, 42U, false) != 5U) return false;
    if (cs[0] != (MI_FLUSH_DW | MI_FLUSH_DW_OP_STOREDW | 3U)) return false;
    if (cs[1] != (0x05000100U | MI_FLUSH_DW_USE_GTT)) return false;
    if (cs[3] != 42U) return false;
    if (xe_bcs_emit_flush_dw(cs, 0x05000100U, 43U, true) != 5U) return false;
    if ((cs[0] & MI_FLUSH_DW_TLB_INVAL) == 0U) return false;

    /* 6. Batched fill + copy packet sequence */
    u32 bcs_batch[17];
    usize bn = 0;
    bn += xe_bcs_emit_color_blt(bcs_batch + bn, 0x20000000ULL, 5120U, 0, 0, 128, 64, 0xFF112233U);
    bn += xe_bcs_emit_fast_copy(bcs_batch + bn, 0x10000000ULL, 5120U, 10, 20, 138, 84,
                                0x20000000ULL, 5120U, 0, 0);
    if (bn != 17U || bcs_batch[7] != (XY_FAST_COPY_BLT_CMD | 8U)) return false;

    /* 7. User surface validation (alignment, scanout stride, bounds, overflow) */
    OliveGpuSurfReg sr;
    memset(&sr, 0, sizeof(sr));
    sr.byte_offset = 16384U; sr.width = 1280U; sr.height = 720U;
    sr.pitch_bytes = 1280U * 4U; sr.flags = OLIVE_GPU_SURF_FLAG_SCANOUT;
    u32 fp = 0, np = 0;
    if (!xe_bcs_validate_surf_reg(&sr, 1000U, &fp, &np) || fp != 4U || np != 900U) return false;
    sr.byte_offset = 123U; /* unaligned */
    if (xe_bcs_validate_surf_reg(&sr, 1000U, &fp, &np)) return false;
    sr.byte_offset = 0U; sr.pitch_bytes = 1281U * 4U; /* not 64-byte aligned for scanout */
    if (xe_bcs_validate_surf_reg(&sr, 1000U, &fp, &np)) return false;
    sr.pitch_bytes = 1280U * 4U;
    if (xe_bcs_validate_surf_reg(&sr, 800U, &fp, &np)) return false; /* exceeds VMO */

    /* 8. Hardware zero-pages geometry (1024 px * chunk_pages rows at pitch 4096 = exact bytes) */
    if (xe_bcs_emit_color_blt(cs, XE_PPGTT_ZERO_VA, PAGE_SIZE, 0, 0, 1024U, 64U, 0U) != 7U) return false;
    if (cs[3] != ((64U << 16) | 1024U) || cs[6] != 0U) return false;

    return true;
}

void xe_bcs_init(const OliveFramebuffer *fb, u32 surf0_ggtt,
                 const u64 *fb1_pages, usize fb1_count) {
    memset(&g_bcs, 0, sizeof(g_bcs));
    spin_init(&g_bcs.lock);
    g_bcs.diag_state = "init";

    g_bcs.pml4_phys = pmm_alloc_zero();
    g_bcs.hwsp_phys = pmm_alloc_zero();
    if (!g_bcs.pml4_phys || !g_bcs.hwsp_phys) { g_bcs.diag_state = "nomem"; return; }
    xe_clflush_range(phys_to_virt(g_bcs.pml4_phys), PAGE_SIZE);
    xe_clflush_range(phys_to_virt(g_bcs.hwsp_phys), PAGE_SIZE);

    if (!alloc_page_array(g_bcs.ring_pages, BCS_RING_PAGES) ||
        !alloc_page_array(g_bcs.lrc_pages, BCS_LRC_PAGES) ||
        !alloc_page_array(g_bcs.testa_pages, BCS_TEST_PAGES) ||
        !alloc_page_array(g_bcs.testb_pages, BCS_TEST_PAGES)) {
        g_bcs.diag_state = "nomem";
        return;
    }

    usize hwsp_pte = xe_ggtt_alloc(1, 16);
    usize ring_pte = xe_ggtt_alloc(BCS_RING_PAGES, 16);
    usize ctx_pte  = xe_ggtt_alloc(BCS_LRC_PAGES, 16);
    if (!hwsp_pte || !ring_pte || !ctx_pte) { g_bcs.diag_state = "ggtt"; return; }

    g_bcs.hwsp_ggtt = (u32)(hwsp_pte * PAGE_SIZE);
    g_bcs.ring_ggtt = (u32)(ring_pte * PAGE_SIZE);
    g_bcs.ctx_ggtt  = (u32)(ctx_pte * PAGE_SIZE);

    xe_ggtt_map_pages(hwsp_pte, &g_bcs.hwsp_phys, 1);
    xe_ggtt_map_pages(ring_pte, g_bcs.ring_pages, BCS_RING_PAGES);
    xe_ggtt_map_pages(ctx_pte, g_bcs.lrc_pages, BCS_LRC_PAGES);

    /* Map scratch test surfaces into 48-bit PPGTT */
    if (!ppgtt_map_pages(XE_PPGTT_TESTA_VA, g_bcs.testa_pages, BCS_TEST_PAGES) ||
        !ppgtt_map_pages(XE_PPGTT_TESTB_VA, g_bcs.testb_pages, BCS_TEST_PAGES)) {
        g_bcs.diag_state = "ppgtt";
        return;
    }

    /* Map FB0 (from live GGTT PTEs) and FB1 (if available) into PPGTT */
    if (fb && fb->width > 0 && fb->height > 0 && fb->pixels_per_scanline > 0) {
        g_bcs.fb_w = fb->width;
        g_bcs.fb_h = fb->height;
        g_bcs.fb_pitch = fb->pixels_per_scanline * 4U;
        usize fb_pages = (usize)(ALIGN_UP((u64)fb->height * (u64)g_bcs.fb_pitch, PAGE_SIZE) / PAGE_SIZE);
        if (fb_pages > 0 && fb_pages <= 8192U) {
            bool ok0 = true;
            usize s0_pte = (usize)(surf0_ggtt / PAGE_SIZE);
            for (usize i = 0; i < fb_pages; i++) {
                u64 pte = xe_ggtt_read_pte(s0_pte + i);
                if (!(pte & 1ULL)) { ok0 = false; break; }
                if (!ppgtt_map_page(XE_PPGTT_FB0_VA + (u64)i * PAGE_SIZE, pte & XE_PPGTT_ADDR_MASK)) {
                    ok0 = false; break;
                }
            }
            g_bcs.has_fb0 = ok0;
            if (fb1_pages && fb1_count == fb_pages) {
                g_bcs.has_fb1 = ppgtt_map_pages(XE_PPGTT_FB1_VA, fb1_pages, fb1_count);
            }
        }
    }

    /* Allocate 1 MiB A/B benchmark surfaces */
    g_bcs.bencha_pages = (u64 *)kzalloc(BCS_BENCH_PAGES * sizeof(u64));
    g_bcs.benchb_pages = (u64 *)kzalloc(BCS_BENCH_PAGES * sizeof(u64));
    bool bench_ok = false;
    if (g_bcs.bencha_pages && g_bcs.benchb_pages &&
        alloc_page_array(g_bcs.bencha_pages, BCS_BENCH_PAGES) &&
        alloc_page_array(g_bcs.benchb_pages, BCS_BENCH_PAGES)) {
        if (ppgtt_map_pages(XE_PPGTT_BENCHA_VA, g_bcs.bencha_pages, BCS_BENCH_PAGES) &&
            ppgtt_map_pages(XE_PPGTT_BENCHB_VA, g_bcs.benchb_pages, BCS_BENCH_PAGES)) {
            bench_ok = true;
        }
    }
    if (!bench_ok) {
        if (g_bcs.bencha_pages) {
            for (u32 i = 0; i < BCS_BENCH_PAGES; i++) if (g_bcs.bencha_pages[i]) pmm_free_frame(g_bcs.bencha_pages[i]);
            kfree(g_bcs.bencha_pages);
            g_bcs.bencha_pages = NULL;
        }
        if (g_bcs.benchb_pages) {
            for (u32 i = 0; i < BCS_BENCH_PAGES; i++) if (g_bcs.benchb_pages[i]) pmm_free_frame(g_bcs.benchb_pages[i]);
            kfree(g_bcs.benchb_pages);
            g_bcs.benchb_pages = NULL;
        }
    }

    /* Build Gen12 XCS LRC Page 1 and flush */
    u32 *reg = (u32 *)phys_to_virt(g_bcs.lrc_pages[1]);
    g_bcs.tail_slot = xe_bcs_build_lrc_page1(reg, g_bcs.ring_ggtt, BCS_RING_BYTES, g_bcs.pml4_phys);
    xe_clflush_range(reg, PAGE_SIZE);

    /* Enable Execlist submission mode on BCS0 & set HWSP PGA */
    if (!xe_fw_gt_get()) { g_bcs.diag_state = "fw"; return; }
    g_bcs.diag_guc = xe_mmio_r32(XE_REG_GUC_STATUS);
    xe_mmio_w32(BCS_RING_MODE_GEN7, BCS_GFX_RUN_LIST_ENABLE);
    xe_mmio_w32(BCS_RING_HWS_PGA, g_bcs.hwsp_ggtt);
    (void)xe_mmio_r32(BCS_RING_HWS_PGA);
    xe_fw_gt_put();

    g_bcs.initialized = true;

    /* Run real hardware smoke test: fill TESTA + fast-copy TESTB<-TESTA + fence */
    u32 cmds[17];
    const u32 test_color = 0xFFA8C66CU;
    usize n = 0;
    n += xe_bcs_emit_color_blt(cmds + n, XE_PPGTT_TESTA_VA, BCS_TEST_W * 4U,
                               0, 0, BCS_TEST_W, BCS_TEST_H, test_color);
    n += xe_bcs_emit_fast_copy(cmds + n, XE_PPGTT_TESTB_VA, BCS_TEST_W * 4U,
                               0, 0, BCS_TEST_W, BCS_TEST_H,
                               XE_PPGTT_TESTA_VA, BCS_TEST_W * 4U, 0, 0);

    if (!bcs_submit_locked(cmds, n, 30)) {
        g_bcs.diag_state = "tout";
        kprintf("[GPU]  BCS0 smoke test timeout (head=0x%x tail=0x%x act=0x%x st=0x%x guc=0x%x)\n",
                g_bcs.diag_head, g_bcs.diag_tail, g_bcs.diag_acthd, g_bcs.diag_status, g_bcs.diag_guc);
        return;
    }

    for (u32 i = 0; i < BCS_TEST_PAGES; i++) {
        xe_clflush_range(phys_to_virt(g_bcs.testa_pages[i]), PAGE_SIZE);
        xe_clflush_range(phys_to_virt(g_bcs.testb_pages[i]), PAGE_SIZE);
    }
    const u32 *ta0 = (const u32 *)phys_to_virt(g_bcs.testa_pages[0]);
    const u32 *taL = (const u32 *)phys_to_virt(g_bcs.testa_pages[BCS_TEST_PAGES - 1]);
    const u32 *tb0 = (const u32 *)phys_to_virt(g_bcs.testb_pages[0]);
    const u32 *tbL = (const u32 *)phys_to_virt(g_bcs.testb_pages[BCS_TEST_PAGES - 1]);
    if (ta0[0] != test_color || taL[1023] != test_color ||
        tb0[0] != test_color || tbL[1023] != test_color) {
        g_bcs.diag_state = "vrfy";
        kprintf("[GPU]  BCS0 pixel verify mismatch (a0=0x%x b0=0x%x)\n", ta0[0], tb0[0]);
        return;
    }

    g_bcs.ready = true;
    g_bcs.blit_count = 2;
    g_bcs.diag_state = "ok";
    kprintf("[GPU]  BCS0 Gen12 Execlist blitter online (48-bit PPGTT verified)\n");
}

bool xe_bcs_ready(void) { return g_bcs.ready; }
u64  xe_bcs_blit_count(void) { return g_bcs.blit_count; }
u64  xe_bcs_batch_count(void) { return g_bcs.batch_count; }
u64  xe_bcs_vmo_zero_pages(void) { return g_bcs.vmo_zero_pages; }
u32  xe_bcs_active_user_surfs(void) { return g_bcs.active_user_surfs; }
u32  xe_bcs_last_fill_mbs(void) { return g_bcs.last_fill_mbs; }
u32  xe_bcs_last_copy_mbs(void) { return g_bcs.last_copy_mbs; }

i64 xe_bcs_surf_reg(u32 owner_pid, VmoObj *vmo, const OliveGpuSurfReg *req, u32 *out_surf_id) {
    if (!g_bcs.ready && !intel_xe_has_plane2()) return OLIVE_ERR_NOTFOUND;
    if (!vmo || !req || !out_surf_id) return OLIVE_ERR_INVAL;
    u32 first_page = 0, need_pages = 0;
    if (!xe_bcs_validate_surf_reg(req, vmo->num_pages, &first_page, &need_pages)) {
        return OLIVE_ERR_INVAL;
    }

    u64 flags = spin_lock_irqsave(&g_bcs.lock);
    u32 slot_idx = OLIVE_GPU_SURF_USER_MAX;
    for (u32 i = 0; i < OLIVE_GPU_SURF_USER_MAX; i++) {
        if (!g_bcs.user_surfs[i].used) {
            slot_idx = i;
            break;
        }
    }
    if (slot_idx >= OLIVE_GPU_SURF_USER_MAX) {
        spin_unlock_irqrestore(&g_bcs.lock, flags);
        return OLIVE_ERR_FULL;
    }

    u64 ppgtt_va = XE_PPGTT_USER_BASE_VA + (u64)slot_idx * XE_PPGTT_USER_STRIDE;
    if (g_bcs.pml4_phys != 0ULL) {
        if (!ppgtt_map_pages(ppgtt_va, vmo->frames + first_page, need_pages)) {
            ppgtt_unmap_pages(ppgtt_va, need_pages);
            spin_unlock_irqrestore(&g_bcs.lock, flags);
            return OLIVE_ERR_NOMEM;
        }
        g_bcs.tlb_inval_pending = true;
    }

    cap_obj_ref(&vmo->header);
    XeUserSurf *u = &g_bcs.user_surfs[slot_idx];
    u->used = true;
    u->owner_pid = owner_pid;
    u->vmo = vmo;
    u->ppgtt_va = ppgtt_va;
    u->first_page = first_page;
    u->page_count = need_pages;
    u->width = req->width;
    u->height = req->height;
    u->pitch_bytes = req->pitch_bytes;
    u->flags = req->flags;
    g_bcs.active_user_surfs++;
    *out_surf_id = OLIVE_GPU_SURF_USER_BASE + slot_idx;
    spin_unlock_irqrestore(&g_bcs.lock, flags);
    return OLIVE_OK;
}

i64 xe_bcs_surf_unreg(u32 owner_pid, u32 surf_id) {
    if (surf_id < OLIVE_GPU_SURF_USER_BASE ||
        surf_id >= OLIVE_GPU_SURF_USER_BASE + OLIVE_GPU_SURF_USER_MAX) {
        return OLIVE_ERR_INVAL;
    }
    u32 idx = surf_id - OLIVE_GPU_SURF_USER_BASE;

    u64 flags = spin_lock_irqsave(&g_bcs.lock);
    XeUserSurf *u = &g_bcs.user_surfs[idx];
    if (!u->used) {
        spin_unlock_irqrestore(&g_bcs.lock, flags);
        return OLIVE_ERR_NOTFOUND;
    }
    if (owner_pid != 0U && u->owner_pid != owner_pid) {
        spin_unlock_irqrestore(&g_bcs.lock, flags);
        return OLIVE_ERR_ACCESS;
    }
    spin_unlock_irqrestore(&g_bcs.lock, flags);

    /* Ensure Display Engine Plane 2 stops scanning these frames before unmapping/unrefing */
    intel_xe_plane2_detach_surf(surf_id);

    VmoObj *drop = NULL;
    flags = spin_lock_irqsave(&g_bcs.lock);
    u = &g_bcs.user_surfs[idx];
    if (u->used && (owner_pid == 0U || u->owner_pid == owner_pid)) {
        if (g_bcs.pml4_phys != 0ULL) {
            ppgtt_unmap_pages(u->ppgtt_va, u->page_count);
            g_bcs.tlb_inval_pending = true;
        }
        drop = u->vmo;
        memset(u, 0, sizeof(*u));
        if (g_bcs.active_user_surfs > 0U) g_bcs.active_user_surfs--;
    }
    spin_unlock_irqrestore(&g_bcs.lock, flags);
    if (drop) cap_obj_unref(&drop->header);
    return OLIVE_OK;
}

void xe_bcs_on_process_exit(u32 pid) {
    if (pid == 0U) return;
    u32 to_drop[OLIVE_GPU_SURF_USER_MAX];
    u32 count = 0;

    u64 flags = spin_lock_irqsave(&g_bcs.lock);
    for (u32 i = 0; i < OLIVE_GPU_SURF_USER_MAX; i++) {
        if (g_bcs.user_surfs[i].used && g_bcs.user_surfs[i].owner_pid == pid) {
            to_drop[count++] = OLIVE_GPU_SURF_USER_BASE + i;
        }
    }
    spin_unlock_irqrestore(&g_bcs.lock, flags);

    for (u32 i = 0; i < count; i++) {
        (void)xe_bcs_surf_unreg(pid, to_drop[i]);
    }
}

bool xe_bcs_lookup_user_surf_pages(u32 surf_id, u32 owner_pid, VmoObj **out_vmo,
                                   u32 *out_first_page, u32 *out_page_count,
                                   u32 *out_w, u32 *out_h, u32 *out_pitch) {
    if (surf_id < OLIVE_GPU_SURF_USER_BASE ||
        surf_id >= OLIVE_GPU_SURF_USER_BASE + OLIVE_GPU_SURF_USER_MAX) {
        return false;
    }
    u32 idx = surf_id - OLIVE_GPU_SURF_USER_BASE;
    u64 flags = spin_lock_irqsave(&g_bcs.lock);
    XeUserSurf *u = &g_bcs.user_surfs[idx];
    if (!u->used || !u->vmo || (owner_pid != 0U && u->owner_pid != owner_pid)) {
        spin_unlock_irqrestore(&g_bcs.lock, flags);
        return false;
    }
    if (out_vmo) {
        cap_obj_ref(&u->vmo->header);
        *out_vmo = u->vmo;
    }
    if (out_first_page) *out_first_page = u->first_page;
    if (out_page_count) *out_page_count = u->page_count;
    if (out_w) *out_w = u->width;
    if (out_h) *out_h = u->height;
    if (out_pitch) *out_pitch = u->pitch_bytes;
    spin_unlock_irqrestore(&g_bcs.lock, flags);
    return true;
}

i64 xe_bcs_fill(const OliveGpuBlitReq *req) {
    if (!g_bcs.ready || !req || req->width == 0 || req->height == 0) return OLIVE_ERR_NOTFOUND;
    u64 flags = spin_lock_irqsave(&g_bcs.lock);
    u64 dst_va = 0; u32 dw = 0, dh = 0, dp = 0;
    const XeUserSurf *du = NULL;
    if (!resolve_surf_ex(req->dst_surf, 0U, &dst_va, &dw, &dh, &dp, &du) ||
        req->dst_x >= dw || req->dst_y >= dh ||
        req->width > dw - req->dst_x || req->height > dh - req->dst_y) {
        spin_unlock_irqrestore(&g_bcs.lock, flags);
        return OLIVE_ERR_INVAL;
    }
    u32 cmds[7];
    usize n = xe_bcs_emit_color_blt(cmds, dst_va, dp, req->dst_x, req->dst_y,
                                    req->dst_x + req->width, req->dst_y + req->height,
                                    req->color_argb);
    bool ok = bcs_submit_locked(cmds, n, 25);
    if (ok) {
        if (du) bcs_clflush_surf_rows(du, req->dst_y, req->height);
        g_bcs.blit_count++;
    }
    spin_unlock_irqrestore(&g_bcs.lock, flags);
    return ok ? OLIVE_OK : OLIVE_ERR_AGAIN;
}

i64 xe_bcs_copy(const OliveGpuBlitReq *req) {
    if (!g_bcs.ready || !req || req->width == 0 || req->height == 0) return OLIVE_ERR_NOTFOUND;
    u64 flags = spin_lock_irqsave(&g_bcs.lock);
    u64 dst_va = 0, src_va = 0; u32 dw = 0, dh = 0, dp = 0, sw = 0, sh = 0, sp = 0;
    const XeUserSurf *du = NULL, *su = NULL;
    if (!resolve_surf_ex(req->dst_surf, 0U, &dst_va, &dw, &dh, &dp, &du) ||
        !resolve_surf_ex(req->src_surf, 0U, &src_va, &sw, &sh, &sp, &su) ||
        req->dst_x >= dw || req->dst_y >= dh ||
        req->width > dw - req->dst_x || req->height > dh - req->dst_y ||
        req->src_x >= sw || req->src_y >= sh ||
        req->width > sw - req->src_x || req->height > sh - req->src_y) {
        spin_unlock_irqrestore(&g_bcs.lock, flags);
        return OLIVE_ERR_INVAL;
    }
    if (su) bcs_clflush_surf_rows(su, req->src_y, req->height);
    u32 cmds[10];
    usize n = xe_bcs_emit_fast_copy(cmds, dst_va, dp, req->dst_x, req->dst_y,
                                    req->dst_x + req->width, req->dst_y + req->height,
                                    src_va, sp, req->src_x, req->src_y);
    bool ok = bcs_submit_locked(cmds, n, 25);
    if (ok) {
        if (du) bcs_clflush_surf_rows(du, req->dst_y, req->height);
        g_bcs.blit_count++;
    }
    spin_unlock_irqrestore(&g_bcs.lock, flags);
    return ok ? OLIVE_OK : OLIVE_ERR_AGAIN;
}

i64 xe_bcs_batch(u32 owner_pid, const OliveGpuBlitBatch *batch) {
    if (!g_bcs.ready) return OLIVE_ERR_NOTFOUND;
    if (!batch || batch->count == 0U || batch->count > OLIVE_GPU_BATCH_MAX) return OLIVE_ERR_INVAL;

    u32 *cmds = (u32 *)kmalloc(OLIVE_GPU_BATCH_MAX * 10U * sizeof(u32));
    if (!cmds) return OLIVE_ERR_NOMEM;

    const XeUserSurf *inval_dst[OLIVE_GPU_BATCH_MAX];
    u32 inval_y[OLIVE_GPU_BATCH_MAX];
    u32 inval_h[OLIVE_GPU_BATCH_MAX];
    u32 inval_n = 0;
    usize dw_total = 0;
    bool flush_src = (batch->flags & OLIVE_GPU_BATCH_FLUSH_SRC) != 0U;
    bool inval_dst_flag = (batch->flags & OLIVE_GPU_BATCH_INVAL_DST) != 0U;

    u64 flags = spin_lock_irqsave(&g_bcs.lock);
    for (u32 i = 0; i < batch->count; i++) {
        const OliveGpuBlitOp *op = &batch->ops[i];
        if (op->width == 0U || op->height == 0U) {
            spin_unlock_irqrestore(&g_bcs.lock, flags);
            kfree(cmds);
            return OLIVE_ERR_INVAL;
        }
        u64 dst_va = 0; u32 dw = 0, dh = 0, dp = 0;
        const XeUserSurf *du = NULL;
        if (!resolve_surf_ex(op->dst_surf, owner_pid, &dst_va, &dw, &dh, &dp, &du) ||
            op->dst_x >= dw || op->dst_y >= dh ||
            op->width > dw - op->dst_x || op->height > dh - op->dst_y) {
            spin_unlock_irqrestore(&g_bcs.lock, flags);
            kfree(cmds);
            return OLIVE_ERR_INVAL;
        }
        if (op->op == OLIVE_GPU_BLIT_OP_FILL) {
            dw_total += xe_bcs_emit_color_blt(cmds + dw_total, dst_va, dp,
                                              op->dst_x, op->dst_y,
                                              op->dst_x + op->width, op->dst_y + op->height,
                                              op->color_argb);
        } else if (op->op == OLIVE_GPU_BLIT_OP_COPY) {
            u64 src_va = 0; u32 sw = 0, sh = 0, sp = 0;
            const XeUserSurf *su = NULL;
            if (!resolve_surf_ex(op->src_surf, owner_pid, &src_va, &sw, &sh, &sp, &su) ||
                op->src_x >= sw || op->src_y >= sh ||
                op->width > sw - op->src_x || op->height > sh - op->src_y) {
                spin_unlock_irqrestore(&g_bcs.lock, flags);
                kfree(cmds);
                return OLIVE_ERR_INVAL;
            }
            if (flush_src && su) bcs_clflush_surf_rows(su, op->src_y, op->height);
            dw_total += xe_bcs_emit_fast_copy(cmds + dw_total, dst_va, dp,
                                              op->dst_x, op->dst_y,
                                              op->dst_x + op->width, op->dst_y + op->height,
                                              src_va, sp, op->src_x, op->src_y);
        } else {
            spin_unlock_irqrestore(&g_bcs.lock, flags);
            kfree(cmds);
            return OLIVE_ERR_INVAL;
        }
        if (inval_dst_flag && du) {
            inval_dst[inval_n] = du;
            inval_y[inval_n] = op->dst_y;
            inval_h[inval_n] = op->height;
            inval_n++;
        }
    }

    bool ok = bcs_submit_locked(cmds, dw_total, 40);
    if (ok) {
        for (u32 i = 0; i < inval_n; i++) {
            bcs_clflush_surf_rows(inval_dst[i], inval_y[i], inval_h[i]);
        }
        g_bcs.blit_count += batch->count;
        g_bcs.batch_count++;
    }
    spin_unlock_irqrestore(&g_bcs.lock, flags);
    kfree(cmds);
    return ok ? OLIVE_OK : OLIVE_ERR_AGAIN;
}

bool xe_bcs_zero_pages(const u64 *frames, usize count) {
    if (!g_bcs.ready || !frames || count < 64U) return false;
    u64 flags = spin_lock_irqsave(&g_bcs.lock);
    usize done = 0;
    while (done < count) {
        usize n = count - done;
        if (n > XE_PPGTT_ZERO_MAX_PAGES) n = XE_PPGTT_ZERO_MAX_PAGES;
        if (!ppgtt_map_pages(XE_PPGTT_ZERO_VA, frames + done, n)) {
            ppgtt_unmap_pages(XE_PPGTT_ZERO_VA, n);
            spin_unlock_irqrestore(&g_bcs.lock, flags);
            return false;
        }
        g_bcs.tlb_inval_pending = true;
        u32 cmds[7];
        usize dws = xe_bcs_emit_color_blt(cmds, XE_PPGTT_ZERO_VA, PAGE_SIZE,
                                          0U, 0U, 1024U, (u32)n, 0x00000000U);
        bool ok = bcs_submit_locked(cmds, dws, 40);
        ppgtt_unmap_pages(XE_PPGTT_ZERO_VA, n);
        g_bcs.tlb_inval_pending = true;
        if (!ok) {
            spin_unlock_irqrestore(&g_bcs.lock, flags);
            return false;
        }
        for (usize i = 0; i < n; i++) {
            xe_clflush_range(phys_to_virt(frames[done + i]), PAGE_SIZE);
        }
        g_bcs.vmo_zero_pages += n;
        g_bcs.blit_count++;
        done += n;
    }
    spin_unlock_irqrestore(&g_bcs.lock, flags);
    return true;
}

i64 xe_bcs_bench(OliveGpuBenchResult *out) {
    if (!out) return OLIVE_ERR_INVAL;
    memset(out, 0, sizeof(*out));
    out->bytes_per_op = BCS_BENCH_BYTES;

    if (g_bcs.ready && g_bcs.bencha_pages && g_bcs.benchb_pages) {
        const u32 iters = 32U;
        const u32 pat = 0xFF7CA854U;
        u32 cmds[10];

        u64 t0 = timer_now_ns();
        for (u32 i = 0; i < iters; i++) {
            u64 flags = spin_lock_irqsave(&g_bcs.lock);
            usize n = xe_bcs_emit_color_blt(cmds, XE_PPGTT_BENCHA_VA, BCS_BENCH_W * 4U,
                                            0, 0, BCS_BENCH_W, BCS_BENCH_H, pat);
            bool ok = bcs_submit_locked(cmds, n, 40);
            if (ok) g_bcs.blit_count++;
            spin_unlock_irqrestore(&g_bcs.lock, flags);
            if (!ok) return OLIVE_ERR_AGAIN;
        }
        u64 fill_ns = timer_now_ns() - t0;

        t0 = timer_now_ns();
        for (u32 i = 0; i < iters; i++) {
            u64 flags = spin_lock_irqsave(&g_bcs.lock);
            usize n = xe_bcs_emit_fast_copy(cmds, XE_PPGTT_BENCHB_VA, BCS_BENCH_W * 4U,
                                            0, 0, BCS_BENCH_W, BCS_BENCH_H,
                                            XE_PPGTT_BENCHA_VA, BCS_BENCH_W * 4U, 0, 0);
            bool ok = bcs_submit_locked(cmds, n, 40);
            if (ok) g_bcs.blit_count++;
            spin_unlock_irqrestore(&g_bcs.lock, flags);
            if (!ok) return OLIVE_ERR_AGAIN;
        }
        u64 copy_ns = timer_now_ns() - t0;

        xe_clflush_range(phys_to_virt(g_bcs.benchb_pages[0]), 64);
        xe_clflush_range(phys_to_virt(g_bcs.benchb_pages[BCS_BENCH_PAGES - 1]), PAGE_SIZE);
        const u32 *b0 = (const u32 *)phys_to_virt(g_bcs.benchb_pages[0]);
        const u32 *bL = (const u32 *)phys_to_virt(g_bcs.benchb_pages[BCS_BENCH_PAGES - 1]);
        bool verified = (b0[0] == pat && bL[1023] == pat);

        u64 fill_us = fill_ns / 1000ULL; if (fill_us == 0) fill_us = 1;
        u64 copy_us = copy_ns / 1000ULL; if (copy_us == 0) copy_us = 1;
        u64 total_b = (u64)BCS_BENCH_BYTES * (u64)iters;
        u32 fill_mbs = (u32)((total_b * 1000000ULL) / (fill_us * 1048576ULL));
        u32 copy_mbs = (u32)((total_b * 1000000ULL) / (copy_us * 1048576ULL));

        u64 flags = spin_lock_irqsave(&g_bcs.lock);
        g_bcs.last_fill_mbs = fill_mbs;
        g_bcs.last_copy_mbs = copy_mbs;
        spin_unlock_irqrestore(&g_bcs.lock, flags);

        out->hw_engine = 1U;
        out->iterations = iters;
        out->fill_us = (u32)fill_us;
        out->copy_us = (u32)copy_us;
        out->fill_mb_s = fill_mbs;
        out->copy_mb_s = copy_mbs;
        out->verified = verified ? 1U : 0U;
        return OLIVE_OK;
    }

    /* CPU 64-bit integer software fallback (used in QEMU & non-BCS systems) */
    const u32 iters = 8U;
    const u32 pat32 = 0xFF7CA854U;
    const u64 pat64 = ((u64)pat32 << 32) | (u64)pat32;
    u64 *pa_arr = (u64 *)kzalloc(BCS_BENCH_PAGES * sizeof(u64));
    u64 *pb_arr = (u64 *)kzalloc(BCS_BENCH_PAGES * sizeof(u64));
    if (!pa_arr || !pb_arr) {
        if (pa_arr) kfree(pa_arr);
        if (pb_arr) kfree(pb_arr);
        return OLIVE_ERR_NOMEM;
    }
    if (!alloc_page_array(pa_arr, BCS_BENCH_PAGES) || !alloc_page_array(pb_arr, BCS_BENCH_PAGES)) {
        for (usize i = 0; i < BCS_BENCH_PAGES; i++) {
            if (pa_arr[i]) pmm_free_frame(pa_arr[i]);
            if (pb_arr[i]) pmm_free_frame(pb_arr[i]);
        }
        kfree(pa_arr);
        kfree(pb_arr);
        return OLIVE_ERR_NOMEM;
    }

    u64 t0 = timer_now_ns();
    for (u32 it = 0; it < iters; it++) {
        for (usize p = 0; p < BCS_BENCH_PAGES; p++) {
            u64 *dst = (u64 *)phys_to_virt(pa_arr[p]);
            for (usize k = 0; k < PAGE_SIZE / 8U; k++) dst[k] = pat64;
        }
    }
    u64 fill_ns = timer_now_ns() - t0;

    t0 = timer_now_ns();
    for (u32 it = 0; it < iters; it++) {
        for (usize p = 0; p < BCS_BENCH_PAGES; p++) {
            memcpy(phys_to_virt(pb_arr[p]), phys_to_virt(pa_arr[p]), PAGE_SIZE);
        }
    }
    u64 copy_ns = timer_now_ns() - t0;

    const u32 *b0 = (const u32 *)phys_to_virt(pb_arr[0]);
    const u32 *bL = (const u32 *)phys_to_virt(pb_arr[BCS_BENCH_PAGES - 1]);
    bool verified = (b0[0] == pat32 && bL[1023] == pat32);

    for (usize i = 0; i < BCS_BENCH_PAGES; i++) {
        pmm_free_frame(pa_arr[i]);
        pmm_free_frame(pb_arr[i]);
    }
    kfree(pa_arr);
    kfree(pb_arr);

    u64 fill_us = fill_ns / 1000ULL; if (fill_us == 0) fill_us = 1;
    u64 copy_us = copy_ns / 1000ULL; if (copy_us == 0) copy_us = 1;
    u64 total_b = (u64)BCS_BENCH_BYTES * (u64)iters;
    u32 fill_mbs = (u32)((total_b * 1000000ULL) / (fill_us * 1048576ULL));
    u32 copy_mbs = (u32)((total_b * 1000000ULL) / (copy_us * 1048576ULL));

    g_bcs.last_fill_mbs = fill_mbs;
    g_bcs.last_copy_mbs = copy_mbs;

    out->hw_engine = 0U;
    out->iterations = iters;
    out->fill_us = (u32)fill_us;
    out->copy_us = (u32)copy_us;
    out->fill_mb_s = fill_mbs;
    out->copy_mb_s = copy_mbs;
    out->verified = verified ? 1U : 0U;
    return OLIVE_OK;
}

static void bcs_append(char *buf, usize *pos, usize cap, const char *s) {
    while (*s && *pos + 1 < cap) buf[(*pos)++] = *s++;
    if (cap) buf[*pos] = 0;
}

static void bcs_hex_c(char *buf, usize *pos, usize cap, u64 v) {
    static const char h[] = "0123456789abcdef";
    char tmp[16]; int n = 0;
    if (v == 0) tmp[n++] = '0';
    else while (v > 0) { tmp[n++] = h[v & 0xFU]; v >>= 4; }
    while (n > 0 && *pos + 1 < cap) buf[(*pos)++] = tmp[--n];
    if (cap) buf[*pos] = 0;
}

void xe_bcs_diag_text(char *buf, usize *pos, usize cap) {
    bcs_append(buf, pos, cap, "  BCS0:     ");
    bcs_append(buf, pos, cap, g_bcs.diag_state ? g_bcs.diag_state : "off");
    if (!g_bcs.ready && g_bcs.initialized) {
        bcs_append(buf, pos, cap, " h=");
        bcs_hex_c(buf, pos, cap, g_bcs.diag_head);
        bcs_append(buf, pos, cap, " st=");
        bcs_hex_c(buf, pos, cap, g_bcs.diag_status);
        bcs_append(buf, pos, cap, " g=");
        bcs_hex_c(buf, pos, cap, g_bcs.diag_guc);
    } else if (g_bcs.ready && g_bcs.last_copy_mbs > 0) {
        bcs_append(buf, pos, cap, " fill/copy ready");
    }
    if (g_bcs.batch_count > 0 || g_bcs.vmo_zero_pages > 0 || g_bcs.active_user_surfs > 0) {
        bcs_append(buf, pos, cap, " b=");
        bcs_hex_c(buf, pos, cap, g_bcs.batch_count);
        bcs_append(buf, pos, cap, " z=");
        bcs_hex_c(buf, pos, cap, g_bcs.vmo_zero_pages);
        bcs_append(buf, pos, cap, " s=");
        bcs_hex_c(buf, pos, cap, g_bcs.active_user_surfs);
    }
    bcs_append(buf, pos, cap, "\n");
}
