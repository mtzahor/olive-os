#pragma once

#include <olive/types.h>
#include <olive/bootinfo.h>
#include <olive/gpu.h>

void  intel_xe_init(const OliveFramebuffer *fb);
bool  intel_xe_selftest(void);
void  intel_xe_get_info(OliveGpuInfo *out);
usize intel_xe_status_text(char *buf, usize cap);

i64   intel_xe_wait_vblank(void);
i64   intel_xe_page_flip(u32 buf_idx);
bool  intel_xe_flip_buf_pages(const u64 **out_pages, usize *out_page_count);

i64   intel_xe_cursor_set_image(const u32 argb[OLIVE_GPU_CURSOR_SZ * OLIVE_GPU_CURSOR_SZ]);
i64   intel_xe_cursor_move(i32 x, i32 y);
i64   intel_xe_cursor_enable(bool enable);

i64   intel_xe_set_brightness(u32 pct);
void  intel_xe_set_display_blank(bool blank);
bool  intel_xe_is_blanked(void);
i64   intel_xe_plane_set(u32 owner_pid, const OliveGpuPlaneReq *req);
void  intel_xe_plane2_detach_surf(u32 surf_id);
bool  intel_xe_has_plane2(void);
i64   intel_xe_set_color(const OliveGpuColorCfg *cfg);
void  intel_xe_on_process_exit(u32 pid);
