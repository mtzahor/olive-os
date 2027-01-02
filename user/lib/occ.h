#pragma once

#include "posix_sh.h"

#define OCC_TEXT_VA    0x401000ULL
#define OCC_DATA_VA    0x420000ULL
#define OCC_HDR_SIZE   0x100U
#define OCC_MAX_TEXT   49152U
#define OCC_MAX_DATA   16128U
#define OCC_MAX_ELF    65536U

#define OCC_MAX_CLI_DEFINES 16U
#define OCC_MAX_CLI_UNDEFS  8U
#define OCC_MAX_CLI_INCDIRS 4U

typedef enum {
    OCC_STD_C11 = 0,
    OCC_STD_C23 = 1,
    OCC_STD_C2Y = 2,
} OccStdVer;

typedef struct {
    u8          std_ver;        /* OccStdVer (default OCC_STD_C2Y) */
    u8          opt_level;      /* 0..2 (default 1) */
    bool        preprocess_only;
    bool        warn_all;
    bool        warn_err;
    const char *src_name;
    u32         define_cnt;
    char        defines[OCC_MAX_CLI_DEFINES][48];
    char        define_vals[OCC_MAX_CLI_DEFINES][64];
    u32         undef_cnt;
    char        undefs[OCC_MAX_CLI_UNDEFS][48];
    u32         incdir_cnt;
    char        incdirs[OCC_MAX_CLI_INCDIRS][PSH_MAX_PATH];
} OccOptions;

typedef struct {
    bool  ok;
    usize elf_len;
    usize text_len;
    usize data_len;
    usize bss_len;
    u32   func_count;
    u64   compile_ns;
    u32   tokens;
    u32   lines;
    u32   peephole_saved;
    u32   warnings;
    char  err[160];
} OccResult;

bool occ_compile_ex(PosixShell *sh, const char *src, usize src_len,
                    const OccOptions *opts,
                    u8 *elf_out, usize elf_cap, OccResult *res);
bool occ_preprocess_only(PosixShell *sh, const char *src, usize src_len,
                         const OccOptions *opts, PshBuf *out, OccResult *res);
bool occ_compile(PosixShell *sh, const char *src, usize src_len,
                 u8 *elf_out, usize elf_cap, OccResult *res);
bool occ_validate_elf(const u8 *elf, usize len);
u8  *occ_shared_elf_buf(usize *out_cap);
i32  occ_cmd_cc(PosixShell *sh, int argc, char **argv, PshBuf *out, PshBuf *err);
