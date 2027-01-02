#include "web_js.h"

/* DOM, Events, Timers, Canvas 2D, Web Storage, Location, History, Navigator,
 * Performance, URL, URLSearchParams, Console, and CSP-enforced fetch() bindings
 * for the freestanding Olive Browser JS engine.
 * ZERO float/double C types, ZERO libc, ZERO unsafe C APIs. */

/* ==================== Small Local String Helpers ==================== */

static void jdom_append(char *dst, usize *pos, usize cap, const char *s, usize len) {
    if (!dst || !pos || !s || *pos >= cap) return;
    usize avail = cap - *pos - 1U;
    if (len > avail) len = avail;
    web_memcpy(dst + *pos, s, len);
    *pos += len;
    dst[*pos] = 0;
}

static void jdom_append_c(char *dst, usize *pos, usize cap, const char *s) {
    jdom_append(dst, pos, cap, s, web_strlen(s));
}

static void jdom_str_to_buf(const JsVm *vm, JsVal v, char *out, usize cap) {
    if (!out || cap == 0) return;
    out[0] = 0;
    if (v.type == JS_STR) {
        usize len = 0;
        const char *p = js_str_ptr(vm, v, &len);
        if (p && len > 0) {
            if (len >= cap) len = cap - 1U;
            web_memcpy(out, p, len);
            out[len] = 0;
        }
        return;
    }
    js_val_to_cstr(vm, v, out, cap);
}

static void jdom_origin_str(const JsVm *vm, char *out, usize cap) {
    if (!out || cap == 0) return;
    out[0] = 0;
    if (vm->sec && vm->sec->current_origin.valid) {
        web_sec_origin_str(&vm->sec->current_origin, out, cap);
    } else if (vm->eng && vm->eng->base_href[0]) {
        WebOrigin o;
        if (web_sec_parse_origin(vm->eng->base_href, &o)) {
            web_sec_origin_str(&o, out, cap);
        }
    }
}

static void jdom_mark_dirty(JsVm *vm) {
    vm->dom_dirty = true;
    if (vm->host.mark_dirty_fn) vm->host.mark_dirty_fn(vm->host.ctx);
}

static u64 jdom_now_ms(const JsVm *vm) {
    if (vm->host.now_ms_fn) return vm->host.now_ms_fn(vm->host.ctx);
    return 0;
}

static i32 jdom_this_node(JsVal tv) {
    if (tv.type != JS_DOM) return -99;
    return (i32)(i64)tv.v;
}

/* ==================== Inline Style Get/Set Helpers ==================== */

static void camel_to_kebab(const char *in, usize ilen, char *out, usize cap) {
    usize p = 0;
    for (usize i = 0; i < ilen && p + 2U < cap; i++) {
        char c = in[i];
        if (c >= 'A' && c <= 'Z') {
            if (p > 0) out[p++] = '-';
            out[p++] = web_lower(c);
        } else {
            out[p++] = c;
        }
    }
    out[p] = 0;
}

static usize style_attr_get(const JsVm *vm, i32 node_idx, const char *prop, char *out, usize cap) {
    if (!vm->eng || !out || cap == 0) return 0;
    out[0] = 0;
    usize slen = 0;
    const char *s = web_node_attr(vm->eng, node_idx, "style", &slen);
    if (!s || slen == 0) return 0;
    usize plen = web_strlen(prop);
    usize i = 0;
    while (i < slen) {
        while (i < slen && (web_isspace(s[i]) || s[i] == ';')) i++;
        usize ks = i;
        while (i < slen && s[i] != ':' && s[i] != ';') i++;
        usize ke = i;
        while (ke > ks && web_isspace(s[ke - 1U])) ke--;
        if (i >= slen || s[i] != ':') {
            while (i < slen && s[i] != ';') i++;
            continue;
        }
        i++; /* skip ':' */
        while (i < slen && web_isspace(s[i])) i++;
        usize vs = i;
        while (i < slen && s[i] != ';') i++;
        usize ve = i;
        while (ve > vs && web_isspace(s[ve - 1U])) ve--;
        if (web_slice_eq_ci2(s + ks, ke - ks, prop, plen)) {
            usize n = ve - vs;
            if (n >= cap) n = cap - 1U;
            web_memcpy(out, s + vs, n);
            out[n] = 0;
            return n;
        }
    }
    return 0;
}

static void style_attr_set(JsVm *vm, i32 node_idx, const char *prop, const char *val) {
    if (!vm->eng || node_idx < 0 || (u32)node_idx >= vm->eng->node_cnt || !prop || !prop[0]) return;
    usize slen = 0;
    const char *s = web_node_attr(vm->eng, node_idx, "style", &slen);
    usize plen = web_strlen(prop);
    usize vlen = val ? web_strlen(val) : 0;

    char buf[1024];
    usize bp = 0;
    buf[0] = 0;
    bool replaced = false;

    if (s && slen > 0) {
        usize i = 0;
        while (i < slen) {
            while (i < slen && (web_isspace(s[i]) || s[i] == ';')) i++;
            usize ks = i;
            while (i < slen && s[i] != ':' && s[i] != ';') i++;
            usize ke = i;
            while (ke > ks && web_isspace(s[ke - 1U])) ke--;
            if (i >= slen || s[i] != ':') {
                while (i < slen && s[i] != ';') i++;
                continue;
            }
            i++;
            while (i < slen && web_isspace(s[i])) i++;
            usize vs = i;
            while (i < slen && s[i] != ';') i++;
            usize ve = i;
            while (ve > vs && web_isspace(s[ve - 1U])) ve--;
            if (ke <= ks) continue;

            if (web_slice_eq_ci2(s + ks, ke - ks, prop, plen)) {
                replaced = true;
                if (vlen > 0) {
                    jdom_append(buf, &bp, sizeof(buf), prop, plen);
                    jdom_append_c(buf, &bp, sizeof(buf), ":");
                    jdom_append(buf, &bp, sizeof(buf), val, vlen);
                    jdom_append_c(buf, &bp, sizeof(buf), ";");
                }
            } else {
                jdom_append(buf, &bp, sizeof(buf), s + ks, ke - ks);
                jdom_append_c(buf, &bp, sizeof(buf), ":");
                jdom_append(buf, &bp, sizeof(buf), s + vs, ve - vs);
                jdom_append_c(buf, &bp, sizeof(buf), ";");
            }
        }
    }
    if (!replaced && vlen > 0) {
        jdom_append(buf, &bp, sizeof(buf), prop, plen);
        jdom_append_c(buf, &bp, sizeof(buf), ":");
        jdom_append(buf, &bp, sizeof(buf), val, vlen);
        jdom_append_c(buf, &bp, sizeof(buf), ";");
    }
    if (bp > 0) web_dom_set_attr(vm->eng, node_idx, "style", buf);
    else web_dom_remove_attr(vm->eng, node_idx, "style");
    jdom_mark_dirty(vm);
}

/* ==================== ClassList Helpers ==================== */

static bool class_has(const WebEngine *eng, i32 node_idx, const char *cls, usize clen) {
    if (!eng || clen == 0) return false;
    usize len = 0;
    const char *s = web_node_attr(eng, node_idx, "class", &len);
    if (!s || len == 0) return false;
    usize i = 0;
    while (i < len) {
        while (i < len && web_isspace(s[i])) i++;
        usize st = i;
        while (i < len && !web_isspace(s[i])) i++;
        if (i > st && web_slice_eq(s + st, i - st, cls, clen)) return true;
    }
    return false;
}

static void class_add(JsVm *vm, i32 node_idx, const char *cls, usize clen) {
    if (!vm->eng || clen == 0 || class_has(vm->eng, node_idx, cls, clen)) return;
    usize len = 0;
    const char *s = web_node_attr(vm->eng, node_idx, "class", &len);
    char buf[512];
    usize p = 0;
    buf[0] = 0;
    if (s && len > 0) {
        jdom_append(buf, &p, sizeof(buf), s, len);
        jdom_append_c(buf, &p, sizeof(buf), " ");
    }
    jdom_append(buf, &p, sizeof(buf), cls, clen);
    web_dom_set_attr(vm->eng, node_idx, "class", buf);
    jdom_mark_dirty(vm);
}

static void class_remove(JsVm *vm, i32 node_idx, const char *cls, usize clen) {
    if (!vm->eng || clen == 0) return;
    usize len = 0;
    const char *s = web_node_attr(vm->eng, node_idx, "class", &len);
    if (!s || len == 0) return;
    char buf[512];
    usize p = 0;
    buf[0] = 0;
    usize i = 0;
    while (i < len) {
        while (i < len && web_isspace(s[i])) i++;
        usize st = i;
        while (i < len && !web_isspace(s[i])) i++;
        if (i > st && !web_slice_eq(s + st, i - st, cls, clen)) {
            if (p > 0) jdom_append_c(buf, &p, sizeof(buf), " ");
            jdom_append(buf, &p, sizeof(buf), s + st, i - st);
        }
    }
    if (p > 0) web_dom_set_attr(vm->eng, node_idx, "class", buf);
    else web_dom_remove_attr(vm->eng, node_idx, "class");
    jdom_mark_dirty(vm);
}

static i32 jdom_obj_node(const JsVm *vm, JsVal tv) {
    if (tv.type != JS_OBJ) return -1;
    i32 oi = (i32)tv.v;
    if (oi < 0 || (u32)oi >= vm->obj_cnt) return -1;
    return vm->objs[oi].extra_node;
}

static JsVal nat_cl_add(JsVm *vm, JsVal tv, const JsVal *args, u32 argc) {
    i32 ni = jdom_obj_node(vm, tv);
    for (u32 i = 0; i < argc; i++) {
        char buf[96];
        jdom_str_to_buf(vm, args[i], buf, sizeof(buf));
        class_add(vm, ni, buf, web_strlen(buf));
    }
    return js_undef();
}

static JsVal nat_cl_remove(JsVm *vm, JsVal tv, const JsVal *args, u32 argc) {
    i32 ni = jdom_obj_node(vm, tv);
    for (u32 i = 0; i < argc; i++) {
        char buf[96];
        jdom_str_to_buf(vm, args[i], buf, sizeof(buf));
        class_remove(vm, ni, buf, web_strlen(buf));
    }
    return js_undef();
}

static JsVal nat_cl_toggle(JsVm *vm, JsVal tv, const JsVal *args, u32 argc) {
    i32 ni = jdom_obj_node(vm, tv);
    if (argc == 0) return js_bool(false);
    char buf[96];
    jdom_str_to_buf(vm, args[0], buf, sizeof(buf));
    usize clen = web_strlen(buf);
    bool has = class_has(vm->eng, ni, buf, clen);
    if (argc >= 2) {
        bool want = js_is_truthy(vm, args[1]);
        if (want) class_add(vm, ni, buf, clen);
        else class_remove(vm, ni, buf, clen);
        return js_bool(want);
    }
    if (has) { class_remove(vm, ni, buf, clen); return js_bool(false); }
    class_add(vm, ni, buf, clen);
    return js_bool(true);
}

static JsVal nat_cl_contains(JsVm *vm, JsVal tv, const JsVal *args, u32 argc) {
    i32 ni = jdom_obj_node(vm, tv);
    if (argc == 0) return js_bool(false);
    char buf[96];
    jdom_str_to_buf(vm, args[0], buf, sizeof(buf));
    return js_bool(class_has(vm->eng, ni, buf, web_strlen(buf)));
}

/* ==================== Console Natives ==================== */

static void jdom_console_emit(JsVm *vm, u8 level, const JsVal *args, u32 argc) {
    if (!vm->sec) return;
    char line[256];
    usize p = 0;
    line[0] = 0;
    for (u32 i = 0; i < argc; i++) {
        if (i > 0) jdom_append_c(line, &p, sizeof(line), " ");
        char tmp[128];
        js_val_to_cstr(vm, args[i], tmp, sizeof(tmp));
        jdom_append_c(line, &p, sizeof(line), tmp);
    }
    web_sec_console_add(vm->sec, level, line);
}

static JsVal nat_con_log(JsVm *vm, JsVal tv, const JsVal *args, u32 argc) {
    (void)tv; jdom_console_emit(vm, WEB_CON_LOG, args, argc); return js_undef();
}
static JsVal nat_con_info(JsVm *vm, JsVal tv, const JsVal *args, u32 argc) {
    (void)tv; jdom_console_emit(vm, WEB_CON_INFO, args, argc); return js_undef();
}
static JsVal nat_con_warn(JsVm *vm, JsVal tv, const JsVal *args, u32 argc) {
    (void)tv; jdom_console_emit(vm, WEB_CON_WARN, args, argc); return js_undef();
}
static JsVal nat_con_error(JsVm *vm, JsVal tv, const JsVal *args, u32 argc) {
    (void)tv; jdom_console_emit(vm, WEB_CON_ERROR, args, argc); return js_undef();
}
static JsVal nat_con_clear(JsVm *vm, JsVal tv, const JsVal *args, u32 argc) {
    (void)tv; (void)args; (void)argc;
    if (vm->sec) web_sec_console_clear(vm->sec);
    return js_undef();
}
static JsVal nat_con_assert(JsVm *vm, JsVal tv, const JsVal *args, u32 argc) {
    (void)tv;
    if (argc == 0 || !js_is_truthy(vm, args[0])) {
        if (argc > 1) jdom_console_emit(vm, WEB_CON_ERROR, args + 1, argc - 1);
        else if (vm->sec) web_sec_console_add(vm->sec, WEB_CON_ERROR, "Assertion failed");
    }
    return js_undef();
}

/* ==================== Canvas 2D Context Natives ==================== */

static void canvas_push_cmd(JsVm *vm, i32 node_idx, u8 kind, bool filled,
                            i32 x, i32 y, i32 w, i32 h, i32 r, u32 color,
                            const char *txt, usize tlen) {
    if (!vm->eng || vm->eng->canvas_cmd_cnt >= WEB_MAX_CANVAS_CMDS) return;
    WebCanvasCmd *c = &vm->eng->canvas_cmds[vm->eng->canvas_cmd_cnt++];
    c->node_idx = (i16)node_idx;
    c->kind = kind;
    c->filled = filled ? 1 : 0;
    c->x = (i16)x;
    c->y = (i16)y;
    c->w = (i16)w;
    c->h = (i16)h;
    c->r = (i16)r;
    c->pad = 0;
    c->color = color;
    if (txt && tlen > 0) {
        c->text_off = web_pool_add(vm->eng, txt, tlen);
        c->text_len = c->text_off ? (u32)tlen : 0;
        if (vm->eng->text_used > vm->eng->text_parse_end) {
            vm->eng->text_parse_end = vm->eng->text_used;
        }
    } else {
        c->text_off = 0;
        c->text_len = 0;
    }
    jdom_mark_dirty(vm);
}

static JsVal nat_ctx_fill_rect(JsVm *vm, JsVal tv, const JsVal *args, u32 argc) {
    if (tv.type != JS_OBJ || argc < 4) return js_undef();
    i32 oi = (i32)tv.v;
    if (oi < 0 || (u32)oi >= vm->obj_cnt) return js_undef();
    JsObj *o = &vm->objs[oi];
    canvas_push_cmd(vm, o->extra_node, WEB_CANVAS_FILL_RECT, true,
                    (i32)js_to_i64(vm, args[0]), (i32)js_to_i64(vm, args[1]),
                    (i32)js_to_i64(vm, args[2]), (i32)js_to_i64(vm, args[3]),
                    0, o->color_val ? o->color_val : 0xFF000000U, NULL, 0);
    return js_undef();
}

static JsVal nat_ctx_stroke_rect(JsVm *vm, JsVal tv, const JsVal *args, u32 argc) {
    if (tv.type != JS_OBJ || argc < 4) return js_undef();
    i32 oi = (i32)tv.v;
    if (oi < 0 || (u32)oi >= vm->obj_cnt) return js_undef();
    JsObj *o = &vm->objs[oi];
    u32 col = o->flags_bits ? o->flags_bits : (o->color_val ? o->color_val : 0xFF000000U);
    canvas_push_cmd(vm, o->extra_node, WEB_CANVAS_STROKE_RECT, false,
                    (i32)js_to_i64(vm, args[0]), (i32)js_to_i64(vm, args[1]),
                    (i32)js_to_i64(vm, args[2]), (i32)js_to_i64(vm, args[3]),
                    1, col, NULL, 0);
    return js_undef();
}

static JsVal nat_ctx_clear_rect(JsVm *vm, JsVal tv, const JsVal *args, u32 argc) {
    if (tv.type != JS_OBJ || argc < 4) return js_undef();
    i32 oi = (i32)tv.v;
    if (oi < 0 || (u32)oi >= vm->obj_cnt) return js_undef();
    JsObj *o = &vm->objs[oi];
    canvas_push_cmd(vm, o->extra_node, WEB_CANVAS_CLEAR_RECT, true,
                    (i32)js_to_i64(vm, args[0]), (i32)js_to_i64(vm, args[1]),
                    (i32)js_to_i64(vm, args[2]), (i32)js_to_i64(vm, args[3]),
                    0, 0x00000000U, NULL, 0);
    return js_undef();
}

static JsVal nat_ctx_begin_path(JsVm *vm, JsVal tv, const JsVal *args, u32 argc) {
    (void)args; (void)argc;
    if (tv.type != JS_OBJ) return js_undef();
    i32 oi = (i32)tv.v;
    if (oi < 0 || (u32)oi >= vm->obj_cnt) return js_undef();
    js_obj_set_c(vm, oi, "_hasPt", js_bool(false));
    js_obj_set_c(vm, oi, "_hasArc", js_bool(false));
    return js_undef();
}

static JsVal nat_ctx_move_to(JsVm *vm, JsVal tv, const JsVal *args, u32 argc) {
    if (tv.type != JS_OBJ || argc < 2) return js_undef();
    i32 oi = (i32)tv.v;
    js_obj_set_c(vm, oi, "_px", js_int(js_to_i64(vm, args[0])));
    js_obj_set_c(vm, oi, "_py", js_int(js_to_i64(vm, args[1])));
    js_obj_set_c(vm, oi, "_hasPt", js_bool(true));
    return js_undef();
}

static JsVal nat_ctx_line_to(JsVm *vm, JsVal tv, const JsVal *args, u32 argc) {
    if (tv.type != JS_OBJ || argc < 2) return js_undef();
    i32 oi = (i32)tv.v;
    if (oi < 0 || (u32)oi >= vm->obj_cnt) return js_undef();
    i32 nx = (i32)js_to_i64(vm, args[0]);
    i32 ny = (i32)js_to_i64(vm, args[1]);
    if (js_is_truthy(vm, js_obj_get_c(vm, oi, "_hasPt"))) {
        i32 px = (i32)js_to_i64(vm, js_obj_get_c(vm, oi, "_px"));
        i32 py = (i32)js_to_i64(vm, js_obj_get_c(vm, oi, "_py"));
        JsVal lwv = js_obj_get_c(vm, oi, "lineWidth");
        i32 lw = lwv.type != JS_UNDEF ? (i32)js_to_i64(vm, lwv) : 1;
        if (lw < 1) lw = 1;
        u32 col = vm->objs[oi].flags_bits ? vm->objs[oi].flags_bits : 0xFF000000U;
        canvas_push_cmd(vm, vm->objs[oi].extra_node, WEB_CANVAS_LINE, false,
                        px, py, nx, ny, lw, col, NULL, 0);
    }
    js_obj_set_c(vm, oi, "_px", js_int(nx));
    js_obj_set_c(vm, oi, "_py", js_int(ny));
    js_obj_set_c(vm, oi, "_hasPt", js_bool(true));
    return js_undef();
}

static JsVal nat_ctx_arc(JsVm *vm, JsVal tv, const JsVal *args, u32 argc) {
    if (tv.type != JS_OBJ || argc < 3) return js_undef();
    i32 oi = (i32)tv.v;
    js_obj_set_c(vm, oi, "_ax", js_int(js_to_i64(vm, args[0])));
    js_obj_set_c(vm, oi, "_ay", js_int(js_to_i64(vm, args[1])));
    js_obj_set_c(vm, oi, "_ar", js_int(js_to_i64(vm, args[2])));
    js_obj_set_c(vm, oi, "_hasArc", js_bool(true));
    return js_undef();
}

static JsVal nat_ctx_fill(JsVm *vm, JsVal tv, const JsVal *args, u32 argc) {
    (void)args; (void)argc;
    if (tv.type != JS_OBJ) return js_undef();
    i32 oi = (i32)tv.v;
    if (oi < 0 || (u32)oi >= vm->obj_cnt) return js_undef();
    if (js_is_truthy(vm, js_obj_get_c(vm, oi, "_hasArc"))) {
        i32 ax = (i32)js_to_i64(vm, js_obj_get_c(vm, oi, "_ax"));
        i32 ay = (i32)js_to_i64(vm, js_obj_get_c(vm, oi, "_ay"));
        i32 ar = (i32)js_to_i64(vm, js_obj_get_c(vm, oi, "_ar"));
        if (ar > 0) {
            u32 col = vm->objs[oi].color_val ? vm->objs[oi].color_val : 0xFF000000U;
            canvas_push_cmd(vm, vm->objs[oi].extra_node, WEB_CANVAS_CIRCLE, true,
                            ax, ay, 0, 0, ar, col, NULL, 0);
        }
    }
    return js_undef();
}

static JsVal nat_ctx_stroke(JsVm *vm, JsVal tv, const JsVal *args, u32 argc) {
    (void)args; (void)argc;
    if (tv.type != JS_OBJ) return js_undef();
    i32 oi = (i32)tv.v;
    if (oi < 0 || (u32)oi >= vm->obj_cnt) return js_undef();
    if (js_is_truthy(vm, js_obj_get_c(vm, oi, "_hasArc"))) {
        i32 ax = (i32)js_to_i64(vm, js_obj_get_c(vm, oi, "_ax"));
        i32 ay = (i32)js_to_i64(vm, js_obj_get_c(vm, oi, "_ay"));
        i32 ar = (i32)js_to_i64(vm, js_obj_get_c(vm, oi, "_ar"));
        if (ar > 0) {
            u32 col = vm->objs[oi].flags_bits ? vm->objs[oi].flags_bits : 0xFF000000U;
            canvas_push_cmd(vm, vm->objs[oi].extra_node, WEB_CANVAS_CIRCLE, false,
                            ax, ay, 0, 0, ar, col, NULL, 0);
        }
    }
    return js_undef();
}

static JsVal nat_ctx_fill_text(JsVm *vm, JsVal tv, const JsVal *args, u32 argc) {
    if (tv.type != JS_OBJ || argc < 3) return js_undef();
    i32 oi = (i32)tv.v;
    if (oi < 0 || (u32)oi >= vm->obj_cnt) return js_undef();
    char buf[160];
    jdom_str_to_buf(vm, args[0], buf, sizeof(buf));
    u32 col = vm->objs[oi].color_val ? vm->objs[oi].color_val : 0xFF000000U;
    canvas_push_cmd(vm, vm->objs[oi].extra_node, WEB_CANVAS_TEXT, true,
                    (i32)js_to_i64(vm, args[1]), (i32)js_to_i64(vm, args[2]),
                    0, 0, 12, col, buf, web_strlen(buf));
    return js_undef();
}

static JsVal make_canvas_ctx(JsVm *vm, i32 node_idx) {
    i32 oi = js_obj_new(vm, JS_OBJ_CANVAS_CTX);
    if (oi < 0) return js_null();
    vm->objs[oi].extra_node = node_idx;
    vm->objs[oi].color_val = 0xFF0F172AU;
    vm->objs[oi].flags_bits = 0xFF0F172AU;
    js_obj_set_c(vm, oi, "fillStyle", js_str_c(vm, "#0f172a"));
    js_obj_set_c(vm, oi, "strokeStyle", js_str_c(vm, "#0f172a"));
    js_obj_set_c(vm, oi, "lineWidth", js_int(1));
    js_obj_set_c(vm, oi, "fillRect", js_native_reg(vm, nat_ctx_fill_rect));
    js_obj_set_c(vm, oi, "strokeRect", js_native_reg(vm, nat_ctx_stroke_rect));
    js_obj_set_c(vm, oi, "clearRect", js_native_reg(vm, nat_ctx_clear_rect));
    js_obj_set_c(vm, oi, "beginPath", js_native_reg(vm, nat_ctx_begin_path));
    js_obj_set_c(vm, oi, "moveTo", js_native_reg(vm, nat_ctx_move_to));
    js_obj_set_c(vm, oi, "lineTo", js_native_reg(vm, nat_ctx_line_to));
    js_obj_set_c(vm, oi, "arc", js_native_reg(vm, nat_ctx_arc));
    js_obj_set_c(vm, oi, "fill", js_native_reg(vm, nat_ctx_fill));
    js_obj_set_c(vm, oi, "stroke", js_native_reg(vm, nat_ctx_stroke));
    js_obj_set_c(vm, oi, "fillText", js_native_reg(vm, nat_ctx_fill_text));
    JsVal r = { JS_OBJ, 0, 0, 0, (u64)(u32)oi };
    return r;
}

/* ==================== DOM Query & Mutation Helpers ==================== */

static i32 find_tag_node(const WebEngine *eng, u8 tag) {
    if (!eng) return -1;
    for (u32 i = 0; i < eng->node_cnt; i++) {
        if (eng->nodes[i].tag == tag) return (i32)i;
    }
    return -1;
}

static bool node_matches_class(const WebEngine *eng, i32 ni, const char *cls) {
    return class_has(eng, ni, cls, web_strlen(cls));
}

static JsVal dom_query_all(JsVm *vm, i32 root, const char *sel, usize slen, bool first_only) {
    if (!vm->eng || !sel || slen == 0) {
        if (first_only) return js_null();
        i32 ai = js_arr_new(vm, 0);
        JsVal r = { JS_ARR, 0, 0, 0, (u64)(u32)(ai >= 0 ? ai : 0) };
        return r;
    }
    i32 ai = first_only ? -1 : js_arr_new(vm, 8);
    if (root < 0) root = 0;
    /* Match descendants in document order */
    for (u32 i = 0; i < vm->eng->node_cnt; i++) {
        if (vm->eng->nodes[i].tag == WEB_TAG_TEXT || vm->eng->nodes[i].tag == WEB_TAG_DOCUMENT) continue;
        if (root > 0) {
            /* Check that node i is a descendant of root */
            i32 p = vm->eng->nodes[i].parent;
            bool inside = false;
            u32 g = 0;
            while (p >= 0 && (u32)p < vm->eng->node_cnt && g++ < WEB_MAX_NODES) {
                if (p == root) { inside = true; break; }
                p = vm->eng->nodes[p].parent;
            }
            if (!inside) continue;
        }
        if (web_css_match_selector(vm->eng, (i32)i, sel, slen)) {
            if (first_only) return js_dom_val((i32)i);
            if (ai >= 0) js_arr_push(vm, ai, js_dom_val((i32)i));
        }
    }
    if (first_only) return js_null();
    JsVal r = { JS_ARR, 0, 0, 0, (u64)(u32)(ai >= 0 ? ai : 0) };
    return r;
}

static i32 clone_node_rec(WebEngine *eng, i32 src, bool deep, u32 depth) {
    if (!eng || src < 0 || (u32)src >= eng->node_cnt || depth > 32U) return -1;
    const WebNode *sn = &eng->nodes[src];
    if (sn->tag == WEB_TAG_TEXT) {
        return web_dom_create_text(eng, eng->text_pool + sn->text_off, sn->text_len);
    }
    i32 dst = web_dom_create_node(eng, sn->tag);
    if (dst < 0) return -1;
    i16 ai = eng->nodes[src].first_attr;
    u32 guard = 0;
    while (ai >= 0 && (u32)ai < eng->attr_cnt && guard++ < 64U) {
        const WebAttr *a = &eng->attrs[ai];
        char nm[64], vl[256];
        usize nl = a->name_len < sizeof(nm) - 1U ? a->name_len : sizeof(nm) - 1U;
        usize vl_n = a->val_len < sizeof(vl) - 1U ? a->val_len : sizeof(vl) - 1U;
        web_memcpy(nm, eng->text_pool + a->name_off, nl); nm[nl] = 0;
        web_memcpy(vl, eng->text_pool + a->val_off, vl_n); vl[vl_n] = 0;
        web_dom_set_attr(eng, dst, nm, vl);
        ai = a->next_attr;
    }
    eng->nodes[dst].checked = eng->nodes[src].checked;
    eng->nodes[dst].disabled = eng->nodes[src].disabled;
    eng->nodes[dst].is_open = eng->nodes[src].is_open;
    if (deep) {
        i16 ch = eng->nodes[src].first_child;
        u32 cg = 0;
        while (ch >= 0 && (u32)ch < eng->node_cnt && cg++ < WEB_MAX_NODES) {
            i32 nc = clone_node_rec(eng, ch, true, depth + 1U);
            if (nc >= 0) web_dom_append_child(eng, dst, nc);
            ch = eng->nodes[ch].next_sib;
        }
    }
    return dst;
}

static JsVal nat_doc_get_by_id(JsVm *vm, JsVal tv, const JsVal *args, u32 argc) {
    (void)tv;
    if (!vm->eng || argc == 0) return js_null();
    char id[128];
    jdom_str_to_buf(vm, args[0], id, sizeof(id));
    i32 ni = web_dom_get_node_by_id(vm->eng, id);
    return ni >= 0 ? js_dom_val(ni) : js_null();
}

static JsVal nat_dom_get_by_tag(JsVm *vm, JsVal tv, const JsVal *args, u32 argc) {
    i32 root = jdom_this_node(tv);
    i32 ai = js_arr_new(vm, 8);
    if (vm->eng && argc > 0) {
        char tn[32];
        jdom_str_to_buf(vm, args[0], tn, sizeof(tn));
        bool any = (tn[0] == '*' && tn[1] == 0);
        u8 want = web_tag_from_slice(tn, web_strlen(tn));
        for (u32 i = 0; i < vm->eng->node_cnt; i++) {
            u8 t = vm->eng->nodes[i].tag;
            if (t == WEB_TAG_TEXT || t == WEB_TAG_DOCUMENT) continue;
            if (root >= 0) {
                i32 p = vm->eng->nodes[i].parent;
                bool in = false;
                u32 g = 0;
                while (p >= 0 && (u32)p < vm->eng->node_cnt && g++ < WEB_MAX_NODES) {
                    if (p == root) { in = true; break; }
                    p = vm->eng->nodes[p].parent;
                }
                if (!in) continue;
            }
            if (any || t == want) js_arr_push(vm, ai, js_dom_val((i32)i));
        }
    }
    JsVal r = { JS_ARR, 0, 0, 0, (u64)(u32)(ai >= 0 ? ai : 0) };
    return r;
}

static JsVal nat_dom_get_by_cls(JsVm *vm, JsVal tv, const JsVal *args, u32 argc) {
    i32 root = jdom_this_node(tv);
    i32 ai = js_arr_new(vm, 8);
    if (vm->eng && argc > 0) {
        char cls[96];
        jdom_str_to_buf(vm, args[0], cls, sizeof(cls));
        for (u32 i = 0; i < vm->eng->node_cnt; i++) {
            u8 t = vm->eng->nodes[i].tag;
            if (t == WEB_TAG_TEXT || t == WEB_TAG_DOCUMENT) continue;
            if (root >= 0) {
                i32 p = vm->eng->nodes[i].parent;
                bool in = false;
                u32 g = 0;
                while (p >= 0 && (u32)p < vm->eng->node_cnt && g++ < WEB_MAX_NODES) {
                    if (p == root) { in = true; break; }
                    p = vm->eng->nodes[p].parent;
                }
                if (!in) continue;
            }
            if (node_matches_class(vm->eng, (i32)i, cls)) js_arr_push(vm, ai, js_dom_val((i32)i));
        }
    }
    JsVal r = { JS_ARR, 0, 0, 0, (u64)(u32)(ai >= 0 ? ai : 0) };
    return r;
}

static JsVal nat_dom_qs(JsVm *vm, JsVal tv, const JsVal *args, u32 argc) {
    if (argc == 0) return js_null();
    char sel[192];
    jdom_str_to_buf(vm, args[0], sel, sizeof(sel));
    return dom_query_all(vm, jdom_this_node(tv), sel, web_strlen(sel), true);
}

static JsVal nat_dom_qsa(JsVm *vm, JsVal tv, const JsVal *args, u32 argc) {
    if (argc == 0) {
        i32 ai = js_arr_new(vm, 0);
        JsVal r = { JS_ARR, 0, 0, 0, (u64)(u32)(ai >= 0 ? ai : 0) };
        return r;
    }
    char sel[192];
    jdom_str_to_buf(vm, args[0], sel, sizeof(sel));
    return dom_query_all(vm, jdom_this_node(tv), sel, web_strlen(sel), false);
}

static JsVal nat_doc_create_el(JsVm *vm, JsVal tv, const JsVal *args, u32 argc) {
    (void)tv;
    if (!vm->eng || argc == 0) return js_null();
    char tn[32];
    jdom_str_to_buf(vm, args[0], tn, sizeof(tn));
    u8 tag = web_tag_from_slice(tn, web_strlen(tn));
    if (tag == WEB_TAG_UNKNOWN) tag = WEB_TAG_DIV;
    i32 ni = web_dom_create_node(vm->eng, tag);
    return ni >= 0 ? js_dom_val(ni) : js_null();
}

static JsVal nat_doc_create_text(JsVm *vm, JsVal tv, const JsVal *args, u32 argc) {
    (void)tv;
    if (!vm->eng) return js_null();
    char buf[512];
    buf[0] = 0;
    if (argc > 0) jdom_str_to_buf(vm, args[0], buf, sizeof(buf));
    i32 ni = web_dom_create_text(vm->eng, buf, web_strlen(buf));
    return ni >= 0 ? js_dom_val(ni) : js_null();
}

static JsVal nat_doc_create_frag(JsVm *vm, JsVal tv, const JsVal *args, u32 argc) {
    (void)tv; (void)args; (void)argc;
    if (!vm->eng) return js_null();
    i32 ni = web_dom_create_node(vm->eng, WEB_TAG_SPAN);
    return ni >= 0 ? js_dom_val(ni) : js_null();
}

static JsVal nat_dom_get_attr(JsVm *vm, JsVal tv, const JsVal *args, u32 argc) {
    i32 ni = jdom_this_node(tv);
    if (!vm->eng || ni < 0 || argc == 0) return js_null();
    char nm[64];
    jdom_str_to_buf(vm, args[0], nm, sizeof(nm));
    usize len = 0;
    const char *v = web_node_attr(vm->eng, ni, nm, &len);
    if (!v) return js_null();
    return js_str_make(vm, v, len);
}

static JsVal nat_dom_set_attr(JsVm *vm, JsVal tv, const JsVal *args, u32 argc) {
    i32 ni = jdom_this_node(tv);
    if (!vm->eng || ni < 0 || argc < 2) return js_undef();
    char nm[64], vl[256];
    jdom_str_to_buf(vm, args[0], nm, sizeof(nm));
    jdom_str_to_buf(vm, args[1], vl, sizeof(vl));
    web_dom_set_attr(vm->eng, ni, nm, vl);
    if (web_streq_ci(nm, "checked")) vm->eng->nodes[ni].checked = 1;
    if (web_streq_ci(nm, "disabled")) vm->eng->nodes[ni].disabled = 1;
    if (web_streq_ci(nm, "open")) vm->eng->nodes[ni].is_open = 1;
    jdom_mark_dirty(vm);
    return js_undef();
}

static JsVal nat_dom_rem_attr(JsVm *vm, JsVal tv, const JsVal *args, u32 argc) {
    i32 ni = jdom_this_node(tv);
    if (!vm->eng || ni < 0 || argc < 1) return js_undef();
    char nm[64];
    jdom_str_to_buf(vm, args[0], nm, sizeof(nm));
    web_dom_remove_attr(vm->eng, ni, nm);
    if (web_streq_ci(nm, "checked")) vm->eng->nodes[ni].checked = 0;
    if (web_streq_ci(nm, "disabled")) vm->eng->nodes[ni].disabled = 0;
    if (web_streq_ci(nm, "open")) vm->eng->nodes[ni].is_open = 0;
    jdom_mark_dirty(vm);
    return js_undef();
}

static JsVal nat_dom_has_attr(JsVm *vm, JsVal tv, const JsVal *args, u32 argc) {
    i32 ni = jdom_this_node(tv);
    if (!vm->eng || ni < 0 || argc < 1) return js_bool(false);
    char nm[64];
    jdom_str_to_buf(vm, args[0], nm, sizeof(nm));
    return js_bool(web_node_has_attr(vm->eng, ni, nm));
}

static JsVal nat_dom_append(JsVm *vm, JsVal tv, const JsVal *args, u32 argc) {
    i32 pi = jdom_this_node(tv);
    if (!vm->eng || pi < 0 || argc < 1) return js_undef();
    i32 ci = jdom_this_node(args[0]);
    if (ci >= 0) {
        web_dom_append_child(vm->eng, pi, ci);
        jdom_mark_dirty(vm);
        return args[0];
    }
    return js_undef();
}

static JsVal nat_dom_remove_child(JsVm *vm, JsVal tv, const JsVal *args, u32 argc) {
    i32 pi = jdom_this_node(tv);
    if (!vm->eng || pi < 0 || argc < 1) return js_undef();
    i32 ci = jdom_this_node(args[0]);
    if (ci >= 0) {
        web_dom_remove_child(vm->eng, pi, ci);
        jdom_mark_dirty(vm);
        return args[0];
    }
    return js_undef();
}

static JsVal nat_dom_insert_before(JsVm *vm, JsVal tv, const JsVal *args, u32 argc) {
    i32 pi = jdom_this_node(tv);
    if (!vm->eng || pi < 0 || argc < 1) return js_undef();
    i32 ni = jdom_this_node(args[0]);
    i32 ri = (argc >= 2 && args[1].type == JS_DOM) ? jdom_this_node(args[1]) : -1;
    if (ni >= 0) {
        web_dom_insert_before(vm->eng, pi, ni, ri);
        jdom_mark_dirty(vm);
        return args[0];
    }
    return js_undef();
}

static JsVal nat_dom_remove(JsVm *vm, JsVal tv, const JsVal *args, u32 argc) {
    (void)args; (void)argc;
    i32 ni = jdom_this_node(tv);
    if (!vm->eng || ni < 0 || (u32)ni >= vm->eng->node_cnt) return js_undef();
    i32 pi = vm->eng->nodes[ni].parent;
    if (pi >= 0) {
        web_dom_remove_child(vm->eng, pi, ni);
        jdom_mark_dirty(vm);
    }
    return js_undef();
}

static JsVal nat_dom_clone(JsVm *vm, JsVal tv, const JsVal *args, u32 argc) {
    i32 ni = jdom_this_node(tv);
    if (!vm->eng || ni < 0) return js_null();
    bool deep = (argc > 0) ? js_is_truthy(vm, args[0]) : false;
    i32 cl = clone_node_rec(vm->eng, ni, deep, 0);
    return cl >= 0 ? js_dom_val(cl) : js_null();
}

static JsVal nat_dom_matches(JsVm *vm, JsVal tv, const JsVal *args, u32 argc) {
    i32 ni = jdom_this_node(tv);
    if (!vm->eng || ni < 0 || argc < 1) return js_bool(false);
    char sel[192];
    jdom_str_to_buf(vm, args[0], sel, sizeof(sel));
    return js_bool(web_css_match_selector(vm->eng, ni, sel, web_strlen(sel)));
}

static JsVal nat_dom_closest(JsVm *vm, JsVal tv, const JsVal *args, u32 argc) {
    i32 ni = jdom_this_node(tv);
    if (!vm->eng || ni < 0 || argc < 1) return js_null();
    char sel[192];
    jdom_str_to_buf(vm, args[0], sel, sizeof(sel));
    usize slen = web_strlen(sel);
    u32 g = 0;
    while (ni >= 0 && (u32)ni < vm->eng->node_cnt && g++ < WEB_MAX_NODES) {
        if (vm->eng->nodes[ni].tag != WEB_TAG_TEXT &&
            web_css_match_selector(vm->eng, ni, sel, slen)) {
            return js_dom_val(ni);
        }
        ni = vm->eng->nodes[ni].parent;
    }
    return js_null();
}

static JsVal nat_dom_bcr(JsVm *vm, JsVal tv, const JsVal *args, u32 argc) {
    (void)args; (void)argc;
    i32 ni = jdom_this_node(tv);
    i32 oi = js_obj_new(vm, JS_OBJ_PLAIN);
    if (oi < 0) return js_null();
    i32 x = 0, y = 0, w = 0, h = 0;
    if (vm->eng && ni >= 0 && (u32)ni < vm->eng->node_cnt) {
        i16 bi = vm->eng->nodes[ni].box_idx;
        if (bi >= 0 && (u32)bi < vm->eng->box_cnt) {
            x = vm->eng->boxes[bi].x;
            y = vm->eng->boxes[bi].y;
            w = vm->eng->boxes[bi].w;
            h = vm->eng->boxes[bi].h;
        }
    }
    js_obj_set_c(vm, oi, "x", js_int(x));
    js_obj_set_c(vm, oi, "y", js_int(y));
    js_obj_set_c(vm, oi, "left", js_int(x));
    js_obj_set_c(vm, oi, "top", js_int(y));
    js_obj_set_c(vm, oi, "width", js_int(w));
    js_obj_set_c(vm, oi, "height", js_int(h));
    js_obj_set_c(vm, oi, "right", js_int(x + w));
    js_obj_set_c(vm, oi, "bottom", js_int(y + h));
    JsVal r = { JS_OBJ, 0, 0, 0, (u64)(u32)oi };
    return r;
}

static JsVal nat_dom_get_ctx(JsVm *vm, JsVal tv, const JsVal *args, u32 argc) {
    i32 ni = jdom_this_node(tv);
    if (ni < 0) return js_null();
    if (argc > 0) {
        char kind[16];
        jdom_str_to_buf(vm, args[0], kind, sizeof(kind));
        if (!web_streq_ci(kind, "2d")) return js_null();
    }
    return make_canvas_ctx(vm, ni);
}

static JsVal nat_dom_focus(JsVm *vm, JsVal tv, const JsVal *args, u32 argc) {
    (void)args; (void)argc;
    i32 ni = jdom_this_node(tv);
    if (vm->eng && ni >= 0 && (u32)ni < vm->eng->node_cnt) {
        if (vm->eng->focus_node >= 0 && (u32)vm->eng->focus_node < vm->eng->node_cnt) {
            vm->eng->nodes[vm->eng->focus_node].focused = 0;
        }
        vm->eng->focus_node = ni;
        vm->eng->nodes[ni].focused = 1;
        jdom_mark_dirty(vm);
    }
    return js_undef();
}

static JsVal nat_ev_prevent(JsVm *vm, JsVal tv, const JsVal *args, u32 argc) {
    (void)args; (void)argc;
    if (tv.type == JS_OBJ) {
        i32 oi = (i32)tv.v;
        if (oi >= 0 && (u32)oi < vm->obj_cnt) {
            vm->objs[oi].flags_bits |= 1U;
            js_obj_set_c(vm, oi, "defaultPrevented", js_bool(true));
        }
    }
    return js_undef();
}

static JsVal nat_ev_stop(JsVm *vm, JsVal tv, const JsVal *args, u32 argc) {
    (void)args; (void)argc;
    if (tv.type == JS_OBJ) {
        i32 oi = (i32)tv.v;
        if (oi >= 0 && (u32)oi < vm->obj_cnt) {
            vm->objs[oi].flags_bits |= 2U;
        }
    }
    return js_undef();
}

static JsVal nat_dom_add_ev(JsVm *vm, JsVal tv, const JsVal *args, u32 argc) {
    if (argc < 2) return js_undef();
    i32 ni = jdom_this_node(tv);
    if (ni == -99) ni = -2;
    char ty[24];
    jdom_str_to_buf(vm, args[0], ty, sizeof(ty));
    if (!ty[0]) return js_undef();
    for (u32 i = 0; i < vm->listener_cnt; i++) {
        if (!vm->listeners[i].active) {
            vm->listeners[i].node_idx = ni;
            web_strcpy(vm->listeners[i].type, ty, sizeof(vm->listeners[i].type));
            vm->listeners[i].handler = args[1];
            vm->listeners[i].active = 1;
            return js_undef();
        }
    }
    if (vm->listener_cnt < JS_MAX_LISTENERS) {
        JsListener *L = &vm->listeners[vm->listener_cnt++];
        L->node_idx = ni;
        web_strcpy(L->type, ty, sizeof(L->type));
        L->handler = args[1];
        L->active = 1;
    }
    return js_undef();
}

static JsVal nat_dom_rem_ev(JsVm *vm, JsVal tv, const JsVal *args, u32 argc) {
    if (argc < 2) return js_undef();
    i32 ni = jdom_this_node(tv);
    if (ni == -99) ni = -2;
    char ty[24];
    jdom_str_to_buf(vm, args[0], ty, sizeof(ty));
    for (u32 i = 0; i < vm->listener_cnt; i++) {
        JsListener *L = &vm->listeners[i];
        if (L->active && L->node_idx == ni && web_streq_ci(L->type, ty) &&
            L->handler.type == args[1].type && L->handler.v == args[1].v) {
            L->active = 0;
        }
    }
    return js_undef();
}

static JsVal nat_dom_dispatch(JsVm *vm, JsVal tv, const JsVal *args, u32 argc) {
    if (argc < 1) return js_bool(true);
    i32 ni = jdom_this_node(tv);
    if (ni == -99) ni = -2;
    char ty[24];
    if (args[0].type == JS_OBJ) {
        JsVal tv_ty = js_obj_get_c(vm, (i32)args[0].v, "type");
        jdom_str_to_buf(vm, tv_ty, ty, sizeof(ty));
    } else {
        jdom_str_to_buf(vm, args[0], ty, sizeof(ty));
    }
    bool prevented = js_vm_dispatch_event(vm, ni, ty, 0);
    return js_bool(!prevented);
}

static JsVal nat_dom_nop(JsVm *vm, JsVal tv, const JsVal *args, u32 argc) {
    (void)vm; (void)tv; (void)args; (void)argc;
    return js_undef();
}

/* ==================== Storage, Location, History, Timers, Fetch ==================== */

static JsVal nat_st_get(JsVm *vm, JsVal tv, const JsVal *args, u32 argc) {
    if (!vm->sec || tv.type != JS_OBJ || argc < 1) return js_null();
    bool is_sess = (vm->objs[(i32)tv.v].kind == JS_OBJ_STORAGE_SESSION);
    char orig[96], key[64];
    jdom_origin_str(vm, orig, sizeof(orig));
    jdom_str_to_buf(vm, args[0], key, sizeof(key));
    const char *v = web_sec_storage_get(vm->sec, orig, is_sess, key);
    return v ? js_str_c(vm, v) : js_null();
}

static JsVal nat_st_set(JsVm *vm, JsVal tv, const JsVal *args, u32 argc) {
    if (!vm->sec || tv.type != JS_OBJ || argc < 2) return js_undef();
    bool is_sess = (vm->objs[(i32)tv.v].kind == JS_OBJ_STORAGE_SESSION);
    char orig[96], key[64], val[192];
    jdom_origin_str(vm, orig, sizeof(orig));
    jdom_str_to_buf(vm, args[0], key, sizeof(key));
    jdom_str_to_buf(vm, args[1], val, sizeof(val));
    web_sec_storage_set(vm->sec, orig, is_sess, key, val);
    return js_undef();
}

static JsVal nat_st_rem(JsVm *vm, JsVal tv, const JsVal *args, u32 argc) {
    if (!vm->sec || tv.type != JS_OBJ || argc < 1) return js_undef();
    bool is_sess = (vm->objs[(i32)tv.v].kind == JS_OBJ_STORAGE_SESSION);
    char orig[96], key[64];
    jdom_origin_str(vm, orig, sizeof(orig));
    jdom_str_to_buf(vm, args[0], key, sizeof(key));
    web_sec_storage_remove(vm->sec, orig, is_sess, key);
    return js_undef();
}

static JsVal nat_st_clear(JsVm *vm, JsVal tv, const JsVal *args, u32 argc) {
    (void)args; (void)argc;
    if (!vm->sec || tv.type != JS_OBJ) return js_undef();
    bool is_sess = (vm->objs[(i32)tv.v].kind == JS_OBJ_STORAGE_SESSION);
    char orig[96];
    jdom_origin_str(vm, orig, sizeof(orig));
    web_sec_storage_clear(vm->sec, orig, is_sess);
    return js_undef();
}

static JsVal nat_st_key(JsVm *vm, JsVal tv, const JsVal *args, u32 argc) {
    if (!vm->sec || tv.type != JS_OBJ || argc < 1) return js_null();
    bool is_sess = (vm->objs[(i32)tv.v].kind == JS_OBJ_STORAGE_SESSION);
    char orig[96];
    jdom_origin_str(vm, orig, sizeof(orig));
    const char *k = web_sec_storage_key(vm->sec, orig, is_sess, (u32)js_to_i64(vm, args[0]));
    return k ? js_str_c(vm, k) : js_null();
}

static JsVal nat_loc_assign(JsVm *vm, JsVal tv, const JsVal *args, u32 argc) {
    (void)tv;
    if (argc < 1) return js_undef();
    char rel[192], abs[256];
    jdom_str_to_buf(vm, args[0], rel, sizeof(rel));
    if (!web_sec_url_safe_nav(rel)) {
        if (vm->sec) web_sec_console_add(vm->sec, WEB_CON_CSP, "Blocked unsafe navigation URL");
        return js_undef();
    }
    if (vm->eng) web_resolve_url(vm->eng->base_href, rel, abs, sizeof(abs));
    else web_strcpy(abs, rel, sizeof(abs));
    if (vm->host.navigate_fn) vm->host.navigate_fn(vm->host.ctx, abs);
    return js_undef();
}

static JsVal nat_loc_reload(JsVm *vm, JsVal tv, const JsVal *args, u32 argc) {
    (void)tv; (void)args; (void)argc;
    if (vm->host.navigate_fn && vm->eng && vm->eng->base_href[0]) {
        vm->host.navigate_fn(vm->host.ctx, vm->eng->base_href);
    }
    return js_undef();
}

static JsVal nat_perf_now(JsVm *vm, JsVal tv, const JsVal *args, u32 argc) {
    (void)tv; (void)args; (void)argc;
    return js_int((i64)jdom_now_ms(vm));
}

static JsVal nat_set_timeout_impl(JsVm *vm, const JsVal *args, u32 argc, bool is_interval) {
    if (argc < 1) return js_int(0);
    if (vm->timer_cnt >= JS_MAX_TIMERS) {
        /* Recycle inactive slot */
        bool found = false;
        for (u32 i = 0; i < JS_MAX_TIMERS; i++) {
            if (!vm->timers[i].active) { found = true; break; }
        }
        if (!found) return js_int(0);
    }
    u32 delay = argc >= 2 ? (u32)(js_to_i64(vm, args[1]) > 0 ? js_to_i64(vm, args[1]) : 0) : 0;
    if (is_interval && delay < 16U) delay = 16U;
    u32 id = vm->next_timer_id++;
    u64 fire = jdom_now_ms(vm) + (u64)delay;
    for (u32 i = 0; i < JS_MAX_TIMERS; i++) {
        if (!vm->timers[i].active) {
            vm->timers[i].id = id;
            vm->timers[i].fire_ms = fire;
            vm->timers[i].interval_ms = delay;
            vm->timers[i].cb = args[0];
            vm->timers[i].active = 1;
            vm->timers[i].is_interval = is_interval ? 1 : 0;
            if (i >= vm->timer_cnt) vm->timer_cnt = i + 1U;
            return js_int((i64)id);
        }
    }
    return js_int(0);
}

static JsVal nat_set_timeout(JsVm *vm, JsVal tv, const JsVal *args, u32 argc) {
    (void)tv; return nat_set_timeout_impl(vm, args, argc, false);
}
static JsVal nat_set_interval(JsVm *vm, JsVal tv, const JsVal *args, u32 argc) {
    (void)tv; return nat_set_timeout_impl(vm, args, argc, true);
}
static JsVal nat_raf(JsVm *vm, JsVal tv, const JsVal *args, u32 argc) {
    (void)tv;
    if (argc < 1) return js_int(0);
    JsVal a[2]; a[0] = args[0]; a[1] = js_int(16);
    return nat_set_timeout_impl(vm, a, 2, false);
}
static JsVal nat_clear_timer(JsVm *vm, JsVal tv, const JsVal *args, u32 argc) {
    (void)tv;
    if (argc < 1) return js_undef();
    u32 id = (u32)js_to_i64(vm, args[0]);
    for (u32 i = 0; i < vm->timer_cnt; i++) {
        if (vm->timers[i].active && vm->timers[i].id == id) {
            vm->timers[i].active = 0;
            break;
        }
    }
    return js_undef();
}

static JsVal nat_alert(JsVm *vm, JsVal tv, const JsVal *args, u32 argc) {
    (void)tv;
    char msg[192];
    msg[0] = 0;
    if (argc > 0) jdom_str_to_buf(vm, args[0], msg, sizeof(msg));
    if (vm->sec) {
        char line[256];
        usize p = 0;
        jdom_append_c(line, &p, sizeof(line), "[alert] ");
        jdom_append_c(line, &p, sizeof(line), msg);
        web_sec_console_add(vm->sec, WEB_CON_INFO, line);
    }
    return js_undef();
}

static JsVal nat_match_media(JsVm *vm, JsVal tv, const JsVal *args, u32 argc) {
    (void)tv;
    i32 oi = js_obj_new(vm, JS_OBJ_PLAIN);
    if (oi < 0) return js_null();
    bool matches = false;
    if (argc > 0 && vm->eng) {
        char q[128];
        jdom_str_to_buf(vm, args[0], q, sizeof(q));
        if (q[0]) {
            bool has_dark = false, has_light = false;
            usize ql = web_strlen(q);
            for (usize i = 0; i + 4U <= ql; i++) {
                if (web_slice_eq_ci2(q + i, 4, "dark", 4)) has_dark = true;
                if (i + 5U <= ql && web_slice_eq_ci2(q + i, 5, "light", 5)) has_light = true;
            }
            if (has_dark) matches = vm->eng->dark_mode;
            else if (has_light) matches = !vm->eng->dark_mode;
        }
    }
    js_obj_set_c(vm, oi, "matches", js_bool(matches));
    js_obj_set_c(vm, oi, "media", argc > 0 ? args[0] : js_str_c(vm, ""));
    js_obj_set_c(vm, oi, "addListener", js_native_reg(vm, nat_dom_nop));
    js_obj_set_c(vm, oi, "addEventListener", js_native_reg(vm, nat_dom_nop));
    JsVal r = { JS_OBJ, 0, 0, 0, (u64)(u32)oi };
    return r;
}

/* Response.text() and Response.json() */
static JsVal nat_resp_text(JsVm *vm, JsVal tv, const JsVal *args, u32 argc) {
    (void)args; (void)argc;
    if (tv.type != JS_OBJ) return js_promise_make(vm, 2, js_str_c(vm, "Invalid Response"));
    JsVal body = js_obj_get_c(vm, (i32)tv.v, "_body");
    return js_promise_make(vm, 1, body);
}

static JsVal nat_resp_json(JsVm *vm, JsVal tv, const JsVal *args, u32 argc) {
    (void)args; (void)argc;
    if (tv.type != JS_OBJ) return js_promise_make(vm, 2, js_str_c(vm, "Invalid Response"));
    JsVal body = js_obj_get_c(vm, (i32)tv.v, "_body");
    JsVal parse_fn = js_obj_get_c(vm, vm->json_obj, "parse");
    JsVal a[1]; a[0] = body;
    JsVal parsed = js_call_fn(vm, parse_fn, (JsVal){ JS_OBJ, 0, 0, 0, (u64)(u32)vm->json_obj }, a, 1);
    if (vm->throwing) {
        JsVal err = vm->thrown;
        vm->throwing = false;
        return js_promise_make(vm, 2, err);
    }
    return js_promise_make(vm, 1, parsed);
}

static JsVal nat_fetch(JsVm *vm, JsVal tv, const JsVal *args, u32 argc) {
    (void)tv;
    if (argc < 1) return js_promise_make(vm, 2, js_error(vm, "TypeError", "fetch requires URL"));
    char raw[256], url[256], method[8], body[1024], ctype[64];
    jdom_str_to_buf(vm, args[0], raw, sizeof(raw));
    web_strcpy(method, "GET", sizeof(method));
    body[0] = 0;
    ctype[0] = 0;
    if (argc >= 2 && args[1].type == JS_OBJ) {
        i32 opt = (i32)args[1].v;
        JsVal mv = js_obj_get_c(vm, opt, "method");
        if (mv.type == JS_STR) {
            jdom_str_to_buf(vm, mv, method, sizeof(method));
            for (usize i = 0; method[i]; i++) method[i] = web_upper(method[i]);
        }
        JsVal bv = js_obj_get_c(vm, opt, "body");
        if (bv.type != JS_UNDEF && bv.type != JS_NULL) jdom_str_to_buf(vm, bv, body, sizeof(body));
        JsVal hv = js_obj_get_c(vm, opt, "headers");
        if (hv.type == JS_OBJ) {
            JsVal ct = js_obj_get_c(vm, (i32)hv.v, "Content-Type");
            if (ct.type == JS_UNDEF) ct = js_obj_get_c(vm, (i32)hv.v, "content-type");
            if (ct.type == JS_STR) jdom_str_to_buf(vm, ct, ctype, sizeof(ctype));
        }
    }
    if (vm->eng) web_resolve_url(vm->eng->base_href, raw, url, sizeof(url));
    else web_strcpy(url, raw, sizeof(url));

    if (!web_sec_url_safe_nav(url)) {
        if (vm->sec) web_sec_netlog_add(vm->sec, method, "fetch", url, 0, 0, 0, 0, 0, 0, true, false,
                                        "unsafe-scheme", "", "");
        return js_promise_make(vm, 2, js_error(vm, "TypeError", "Blocked unsafe URL"));
    }
    if (vm->sec) {
        char upg[256];
        if (web_sec_upgrade_url(vm->sec, url, upg, sizeof(upg))) web_strcpy(url, upg, sizeof(url));
        if (web_sec_is_tracker(vm->sec, url)) {
            vm->sec->blocked_trackers++;
            web_sec_netlog_add(vm->sec, method, "fetch", url, 0, 0, 0, 0, 0, 0, true, false,
                               "tracker-shield", "", "");
            return js_promise_make(vm, 2, js_error(vm, "TypeError", "Blocked by Tracker Shield"));
        }
        if (!web_sec_check_mixed_content(vm->sec, url, true)) {
            web_sec_netlog_add(vm->sec, method, "fetch", url, 0, 0, 0, 0, 0, 0, true, false,
                               "mixed-content", "", "");
            return js_promise_make(vm, 2, js_error(vm, "TypeError", "Blocked mixed content"));
        }
        if (!web_csp_allow(vm->sec, WEB_CSP_CONNECT, url, false, false)) {
            web_sec_netlog_add(vm->sec, method, "fetch", url, 0, 0, 0, 0, 0, 0, true, false,
                               "csp-connect-src", "", "");
            return js_promise_make(vm, 2, js_error(vm, "TypeError", "Blocked by CSP connect-src"));
        }
    }
    if (!vm->host.fetch_fn) {
        return js_promise_make(vm, 2, js_error(vm, "TypeError", "fetch unavailable offline"));
    }

    i32 status = 0;
    usize rlen = 0;
    char acao[128];
    acao[0] = 0;
    vm->scratch_b[0] = 0;
    u64 t0 = jdom_now_ms(vm);
    bool ok = vm->host.fetch_fn(vm->host.ctx, url, method, body, web_strlen(body), ctype,
                                &status, vm->scratch_b, sizeof(vm->scratch_b) - 1U, &rlen,
                                acao, sizeof(acao));
    u32 rtt = (u32)(jdom_now_ms(vm) - t0);
    bool is_https = (url[0] == 'h' && url[1] == 't' && url[2] == 't' && url[3] == 'p' && url[4] == 's');
    if (!ok) {
        if (vm->sec) web_sec_netlog_add(vm->sec, method, "fetch", url, status, 0, 0, rtt, 0, 0,
                                        false, is_https, "network-error", "", "");
        return js_promise_make(vm, 2, js_error(vm, "TypeError", "Network fetch failed"));
    }
    if (vm->sec && !web_sec_check_cors(vm->sec, url, acao)) {
        web_sec_netlog_add(vm->sec, method, "fetch", url, status, (u32)rlen, (u32)rlen, rtt, 0, 0,
                           true, is_https, "cors-blocked", "", "");
        return js_promise_make(vm, 2, js_error(vm, "TypeError", "Blocked by CORS policy"));
    }
    if (vm->sec) web_sec_netlog_add(vm->sec, method, "fetch", url, status, (u32)rlen, (u32)rlen, rtt,
                                    0, 0, false, is_https, "", "text/plain", "");
    i32 ro = js_obj_new(vm, JS_OBJ_RESPONSE);
    if (ro < 0) return js_promise_make(vm, 2, js_error(vm, "RangeError", "OOM"));
    js_obj_set_c(vm, ro, "ok", js_bool(status >= 200 && status < 300));
    js_obj_set_c(vm, ro, "status", js_int(status));
    js_obj_set_c(vm, ro, "url", js_str_c(vm, url));
    js_obj_set_c(vm, ro, "_body", js_str_make(vm, vm->scratch_b, rlen));
    js_obj_set_c(vm, ro, "text", js_native_reg(vm, nat_resp_text));
    js_obj_set_c(vm, ro, "json", js_native_reg(vm, nat_resp_json));
    JsVal rv = { JS_OBJ, 0, 0, 0, (u64)(u32)ro };
    return js_promise_make(vm, 1, rv);
}

/* URL & URLSearchParams constructors */
static JsVal nat_url_ctor(JsVm *vm, JsVal tv, const JsVal *args, u32 argc) {
    (void)tv;
    i32 oi = js_obj_new(vm, JS_OBJ_URL);
    if (oi < 0) return js_null();
    char raw[256], base[256], full[256];
    raw[0] = 0; base[0] = 0;
    if (argc > 0) jdom_str_to_buf(vm, args[0], raw, sizeof(raw));
    if (argc > 1) jdom_str_to_buf(vm, args[1], base, sizeof(base));
    else if (vm->eng) web_strcpy(base, vm->eng->base_href, sizeof(base));
    web_resolve_url(base, raw, full, sizeof(full));
    WebOrigin o;
    web_sec_parse_origin(full, &o);
    char ostr[160];
    web_sec_origin_str(&o, ostr, sizeof(ostr));
    js_obj_set_c(vm, oi, "href", js_str_c(vm, full));
    js_obj_set_c(vm, oi, "origin", js_str_c(vm, ostr));
    js_obj_set_c(vm, oi, "hostname", js_str_c(vm, o.host));
    char prot[16]; usize pp = 0;
    jdom_append_c(prot, &pp, sizeof(prot), o.scheme);
    jdom_append_c(prot, &pp, sizeof(prot), ":");
    js_obj_set_c(vm, oi, "protocol", js_str_c(vm, prot));
    /* Extract pathname, search, hash */
    const char *p = full;
    for (usize i = 0; full[i]; i++) {
        if (full[i] == ':' && full[i + 1] == '/' && full[i + 2] == '/') { p = full + i + 3; break; }
    }
    while (*p && *p != '/' && *p != '?' && *p != '#') p++;
    const char *q = p;
    while (*q && *q != '?' && *q != '#') q++;
    const char *h = q;
    while (*h && *h != '#') h++;
    js_obj_set_c(vm, oi, "pathname", p < q ? js_str_make(vm, p, (usize)(q - p)) : js_str_c(vm, "/"));
    js_obj_set_c(vm, oi, "search", q < h ? js_str_make(vm, q, (usize)(h - q)) : js_str_c(vm, ""));
    js_obj_set_c(vm, oi, "hash", *h ? js_str_c(vm, h) : js_str_c(vm, ""));
    JsVal r = { JS_OBJ, 0, 0, 0, (u64)(u32)oi };
    return r;
}

static JsVal nat_usp_get(JsVm *vm, JsVal tv, const JsVal *args, u32 argc) {
    if (tv.type != JS_OBJ || argc < 1) return js_null();
    char k[64];
    jdom_str_to_buf(vm, args[0], k, sizeof(k));
    JsVal v = js_obj_get((JsVm *)vm, (i32)tv.v, k, web_strlen(k));
    return v.type == JS_UNDEF ? js_null() : v;
}
static JsVal nat_usp_set(JsVm *vm, JsVal tv, const JsVal *args, u32 argc) {
    if (tv.type != JS_OBJ || argc < 2) return js_undef();
    char k[64];
    jdom_str_to_buf(vm, args[0], k, sizeof(k));
    js_obj_set(vm, (i32)tv.v, k, web_strlen(k), args[1]);
    return js_undef();
}
static JsVal nat_usp_has(JsVm *vm, JsVal tv, const JsVal *args, u32 argc) {
    if (tv.type != JS_OBJ || argc < 1) return js_bool(false);
    char k[64];
    jdom_str_to_buf(vm, args[0], k, sizeof(k));
    JsVal v = js_obj_get(vm, (i32)tv.v, k, web_strlen(k));
    return js_bool(v.type != JS_UNDEF);
}
static JsVal nat_usp_ctor(JsVm *vm, JsVal tv, const JsVal *args, u32 argc) {
    (void)tv;
    i32 oi = js_obj_new(vm, JS_OBJ_URLPARAMS);
    if (oi < 0) return js_null();
    js_obj_set_c(vm, oi, "get", js_native_reg(vm, nat_usp_get));
    js_obj_set_c(vm, oi, "set", js_native_reg(vm, nat_usp_set));
    js_obj_set_c(vm, oi, "has", js_native_reg(vm, nat_usp_has));
    if (argc > 0 && args[0].type == JS_STR) {
        char q[512];
        jdom_str_to_buf(vm, args[0], q, sizeof(q));
        usize i = (q[0] == '?') ? 1U : 0U;
        while (q[i]) {
            usize ks = i;
            while (q[i] && q[i] != '=' && q[i] != '&') i++;
            usize ke = i;
            usize vs = i, ve = i;
            if (q[i] == '=') {
                i++;
                vs = i;
                while (q[i] && q[i] != '&') i++;
                ve = i;
            }
            if (ke > ks) {
                js_obj_set(vm, oi, q + ks, ke - ks, js_str_make(vm, q + vs, ve - vs));
            }
            if (q[i] == '&') i++;
        }
    }
    JsVal r = { JS_OBJ, 0, 0, 0, (u64)(u32)oi };
    return r;
}

/* ==================== Property Dispatch for DOM & Special Objects ==================== */

JsVal js_dom_get_prop(JsVm *vm, i32 node_idx, const char *key, usize klen) {
    if (!vm || !key || klen == 0) return js_undef();

    /* Window (-2) */
    if (node_idx == -2) {
        if (web_slice_eq(key, klen, "document", 8)) return js_dom_val(-1);
        if (web_slice_eq(key, klen, "window", 6) || web_slice_eq(key, klen, "self", 4) ||
            web_slice_eq(key, klen, "globalThis", 10)) return js_dom_val(-2);
        if (web_slice_eq(key, klen, "innerWidth", 10)) return js_int(vm->eng ? vm->eng->vp_w : 0);
        if (web_slice_eq(key, klen, "innerHeight", 11)) return js_int(vm->eng ? vm->eng->vp_h : 0);
        if (web_slice_eq(key, klen, "devicePixelRatio", 16)) return js_int(1);
        if (web_slice_eq(key, klen, "addEventListener", 16)) return js_native_reg(vm, nat_dom_add_ev);
        if (web_slice_eq(key, klen, "removeEventListener", 19)) return js_native_reg(vm, nat_dom_rem_ev);
        if (web_slice_eq(key, klen, "dispatchEvent", 13)) return js_native_reg(vm, nat_dom_dispatch);
        if (vm->global_obj >= 0) return js_obj_get(vm, vm->global_obj, key, klen);
        return js_undef();
    }

    /* Document (-1) */
    if (node_idx == -1) {
        if (web_slice_eq(key, klen, "title", 5)) return js_str_c(vm, vm->eng ? vm->eng->title : "");
        if (web_slice_eq(key, klen, "URL", 3)) return js_str_c(vm, vm->eng ? vm->eng->base_href : "");
        if (web_slice_eq(key, klen, "domain", 6)) {
            return js_str_c(vm, (vm->sec && vm->sec->current_origin.valid) ? vm->sec->current_origin.host : "");
        }
        if (web_slice_eq(key, klen, "readyState", 10)) return js_str_c(vm, "complete");
        if (web_slice_eq(key, klen, "documentElement", 15)) {
            i32 h = find_tag_node(vm->eng, WEB_TAG_HTML);
            return h >= 0 ? js_dom_val(h) : js_null();
        }
        if (web_slice_eq(key, klen, "head", 4)) {
            i32 h = find_tag_node(vm->eng, WEB_TAG_HEAD);
            return h >= 0 ? js_dom_val(h) : js_null();
        }
        if (web_slice_eq(key, klen, "body", 4)) {
            i32 b = find_tag_node(vm->eng, WEB_TAG_BODY);
            return b >= 0 ? js_dom_val(b) : js_null();
        }
        if (web_slice_eq(key, klen, "cookie", 6)) {
            char cbuf[512];
            cbuf[0] = 0;
            if (vm->sec && vm->eng) web_sec_cookie_js_get(vm->sec, vm->eng->base_href, cbuf, sizeof(cbuf));
            return js_str_c(vm, cbuf);
        }
        if (web_slice_eq(key, klen, "getElementById", 14)) return js_native_reg(vm, nat_doc_get_by_id);
        if (web_slice_eq(key, klen, "getElementsByTagName", 20)) return js_native_reg(vm, nat_dom_get_by_tag);
        if (web_slice_eq(key, klen, "getElementsByClassName", 22)) return js_native_reg(vm, nat_dom_get_by_cls);
        if (web_slice_eq(key, klen, "querySelector", 13)) return js_native_reg(vm, nat_dom_qs);
        if (web_slice_eq(key, klen, "querySelectorAll", 16)) return js_native_reg(vm, nat_dom_qsa);
        if (web_slice_eq(key, klen, "createElement", 13)) return js_native_reg(vm, nat_doc_create_el);
        if (web_slice_eq(key, klen, "createTextNode", 14)) return js_native_reg(vm, nat_doc_create_text);
        if (web_slice_eq(key, klen, "createDocumentFragment", 22)) return js_native_reg(vm, nat_doc_create_frag);
        if (web_slice_eq(key, klen, "addEventListener", 16)) return js_native_reg(vm, nat_dom_add_ev);
        if (web_slice_eq(key, klen, "removeEventListener", 19)) return js_native_reg(vm, nat_dom_rem_ev);
        if (web_slice_eq(key, klen, "dispatchEvent", 13)) return js_native_reg(vm, nat_dom_dispatch);
        return js_undef();
    }

    /* Element / Text node (>= 0) */
    if (!vm->eng || node_idx < 0 || (u32)node_idx >= vm->eng->node_cnt) return js_undef();
    const WebNode *n = &vm->eng->nodes[node_idx];

    if (web_slice_eq(key, klen, "id", 2)) {
        usize l = 0; const char *v = web_node_attr(vm->eng, node_idx, "id", &l);
        return v ? js_str_make(vm, v, l) : js_str_c(vm, "");
    }
    if (web_slice_eq(key, klen, "tagName", 7) || web_slice_eq(key, klen, "nodeName", 8)) {
        if (n->tag == WEB_TAG_TEXT) return js_str_c(vm, "#text");
        const char *tn = web_tag_name(n->tag);
        char up[24]; usize i = 0;
        while (tn[i] && i + 1U < sizeof(up)) { up[i] = web_upper(tn[i]); i++; }
        up[i] = 0;
        return js_str_c(vm, up);
    }
    if (web_slice_eq(key, klen, "nodeType", 8)) return js_int(n->tag == WEB_TAG_TEXT ? 3 : 1);
    if (web_slice_eq(key, klen, "className", 9)) {
        usize l = 0; const char *v = web_node_attr(vm->eng, node_idx, "class", &l);
        return v ? js_str_make(vm, v, l) : js_str_c(vm, "");
    }
    if (web_slice_eq(key, klen, "classList", 9)) {
        i32 oi = js_obj_new(vm, JS_OBJ_DOM_CLASSLIST);
        if (oi < 0) return js_null();
        vm->objs[oi].extra_node = node_idx;
        js_obj_set_c(vm, oi, "add", js_native_reg(vm, nat_cl_add));
        js_obj_set_c(vm, oi, "remove", js_native_reg(vm, nat_cl_remove));
        js_obj_set_c(vm, oi, "toggle", js_native_reg(vm, nat_cl_toggle));
        js_obj_set_c(vm, oi, "contains", js_native_reg(vm, nat_cl_contains));
        JsVal r = { JS_OBJ, 0, 0, 0, (u64)(u32)oi };
        return r;
    }
    if (web_slice_eq(key, klen, "style", 5)) {
        i32 oi = js_obj_new(vm, JS_OBJ_DOM_STYLE);
        if (oi < 0) return js_null();
        vm->objs[oi].extra_node = node_idx;
        JsVal r = { JS_OBJ, 0, 0, 0, (u64)(u32)oi };
        return r;
    }
    if (web_slice_eq(key, klen, "dataset", 7)) {
        i32 oi = js_obj_new(vm, JS_OBJ_DOM_DATASET);
        if (oi < 0) return js_null();
        vm->objs[oi].extra_node = node_idx;
        JsVal r = { JS_OBJ, 0, 0, 0, (u64)(u32)oi };
        return r;
    }
    if (web_slice_eq(key, klen, "textContent", 11) || web_slice_eq(key, klen, "innerText", 9)) {
        usize got = web_dom_get_text(vm->eng, node_idx, vm->scratch_b, sizeof(vm->scratch_b));
        return js_str_make(vm, vm->scratch_b, got);
    }
    if (web_slice_eq(key, klen, "innerHTML", 9)) {
        usize got = web_dom_get_inner_html(vm->eng, node_idx, vm->scratch_b, sizeof(vm->scratch_b));
        return js_str_make(vm, vm->scratch_b, got);
    }
    if (web_slice_eq(key, klen, "value", 5)) {
        usize l = 0; const char *v = web_node_attr(vm->eng, node_idx, "value", &l);
        return v ? js_str_make(vm, v, l) : js_str_c(vm, "");
    }
    if (web_slice_eq(key, klen, "checked", 7)) return js_bool(n->checked != 0);
    if (web_slice_eq(key, klen, "disabled", 8)) return js_bool(n->disabled != 0);
    if (web_slice_eq(key, klen, "open", 4)) return js_bool(n->is_open != 0);
    if (web_slice_eq(key, klen, "href", 4)) {
        usize l = 0; const char *v = web_node_attr(vm->eng, node_idx, "href", &l);
        return v ? js_str_make(vm, v, l) : js_str_c(vm, "");
    }
    if (web_slice_eq(key, klen, "src", 3)) {
        usize l = 0; const char *v = web_node_attr(vm->eng, node_idx, "src", &l);
        return v ? js_str_make(vm, v, l) : js_str_c(vm, "");
    }
    if (web_slice_eq(key, klen, "parentNode", 10) || web_slice_eq(key, klen, "parentElement", 13)) {
        return n->parent >= 0 ? js_dom_val(n->parent) : js_null();
    }
    if (web_slice_eq(key, klen, "firstChild", 10)) return n->first_child >= 0 ? js_dom_val(n->first_child) : js_null();
    if (web_slice_eq(key, klen, "lastChild", 9)) return n->last_child >= 0 ? js_dom_val(n->last_child) : js_null();
    if (web_slice_eq(key, klen, "nextSibling", 11)) return n->next_sib >= 0 ? js_dom_val(n->next_sib) : js_null();
    if (web_slice_eq(key, klen, "previousSibling", 15)) return n->prev_sib >= 0 ? js_dom_val(n->prev_sib) : js_null();
    if (web_slice_eq(key, klen, "firstElementChild", 17)) {
        i16 ch = n->first_child;
        u32 g = 0;
        while (ch >= 0 && (u32)ch < vm->eng->node_cnt && g++ < WEB_MAX_NODES) {
            if (vm->eng->nodes[ch].tag != WEB_TAG_TEXT) return js_dom_val(ch);
            ch = vm->eng->nodes[ch].next_sib;
        }
        return js_null();
    }
    if (web_slice_eq(key, klen, "nextElementSibling", 18)) {
        i16 sb = n->next_sib;
        u32 g = 0;
        while (sb >= 0 && (u32)sb < vm->eng->node_cnt && g++ < WEB_MAX_NODES) {
            if (vm->eng->nodes[sb].tag != WEB_TAG_TEXT) return js_dom_val(sb);
            sb = vm->eng->nodes[sb].next_sib;
        }
        return js_null();
    }
    if (web_slice_eq(key, klen, "children", 8)) {
        i32 ai = js_arr_new(vm, 4);
        i16 ch = n->first_child;
        u32 g = 0;
        while (ch >= 0 && (u32)ch < vm->eng->node_cnt && g++ < WEB_MAX_NODES) {
            if (vm->eng->nodes[ch].tag != WEB_TAG_TEXT && ai >= 0) js_arr_push(vm, ai, js_dom_val(ch));
            ch = vm->eng->nodes[ch].next_sib;
        }
        JsVal r = { JS_ARR, 0, 0, 0, (u64)(u32)(ai >= 0 ? ai : 0) };
        return r;
    }
    if (web_slice_eq(key, klen, "childNodes", 10)) {
        i32 ai = js_arr_new(vm, 4);
        i16 ch = n->first_child;
        u32 g = 0;
        while (ch >= 0 && (u32)ch < vm->eng->node_cnt && g++ < WEB_MAX_NODES) {
            if (ai >= 0) js_arr_push(vm, ai, js_dom_val(ch));
            ch = vm->eng->nodes[ch].next_sib;
        }
        JsVal r = { JS_ARR, 0, 0, 0, (u64)(u32)(ai >= 0 ? ai : 0) };
        return r;
    }
    if (web_slice_eq(key, klen, "width", 5)) {
        usize l = 0; const char *v = web_node_attr(vm->eng, node_idx, "width", &l);
        if (v) return js_int(js_f64_to_i64(js_f64_parse(v, l)));
        i16 bi = n->box_idx;
        return js_int((bi >= 0 && (u32)bi < vm->eng->box_cnt) ? vm->eng->boxes[bi].w : 0);
    }
    if (web_slice_eq(key, klen, "height", 6)) {
        usize l = 0; const char *v = web_node_attr(vm->eng, node_idx, "height", &l);
        if (v) return js_int(js_f64_to_i64(js_f64_parse(v, l)));
        i16 bi = n->box_idx;
        return js_int((bi >= 0 && (u32)bi < vm->eng->box_cnt) ? vm->eng->boxes[bi].h : 0);
    }
    if (web_slice_eq(key, klen, "getAttribute", 12)) return js_native_reg(vm, nat_dom_get_attr);
    if (web_slice_eq(key, klen, "setAttribute", 12)) return js_native_reg(vm, nat_dom_set_attr);
    if (web_slice_eq(key, klen, "removeAttribute", 15)) return js_native_reg(vm, nat_dom_rem_attr);
    if (web_slice_eq(key, klen, "hasAttribute", 12)) return js_native_reg(vm, nat_dom_has_attr);
    if (web_slice_eq(key, klen, "appendChild", 11)) return js_native_reg(vm, nat_dom_append);
    if (web_slice_eq(key, klen, "removeChild", 11)) return js_native_reg(vm, nat_dom_remove_child);
    if (web_slice_eq(key, klen, "insertBefore", 12)) return js_native_reg(vm, nat_dom_insert_before);
    if (web_slice_eq(key, klen, "remove", 6)) return js_native_reg(vm, nat_dom_remove);
    if (web_slice_eq(key, klen, "cloneNode", 9)) return js_native_reg(vm, nat_dom_clone);
    if (web_slice_eq(key, klen, "querySelector", 13)) return js_native_reg(vm, nat_dom_qs);
    if (web_slice_eq(key, klen, "querySelectorAll", 16)) return js_native_reg(vm, nat_dom_qsa);
    if (web_slice_eq(key, klen, "getElementsByTagName", 20)) return js_native_reg(vm, nat_dom_get_by_tag);
    if (web_slice_eq(key, klen, "getElementsByClassName", 22)) return js_native_reg(vm, nat_dom_get_by_cls);
    if (web_slice_eq(key, klen, "matches", 7)) return js_native_reg(vm, nat_dom_matches);
    if (web_slice_eq(key, klen, "closest", 7)) return js_native_reg(vm, nat_dom_closest);
    if (web_slice_eq(key, klen, "getBoundingClientRect", 21)) return js_native_reg(vm, nat_dom_bcr);
    if (web_slice_eq(key, klen, "getContext", 10)) return js_native_reg(vm, nat_dom_get_ctx);
    if (web_slice_eq(key, klen, "focus", 5)) return js_native_reg(vm, nat_dom_focus);
    if (web_slice_eq(key, klen, "addEventListener", 16)) return js_native_reg(vm, nat_dom_add_ev);
    if (web_slice_eq(key, klen, "removeEventListener", 19)) return js_native_reg(vm, nat_dom_rem_ev);
    if (web_slice_eq(key, klen, "dispatchEvent", 13)) return js_native_reg(vm, nat_dom_dispatch);
    return js_undef();
}

void js_dom_set_prop(JsVm *vm, i32 node_idx, const char *key, usize klen, JsVal val) {
    if (!vm || !key || klen == 0) return;
    if (node_idx == -2) {
        if (vm->global_obj >= 0) js_obj_set(vm, vm->global_obj, key, klen, val);
        return;
    }
    if (node_idx == -1) {
        if (web_slice_eq(key, klen, "title", 5) && vm->eng) {
            jdom_str_to_buf(vm, val, vm->eng->title, sizeof(vm->eng->title));
            jdom_mark_dirty(vm);
        } else if (web_slice_eq(key, klen, "cookie", 6) && vm->sec && vm->eng) {
            char cbuf[256];
            jdom_str_to_buf(vm, val, cbuf, sizeof(cbuf));
            web_sec_cookie_set(vm->sec, vm->eng->base_href, cbuf, true);
        }
        return;
    }
    if (!vm->eng || node_idx < 0 || (u32)node_idx >= vm->eng->node_cnt) return;

    if (web_slice_eq(key, klen, "textContent", 11) || web_slice_eq(key, klen, "innerText", 9)) {
        jdom_str_to_buf(vm, val, vm->scratch_b, sizeof(vm->scratch_b));
        web_dom_set_text(vm->eng, node_idx, vm->scratch_b, web_strlen(vm->scratch_b));
        jdom_mark_dirty(vm);
    } else if (web_slice_eq(key, klen, "innerHTML", 9)) {
        jdom_str_to_buf(vm, val, vm->scratch_b, sizeof(vm->scratch_b));
        web_dom_set_inner_html(vm->eng, node_idx, vm->scratch_b, web_strlen(vm->scratch_b));
        jdom_mark_dirty(vm);
    } else if (web_slice_eq(key, klen, "className", 9)) {
        char buf[256];
        jdom_str_to_buf(vm, val, buf, sizeof(buf));
        web_dom_set_attr(vm->eng, node_idx, "class", buf);
        jdom_mark_dirty(vm);
    } else if (web_slice_eq(key, klen, "id", 2)) {
        char buf[128];
        jdom_str_to_buf(vm, val, buf, sizeof(buf));
        web_dom_set_attr(vm->eng, node_idx, "id", buf);
        jdom_mark_dirty(vm);
    } else if (web_slice_eq(key, klen, "value", 5)) {
        char buf[256];
        jdom_str_to_buf(vm, val, buf, sizeof(buf));
        web_dom_set_attr(vm->eng, node_idx, "value", buf);
        jdom_mark_dirty(vm);
    } else if (web_slice_eq(key, klen, "checked", 7)) {
        vm->eng->nodes[node_idx].checked = js_is_truthy(vm, val) ? 1 : 0;
        jdom_mark_dirty(vm);
    } else if (web_slice_eq(key, klen, "disabled", 8)) {
        vm->eng->nodes[node_idx].disabled = js_is_truthy(vm, val) ? 1 : 0;
        jdom_mark_dirty(vm);
    } else if (web_slice_eq(key, klen, "open", 4)) {
        vm->eng->nodes[node_idx].is_open = js_is_truthy(vm, val) ? 1 : 0;
        jdom_mark_dirty(vm);
    } else if (web_slice_eq(key, klen, "href", 4)) {
        char buf[256];
        jdom_str_to_buf(vm, val, buf, sizeof(buf));
        web_dom_set_attr(vm->eng, node_idx, "href", buf);
        jdom_mark_dirty(vm);
    } else if (web_slice_eq(key, klen, "src", 3)) {
        char buf[256];
        jdom_str_to_buf(vm, val, buf, sizeof(buf));
        web_dom_set_attr(vm->eng, node_idx, "src", buf);
        jdom_mark_dirty(vm);
    }
}

JsVal js_special_obj_get(JsVm *vm, i32 obj_idx, const char *key, usize klen) {
    if (!vm || obj_idx < 0 || (u32)obj_idx >= vm->obj_cnt) return js_undef();
    const JsObj *o = &vm->objs[obj_idx];

    if (o->kind == JS_OBJ_DOM_STYLE) {
        if (web_slice_eq(key, klen, "cssText", 7)) {
            usize l = 0; const char *v = web_node_attr(vm->eng, o->extra_node, "style", &l);
            return v ? js_str_make(vm, v, l) : js_str_c(vm, "");
        }
        char prop[64], val[128];
        camel_to_kebab(key, klen, prop, sizeof(prop));
        usize got = style_attr_get(vm, o->extra_node, prop, val, sizeof(val));
        return js_str_make(vm, val, got);
    }
    if (o->kind == JS_OBJ_DOM_DATASET) {
        char attr[96]; usize p = 0;
        jdom_append_c(attr, &p, sizeof(attr), "data-");
        char kb[64];
        camel_to_kebab(key, klen, kb, sizeof(kb));
        jdom_append_c(attr, &p, sizeof(attr), kb);
        usize l = 0; const char *v = web_node_attr(vm->eng, o->extra_node, attr, &l);
        return v ? js_str_make(vm, v, l) : js_undef();
    }
    if (o->kind == JS_OBJ_DOM_CLASSLIST && web_slice_eq(key, klen, "length", 6)) {
        usize len = 0; const char *s = web_node_attr(vm->eng, o->extra_node, "class", &len);
        u32 cnt = 0, i = 0;
        while (s && i < len) {
            while (i < len && web_isspace(s[i])) i++;
            if (i < len) { cnt++; while (i < len && !web_isspace(s[i])) i++; }
        }
        return js_int((i64)cnt);
    }
    if (o->kind == JS_OBJ_STORAGE_LOCAL || o->kind == JS_OBJ_STORAGE_SESSION) {
        if (web_slice_eq(key, klen, "length", 6)) {
            if (!vm->sec) return js_int(0);
            char orig[96]; jdom_origin_str(vm, orig, sizeof(orig));
            return js_int((i64)web_sec_storage_count(vm->sec, orig, o->kind == JS_OBJ_STORAGE_SESSION));
        }
    }
    if (o->kind == JS_OBJ_LOCATION && vm->eng) {
        const char *url = vm->eng->base_href;
        if (web_slice_eq(key, klen, "href", 4)) return js_str_c(vm, url);
        WebOrigin org;
        web_sec_parse_origin(url, &org);
        if (web_slice_eq(key, klen, "hostname", 8) || web_slice_eq(key, klen, "host", 4)) return js_str_c(vm, org.host);
        if (web_slice_eq(key, klen, "protocol", 8)) {
            char pr[16]; usize pp = 0;
            jdom_append_c(pr, &pp, sizeof(pr), org.scheme);
            jdom_append_c(pr, &pp, sizeof(pr), ":");
            return js_str_c(vm, pr);
        }
        if (web_slice_eq(key, klen, "origin", 6)) {
            char os[160]; web_sec_origin_str(&org, os, sizeof(os));
            return js_str_c(vm, os);
        }
        if (web_slice_eq(key, klen, "pathname", 8)) {
            const char *p = url;
            for (usize i = 0; url[i]; i++) {
                if (url[i] == ':' && url[i + 1] == '/' && url[i + 2] == '/') { p = url + i + 3; break; }
            }
            while (*p && *p != '/' && *p != '?' && *p != '#') p++;
            const char *q = p;
            while (*q && *q != '?' && *q != '#') q++;
            return p < q ? js_str_make(vm, p, (usize)(q - p)) : js_str_c(vm, "/");
        }
    }
    return js_undef();
}

void js_special_obj_set(JsVm *vm, i32 obj_idx, const char *key, usize klen, JsVal val) {
    if (!vm || obj_idx < 0 || (u32)obj_idx >= vm->obj_cnt) return;
    JsObj *o = &vm->objs[obj_idx];

    if (o->kind == JS_OBJ_DOM_STYLE) {
        char buf[256];
        jdom_str_to_buf(vm, val, buf, sizeof(buf));
        if (web_slice_eq(key, klen, "cssText", 7)) {
            web_dom_set_attr(vm->eng, o->extra_node, "style", buf);
            jdom_mark_dirty(vm);
            return;
        }
        char prop[64];
        camel_to_kebab(key, klen, prop, sizeof(prop));
        style_attr_set(vm, o->extra_node, prop, buf);
        return;
    }
    if (o->kind == JS_OBJ_DOM_DATASET) {
        char attr[96], buf[192], kb[64];
        usize p = 0;
        jdom_append_c(attr, &p, sizeof(attr), "data-");
        camel_to_kebab(key, klen, kb, sizeof(kb));
        jdom_append_c(attr, &p, sizeof(attr), kb);
        jdom_str_to_buf(vm, val, buf, sizeof(buf));
        web_dom_set_attr(vm->eng, o->extra_node, attr, buf);
        return;
    }
    if (o->kind == JS_OBJ_CANVAS_CTX) {
        if (web_slice_eq(key, klen, "fillStyle", 9)) {
            char buf[64]; jdom_str_to_buf(vm, val, buf, sizeof(buf));
            u32 col = 0xFF000000U;
            if (js_parse_css_color_hex(buf, web_strlen(buf), &col)) o->color_val = col;
        } else if (web_slice_eq(key, klen, "strokeStyle", 11)) {
            char buf[64]; jdom_str_to_buf(vm, val, buf, sizeof(buf));
            u32 col = 0xFF000000U;
            if (js_parse_css_color_hex(buf, web_strlen(buf), &col)) o->flags_bits = col;
        }
        return;
    }
    if (o->kind == JS_OBJ_LOCATION && web_slice_eq(key, klen, "href", 4)) {
        JsVal a[1]; a[0] = val;
        nat_loc_assign(vm, js_undef(), a, 1);
        return;
    }
}

static bool jdom_is_secure_ctx(const JsVm *vm) {
    if (!vm || !vm->eng) return false;
    const char *u = vm->eng->base_href;
    if (!u || web_strlen(u) < 8U) return false;
    return web_slice_eq_ci2(u, 8, "https://", 8) || web_slice_eq_ci2(u, 8, "olive://", 8);
}

static JsVal nat_clip_write_text(JsVm *vm, JsVal tv, const JsVal *args, u32 argc) {
    (void)tv;
    if (!jdom_is_secure_ctx(vm)) {
        return js_promise_make(vm, 2, js_error(vm, "SecurityError", "Clipboard requires secure context"));
    }
    if (!vm->host.clip_write_fn) {
        return js_promise_make(vm, 2, js_error(vm, "NotAllowedError", "Clipboard unavailable"));
    }
    if (argc < 1) return js_promise_make(vm, 1, js_undef());
    jdom_str_to_buf(vm, args[0], vm->scratch_b, sizeof(vm->scratch_b));
    usize len = web_strlen(vm->scratch_b);
    if (!vm->host.clip_write_fn(vm->host.ctx, vm->scratch_b, len)) {
        return js_promise_make(vm, 2, js_error(vm, "NotAllowedError", "Clipboard write denied"));
    }
    return js_promise_make(vm, 1, js_undef());
}

static JsVal nat_clip_read_text(JsVm *vm, JsVal tv, const JsVal *args, u32 argc) {
    (void)tv; (void)args; (void)argc;
    if (!jdom_is_secure_ctx(vm)) {
        return js_promise_make(vm, 2, js_error(vm, "SecurityError", "Clipboard requires secure context"));
    }
    if (!vm->host.clip_read_fn) {
        return js_promise_make(vm, 2, js_error(vm, "NotAllowedError", "Clipboard unavailable"));
    }
    i64 got = vm->host.clip_read_fn(vm->host.ctx, vm->scratch_b, sizeof(vm->scratch_b));
    if (got < 0) {
        return js_promise_make(vm, 2, js_error(vm, "NotAllowedError", "Clipboard read denied"));
    }
    return js_promise_make(vm, 1, js_str_make(vm, vm->scratch_b, (usize)got));
}

/* ==================== Global Web API Installer ==================== */

void js_dom_install(JsVm *vm) {
    vm->console_obj = js_obj_new(vm, JS_OBJ_CONSOLE);
    js_obj_set_c(vm, vm->console_obj, "log", js_native_reg(vm, nat_con_log));
    js_obj_set_c(vm, vm->console_obj, "info", js_native_reg(vm, nat_con_info));
    js_obj_set_c(vm, vm->console_obj, "warn", js_native_reg(vm, nat_con_warn));
    js_obj_set_c(vm, vm->console_obj, "error", js_native_reg(vm, nat_con_error));
    js_obj_set_c(vm, vm->console_obj, "debug", js_native_reg(vm, nat_con_log));
    js_obj_set_c(vm, vm->console_obj, "clear", js_native_reg(vm, nat_con_clear));
    js_obj_set_c(vm, vm->console_obj, "assert", js_native_reg(vm, nat_con_assert));
    js_env_def_c(vm, vm->global_env, "console", (JsVal){ JS_OBJ, 0, 0, 0, (u64)(u32)vm->console_obj });

    vm->location_obj = js_obj_new(vm, JS_OBJ_LOCATION);
    js_obj_set_c(vm, vm->location_obj, "assign", js_native_reg(vm, nat_loc_assign));
    js_obj_set_c(vm, vm->location_obj, "replace", js_native_reg(vm, nat_loc_assign));
    js_obj_set_c(vm, vm->location_obj, "reload", js_native_reg(vm, nat_loc_reload));
    js_env_def_c(vm, vm->global_env, "location", (JsVal){ JS_OBJ, 0, 0, 0, (u64)(u32)vm->location_obj });

    vm->navigator_obj = js_obj_new(vm, JS_OBJ_NAVIGATOR);
    js_obj_set_c(vm, vm->navigator_obj, "userAgent", js_str_c(vm, "OliveBrowser (OliveOS; x86_64)"));
    js_obj_set_c(vm, vm->navigator_obj, "platform", js_str_c(vm, "OliveOS"));
    js_obj_set_c(vm, vm->navigator_obj, "language", js_str_c(vm, "en-US"));
    js_obj_set_c(vm, vm->navigator_obj, "onLine", js_bool(true));
    js_obj_set_c(vm, vm->navigator_obj, "cookieEnabled", js_bool(true));
    {
        i32 clip_obj = js_obj_new(vm, JS_OBJ_PLAIN);
        if (clip_obj >= 0) {
            js_obj_set_c(vm, clip_obj, "writeText", js_native_reg(vm, nat_clip_write_text));
            js_obj_set_c(vm, clip_obj, "readText", js_native_reg(vm, nat_clip_read_text));
            js_obj_set_c(vm, vm->navigator_obj, "clipboard", (JsVal){ JS_OBJ, 0, 0, 0, (u64)(u32)clip_obj });
        }
    }
    js_env_def_c(vm, vm->global_env, "navigator", (JsVal){ JS_OBJ, 0, 0, 0, (u64)(u32)vm->navigator_obj });

    vm->history_obj = js_obj_new(vm, JS_OBJ_HISTORY);
    js_obj_set_c(vm, vm->history_obj, "length", js_int(1));
    js_obj_set_c(vm, vm->history_obj, "pushState", js_native_reg(vm, nat_dom_nop));
    js_obj_set_c(vm, vm->history_obj, "replaceState", js_native_reg(vm, nat_dom_nop));
    js_obj_set_c(vm, vm->history_obj, "back", js_native_reg(vm, nat_dom_nop));
    js_obj_set_c(vm, vm->history_obj, "forward", js_native_reg(vm, nat_dom_nop));
    js_env_def_c(vm, vm->global_env, "history", (JsVal){ JS_OBJ, 0, 0, 0, (u64)(u32)vm->history_obj });

    vm->perf_obj = js_obj_new(vm, JS_OBJ_PERF);
    js_obj_set_c(vm, vm->perf_obj, "now", js_native_reg(vm, nat_perf_now));
    js_env_def_c(vm, vm->global_env, "performance", (JsVal){ JS_OBJ, 0, 0, 0, (u64)(u32)vm->perf_obj });

    vm->local_storage_obj = js_obj_new(vm, JS_OBJ_STORAGE_LOCAL);
    js_obj_set_c(vm, vm->local_storage_obj, "getItem", js_native_reg(vm, nat_st_get));
    js_obj_set_c(vm, vm->local_storage_obj, "setItem", js_native_reg(vm, nat_st_set));
    js_obj_set_c(vm, vm->local_storage_obj, "removeItem", js_native_reg(vm, nat_st_rem));
    js_obj_set_c(vm, vm->local_storage_obj, "clear", js_native_reg(vm, nat_st_clear));
    js_obj_set_c(vm, vm->local_storage_obj, "key", js_native_reg(vm, nat_st_key));
    js_env_def_c(vm, vm->global_env, "localStorage", (JsVal){ JS_OBJ, 0, 0, 0, (u64)(u32)vm->local_storage_obj });

    vm->session_storage_obj = js_obj_new(vm, JS_OBJ_STORAGE_SESSION);
    js_obj_set_c(vm, vm->session_storage_obj, "getItem", js_native_reg(vm, nat_st_get));
    js_obj_set_c(vm, vm->session_storage_obj, "setItem", js_native_reg(vm, nat_st_set));
    js_obj_set_c(vm, vm->session_storage_obj, "removeItem", js_native_reg(vm, nat_st_rem));
    js_obj_set_c(vm, vm->session_storage_obj, "clear", js_native_reg(vm, nat_st_clear));
    js_obj_set_c(vm, vm->session_storage_obj, "key", js_native_reg(vm, nat_st_key));
    js_env_def_c(vm, vm->global_env, "sessionStorage", (JsVal){ JS_OBJ, 0, 0, 0, (u64)(u32)vm->session_storage_obj });

    js_env_def_c(vm, vm->global_env, "document", js_dom_val(-1));
    js_env_def_c(vm, vm->global_env, "window", js_dom_val(-2));
    js_env_def_c(vm, vm->global_env, "self", js_dom_val(-2));
    js_env_def_c(vm, vm->global_env, "globalThis", js_dom_val(-2));
    js_env_def_c(vm, vm->global_env, "setTimeout", js_native_reg(vm, nat_set_timeout));
    js_env_def_c(vm, vm->global_env, "clearTimeout", js_native_reg(vm, nat_clear_timer));
    js_env_def_c(vm, vm->global_env, "setInterval", js_native_reg(vm, nat_set_interval));
    js_env_def_c(vm, vm->global_env, "clearInterval", js_native_reg(vm, nat_clear_timer));
    js_env_def_c(vm, vm->global_env, "requestAnimationFrame", js_native_reg(vm, nat_raf));
    js_env_def_c(vm, vm->global_env, "cancelAnimationFrame", js_native_reg(vm, nat_clear_timer));
    js_env_def_c(vm, vm->global_env, "fetch", js_native_reg(vm, nat_fetch));
    js_env_def_c(vm, vm->global_env, "alert", js_native_reg(vm, nat_alert));
    js_env_def_c(vm, vm->global_env, "matchMedia", js_native_reg(vm, nat_match_media));
    js_env_def_c(vm, vm->global_env, "URL", js_native_reg(vm, nat_url_ctor));
    js_env_def_c(vm, vm->global_env, "URLSearchParams", js_native_reg(vm, nat_usp_ctor));
}

/* ==================== Page Script Runner, Events & Timers ==================== */

void js_vm_run_page_scripts(JsVm *vm,
                            bool (*ext_loader)(void *ctx, const char *src, char *out, usize cap, usize *out_len),
                            void *lctx) {
    if (!vm || !vm->eng) return;
    if (vm->sec && !vm->sec->js_enabled) return;

    u32 n = vm->eng->script_cnt;
    if (n > WEB_MAX_SCRIPTS) n = WEB_MAX_SCRIPTS;

    /* Pass 0: non-defer scripts, Pass 1: defer scripts */
    for (int pass = 0; pass < 2; pass++) {
        for (u32 i = 0; i < n; i++) {
            const WebScriptRef *sr = &vm->eng->scripts[i];
            if ((sr->is_defer != 0) != (pass == 1)) continue;
            if (sr->is_ext) {
                char abs_url[256];
                web_resolve_url(vm->eng->base_href, sr->src, abs_url, sizeof(abs_url));
                if (vm->sec) {
                    char upg[256];
                    if (web_sec_upgrade_url(vm->sec, abs_url, upg, sizeof(upg))) {
                        web_strcpy(abs_url, upg, sizeof(abs_url));
                    }
                    if (web_sec_is_tracker(vm->sec, abs_url)) {
                        vm->sec->blocked_trackers++;
                        web_sec_netlog_add(vm->sec, "GET", "script", abs_url, 0, 0, 0, 0, 0, 0,
                                           true, false, "tracker-shield", "", "");
                        continue;
                    }
                    if (!web_sec_check_mixed_content(vm->sec, abs_url, true)) {
                        web_sec_netlog_add(vm->sec, "GET", "script", abs_url, 0, 0, 0, 0, 0, 0,
                                           true, false, "mixed-content", "", "");
                        continue;
                    }
                    if (!web_csp_allow(vm->sec, WEB_CSP_SCRIPT, abs_url, false, false)) {
                        web_sec_netlog_add(vm->sec, "GET", "script", abs_url, 0, 0, 0, 0, 0, 0,
                                           true, false, "csp-script-src", "", "");
                        continue;
                    }
                }
                if (ext_loader) {
                    usize got = 0;
                    if (ext_loader(lctx, abs_url, vm->scratch_b, sizeof(vm->scratch_b) - 1U, &got) && got > 0) {
                        vm->scratch_b[got] = 0;
                        js_vm_eval(vm, vm->scratch_b, got, abs_url);
                    }
                }
            } else {
                if (vm->sec && !web_csp_allow(vm->sec, WEB_CSP_SCRIPT, vm->eng->base_href, true, false)) {
                    continue;
                }
                if (sr->off > 0 && sr->off + sr->len <= WEB_TEXT_POOL && sr->len > 0) {
                    js_vm_eval(vm, vm->eng->text_pool + sr->off, sr->len, "inline");
                }
            }
        }
    }
    js_vm_dispatch_event(vm, -1, "DOMContentLoaded", 0);
    js_vm_dispatch_event(vm, -2, "load", 0);
}

static bool dispatch_at_node(JsVm *vm, i32 cur_node, i32 ev_obj, const char *event_type) {
    /* Inline on* attribute handler (CSP-checked) */
    if (cur_node >= 0 && vm->eng && (u32)cur_node < vm->eng->node_cnt) {
        char aname[32]; usize ap = 0;
        jdom_append_c(aname, &ap, sizeof(aname), "on");
        jdom_append_c(aname, &ap, sizeof(aname), event_type);
        usize hlen = 0;
        const char *hcode = web_node_attr(vm->eng, cur_node, aname, &hlen);
        if (hcode && hlen > 0) {
            if (!vm->sec || web_csp_allow(vm->sec, WEB_CSP_SCRIPT, vm->eng->base_href, true, false)) {
                js_env_def_c(vm, vm->global_env, "event", (JsVal){ JS_OBJ, 0, 0, 0, (u64)(u32)ev_obj });
                js_vm_eval(vm, hcode, hlen, aname);
            }
        }
    }
    /* Registered addEventListener handlers */
    JsVal ev_val = { JS_OBJ, 0, 0, 0, (u64)(u32)ev_obj };
    JsVal tv = js_dom_val(cur_node);
    for (u32 i = 0; i < vm->listener_cnt; i++) {
        if (!vm->listeners[i].active) continue;
        if (vm->listeners[i].node_idx == cur_node && web_streq_ci(vm->listeners[i].type, event_type)) {
            vm->steps_used = 0;
            vm->throwing = false;
            js_call_fn(vm, vm->listeners[i].handler, tv, &ev_val, 1);
            if (vm->objs[ev_obj].flags_bits & 2U) return true; /* stopPropagation */
        }
    }
    return (vm->objs[ev_obj].flags_bits & 2U) != 0;
}

bool js_vm_dispatch_event(JsVm *vm, i32 target_node, const char *event_type, u32 key_code) {
    if (!vm || !event_type || !event_type[0]) return false;
    if (vm->sec && !vm->sec->js_enabled) return false;

    i32 ev_obj = js_obj_new(vm, JS_OBJ_EVENT);
    if (ev_obj < 0) return false;
    vm->objs[ev_obj].extra_node = target_node;
    vm->objs[ev_obj].flags_bits = 0;
    js_obj_set_c(vm, ev_obj, "type", js_str_c(vm, event_type));
    js_obj_set_c(vm, ev_obj, "target", js_dom_val(target_node));
    js_obj_set_c(vm, ev_obj, "currentTarget", js_dom_val(target_node));
    js_obj_set_c(vm, ev_obj, "defaultPrevented", js_bool(false));
    js_obj_set_c(vm, ev_obj, "preventDefault", js_native_reg(vm, nat_ev_prevent));
    js_obj_set_c(vm, ev_obj, "stopPropagation", js_native_reg(vm, nat_ev_stop));
    if (key_code != 0) {
        char ks[2] = { (char)(key_code >= 32 && key_code < 127 ? key_code : 0), 0 };
        if (key_code == '\n' || key_code == '\r') js_obj_set_c(vm, ev_obj, "key", js_str_c(vm, "Enter"));
        else if (key_code == '\b') js_obj_set_c(vm, ev_obj, "key", js_str_c(vm, "Backspace"));
        else if (ks[0]) js_obj_set_c(vm, ev_obj, "key", js_str_c(vm, ks));
        js_obj_set_c(vm, ev_obj, "keyCode", js_int((i64)key_code));
    }

    i32 prev_ev = vm->cur_event_obj;
    vm->cur_event_obj = ev_obj;
    bool stopped = false;

    if (target_node >= 0 && vm->eng) {
        i32 cur = target_node;
        u32 guard = 0;
        while (cur >= 0 && (u32)cur < vm->eng->node_cnt && guard++ < WEB_MAX_NODES) {
            js_obj_set_c(vm, ev_obj, "currentTarget", js_dom_val(cur));
            if (dispatch_at_node(vm, cur, ev_obj, event_type)) { stopped = true; break; }
            cur = vm->eng->nodes[cur].parent;
        }
        if (!stopped) {
            js_obj_set_c(vm, ev_obj, "currentTarget", js_dom_val(-1));
            stopped = dispatch_at_node(vm, -1, ev_obj, event_type);
        }
        if (!stopped) {
            js_obj_set_c(vm, ev_obj, "currentTarget", js_dom_val(-2));
            dispatch_at_node(vm, -2, ev_obj, event_type);
        }
    } else if (target_node == -1) {
        if (!dispatch_at_node(vm, -1, ev_obj, event_type)) {
            dispatch_at_node(vm, -2, ev_obj, event_type);
        }
    } else {
        dispatch_at_node(vm, -2, ev_obj, event_type);
    }

    vm->cur_event_obj = prev_ev;
    return (vm->objs[ev_obj].flags_bits & 1U) != 0;
}

u32 js_vm_tick_timers(JsVm *vm, u64 now_ms) {
    if (!vm || (vm->sec && !vm->sec->js_enabled)) return 0;
    u32 fired = 0;
    for (u32 i = 0; i < vm->timer_cnt && fired < 8U; i++) {
        JsTimer *t = &vm->timers[i];
        if (!t->active || now_ms < t->fire_ms) continue;
        JsVal cb = t->cb;
        if (t->is_interval) {
            t->fire_ms = now_ms + (u64)(t->interval_ms ? t->interval_ms : 16U);
        } else {
            t->active = 0;
        }
        vm->steps_used = 0;
        vm->throwing = false;
        JsVal ts = js_int((i64)now_ms);
        js_call_fn(vm, cb, js_dom_val(-2), &ts, 1);
        fired++;
    }
    return fired;
}

bool js_vm_has_timers(const JsVm *vm) {
    if (!vm) return false;
    for (u32 i = 0; i < vm->timer_cnt; i++) {
        if (vm->timers[i].active) return true;
    }
    return false;
}
