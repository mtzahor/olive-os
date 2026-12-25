#pragma once

#include <olive/types.h>

void kbd_init(void);
void kbd_push_char(char c);
bool kbd_try_pop(char *out);
char kbd_read_blocking(void);

void kbd_ps2_scancode(u8 sc);
void kbd_hid_report(const u8 report[8]);
