#pragma once
#include <olive/types.h>
#include <olive/time_tz.h>

u64 timer_now_ns(void);
u64 timer_wall_unix_sec(void);
void timer_get_time_info(OliveTimeInfo *out);
