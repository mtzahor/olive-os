#pragma once

#include <olive/types.h>
#include <olive/wm_proto.h>
#include "themes_data.h"

#define OLIVE_ICON_MASTER_SZ 128

enum {
    ICON_SLOT_LAUNCHER = APP_COUNT,
    ICON_SLOT_POWER    = APP_COUNT + 1,
    ICON_SLOT_COUNT    = APP_COUNT + 2,
};

void olive_icon_render_master(u32 *out_premul_argb, int slot, ThemeId theme_id, u32 day_of_month);
void olive_icon_cache_invalidate(void);
void olive_icon_set_day(u32 day_of_month);
const u32 *olive_icon_get_master(int slot, ThemeId theme_id);
