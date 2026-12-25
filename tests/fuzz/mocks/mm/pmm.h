#pragma once
#include <olive/types.h>

u64  pmm_alloc_zero(void);
void pmm_free_frame(u64 phys);
