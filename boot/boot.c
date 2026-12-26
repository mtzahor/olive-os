#include "uefi.h"
#include "elf.h"
#include <olive/bootinfo.h>

/* Freestanding memory helpers (UEFI compiler may emit calls to memset/memcpy) */
void *memset(void *dst, int val, usize n) {
    u8 *p = (u8 *)dst;
    while (n--) *p++ = (u8)val;
    return dst;
}

void *memcpy(void *dst, const void *src, usize n) {
    u8 *d = (u8 *)dst;
    const u8 *s = (const u8 *)src;
    while (n--) *d++ = *s++;
    return dst;
}

static EFI_SYSTEM_TABLE *g_st = NULL;
static EFI_BOOT_SERVICES *g_bs = NULL;
static u8 g_early_mmap[65536];

static void puts16(const CHAR16 *s);
static void put_hex64(u64 val);
static void put_dec(u64 val);

static bool ranges_overlap(u64 a, u64 a_sz, u64 b, u64 b_sz) {
    if (a_sz == 0 || b_sz == 0) return false;
    u64 a_end = (a_sz > (~0ULL) - a) ? (~0ULL) : (a + a_sz);
    u64 b_end = (b_sz > (~0ULL) - b) ? (~0ULL) : (b + b_sz);
    return a < b_end && b < a_end;
}

static bool is_ram_efi_type(u32 efi_type) {
    return efi_type == EfiConventionalMemory ||
           efi_type == EfiBootServicesData ||
           efi_type == EfiLoaderData ||
           efi_type == EfiPersistentMemory;
}

/* Probe fixed RAM marker slots BEFORE any file reads or page allocations.
 * Step 1: read-only check + reserve eligible slots as EfiLoaderData; NO disk writes. */
static void probe_warm_reset_markers(const EFI_LOADED_IMAGE_PROTOCOL *loaded, OliveRamProbeInfo *out) {
    memset(out, 0, sizeof(*out));
    out->slot_count = OLIVE_BOOTLOG_SLOT_COUNT;

    UINTN mmap_sz = sizeof(g_early_mmap);
    UINTN map_key = 0;
    UINTN desc_sz = 0;
    u32 desc_ver = 0;
    EFI_STATUS st = g_bs->GetMemoryMap(&mmap_sz, (EFI_MEMORY_DESCRIPTOR *)g_early_mmap,
                                       &map_key, &desc_sz, &desc_ver);
    if (EFI_ERROR(st) || desc_sz == 0) {
        puts16(u"[OLIVE BOOT] RAM probe: GetMemoryMap failed (");
        put_hex64(st);
        puts16(u")\r\n");
        return;
    }

    u64 img_base = (u64)loaded->ImageBase;
    u64 img_size = loaded->ImageSize;
    u64 best_seq = 0;
    u64 best_boot_id = 0;

    /* Phase A: read-only inspection (zero UEFI allocations) */
    for (u32 i = 0; i < OLIVE_BOOTLOG_SLOT_COUNT; i++) {
        OliveRamProbeSlot *slot = &out->slots[i];
        u64 phys = olive_bootlog_slot_addr(i);
        u32 size = olive_bootlog_slot_size(i);
        slot->phys_addr = phys;
        slot->size_bytes = size;
        slot->efi_mem_type = 0xFFFFFFFFU;
        slot->status = OLIVE_PROBE_UNAVAIL;

        if (ranges_overlap(phys, size, img_base, img_size)) continue;
        if ((u64)size > (~0ULL) - phys) continue;
        u64 end = phys + size;

        for (UINTN off = 0; off + desc_sz <= mmap_sz; off += desc_sz) {
            const EFI_MEMORY_DESCRIPTOR *d = (const EFI_MEMORY_DESCRIPTOR *)(g_early_mmap + off);
            if (d->NumberOfPages > (~0ULL) / PAGE_SIZE) continue;
            u64 d_len = d->NumberOfPages * PAGE_SIZE;
            if (d_len > (~0ULL) - d->PhysicalStart) continue;
            u64 d_end = d->PhysicalStart + d_len;
            if (d->PhysicalStart <= phys && end <= d_end) {
                slot->efi_mem_type = d->Type;
                break;
            }
        }

        if (!is_ram_efi_type(slot->efi_mem_type)) continue;

        slot->observed_qword0 = *(const volatile u64 *)phys;
        OliveBootLogHeader hdr;
        memcpy(&hdr, (const void *)phys, sizeof(hdr));
        if (hdr.magic == OLIVE_BOOTLOG_MAGIC) {
            u32 max_cap = size - (u32)sizeof(hdr);
            bool ok = (hdr.rev == OLIVE_BOOTLOG_FMT_REV) &&
                      (hdr.phys_addr == phys) &&
                      (olive_bootlog_hdr_crc(&hdr) == hdr.hdr_crc32) &&
                      (hdr.data_cap <= max_cap) &&
                      (hdr.data_len <= hdr.data_cap) &&
                      (olive_crc32((const u8 *)phys + sizeof(hdr), hdr.data_len) == hdr.data_crc32);
            if (ok) {
                slot->status = OLIVE_PROBE_SURVIVED;
                slot->prev_boot_id = hdr.boot_id;
                slot->prev_seq = hdr.seq;
                slot->prev_flags = hdr.flags;
                slot->prev_data_len = hdr.data_len;
                out->survived_count++;
                if (hdr.seq >= best_seq) {
                    best_seq = hdr.seq;
                    best_boot_id = hdr.boot_id;
                }
            } else {
                slot->status = OLIVE_PROBE_CORRUPT;
            }
        } else {
            slot->status = OLIVE_PROBE_ABSENT;
        }
    }

    /* Phase B: reserve eligible conventional RAM slots as EfiLoaderData */
    for (u32 i = 0; i < OLIVE_BOOTLOG_SLOT_COUNT; i++) {
        OliveRamProbeSlot *slot = &out->slots[i];
        if (slot->efi_mem_type != EfiConventionalMemory) continue;
        if (ranges_overlap(slot->phys_addr, slot->size_bytes, img_base, img_size)) continue;
        EFI_PHYSICAL_ADDRESS addr = slot->phys_addr;
        EFI_STATUS ast = g_bs->AllocatePages(AllocateAddress, EfiLoaderData,
                                             slot->size_bytes / PAGE_SIZE, &addr);
        if (!EFI_ERROR(ast) && addr == slot->phys_addr) {
            slot->reserved_ok = 1U;
            out->eligible_count++;
        }
    }

    if (out->survived_count > 0) {
        puts16(u"[OLIVE BOOT] RAM probe: SURVIVED (");
        put_dec(out->survived_count);
        puts16(u"/");
        put_dec(out->eligible_count);
        puts16(u" slots) prev_seq=");
        put_dec(best_seq);
        puts16(u" prev_boot_id=");
        put_hex64(best_boot_id);
        puts16(u"\r\n");
    } else {
        puts16(u"[OLIVE BOOT] RAM probe: COLD/ABSENT (0/");
        put_dec(out->eligible_count);
        puts16(u" slots)\r\n");
    }
}

static void puts16(const CHAR16 *s) {
    if (g_st && g_st->ConOut && g_st->ConOut->OutputString) {
        g_st->ConOut->OutputString(g_st->ConOut, s);
    }
}

static void put_hex64(u64 val) {
    static const CHAR16 hex[] = u"0123456789ABCDEF";
    CHAR16 buf[19];
    buf[0] = u'0';
    buf[1] = u'x';
    for (int i = 0; i < 16; i++) {
        buf[2 + i] = hex[(val >> ((15 - i) * 4)) & 0xF];
    }
    buf[18] = 0;
    puts16(buf);
}

static void put_dec(u64 val) {
    CHAR16 buf[24];
    int pos = 0;
    if (val == 0) {
        buf[pos++] = u'0';
    } else {
        CHAR16 tmp[24];
        int t = 0;
        while (val > 0) {
            tmp[t++] = (CHAR16)(u'0' + (val % 10));
            val /= 10;
        }
        while (t > 0) buf[pos++] = tmp[--t];
    }
    buf[pos] = 0;
    puts16(buf);
}

static void boot_halt(const CHAR16 *msg, EFI_STATUS status) {
    puts16(u"\r\n[OLIVE BOOT ERROR] ");
    puts16(msg);
    if (status != 0) {
        puts16(u" (status=");
        put_hex64(status);
        puts16(u")");
    }
    puts16(u"\r\nHalted.\r\n");
    for (;;) {
        __asm__ volatile("cli; hlt");
    }
}

static bool guid_eq(const EFI_GUID *a, const EFI_GUID *b) {
    if (a->Data1 != b->Data1 || a->Data2 != b->Data2 || a->Data3 != b->Data3) return false;
    for (int i = 0; i < 8; i++) {
        if (a->Data4[i] != b->Data4[i]) return false;
    }
    return true;
}

static u64 rdmsr(u32 msr) {
    u32 lo, hi;
    __asm__ volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(msr));
    return ((u64)hi << 32) | lo;
}

static void wrmsr(u32 msr, u64 val) {
    __asm__ volatile("wrmsr" :: "c"(msr), "a"((u32)val), "d"((u32)(val >> 32)));
}

/* Page table flags */
#define PTE_P   (1ULL << 0)
#define PTE_RW  (1ULL << 1)
#define PTE_PWT (1ULL << 3)
#define PTE_PS  (1ULL << 7)
#define PTE_NX  (1ULL << 63)

#define PTE_ADDR_MASK 0x000FFFFFFFFFF000ULL

static u64 alloc_page_zero(void) {
    EFI_PHYSICAL_ADDRESS addr = 0;
    EFI_STATUS st = g_bs->AllocatePages(AllocateAnyPages, EfiLoaderData, 1, &addr);
    if (EFI_ERROR(st)) boot_halt(u"AllocatePages(pt) failed", st);
    memset((void *)addr, 0, PAGE_SIZE);
    return addr;
}

static u64 *pt_get_next(u64 *table, u64 idx) {
    u64 entry = table[idx];
    if (!(entry & PTE_P)) {
        u64 next_phys = alloc_page_zero();
        table[idx] = next_phys | PTE_P | PTE_RW;
        return (u64 *)next_phys;
    }
    return (u64 *)(entry & PTE_ADDR_MASK);
}

static void pt_map_4k(u64 *pml4, u64 virt, u64 phys, u64 flags) {
    u64 *pdpt = pt_get_next(pml4, (virt >> 39) & 0x1FF);
    u64 *pd   = pt_get_next(pdpt, (virt >> 30) & 0x1FF);
    if (pd[(virt >> 21) & 0x1FF] & PTE_PS) {
        boot_halt(u"Attempted 4K map over existing 2M page", virt);
    }
    u64 *pt   = pt_get_next(pd, (virt >> 21) & 0x1FF);
    pt[(virt >> 12) & 0x1FF] = (phys & PTE_ADDR_MASK) | flags | PTE_P;
}

static void pt_map_2m(u64 *pml4, u64 virt, u64 phys, u64 flags) {
    u64 *pdpt = pt_get_next(pml4, (virt >> 39) & 0x1FF);
    u64 *pd   = pt_get_next(pdpt, (virt >> 30) & 0x1FF);
    pd[(virt >> 21) & 0x1FF] = (phys & 0x000FFFFFFFE00000ULL) | flags | PTE_P | PTE_PS;
}

static void *load_file_to_pages(EFI_FILE_PROTOCOL *root, const CHAR16 *path, u64 *out_size) {
    EFI_FILE_PROTOCOL *file = NULL;
    EFI_STATUS st = root->Open(root, &file, path, EFI_FILE_MODE_READ, 0);
    if (EFI_ERROR(st)) {
        puts16(u"Missing file: ");
        puts16(path);
        boot_halt(u"Open failed", st);
    }

    EFI_GUID info_guid = EFI_FILE_INFO_GUID;
    u8 info_buf[sizeof(EFI_FILE_INFO)];
    UINTN info_size = sizeof(info_buf);
    st = file->GetInfo(file, &info_guid, &info_size, info_buf);
    if (EFI_ERROR(st)) boot_halt(u"GetInfo failed", st);

    u64 file_size = ((EFI_FILE_INFO *)info_buf)->FileSize;
    u64 pages = ALIGN_UP(file_size, PAGE_SIZE) / PAGE_SIZE;
    if (pages == 0) boot_halt(u"Empty boot file", 0);

    EFI_PHYSICAL_ADDRESS buf = 0;
    st = g_bs->AllocatePages(AllocateAnyPages, EfiLoaderData, pages, &buf);
    if (EFI_ERROR(st)) boot_halt(u"AllocatePages(file) failed", st);

    memset((void *)buf, 0, pages * PAGE_SIZE);
    UINTN read_size = file_size;
    st = file->Read(file, &read_size, (void *)buf);
    if (EFI_ERROR(st) || read_size != file_size) {
        boot_halt(u"File Read failed", st);
    }

    file->Close(file);
    *out_size = file_size;
    return (void *)buf;
}

static void *try_load_file_to_pages(EFI_FILE_PROTOCOL *root, const CHAR16 *path, u64 *out_size) {
    *out_size = 0;
    EFI_FILE_PROTOCOL *file = NULL;
    EFI_STATUS st = root->Open(root, &file, path, EFI_FILE_MODE_READ, 0);
    if (EFI_ERROR(st) || !file) return NULL;

    EFI_GUID info_guid = EFI_FILE_INFO_GUID;
    u8 info_buf[sizeof(EFI_FILE_INFO)];
    UINTN info_size = sizeof(info_buf);
    st = file->GetInfo(file, &info_guid, &info_size, info_buf);
    if (EFI_ERROR(st)) {
        file->Close(file);
        return NULL;
    }

    u64 file_size = ((EFI_FILE_INFO *)info_buf)->FileSize;
    u64 pages = ALIGN_UP(file_size, PAGE_SIZE) / PAGE_SIZE;
    if (pages == 0) {
        file->Close(file);
        return NULL;
    }

    EFI_PHYSICAL_ADDRESS buf = 0;
    st = g_bs->AllocatePages(AllocateAnyPages, EfiLoaderData, pages, &buf);
    if (EFI_ERROR(st)) {
        file->Close(file);
        return NULL;
    }

    memset((void *)buf, 0, pages * PAGE_SIZE);
    UINTN read_size = file_size;
    st = file->Read(file, &read_size, (void *)buf);
    file->Close(file);
    if (EFI_ERROR(st) || read_size != file_size) {
        return NULL;
    }

    *out_size = file_size;
    return (void *)buf;
}

static u64 load_kernel_elf(
    u64 *pml4,
    const u8 *elf_data,
    u64 elf_size,
    u64 *out_phys_base,
    u64 *out_virt_base,
    u64 *out_span
) {
    if (elf_size < sizeof(Elf64_Ehdr)) boot_halt(u"Kernel ELF too small", 0);
    const Elf64_Ehdr *eh = (const Elf64_Ehdr *)elf_data;
    if (*(const u32 *)eh->e_ident != ELF_MAGIC ||
        eh->e_ident[4] != ELFCLASS64 ||
        eh->e_ident[5] != ELFDATA2LSB ||
        eh->e_machine != EM_X86_64) {
        boot_halt(u"Invalid kernel ELF header", 0);
    }

    u64 min_va = ~0ULL;
    u64 max_va = 0;
    for (u16 i = 0; i < eh->e_phnum; i++) {
        const Elf64_Phdr *ph = (const Elf64_Phdr *)(elf_data + eh->e_phoff + i * eh->e_phentsize);
        if (ph->p_type != PT_LOAD || ph->p_memsz == 0) continue;
        u64 seg_start = ALIGN_DOWN(ph->p_vaddr, PAGE_SIZE);
        u64 seg_end   = ALIGN_UP(ph->p_vaddr + ph->p_memsz, PAGE_SIZE);
        if (seg_start < min_va) min_va = seg_start;
        if (seg_end > max_va) max_va = seg_end;
    }
    if (min_va >= max_va || min_va < KERNEL_BASE) {
        boot_halt(u"Kernel ELF must be linked in higher half", min_va);
    }

    u64 total_size = max_va - min_va;
    u64 total_pages = total_size / PAGE_SIZE;
    EFI_PHYSICAL_ADDRESS phys_base = 0;
    EFI_STATUS st = g_bs->AllocatePages(AllocateAnyPages, EfiLoaderData, total_pages, &phys_base);
    if (EFI_ERROR(st)) boot_halt(u"AllocatePages(kernel) failed", st);
    memset((void *)phys_base, 0, total_size);

    for (u16 i = 0; i < eh->e_phnum; i++) {
        const Elf64_Phdr *ph = (const Elf64_Phdr *)(elf_data + eh->e_phoff + i * eh->e_phentsize);
        if (ph->p_type != PT_LOAD || ph->p_memsz == 0) continue;
        u64 offset_in_img = ph->p_vaddr - min_va;
        if (ph->p_offset + ph->p_filesz > elf_size) {
            boot_halt(u"Kernel PT_LOAD exceeds file size", i);
        }
        if (ph->p_filesz > 0) {
            memcpy((void *)(phys_base + offset_in_img), elf_data + ph->p_offset, ph->p_filesz);
        }

        u64 seg_start = ALIGN_DOWN(ph->p_vaddr, PAGE_SIZE);
        u64 seg_end   = ALIGN_UP(ph->p_vaddr + ph->p_memsz, PAGE_SIZE);
        u64 flags = 0;
        if (ph->p_flags & PF_W) flags |= PTE_RW;
        if (!(ph->p_flags & PF_X)) flags |= PTE_NX;

        for (u64 va = seg_start; va < seg_end; va += PAGE_SIZE) {
            u64 pa = phys_base + (va - min_va);
            pt_map_4k(pml4, va, pa, flags);
        }
    }

    *out_phys_base = phys_base;
    *out_virt_base = min_va;
    *out_span = total_size;
    return eh->e_entry;
}

static u32 convert_mem_type(u32 efi_type) {
    switch (efi_type) {
    case EfiConventionalMemory:
    case EfiPersistentMemory:
        return OLIVE_MEM_USABLE;
    case EfiBootServicesCode:
    case EfiBootServicesData:
        return OLIVE_MEM_BOOT_RECLAIM;
    case EfiLoaderCode:
    case EfiLoaderData:
        return OLIVE_MEM_LOADER_DATA;
    case EfiACPIReclaimMemory:
        return OLIVE_MEM_ACPI_RECLAIM;
    case EfiACPIMemoryNVS:
        return OLIVE_MEM_ACPI_NVS;
    case EfiMemoryMappedIO:
    case EfiMemoryMappedIOPortSpace:
        return OLIVE_MEM_MMIO;
    default:
        return OLIVE_MEM_RESERVED;
    }
}

static u64 find_rsdp(u32 *out_rev) {
    EFI_GUID acpi20 = EFI_ACPI_20_TABLE_GUID;
    EFI_GUID acpi10 = EFI_ACPI_10_TABLE_GUID;
    u64 fallback = 0;
    for (UINTN i = 0; i < g_st->NumberOfTableEntries; i++) {
        EFI_CONFIGURATION_TABLE *t = &g_st->ConfigurationTable[i];
        if (guid_eq(&t->VendorGuid, &acpi20)) {
            *out_rev = 2;
            return (u64)t->VendorTable;
        }
        if (guid_eq(&t->VendorGuid, &acpi10) && fallback == 0) {
            fallback = (u64)t->VendorTable;
        }
    }
    if (fallback != 0) {
        *out_rev = 1;
        return fallback;
    }
    *out_rev = 0;
    return 0;
}

static void setup_gop(OliveFramebuffer *fb) {
    EFI_GUID gop_guid = EFI_GRAPHICS_OUTPUT_PROTOCOL_GUID;
    EFI_GRAPHICS_OUTPUT_PROTOCOL *gop = NULL;
    EFI_STATUS st = g_bs->LocateProtocol(&gop_guid, NULL, (void **)&gop);
    if (EFI_ERROR(st) || !gop || !gop->Mode) {
        puts16(u"[OLIVE BOOT] No GOP framebuffer available (serial-only mode)\r\n");
        memset(fb, 0, sizeof(*fb));
        return;
    }

    /* Keep native panel mode (e.g. 1920x1080) untouched on laptops when already BGRX/RGBX */
    u32 cur_mode = gop->Mode->Mode;
    if (gop->Mode->Info &&
        (gop->Mode->Info->PixelFormat == PixelBlueGreenRedReserved8BitPerColor ||
         gop->Mode->Info->PixelFormat == PixelRedGreenBlueReserved8BitPerColor)) {
        u32 cw = gop->Mode->Info->HorizontalResolution;
        u32 ch = gop->Mode->Info->VerticalResolution;
        if (cw >= 1600 && cw <= 2560 && ch >= 900 && ch <= 1600) {
            goto gop_mode_selected;
        }
    }

    u32 mode_1080 = 0xFFFFFFFFU;
    u32 mode_1280x800 = 0xFFFFFFFFU;
    u32 mode_1280x720 = 0xFFFFFFFFU;
    u32 best_mode = cur_mode;
    u64 best_pixels = 0;

    for (u32 m = 0; m < gop->Mode->MaxMode; m++) {
        EFI_GRAPHICS_OUTPUT_MODE_INFORMATION *info = NULL;
        UINTN sz = 0;
        if (EFI_ERROR(gop->QueryMode(gop, m, &sz, &info)) || !info) continue;
        if (info->PixelFormat != PixelBlueGreenRedReserved8BitPerColor &&
            info->PixelFormat != PixelRedGreenBlueReserved8BitPerColor) {
            continue;
        }
        u32 w = info->HorizontalResolution;
        u32 h = info->VerticalResolution;
        if (w == 1920 && h == 1080) mode_1080 = m;
        else if (w == 1280 && h == 800) mode_1280x800 = m;
        else if (w == 1280 && h == 720) mode_1280x720 = m;
        if (w >= 1024 && w <= 1920 && h <= 1080) {
            u64 px = (u64)w * h;
            if (px > best_pixels) {
                best_mode = m;
                best_pixels = px;
            }
        }
    }

    if (mode_1080 != 0xFFFFFFFFU && mode_1280x800 == 0xFFFFFFFFU) {
        best_mode = mode_1080;
    } else if (mode_1280x800 != 0xFFFFFFFFU) {
        best_mode = mode_1280x800;
    } else if (mode_1080 != 0xFFFFFFFFU) {
        best_mode = mode_1080;
    } else if (mode_1280x720 != 0xFFFFFFFFU) {
        best_mode = mode_1280x720;
    }

    if (best_mode != cur_mode) {
        gop->SetMode(gop, best_mode);
    }

gop_mode_selected:;

    EFI_GRAPHICS_OUTPUT_MODE_INFORMATION *mi = gop->Mode->Info;
    fb->phys_base = gop->Mode->FrameBufferBase;
    fb->virt_base = FB_VIRT;
    fb->size_bytes = gop->Mode->FrameBufferSize;
    fb->width = mi->HorizontalResolution;
    fb->height = mi->VerticalResolution;
    fb->pixels_per_scanline = mi->PixelsPerScanLine;
    fb->format = (mi->PixelFormat == PixelBlueGreenRedReserved8BitPerColor)
                     ? OLIVE_FB_BGRX
                     : OLIVE_FB_RGBX;

    /* Clear screen to deep olive-charcoal immediately for visual feedback */
    u32 *px = (u32 *)fb->phys_base;
    u32 bg = (fb->format == OLIVE_FB_BGRX) ? 0x00141712U : 0x00121714U;
    u64 count = (u64)fb->pixels_per_scanline * fb->height;
    if (count * 4 <= fb->size_bytes) {
        for (u64 i = 0; i < count; i++) px[i] = bg;
    }

    puts16(u"[OLIVE BOOT] GOP ");
    put_dec(fb->width);
    puts16(u"x");
    put_dec(fb->height);
    puts16(u" stride=");
    put_dec(fb->pixels_per_scanline);
    puts16(u" fb=");
    put_hex64(fb->phys_base);
    puts16(u"\r\n");
}

static NORETURN void jump_to_kernel(u64 pml4_phys, u64 entry_virt, u64 boot_info_virt) {
    /* Enable EFER.NXE (bit 11) so NX bits in kernel page tables are legal */
    u64 efer = rdmsr(0xC0000080);
    wrmsr(0xC0000080, efer | (1ULL << 11));

    /* Switch CR3 and jump into higher-half kernel with SysV ABI (rdi = boot_info_virt) */
    __asm__ volatile(
        "cli\n\t"
        "mov %0, %%cr3\n\t"
        "mov %2, %%rdi\n\t"
        "xor %%rbp, %%rbp\n\t"
        "jmp *%1\n\t"
        :
        : "r"(pml4_phys), "r"(entry_virt), "r"(boot_info_virt)
        : "memory", "rdi"
    );
    __builtin_unreachable();
}

EFI_STATUS EFIAPI efi_main(EFI_HANDLE image_handle, EFI_SYSTEM_TABLE *system_table) {
    g_st = system_table;
    g_bs = system_table->BootServices;

    /* Disable UEFI 5-minute watchdog timer (critical on real laptops like N150) */
    g_bs->SetWatchdogTimer(0, 0, 0, NULL);

    if (g_st->ConOut && g_st->ConOut->ClearScreen) {
        g_st->ConOut->ClearScreen(g_st->ConOut);
    }
    puts16(u"Olive Microkernel UEFI Bootloader\r\n");

    /* Locate loaded image BEFORE any file reads or allocations so we can probe RAM markers cleanly */
    EFI_GUID li_guid = EFI_LOADED_IMAGE_PROTOCOL_GUID;
    EFI_LOADED_IMAGE_PROTOCOL *loaded = NULL;
    EFI_STATUS st = g_bs->HandleProtocol(image_handle, &li_guid, (void **)&loaded);
    if (EFI_ERROR(st) || !loaded) boot_halt(u"LoadedImage protocol failed", st);

    /* Probe warm-reset RAM marker slots BEFORE any allocations or filesystem activity */
    OliveRamProbeInfo probe_info;
    probe_warm_reset_markers(loaded, &probe_info);

    EFI_GUID fs_guid = EFI_SIMPLE_FILE_SYSTEM_PROTOCOL_GUID;
    EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *fs = NULL;
    st = g_bs->HandleProtocol(loaded->DeviceHandle, &fs_guid, (void **)&fs);
    if (EFI_ERROR(st) || !fs) boot_halt(u"SimpleFileSystem protocol failed", st);

    EFI_FILE_PROTOCOL *root = NULL;
    st = fs->OpenVolume(fs, &root);
    if (EFI_ERROR(st) || !root) boot_halt(u"OpenVolume failed", st);

    /* Load kernel.elf and init.elf into EfiLoaderData RAM */
    u64 kernel_file_size = 0;
    u8 *kernel_file = (u8 *)load_file_to_pages(root, u"\\EFI\\OLIVE\\KERNEL.ELF", &kernel_file_size);
    puts16(u"[OLIVE BOOT] Loaded KERNEL.ELF (");
    put_dec(kernel_file_size);
    puts16(u" bytes)\r\n");

    u64 init_file_size = 0;
    u8 *init_file = (u8 *)load_file_to_pages(root, u"\\EFI\\OLIVE\\INIT.ELF", &init_file_size);
    puts16(u"[OLIVE BOOT] Loaded INIT.ELF   (");
    put_dec(init_file_size);
    puts16(u" bytes)\r\n");

    u64 shell_file_size = 0;
    u8 *shell_file = (u8 *)load_file_to_pages(root, u"\\EFI\\OLIVE\\SHELL.ELF", &shell_file_size);
    puts16(u"[OLIVE BOOT] Loaded SHELL.ELF  (");
    put_dec(shell_file_size);
    puts16(u" bytes)\r\n");

    u64 ramfs_file_size = 0;
    u8 *ramfs_file = (u8 *)load_file_to_pages(root, u"\\EFI\\OLIVE\\RAMFS.ELF", &ramfs_file_size);
    puts16(u"[OLIVE BOOT] Loaded RAMFS.ELF  (");
    put_dec(ramfs_file_size);
    puts16(u" bytes)\r\n");

    u64 desktop_file_size = 0;
    u8 *desktop_file = (u8 *)load_file_to_pages(root, u"\\EFI\\OLIVE\\DESKTOP.ELF", &desktop_file_size);
    puts16(u"[OLIVE BOOT] Loaded DESKTOP.ELF(");
    put_dec(desktop_file_size);
    puts16(u" bytes)\r\n");

    u64 netd_file_size = 0;
    u8 *netd_file = (u8 *)load_file_to_pages(root, u"\\EFI\\OLIVE\\NETD.ELF", &netd_file_size);
    puts16(u"[OLIVE BOOT] Loaded NETD.ELF   (");
    put_dec(netd_file_size);
    puts16(u" bytes)\r\n");

    u64 rtw_fw_size = 0;
    u8 *rtw_fw_file = (u8 *)try_load_file_to_pages(root, u"\\EFI\\OLIVE\\RTW8851B.BIN", &rtw_fw_size);
    if (rtw_fw_file && rtw_fw_size > 0) {
        puts16(u"[OLIVE BOOT] Loaded RTW8851B.BIN (");
        put_dec(rtw_fw_size);
        puts16(u" bytes)\r\n");
    }

    u64 wp_file_size = 0;
    u8 *wp_file = (u8 *)try_load_file_to_pages(root, u"\\EFI\\OLIVE\\WALLPAPR.PAK", &wp_file_size);
    if (wp_file && wp_file_size > 0) {
        puts16(u"[OLIVE BOOT] Loaded WALLPAPR.PAK (");
        put_dec(wp_file_size);
        puts16(u" bytes)\r\n");
    }

    u64 apps_file_size = 0;
    u8 *apps_file = (u8 *)try_load_file_to_pages(root, u"\\EFI\\OLIVE\\APPS.ELF", &apps_file_size);
    if (apps_file && apps_file_size > 0) {
        puts16(u"[OLIVE BOOT] Loaded APPS.ELF   (");
        put_dec(apps_file_size);
        puts16(u" bytes)\r\n");
    }

    root->Close(root);

    /* Allocate BootInfo and compact memory map buffer before ExitBootServices */
    EFI_PHYSICAL_ADDRESS boot_info_phys = 0;
    st = g_bs->AllocatePages(AllocateAnyPages, EfiLoaderData, 1, &boot_info_phys);
    if (EFI_ERROR(st)) boot_halt(u"AllocatePages(bootinfo) failed", st);
    OliveBootInfo *bi = (OliveBootInfo *)boot_info_phys;
    memset(bi, 0, sizeof(*bi));

    /* Reserve 4 pages (16 KiB) for translated OliveMemRegion entries (up to 682 regions) */
    const u32 max_regions = (4 * PAGE_SIZE) / sizeof(OliveMemRegion);
    EFI_PHYSICAL_ADDRESS mmap_out_phys = 0;
    st = g_bs->AllocatePages(AllocateAnyPages, EfiLoaderData, 4, &mmap_out_phys);
    if (EFI_ERROR(st)) boot_halt(u"AllocatePages(mmap_out) failed", st);
    OliveMemRegion *regions = (OliveMemRegion *)mmap_out_phys;

    /* Allocate scratch space for raw UEFI memory map (64 KiB) */
    UINTN efi_mmap_cap = 64 * 1024;
    EFI_PHYSICAL_ADDRESS efi_mmap_phys = 0;
    st = g_bs->AllocatePages(AllocateAnyPages, EfiLoaderData, efi_mmap_cap / PAGE_SIZE, &efi_mmap_phys);
    if (EFI_ERROR(st)) boot_halt(u"AllocatePages(efi_mmap) failed", st);
    EFI_MEMORY_DESCRIPTOR *efi_mmap = (EFI_MEMORY_DESCRIPTOR *)efi_mmap_phys;

    /* Find ACPI RSDP */
    bi->rsdp_phys = find_rsdp(&bi->rsdp_revision);
    puts16(u"[OLIVE BOOT] ACPI RSDP=");
    put_hex64(bi->rsdp_phys);
    puts16(u" rev=");
    put_dec(bi->rsdp_revision);
    puts16(u"\r\n");

    /* Setup GOP framebuffer */
    setup_gop(&bi->fb);

    /* Allocate root PML4 and map kernel ELF */
    u64 *pml4 = (u64 *)alloc_page_zero();
    u64 k_phys = 0, k_virt = 0, k_span = 0;
    u64 entry_virt = load_kernel_elf(pml4, kernel_file, kernel_file_size, &k_phys, &k_virt, &k_span);

    /* Free raw kernel ELF staging buffer? No need to allocate/free near ExitBootServices. */
    (void)kernel_file_size;

    /* Identity map [0, 4 GiB) using 2 MiB huge pages so trampoline survives CR3 switch */
    for (u64 addr = 0; addr < 4ULL * 1024 * 1024 * 1024; addr += 0x200000ULL) {
        pt_map_2m(pml4, addr, addr, PTE_RW);
    }

    /* Also identity-map bootloader image if placed above 4 GiB */
    u64 img_start = ALIGN_DOWN((u64)loaded->ImageBase, 0x200000ULL);
    u64 img_end = ALIGN_UP((u64)loaded->ImageBase + loaded->ImageSize, 0x200000ULL);
    for (u64 addr = img_start; addr < img_end; addr += 0x200000ULL) {
        pt_map_2m(pml4, addr, addr, PTE_RW);
    }

    /* Map GOP framebuffer at FB_VIRT (handles 64-bit PCI BARs above 4 GiB on N150) */
    if (bi->fb.phys_base != 0 && bi->fb.size_bytes != 0) {
        u64 fb_off = bi->fb.phys_base & (PAGE_SIZE - 1);
        u64 fb_pstart = ALIGN_DOWN(bi->fb.phys_base, PAGE_SIZE);
        u64 fb_size_aligned = ALIGN_UP(fb_off + bi->fb.size_bytes, PAGE_SIZE);
        for (u64 off = 0; off < fb_size_aligned; off += PAGE_SIZE) {
            pt_map_4k(pml4, FB_VIRT + off, fb_pstart + off, PTE_RW | PTE_PWT | PTE_NX);
        }
        bi->fb.virt_base = FB_VIRT + fb_off;
    }

    /* Peek memory map to find max physical address before building HHDM */
    UINTN peek_sz = efi_mmap_cap;
    UINTN map_key = 0;
    UINTN desc_sz = 0;
    u32 desc_ver = 0;
    st = g_bs->GetMemoryMap(&peek_sz, efi_mmap, &map_key, &desc_sz, &desc_ver);
    if (EFI_ERROR(st)) boot_halt(u"Initial GetMemoryMap failed", st);

    u64 max_phys = 4ULL * 1024 * 1024 * 1024;
    for (UINTN off = 0; off < peek_sz; off += desc_sz) {
        EFI_MEMORY_DESCRIPTOR *d = (EFI_MEMORY_DESCRIPTOR *)((u8 *)efi_mmap + off);
        u64 end = d->PhysicalStart + d->NumberOfPages * PAGE_SIZE;
        if (end > max_phys && end < (512ULL * 1024 * 1024 * 1024)) {
            max_phys = end;
        }
    }
    max_phys = ALIGN_UP(max_phys, 0x40000000ULL); /* align up to 1 GiB */

    /* Map Higher-Half Direct Map (HHDM) using 2 MiB huge pages */
    for (u64 addr = 0; addr < max_phys; addr += 0x200000ULL) {
        pt_map_2m(pml4, HHDM_BASE + addr, addr, PTE_RW | PTE_NX);
    }

    puts16(u"[OLIVE BOOT] Entry=");
    put_hex64(entry_virt);
    puts16(u" MaxPhys=");
    put_hex64(max_phys);
    puts16(u"\r\n[OLIVE BOOT] Calling ExitBootServices...\r\n");

    /* Strict UEFI GetMemoryMap + ExitBootServices retry loop (zero allocations inside) */
    UINTN final_sz = 0;
    for (int attempt = 0; attempt < 8; attempt++) {
        final_sz = efi_mmap_cap;
        st = g_bs->GetMemoryMap(&final_sz, efi_mmap, &map_key, &desc_sz, &desc_ver);
        if (EFI_ERROR(st)) boot_halt(u"GetMemoryMap failed", st);

        st = g_bs->ExitBootServices(image_handle, map_key);
        if (!EFI_ERROR(st)) break;
    }
    if (EFI_ERROR(st)) boot_halt(u"ExitBootServices failed after retries", st);

    /* Boot services are gone — translate memory map into OliveMemRegion[] */
    u32 out_count = 0;
    u64 observed_max = 0;
    for (UINTN off = 0; off < final_sz && out_count < max_regions; off += desc_sz) {
        EFI_MEMORY_DESCRIPTOR *d = (EFI_MEMORY_DESCRIPTOR *)((u8 *)efi_mmap + off);
        u32 t = convert_mem_type(d->Type);
        u64 end = d->PhysicalStart + d->NumberOfPages * PAGE_SIZE;
        if (t == OLIVE_MEM_USABLE || t == OLIVE_MEM_BOOT_RECLAIM || t == OLIVE_MEM_LOADER_DATA) {
            if (end > observed_max) observed_max = end;
        }
        /* Coalesce adjacent regions of identical type */
        if (out_count > 0 &&
            regions[out_count - 1].type == t &&
            regions[out_count - 1].phys_start + regions[out_count - 1].num_pages * PAGE_SIZE == d->PhysicalStart) {
            regions[out_count - 1].num_pages += d->NumberOfPages;
        } else {
            regions[out_count].phys_start = d->PhysicalStart;
            regions[out_count].num_pages = d->NumberOfPages;
            regions[out_count].type = t;
            regions[out_count].reserved = 0;
            out_count++;
        }
    }

    bi->magic = OLIVE_BOOT_MAGIC;
    bi->version = OLIVE_BOOT_VERSION;
    bi->size = sizeof(OliveBootInfo);
    bi->hhdm_base = HHDM_BASE;
    bi->max_phys_addr = observed_max;
    bi->kernel_phys_base = k_phys;
    bi->kernel_virt_base = k_virt;
    bi->kernel_size = k_span;
    bi->init_phys_base = (u64)init_file;
    bi->init_size = init_file_size;
    bi->shell_phys_base = (u64)shell_file;
    bi->shell_size = shell_file_size;
    bi->ramfs_phys_base = (u64)ramfs_file;
    bi->ramfs_size = ramfs_file_size;
    bi->desktop_phys_base = (u64)desktop_file;
    bi->desktop_size = desktop_file_size;
    bi->netd_phys_base = (u64)netd_file;
    bi->netd_size = netd_file_size;
    bi->rtw_fw_phys_base = (u64)rtw_fw_file;
    bi->rtw_fw_size = rtw_fw_size;
    bi->wallpaper_phys_base = (u64)wp_file;
    bi->wallpaper_size = wp_file_size;
    bi->apps_phys_base = (u64)apps_file;
    bi->apps_size = apps_file_size;
    bi->mmap_phys = mmap_out_phys;
    bi->mmap_count = out_count;
    bi->ram_probe = probe_info;

    jump_to_kernel((u64)pml4, entry_virt, HHDM_BASE + boot_info_phys);
}
