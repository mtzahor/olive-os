#include "app_sdk.h"

static int g_hov = -1;

static void lab_init(void) {
    app_set_tick(0);
}

static ARect fault_btn_rect(i32 w, int i) {
    i32 bw = (w - 40 - 12) / 2;
    i32 col = i % 2, row = i / 2;
    return (ARect){ 20 + col * (bw + 12), 186 + row * 68, bw, 56 };
}

static void lab_draw(i32 w, i32 h) {
    /* Status card */
    aui_card(20, 18, w - 40, 130);
    agfx_draw_text(&g_font_ui15b, 36, 32, "Hardware Fault Isolation Sandbox", g_th->text_primary);
    agfx_draw_text(&g_font_ui12, 36, 56,
                   "Each Olive OS app runs in its own Ring 3 CR3 address space & CapTable.",
                   g_th->text_secondary);

    char info[96];
    usize p = 0;
    a_append(info, &p, sizeof(info), "PID: ");
    p += a_fmt_u64(info + p, sizeof(info) - p, g_shm->app_pid);
    a_append(info, &p, sizeof(info), "    TID: ");
    p += a_fmt_u64(info + p, sizeof(info) - p, (u64)sys_thread_id());
    a_append(info, &p, sizeof(info), "    FS: denied    NET: denied");
    agfx_fill_rrect(36, 86, w - 72, 44, 8, g_th->term_bg);
    agfx_stroke_rrect(36, 86, w - 72, 44, 8, g_th->border_subtle);
    agfx_draw_text(&g_font_mono13, 48, 100, info, g_th->ok);

    agfx_draw_text(&g_font_ui12, 20, 162, "TRIGGER REAL CPU EXCEPTION INSIDE THIS PROCESS:", g_th->text_muted);

    static const char *titles[4] = {
        "Page Fault (#PF)", "Divide by Zero (#DE)", "Invalid Opcode (#UD)", "Kernel Probe (#PF)"
    };
    static const char *subs[4] = {
        "Dereference NULL (0x0)", "Integer divide 42 / 0", "Execute ud2 instruction", "Read 0xFFFFFFFF80000000"
    };
    for (int i = 0; i < 4; i++) {
        ARect br = fault_btn_rect(w, i);
        bool hov = (g_hov == i);
        agfx_fill_rrect(br.x, br.y, br.w, br.h, 12, hov ? ARGB(64, 240, 98, 92) : g_th->card_bg_alt);
        agfx_stroke_rrect(br.x, br.y, br.w, br.h, 12, hov ? g_th->danger : g_th->border_subtle);
        agfx_draw_text(&g_font_ui14, br.x + 14, br.y + 10, titles[i], g_th->warn);
        agfx_draw_text(&g_font_ui12, br.x + 14, br.y + 30, subs[i], g_th->text_muted);
    }

    agfx_draw_text_center(&g_font_ui12, (ARect){ 20, h - 42, w - 40, 24 },
                          "Only this process will terminate. Click 'Restart App' on the Crash Shield to recover.",
                          g_th->text_secondary);
}

static void trigger_fault(int kind) {
    if (kind == 0) {
        volatile u64 *p = (volatile u64 *)0;
        *p = 0xDEADBEEFULL;
    } else if (kind == 1) {
        volatile u64 a = 42, b = 0;
        volatile u64 c = a / b;
        (void)c;
    } else if (kind == 2) {
        __asm__ volatile("ud2");
    } else if (kind == 3) {
        volatile u64 *kp = (volatile u64 *)0xFFFFFFFF80000000ULL;
        volatile u64 v = *kp;
        (void)v;
    }
}

static void lab_mouse(i32 x, i32 y, i32 dx, i32 dy, u32 buttons, u32 evt_type, u32 btn_code, bool pressed) {
    (void)dx; (void)dy; (void)buttons; (void)btn_code;
    g_hov = -1;
    for (int i = 0; i < 4; i++) {
        if (apt_in(x, y, fault_btn_rect(g_w, i))) {
            g_hov = i;
            if (evt_type == OLIVE_EVT_MOUSE_BTN && pressed) trigger_fault(i);
            return;
        }
    }
}

static const AppCallbacks g_cb = {
    .init = lab_init,
    .draw = lab_draw,
    .on_mouse = lab_mouse,
};
const AppCallbacks *app_crashlab_cb(void) { return &g_cb; }
