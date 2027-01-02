#pragma once

#include "occ.h"

/* Olive C Compiler (occ) shared internal state and declarations.
 * Compiled into Ring 3 binaries with -mno-sse -mno-sse2 -mno-mmx:
 *   ZERO float/double C types or FP ops allowed anywhere in occ*.c!
 * Emitted target binaries use baseline x86_64 + SSE2 only (no AVX/POPCNT/BMI2). */

#define OCC_MAX_TOKENS       8192U
#define OCC_MAX_STR_POOL     32768U
#define OCC_MAX_PP_BUF       65536U
#define OCC_MAX_MACRO_POOL   16384U
#define OCC_MAX_MACROS       256U
#define OCC_MAX_MACRO_PARAMS 8U
#define OCC_MAX_TYPES        1024U
#define OCC_MAX_TAGS         128U
#define OCC_MAX_FIELDS       1024U
#define OCC_MAX_FSIGS        128U
#define OCC_MAX_FSIG_PARAMS  12U
#define OCC_MAX_TYPEDEFS     128U
#define OCC_MAX_FUNCS        192U
#define OCC_MAX_GLOBALS      192U
#define OCC_MAX_LOCALS       192U
#define OCC_MAX_PATCHES      1024U
#define OCC_MAX_LOOP_JMP     48U
#define OCC_MAX_LOOPS        16U
#define OCC_MAX_DEFERS       64U
#define OCC_MAX_LABELS       64U
#define OCC_MAX_GOTOS        64U
#define OCC_MAX_DEPTH        48U
#define OCC_MAX_IF_DEPTH     32U
#define OCC_MAX_INC_DEPTH    8U
#define OCC_MAX_PACK_STACK   8U
#define OCC_MAX_ONCE_FILES   32U
#define OCC_NAME_MAX         40U

/* Hash table sizes (powers of 2 for fast masking) */
#define OCC_HT_MACRO_SZ      512U
#define OCC_HT_FUNC_SZ       512U
#define OCC_HT_GLOBAL_SZ     512U
#define OCC_HT_TAG_SZ        256U
#define OCC_HT_TYPEDEF_SZ    256U
#define OCC_HT_KW_SZ         256U

/* Token flags */
#define TKF_UNSIGNED  (1U << 0)
#define TKF_LONG      (1U << 1)
#define TKF_LONGLONG  (1U << 2)
#define TKF_F32       (1U << 3)
#define TKF_BITINT    (1U << 4)
#define TKF_CHAR_LIT  (1U << 5)
#define TKF_NONDEC    (1U << 6)

/* Token kinds */
typedef enum {
    TK_EOF = 0,
    TK_INT,
    TK_FLOAT,
    TK_STR,
    TK_IDENT,
    /* Internal preprocessor-injected pragma token */
    TK_PRAGMA_PACK, /* ival: 0=reset, 1..16=set, -1=push, -2=pop */
    /* Keywords */
    TK_AUTO, TK_BOOL, TK_BREAK, TK_CASE, TK_CHAR, TK_CONST, TK_CONSTEXPR,
    TK_CONTINUE, TK_DEFAULT, TK_DEFER, TK_DO, TK_DOUBLE, TK_ELSE, TK_ENUM,
    TK_EXTERN, TK_FALSE, TK_FLOAT_KW, TK_FOR, TK_GOTO, TK_IF, TK_INLINE,
    TK_INT_KW, TK_LONG, TK_NULLPTR, TK_REGISTER, TK_RESTRICT, TK_RETURN,
    TK_SHORT, TK_SIGNED, TK_SIZEOF, TK_STATIC, TK_STATIC_ASSERT, TK_STRUCT,
    TK_SWITCH, TK_THREAD_LOCAL, TK_TRUE, TK_TYPEDEF, TK_TYPEOF, TK_TYPEOF_UNQUAL,
    TK_UNION, TK_UNSIGNED, TK_VOID, TK_VOLATILE, TK_WHILE,
    TK_ALIGNAS, TK_ALIGNOF, TK_ATOMIC, TK_BITINT, TK_COUNTOF, TK_GENERIC,
    TK_NORETURN, TK_ATTRIBUTE, TK_OFFSETOF,
    TK_VA_START, TK_VA_ARG, TK_VA_END, TK_VA_COPY,
    TK_CKD_ADD, TK_CKD_SUB, TK_CKD_MUL,
    /* Punctuation & operators */
    TK_LPAREN, TK_RPAREN, TK_LBRACE, TK_RBRACE, TK_LBRACK, TK_RBRACK,
    TK_SEMI, TK_COMMA, TK_COLON, TK_QMARK, TK_TILDE, TK_BANG,
    TK_PLUS, TK_MINUS, TK_STAR, TK_SLASH, TK_PERCENT,
    TK_AMP, TK_PIPE, TK_CARET, TK_LT, TK_GT, TK_EQ,
    TK_PLUSPLUS, TK_MINUSMINUS, TK_ARROW, TK_DOT,
    TK_EQEQ, TK_NEQ, TK_LE, TK_GE, TK_SHL, TK_SHR, TK_ANDAND, TK_OROR,
    TK_PLUSEQ, TK_MINUSEQ, TK_STAREQ, TK_SLASHEQ, TK_MODEQ,
    TK_ANDEQ, TK_OREQ, TK_XOREQ, TK_SHLEQ, TK_SHREQ,
    TK_ELLIPSIS,
} OccTokKind;

typedef struct {
    u8  kind;
    u8  flags;
    u16 extra; /* bitint width or aux */
    u64 val;   /* i64 integer value or IEEE-754 f64/f32 bits */
    u32 str_off;
    u32 str_len;
    u32 line;
} OccTok;

/* Compact Type Pool */
typedef u16 OccTypeId;

enum {
    TYID_VOID = 0,
    TYID_BOOL,
    TYID_SCHAR,
    TYID_UCHAR,
    TYID_SHORT,
    TYID_USHORT,
    TYID_INT,
    TYID_UINT,
    TYID_LONG,
    TYID_ULONG,
    TYID_FLOAT,
    TYID_DOUBLE,
    TYID_NULLPTR,
    TYID_CHAR_PTR,
    TYID_VOID_PTR,
    TYID_CONST_CHAR_PTR,
    TYID_BUILTIN_COUNT,
};

typedef enum {
    TYK_VOID = 0,
    TYK_BOOL,
    TYK_CHAR,
    TYK_SHORT,
    TYK_INT,
    TYK_LONG,
    TYK_FLOAT,
    TYK_DOUBLE,
    TYK_BITINT,
    TYK_NULLPTR,
    TYK_PTR,
    TYK_ARRAY,
    TYK_VLA,
    TYK_STRUCT,
    TYK_UNION,
    TYK_ENUM,
    TYK_FUNC,
} OccTypeKind;

#define TYF_UNSIGNED  (1U << 0)
#define TYF_CONST     (1U << 1)
#define TYF_VOLATILE  (1U << 2)
#define TYF_RESTRICT  (1U << 3)
#define TYF_ATOMIC    (1U << 4)
#define TYF_CONSTEXPR (1U << 5)

typedef struct {
    u8        kind;
    u8        flags;
    u16       bitint_bits;
    OccTypeId elem_ty;
    u16       tag_idx; /* struct/union/enum tag or func sig index */
    u32       size;
    u16       align;
    u16       pad;
    i32       arr_len;
} OccTypeDesc;

typedef struct {
    char      name[OCC_NAME_MAX];
    OccTypeId ty;
    u16       byte_off;
    u8        bit_off;
    u8        bit_width; /* 0 = normal field */
    u8        is_anon;
    u8        pad;
} OccField;

typedef struct {
    char name[OCC_NAME_MAX];
    u8   is_union;
    u8   is_enum;
    u8   complete;
    u8   has_flex_array;
    u16  field_start;
    u16  field_cnt;
    u32  size;
    u16  align;
    OccTypeId enum_base;
} OccTag;

typedef struct {
    OccTypeId ret_ty;
    OccTypeId param_tys[OCC_MAX_FSIG_PARAMS];
    u8        nparams;
    u8        is_variadic;
} OccFuncSig;

typedef struct {
    char name[OCC_NAME_MAX];
    u32  body_off;
    u16  body_len;
    i8   nparams; /* -1 = object-like, >=0 = function-like */
    u8   is_variadic;
    char params[OCC_MAX_MACRO_PARAMS][20];
} OccMacro;

typedef struct {
    char      name[OCC_NAME_MAX];
    OccTypeId ty;
} OccTypedef;

typedef struct {
    char      name[OCC_NAME_MAX];
    OccTypeId ret_ty;
    u32       text_off;
    u16       sig_idx;
    u8        defined;
    u8        is_variadic;
    u8        is_static;
    u8        is_inline;
    u8        is_noreturn;
    u8        nparams;
    u8        is_rt_builtin;
} OccFunc;

typedef struct {
    char      name[OCC_NAME_MAX];
    OccTypeId ty;
    u64       va;
    i64       const_ival;
    u8        is_bss;
    u8        is_const_val; /* enum constant or constexpr scalar */
    u8        is_static;
    u8        pad;
} OccGlobal;

typedef struct {
    char      name[OCC_NAME_MAX];
    OccTypeId ty;
    i32       rbp_off;      /* negative offset from rbp (or static VA index) */
    i32       scope;
    i64       const_ival;
    u64       static_va;
    i32       vla_size_rbp; /* stack slot holding runtime VLA byte size */
    u8        is_static;
    u8        is_vla;
    u8        is_const_val;
    u8        is_bitfield;
} OccLocal;

typedef struct {
    u32 at_off;        /* offset of 4-byte rel32 or 8-byte imm64 in text */
    u16 target_func;   /* index in funcs[] */
    u8  is_addr_patch; /* 0 = E8 rel32 call, 1 = 8-byte absolute VA */
    u8  pad;
} OccCallPatch;

typedef struct {
    char label[OCC_NAME_MAX];
    u32  break_offs[OCC_MAX_LOOP_JMP];
    u16  break_cnt;
    u16  cont_cnt;
    u32  cont_offs[OCC_MAX_LOOP_JMP];
    i32  scope;
    u8   is_switch;
    u8   pad[3];
} OccLoop;

typedef struct {
    u32 tok_start;
    u32 tok_end;
    i32 scope;
} OccDefer;

typedef struct {
    char name[OCC_NAME_MAX];
    u32  text_off;
    i32  scope;
} OccGotoLabel;

typedef struct {
    char name[OCC_NAME_MAX];
    u32  jmp_off;
    i32  scope;
    u32  line;
} OccGotoPatch;

/* Peephole optimization tracking kinds */
enum {
    PEEP_NONE = 0,
    PEEP_MOV_RAX_IMM,
    PEEP_PUSH_RAX,
    PEEP_LOAD_LOCAL,
};

typedef struct {
    PosixShell *sh;
    OccOptions  opts;
    bool        failed;
    char        err[160];
    u32         warnings;
    u32         depth;

    /* Preprocessor buffers */
    char  pp_buf[OCC_MAX_PP_BUF];
    usize pp_len;
    char  cur_file[64];
    u32   pp_counter;
    u32   hdr_included_mask;
    char  once_files[OCC_MAX_ONCE_FILES][64];
    u32   once_cnt;
    char  inc_buf[PSH_IO_CAP]; /* single shared buffer? No, caller reads or slices */

    /* Macro pool & table */
    char     macro_pool[OCC_MAX_MACRO_POOL];
    u32      macro_pool_pos;
    OccMacro macros[OCC_MAX_MACROS];
    u32      macro_cnt;
    i16      macro_ht[OCC_HT_MACRO_SZ];

    /* Token stream */
    OccTok toks[OCC_MAX_TOKENS];
    u32    tok_cnt;
    u32    tok_pos;
    char   str_pool[OCC_MAX_STR_POOL];
    u32    str_pos;
    u32    total_lines;

    /* Type pool */
    OccTypeDesc types[OCC_MAX_TYPES];
    u32         type_cnt;
    OccTag      tags[OCC_MAX_TAGS];
    u32         tag_cnt;
    OccField    fields[OCC_MAX_FIELDS];
    u32         field_cnt;
    OccFuncSig  fsigs[OCC_MAX_FSIGS];
    u32         fsig_cnt;
    OccTypedef  typedefs[OCC_MAX_TYPEDEFS];
    u32         typedef_cnt;
    u16         pack_stack[OCC_MAX_PACK_STACK];
    u32         pack_sp;
    u16         cur_pack;

    /* Hash tables (index+1, 0 = empty) */
    i16 func_ht[OCC_HT_FUNC_SZ];
    i16 global_ht[OCC_HT_GLOBAL_SZ];
    i16 tag_ht[OCC_HT_TAG_SZ];
    i16 typedef_ht[OCC_HT_TYPEDEF_SZ];

    /* Symbols */
    OccFunc      funcs[OCC_MAX_FUNCS];
    u32          func_cnt;
    OccGlobal    globals[OCC_MAX_GLOBALS];
    u32          global_cnt;
    OccLocal     locals[OCC_MAX_LOCALS];
    u32          local_cnt;
    i32          cur_scope;
    i32          stack_bytes;
    i32          max_stack_bytes;
    u32          cur_func_idx;
    u32          ret_patches[OCC_MAX_LOOP_JMP];
    u32          ret_patch_cnt;
    i32          ret_val_rbp;   /* temp slot if defers run on return */
    i32          sret_rbp;      /* hidden return buffer pointer slot for aggregate return */
    bool         has_sret;
    i32          va_save_rbp;   /* 176-byte register save area for variadic funcs */
    u32          va_init_gp_off;
    u32          va_init_fp_off;
    u32          va_init_ovf_off;
    OccLoop      loops[OCC_MAX_LOOPS];
    u32          loop_depth;
    OccDefer     defers[OCC_MAX_DEFERS];
    u32          defer_cnt;
    bool         in_defer;
    OccGotoLabel labels[OCC_MAX_LABELS];
    u32          label_cnt;
    OccGotoPatch gotos[OCC_MAX_GOTOS];
    u32          goto_cnt;
    u32          unique_id;

    /* Pending label for C2y named loop */
    char pending_loop_label[OCC_NAME_MAX];
    bool has_pending_loop_label;

    /* Active expression/codegen info */
    i32          last_bf_off;   /* bitfield bit offset when lvalue is bitfield */
    u8           last_bf_width; /* >0 if last lvalue is a bitfield */
    bool         last_is_func;  /* true if primary resolved to a function designator */
    u16          last_func_id;
    bool         last_in_xmm;   /* true if last expression result is in xmm0 */
    bool         last_is_const; /* true if last expression was folded constant */
    u64          last_const_val;
    bool         last_is_const_fp;
    i32          eval_sp_delta; /* bytes pushed since aligned prologue rsp */
    u32          peep_kind;
    u32          peep_start;
    u32          peep_end;
    i64          peep_imm;
    i32          peep_disp;
    u32          peep_saved;
    bool         in_runtime_compile;
    bool         in_sizeof_eval;

    /* Machine code & data */
    u8           text[OCC_MAX_TEXT];
    u32          text_len;
    u8           data[OCC_MAX_DATA];
    u32          data_len;
    u32          bss_len;
    OccCallPatch patches[OCC_MAX_PATCHES];
    u32          patch_cnt;

    /* Runtime tracking */
    u32  off_start;
    bool has_main;
    bool uses_fp;
    u64  fp_neg_f64_va;
    u64  fp_neg_f32_va;
    u64  fp_abs_f64_va;
    u64  fp_abs_f32_va;
    u64  fp_u64_bias_va;
    u64  fp_u63_f64_va;
    u64  fp_u63_f32_va;
    u64  stdout_lock_va;
    u64  alloc_lock_va;
    u64  alloc_head_va;
    u64  rand_state_va;
    u64  errno_va;
} OccState;

extern OccState g_occ;

/* ==================== Shared Diagnostics & Hashing (occ_pp.c) ==================== */
void        occ_fail(const char *msg, u32 line);
void        occ_warn(const char *msg, u32 line);
u32         occ_fnv1a(const char *s, usize len);
bool        occ_parse_f64_bits(const char *s, usize len, u64 *out_bits);
u32         occ_f64_to_f32_bits(u64 d);
void        occ_pp_init(void);
void        occ_pp_define_obj(const char *name, const char *val);
void        occ_pp_undef(const char *name);
void        occ_preprocess(const char *src, usize len, const char *filename, u32 inc_depth);
void        occ_tokenize(const char *s, usize len);
void        occ_kw_init(void);
OccTok     *occ_tok_cur(void);
OccTok     *occ_tok_peek(u32 ahead);
const char *occ_tok_str(const OccTok *t);
bool        occ_tok_match(u8 kind);
bool        occ_tok_expect(u8 kind, const char *msg);
u32         occ_str_intern(const char *s, usize len);

/* ==================== Type System, Codegen, Runtime & ELF (occ_codegen.c) ==================== */
void      occ_types_init(void);
OccTypeId occ_ty_new(u8 kind, u8 flags);
OccTypeId occ_ty_with_flags(OccTypeId id, u8 add_flags);
OccTypeId occ_ty_unqual(OccTypeId id);
OccTypeId occ_ty_ptr(OccTypeId elem);
OccTypeId occ_ty_array(OccTypeId elem, i32 len);
OccTypeId occ_ty_vla(OccTypeId elem);
OccTypeId occ_ty_bitint(u16 bits, bool is_unsigned);
OccTypeId occ_ty_func(OccTypeId ret, const OccTypeId *params, u8 nparams, bool is_variadic);
OccTypeId occ_ty_decay(OccTypeId id);
OccTypeId occ_ty_deref(OccTypeId id);
OccTypeId occ_ty_promote(OccTypeId id);
OccTypeId occ_ty_usual_arith(OccTypeId a, OccTypeId b);
bool      occ_ty_is_int(OccTypeId id);
bool      occ_ty_is_fp(OccTypeId id);
bool      occ_ty_is_arith(OccTypeId id);
bool      occ_ty_is_scalar(OccTypeId id);
bool      occ_ty_is_ptr(OccTypeId id);
bool      occ_ty_is_array(OccTypeId id);
bool      occ_ty_is_agg(OccTypeId id);
bool      occ_ty_is_unsigned(OccTypeId id);
bool      occ_ty_is_atomic(OccTypeId id);
bool      occ_ty_compatible(OccTypeId a, OccTypeId b);
u32       occ_ty_size(OccTypeId id);
u16       occ_ty_align(OccTypeId id);
u32       occ_ty_elem_size(OccTypeId id);

i32  occ_find_tag(const char *name);
u16  occ_add_or_get_tag(const char *name, u8 is_union, u8 is_enum);
bool occ_find_field(u16 tag_idx, const char *name, u32 *out_off, OccField *out_f);
void occ_layout_tag(u16 tag_idx);

void occ_ht_clear(void);
i32  occ_find_func(const char *name);
u32  occ_add_or_get_func(const char *name);
i32  occ_find_global(const char *name);
i32  occ_add_global(const char *name, OccTypeId ty);
i32  occ_find_local(const char *name);
i32  occ_find_typedef(const char *name);
void occ_add_typedef(const char *name, OccTypeId ty);

void occ_peep_barrier(void);
void occ_emit_u8(u8 b);
void occ_emit_u32(u32 v);
void occ_emit_i32(i32 v);
void occ_emit_u64(u64 v);
void occ_patch_rel32(u32 patch_off, u32 target_off);
void occ_patch_imm32(u32 patch_off, u32 val);
void occ_patch_imm64(u32 patch_off, u64 val);
u32  occ_emit_jmp(void);
u32  occ_emit_je(void);
u32  occ_emit_jne(void);
void occ_emit_mov_rax_imm(u64 v);
void occ_emit_mov_xmm0_bits(u64 bits, bool is_f32);
void occ_emit_lea_rbp(i32 disp);
void occ_emit_push_rax(void);
void occ_emit_pop_rax(void);
void occ_emit_pop_rcx(void);
void occ_emit_push_xmm0(void);
void occ_emit_pop_xmm1(void);
void occ_emit_load(OccTypeId ty);
void occ_emit_load_bf(OccTypeId ty, u8 bit_off, u8 bit_width);
void occ_emit_store(OccTypeId ty);
void occ_emit_store_bf(OccTypeId ty, u8 bit_off, u8 bit_width);
void occ_emit_memcpy_rax_from_rcx(u32 bytes);
void occ_emit_convert(OccTypeId from_ty, OccTypeId to_ty);
void occ_emit_to_bool(OccTypeId ty);
void occ_emit_binop_int(u8 op, OccTypeId cty);
bool occ_try_peep_binop_imm(u8 op, OccTypeId cty, u32 push_off);
void occ_emit_binop_fp(u8 op, OccTypeId ty);
void occ_emit_cmp_fp(u8 op, OccTypeId ty);
void occ_emit_neg_fp(OccTypeId ty);
void occ_emit_call_func(const char *name);
void occ_emit_addr_of_func(u16 fid);
void occ_emit_align_call(i32 *out_pad);
void occ_emit_unalign_call(i32 pad);
u64  occ_data_add_bytes(const void *bytes, usize len, u32 align);
u64  occ_data_add_str(const char *s, usize len);
u64  occ_bss_alloc(u32 size, u32 align);
u64  occ_get_fp_neg_mask_va(bool is_f32);
u64  occ_get_fp_abs_mask_va(bool is_f32);
u64  occ_get_u64_bias_va(void);
u64  occ_get_fp_u63_va(bool is_f32);

void occ_emit_start_stub(void);
void occ_emit_needed_runtime(void);
bool occ_emit_elf64(u8 *out, usize cap, usize *out_len);

/* Entry point in occ.c used by occ_codegen.c to compile needed C runtime snippets */
void occ_parse_snippet(const char *src, usize len);
