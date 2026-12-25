#pragma once
#include <olive/types.h>
#include <olive/wp_pak.h>

typedef struct {
    u32 wp_top;
    u32 wp_base;
} Theme;

extern const Theme *g_th;

void gfx_fill_rrect_vgrad(i32 x, i32 y, i32 w, i32 h, i32 r, u32 top, u32 bot);
void gfx_blit_rgb565_rrect(i32 x, i32 y, i32 w, i32 h, i32 r, const u16 *src, i32 sw, i32 sh);

void wp_init(void);
int  wp_count(void);
const OliveWpEntry *wp_meta(int idx);
void wp_draw_thumb(int idx, i32 x, i32 y, i32 w, i32 h, i32 r);
bool wp_decode_to(int idx, u32 *dst_argb, u32 dst_w, u32 dst_h);
