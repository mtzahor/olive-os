#pragma once

#include <olive/types.h>
#include <olive/bootinfo.h>
#include <olive/gpu.h>

/* Shared internal hooks between intel_xe.c and intel_xe_bcs.c */
u32   xe_mmio_r32(u32 reg);
void  xe_mmio_w32(u32 reg, u32 val);
void  xe_ggtt_map_pages(usize pte_idx, const u64 *pages, usize count);
u64   xe_ggtt_read_pte(usize pte_idx);
usize xe_ggtt_alloc(usize pages, usize align_pages);
void  xe_clflush_range(void *va, usize len);
bool  xe_fw_gt_get(void);
void  xe_fw_gt_put(void);

/* Gen12 BCS0 Execlist Blitter Engine */
void  xe_bcs_init(const OliveFramebuffer *fb, u32 surf0_ggtt,
                  const u64 *fb1_pages, usize fb1_count);
bool  xe_bcs_selftest(void);
bool  xe_bcs_ready(void);
i64   xe_bcs_fill(const OliveGpuBlitReq *req);
i64   xe_bcs_copy(const OliveGpuBlitReq *req);
i64   xe_bcs_bench(OliveGpuBenchResult *out);
void  xe_bcs_diag_text(char *buf, usize *pos, usize cap);
u64   xe_bcs_blit_count(void);
u32   xe_bcs_last_fill_mbs(void);
u32   xe_bcs_last_copy_mbs(void);
