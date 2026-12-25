#include "fb.h"
#include "font8x16.h"
#include "lib/string.h"

#define GLYPH_W 8
#define GLYPH_H 16
#define PAD_X   12
#define PAD_Y   10
#define HEADER_H 28

static OliveFramebuffer g_fb;
static bool g_fb_ok = false;
static bool g_gui_active = false;
static bool g_splash_mode = false;

static u32 g_fg = 0xD8E2C8; /* soft olive-cream */
static u32 g_bg = 0x141712; /* deep olive-charcoal */
static u32 g_accent = 0x8BA85B; /* olive green accent */
static u32 g_bar_bg = 0x1F241B;

static u32 g_cols = 0;
static u32 g_rows = 0;
static u32 g_cur_col = 0;
static u32 g_cur_row = 0;

static inline u32 pack_rgb(u32 rgb) {
    u32 r = (rgb >> 16) & 0xFF;
    u32 g = (rgb >> 8) & 0xFF;
    u32 b = rgb & 0xFF;
    if (g_fb.format == OLIVE_FB_RGBX) {
        return r | (g << 8) | (b << 16);
    }
    /* BGRX (standard UEFI linear framebuffer) */
    return b | (g << 8) | (r << 16);
}

static void fill_rect(u32 x, u32 y, u32 w, u32 h, u32 rgb) {
    u32 c = pack_rgb(rgb);
    u32 x_end = (x + w > g_fb.width) ? g_fb.width : x + w;
    u32 y_end = (y + h > g_fb.height) ? g_fb.height : y + h;
    u32 *base = (u32 *)g_fb.virt_base;
    for (u32 py = y; py < y_end; py++) {
        u32 *row = base + (usize)py * g_fb.pixels_per_scanline;
        for (u32 px = x; px < x_end; px++) {
            row[px] = c;
        }
    }
}

static void draw_glyph(u32 px, u32 py, char ch, u32 fg_rgb, u32 bg_rgb) {
    u8 idx = (u8)ch;
    if (idx < 0x20 || idx > 0x7E) idx = '?';
    const u8 *glyph = g_font8x16[idx - 0x20];
    u32 fg = pack_rgb(fg_rgb);
    u32 bg = pack_rgb(bg_rgb);
    u32 *base = (u32 *)g_fb.virt_base;
    for (u32 gy = 0; gy < GLYPH_H; gy++) {
        if (py + gy >= g_fb.height) break;
        u8 bits = glyph[gy];
        u32 *row = base + (usize)(py + gy) * g_fb.pixels_per_scanline + px;
        for (u32 gx = 0; gx < GLYPH_W; gx++) {
            if (px + gx >= g_fb.width) break;
            row[gx] = (bits & (0x80U >> gx)) ? fg : bg;
        }
    }
}

static void draw_header(const char *right_text) {
    fill_rect(0, 0, g_fb.width, HEADER_H, g_bar_bg);
    fill_rect(0, HEADER_H - 2, g_fb.width, 2, g_accent);
    const char *title = "OLIVE MICROKERNEL  //  x86_64 UEFI  //  RAM-ONLY";
    u32 x = PAD_X;
    u32 y = (HEADER_H - 2 - GLYPH_H) / 2;
    for (usize i = 0; title[i]; i++) {
        draw_glyph(x, y, title[i], 0xE6F0D6, g_bar_bg);
        x += GLYPH_W;
    }
    if (right_text) {
        usize len = strlen(right_text);
        u32 rx = (g_fb.width > len * GLYPH_W + PAD_X)
                     ? g_fb.width - (u32)(len * GLYPH_W) - PAD_X
                     : PAD_X;
        for (usize i = 0; i < len; i++) {
            draw_glyph(rx + (u32)i * GLYPH_W, y, right_text[i], g_accent, g_bar_bg);
        }
    }
}

static void scroll_up(void) {
    u32 top = HEADER_H + PAD_Y;
    u32 text_h = g_rows * GLYPH_H;
    u32 *base = (u32 *)g_fb.virt_base;
    usize stride = g_fb.pixels_per_scanline;

    if (g_rows <= 1) {
        fill_rect(0, top, g_fb.width, text_h, g_bg);
        return;
    }

    for (u32 y = 0; y < (g_rows - 1) * GLYPH_H; y++) {
        u32 *dst = base + (usize)(top + y) * stride;
        const u32 *src = base + (usize)(top + y + GLYPH_H) * stride;
        memcpy(dst, src, (usize)g_fb.width * sizeof(u32));
    }
    fill_rect(0, top + (g_rows - 1) * GLYPH_H, g_fb.width, GLYPH_H, g_bg);
}

void fb_init(const OliveFramebuffer *fb) {
    if (!fb || fb->virt_base == 0 || fb->width < 320 || fb->height < 200) {
        g_fb_ok = false;
        return;
    }
    g_fb = *fb;
    g_fb_ok = true;
    g_cols = (g_fb.width - 2 * PAD_X) / GLYPH_W;
    g_rows = (g_fb.height - HEADER_H - 2 * PAD_Y) / GLYPH_H;
    g_cur_col = 0;
    g_cur_row = 0;
    fb_clear();
}

bool fb_ready(void) {
    return g_fb_ok;
}

void fb_set_colors(u32 fg_rgb, u32 bg_rgb) {
    g_fg = fg_rgb;
    g_bg = bg_rgb;
}

void fb_set_gui_active(bool active) {
    g_gui_active = active;
    if (active) g_splash_mode = false;
}

bool fb_is_gui_active(void) {
    return g_gui_active;
}

void fb_set_splash_mode(bool active) {
    g_splash_mode = active;
}

bool fb_is_splash_mode(void) {
    return g_splash_mode;
}

void fb_clear(void) {
    if (!g_fb_ok || g_gui_active || g_splash_mode) return;
    fill_rect(0, 0, g_fb.width, g_fb.height, g_bg);
    draw_header("BOOTING...");
    g_cur_col = 0;
    g_cur_row = 0;
}

void fb_draw_status(const char *text) {
    if (!g_fb_ok || g_gui_active || g_splash_mode) return;
    draw_header(text);
}

static void newline(void) {
    g_cur_col = 0;
    g_cur_row++;
    if (g_cur_row >= g_rows) {
        scroll_up();
        g_cur_row = g_rows - 1;
    }
}

void fb_putc(char c) {
    if (!g_fb_ok || g_gui_active || g_splash_mode) return;
    if (c == '\r') {
        g_cur_col = 0;
        return;
    }
    if (c == '\n') {
        newline();
        return;
    }
    if (c == '\t') {
        u32 next = (g_cur_col + 4) & ~3U;
        while (g_cur_col < next) fb_putc(' ');
        return;
    }
    if (c == '\b') {
        if (g_cur_col > 0) g_cur_col--;
        return;
    }

    if (g_cur_col >= g_cols) newline();
    u32 px = PAD_X + g_cur_col * GLYPH_W;
    u32 py = HEADER_H + PAD_Y + g_cur_row * GLYPH_H;
    draw_glyph(px, py, c, g_fg, g_bg);
    g_cur_col++;
}

void fb_write(const char *s, usize len) {
    if (!g_fb_ok || g_gui_active || g_splash_mode) return;
    for (usize i = 0; i < len; i++) fb_putc(s[i]);
}
