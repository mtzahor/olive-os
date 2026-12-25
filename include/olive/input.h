#pragma once

#include <olive/types.h>

/* Unified input event types delivered by SYS_INPUT_POLL */
#define OLIVE_EVT_KEY_DOWN     1
#define OLIVE_EVT_MOUSE_MOVE   2
#define OLIVE_EVT_MOUSE_BTN    3
#define OLIVE_EVT_MOUSE_SCROLL 4

/* Special key codes (field: code) */
#define OLIVE_KEY_NONE    0
#define OLIVE_KEY_ENTER   '\n'
#define OLIVE_KEY_BS      '\b'
#define OLIVE_KEY_TAB     '\t'
#define OLIVE_KEY_ESC     27
#define OLIVE_KEY_UP      0x101
#define OLIVE_KEY_DOWN    0x102
#define OLIVE_KEY_LEFT    0x103
#define OLIVE_KEY_RIGHT   0x104
#define OLIVE_KEY_HOME    0x105
#define OLIVE_KEY_END     0x106
#define OLIVE_KEY_DELETE  0x107
#define OLIVE_KEY_PGUP    0x108
#define OLIVE_KEY_PGDN    0x109

/* Modifier bitmask */
#define OLIVE_MOD_SHIFT   (1U << 0)
#define OLIVE_MOD_CTRL    (1U << 1)
#define OLIVE_MOD_ALT     (1U << 2)

/* Mouse button bitmask */
#define OLIVE_BTN_LEFT    (1U << 0)
#define OLIVE_BTN_RIGHT   (1U << 1)
#define OLIVE_BTN_MIDDLE  (1U << 2)

typedef struct {
    u32 type;     /* OLIVE_EVT_* */
    u32 code;     /* special key code or ASCII, or button bit for MOUSE_BTN */
    i32 x;        /* absolute cursor X */
    i32 y;        /* absolute cursor Y */
    i32 dx;       /* relative delta X (or scroll delta X) */
    i32 dy;       /* relative delta Y (or scroll delta Y) */
    u32 buttons;  /* current OLIVE_BTN_* bitmask */
    u32 mods;     /* current OLIVE_MOD_* bitmask (or pressed=1/0 for MOUSE_BTN) */
} OliveInputEvent;

typedef struct {
    u64 virt_base;
    u32 width;
    u32 height;
    u32 pixels_per_scanline;
    u32 format;   /* OliveFbFormat */
    u32 reserved;
} OliveFbMapInfo;
