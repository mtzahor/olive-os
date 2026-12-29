#include "pmm.h"
#include "lib/string.h"
#include "console/kprintf.h"
#include "sync/spinlock.h"

static Spinlock g_pmm_lock = SPINLOCK_INIT;
static u8  *g_bitmap = NULL;
static u64  g_total_frames = 0;
static u64  g_bitmap_bytes = 0;
static u64  g_usable_frames = 0;
static u64  g_free_frames = 0;
static u64  g_max_phys = 0;
static u64  g_last_idx = 256; /* skip low 1 MiB */

#define PMM_MAX_RAM_REGIONS 128
typedef struct {
    u64 start;
    u64 end;
} RamRange;
static RamRange g_ram_regions[PMM_MAX_RAM_REGIONS];
static u32 g_ram_region_count = 0;

#define PMM_MAX_USABLE_REGIONS 256
static RamRange g_usable_ram_ranges[PMM_MAX_USABLE_REGIONS];
static u32 g_usable_ram_count = 0;

static void record_ram_range(u64 start, u64 size) {
    if (size == 0) return;
    u64 end = (size > (~0ULL) - start) ? (~0ULL) : (start + size);
    if (g_ram_region_count < PMM_MAX_RAM_REGIONS) {
        g_ram_regions[g_ram_region_count].start = start;
        g_ram_regions[g_ram_region_count].end = end;
        g_ram_region_count++;
    }
}

static void record_usable_ram_range(u64 start, u64 size) {
    if (size == 0) return;
    u64 end = (size > (~0ULL) - start) ? (~0ULL) : (start + size);
    if (g_usable_ram_count < PMM_MAX_USABLE_REGIONS) {
        g_usable_ram_ranges[g_usable_ram_count].start = start;
        g_usable_ram_ranges[g_usable_ram_count].end = end;
        g_usable_ram_count++;
    }
}

static inline void bm_set(u64 frame) {
    g_bitmap[frame >> 3] |= (u8)(1U << (frame & 7));
}

static inline void bm_clear(u64 frame) {
    g_bitmap[frame >> 3] &= (u8)~(1U << (frame & 7));
}

static inline bool bm_test(u64 frame) {
    return (g_bitmap[frame >> 3] & (u8)(1U << (frame & 7))) != 0;
}

static void mark_range_used(u64 start, u64 size) {
    if (size == 0) return;
    if (size > (~0ULL) - start) size = (~0ULL) - start;
    u64 f_start = ALIGN_DOWN(start, PAGE_SIZE) / PAGE_SIZE;
    u64 end_addr = start + size;
    u64 f_end = (end_addr > (~0ULL) - (PAGE_SIZE - 1))
        ? g_total_frames
        : (ALIGN_UP(end_addr, PAGE_SIZE) / PAGE_SIZE);
    if (f_end > g_total_frames) f_end = g_total_frames;
    for (u64 f = f_start; f < f_end; f++) {
        if (!bm_test(f)) {
            bm_set(f);
            if (g_free_frames > 0) g_free_frames--;
        }
    }
}

static void mark_range_free(u64 start, u64 num_pages) {
    if (num_pages == 0) return;
    if (start > (~0ULL) - (PAGE_SIZE - 1)) return;
    u64 f_start = ALIGN_UP(start, PAGE_SIZE) / PAGE_SIZE;
    if (f_start >= g_total_frames) return;
    u64 avail = g_total_frames - f_start;
    u64 f_end = (num_pages > avail) ? g_total_frames : (f_start + num_pages);
    for (u64 f = f_start; f < f_end; f++) {
        if (f < 256) continue; /* keep low 1 MiB permanently reserved */
        if (bm_test(f)) {
            bm_clear(f);
            g_free_frames++;
            g_usable_frames++;
        }
    }
}

void pmm_init(const OliveBootInfo *bi) {
    const OliveMemRegion *mmap = (const OliveMemRegion *)phys_to_virt(bi->mmap_phys);
    g_ram_region_count = 0;
    g_usable_ram_count = 0;
    u64 max_addr = 0;
    for (u32 i = 0; i < bi->mmap_count; i++) {
        u32 t = mmap[i].type;
        if (t == OLIVE_MEM_USABLE ||
            t == OLIVE_MEM_BOOT_RECLAIM ||
            t == OLIVE_MEM_LOADER_DATA ||
            t == OLIVE_MEM_ACPI_RECLAIM ||
            t == OLIVE_MEM_ACPI_NVS ||
            t == OLIVE_MEM_KERNEL) {
            u64 rsz = mmap[i].num_pages * PAGE_SIZE;
            record_ram_range(mmap[i].phys_start, rsz);
        }
        /* Strictly exclude ACPI_RECLAIM and ACPI_NVS here; only usable OS RAM
         * and firmware-loaded boot images are recorded. */
        if (t == OLIVE_MEM_USABLE ||
            t == OLIVE_MEM_BOOT_RECLAIM ||
            t == OLIVE_MEM_LOADER_DATA ||
            t == OLIVE_MEM_KERNEL) {
            u64 rsz = mmap[i].num_pages * PAGE_SIZE;
            record_usable_ram_range(mmap[i].phys_start, rsz);
        }
        if (t == OLIVE_MEM_USABLE ||
            t == OLIVE_MEM_BOOT_RECLAIM ||
            t == OLIVE_MEM_LOADER_DATA) {
            u64 end = mmap[i].phys_start + mmap[i].num_pages * PAGE_SIZE;
            if (end > max_addr) max_addr = end;
        }
    }
    record_ram_range(bi->kernel_phys_base, bi->kernel_size);
    record_ram_range(bi->init_phys_base, bi->init_size);
    record_ram_range(bi->shell_phys_base, bi->shell_size);
    record_ram_range(bi->ramfs_phys_base, bi->ramfs_size);
    record_ram_range(bi->desktop_phys_base, bi->desktop_size);
    record_ram_range(bi->netd_phys_base, bi->netd_size);
    record_usable_ram_range(bi->kernel_phys_base, bi->kernel_size);
    record_usable_ram_range(bi->init_phys_base, bi->init_size);
    record_usable_ram_range(bi->shell_phys_base, bi->shell_size);
    record_usable_ram_range(bi->ramfs_phys_base, bi->ramfs_size);
    record_usable_ram_range(bi->desktop_phys_base, bi->desktop_size);
    record_usable_ram_range(bi->netd_phys_base, bi->netd_size);
    if (bi->rtw_fw_phys_base != 0 && bi->rtw_fw_size != 0) {
        record_ram_range(bi->rtw_fw_phys_base, bi->rtw_fw_size);
        record_usable_ram_range(bi->rtw_fw_phys_base, bi->rtw_fw_size);
    }
    if (bi->wallpaper_phys_base != 0 && bi->wallpaper_size != 0) {
        record_ram_range(bi->wallpaper_phys_base, bi->wallpaper_size);
        record_usable_ram_range(bi->wallpaper_phys_base, bi->wallpaper_size);
    }
    if (bi->apps_phys_base != 0 && bi->apps_size != 0) {
        record_ram_range(bi->apps_phys_base, bi->apps_size);
        record_usable_ram_range(bi->apps_phys_base, bi->apps_size);
    }
    if (bi->kernel_elf_phys != 0 && bi->kernel_elf_size != 0) {
        record_ram_range(bi->kernel_elf_phys, bi->kernel_elf_size);
        record_usable_ram_range(bi->kernel_elf_phys, bi->kernel_elf_size);
    }
    if (bi->bootx64_phys_base != 0 && bi->bootx64_size != 0) {
        record_ram_range(bi->bootx64_phys_base, bi->bootx64_size);
        record_usable_ram_range(bi->bootx64_phys_base, bi->bootx64_size);
    }
    if (bi->buildid_phys_base != 0 && bi->buildid_size != 0) {
        record_ram_range(bi->buildid_phys_base, bi->buildid_size);
        record_usable_ram_range(bi->buildid_phys_base, bi->buildid_size);
    }
    u64 mmap_sz = ALIGN_UP((u64)bi->mmap_count * (u64)sizeof(OliveMemRegion), PAGE_SIZE);
    record_ram_range(bi->mmap_phys, mmap_sz);
    record_ram_range((u64)bi - HHDM_BASE, PAGE_SIZE);
    record_usable_ram_range(bi->mmap_phys, mmap_sz);
    record_usable_ram_range((u64)bi - HHDM_BASE, PAGE_SIZE);
    if (bi->bootlog.reserved_ok) {
        record_ram_range(bi->bootlog.phys_addr, bi->bootlog.size_bytes);
        record_usable_ram_range(bi->bootlog.phys_addr, bi->bootlog.size_bytes);
    }
    g_max_phys = ALIGN_UP(max_addr, PAGE_SIZE);
    g_total_frames = g_max_phys / PAGE_SIZE;
    g_bitmap_bytes = ALIGN_UP((g_total_frames + 7) / 8, PAGE_SIZE);

    /* Place bitmap in the first USABLE region above 1 MiB that fits */
    u64 bitmap_phys = 0;
    for (u32 i = 0; i < bi->mmap_count; i++) {
        if (mmap[i].type != OLIVE_MEM_USABLE) continue;
        u64 start = mmap[i].phys_start;
        u64 size  = mmap[i].num_pages * PAGE_SIZE;
        if (start < 0x100000ULL) {
            if (start + size <= 0x100000ULL) continue;
            size = (start + size) - 0x100000ULL;
            start = 0x100000ULL;
        }
        start = ALIGN_UP(start, PAGE_SIZE);
        if (size >= g_bitmap_bytes) {
            bitmap_phys = start;
            break;
        }
    }
    if (bitmap_phys == 0) {
        kpanic("PMM: could not find memory region for %lu-byte frame bitmap", g_bitmap_bytes);
    }

    g_bitmap = (u8 *)phys_to_virt(bitmap_phys);
    memset(g_bitmap, 0xFF, g_bitmap_bytes); /* start all used */
    g_usable_frames = 0;
    g_free_frames = 0;

    /* Free usable and reclaimed EFI boot-services regions */
    for (u32 i = 0; i < bi->mmap_count; i++) {
        if (mmap[i].type == OLIVE_MEM_USABLE || mmap[i].type == OLIVE_MEM_BOOT_RECLAIM) {
            mark_range_free(mmap[i].phys_start, mmap[i].num_pages);
        }
    }

    /* Re-protect bitmap, kernel, init ELF, BootInfo, and memory map */
    mark_range_used(bitmap_phys, g_bitmap_bytes);
    mark_range_used(bi->kernel_phys_base, bi->kernel_size);
    mark_range_used(bi->init_phys_base, bi->init_size);
    mark_range_used(bi->shell_phys_base, bi->shell_size);
    mark_range_used(bi->ramfs_phys_base, bi->ramfs_size);
    mark_range_used(bi->desktop_phys_base, bi->desktop_size);
    mark_range_used(bi->netd_phys_base, bi->netd_size);
    if (bi->rtw_fw_phys_base != 0 && bi->rtw_fw_size != 0) {
        mark_range_used(bi->rtw_fw_phys_base, bi->rtw_fw_size);
    }
    if (bi->wallpaper_phys_base != 0 && bi->wallpaper_size != 0) {
        mark_range_used(bi->wallpaper_phys_base, bi->wallpaper_size);
    }
    if (bi->apps_phys_base != 0 && bi->apps_size != 0) {
        mark_range_used(bi->apps_phys_base, bi->apps_size);
    }
    if (bi->kernel_elf_phys != 0 && bi->kernel_elf_size != 0) {
        mark_range_used(bi->kernel_elf_phys, bi->kernel_elf_size);
    }
    if (bi->bootx64_phys_base != 0 && bi->bootx64_size != 0) {
        mark_range_used(bi->bootx64_phys_base, bi->bootx64_size);
    }
    if (bi->buildid_phys_base != 0 && bi->buildid_size != 0) {
        mark_range_used(bi->buildid_phys_base, bi->buildid_size);
    }
    u64 mmap_bytes = ALIGN_UP((u64)bi->mmap_count * (u64)sizeof(OliveMemRegion), PAGE_SIZE);
    if (mmap_bytes < 4 * PAGE_SIZE) mmap_bytes = 4 * PAGE_SIZE;
    mark_range_used(bi->mmap_phys, mmap_bytes);
    mark_range_used((u64)bi - HHDM_BASE, PAGE_SIZE);
    mark_range_used(0, 0x100000ULL);
    if (bi->bootlog.reserved_ok) {
        mark_range_used(bi->bootlog.phys_addr, bi->bootlog.size_bytes);
    }
    if (bi->fb.phys_base != 0 && bi->fb.size_bytes != 0) {
        mark_range_used(bi->fb.phys_base, bi->fb.size_bytes);
    }
}

u64 pmm_alloc_frame(void) {
    u64 flags = spin_lock_irqsave(&g_pmm_lock);
    u64 res = 0;
    for (u64 i = 0; i < g_total_frames; i++) {
        u64 f = g_last_idx + i;
        if (f >= g_total_frames) f -= g_total_frames;
        if (f < 256) continue;
        if (!bm_test(f)) {
            bm_set(f);
            g_free_frames--;
            g_last_idx = (f + 1 < g_total_frames) ? f + 1 : 256;
            res = f * PAGE_SIZE;
            break;
        }
    }
    spin_unlock_irqrestore(&g_pmm_lock, flags);
    return res;
}

u64 pmm_alloc_zero(void) {
    u64 phys = pmm_alloc_frame();
    if (phys != 0) {
        memset(phys_to_virt(phys), 0, PAGE_SIZE);
    }
    return phys;
}

u64 pmm_alloc_zero_below(u64 limit_phys) {
    u64 flags = spin_lock_irqsave(&g_pmm_lock);
    u64 max_f = limit_phys / PAGE_SIZE;
    if (max_f > g_total_frames) max_f = g_total_frames;
    u64 res = 0;
    for (u64 f = 256; f < max_f; f++) {
        if (!bm_test(f)) {
            bm_set(f);
            g_free_frames--;
            res = f * PAGE_SIZE;
            break;
        }
    }
    spin_unlock_irqrestore(&g_pmm_lock, flags);
    if (res != 0) memset(phys_to_virt(res), 0, PAGE_SIZE);
    return res;
}

u64 pmm_alloc_contiguous(usize frame_count) {
    if (frame_count == 0) return 0;
    u64 flags = spin_lock_irqsave(&g_pmm_lock);
    usize run = 0;
    u64 start = 0;
    u64 res = 0;
    for (u64 f = 256; f < g_total_frames; f++) {
        if (!bm_test(f)) {
            if (run == 0) start = f;
            run++;
            if (run == frame_count) {
                for (usize k = 0; k < frame_count; k++) bm_set(start + k);
                g_free_frames -= frame_count;
                res = start * PAGE_SIZE;
                break;
            }
        } else {
            run = 0;
        }
    }
    spin_unlock_irqrestore(&g_pmm_lock, flags);
    return res;
}

void pmm_free_frame(u64 phys) {
    if (!IS_ALIGNED(phys, PAGE_SIZE)) {
        kpanic("PMM: unaligned free 0x%lx", phys);
    }
    u64 f = phys / PAGE_SIZE;
    if (f < 256 || f >= g_total_frames) return;
    u64 flags = spin_lock_irqsave(&g_pmm_lock);
    if (!bm_test(f)) {
        spin_unlock_irqrestore(&g_pmm_lock, flags);
        kpanic("PMM: double free of frame 0x%lx", phys);
    }
    bm_clear(f);
    g_free_frames++;
    spin_unlock_irqrestore(&g_pmm_lock, flags);
}

void pmm_free_contiguous(u64 phys, usize frame_count) {
    for (usize i = 0; i < frame_count; i++) {
        pmm_free_frame(phys + i * PAGE_SIZE);
    }
}

u64 pmm_total_bytes(void) {
    return g_usable_frames * PAGE_SIZE;
}

u64 pmm_free_bytes(void) {
    return g_free_frames * PAGE_SIZE;
}

u64 pmm_max_phys(void) {
    return g_max_phys;
}

bool pmm_overlaps_ram(u64 phys, usize size) {
    if (size == 0 || size > (~0ULL) - phys) return true;
    if (phys < 0x100000ULL) return true; /* low 1 MiB (real-mode IVT/BDA/BIOS) */
    u64 end = phys + size;
    for (u32 i = 0; i < g_ram_region_count; i++) {
        if (phys < g_ram_regions[i].end && end > g_ram_regions[i].start) {
            return true;
        }
    }
    return false;
}

bool pmm_overlaps_usable_ram(u64 phys, usize size) {
    if (size == 0 || size > (~0ULL) - phys) return true;
    if (phys < 0x100000ULL) return true; /* low 1 MiB (real-mode IVT/BDA/BIOS) */
    u64 end = phys + size;
    for (u32 i = 0; i < g_usable_ram_count; i++) {
        if (phys < g_usable_ram_ranges[i].end && end > g_usable_ram_ranges[i].start) {
            return true;
        }
    }
    return false;
}
