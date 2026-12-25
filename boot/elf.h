#pragma once

#include <olive/types.h>

#define ELF_MAGIC 0x464C457FU /* "\x7FELF" */

#define ELFCLASS64   2
#define ELFDATA2LSB  1
#define EM_X86_64    62

#define PT_LOAD      1

#define PF_X         0x1
#define PF_W         0x2
#define PF_R         0x4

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
