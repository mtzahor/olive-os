#pragma once
#include "proc/process.h"

bool elf_load_user(Process *proc, const u8 *data, usize size, u64 *out_entry);
