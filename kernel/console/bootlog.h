#pragma once

#include <olive/types.h>
#include <olive/bootinfo.h>

void bootlog_init(const OliveBootInfo *bi);
void bootlog_push_locked(char c);
void bootlog_flush_locked(void);
NORETURN void bootlog_warm_reset(u32 reason_flag);
NORETURN void bootlog_test_corrupt_and_reset(void);
NORETURN void bootlog_test_partial_and_reset(void);

void bootlog_watchdog_enable(u64 timeout_ticks);
void bootlog_watchdog_disable(void);
void bootlog_watchdog_suspend(void);
void bootlog_watchdog_resume(void);
void bootlog_watchdog_pet(void);
void bootlog_desktop_watchdog_pet(u64 timeout_ms);
void bootlog_watchdog_tick(u64 rip);

usize bootlog_status_text(char *buf, usize cap);
bool bootlog_prev_saved(void);
