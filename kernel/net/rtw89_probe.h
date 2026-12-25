#pragma once

#include <olive/types.h>
#include <olive/net.h>

void net_hw_init(u64 rtw_fw_phys, u64 rtw_fw_size);
void net_hw_info(OliveNetInfo *out);
i64  net_hw_tx(const u8 *frame, usize len);
i64  net_hw_rx(u8 *out, usize max_len, u64 timeout_ms);
u32  net_hw_status_text(char *buf, usize max_len);
