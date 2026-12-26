#include "elf_load.h"
#include "mm/pmm.h"
#include "mm/vmm.h"
#include "lib/string.h"
#include "console/kprintf.h"

#define ELF_MAGIC   0x464C457FU
#define ELFCLASS64  2
#define ELFDATA2LSB 1
#define EM_X86_64   62
#define PT_LOAD           1
#define PF_X              0x1
#define PF_W              0x2
#define ELF_USER_MIN_VA   0x1000ULL
#define ELF_USER_MAX_VA   0x00007FFF00000000ULL
#define ELF_MAX_PHNUM     64U
#define ELF_MAX_SEG_MEMSZ (256ULL * 1024ULL * 1024ULL)

typedef struct {
    u8  e_ident[16];
    u16 e_type;
    u16 e_machine;
    u32 e_version;
    u64 e_entry;
    u64 e_phoff;
    u64 e_shoff;
    u32 e_flags;
    u16 e_ehsize;
    u16 e_phentsize;
    u16 e_phnum;
    u16 e_shentsize;
    u16 e_shnum;
    u16 e_shstrndx;
} PACKED Elf64_Ehdr;

typedef struct {
    u32 p_type;
    u32 p_flags;
    u64 p_offset;
    u64 p_vaddr;
    u64 p_paddr;
    u64 p_filesz;
    u64 p_memsz;
    u64 p_align;
} PACKED Elf64_Phdr;

bool elf_load_user(Process *proc, const u8 *data, usize size, u64 *out_entry) {
    if (!proc || !data || !out_entry) return false;
    if (size < sizeof(Elf64_Ehdr)) return false;
    const Elf64_Ehdr *eh = (const Elf64_Ehdr *)data;
    if (*(const u32 *)eh->e_ident != ELF_MAGIC ||
        eh->e_ident[4] != ELFCLASS64 ||
        eh->e_ident[5] != ELFDATA2LSB ||
        eh->e_machine != EM_X86_64) {
        kprintf("[ELF] invalid user ELF header\n");
        return false;
    }

    if (eh->e_phentsize < sizeof(Elf64_Phdr) ||
        eh->e_phnum == 0 || eh->e_phnum > ELF_MAX_PHNUM) {
        kprintf("[ELF] invalid program header table descriptor\n");
        return false;
    }
    u64 pht_bytes = (u64)eh->e_phnum * (u64)eh->e_phentsize;
    if (eh->e_phoff > (u64)size || pht_bytes > (u64)size - eh->e_phoff) {
        kprintf("[ELF] program header table out of bounds\n");
        return false;
    }
    if (eh->e_entry < ELF_USER_MIN_VA || eh->e_entry >= ELF_USER_MAX_VA) {
        kprintf("[ELF] entry point out of user range\n");
        return false;
    }

    /* Validate all PT_LOAD headers before allocating/mapping any frames */
    bool entry_exec = false;
    for (u16 i = 0; i < eh->e_phnum; i++) {
        u64 ph_off = eh->e_phoff + (u64)i * (u64)eh->e_phentsize;
        const Elf64_Phdr *ph = (const Elf64_Phdr *)(data + ph_off);
        if (ph->p_type != PT_LOAD || ph->p_memsz == 0) continue;
        if (ph->p_filesz > ph->p_memsz) {
            kprintf("[ELF] segment filesz exceeds memsz\n");
            return false;
        }
        if (ph->p_offset > (u64)size || ph->p_filesz > (u64)size - ph->p_offset) {
            kprintf("[ELF] segment file range out of bounds\n");
            return false;
        }
        if ((ph->p_flags & (PF_W | PF_X)) == (PF_W | PF_X)) {
            kprintf("[ELF] rejecting W+X segment (W^X violation)\n");
            return false;
        }
        if (ph->p_memsz > ELF_MAX_SEG_MEMSZ) {
            kprintf("[ELF] segment memsz exceeds limit\n");
            return false;
        }
        if (ph->p_vaddr < ELF_USER_MIN_VA || ph->p_vaddr >= ELF_USER_MAX_VA) {
            kprintf("[ELF] segment vaddr out of user range\n");
            return false;
        }
        if (ph->p_memsz > ELF_USER_MAX_VA - ph->p_vaddr) {
            kprintf("[ELF] segment vaddr+memsz overflows user range\n");
            return false;
        }
        u64 vaddr_end = ph->p_vaddr + ph->p_memsz;
        if (vaddr_end > (~0ULL) - (PAGE_SIZE - 1)) return false;
        u64 seg_start = ALIGN_DOWN(ph->p_vaddr, PAGE_SIZE);
        u64 seg_end   = ALIGN_UP(vaddr_end, PAGE_SIZE);
        if (seg_end > ELF_USER_MAX_VA || seg_end < seg_start) return false;

        if ((ph->p_flags & PF_X) &&
            eh->e_entry >= ph->p_vaddr && eh->e_entry < vaddr_end) {
            entry_exec = true;
        }
        /* Reject overlapping PT_LOAD page ranges */
        for (u16 j = 0; j < i; j++) {
            u64 jph_off = eh->e_phoff + (u64)j * (u64)eh->e_phentsize;
            const Elf64_Phdr *jph = (const Elf64_Phdr *)(data + jph_off);
            if (jph->p_type != PT_LOAD || jph->p_memsz == 0) continue;
            u64 jstart = ALIGN_DOWN(jph->p_vaddr, PAGE_SIZE);
            u64 jend   = ALIGN_UP(jph->p_vaddr + jph->p_memsz, PAGE_SIZE);
            if (seg_start < jend && jstart < seg_end) {
                kprintf("[ELF] overlapping PT_LOAD segments\n");
                return false;
            }
        }
    }
    if (!entry_exec) {
        kprintf("[ELF] entry point not in executable PT_LOAD segment\n");
        return false;
    }

    u64 lflags = spin_lock_irqsave(&proc->lock);
    for (u16 i = 0; i < eh->e_phnum; i++) {
        u64 ph_off = eh->e_phoff + (u64)i * (u64)eh->e_phentsize;
        const Elf64_Phdr *ph = (const Elf64_Phdr *)(data + ph_off);
        if (ph->p_type != PT_LOAD || ph->p_memsz == 0) continue;
        u64 seg_start = ALIGN_DOWN(ph->p_vaddr, PAGE_SIZE);
        u64 seg_end   = ALIGN_UP(ph->p_vaddr + ph->p_memsz, PAGE_SIZE);
        if (process_vma_overlaps_locked(proc, seg_start, (usize)(seg_end - seg_start))) {
            spin_unlock_irqrestore(&proc->lock, lflags);
            kprintf("[ELF] segment overlaps existing VMA\n");
            return false;
        }
        for (u64 va = seg_start; va < seg_end; va += PAGE_SIZE) {
            if (vmm_virt_to_phys(proc->pml4_phys, va) != 0) {
                spin_unlock_irqrestore(&proc->lock, lflags);
                kprintf("[ELF] segment overlaps existing mapping\n");
                return false;
            }
        }
    }

    for (u16 i = 0; i < eh->e_phnum; i++) {
        u64 ph_off = eh->e_phoff + (u64)i * (u64)eh->e_phentsize;
        const Elf64_Phdr *ph = (const Elf64_Phdr *)(data + ph_off);
        if (ph->p_type != PT_LOAD || ph->p_memsz == 0) continue;

        u64 seg_start = ALIGN_DOWN(ph->p_vaddr, PAGE_SIZE);
        u64 seg_end   = ALIGN_UP(ph->p_vaddr + ph->p_memsz, PAGE_SIZE);
        u64 flags = PTE_USER | PTE_OWNED;
        if (ph->p_flags & PF_W) flags |= PTE_RW;
        if (!(ph->p_flags & PF_X)) flags |= PTE_NX;

        for (u64 va = seg_start; va < seg_end; va += PAGE_SIZE) {
            u64 frame = pmm_alloc_zero();
            if (!frame) {
                spin_unlock_irqrestore(&proc->lock, lflags);
                return false;
            }
            if (!vmm_map_page(proc->pml4_phys, va, frame, flags)) {
                pmm_free_frame(frame);
                spin_unlock_irqrestore(&proc->lock, lflags);
                return false;
            }

            /* Compute overlap between [va, va+PAGE_SIZE) and [p_vaddr, p_vaddr+p_filesz) */
            u64 page_end = va + PAGE_SIZE;
            u64 file_end = ph->p_vaddr + ph->p_filesz;
            u64 copy_start = (va > ph->p_vaddr) ? va : ph->p_vaddr;
            u64 copy_end   = (page_end < file_end) ? page_end : file_end;
            if (copy_start < copy_end) {
                u64 dst_off = copy_start - va;
                u64 src_off = ph->p_offset + (copy_start - ph->p_vaddr);
                memcpy((u8 *)phys_to_virt(frame) + dst_off, data + src_off, copy_end - copy_start);
            }
        }
    }
    spin_unlock_irqrestore(&proc->lock, lflags);

    *out_entry = eh->e_entry;
    return true;
}
