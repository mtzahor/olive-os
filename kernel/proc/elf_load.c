#include "elf_load.h"
#include "mm/pmm.h"
#include "mm/vmm.h"
#include "lib/string.h"
#include "console/kprintf.h"

#define ELF_MAGIC   0x464C457FU
#define ELFCLASS64  2
#define ELFDATA2LSB 1
#define EM_X86_64   62
#define PT_LOAD     1
#define PF_X        0x1
#define PF_W        0x2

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
    if (size < sizeof(Elf64_Ehdr)) return false;
    const Elf64_Ehdr *eh = (const Elf64_Ehdr *)data;
    if (*(const u32 *)eh->e_ident != ELF_MAGIC ||
        eh->e_ident[4] != ELFCLASS64 ||
        eh->e_ident[5] != ELFDATA2LSB ||
        eh->e_machine != EM_X86_64) {
        kprintf("[ELF] invalid user ELF header\n");
        return false;
    }

    for (u16 i = 0; i < eh->e_phnum; i++) {
        const Elf64_Phdr *ph = (const Elf64_Phdr *)(data + eh->e_phoff + i * eh->e_phentsize);
        if (ph->p_type != PT_LOAD || ph->p_memsz == 0) continue;
        if (ph->p_offset + ph->p_filesz > size) return false;
        if (ph->p_vaddr >= 0x0000800000000000ULL) return false;

        u64 seg_start = ALIGN_DOWN(ph->p_vaddr, PAGE_SIZE);
        u64 seg_end   = ALIGN_UP(ph->p_vaddr + ph->p_memsz, PAGE_SIZE);
        u64 flags = PTE_USER | PTE_OWNED;
        if (ph->p_flags & PF_W) flags |= PTE_RW;
        if (!(ph->p_flags & PF_X)) flags |= PTE_NX;

        for (u64 va = seg_start; va < seg_end; va += PAGE_SIZE) {
            u64 frame = vmm_virt_to_phys(proc->pml4_phys, va);
            if (frame == 0) {
                frame = pmm_alloc_zero();
                if (!frame) return false;
                if (!vmm_map_page(proc->pml4_phys, va, frame, flags)) {
                    pmm_free_frame(frame);
                    return false;
                }
            } else {
                /* If two segments share a page, ensure writable/exec union? Keep simple. */
                frame &= PTE_ADDR_MASK;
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

    *out_entry = eh->e_entry;
    return true;
}
