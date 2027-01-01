#pragma once

#include <olive/types.h>

/* Feature flags reported by OliveGpuInfo.flags */
#define OLIVE_GPU_FLAG_INTEL_XE  (1U << 0)
#define OLIVE_GPU_FLAG_VBLANK    (1U << 1)
#define OLIVE_GPU_FLAG_HW_FLIP   (1U << 2)
#define OLIVE_GPU_FLAG_HW_CURSOR (1U << 3)
#define OLIVE_GPU_FLAG_BACKLIGHT (1U << 4)
#define OLIVE_GPU_FLAG_FORCEWAKE  (1U << 5)
#define OLIVE_GPU_FLAG_HW_BLIT    (1U << 6)
#define OLIVE_GPU_FLAG_VBLANK_IRQ (1U << 7)
#define OLIVE_GPU_FLAG_HW_PLANE2  (1U << 8)
#define OLIVE_GPU_FLAG_HW_COLOR   (1U << 9)
#define OLIVE_GPU_FLAG_HW_RCS     (1U << 10)

/* SYS_GPU_CTL operation codes */
#define OLIVE_GPU_OP_WAIT_VBLANK    1U
#define OLIVE_GPU_OP_MAP_FLIP_BUF   2U /* arg1 = u64 *out_va */
#define OLIVE_GPU_OP_FLIP           3U /* arg1 = buf_idx (0 or 1) */
#define OLIVE_GPU_OP_CURSOR_IMG     4U /* arg1 = const u32 argb[64*64] premultiplied */
#define OLIVE_GPU_OP_CURSOR_POS     5U /* arg1 = ((u64)(u32)y << 32) | (u32)x */
#define OLIVE_GPU_OP_CURSOR_ENABLE  6U /* arg1 = 0 or 1 */
#define OLIVE_GPU_OP_SET_BRIGHTNESS 7U /* arg1 = pct (5..100) */
#define OLIVE_GPU_OP_BLIT_FILL      8U /* arg1 = const OliveGpuBlitReq *req */
#define OLIVE_GPU_OP_BLIT_COPY      9U /* arg1 = const OliveGpuBlitReq *req */
#define OLIVE_GPU_OP_BLIT_BENCH    10U /* arg1 = OliveGpuBenchResult *out */
#define OLIVE_GPU_OP_SURF_REG      11U /* arg1 = OliveGpuSurfReg *req (in/out out_surf_id) */
#define OLIVE_GPU_OP_SURF_UNREG    12U /* arg1 = surf_id */
#define OLIVE_GPU_OP_BLIT_BATCH    13U /* arg1 = const OliveGpuBlitBatch *batch */
#define OLIVE_GPU_OP_PLANE_SET     14U /* arg1 = const OliveGpuPlaneReq *req */
#define OLIVE_GPU_OP_SET_COLOR     15U /* arg1 = const OliveGpuColorCfg *cfg */
#define OLIVE_GPU_OP_RCS_BENCH     16U /* arg1 = OliveGpuRcsBench *out */

/* Blit surface identifiers */
#define OLIVE_GPU_SURF_FB0          0U
#define OLIVE_GPU_SURF_FB1          1U
#define OLIVE_GPU_SURF_BENCH        2U
#define OLIVE_GPU_SURF_USER_BASE   16U
#define OLIVE_GPU_SURF_USER_MAX    32U

#define OLIVE_GPU_SURF_FLAG_SCANOUT (1U << 0)

/* Batched blit opcodes & flags */
#define OLIVE_GPU_BLIT_OP_FILL      1U
#define OLIVE_GPU_BLIT_OP_COPY      2U
#define OLIVE_GPU_BATCH_MAX        32U
#define OLIVE_GPU_BATCH_FLUSH_SRC   (1U << 0)
#define OLIVE_GPU_BATCH_INVAL_DST   (1U << 1)

/* Universal Plane 2 flags */
#define OLIVE_GPU_PLANE_OPAQUE      (1U << 0)

#define OLIVE_GPU_CURSOR_SZ 64U

typedef struct {
    char name[48];
    char driver[24];
    u16  vendor_id;
    u16  device_id;
    u8   pci_bus;
    u8   pci_dev;
    u8   pci_func;
    u8   active_pipe;   /* 0..3, or 0xFF when none */
    u32  flags;
    u32  width;
    u32  height;
    u32  stride_pixels;
    u32  refresh_hz;
    u32  eu_count;
    u32  gt_mhz_cur;
    u32  gt_mhz_max;
    u32  ggtt_mb;
    u32  stolen_mb;
    u32  brightness_pct;
    u32  active_buf;
    u32  scanline;
    u32  reserved;
    u64  vblank_count;
    u64  flip_count;
    u64  gttmmadr_phys;
    u64  gmadr_phys;
    u64  blit_count;
    u32  blit_fill_mbs;
    u32  blit_copy_mbs;
    u64  batch_count;
    u64  vmo_zero_pages;
    u64  irq_vblank_count;
    u64  rcs_submit_count;
    u32  active_user_surfs;
    u32  plane2_active;
    u32  night_light_pct;
    u32  rcs_ops_sec;
} OliveGpuInfo;

typedef struct {
    u32 dst_surf;   /* OLIVE_GPU_SURF_* */
    u32 src_surf;   /* OLIVE_GPU_SURF_* (for copy) */
    u32 dst_x, dst_y;
    u32 src_x, src_y;
    u32 width, height;
    u32 color_argb; /* for fill */
    u32 reserved;
} OliveGpuBlitReq;

typedef struct {
    u32 vmo_cap;
    u32 byte_offset;
    u32 width;
    u32 height;
    u32 pitch_bytes;
    u32 flags;
    u32 out_surf_id;
    u32 reserved;
} OliveGpuSurfReg;

typedef struct {
    u32 op;         /* OLIVE_GPU_BLIT_OP_* */
    u32 dst_surf;
    u32 src_surf;
    u32 dst_x, dst_y;
    u32 src_x, src_y;
    u32 width, height;
    u32 color_argb;
} OliveGpuBlitOp;

typedef struct {
    u32 count;
    u32 flags;      /* OLIVE_GPU_BATCH_* */
    OliveGpuBlitOp ops[OLIVE_GPU_BATCH_MAX];
} OliveGpuBlitBatch;

typedef struct {
    u32 enable;
    u32 surf_id;
    u32 flags;      /* OLIVE_GPU_PLANE_* */
    u32 reserved;
    i32 dst_x, dst_y;
    u32 dst_w, dst_h;
    u32 src_x, src_y;
    u32 src_w, src_h;
} OliveGpuPlaneReq;

typedef struct {
    u32 night_light_pct; /* 0..100 */
    u32 contrast_pct;    /* 50..150, default 100 */
    u32 flags;
    u32 reserved;
} OliveGpuColorCfg;

typedef struct {
    u32 hw_engine;   /* 1 = Intel Xe Gen12 RCS0 hardware, 0 = SW fallback */
    u32 iterations;
    u32 total_us;
    u32 ops_per_sec;
    u32 verified;
    u32 reserved;
} OliveGpuRcsBench;

typedef struct {
    u32 hw_engine;      /* 1 = Intel Xe Gen12 BCS0 hardware, 0 = CPU software fallback */
    u32 bytes_per_op;   /* 1 MiB (512*512*4) */
    u32 iterations;     /* 32 on HW, 8 on CPU fallback */
    u32 fill_us;        /* total microseconds for fills */
    u32 copy_us;        /* total microseconds for copies */
    u32 fill_mb_s;      /* throughput MB/s */
    u32 copy_mb_s;      /* throughput MB/s */
    u32 verified;       /* 1 = pixel readback verified */
} OliveGpuBenchResult;
