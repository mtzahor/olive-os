#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <olive/types.h>
#include "gui.h"
#include "olive.h"

static const Theme k_dummy_theme = { .wp_top = 0xFF102030U, .wp_base = 0xFF050A10U };
const Theme *g_th = &k_dummy_theme;

static const u8 *g_mod_data = NULL;
static usize g_mod_size = 0;

#define MAX_VMOS 16
static void *g_vmos[MAX_VMOS];
static usize g_vmo_sz[MAX_VMOS];

u64 sys_get_time_ns(void) { return 0; }
i64 sys_entropy(u8 *buf, usize len) { (void)buf; (void)len; return 0; }
void u_print(const char *s) { (void)s; }
void u_print_u64(u64 v) { (void)v; }

void gfx_fill_rrect_vgrad(i32 x, i32 y, i32 w, i32 h, i32 r, u32 top, u32 bot) {
    (void)x; (void)y; (void)w; (void)h; (void)r; (void)top; (void)bot;
}
void gfx_blit_rgb565_rrect(i32 x, i32 y, i32 w, i32 h, i32 r, const u16 *src, i32 sw, i32 sh) {
    (void)x; (void)y; (void)w; (void)h; (void)r; (void)src; (void)sw; (void)sh;
}

i64 sys_boot_mod_info(u32 cap, u32 idx, u64 *size_out) {
    (void)cap;
    if (idx != OLIVE_MOD_WALLPAPERS || !g_mod_data || !size_out) return OLIVE_ERR_NOTFOUND;
    *size_out = g_mod_size;
    return OLIVE_OK;
}

i64 sys_boot_mod_read(u32 cap, u32 idx, void *buf, usize max_len) {
    (void)cap;
    if (idx != OLIVE_MOD_WALLPAPERS || !g_mod_data || max_len < g_mod_size) return OLIVE_ERR_NOMEM;
    memcpy(buf, g_mod_data, g_mod_size);
    return (i64)g_mod_size;
}

i64 sys_vmo_create(usize size) {
    if (size == 0 || size > (16U * 1024U * 1024U)) return OLIVE_ERR_NOMEM;
    for (int i = 0; i < MAX_VMOS; i++) {
        if (!g_vmos[i]) {
            void *p = calloc(1, size);
            if (!p) return OLIVE_ERR_NOMEM;
            g_vmos[i] = p;
            g_vmo_sz[i] = size;
            return (i64)(i + 1);
        }
    }
    /* Reuse slot 1 (g_dec_tmp) by reallocating only when needed inside wp_codec */
    void *p = realloc(g_vmos[1], size);
    if (!p) return OLIVE_ERR_NOMEM;
    memset(p, 0, size);
    g_vmos[1] = p;
    g_vmo_sz[1] = size;
    return 2;
}

i64 sys_vmo_map(u32 cap, u64 hint, u64 prot, u64 *out_va) {
    (void)hint; (void)prot;
    if (cap == 0 || cap > MAX_VMOS || !g_vmos[cap - 1] || !out_va) return OLIVE_ERR_BADCAP;
    *out_va = (u64)(uintptr_t)g_vmos[cap - 1];
    return OLIVE_OK;
}

i64 sys_vmo_unmap(u64 va, usize size) {
    (void)va; (void)size;
    return OLIVE_OK;
}

i64 sys_cap_close(u32 cap) {
    if (cap > 0 && cap <= MAX_VMOS && g_vmos[cap - 1]) {
        free(g_vmos[cap - 1]);
        g_vmos[cap - 1] = NULL;
        g_vmo_sz[cap - 1] = 0;
    }
    return OLIVE_OK;
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    g_mod_data = data;
    g_mod_size = size;
    /* Free previous module buffer (slot 0) before re-initializing; keep g_dec_tmp slot intact */
    if (g_vmos[0]) {
        free(g_vmos[0]);
        g_vmos[0] = NULL;
        g_vmo_sz[0] = 0;
    }
    wp_init();
    int cnt = wp_count();
    if (cnt > 0) {
        u32 fb[64 * 64];
        wp_draw_thumb(0, 0, 0, 32, 32, 4);
        const OliveWpEntry *e = wp_meta(0);
        if (e && e->width <= 256 && e->height <= 256) {
            (void)wp_decode_to(0, fb, 64, 64);
        }
    }
    return 0;
}
