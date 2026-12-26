#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <olive/types.h>
#include "occ.h"

static u8 g_elf[OCC_MAX_ELF];

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    if (size == 0 || size > 4096) return 0;

    char src[4097];
    size_t n = 0;
    for (size_t i = 0; i < size && n < sizeof(src) - 1; i++) {
        if (data[i] == 0) continue;
        src[n++] = (char)data[i];
    }
    src[n] = 0;

    OccResult res;
    if (occ_compile(NULL, src, n, g_elf, sizeof(g_elf), &res)) {
        if (res.elf_len == 0 || res.elf_len > sizeof(g_elf)) abort();
        if (!occ_validate_elf(g_elf, res.elf_len)) abort();
    }
    return 0;
}
