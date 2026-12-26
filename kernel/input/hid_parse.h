#pragma once

#include <olive/types.h>

typedef struct {
    bool present;
    bool is_signed;
    u16  bit_off;
    u8   bit_size;
    i32  log_min;
    i32  log_max;
} HidField;

typedef struct {
    bool     valid;
    bool     is_abs;
    bool     is_touchpad;
    bool     has_report_id;
    u8       report_id;
    HidField x;
    HidField y;
    HidField wheel;
    HidField buttons;
    HidField tip;
    HidField contact_count;
    HidField click_btn;
    u8       input_mode_report_id;
    u8       input_mode_len;
} HidPointerLayout;

typedef struct {
    HidPointerLayout layout;
    bool             has_alt;
    HidPointerLayout alt_layout;
    bool touch_down;
    bool scrolling;
    i32  last_x;
    i32  last_y;
    i32  start_x;
    i32  start_y;
    i64  acc_x;
    i64  acc_y;
    u64  touch_start_ns;
    u32  prev_btns;
    u64  rx_packets;
} HidPointerState;

bool hid_parse_descriptor(const u8 *desc, usize len, HidPointerLayout *out);
bool hid_parse_descriptor_ex(const u8 *desc, usize len, HidPointerLayout *primary, HidPointerLayout *alt_mouse);
void hid_process_pointer_report(HidPointerState *st, const u8 *buf, usize len);
bool hid_parse_selftest(void);
