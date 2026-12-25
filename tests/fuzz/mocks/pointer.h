#pragma once
#include <olive/types.h>
#include <olive/input.h>

void input_push_rel(i32 dx, i32 dy, i32 wheel, u32 buttons);
void input_push_abs(i32 x, i32 y, u32 buttons);
void input_screen_size(u32 *w, u32 *h);
