#pragma once
#include <olive/types.h>
#include <olive/syscall.h>
#include <olive/input.h>
#include <olive/net.h>

u64  sys_get_time_ns(void);
i64  sys_entropy(u8 *buf, usize len);
i64  sys_boot_mod_info(u32 cap, u32 idx, u64 *size_out);
i64  sys_boot_mod_read(u32 cap, u32 idx, void *buf, usize max_len);
i64  sys_vmo_create(usize size);
i64  sys_vmo_map(u32 cap, u64 hint, u64 prot, u64 *out_va);
i64  sys_vmo_unmap(u64 va, usize size);
i64  sys_cap_close(u32 cap);
void u_print(const char *s);
void u_print_u64(u64 v);
