#pragma once

#include <olive/types.h>

/* Feature flags reported by OliveGpuInfo.flags */
#define OLIVE_GPU_FLAG_INTEL_XE  (1U << 0)
#define OLIVE_GPU_FLAG_VBLANK    (1U << 1)
#define OLIVE_GPU_FLAG_HW_FLIP   (1U << 2)
#define OLIVE_GPU_FLAG_HW_CURSOR (1U << 3)
#define OLIVE_GPU_FLAG_BACKLIGHT (1U << 4)
#define OLIVE_GPU_FLAG_FORCEWAKE (1U << 5)
#define OLIVE_GPU_FLAG_HW_BLIT   (1U << 6)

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

/* Blit surface identifiers */
#define OLIVE_GPU_SURF_FB0          0U
#define OLIVE_GPU_SURF_FB1          1U
#define OLIVE_GPU_SURF_BENCH        2U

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
    u32 hw_engine;      /* 1 = Intel Xe Gen12 BCS0 hardware, 0 = CPU software fallback */
    u32 bytes_per_op;   /* 1 MiB (512*512*4) */
    u32 iterations;     /* 32 on HW, 8 on CPU fallback */
    u32 fill_us;        /* total microseconds for fills */
    u32 copy_us;        /* total microseconds for copies */
    u32 fill_mb_s;      /* throughput MB/s */
    u32 copy_mb_s;      /* throughput MB/s */
    u32 verified;       /* 1 = pixel readback verified */
} OliveGpuBenchResult;
