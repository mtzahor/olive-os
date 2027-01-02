#pragma once

#include <olive/types.h>
#include <olive/input.h>

void input_init(u32 screen_w, u32 screen_h);
void input_push_key(u32 code, u32 mods);
void input_push_rel(i32 dx, i32 dy, i32 wheel, u32 buttons);
void input_push_abs(i32 x, i32 y, u32 buttons);
u32  input_poll(OliveInputEvent *out, u32 max_events, u64 timeout_ms);
void input_set_source_status(const char *name, const char *detail);
u32  input_status_text(char *buf, usize max_len);
void input_cursor_pos(i32 *x, i32 *y, u32 *buttons);
void input_screen_size(u32 *w, u32 *h);
void input_event_counts(u64 *moves, u64 *scrolls, u64 *btns);
u64  input_wake_event_count(void);
