#pragma once
#include <olive/types.h>

#define PTE_RW        (1ULL << 1)
#define PTE_USER      (1ULL << 2)
#define PTE_OWNED     (1ULL << 9)
#define PTE_NX        (1ULL << 63)
#define PTE_ADDR_MASK 0x000FFFFFFFFFF000ULL

u64   vmm_virt_to_phys(u64 pml4_phys, u64 va);
bool  vmm_map_page(u64 pml4_phys, u64 va, u64 phys, u64 flags);
void *phys_to_virt(u64 phys);
