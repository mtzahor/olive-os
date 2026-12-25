#pragma once

#include <olive/types.h>

bool e1000_init(void);
bool e1000_present(void);
bool e1000_link_up(void);
void e1000_get_mac(u8 mac[6]);
u16  e1000_vendor_id(void);
u16  e1000_device_id(void);
const char *e1000_name(void);
u64  e1000_tx_packets(void);
u64  e1000_rx_packets(void);

i64  e1000_tx(const u8 *frame, usize len);
i64  e1000_rx(u8 *out, usize max_len);
