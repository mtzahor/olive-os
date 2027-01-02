#pragma once

#include <olive/types.h>

/* Auto-detects COM1 UART (0x3F8) so real laptops without legacy serial do not hang. */
void serial_init(void);
bool serial_present(void);
void serial_putc(char c);
void serial_write(const char *s, usize len);
int  serial_try_getc(void);
bool serial_has_rx(void);
