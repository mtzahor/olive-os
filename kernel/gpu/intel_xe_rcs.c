#include "gpu/intel_xe_internal.h"
#include "mm/pmm.h"
#include "time/timer.h"
#include "console/kprintf.h"
#include "sync/spinlock.h"
#include "arch/x86_64/cpu.h"
#include "lib/string.h"

/* --------------------------------------------------------------------------
 * Intel Gen12 RCS0 (Render/Compute Command Streamer) Execlist & GPGPU Constants
 * -------------------------------------------------------------------------- */
#define RCS0_BASE                  0x02000U
#define RCS_RING_TAIL              (RCS0_BASE + 0x030U)
#define RCS_RING_HEAD              (RCS0_BASE + 0x034U)
#define RCS_RING_START             (RCS0_BASE + 0x038U)
#define RCS_RING_CTL               (RCS0_BASE + 0x03CU)
#define RCS_RING_ACTHD             (RCS0_BASE + 0x074U)
#define RCS_RING_HWS_PGA           (RCS0_BASE + 0x080U)
#define RCS_EXECLIST_STATUS_LO     (RCS0_BASE + 0x234U)
#define RCS_RING_MODE_GEN7         (RCS0_BASE + 0x29CU)
#define RCS_EXECLIST_SQ_LO0        (RCS0_BASE + 0x510U)
#define RCS_EXECLIST_SQ_HI0        (RCS0_BASE + 0x514U)
#define RCS_EXECLIST_SQ_LO1        (RCS0_BASE + 0x518U)
#define RCS_EXECLIST_SQ_HI1        (RCS0_BASE + 0x51CU)
#define RCS_EXECLIST_CONTROL       (RCS0_BASE + 0x550U)

#define XE_REG_GUC_STATUS          0x00C000U

#define RCS_GFX_RUN_LIST_ENABLE    ((1U << 31) | (1U << 15))
#define RCS_EL_CTRL_LOAD           1U

#define MI_NOOP                    0x00000000U
#define MI_BATCH_BUFFER_END        (0x0AU << 23)
#define MI_STORE_DATA_IMM          (0x20U << 23)
#define MI_LOAD_REGISTER_IMM       (0x22U << 23)
#define MI_LRI_FORCE_POSTED        (1U << 12)
#define MI_LRI_LRM_CS_MMIO         (1U << 19)

/* Gen12 3D / GPGPU / PIPE_CONTROL Packets */
#define GFX_OP_PIPE_CONTROL_6      0x7A000004U /* (3<<29)|(3<<27)|(2<<24)|(6-2) */
#define PIPE_CTRL_CS_STALL         (1U << 20)
#define PIPE_CTRL_POST_SYNC_IMM    (1U << 14)
#define PIPE_CTRL_RT_FLUSH         (1U << 12)
#define PIPE_CTRL_DC_FLUSH         (1U << 5)
#define PIPE_CTRL_GGTT_IVB         (1U << 24)
#define PIPE_CTRL_CMD_INVAL        (1U << 29)

#define CMD_PIPELINE_SELECT_GPGPU  (0x69040000U | (3U << 8) | 1U)
#define CMD_STATE_BASE_ADDRESS_16  ((3U << 29) | (0U << 27) | (1U << 24) | (1U << 16) | 14U)
#define CMD_MEDIA_VFE_STATE_9      ((3U << 29) | (2U << 27) | (0U << 24) | (0U << 16) | 7U)
#define CMD_MEDIA_ID_LOAD_4        ((3U << 29) | (2U << 27) | (0U << 24) | (2U << 16) | 2U)
#define CMD_GPGPU_WALKER_15        ((3U << 29) | (2U << 27) | (1U << 24) | (5U << 16) | 13U)

#define XE_PPGTT_RCS_SCRATCH_VA    0x000019000000ULL
#define RCS_RING_PAGES             4U
#define RCS_RING_BYTES             (RCS_RING_PAGES * PAGE_SIZE)
#define RCS_LRC_PAGES              14U
#define RCS_HWSP_FENCE_OFF         0x120U
#define RCS_SW_CTX_ID              2U
#define RCS_RENDER_ENGINE_CLASS    0ULL
#define RCS_SMOKE_MAGIC            0x4F4C5652U /* "OLVR" */

/* --------------------------------------------------------------------------
 * Pure Command & Context Encoders (exercised by xe_rcs_selftest())
 * -------------------------------------------------------------------------- */
static u64 xe_rcs_encode_lrc_desc(u32 ctx_ggtt, u32 sw_ctx_id, u32 sw_counter) {
    u64 desc = (u64)(ctx_ggtt & 0xFFFFF000U);
    desc |= (1ULL << 0);
    desc |= (3ULL << 3);  /* 48-bit PPGTT */
    desc |= (1ULL << 5);  /* LLC/L3 */
    desc |= (1ULL << 8);  /* Privilege */
    desc |= ((u64)(sw_ctx_id & 0x7FFU) << 37);
    desc |= ((u64)(sw_counter & 0x3FU) << 55);
    desc |= (RCS_RENDER_ENGINE_CLASS << 61);
    return desc;
}

static inline u32 rcs_lri_cmd(u32 num_regs) {
    return MI_LOAD_REGISTER_IMM | MI_LRI_FORCE_POSTED | MI_LRI_LRM_CS_MMIO | (2U * num_regs - 1U);
}

static usize xe_rcs_build_lrc_page1(u32 *reg, u32 ring_ggtt, u32 ring_bytes, u64 pml4_phys) {
    memset(reg, 0, PAGE_SIZE);
    usize i = 0;

    reg[i++] = MI_NOOP;
    reg[i++] = rcs_lri_cmd(13);

    reg[i++] = RCS0_BASE + 0x244U; /* CTX_CONTEXT_CONTROL */
    reg[i++] = (0x0009U << 16) | 0x0009U; /* INHIBIT_SYN_CTX_SWITCH | RESTORE_INHIBIT */

    reg[i++] = RCS0_BASE + 0x034U; /* RING_HEAD */
    reg[i++] = 0U;

    reg[i++] = RCS0_BASE + 0x030U; /* RING_TAIL */
    usize tail_slot = i;
    reg[i++] = 0U;

    reg[i++] = RCS0_BASE + 0x038U; /* RING_START */
    reg[i++] = ring_ggtt & 0xFFFFF000U;

    reg[i++] = RCS0_BASE + 0x03CU; /* RING_CTL */
    reg[i++] = (ring_bytes - PAGE_SIZE) | 1U;

    reg[i++] = RCS0_BASE + 0x168U; reg[i++] = 0U;
    reg[i++] = RCS0_BASE + 0x140U; reg[i++] = 0U; /* BB_ADDR */
    reg[i++] = RCS0_BASE + 0x110U; reg[i++] = 0U;
    reg[i++] = RCS0_BASE + 0x11CU; reg[i++] = 0U;
    reg[i++] = RCS0_BASE + 0x114U; reg[i++] = 0U; /* SBB_ADDR */
    reg[i++] = RCS0_BASE + 0x118U; reg[i++] = 0U;
    reg[i++] = RCS0_BASE + 0x1C0U; reg[i++] = 0U;
    reg[i++] = RCS0_BASE + 0x1C4U; reg[i++] = 0U;

    for (int n = 0; n < 4; n++) reg[i++] = MI_NOOP;

    /* Block 2: 48-bit PPGTT PML4 stored in PDP0 (0x02270/0x02274) */
    reg[i++] = MI_NOOP;
    reg[i++] = rcs_lri_cmd(9);

    reg[i++] = RCS0_BASE + 0x3A8U; reg[i++] = 0U;
    reg[i++] = RCS0_BASE + 0x28CU; reg[i++] = 0U;
    reg[i++] = RCS0_BASE + 0x288U; reg[i++] = 0U;
    reg[i++] = RCS0_BASE + 0x284U; reg[i++] = 0U;
    reg[i++] = RCS0_BASE + 0x280U; reg[i++] = 0U;
    reg[i++] = RCS0_BASE + 0x27CU; reg[i++] = 0U;
    reg[i++] = RCS0_BASE + 0x278U; reg[i++] = 0U;
    reg[i++] = RCS0_BASE + 0x274U; reg[i++] = (u32)(pml4_phys >> 32);
    reg[i++] = RCS0_BASE + 0x270U; reg[i++] = (u32)(pml4_phys & 0xFFFFFFFFU);

    for (int n = 0; n < 12; n++) reg[i++] = MI_NOOP;
    reg[i++] = MI_BATCH_BUFFER_END;

    return tail_slot;
}

static usize xe_rcs_emit_store_data_imm(u32 *cs, u64 ppgtt_va, u32 val) {
    cs[0] = MI_STORE_DATA_IMM | 2U; /* 4 - 2 */
    cs[1] = (u32)(ppgtt_va & ~3ULL);
    cs[2] = (u32)(ppgtt_va >> 32);
    cs[3] = val;
    return 4U;
}

static usize xe_rcs_emit_pipe_control(u32 *cs, u32 fence_ggtt, u32 seqno) {
    cs[0] = GFX_OP_PIPE_CONTROL_6;
    cs[1] = PIPE_CTRL_CMD_INVAL | PIPE_CTRL_CS_STALL | PIPE_CTRL_POST_SYNC_IMM |
            PIPE_CTRL_RT_FLUSH | PIPE_CTRL_DC_FLUSH | PIPE_CTRL_GGTT_IVB;
    cs[2] = fence_ggtt & ~7U;
    cs[3] = 0U;
    cs[4] = seqno;
    cs[5] = 0U;
    return 6U;
}

static usize xe_rcs_emit_pipeline_select_gpgpu(u32 *cs) {
    cs[0] = CMD_PIPELINE_SELECT_GPGPU;
    return 1U;
}

static usize xe_rcs_emit_state_base_address(u32 *cs, u64 dyn_va, u64 instr_va, u64 surf_va) {
    memset(cs, 0, 16U * sizeof(u32));
    cs[0]  = CMD_STATE_BASE_ADDRESS_16;
    cs[4]  = (u32)(surf_va & 0xFFFFF000ULL) | 1U;
    cs[5]  = (u32)(surf_va >> 32);
    cs[6]  = (u32)(dyn_va & 0xFFFFF000ULL) | 1U;
    cs[7]  = (u32)(dyn_va >> 32);
    cs[10] = (u32)(instr_va & 0xFFFFF000ULL) | 1U;
    cs[11] = (u32)(instr_va >> 32);
    cs[12] = 0xFFFFF001U; /* Dynamic state buffer size = max */
    cs[15] = 0xFFFFF001U; /* Instruction buffer size = max */
    return 16U;
}

static usize xe_rcs_emit_media_vfe_state(u32 *cs, u32 max_threads, u32 urb_entries, u32 curbe_alloc) {
    memset(cs, 0, 9U * sizeof(u32));
    cs[0] = CMD_MEDIA_VFE_STATE_9;
    cs[3] = ((max_threads & 0xFFFFU) << 16) | (urb_entries & 0xFFFFU);
    cs[5] = (curbe_alloc & 0xFFFFU);
    return 9U;
}

static usize xe_rcs_emit_media_id_load(u32 *cs, u32 id_offset, u32 id_size) {
    cs[0] = CMD_MEDIA_ID_LOAD_4;
    cs[1] = 0U;
    cs[2] = id_size;
    cs[3] = id_offset & ~31U;
    return 4U;
}

static usize xe_rcs_emit_gpgpu_walker(u32 *cs, u32 simd_mode, u32 gx, u32 gy, u32 gz, u32 right_mask) {
    memset(cs, 0, 15U * sizeof(u32));
    cs[0]  = CMD_GPGPU_WALKER_15;
    cs[1]  = 0U; /* interface descriptor offset = 0 */
    cs[4]  = (simd_mode & 3U) << 30;
    cs[9]  = gx;
    cs[11] = gy;
    cs[12] = gz;
    cs[13] = right_mask;
    cs[14] = 0xFFFFFFFFU; /* bottom execution mask */
    return 15U;
}

/* --------------------------------------------------------------------------
 * Runtime State
 * -------------------------------------------------------------------------- */
typedef struct {
    Spinlock lock;
    bool initialized;
    bool ready;

    u32  hwsp_ggtt;
    u64  hwsp_phys;
    u32  ring_ggtt;
    u64  ring_pages[RCS_RING_PAGES];
    u32  ring_tail_bytes;
    u32  ctx_ggtt;
    u64  lrc_pages[RCS_LRC_PAGES];
    usize tail_slot;
    u64  scratch_phys;
    u32  sw_counter;
    u32  seqno;

    u64  submit_count;
    u32  last_ops_sec;

    const char *diag_state;
    u32  diag_head;
    u32  diag_tail;
    u32  diag_acthd;
    u32  diag_status;
    u32  diag_guc;
} XeRcsState;

static XeRcsState g_rcs = {
    .lock = SPINLOCK_INIT,
    .diag_state = "off",
};

static void rcs_ring_write_dw(u32 val) {
    u32 byte_off = g_rcs.ring_tail_bytes;
    u32 page_idx = byte_off / PAGE_SIZE;
    u32 page_off = byte_off & (PAGE_SIZE - 1U);
    u32 *p = (u32 *)((u8 *)phys_to_virt(g_rcs.ring_pages[page_idx]) + page_off);
    *p = val;
    g_rcs.ring_tail_bytes = (byte_off + 4U) & (RCS_RING_BYTES - 1U);
}

static bool rcs_submit_locked(const u32 *cmds, usize dword_count, u32 timeout_ms) {
    for (usize i = 0; i < dword_count; i++) rcs_ring_write_dw(cmds[i]);
    if (g_rcs.ring_tail_bytes & 4U) rcs_ring_write_dw(MI_NOOP);

    u32 fence_seq = ++g_rcs.seqno;
    u32 pc[6];
    xe_rcs_emit_pipe_control(pc, g_rcs.hwsp_ggtt + RCS_HWSP_FENCE_OFF, fence_seq);
    for (int i = 0; i < 6; i++) rcs_ring_write_dw(pc[i]);
    if (g_rcs.ring_tail_bytes & 4U) rcs_ring_write_dw(MI_NOOP);

    for (u32 i = 0; i < RCS_RING_PAGES; i++) {
        xe_clflush_range(phys_to_virt(g_rcs.ring_pages[i]), PAGE_SIZE);
    }

    u32 *reg = (u32 *)phys_to_virt(g_rcs.lrc_pages[1]);
    reg[g_rcs.tail_slot] = g_rcs.ring_tail_bytes;
    xe_clflush_range(&reg[g_rcs.tail_slot], 64);

    g_rcs.sw_counter = (g_rcs.sw_counter + 1U) & 0x3FU;
    if (g_rcs.sw_counter == 0) g_rcs.sw_counter = 1U;
    u64 desc = xe_rcs_encode_lrc_desc(g_rcs.ctx_ggtt, RCS_SW_CTX_ID, g_rcs.sw_counter);

    bool fw = xe_fw_gt_get();
    xe_mmio_w32(RCS_EXECLIST_SQ_LO0, (u32)(desc & 0xFFFFFFFFU));
    xe_mmio_w32(RCS_EXECLIST_SQ_HI0, (u32)(desc >> 32));
    xe_mmio_w32(RCS_EXECLIST_SQ_LO1, 0U);
    xe_mmio_w32(RCS_EXECLIST_SQ_HI1, 0U);
    xe_mmio_w32(RCS_EXECLIST_CONTROL, RCS_EL_CTRL_LOAD);
    if (fw) xe_fw_gt_put();

    volatile u32 *fence_ptr = (volatile u32 *)((u8 *)phys_to_virt(g_rcs.hwsp_phys) + RCS_HWSP_FENCE_OFF);
    u64 t0 = timer_now_ns();
    u64 limit_ns = (u64)timeout_ms * 1000000ULL;
    for (;;) {
        xe_clflush_range((void *)fence_ptr, 4);
        u32 got = *fence_ptr;
        if (got == fence_seq || (i32)(got - fence_seq) >= 0) {
            return true;
        }
        if (timer_now_ns() - t0 >= limit_ns) break;
        cpu_pause();
    }

    if (xe_fw_gt_get()) {
        g_rcs.diag_head = xe_mmio_r32(RCS_RING_HEAD);
        g_rcs.diag_tail = xe_mmio_r32(RCS_RING_TAIL);
        g_rcs.diag_acthd = xe_mmio_r32(RCS_RING_ACTHD);
        g_rcs.diag_status = xe_mmio_r32(RCS_EXECLIST_STATUS_LO);
        g_rcs.diag_guc = xe_mmio_r32(XE_REG_GUC_STATUS);
        xe_fw_gt_put();
    }
    return false;
}

/* --------------------------------------------------------------------------
 * Public Internal API
 * -------------------------------------------------------------------------- */
bool xe_rcs_selftest(void) {
    /* 1. RCS0 LRC descriptor (engine class = 0) */
    u64 d = xe_rcs_encode_lrc_desc(0x06200000U | 0xFFFU, 2U, 5U);
    if ((d & 0xFFFFF000U) != 0x06200000U) return false;
    if (((d >> 61) & 7ULL) != RCS_RENDER_ENGINE_CLASS) return false;
    if (((d >> 37) & 0x7FFULL) != 2ULL || ((d >> 55) & 0x3FULL) != 5ULL) return false;

    /* 2. LRC Page 1 builder */
    u32 page1[1024];
    usize tslot = xe_rcs_build_lrc_page1(page1, 0x06100000U, RCS_RING_BYTES, 0x0000000123456000ULL);
    if (page1[0] != MI_NOOP || page1[1] != rcs_lri_cmd(13)) return false;
    if (page1[tslot - 1] != RCS_RING_TAIL || page1[tslot + 2] != 0x06100000U) return false;

    /* 3. MI_STORE_DATA_IMM, PIPE_CONTROL, PIPELINE_SELECT */
    u32 cs[20];
    if (xe_rcs_emit_store_data_imm(cs, XE_PPGTT_RCS_SCRATCH_VA, RCS_SMOKE_MAGIC) != 4U) return false;
    if (cs[0] != (MI_STORE_DATA_IMM | 2U) || cs[3] != RCS_SMOKE_MAGIC) return false;
    if (xe_rcs_emit_pipe_control(cs, 0x06000120U, 99U) != 6U) return false;
    if (cs[0] != GFX_OP_PIPE_CONTROL_6 || cs[4] != 99U) return false;
    if ((cs[1] & (1U << 24)) == 0U || (cs[1] & (1U << 2)) != 0U) return false;
    if ((cs[2] & 7U) != 0U) return false;
    if (xe_rcs_emit_pipeline_select_gpgpu(cs) != 1U || cs[0] != CMD_PIPELINE_SELECT_GPGPU) return false;

    /* 4. STATE_BASE_ADDRESS, MEDIA_VFE_STATE, MEDIA_INTERFACE_DESCRIPTOR_LOAD, GPGPU_WALKER */
    if (xe_rcs_emit_state_base_address(cs, 0x20000000ULL, 0x21000000ULL, 0x22000000ULL) != 16U) return false;
    if (cs[0] != CMD_STATE_BASE_ADDRESS_16 || (cs[6] & 1U) != 1U) return false;
    if (xe_rcs_emit_media_vfe_state(cs, 24U, 16U, 4U) != 9U) return false;
    if (cs[0] != CMD_MEDIA_VFE_STATE_9 || (cs[3] >> 16) != 24U) return false;
    if (xe_rcs_emit_media_id_load(cs, 0x100U, 32U) != 4U) return false;
    if (cs[0] != CMD_MEDIA_ID_LOAD_4 || cs[2] != 32U) return false;
    if (xe_rcs_emit_gpgpu_walker(cs, 2U, 8U, 4U, 1U, 0xFFFFU) != 15U) return false;
    if (cs[0] != CMD_GPGPU_WALKER_15 || cs[9] != 8U || cs[11] != 4U || cs[13] != 0xFFFFU) return false;

    return true;
}

void xe_rcs_init(void) {
    memset(&g_rcs, 0, sizeof(g_rcs));
    spin_init(&g_rcs.lock);
    g_rcs.diag_state = "init";

    u64 pml4 = xe_bcs_pml4_phys();
    if (!pml4) { g_rcs.diag_state = "noppgtt"; return; }

    g_rcs.hwsp_phys = pmm_alloc_zero();
    g_rcs.scratch_phys = pmm_alloc_zero();
    if (!g_rcs.hwsp_phys || !g_rcs.scratch_phys) { g_rcs.diag_state = "nomem"; return; }
    xe_clflush_range(phys_to_virt(g_rcs.hwsp_phys), PAGE_SIZE);
    xe_clflush_range(phys_to_virt(g_rcs.scratch_phys), PAGE_SIZE);

    for (u32 i = 0; i < RCS_RING_PAGES; i++) {
        g_rcs.ring_pages[i] = pmm_alloc_zero();
        if (!g_rcs.ring_pages[i]) { g_rcs.diag_state = "nomem"; return; }
        xe_clflush_range(phys_to_virt(g_rcs.ring_pages[i]), PAGE_SIZE);
    }
    for (u32 i = 0; i < RCS_LRC_PAGES; i++) {
        g_rcs.lrc_pages[i] = pmm_alloc_zero();
        if (!g_rcs.lrc_pages[i]) { g_rcs.diag_state = "nomem"; return; }
        xe_clflush_range(phys_to_virt(g_rcs.lrc_pages[i]), PAGE_SIZE);
    }

    usize hwsp_pte = xe_ggtt_alloc(1, 16);
    usize ring_pte = xe_ggtt_alloc(RCS_RING_PAGES, 16);
    usize ctx_pte  = xe_ggtt_alloc(RCS_LRC_PAGES, 16);
    if (!hwsp_pte || !ring_pte || !ctx_pte) { g_rcs.diag_state = "ggtt"; return; }

    g_rcs.hwsp_ggtt = (u32)(hwsp_pte * PAGE_SIZE);
    g_rcs.ring_ggtt = (u32)(ring_pte * PAGE_SIZE);
    g_rcs.ctx_ggtt  = (u32)(ctx_pte * PAGE_SIZE);

    xe_ggtt_map_pages(hwsp_pte, &g_rcs.hwsp_phys, 1);
    xe_ggtt_map_pages(ring_pte, g_rcs.ring_pages, RCS_RING_PAGES);
    xe_ggtt_map_pages(ctx_pte, g_rcs.lrc_pages, RCS_LRC_PAGES);

    if (!xe_bcs_ppgtt_map_pages(XE_PPGTT_RCS_SCRATCH_VA, &g_rcs.scratch_phys, 1)) {
        g_rcs.diag_state = "ppgtt";
        return;
    }

    u32 *reg = (u32 *)phys_to_virt(g_rcs.lrc_pages[1]);
    g_rcs.tail_slot = xe_rcs_build_lrc_page1(reg, g_rcs.ring_ggtt, RCS_RING_BYTES, pml4);
    xe_clflush_range(reg, PAGE_SIZE);

    if (!xe_fw_gt_get()) { g_rcs.diag_state = "fw"; return; }
    g_rcs.diag_guc = xe_mmio_r32(XE_REG_GUC_STATUS);
    xe_mmio_w32(RCS_RING_MODE_GEN7, RCS_GFX_RUN_LIST_ENABLE);
    xe_mmio_w32(RCS_RING_HWS_PGA, g_rcs.hwsp_ggtt);
    (void)xe_mmio_r32(RCS_RING_HWS_PGA);
    xe_fw_gt_put();

    g_rcs.initialized = true;

    u32 cmds[4];
    usize n = xe_rcs_emit_store_data_imm(cmds, XE_PPGTT_RCS_SCRATCH_VA, RCS_SMOKE_MAGIC);
    if (!rcs_submit_locked(cmds, n, 30)) {
        g_rcs.diag_state = "tout";
        kprintf("[GPU]  RCS0 smoke test timeout (head=0x%x tail=0x%x act=0x%x st=0x%x guc=0x%x)\n",
                g_rcs.diag_head, g_rcs.diag_tail, g_rcs.diag_acthd, g_rcs.diag_status, g_rcs.diag_guc);
        return;
    }

    xe_clflush_range(phys_to_virt(g_rcs.scratch_phys), 64);
    const u32 *sc = (const u32 *)phys_to_virt(g_rcs.scratch_phys);
    if (sc[0] != RCS_SMOKE_MAGIC) {
        g_rcs.diag_state = "vrfy";
        g_rcs.diag_acthd = sc[0];
        kprintf("[GPU]  RCS0 scratch verify mismatch (got=0x%x want=0x%x)\n", sc[0], RCS_SMOKE_MAGIC);
        return;
    }

    g_rcs.ready = true;
    g_rcs.submit_count = 1;
    g_rcs.diag_state = "ok";
    kprintf("[GPU]  RCS0 Gen12 Execlist render/compute engine online (GPGPU ready)\n");
}

bool xe_rcs_ready(void) { return g_rcs.ready; }
u64  xe_rcs_submit_count(void) { return g_rcs.submit_count; }
u32  xe_rcs_last_ops_sec(void) { return g_rcs.last_ops_sec; }

i64 xe_rcs_bench(OliveGpuRcsBench *out) {
    if (!out) return OLIVE_ERR_INVAL;
    memset(out, 0, sizeof(*out));
    const u32 iters = 64U;

    if (g_rcs.ready) {
        u32 cmds[4];
        u64 t0 = timer_now_ns();
        for (u32 i = 0; i < iters; i++) {
            u64 flags = spin_lock_irqsave(&g_rcs.lock);
            usize n = xe_rcs_emit_store_data_imm(cmds, XE_PPGTT_RCS_SCRATCH_VA, 0xA5000000U | i);
            bool ok = rcs_submit_locked(cmds, n, 30);
            if (ok) g_rcs.submit_count++;
            spin_unlock_irqrestore(&g_rcs.lock, flags);
            if (!ok) return OLIVE_ERR_AGAIN;
        }
        u64 dt_ns = timer_now_ns() - t0;
        xe_clflush_range(phys_to_virt(g_rcs.scratch_phys), 64);
        const u32 *sc = (const u32 *)phys_to_virt(g_rcs.scratch_phys);
        bool verified = (sc[0] == (0xA5000000U | (iters - 1U)));

        u64 us = dt_ns / 1000ULL;
        if (us == 0) us = 1;
        u32 ops_sec = (u32)(((u64)iters * 1000000ULL) / us);

        u64 flags = spin_lock_irqsave(&g_rcs.lock);
        g_rcs.last_ops_sec = ops_sec;
        spin_unlock_irqrestore(&g_rcs.lock, flags);

        out->hw_engine = 1U;
        out->iterations = iters;
        out->total_us = (u32)us;
        out->ops_per_sec = ops_sec;
        out->verified = verified ? 1U : 0U;
        return OLIVE_OK;
    }

    /* Software command-encoder validation fallback (QEMU / non-Xe systems) */
    u32 cs[64];
    u64 t0 = timer_now_ns();
    bool ok = true;
    for (u32 i = 0; i < iters; i++) {
        usize n = 0;
        n += xe_rcs_emit_pipeline_select_gpgpu(cs + n);
        n += xe_rcs_emit_state_base_address(cs + n, 0x20000000ULL, 0x21000000ULL, 0x22000000ULL);
        n += xe_rcs_emit_media_vfe_state(cs + n, 24U, 16U, 4U);
        n += xe_rcs_emit_media_id_load(cs + n, 0x100U, 32U);
        n += xe_rcs_emit_gpgpu_walker(cs + n, 2U, 8U, 4U, 1U, 0xFFFFU);
        n += xe_rcs_emit_pipe_control(cs + n, 0x06000120U, i + 1U);
        if (n != 51U || cs[49] != i + 1U) { ok = false; break; }
    }
    u64 us = (timer_now_ns() - t0) / 1000ULL;
    if (us == 0) us = 1;
    u32 ops_sec = (u32)(((u64)iters * 1000000ULL) / us);
    g_rcs.last_ops_sec = ops_sec;

    out->hw_engine = 0U;
    out->iterations = iters;
    out->total_us = (u32)us;
    out->ops_per_sec = ops_sec;
    out->verified = ok ? 1U : 0U;
    return OLIVE_OK;
}

static void rcs_append(char *buf, usize *pos, usize cap, const char *s) {
    while (*s && *pos + 1 < cap) buf[(*pos)++] = *s++;
    if (cap) buf[*pos] = 0;
}

static void rcs_hex_c(char *buf, usize *pos, usize cap, u64 v) {
    static const char h[] = "0123456789abcdef";
    char tmp[16]; int n = 0;
    if (v == 0) tmp[n++] = '0';
    else while (v > 0) { tmp[n++] = h[v & 0xFU]; v >>= 4; }
    while (n > 0 && *pos + 1 < cap) buf[(*pos)++] = tmp[--n];
    if (cap) buf[*pos] = 0;
}

void xe_rcs_diag_text(char *buf, usize *pos, usize cap) {
    rcs_append(buf, pos, cap, "  RCS0:     ");
    rcs_append(buf, pos, cap, g_rcs.diag_state ? g_rcs.diag_state : "off");
    if (!g_rcs.ready && g_rcs.initialized) {
        if (g_rcs.diag_state && g_rcs.diag_state[0] == 'v') {
            rcs_append(buf, pos, cap, " act=");
            rcs_hex_c(buf, pos, cap, g_rcs.diag_acthd);
        } else {
            rcs_append(buf, pos, cap, " h=");
            rcs_hex_c(buf, pos, cap, g_rcs.diag_head);
            rcs_append(buf, pos, cap, " st=");
            rcs_hex_c(buf, pos, cap, g_rcs.diag_status);
            rcs_append(buf, pos, cap, " g=");
            rcs_hex_c(buf, pos, cap, g_rcs.diag_guc);
        }
    } else if (g_rcs.ready) {
        rcs_append(buf, pos, cap, " s=");
        rcs_hex_c(buf, pos, cap, g_rcs.submit_count);
        rcs_append(buf, pos, cap, " GPGPU ready");
    }
    rcs_append(buf, pos, cap, "\n");
}
