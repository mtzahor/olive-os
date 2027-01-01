#pragma once

#include <olive/types.h>
#include <olive/bootlog.h>

#define OLIVE_BOOT_MAGIC 0x4F4C495645424F54ULL /* "OLIVEBOT" */
#define OLIVE_BOOT_VERSION 1

typedef enum {
    OLIVE_MEM_USABLE          = 1,
    OLIVE_MEM_RESERVED        = 2,
    OLIVE_MEM_ACPI_RECLAIM    = 3,
    OLIVE_MEM_ACPI_NVS        = 4,
    OLIVE_MEM_MMIO            = 5,
    OLIVE_MEM_LOADER_DATA     = 6, /* BootInfo, page tables, kernel, initrd (reclaim later) */
    OLIVE_MEM_BOOT_RECLAIM    = 7, /* EFI boot services code/data (usable after handoff) */
    OLIVE_MEM_KERNEL          = 8,
    OLIVE_MEM_FRAMEBUFFER     = 9,
} OliveMemType;

typedef struct {
    u64 phys_start;
    u64 num_pages; /* 4 KiB pages */
    u32 type;      /* OliveMemType */
    u32 reserved;
} OliveMemRegion;

typedef enum {
    OLIVE_FB_BGRX = 1,
    OLIVE_FB_RGBX = 2,
} OliveFbFormat;

typedef struct {
    u64 phys_base;
    u64 virt_base;
    u64 size_bytes;
    u32 width;
    u32 height;
    u32 pixels_per_scanline;
    u32 format; /* OliveFbFormat */
} OliveFramebuffer;

typedef struct {
    u64 magic;
    u32 version;
    u32 size;

    u64 hhdm_base;
    u64 max_phys_addr;

    u64 kernel_phys_base;
    u64 kernel_virt_base;
    u64 kernel_size;

    u64 init_phys_base;
    u64 init_size;

    u64 shell_phys_base;
    u64 shell_size;

    u64 ramfs_phys_base;
    u64 ramfs_size;

    u64 desktop_phys_base;
    u64 desktop_size;

    u64 netd_phys_base;
    u64 netd_size;

    u64 rtw_fw_phys_base;
    u64 rtw_fw_size;

    u64 wallpaper_phys_base;
    u64 wallpaper_size;

    u64 apps_phys_base;
    u64 apps_size;

    u64 rsdp_phys;
    u32 rsdp_revision;
    u32 reserved0;

    OliveFramebuffer fb;

    u64 mmap_phys; /* Physical address of OliveMemRegion[] */
    u32 mmap_count;
    u32 reserved1;

    OliveBootLogBootInfo bootlog;

    u64 kernel_elf_phys;
    u64 kernel_elf_size;
    u64 bootx64_phys_base;
    u64 bootx64_size;
    u64 buildid_phys_base;
    u64 buildid_size;
    u64 boot_unix_sec;
    u32 boot_time_valid;
    i16 boot_tz_offset_min; /* minutes east of UTC from UEFI EFI_TIME.TimeZone */
    u16 boot_tz_valid;
} OliveBootInfo;

_Static_assert(sizeof(OliveBootInfo) < 4096, "OliveBootInfo must fit in one 4 KiB page");
