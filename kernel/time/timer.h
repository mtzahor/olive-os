#pragma once

#include <olive/types.h>

#define TIMER_HZ 250U /* 4 ms preemptive scheduling tick for fluid UI & input */

void timer_init(void);
void timer_init_ap(void);
bool timer_has_hpet(void);
u64  timer_ticks(void);
u64  timer_freq_hz(void);
u64  timer_tsc_freq_hz(void);
u64  timer_now_ns(void);
void timer_busy_wait_us(u64 us);
