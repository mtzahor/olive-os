#pragma once

#include <olive/types.h>
#include <olive/bootinfo.h>
#include <olive/time_tz.h>

#define TIMER_HZ 250U /* 4 ms preemptive scheduling tick for fluid UI & input */

void timer_init(void);
void timer_init_ap(void);
void timer_set_slow_tick(bool slow);
void timer_init_wall_clock(const OliveBootInfo *bi);
bool timer_resync_wall_clock(void);
bool timer_has_hpet(void);
u64  timer_ticks(void);
u64  timer_freq_hz(void);
u64  timer_tsc_freq_hz(void);
u64  timer_now_ns(void);
u64  timer_wall_unix_sec(void);
void timer_get_time_info(OliveTimeInfo *out);
i64  timer_set_timezone(const char *tz_spec);
i64  timer_set_wall_unix_sec(u64 unix_sec);
const char *timer_wall_clock_source(void);
void timer_busy_wait_us(u64 us);
