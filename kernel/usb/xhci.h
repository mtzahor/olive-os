#pragma once

#include <olive/types.h>

void xhci_init(void);
void xhci_start_poll_thread(void);
void xhci_poll_once(void);
bool xhci_present(void);
u32  xhci_kbd_count(void);
u32  xhci_status_text(char *buf, usize max_len);
