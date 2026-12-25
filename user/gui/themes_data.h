#pragma once

#include <olive/types.h>

#ifndef ARGB
#define ARGB(a, r, g, b) (((u32)(a) << 24) | ((u32)(r) << 16) | ((u32)(g) << 8) | ((u32)(b)))
#define RGB(r, g, b)     ARGB(255, r, g, b)
#endif

typedef struct {
    const char *name;
    bool is_light;
    u8   default_wp;
    /* Fallback procedural gradient colors */
    u32 wp_base;
    u32 wp_top;
    u32 wp_glow1;
    u32 wp_glow2;
    u32 wp_glow3;
    u32 wp_glow4;
    /* Chrome & glass */
    u32 menubar_bg;
    u32 dock_bg;
    u32 glass_tint;
    u32 glass_hi;
    u32 glass_border;
    u32 glass_shadow;
    u32 border_light;
    u32 border_subtle;
    /* Windows & surfaces */
    u32 win_bg;
    u32 win_glass;
    u32 win_border;
    u32 win_title_active;
    u32 win_title_idle;
    u32 title_top;
    u32 sidebar_tint;
    u32 card_bg;
    u32 card_bg_alt;
    u32 term_bg;
    u32 surface_hover;
    u32 track_bg;
    u32 pill_bg;
    /* Typography */
    u32 text_primary;
    u32 text_secondary;
    u32 text_muted;
    /* Brand accent */
    u32 accent;
    u32 accent_soft;
    u32 accent_hover;
    u32 accent_text;
    u32 sel_bg;
    /* Semantic */
    u32 danger;
    u32 warn;
    u32 ok;
    u32 info;
} Theme;

typedef enum {
    THEME_OBSIDIAN = 0, /* Olive Grove (dark botanical) */
    THEME_SLATE    = 1, /* Midnight Aurora (cool dark) */
    THEME_AMBER    = 2, /* Desert Dusk (warm dark) */
    THEME_IVORY    = 3, /* Ivory Terrace (light glass) */
    THEME_COUNT    = 4,
} ThemeId;

#ifdef OLIVE_DEFINE_THEMES
const Theme g_themes[THEME_COUNT] = {
    [THEME_OBSIDIAN] = {
        .name             = "Olive Grove",
        .is_light         = false,
        .default_wp       = 0,
        .wp_base          = RGB(7, 11, 10),
        .wp_top           = RGB(14, 24, 20),
        .wp_glow1         = RGB(104, 150, 52),
        .wp_glow2         = RGB(24, 118, 100),
        .wp_glow3         = RGB(186, 148, 62),
        .wp_glow4         = RGB(70, 178, 120),
        .menubar_bg       = ARGB(148, 12, 18, 15),
        .dock_bg          = ARGB(142, 14, 20, 17),
        .glass_tint       = ARGB(144, 14, 20, 16),
        .glass_hi         = ARGB(62, 236, 248, 224),
        .glass_border     = ARGB(42, 220, 238, 208),
        .glass_shadow     = 0x000000,
        .border_light     = ARGB(54, 232, 245, 220),
        .border_subtle    = ARGB(30, 214, 230, 202),
        .win_bg           = ARGB(242, 18, 24, 20),
        .win_glass        = ARGB(172, 14, 20, 16),
        .win_border       = ARGB(48, 226, 242, 212),
        .win_title_active = ARGB(172, 22, 29, 24),
        .win_title_idle   = ARGB(142, 18, 23, 19),
        .title_top        = ARGB(188, 30, 38, 32),
        .sidebar_tint     = ARGB(86, 6, 10, 8),
        .card_bg          = ARGB(178, 26, 33, 27),
        .card_bg_alt      = ARGB(204, 34, 42, 35),
        .term_bg          = ARGB(102, 8, 12, 10),
        .surface_hover    = ARGB(24, 255, 255, 255),
        .track_bg         = ARGB(38, 255, 255, 255),
        .pill_bg          = ARGB(26, 255, 255, 255),
        .text_primary     = RGB(238, 243, 232),
        .text_secondary   = RGB(172, 185, 162),
        .text_muted       = RGB(114, 128, 106),
        .accent           = RGB(168, 212, 96),
        .accent_soft      = ARGB(46, 168, 212, 96),
        .accent_hover     = RGB(192, 230, 122),
        .accent_text      = RGB(14, 22, 10),
        .sel_bg           = ARGB(232, 152, 198, 86),
        .danger           = RGB(240, 98, 92),
        .warn             = RGB(242, 188, 78),
        .ok               = RGB(130, 214, 122),
        .info             = RGB(114, 192, 238),
    },
    [THEME_SLATE] = {
        .name             = "Midnight Aurora",
        .is_light         = false,
        .default_wp       = 4,
        .wp_base          = RGB(7, 10, 22),
        .wp_top           = RGB(14, 20, 44),
        .wp_glow1         = RGB(72, 96, 224),
        .wp_glow2         = RGB(28, 162, 206),
        .wp_glow3         = RGB(148, 76, 206),
        .wp_glow4         = RGB(56, 204, 190),
        .menubar_bg       = ARGB(148, 11, 16, 30),
        .dock_bg          = ARGB(142, 13, 19, 34),
        .glass_tint       = ARGB(142, 12, 18, 34),
        .glass_hi         = ARGB(64, 206, 228, 255),
        .glass_border     = ARGB(44, 192, 218, 255),
        .glass_shadow     = 0x000208,
        .border_light     = ARGB(56, 200, 224, 255),
        .border_subtle    = ARGB(30, 182, 206, 245),
        .win_bg           = ARGB(242, 16, 21, 34),
        .win_glass        = ARGB(168, 12, 17, 30),
        .win_border       = ARGB(48, 200, 222, 255),
        .win_title_active = ARGB(172, 20, 26, 42),
        .win_title_idle   = ARGB(142, 16, 20, 32),
        .title_top        = ARGB(188, 28, 35, 54),
        .sidebar_tint     = ARGB(92, 5, 8, 18),
        .card_bg          = ARGB(176, 22, 29, 46),
        .card_bg_alt      = ARGB(202, 30, 38, 58),
        .term_bg          = ARGB(108, 7, 11, 22),
        .surface_hover    = ARGB(24, 255, 255, 255),
        .track_bg         = ARGB(38, 255, 255, 255),
        .pill_bg          = ARGB(26, 255, 255, 255),
        .text_primary     = RGB(234, 240, 250),
        .text_secondary   = RGB(158, 174, 200),
        .text_muted       = RGB(104, 120, 148),
        .accent           = RGB(96, 182, 255),
        .accent_soft      = ARGB(46, 96, 182, 255),
        .accent_hover     = RGB(130, 200, 255),
        .accent_text      = RGB(10, 18, 30),
        .sel_bg           = ARGB(234, 86, 164, 250),
        .danger           = RGB(242, 100, 110),
        .warn             = RGB(246, 192, 84),
        .ok               = RGB(96, 214, 166),
        .info             = RGB(122, 192, 255),
    },
    [THEME_AMBER] = {
        .name             = "Desert Dusk",
        .is_light         = false,
        .default_wp       = 6,
        .wp_base          = RGB(16, 9, 12),
        .wp_top           = RGB(38, 16, 28),
        .wp_glow1         = RGB(232, 112, 52),
        .wp_glow2         = RGB(186, 58, 104),
        .wp_glow3         = RGB(250, 182, 82),
        .wp_glow4         = RGB(240, 124, 92),
        .menubar_bg       = ARGB(148, 28, 17, 18),
        .dock_bg          = ARGB(142, 28, 18, 19),
        .glass_tint       = ARGB(142, 26, 16, 18),
        .glass_hi         = ARGB(60, 255, 228, 198),
        .glass_border     = ARGB(42, 240, 206, 176),
        .glass_shadow     = 0x0A0202,
        .border_light     = ARGB(54, 252, 224, 190),
        .border_subtle    = ARGB(30, 234, 202, 172),
        .win_bg           = ARGB(242, 25, 19, 19),
        .win_glass        = ARGB(172, 22, 15, 16),
        .win_border       = ARGB(46, 255, 224, 198),
        .win_title_active = ARGB(172, 32, 24, 23),
        .win_title_idle   = ARGB(142, 25, 19, 18),
        .title_top        = ARGB(188, 42, 31, 29),
        .sidebar_tint     = ARGB(92, 12, 7, 7),
        .card_bg          = ARGB(178, 34, 26, 24),
        .card_bg_alt      = ARGB(204, 44, 34, 31),
        .term_bg          = ARGB(108, 14, 9, 9),
        .surface_hover    = ARGB(24, 255, 255, 255),
        .track_bg         = ARGB(38, 255, 255, 255),
        .pill_bg          = ARGB(26, 255, 255, 255),
        .text_primary     = RGB(246, 236, 224),
        .text_secondary   = RGB(190, 168, 150),
        .text_muted       = RGB(130, 110, 94),
        .accent           = RGB(242, 168, 76),
        .accent_soft      = ARGB(46, 242, 168, 76),
        .accent_hover     = RGB(255, 192, 110),
        .accent_text      = RGB(28, 16, 8),
        .sel_bg           = ARGB(234, 238, 162, 74),
        .danger           = RGB(240, 96, 86),
        .warn             = RGB(246, 194, 74),
        .ok               = RGB(144, 208, 118),
        .info             = RGB(132, 186, 234),
    },
    [THEME_IVORY] = {
        .name             = "Ivory Terrace",
        .is_light         = true,
        .default_wp       = 8,
        .wp_base          = RGB(238, 233, 222),
        .wp_top           = RGB(248, 244, 236),
        .wp_glow1         = RGB(196, 212, 174),
        .wp_glow2         = RGB(224, 216, 196),
        .wp_glow3         = RGB(242, 234, 214),
        .wp_glow4         = RGB(180, 200, 162),
        .menubar_bg       = ARGB(175, 250, 248, 242),
        .dock_bg          = ARGB(168, 248, 245, 238),
        .glass_tint       = ARGB(166, 250, 247, 240),
        .glass_hi         = ARGB(185, 255, 255, 255),
        .glass_border     = ARGB(52, 42, 48, 36),
        .glass_shadow     = 0x1A1812,
        .border_light     = ARGB(190, 255, 255, 255),
        .border_subtle    = ARGB(34, 48, 52, 40),
        .win_bg           = ARGB(242, 248, 245, 239),
        .win_glass        = ARGB(182, 250, 248, 242),
        .win_border       = ARGB(48, 42, 48, 36),
        .win_title_active = ARGB(184, 246, 243, 236),
        .win_title_idle   = ARGB(156, 240, 237, 229),
        .title_top        = ARGB(202, 255, 253, 248),
        .sidebar_tint     = ARGB(64, 62, 66, 52),
        .card_bg          = ARGB(196, 255, 254, 250),
        .card_bg_alt      = ARGB(216, 241, 238, 230),
        .term_bg          = ARGB(102, 248, 246, 240),
        .surface_hover    = ARGB(20, 32, 38, 24),
        .track_bg         = ARGB(30, 38, 44, 30),
        .pill_bg          = ARGB(22, 48, 56, 38),
        .text_primary     = RGB(28, 34, 24),
        .text_secondary   = RGB(74, 84, 66),
        .text_muted       = RGB(122, 130, 112),
        .accent           = RGB(92, 128, 52),
        .accent_soft      = ARGB(38, 92, 128, 52),
        .accent_hover     = RGB(74, 108, 38),
        .accent_text      = RGB(252, 253, 248),
        .sel_bg           = ARGB(228, 96, 134, 56),
        .danger           = RGB(204, 58, 52),
        .warn             = RGB(188, 124, 18),
        .ok               = RGB(52, 138, 66),
        .info             = RGB(42, 114, 178),
    },
};
#else
extern const Theme g_themes[THEME_COUNT];
#endif
