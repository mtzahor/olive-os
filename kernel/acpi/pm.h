#pragma once

#include <olive/types.h>
#include <olive/acpi.h>

void pm_init(void);
bool pm_selftest(void);
i64  pm_set_lid_map(const OliveAcpiLidMap *map);
i64  pm_set_lid_cfg(u32 policy, u32 sim_mode);
u32  pm_read_lid_state(void);
void pm_set_display_blank(bool blank);
void pm_get_info(OlivePmInfo *out);
i64  pm_suspend(const OlivePmSuspendReq *req, OlivePmResult *out);
const char *pm_wake_reason_name(u32 reason);
