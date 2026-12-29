#pragma once

#include "process.h"

bool elf_load_user(Process *proc, const u8 *data, usize size, u64 *out_entry);
void elf_free_proc_syms(Process *proc);
void elf_load_kernel_syms(const u8 *data, usize size);
bool elf_resolve_symbol(const ElfFuncSym *syms, u32 cnt, const char *names, usize names_sz,
                        u64 addr, char *out_name, usize out_cap, u64 *out_off);
bool elf_resolve_proc_symbol(const Process *p, u64 addr, char *out_name, usize out_cap, u64 *out_off);
bool elf_resolve_kernel_symbol(u64 addr, char *out_name, usize out_cap, u64 *out_off);
