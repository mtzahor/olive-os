#pragma once

#include "web_engine.h"
#include "web_sec.h"

/* Freestanding, pure-integer JavaScript (ES5 + ES6–ES2023 subset) engine.
 * ZERO float/double C types, ZERO libc, ZERO static .bss bloat (VMO-allocated),
 * strict step budget + recursion caps + CSP enforcement. */

#define JS_MAX_AST        4096U
#define JS_MAX_OBJS       512U
#define JS_MAX_PROPS      4096U
#define JS_MAX_ARR_ELEMS  4096U
#define JS_STR_POOL       131072U /* 128 KiB */
#define JS_MAX_FUNCS      256U
#define JS_MAX_ENVS       256U
#define JS_MAX_BINDINGS   2048U
#define JS_MAX_LISTENERS  256U
#define JS_MAX_TIMERS     32U
#define JS_MAX_DEPTH      48U
#define JS_DEFAULT_BUDGET 200000U

typedef enum {
    JS_UNDEF = 0,
    JS_NULL,
    JS_BOOL,
    JS_INT,    /* exact i64 fast path */
    JS_NUM,    /* IEEE-754 binary64 bits in u64 */
    JS_STR,    /* offset in vm->str_pool (packed len<<32 | off) */
    JS_OBJ,    /* index in vm->objs */
    JS_ARR,    /* index in vm->objs (with is_array=1) */
    JS_FUNC,   /* index in vm->funcs */
    JS_NATIVE, /* native function id */
    JS_DOM,    /* WebEngine node_idx (-1 = document, -2 = window, >=0 = DOM node) */
    JS_ERROR   /* index in vm->objs (message prop) */
} JsType;

/* Compact 16-byte tagged value */
typedef struct {
    u8  type;
    u8  flags;
    u16 aux;
    u32 len;
    u64 v;
} JsVal;

/* Native function signature */
struct JsVm;
typedef JsVal (*JsNativeFn)(struct JsVm *vm, JsVal this_val, const JsVal *args, u32 argc);

/* Host callbacks supplied by app_browser (or host tests) */
typedef struct {
    bool (*fetch_fn)(void *ctx, const char *url, const char *method,
                     const char *body, usize body_len, const char *content_type,
                     i32 *out_status, char *out_body, usize out_cap,
                     usize *out_len, char *out_acao, usize acao_cap);
    void (*navigate_fn)(void *ctx, const char *url);
    u64  (*now_ms_fn)(void *ctx);
    void (*mark_dirty_fn)(void *ctx);
    i64  (*clip_read_fn)(void *ctx, char *out, usize cap);
    bool (*clip_write_fn)(void *ctx, const char *data, usize len);
    void *ctx;
} JsHostCallbacks;

/* AST node kinds */
typedef enum {
    JSA_NONE = 0,
    JSA_PROG,
    JSA_BLOCK,
    JSA_VAR_DECL,    /* aux: 0=var,1=let,2=const */
    JSA_EXPR_STMT,
    JSA_IF,
    JSA_WHILE,
    JSA_DO_WHILE,
    JSA_FOR,
    JSA_FOR_IN,
    JSA_FOR_OF,
    JSA_SWITCH,
    JSA_CASE,
    JSA_BREAK,
    JSA_CONTINUE,
    JSA_RETURN,
    JSA_THROW,
    JSA_TRY,
    JSA_FUNC_DECL,
    JSA_CLASS_DECL,
    JSA_EMPTY,

    /* Expressions */
    JSA_LIT_UNDEF,
    JSA_LIT_NULL,
    JSA_LIT_BOOL,
    JSA_LIT_INT,
    JSA_LIT_NUM,
    JSA_LIT_STR,
    JSA_LIT_REGEX,
    JSA_THIS,
    JSA_IDENT,
    JSA_ARRAY,
    JSA_OBJECT,
    JSA_PROP,        /* key: val pair inside object */
    JSA_SPREAD,
    JSA_TEMPLATE,
    JSA_FUNC_EXPR,
    JSA_ARROW,
    JSA_MEMBER,      /* a.b or a[b], aux=1 optional ?. */
    JSA_CALL,        /* fn(args), aux=1 optional ?. */
    JSA_NEW,
    JSA_UNARY,       /* aux=op */
    JSA_UPDATE,      /* ++/-- aux=op (bit0=post, bit1=dec) */
    JSA_BINARY,      /* aux=op */
    JSA_ASSIGN,      /* aux=op */
    JSA_TERNARY,
    JSA_SEQ,         /* a, b */
    JSA_PAT_OBJ,     /* destructuring {a,b} */
    JSA_PAT_ARR,     /* destructuring [a,b] */
    JSA_PAT_DEFAULT  /* x = expr */
} JsAstKind;

typedef struct {
    u8  kind;
    u8  aux;
    i16 a;
    i16 b;
    i16 c;
    i16 d;
    i16 next;        /* sibling link in statement/arg/element lists */
    u32 str_off;
    u32 str_len;
    u64 num_val;     /* i64 or f64 bits */
} JsAst;

typedef struct {
    u32 key_off;
    u16 key_len;
    u16 pad;
    JsVal val;
    i32 next;
} JsProp;

enum {
    JS_OBJ_PLAIN = 0,
    JS_OBJ_ARRAY,
    JS_OBJ_MAP,
    JS_OBJ_SET,
    JS_OBJ_REGEX,
    JS_OBJ_PROMISE,
    JS_OBJ_DOM_STYLE,
    JS_OBJ_DOM_CLASSLIST,
    JS_OBJ_DOM_DATASET,
    JS_OBJ_CANVAS_CTX,
    JS_OBJ_URL,
    JS_OBJ_URLPARAMS,
    JS_OBJ_STORAGE_LOCAL,
    JS_OBJ_STORAGE_SESSION,
    JS_OBJ_LOCATION,
    JS_OBJ_CONSOLE,
    JS_OBJ_MATH,
    JS_OBJ_JSON,
    JS_OBJ_HISTORY,
    JS_OBJ_NAVIGATOR,
    JS_OBJ_PERF,
    JS_OBJ_RESPONSE,
    JS_OBJ_EVENT
};

typedef struct {
    u8  kind;
    u8  in_use;
    u16 aux;         /* e.g. DOM node_idx for style/classList/canvas, promise state (0=pend,1=fulf,2=rej) */
    i32 proto;       /* prototype object index or -1 */
    i32 first_prop;  /* linked list into vm->props */
    u32 arr_start;   /* slice in vm->arr_elems */
    u32 arr_len;
    u32 arr_cap;
    i32 extra_node;  /* DOM node_idx for style/classList/canvas/event target */
    u32 str_off;     /* regex pattern or canvas fill color */
    u32 str_len;
    u32 flags_bits;  /* regex flags or event flags (1=preventDefault, 2=stopPropagation) */
    u32 color_val;   /* canvas fill/stroke ARGB */
} JsObj;

typedef struct {
    u32 name_off;
    u16 name_len;
    u8  is_const;
    u8  pad;
    JsVal val;
    i32 next;
} JsBinding;

typedef struct {
    i32 parent;
    i32 first_bind;
    u8  in_use;
    u8  pad[3];
} JsEnv;

typedef struct {
    i16 body_ast;
    i16 params_ast;
    i32 env;
    u32 name_off;
    u16 name_len;
    u8  is_arrow;
    u8  is_class;
    u8  in_use;
    u8  pad[3];
    JsVal bound_this;
    i32 super_proto;
} JsFunc;

typedef struct {
    i32  node_idx;   /* -1=document, -2=window, >=0=DOM node */
    char type[24];
    JsVal handler;
    u8   active;
    u8   pad[3];
} JsListener;

typedef struct {
    u32  id;
    u64  fire_ms;
    u32  interval_ms;
    JsVal cb;
    u8   active;
    u8   is_interval;
    u8   pad[2];
} JsTimer;

#define JS_MAX_NATIVES 256U

typedef struct JsVm {
    WebEngine      *eng;
    WebSecurity    *sec;
    JsHostCallbacks host;

    u32  step_budget;
    u32  steps_used;
    u32  call_depth;
    u32  ast_depth;

    bool throwing;
    JsVal thrown;
    bool returning;
    JsVal ret_val;
    bool breaking;
    bool continuing;
    bool dom_dirty;
    bool timed_out;

    char err_msg[192];

    /* Lexer state (current eval) */
    const char *src;
    usize       src_len;
    usize       pos;
    u8          tok;
    u8          tok_flag;
    u32         tok_off;
    u32         tok_len;
    u64         tok_num;
    bool        tok_is_f64;

    /* Pools */
    JsAst      ast[JS_MAX_AST];
    u32        ast_cnt;
    JsObj      objs[JS_MAX_OBJS];
    u32        obj_cnt;
    JsProp     props[JS_MAX_PROPS];
    u32        prop_cnt;
    JsVal      arr_elems[JS_MAX_ARR_ELEMS];
    u32        arr_used;
    char       str_pool[JS_STR_POOL];
    u32        str_used;
    JsFunc     funcs[JS_MAX_FUNCS];
    u32        func_cnt;
    JsEnv      envs[JS_MAX_ENVS];
    u32        env_cnt;
    JsBinding  binds[JS_MAX_BINDINGS];
    u32        bind_cnt;

    /* Built-in native dispatch table */
    JsNativeFn natives[JS_MAX_NATIVES];
    u32        native_cnt;

    /* Global environment & singletons */
    i32   global_env;
    i32   global_obj;
    i32   console_obj;
    i32   math_obj;
    i32   json_obj;
    i32   location_obj;
    i32   navigator_obj;
    i32   history_obj;
    i32   perf_obj;
    i32   local_storage_obj;
    i32   session_storage_obj;
    i32   cur_event_obj;

    /* Events & timers */
    JsListener listeners[JS_MAX_LISTENERS];
    u32        listener_cnt;
    JsTimer    timers[JS_MAX_TIMERS];
    u32        next_timer_id;
    u32        timer_cnt;

    /* Shared scratch (keeps Ring 3 stacks small) */
    char scratch_a[4096];
    char scratch_b[4096];
} JsVm;

/* Public JS API */
void  js_vm_init(JsVm *vm, WebEngine *eng, WebSecurity *sec, const JsHostCallbacks *host);
void  js_vm_reset(JsVm *vm);
JsVal js_vm_eval(JsVm *vm, const char *code, usize len, const char *source_name);
void  js_vm_run_page_scripts(JsVm *vm, bool (*ext_loader)(void *ctx, const char *src, char *out, usize cap, usize *out_len), void *lctx);
bool  js_vm_dispatch_event(JsVm *vm, i32 target_node, const char *event_type, u32 key_code);
u32   js_vm_tick_timers(JsVm *vm, u64 now_ms);
bool  js_vm_has_timers(const JsVm *vm);
usize js_val_to_cstr(const JsVm *vm, JsVal v, char *out, usize cap);

/* Internal shared helpers between web_js.c and web_js_dom.c */
JsVal js_undef(void);
JsVal js_null(void);
JsVal js_bool(bool b);
JsVal js_int(i64 n);
JsVal js_num_bits(u64 bits);
JsVal js_str_make(JsVm *vm, const char *s, usize len);
JsVal js_str_c(JsVm *vm, const char *s);
JsVal js_error(JsVm *vm, const char *kind, const char *msg);
JsVal js_throw_err(JsVm *vm, const char *kind, const char *msg);
JsVal js_dom_val(i32 node_idx);
JsVal js_native_reg(JsVm *vm, JsNativeFn fn);

const char *js_str_ptr(const JsVm *vm, JsVal v, usize *out_len);
bool  js_is_truthy(const JsVm *vm, JsVal v);
i64   js_to_i64(const JsVm *vm, JsVal v);
u64   js_to_f64_bits(const JsVm *vm, JsVal v);
i32   js_obj_new(JsVm *vm, u8 kind);
i32   js_arr_new(JsVm *vm, u32 init_cap);
void  js_arr_push(JsVm *vm, i32 arr_idx, JsVal v);
JsVal js_arr_get(const JsVm *vm, i32 arr_idx, u32 idx);
void  js_obj_set(JsVm *vm, i32 obj_idx, const char *key, usize klen, JsVal val);
void  js_obj_set_c(JsVm *vm, i32 obj_idx, const char *key, JsVal val);
JsVal js_obj_get(const JsVm *vm, i32 obj_idx, const char *key, usize klen);
JsVal js_obj_get_c(const JsVm *vm, i32 obj_idx, const char *key);
void  js_env_def(JsVm *vm, i32 env, const char *name, usize nlen, JsVal val, bool is_const);
void  js_env_def_c(JsVm *vm, i32 env, const char *name, JsVal val);
JsVal js_call_fn(JsVm *vm, JsVal callee, JsVal this_val, const JsVal *args, u32 argc);
JsVal js_promise_make(JsVm *vm, u8 state, JsVal result);
bool  js_parse_css_color_hex(const char *s, usize len, u32 *out_argb);

/* Pure-integer IEEE-754 binary64 math */
u64   js_f64_from_i64(i64 x);
i64   js_f64_to_i64(u64 a);
u64   js_f64_add(u64 a, u64 b);
u64   js_f64_sub(u64 a, u64 b);
u64   js_f64_mul(u64 a, u64 b);
u64   js_f64_div(u64 a, u64 b);
i32   js_f64_cmp(u64 a, u64 b);
bool  js_f64_isnan(u64 a);
u64   js_f64_abs(u64 a);
u64   js_f64_neg(u64 a);
u64   js_f64_floor(u64 a);
u64   js_f64_ceil(u64 a);
u64   js_f64_sqrt(u64 a);
u64   js_f64_sin(u64 a);
u64   js_f64_cos(u64 a);
u64   js_f64_parse(const char *s, usize len);
usize js_f64_fmt(u64 a, char *out, usize cap);

/* DOM & Web API installer (implemented in web_js_dom.c) */
void  js_dom_install(JsVm *vm);
JsVal js_dom_get_prop(JsVm *vm, i32 node_idx, const char *key, usize klen);
void  js_dom_set_prop(JsVm *vm, i32 node_idx, const char *key, usize klen, JsVal val);
JsVal js_special_obj_get(JsVm *vm, i32 obj_idx, const char *key, usize klen);
void  js_special_obj_set(JsVm *vm, i32 obj_idx, const char *key, usize klen, JsVal val);
