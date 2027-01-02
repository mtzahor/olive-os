#pragma once

#include <olive/types.h>

void ps2_init(void);
void ps2_start_poll_thread(void);
void ps2_poll_once(void);
bool ps2_present(void);
