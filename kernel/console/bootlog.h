#pragma once

#include <olive/types.h>
#include <olive/bootinfo.h>

void bootlog_init(const OliveBootInfo *bi);
void bootlog_prepare_warm_reset(u32 reason_flag);
usize bootlog_status_text(char *buf, usize cap);
bool bootlog_survived(void);
