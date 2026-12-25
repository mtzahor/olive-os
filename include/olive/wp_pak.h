#pragma once

#include <olive/types.h>

#define OLIVE_WP_MAGIC     0x57564C4FU /* "OLVW" little-endian */
#define OLIVE_WP_MAX_COUNT 16
#define OLIVE_WP_CAT_OLIVE 0
#define OLIVE_WP_CAT_THEME 1

/* Fixed header at offset 0 of WALLPAPR.PAK */
typedef struct {
    u32 magic;       /* OLIVE_WP_MAGIC */
    u32 count;       /* number of wallpapers */
    u32 flags;       /* reserved = 0 */
    u32 reserved;
} __attribute__((packed)) OliveWpHeader;

/* Entry table immediately follows OliveWpHeader */
typedef struct {
    char name[32];
    char subtitle[40];
    u8   theme_id;   /* ThemeId default association (0..3) */
    u8   category;   /* OLIVE_WP_CAT_OLIVE (0) or OLIVE_WP_CAT_THEME (1) */
    u16  width;      /* full image width (e.g. 1280) */
    u16  height;     /* full image height (e.g. 800) */
    u16  thumb_w;    /* thumbnail width (e.g. 128) */
    u16  thumb_h;    /* thumbnail height (e.g. 80) */
    u32  thumb_off;  /* offset in pak to uncompressed RGB565 LE thumbnail */
    u32  data_off;   /* offset in pak to 4:2:0 DCT VLC stream */
    u32  data_size;  /* byte size of compressed DCT stream */
    u32  accent_hint;/* 0x00RRGGBB UI accent swatch hint */
    u8   luma_q[64]; /* zigzag-order luma quantization table */
    u8   chr_q[64];  /* zigzag-order chroma quantization table */
} __attribute__((packed)) OliveWpEntry;

/* Stream format inside data_off..data_off+data_size:
 * Macroblock scan order: mby in [0, ceil(H/16)), mbx in [0, ceil(W/16)).
 * Each macroblock encodes 6 8x8 blocks: Y00, Y01, Y10, Y11, Cb, Cr.
 *
 * Bitstream (MSB-first):
 *   DC diff (relative to previous DC of same component, reset to 0 per image):
 *     4-bit cat (0..13)
 *     if cat > 0: cat bits signed magnitude (JPEG-style: msb=1 -> +v, msb=0 -> v - ((1<<cat)-1))
 *   AC (zigzag indices 1..63):
 *     '0'                         -> EOB (remaining coeffs = 0; emitted only when z=63 is zero)
 *     '100' + 1b sign             -> (run=0, val= sign? -1 : +1)
 *     '101' + 1b sign + 1b mag    -> (run=0, val= (mag?3:2) * (sign?-1:+1))
 *     '110' + 3b(run-1) + 1b sign -> (run=1..7, val= sign? -1 : +1)
 *     '111' + 4b run + 4b cat + (cat>0 ? cat bits signed mag : 0)
 *           (run=15, cat=0 means ZRL: skip 16 zeros)
 */
