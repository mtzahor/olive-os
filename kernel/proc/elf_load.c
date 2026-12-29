#include "elf_load.h"
#include "mm/pmm.h"
#include "mm/vmm.h"
#include "mm/heap.h"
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
#define ELF_MAX_SHNUM     256U
#define ELF_MAX_SYMS      4096U
#define ELF_MAX_SYM_NAMES (128U * 1024U)
#define ELF_SYM_NAME_LIM  96U
#define SHT_SYMTAB        2U
#define SHT_STRTAB        3U
#define STT_FUNC          2U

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

typedef struct {
    u32 sh_name;
    u32 sh_type;
    u64 sh_flags;
    u64 sh_addr;
    u64 sh_offset;
    u64 sh_size;
    u32 sh_link;
    u32 sh_info;
    u64 sh_addralign;
    u64 sh_entsize;
} PACKED Elf64_Shdr;

typedef struct {
    u32 st_name;
    u8  st_info;
    u8  st_other;
    u16 st_shndx;
    u64 st_value;
    u64 st_size;
} PACKED Elf64_Sym;

static ElfFuncSym *g_ksym_arr   = NULL;
static u32         g_ksym_cnt   = 0;
static char       *g_ksym_names = NULL;
static usize       g_ksym_nsz   = 0;

static void sort_func_syms(ElfFuncSym *syms, u32 cnt) {
    for (u32 gap = cnt / 2U; gap > 0U; gap /= 2U) {
        for (u32 i = gap; i < cnt; i++) {
            ElfFuncSym tmp = syms[i];
            u32 j = i;
            while (j >= gap && syms[j - gap].addr > tmp.addr) {
                syms[j] = syms[j - gap];
                j -= gap;
            }
            syms[j] = tmp;
        }
    }
}

static void elf_extract_func_syms(const u8 *data, usize size,
                                  ElfFuncSym **out_syms, u32 *out_cnt,
                                  char **out_names, usize *out_names_sz) {
    *out_syms = NULL;
    *out_cnt = 0;
    *out_names = NULL;
    *out_names_sz = 0;
    if (!data || size < sizeof(Elf64_Ehdr)) return;

    const Elf64_Ehdr *eh = (const Elf64_Ehdr *)data;
    if (*(const u32 *)eh->e_ident != ELF_MAGIC ||
        eh->e_ident[4] != ELFCLASS64 ||
        eh->e_ident[5] != ELFDATA2LSB ||
        eh->e_machine != EM_X86_64) {
        return;
    }
    if (eh->e_shoff == 0 || eh->e_shnum == 0 || eh->e_shnum > ELF_MAX_SHNUM ||
        eh->e_shentsize < sizeof(Elf64_Shdr)) {
        return;
    }
    u64 sht_bytes = (u64)eh->e_shnum * (u64)eh->e_shentsize;
    if (eh->e_shoff > (u64)size || sht_bytes > (u64)size - eh->e_shoff) {
        return;
    }

    const Elf64_Shdr *sym_sh = NULL;
    const Elf64_Shdr *str_sh = NULL;
    for (u16 i = 0; i < eh->e_shnum; i++) {
        const Elf64_Shdr *sh = (const Elf64_Shdr *)(data + eh->e_shoff + (u64)i * (u64)eh->e_shentsize);
        if (sh->sh_type != SHT_SYMTAB) continue;
        if (sh->sh_link >= eh->e_shnum) return;
        const Elf64_Shdr *ls = (const Elf64_Shdr *)(data + eh->e_shoff + (u64)sh->sh_link * (u64)eh->e_shentsize);
        if (ls->sh_type != SHT_STRTAB) return;
        if (sh->sh_entsize < sizeof(Elf64_Sym)) return;
        if (sh->sh_offset > (u64)size || sh->sh_size > (u64)size - sh->sh_offset) return;
        if (ls->sh_offset > (u64)size || ls->sh_size > (u64)size - ls->sh_offset) return;
        if (ls->sh_size == 0) return;
        sym_sh = sh;
        str_sh = ls;
        break;
    }
    if (!sym_sh || !str_sh) return;

    u64 n_raw = sym_sh->sh_size / sym_sh->sh_entsize;
    if (n_raw == 0) return;
    if (n_raw > 65536ULL) n_raw = 65536ULL;

    const u8 *strtab = data + str_sh->sh_offset;
    usize strtab_sz = (usize)str_sh->sh_size;

    /* Pass 1: count valid STT_FUNC symbols and total name bytes */
    u32 cnt = 0;
    usize names_sz = 0;
    for (u64 i = 0; i < n_raw && cnt < ELF_MAX_SYMS; i++) {
        const Elf64_Sym *s = (const Elf64_Sym *)(data + sym_sh->sh_offset + i * sym_sh->sh_entsize);
        if ((s->st_info & 0x0FU) != STT_FUNC || s->st_shndx == 0 || s->st_value == 0) continue;
        if ((usize)s->st_name >= strtab_sz) continue;
        const char *nm = (const char *)(strtab + s->st_name);
        usize max_avail = strtab_sz - (usize)s->st_name;
        usize nlen = 0;
        while (nlen < max_avail && nlen < ELF_SYM_NAME_LIM && nm[nlen] != 0) nlen++;
        if (nlen == 0) continue;
        if (names_sz > ELF_MAX_SYM_NAMES - (nlen + 1U)) break;
        names_sz += nlen + 1U;
        cnt++;
    }
    if (cnt == 0 || names_sz == 0) return;

    ElfFuncSym *syms = (ElfFuncSym *)kmalloc((usize)cnt * sizeof(ElfFuncSym));
    char *names = (char *)kmalloc(names_sz);
    if (!syms || !names) {
        if (syms) kfree(syms);
        if (names) kfree(names);
        return;
    }

    /* Pass 2: copy symbols and NUL-terminated names */
    u32 out_i = 0;
    usize off = 0;
    for (u64 i = 0; i < n_raw && out_i < cnt; i++) {
        const Elf64_Sym *s = (const Elf64_Sym *)(data + sym_sh->sh_offset + i * sym_sh->sh_entsize);
        if ((s->st_info & 0x0FU) != STT_FUNC || s->st_shndx == 0 || s->st_value == 0) continue;
        if ((usize)s->st_name >= strtab_sz) continue;
        const char *nm = (const char *)(strtab + s->st_name);
        usize max_avail = strtab_sz - (usize)s->st_name;
        usize nlen = 0;
        while (nlen < max_avail && nlen < ELF_SYM_NAME_LIM && nm[nlen] != 0) nlen++;
        if (nlen == 0) continue;
        if (nlen + 1U > names_sz - off) break;
        memcpy(names + off, nm, nlen);
        names[off + nlen] = 0;
        syms[out_i].addr = s->st_value;
        syms[out_i].size = (s->st_size <= 0xFFFFFFFFULL) ? (u32)s->st_size : 0U;
        syms[out_i].name_off = (u32)off;
        off += nlen + 1U;
        out_i++;
    }
    if (out_i == 0) {
        kfree(syms);
        kfree(names);
        return;
    }

    sort_func_syms(syms, out_i);
    *out_syms = syms;
    *out_cnt = out_i;
    *out_names = names;
    *out_names_sz = off;
}

void elf_free_proc_syms(Process *proc) {
    if (!proc) return;
    if (proc->syms) {
        kfree(proc->syms);
        proc->syms = NULL;
    }
    if (proc->sym_names) {
        kfree(proc->sym_names);
        proc->sym_names = NULL;
    }
    proc->sym_count = 0;
    proc->sym_names_size = 0;
}

void elf_load_kernel_syms(const u8 *data, usize size) {
    ElfFuncSym *syms = NULL;
    u32 cnt = 0;
    char *names = NULL;
    usize nsz = 0;
    elf_extract_func_syms(data, size, &syms, &cnt, &names, &nsz);
    if (!syms || !names || cnt == 0) return;
    g_ksym_arr = syms;
    g_ksym_cnt = cnt;
    g_ksym_names = names;
    g_ksym_nsz = nsz;
}

bool elf_resolve_symbol(const ElfFuncSym *syms, u32 cnt, const char *names, usize names_sz,
                        u64 addr, char *out_name, usize out_cap, u64 *out_off) {
    if (out_name && out_cap > 0) out_name[0] = 0;
    if (out_off) *out_off = 0;
    if (!syms || !names || cnt == 0 || names_sz == 0) return false;

    u32 lo = 0, hi = cnt;
    while (lo < hi) {
        u32 mid = lo + (hi - lo) / 2U;
        if (syms[mid].addr <= addr) lo = mid + 1U;
        else hi = mid;
    }
    if (lo == 0) return false;
    const ElfFuncSym *s = &syms[lo - 1U];
    u64 diff = addr - s->addr;
    if (s->size > 0U) {
        if (diff >= (u64)s->size) return false;
    } else if (diff >= 0x10000ULL) {
        return false;
    }
    if (s->name_off >= names_sz) return false;
    if (out_name && out_cap > 0) {
        usize i = 0;
        const char *nm = names + s->name_off;
        usize max_n = names_sz - s->name_off;
        while (i < max_n && i + 1U < out_cap && nm[i] != 0) {
            out_name[i] = nm[i];
            i++;
        }
        out_name[i] = 0;
    }
    if (out_off) *out_off = diff;
    return true;
}

bool elf_resolve_proc_symbol(const Process *p, u64 addr, char *out_name, usize out_cap, u64 *out_off) {
    if (out_name && out_cap > 0) out_name[0] = 0;
    if (out_off) *out_off = 0;
    if (!p) return false;
    Process *mp = (Process *)p;
    u64 flags = spin_lock_irqsave(&mp->lock);
    bool ok = elf_resolve_symbol(mp->syms, mp->sym_count, mp->sym_names, mp->sym_names_size,
                                 addr, out_name, out_cap, out_off);
    spin_unlock_irqrestore(&mp->lock, flags);
    return ok;
}

bool elf_resolve_kernel_symbol(u64 addr, char *out_name, usize out_cap, u64 *out_off) {
    return elf_resolve_symbol(g_ksym_arr, g_ksym_cnt, g_ksym_names, g_ksym_nsz,
                              addr, out_name, out_cap, out_off);
}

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

    ElfFuncSym *new_syms = NULL;
    u32 new_cnt = 0;
    char *new_names = NULL;
    usize new_nsz = 0;
    elf_extract_func_syms(data, size, &new_syms, &new_cnt, &new_names, &new_nsz);

    lflags = spin_lock_irqsave(&proc->lock);
    ElfFuncSym *old_syms = proc->syms;
    char *old_names = proc->sym_names;
    proc->syms = new_syms;
    proc->sym_count = new_cnt;
    proc->sym_names = new_names;
    proc->sym_names_size = new_nsz;
    spin_unlock_irqrestore(&proc->lock, lflags);

    if (old_syms) kfree(old_syms);
    if (old_names) kfree(old_names);

    *out_entry = eh->e_entry;
    return true;
}
