#pragma once

#include <olive/types.h>

#define PTE_P     (1ULL << 0)
#define PTE_RW    (1ULL << 1)
#define PTE_USER  (1ULL << 2)
#define PTE_PWT   (1ULL << 3)
#define PTE_PCD   (1ULL << 4)
#define PTE_PS    (1ULL << 7)
#define PTE_PAT4K (1ULL << 7)
#define PTE_OWNED (1ULL << 9) /* OS-available bit: frame owned privately by process */
#define PTE_NX    (1ULL << 63)

#define PTE_ADDR_MASK 0x000FFFFFFFFFF000ULL

#define MMIO_VIRT_BASE 0xFFFFA00000000000ULL
#define HEAP_VIRT_BASE 0xFFFFB00000000000ULL

void  vmm_init(void);
u64   vmm_kernel_pml4(void);
u64   vmm_create_user_pml4(void);
void  vmm_destroy_user_pml4(u64 pml4_phys);

bool  vmm_map_page(u64 pml4_phys, u64 virt, u64 phys, u64 flags);
void  vmm_unmap_page(u64 pml4_phys, u64 virt);
u64   vmm_virt_to_phys(u64 pml4_phys, u64 virt);
void *vmm_map_mmio(u64 phys, usize size);
void  vmm_upgrade_fb_wc(u64 fb_virt, usize size);

bool  vmm_validate_user_range(u64 pml4_phys, u64 va, usize len, bool require_write);
void  vmm_invlpg(u64 virt);
void  vmm_init_tlb_shootdown(void);
void  vmm_tlb_shootdown(u64 pml4_phys, u64 va, usize num_pages);
