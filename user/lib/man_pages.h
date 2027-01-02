#pragma once

#include "posix_sh.h"

typedef struct {
    const char *name;
    const char *aliases;     /* space-separated alternate names, or NULL */
    u8          section;     /* 1=commands, 5=formats/filesystems, 7=misc/overviews */
    const char *summary;
    const char *synopsis;
    const char *description;
    const char *options;
    const char *examples;
    const char *see_also;
} ManPage;

const ManPage *man_find(const char *topic, u8 section);
usize man_page_count(void);
const ManPage *man_page_at(usize idx);
bool man_format_page(const ManPage *pg, PshBuf *out);
void man_render_roff(const char *src, usize len, PshBuf *out);

i32 man_cmd_man(PosixShell *sh, int argc, char **argv, PshBuf *out, PshBuf *err);
i32 man_cmd_apropos(PosixShell *sh, int argc, char **argv, PshBuf *out, PshBuf *err);
i32 man_cmd_whatis(PosixShell *sh, int argc, char **argv, PshBuf *out, PshBuf *err);
