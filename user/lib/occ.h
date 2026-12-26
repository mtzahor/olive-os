#pragma once

#include "posix_sh.h"

#define OCC_TEXT_VA    0x401000ULL
#define OCC_DATA_VA    0x410000ULL
#define OCC_HDR_SIZE   0x100U
#define OCC_MAX_TEXT   6144U
#define OCC_MAX_DATA   1664U
#define OCC_MAX_ELF    8192U

typedef struct {
    bool  ok;
    usize elf_len;
    usize text_len;
    usize data_len;
    usize bss_len;
    u32   func_count;
    char  err[128];
} OccResult;

bool occ_compile(PosixShell *sh, const char *src, usize src_len,
                 u8 *elf_out, usize elf_cap, OccResult *res);
bool occ_validate_elf(const u8 *elf, usize len);
i32  occ_cmd_cc(PosixShell *sh, int argc, char **argv, PshBuf *out, PshBuf *err);
