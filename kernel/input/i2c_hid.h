#pragma once

#include <olive/types.h>

void i2c_hid_init(void);
void i2c_hid_start_poll_thread(void);
bool i2c_hid_present(void);
