#include "pointer.h"
#include "sync/spinlock.h"
#include "sched/sched.h"
#include "time/timer.h"
#include "lib/string.h"

#define INPUT_QUEUE_CAP 256
#define MAX_SOURCES     8

typedef struct {
    bool used;
    char name[20];
    char detail[76];
} InputSource;

static Spinlock g_in_lock = SPINLOCK_INIT;
static OliveInputEvent g_q[INPUT_QUEUE_CAP];
static u32 g_head = 0;
static u32 g_tail = 0;
static u32 g_count = 0;

static i32 g_scr_w = 1280;
static i32 g_scr_h = 800;
static i32 g_cur_x = 640;
static i32 g_cur_y = 400;
static u32 g_cur_btns = 0;

static u64 g_key_events = 0;
static u64 g_move_events = 0;
static u64 g_btn_events = 0;
static u64 g_scroll_events = 0;

static InputSource g_sources[MAX_SOURCES];
static Thread *g_input_waiter = NULL;

void input_init(u32 screen_w, u32 screen_h) {
    u64 flags = spin_lock_irqsave(&g_in_lock);
    g_head = g_tail = g_count = 0;
    if (screen_w >= 320 && screen_h >= 200) {
        g_scr_w = (i32)screen_w;
        g_scr_h = (i32)screen_h;
    }
    g_cur_x = g_scr_w / 2;
    g_cur_y = g_scr_h / 2;
    g_cur_btns = 0;
    g_key_events = g_move_events = g_btn_events = g_scroll_events = 0;
    memset(g_sources, 0, sizeof(g_sources));
    spin_unlock_irqrestore(&g_in_lock, flags);
}

static void push_locked(const OliveInputEvent *ev) {
    /* Coalesce consecutive MOUSE_MOVE events to prevent lag spikes */
    if (ev->type == OLIVE_EVT_MOUSE_MOVE && g_count > 0) {
        u32 last_idx = (g_tail + INPUT_QUEUE_CAP - 1) % INPUT_QUEUE_CAP;
        if (g_q[last_idx].type == OLIVE_EVT_MOUSE_MOVE &&
            g_q[last_idx].buttons == ev->buttons) {
            g_q[last_idx].x = ev->x;
            g_q[last_idx].y = ev->y;
            g_q[last_idx].dx += ev->dx;
            g_q[last_idx].dy += ev->dy;
            return;
        }
    }
    /* Coalesce consecutive MOUSE_SCROLL events for smooth 2-finger swipes */
    if (ev->type == OLIVE_EVT_MOUSE_SCROLL && g_count > 0) {
        u32 last_idx = (g_tail + INPUT_QUEUE_CAP - 1) % INPUT_QUEUE_CAP;
        if (g_q[last_idx].type == OLIVE_EVT_MOUSE_SCROLL &&
            g_q[last_idx].buttons == ev->buttons) {
            i32 sum = g_q[last_idx].dy + ev->dy;
            if (sum > 127) sum = 127;
            if (sum < -127) sum = -127;
            g_q[last_idx].dy = sum;
            return;
        }
    }
    if (g_count >= INPUT_QUEUE_CAP) {
        /* Drop oldest event */
        g_head = (g_head + 1) % INPUT_QUEUE_CAP;
        g_count--;
    }
    g_q[g_tail] = *ev;
    g_tail = (g_tail + 1) % INPUT_QUEUE_CAP;
    g_count++;
    if (g_input_waiter) {
        Thread *w = g_input_waiter;
        g_input_waiter = NULL;
        sched_wake(w);
    }
}

void input_push_key(u32 code, u32 mods) {
    if (code == 0) return;
    u64 flags = spin_lock_irqsave(&g_in_lock);
    OliveInputEvent ev = {
        .type = OLIVE_EVT_KEY_DOWN,
        .code = code,
        .x = g_cur_x,
        .y = g_cur_y,
        .dx = 0,
        .dy = 0,
        .buttons = g_cur_btns,
        .mods = mods,
    };
    push_locked(&ev);
    g_key_events++;
    spin_unlock_irqrestore(&g_in_lock, flags);
}

static i32 apply_accel(i32 d) {
    i32 ad = d < 0 ? -d : d;
    if (ad > 16) return d * 2;
    if (ad > 8)  return (d * 3) / 2;
    return d;
}

static void emit_btn_transitions_locked(u32 old_btns, u32 new_btns) {
    u32 changed = old_btns ^ new_btns;
    for (u32 bit = 1; bit <= 4; bit <<= 1) {
        if (changed & bit) {
            OliveInputEvent bev = {
                .type = OLIVE_EVT_MOUSE_BTN,
                .code = bit,
                .x = g_cur_x,
                .y = g_cur_y,
                .dx = 0,
                .dy = 0,
                .buttons = new_btns,
                .mods = (new_btns & bit) ? 1U : 0U,
            };
            push_locked(&bev);
            g_btn_events++;
        }
    }
}

void input_push_rel(i32 dx, i32 dy, i32 wheel, u32 buttons) {
    u64 flags = spin_lock_irqsave(&g_in_lock);
    i32 adx = apply_accel(dx);
    i32 ady = apply_accel(dy);
    i32 nx = g_cur_x + adx;
    i32 ny = g_cur_y + ady;
    if (nx < 0) nx = 0;
    if (nx >= g_scr_w) nx = g_scr_w - 1;
    if (ny < 0) ny = 0;
    if (ny >= g_scr_h) ny = g_scr_h - 1;

    bool moved = (nx != g_cur_x || ny != g_cur_y || dx != 0 || dy != 0);
    g_cur_x = nx;
    g_cur_y = ny;

    if (moved) {
        OliveInputEvent mev = {
            .type = OLIVE_EVT_MOUSE_MOVE,
            .code = 0,
            .x = g_cur_x,
            .y = g_cur_y,
            .dx = adx,
            .dy = ady,
            .buttons = buttons,
            .mods = 0,
        };
        push_locked(&mev);
        g_move_events++;
    }

    if (buttons != g_cur_btns) {
        u32 prev = g_cur_btns;
        g_cur_btns = buttons;
        emit_btn_transitions_locked(prev, buttons);
    }

    if (wheel != 0) {
        OliveInputEvent sev = {
            .type = OLIVE_EVT_MOUSE_SCROLL,
            .code = 0,
            .x = g_cur_x,
            .y = g_cur_y,
            .dx = 0,
            .dy = wheel,
            .buttons = g_cur_btns,
            .mods = 0,
        };
        push_locked(&sev);
        g_scroll_events++;
    }

    spin_unlock_irqrestore(&g_in_lock, flags);
}

void input_push_abs(i32 x, i32 y, u32 buttons) {
    u64 flags = spin_lock_irqsave(&g_in_lock);
    if (x < 0) x = 0;
    if (x >= g_scr_w) x = g_scr_w - 1;
    if (y < 0) y = 0;
    if (y >= g_scr_h) y = g_scr_h - 1;

    i32 dx = x - g_cur_x;
    i32 dy = y - g_cur_y;
    bool moved = (dx != 0 || dy != 0);
    g_cur_x = x;
    g_cur_y = y;

    if (moved) {
        OliveInputEvent mev = {
            .type = OLIVE_EVT_MOUSE_MOVE,
            .code = 0,
            .x = g_cur_x,
            .y = g_cur_y,
            .dx = dx,
            .dy = dy,
            .buttons = buttons,
            .mods = 0,
        };
        push_locked(&mev);
        g_move_events++;
    }
    if (buttons != g_cur_btns) {
        u32 prev = g_cur_btns;
        g_cur_btns = buttons;
        emit_btn_transitions_locked(prev, buttons);
    }
    spin_unlock_irqrestore(&g_in_lock, flags);
}

static u32 pop_batch(OliveInputEvent *out, u32 max_events) {
    u64 flags = spin_lock_irqsave(&g_in_lock);
    u32 n = 0;
    while (n < max_events && g_count > 0) {
        out[n++] = g_q[g_head];
        g_head = (g_head + 1) % INPUT_QUEUE_CAP;
        g_count--;
    }
    spin_unlock_irqrestore(&g_in_lock, flags);
    return n;
}

u32 input_poll(OliveInputEvent *out, u32 max_events, u64 timeout_ms) {
    if (!out || max_events == 0) return 0;
    u32 n = pop_batch(out, max_events);
    if (n > 0 || timeout_ms == 0) return n;
    if (timeout_ms > 200) timeout_ms = 200;

    u64 deadline = timer_now_ns() + timeout_ms * 1000000ULL;
    Thread *cur = sched_current();
    for (;;) {
        if (cur && (cur->kill_pending || (cur->proc && cur->proc->killed))) {
            u64 flags = spin_lock_irqsave(&g_in_lock);
            if (g_input_waiter == cur) g_input_waiter = NULL;
            spin_unlock_irqrestore(&g_in_lock, flags);
            break;
        }
        u64 flags = spin_lock_irqsave(&g_in_lock);
        if (g_count > 0) {
            spin_unlock_irqrestore(&g_in_lock, flags);
            return pop_batch(out, max_events);
        }
        g_input_waiter = cur;
        spin_unlock_irqrestore(&g_in_lock, flags);

        u64 now = timer_now_ns();
        if (now >= deadline) {
            flags = spin_lock_irqsave(&g_in_lock);
            if (g_input_waiter == cur) g_input_waiter = NULL;
            spin_unlock_irqrestore(&g_in_lock, flags);
            break;
        }
        u64 rem_ms = (deadline - now + 999999ULL) / 1000000ULL;
        if (rem_ms > 20) rem_ms = 20;
        if (rem_ms == 0) rem_ms = 1;
        sched_sleep_ms(rem_ms);
        n = pop_batch(out, max_events);
        if (n > 0) return n;
    }
    return 0;
}

void input_set_source_status(const char *name, const char *detail) {
    if (!name || !detail) return;
    u64 flags = spin_lock_irqsave(&g_in_lock);
    int slot = -1;
    for (int i = 0; i < MAX_SOURCES; i++) {
        if (g_sources[i].used && strcmp(g_sources[i].name, name) == 0) {
            slot = i;
            break;
        }
        if (!g_sources[i].used && slot < 0) slot = i;
    }
    if (slot >= 0) {
        g_sources[slot].used = true;
        strncpy(g_sources[slot].name, name, sizeof(g_sources[slot].name) - 1);
        g_sources[slot].name[sizeof(g_sources[slot].name) - 1] = 0;
        strncpy(g_sources[slot].detail, detail, sizeof(g_sources[slot].detail) - 1);
        g_sources[slot].detail[sizeof(g_sources[slot].detail) - 1] = 0;
    }
    spin_unlock_irqrestore(&g_in_lock, flags);
}

static usize append_str(char *buf, usize pos, usize max_len, const char *s) {
    while (*s && pos + 1 < max_len) buf[pos++] = *s++;
    return pos;
}

static usize append_u64(char *buf, usize pos, usize max_len, u64 v) {
    char tmp[24];
    int n = 0;
    if (v == 0) tmp[n++] = '0';
    else {
        while (v > 0) {
            tmp[n++] = (char)('0' + (v % 10));
            v /= 10;
        }
    }
    while (n > 0 && pos + 1 < max_len) buf[pos++] = tmp[--n];
    return pos;
}

u32 input_status_text(char *buf, usize max_len) {
    if (!buf || max_len < 2) return 0;
    u64 flags = spin_lock_irqsave(&g_in_lock);
    usize p = 0;
    p = append_str(buf, p, max_len, "Pointer: ");
    p = append_u64(buf, p, max_len, (u64)g_cur_x);
    p = append_str(buf, p, max_len, ",");
    p = append_u64(buf, p, max_len, (u64)g_cur_y);
    p = append_str(buf, p, max_len, "  Screen: ");
    p = append_u64(buf, p, max_len, (u64)g_scr_w);
    p = append_str(buf, p, max_len, "x");
    p = append_u64(buf, p, max_len, (u64)g_scr_h);
    p = append_str(buf, p, max_len, "  Buttons: ");
    p = append_u64(buf, p, max_len, (u64)g_cur_btns);
    p = append_str(buf, p, max_len, "\nEvents: keys=");
    p = append_u64(buf, p, max_len, g_key_events);
    p = append_str(buf, p, max_len, " move=");
    p = append_u64(buf, p, max_len, g_move_events);
    p = append_str(buf, p, max_len, " btn=");
    p = append_u64(buf, p, max_len, g_btn_events);
    p = append_str(buf, p, max_len, " scroll=");
    p = append_u64(buf, p, max_len, g_scroll_events);
    p = append_str(buf, p, max_len, "\n");
    for (int i = 0; i < MAX_SOURCES; i++) {
        if (!g_sources[i].used) continue;
        p = append_str(buf, p, max_len, "  [");
        p = append_str(buf, p, max_len, g_sources[i].name);
        p = append_str(buf, p, max_len, "] ");
        p = append_str(buf, p, max_len, g_sources[i].detail);
        p = append_str(buf, p, max_len, "\n");
    }
    buf[p] = 0;
    spin_unlock_irqrestore(&g_in_lock, flags);
    return (u32)p;
}

void input_cursor_pos(i32 *x, i32 *y, u32 *buttons) {
    u64 flags = spin_lock_irqsave(&g_in_lock);
    if (x) *x = g_cur_x;
    if (y) *y = g_cur_y;
    if (buttons) *buttons = g_cur_btns;
    spin_unlock_irqrestore(&g_in_lock, flags);
}

void input_screen_size(u32 *w, u32 *h) {
    if (w) *w = (u32)g_scr_w;
    if (h) *h = (u32)g_scr_h;
}

void input_event_counts(u64 *moves, u64 *scrolls, u64 *btns) {
    u64 flags = spin_lock_irqsave(&g_in_lock);
    if (moves) *moves = g_move_events;
    if (scrolls) *scrolls = g_scroll_events;
    if (btns) *btns = g_btn_events;
    spin_unlock_irqrestore(&g_in_lock, flags);
}

u64 input_wake_event_count(void) {
    u64 flags = spin_lock_irqsave(&g_in_lock);
    u64 v = g_key_events + g_btn_events;
    spin_unlock_irqrestore(&g_in_lock, flags);
    return v;
}
