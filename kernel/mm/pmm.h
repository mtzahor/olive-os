#pragma once

#include <olive/types.h>
#include <olive/bootinfo.h>

void pmm_init(const OliveBootInfo *bi);
u64  pmm_alloc_frame(void);
u64  pmm_alloc_zero(void);
u64  pmm_alloc_zero_below(u64 limit_phys);
u64  pmm_alloc_contiguous(usize frame_count);
void pmm_free_frame(u64 phys);
void pmm_free_contiguous(u64 phys, usize frame_count);

u64  pmm_total_bytes(void);
u64  pmm_free_bytes(void);
u64  pmm_max_phys(void);
bool pmm_overlaps_ram(u64 phys, usize size);
bool pmm_overlaps_usable_ram(u64 phys, usize size);

static inline void *phys_to_virt(u64 phys) {
    return (void *)(phys + HHDM_BASE);
}
