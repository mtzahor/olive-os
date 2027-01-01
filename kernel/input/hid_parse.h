#pragma once

#include <olive/types.h>

#define HID_MAX_CONTACTS 5

typedef struct {
    bool present;
    bool is_signed;
    u16  bit_off;
    u8   bit_size;
    i32  log_min;
    i32  log_max;
} HidField;

typedef struct {
    HidField tip;
    HidField confidence;
    HidField contact_id;
    HidField x;
    HidField y;
} HidContactSlot;

typedef struct {
    u16  id;
    i32  x;
    i32  y;
    bool active;
} HidTouchContact;

typedef struct {
    bool           valid;
    bool           is_abs;
    bool           is_touchpad;
    bool           has_report_id;
    u8             report_id;
    HidField       x;
    HidField       y;
    HidField       wheel;
    HidField       buttons;
    HidField       tip;
    HidField       contact_count;
    HidField       click_btn;
    u8             slot_count;
    HidContactSlot slots[HID_MAX_CONTACTS];
    u8             input_mode_report_id;
    u8             input_mode_len;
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

    /* Parallel / Hybrid multi-contact frame assembly */
    u8              frame_expected;
    u8              frame_seen;
    u8              frame_active_cnt;
    u8              frame_reported_cc;
    HidTouchContact frame_contacts[HID_MAX_CONTACTS];
    u64             frame_start_ns;

    /* Previous completed frame contacts */
    u8              prev_contact_cnt;
    HidTouchContact prev_contacts[HID_MAX_CONTACTS];

    /* Two-finger swipe & sub-tick scroll accumulator */
    bool two_finger_down;
    bool scroll_active;
    u8   max_contacts_seen;
    i32  scroll_start_x;
    i32  scroll_start_y;
    i32  scroll_last_x;
    i32  scroll_last_y;
    i64  scroll_acc_x;
    i64  scroll_acc_y;
} HidPointerState;

bool hid_parse_descriptor(const u8 *desc, usize len, HidPointerLayout *out);
bool hid_parse_descriptor_ex(const u8 *desc, usize len, HidPointerLayout *primary, HidPointerLayout *alt_mouse);
void hid_process_pointer_report(HidPointerState *st, const u8 *buf, usize len);
bool hid_state_needs_more_packets(const HidPointerState *st);
bool hid_parse_selftest(void);
