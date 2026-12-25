#pragma once

#include <olive/types.h>
#include <olive/bootinfo.h>

void fb_init(const OliveFramebuffer *fb);
bool fb_ready(void);
void fb_set_colors(u32 fg_rgb, u32 bg_rgb);
void fb_clear(void);
void fb_putc(char c);
void fb_write(const char *s, usize len);
void fb_draw_status(const char *text);
void fb_set_gui_active(bool active);
bool fb_is_gui_active(void);
void fb_set_splash_mode(bool active);
bool fb_is_splash_mode(void);
