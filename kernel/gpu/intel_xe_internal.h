#pragma once

#include <olive/types.h>
#include <olive/bootinfo.h>
#include <olive/gpu.h>
#include "cap/ipc.h"

/* Shared internal hooks between intel_xe.c, intel_xe_bcs.c, and intel_xe_rcs.c */
u32   xe_mmio_r32(u32 reg);
void  xe_mmio_w32(u32 reg, u32 val);
void  xe_ggtt_map_pages(usize pte_idx, const u64 *pages, usize count);
u64   xe_ggtt_read_pte(usize pte_idx);
usize xe_ggtt_alloc(usize pages, usize align_pages);
void  xe_clflush_range(void *va, usize len);
bool  xe_fw_gt_get(void);
void  xe_fw_gt_put(void);

/* Gen12 BCS0 Execlist Blitter Engine & Shared 48-bit PPGTT Surface Registry */
void  xe_bcs_init(const OliveFramebuffer *fb, u32 surf0_ggtt,
                  const u64 *fb1_pages, usize fb1_count);
bool  xe_bcs_selftest(void);
bool  xe_bcs_ready(void);
u64   xe_bcs_pml4_phys(void);
bool  xe_bcs_ppgtt_map_pages(u64 base_va, const u64 *pages, usize count);
void  xe_bcs_ppgtt_unmap_pages(u64 base_va, usize count);
i64   xe_bcs_surf_reg(u32 owner_pid, VmoObj *vmo, const OliveGpuSurfReg *req, u32 *out_surf_id);
i64   xe_bcs_surf_unreg(u32 owner_pid, u32 surf_id);
void  xe_bcs_on_process_exit(u32 pid);
bool  xe_bcs_lookup_user_surf_pages(u32 surf_id, u32 owner_pid, VmoObj **out_vmo,
                                    u32 *out_first_page, u32 *out_page_count,
                                    u32 *out_w, u32 *out_h, u32 *out_pitch);
i64   xe_bcs_fill(const OliveGpuBlitReq *req);
i64   xe_bcs_copy(const OliveGpuBlitReq *req);
i64   xe_bcs_batch(u32 owner_pid, const OliveGpuBlitBatch *batch);
bool  xe_bcs_zero_pages(const u64 *frames, usize count);
i64   xe_bcs_bench(OliveGpuBenchResult *out);
void  xe_bcs_diag_text(char *buf, usize *pos, usize cap);
u64   xe_bcs_blit_count(void);
u64   xe_bcs_batch_count(void);
u64   xe_bcs_vmo_zero_pages(void);
u32   xe_bcs_active_user_surfs(void);
u32   xe_bcs_last_fill_mbs(void);
u32   xe_bcs_last_copy_mbs(void);

/* Gen12 RCS0 Execlist Render/Compute Engine */
void  xe_rcs_init(void);
bool  xe_rcs_selftest(void);
bool  xe_rcs_ready(void);
i64   xe_rcs_bench(OliveGpuRcsBench *out);
void  xe_rcs_diag_text(char *buf, usize *pos, usize cap);
u64   xe_rcs_submit_count(void);
u32   xe_rcs_last_ops_sec(void);
