#pragma once

#include <olive/types.h>
#include <olive/ramfs.h>
#include <olive/clipboard.h>
#include <olive/storage.h>
#include <olive/syscall.h>
#include <olive/time_tz.h>

#define PSH_IO_CAP         8192U
#define PSH_MAX_VARS       64U
#define PSH_VAR_NAME_MAX   32U
#define PSH_VAR_VAL_MAX    256U
#define PSH_MAX_ALIASES    24U
#define PSH_ALIAS_NAME_MAX 24U
#define PSH_ALIAS_VAL_MAX  128U
#define PSH_MAX_FUNCS      16U
#define PSH_FUNC_NAME_MAX  24U
#define PSH_FUNC_BODY_MAX  512U
#define PSH_MAX_HIST       32U
#define PSH_HIST_LEN       160U
#define PSH_MAX_ARGS       64U
#define PSH_ARG_BUF_MAX    2048U
#define PSH_MAX_PIPE       8U
#define PSH_MAX_DEPTH          8U
#define PSH_MAX_COMPOUND_DEPTH 8U
#define PSH_MAX_EXPAND_DEPTH   8U
#define PSH_MAX_LOOP_ITERS 512U
#define PSH_MAX_STEPS      4096U
#define PSH_MAX_PATH       128U
#define PSH_MAX_POS_ARGS   16U
#define PSH_POS_ARG_MAX    96U
#define PSH_MAX_STOR_ENTS  64U
#define PSH_MAX_REDIR      8U

/* Control flow flags returned internally */
#define PSH_FLOW_NONE      0U
#define PSH_FLOW_BREAK     1U
#define PSH_FLOW_CONTINUE  2U
#define PSH_FLOW_RETURN    3U
#define PSH_FLOW_EXIT      4U

/* Power actions */
#define PSH_PWR_REBOOT     1U
#define PSH_PWR_POWEROFF   2U

/* Variable flags */
#define PSH_VAR_EXPORT     (1U << 0)

/* Shell option flags */
#define PSH_OPT_ERREXIT    (1U << 0)  /* -e */
#define PSH_OPT_XTRACE     (1U << 1)  /* -x */
#define PSH_OPT_NOUNSET    (1U << 2)  /* -u */

typedef struct {
    char data[PSH_IO_CAP];
    usize len;
    bool trunc;
} PshBuf;

typedef struct {
    char name[RAMFS_MAX_NAME];
    u32  size;
    u16  mode;
    u16  flags;
    u64  mtime_s;
    bool is_dir;
    bool readonly;
} PshVfsEntry;

typedef struct {
    char name[PSH_VAR_NAME_MAX];
    char val[PSH_VAR_VAL_MAX];
    u8   flags;
    bool used;
} PshVar;

typedef struct {
    char name[PSH_ALIAS_NAME_MAX];
    char val[PSH_ALIAS_VAL_MAX];
    bool used;
} PshAlias;

typedef struct {
    char name[PSH_FUNC_NAME_MAX];
    char body[PSH_FUNC_BODY_MAX];
    bool used;
} PshFunc;

typedef struct {
    char args[PSH_MAX_POS_ARGS][PSH_POS_ARG_MAX];
    u32  count;
} PshPosParams;

typedef struct {
    i32  type; /* 0=<, 1=>, 2=>>, 3=<<<, 4=2>, 5=2>>, 6=2>&1, 7=1>&2, 8=&> */
    char target[PSH_MAX_PATH];
} PshRedir;

/* Per-recursion-depth scratch arena so Ring 3 64 KiB stacks stay tiny */
typedef struct {
    PshBuf pipe_in;
    PshBuf pipe_out;
    PshBuf stage_err;
    PshBuf subst_out;
    PshBuf file_tmp;
    char   arg_pool[PSH_ARG_BUF_MAX];
    char   argv_copy[PSH_MAX_ARGS][2]; /* unused marker; argv points into arg_pool */
    char   cmd_buf[1024];
    char   path_buf[PSH_MAX_PATH];
    char   line_buf[1024];
    PshRedir redirs[PSH_MAX_REDIR];
} PshFrame;

/* Platform callbacks wired by Terminal, serial shell, or host LibFuzzer */
typedef struct {
    void *ctx;
    void (*write_out)(void *ctx, const char *data, usize len, bool is_err);
    void (*clear_screen)(void *ctx);

    /* RAMFS (relative paths without leading '/', e.g. "etc/hostname") */
    i32 (*fs_list)(void *ctx, RamfsEntry *out, i32 max_entries);
    i64 (*fs_read)(void *ctx, const char *name, char *out, usize cap);
    i64 (*fs_write)(void *ctx, const char *name, const char *data, usize len);
    i64 (*fs_remove)(void *ctx, const char *name);
    i64 (*fs_mkdir)(void *ctx, const char *name);
    i64 (*fs_chmod)(void *ctx, const char *name, u16 mode);

    /* Mounted FAT32 storage volumes (/mnt/vol0/..., /mnt/olive/...) */
    i32 (*stor_info)(void *ctx, OliveStorageInfo *out);
    i32 (*stor_list)(void *ctx, u32 vol_id, const char *path, OliveDirEntry *out, i32 max_entries);
    i64 (*stor_read)(void *ctx, u32 vol_id, const char *path, u64 offset, void *buf, usize max_len);
    i64 (*stor_write)(void *ctx, u32 vol_id, const char *path, u64 offset, const void *buf, usize len, u32 flags);
    i64 (*stor_mkdir)(void *ctx, u32 vol_id, const char *path);
    i64 (*stor_unlink)(void *ctx, u32 vol_id, const char *path);
    i64 (*stor_rename)(void *ctx, u32 vol_id, const char *old_path, const char *new_path);
    i64 (*stor_sync)(void *ctx, u32 vol_id, u32 dev_id);

    /* System telemetry & actions */
    bool (*get_sysinfo)(void *ctx, OliveSysInfo *out);
    i64  (*get_diag)(void *ctx, u32 kind, char *buf, usize cap);
    u64  (*get_time_ns)(void *ctx);
    bool (*get_time_info)(void *ctx, OliveTimeInfo *out);
    i64  (*set_timezone)(void *ctx, const char *tz_spec);
    i64  (*set_wall_time)(void *ctx, u64 unix_sec);
    void (*sleep_ms)(void *ctx, u64 ms);
    u32  (*get_pid)(void *ctx);
    void (*power_action)(void *ctx, u32 action);

    /* Optional interactive editor callback (vi / view / ex) */
    i32 (*launch_vi)(void *ctx, const char *path, bool readonly);

    /* Optional isolated Ring 3 ELF64 executor (for occ/cc binaries) */
    i32 (*exec_elf)(void *ctx, const char *name, const u8 *elf, usize elf_len,
                    PshBuf *out, PshBuf *err);

    /* Optional Olive OS native command hook (returns >=0 exit code if handled, -1 if not) */
    i32 (*native_hook)(void *ctx, const char *raw_cmd, int argc, char **argv,
                       const PshBuf *stdin_buf, PshBuf *stdout_buf, PshBuf *stderr_buf);

    /* Optional host-specific native command names (NULL-terminated array) for Tab autocomplete */
    const char *const *native_cmds;

    /* Optional host-specific argument autocomplete callback.
     * Return true if the host owns completion for this (cmd, arg_idx) slot
     * (suppressing default path fallback even if 0 candidates match). */
    bool (*native_complete)(void *ctx, const char *cmd, int arg_idx,
                            const char *prev_arg, const char *prefix,
                            void (*add_item)(void *add_ctx, const char *text, bool is_dir, bool add_space),
                            void *add_ctx);

    /* Optional system clipboard callbacks (compositor-brokered in GUI, local in headless shell) */
    i64  (*clip_set)(void *ctx, const char *data, usize len, const char *mime, u32 flags);
    i64  (*clip_get)(void *ctx, u32 idx, char *out, usize cap, char *mime_out, usize mime_cap, u32 *out_flags, u32 *out_seq);
    i64  (*clip_clear)(void *ctx, bool all_history);
    i32  (*clip_list)(void *ctx, OliveClipMeta *out, i32 max_items);
    i64  (*clip_select)(void *ctx, u32 idx, u32 action);
    bool (*clip_info)(void *ctx, u32 *out_seq, u32 *out_count, u32 *out_len);
} PosixShOps;

typedef struct PosixShell {
    PosixShOps ops;

    PshVar   vars[PSH_MAX_VARS];
    PshAlias aliases[PSH_MAX_ALIASES];
    PshFunc  funcs[PSH_MAX_FUNCS];
    PshPosParams pos;
    char     arg0[PSH_VAR_NAME_MAX];

    char     hist[PSH_MAX_HIST][PSH_HIST_LEN];
    u32      hist_cnt;

    char     cwd[PSH_MAX_PATH];
    char     oldpwd[PSH_MAX_PATH];
    i32      last_status;
    u32      opts;
    u32      flow;
    u32      flow_count;
    u32      steps;
    u32      depth;
    u32      alias_depth;
    u32      compound_depth;
    u32      expand_depth;
    bool     in_pipeline;
    bool     suppress_out_emit;
    u64      boot_ns;

    /* Shared VFS scratch (never on stack) */
    RamfsEntry       fs_cache[RAMFS_MAX_FILES];
    OliveDirEntry    stor_cache[PSH_MAX_STOR_ENTS];
    OliveStorageInfo stor_info_cache;
    PshVfsEntry      vfs_list_cache[PSH_MAX_STOR_ENTS];
    PshBuf           cmd_tmp_a;
    PshBuf           cmd_tmp_b;
    PshBuf           cmd_tmp_c;
    PshBuf           sort_arena;
    char             diag_buf[4096];

    /* Top-level output buffers */
    PshBuf   top_in;
    PshBuf   top_out;
    PshBuf   top_err;

    /* Per-depth execution frames */
    PshFrame frames[PSH_MAX_DEPTH];
} PosixShell;

/* Per-pane serializable session state for tmux multiplexing */
typedef struct {
    PshVar   vars[PSH_MAX_VARS];
    PshAlias aliases[PSH_MAX_ALIASES];
    PshFunc  funcs[PSH_MAX_FUNCS];
    char     cwd[PSH_MAX_PATH];
    char     oldpwd[PSH_MAX_PATH];
    i32      last_status;
    u32      opts;
} PshSessionState;

/* Public API */
void  psh_init(PosixShell *sh, const PosixShOps *ops);
void  psh_state_save(const PosixShell *sh, PshSessionState *dst);
void  psh_state_load(PosixShell *sh, const PshSessionState *src);
i32   psh_exec(PosixShell *sh, const char *line);
void  psh_prompt(const PosixShell *sh, char *out, usize cap);
void  psh_hist_push(PosixShell *sh, const char *line);
u32   psh_hist_count(const PosixShell *sh);
const char *psh_hist_get(const PosixShell *sh, u32 idx);

/* String / memory helpers (no libc) */
void  psh_memset(void *dst, int v, usize n);
void  psh_memcpy(void *dst, const void *src, usize n);
usize psh_strlen(const char *s);
i32   psh_strcmp(const char *a, const char *b);
i32   psh_strncmp(const char *a, const char *b, usize n);
i32   psh_strcasecmp(const char *a, const char *b);
i32   psh_strncasecmp(const char *a, const char *b, usize n);
void  psh_copy_lim(char *dst, const char *src, usize cap);
void  psh_cat_lim(char *dst, const char *src, usize cap);
char  psh_tolower(char c);
char  psh_toupper(char c);
bool  psh_isdigit(char c);
bool  psh_isxdigit(char c);
bool  psh_isalpha(char c);
bool  psh_isalnum(char c);
bool  psh_isspace(char c);
bool  psh_is_name_start(char c);
bool  psh_is_name_char(char c);
bool  psh_parse_i64(const char *s, i64 *out);
bool  psh_parse_u64_base(const char *s, u32 base, u64 *out);
usize psh_fmt_u64(char *buf, usize cap, u64 v);
usize psh_fmt_i64(char *buf, usize cap, i64 v);
usize psh_fmt_hex(char *buf, usize cap, u64 v, int width, bool upper);
usize psh_fmt_oct(char *buf, usize cap, u64 v, int width);
void  psh_fmt_mode(u16 mode, bool is_dir, char out[11]);
void  psh_fmt_human(u64 bytes, char *out, usize cap);

/* Buffer helpers */
void psh_buf_reset(PshBuf *b);
void psh_buf_putc(PshBuf *b, char c);
void psh_buf_putn(PshBuf *b, const char *s, usize n);
void psh_buf_puts(PshBuf *b, const char *s);
void psh_buf_put_u64(PshBuf *b, u64 v);
void psh_buf_put_i64(PshBuf *b, i64 v);
void psh_buf_put_hex(PshBuf *b, u64 v, int width, bool upper);
void psh_buf_put_oct(PshBuf *b, u64 v, int width);
void psh_buf_copy(PshBuf *dst, const PshBuf *src);

/* Variables, aliases, functions */
const char *psh_var_get(const PosixShell *sh, const char *name);
bool  psh_var_is_set(const PosixShell *sh, const char *name);
bool  psh_var_set(PosixShell *sh, const char *name, const char *val, u8 add_flags);
bool  psh_var_unset(PosixShell *sh, const char *name);
const char *psh_alias_get(const PosixShell *sh, const char *name);
bool  psh_alias_set(PosixShell *sh, const char *name, const char *val);
bool  psh_alias_unset(PosixShell *sh, const char *name);
const char *psh_func_get(const PosixShell *sh, const char *name);
bool  psh_func_set(PosixShell *sh, const char *name, const char *body);
bool  psh_func_unset(PosixShell *sh, const char *name);

/* Path & Unified VFS */
void psh_resolve_path(const PosixShell *sh, const char *in, char *out, usize cap);
void psh_dirname(const char *path, char *out, usize cap);
void psh_basename(const char *path, char *out, usize cap);
bool psh_is_mnt_path(const char *abs_path, i32 *out_vol, const char **out_sub);
bool psh_vfs_stat(PosixShell *sh, const char *abs_path, PshVfsEntry *out);
i32  psh_vfs_list_dir(PosixShell *sh, const char *abs_dir, PshVfsEntry *out, i32 max_entries);
i64  psh_vfs_read(PosixShell *sh, const char *abs_path, char *out, usize cap);
i64  psh_vfs_write(PosixShell *sh, const char *abs_path, const char *data, usize len, bool append, PshBuf *err);
i64  psh_vfs_mkdir(PosixShell *sh, const char *abs_path, bool parents, PshBuf *err);
i64  psh_vfs_remove(PosixShell *sh, const char *abs_path, bool recursive, bool force, PshBuf *err);
i64  psh_vfs_chmod(PosixShell *sh, const char *abs_path, u16 mode, PshBuf *err);

/* Glob, bounded POSIX regex, arithmetic */
bool psh_glob_match(const char *pat, const char *str);
bool psh_regex_search(const char *pat, const char *text, usize text_len,
                      bool icase, bool fixed, bool word, bool whole_line,
                      usize *match_start, usize *match_len);
i64  psh_eval_arith(PosixShell *sh, const char *expr, bool *ok);

/* Execution helpers shared with posix_cmds.c */
i32 psh_exec_script(PosixShell *sh, const char *script,
                    const PshBuf *in, PshBuf *out, PshBuf *err);
i32 psh_exec_simple_argv(PosixShell *sh, int argc, char **argv,
                         const PshBuf *in, PshBuf *out, PshBuf *err);

/* Command dispatcher (implemented in user/lib/posix_cmds.c) */
i32  psh_dispatch_cmd(PosixShell *sh, const char *raw_cmd, int argc, char **argv,
                      const PshBuf *in, PshBuf *out, PshBuf *err);
bool psh_is_builtin_or_util(const char *name);
const char *const *psh_builtin_list(void);

/* Context-aware Tab autocomplete (implemented in user/lib/posix_complete.c) */
#define PSH_COMP_MAX      192U
#define PSH_COMP_NAME_MAX 64U

typedef struct {
    char text[PSH_COMP_NAME_MAX];
    bool is_dir;
    bool add_space;
} PshCompItem;

typedef struct {
    usize       replace_start;
    usize       replace_end;
    char        prefix_dir[PSH_MAX_PATH];
    char        common[PSH_MAX_PATH];
    char        suffix_char;
    PshCompItem items[PSH_COMP_MAX];
    u32         count;
    u32         total;
    bool        is_path;
    bool        is_var;
} PshCompleteResult;

typedef enum {
    PSH_COMP_NONE     = 0,
    PSH_COMP_UNIQUE   = 1,
    PSH_COMP_EXTENDED = 2,
    PSH_COMP_LIST     = 3,
} PshCompAction;

void          psh_complete(PosixShell *sh, const char *line, usize cursor, PshCompleteResult *out);
PshCompAction psh_complete_apply(const PshCompleteResult *res, char *buf, usize cap, usize *len, usize *cursor);
void          psh_complete_format_list(const PshCompleteResult *res, usize cols, PshBuf *out);
