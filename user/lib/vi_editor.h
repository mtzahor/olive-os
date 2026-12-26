#pragma once

#include <olive/input.h>
#include "posix_sh.h"

#define VI_MAX_LINES     256
#define VI_MAX_LINE_LEN  256
#define VI_UNDO_MAX      32
#define VI_YANK_MAX      32
#define VI_CMD_MAX       128

typedef enum {
    VI_MODE_NORMAL      = 0,
    VI_MODE_INSERT      = 1,
    VI_MODE_REPLACE     = 2,
    VI_MODE_VISUAL      = 3,
    VI_MODE_VISUAL_LINE = 4,
    VI_MODE_COMMAND     = 5,
    VI_MODE_SEARCH      = 6,
} ViMode;

typedef enum {
    VI_UNDO_EDIT_LINE   = 0,
    VI_UNDO_INSERT_LINE = 1,
    VI_UNDO_DELETE_LINE = 2,
} ViUndoOp;

typedef struct {
    u32  group_id;
    u8   op;
    i32  row;
    i32  cur_row;
    i32  cur_col;
    bool was_last_line;
    char text[VI_MAX_LINE_LEN];
} ViUndoRec;

typedef struct {
    PosixShell *sh;
    char lines[VI_MAX_LINES][VI_MAX_LINE_LEN];
    i32  line_count;
    i32  cur_row;
    i32  cur_col;
    i32  top_row;
    i32  view_rows;
    i32  view_cols;

    ViMode mode;
    bool   readonly;
    bool   dirty;
    bool   quit_requested;
    bool   show_numbers;
    bool   autoindent;
    bool   ignorecase;
    i32    tabstop;

    i32  count_prefix;
    char pending_op; /* 'd','c','y','g','>','<','r','f','F','t','T','Z' */
    char last_find_ch;
    i32  last_find_dir;  /* +1 or -1 */
    bool last_find_till;

    i32  vis_anchor_row;
    i32  vis_anchor_col;

    char filepath[PSH_MAX_PATH];
    char cmd_buf[VI_CMD_MAX];
    usize cmd_len;
    char search_pat[64];
    bool search_back;
    char status_msg[128];
    bool status_is_err;

    char yank_lines[VI_YANK_MAX][VI_MAX_LINE_LEN];
    i32  yank_count;
    bool yank_linewise;

    ViUndoRec undo[VI_UNDO_MAX];
    i32       undo_cnt;
    i32       saved_undo_cnt;
    u32       undo_group;
} ViEditor;

void vi_init(ViEditor *ed, PosixShell *sh, bool readonly);
bool vi_open(ViEditor *ed, const char *path);
bool vi_save(ViEditor *ed, const char *path_opt);
void vi_handle_key(ViEditor *ed, u32 key, u32 mods);
void vi_scroll(ViEditor *ed, i32 dy);
void vi_ensure_visible(ViEditor *ed, i32 rows);
bool vi_exec_ex(ViEditor *ed, const char *ex_cmd);
i32  vi_cmd_batch(PosixShell *sh, int argc, char **argv, PshBuf *out, PshBuf *err);
const char *vi_mode_name(ViMode mode);
bool vi_cell_selected(const ViEditor *ed, i32 row, i32 col);
