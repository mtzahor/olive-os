#include "app_sdk.h"

static int g_tab = 0; /* 0=Clock, 1=Stopwatch, 2=Timer */
static int g_hov = -1;

/* Stopwatch */
static bool g_sw_run = false;
static u64  g_sw_start_ns = 0;
static u64  g_sw_accum_ns = 0;
static u64  g_laps[8];
static int  g_lap_cnt = 0;

/* Timer */
static bool g_tm_run = false;
static u64  g_tm_end_ns = 0;
static u64  g_tm_rem_ms = 300000; /* 5:00 default */

static void clock_init(void) {
    g_tab = 0;
    app_set_tick(1000);
}

static void fmt_mmss_ms(char *buf, usize cap, u64 ms, bool show_ds) {
    u64 tot_s = ms / 1000ULL;
    u64 hrs = tot_s / 3600ULL;
    u64 min = (tot_s / 60ULL) % 60ULL;
    u64 sec = tot_s % 60ULL;
    u64 ds = (ms / 100ULL) % 10ULL;
    usize p = 0;
    if (hrs > 0) {
        if (hrs < 10) a_append(buf, &p, cap, "0");
        p += a_fmt_u64(buf + p, cap - p, hrs);
        a_append(buf, &p, cap, ":");
    }
    if (min < 10) a_append(buf, &p, cap, "0");
    p += a_fmt_u64(buf + p, cap - p, min);
    a_append(buf, &p, cap, ":");
    if (sec < 10) a_append(buf, &p, cap, "0");
    p += a_fmt_u64(buf + p, cap - p, sec);
    if (show_ds) {
        a_append(buf, &p, cap, ".");
        p += a_fmt_u64(buf + p, cap - p, ds);
    }
}

static u64 sw_elapsed_ms(u64 now_ns) {
    u64 tot = g_sw_accum_ns;
    if (g_sw_run && now_ns > g_sw_start_ns) tot += (now_ns - g_sw_start_ns);
    return tot / 1000000ULL;
}

static u64 tm_remaining_ms(u64 now_ns) {
    if (!g_tm_run) return g_tm_rem_ms;
    if (now_ns >= g_tm_end_ns) return 0;
    return (g_tm_end_ns - now_ns) / 1000000ULL;
}

static void clock_tick(u64 now_ns) {
    if (g_tm_run && now_ns >= g_tm_end_ns) {
        g_tm_run = false;
        g_tm_rem_ms = 0;
        app_toast("Timer finished!");
    }
    app_request_redraw();
}

static ARect tab_rect(i32 w, int i) {
    i32 tw = (w - 40 - 12) / 3;
    return (ARect){ 20 + i * (tw + 6), 14, tw, 30 };
}

static void clock_draw(i32 w, i32 h) {
    u64 now = sys_get_time_ns();
    u64 up_s = (now > g_shm->boot_ns) ? (now - g_shm->boot_ns) / 1000000000ULL : 0;

    static const char *tabs[3] = { "Clock", "Stopwatch", "Timer" };
    for (int i = 0; i < 3; i++) {
        ARect tr = tab_rect(w, i);
        bool act = (g_tab == i);
        agfx_fill_rrect(tr.x, tr.y, tr.w, tr.h, 8, act ? g_th->accent : (g_hov == i ? g_th->surface_hover : g_th->pill_bg));
        if (!act) agfx_stroke_rrect(tr.x, tr.y, tr.w, tr.h, 8, g_th->border_subtle);
        agfx_draw_text_center(&g_font_ui12, tr, tabs[i], act ? g_th->accent_text : g_th->text_secondary);
    }

    if (g_tab == 0) {
        /* Crisp anti-aliased analog clock face */
        i32 cx = w / 2;
        i32 cy = 64 + (h - 148) / 2;
        i32 rad = (h - 170) / 2;
        if (rad > 112) rad = 112;
        if (rad < 62) rad = 62;

        agfx_fill_circle(cx, cy, rad + 6, g_th->card_bg);
        agfx_stroke_circle(cx, cy, rad + 6, g_th->border_light);
        agfx_stroke_circle(cx, cy, rad, g_th->border_subtle);

        for (int i = 0; i < 12; i++) {
            float ang = (float)i * (6.2831853f / 12.0f) - 1.5707963f;
            float r0 = (i % 3 == 0) ? (float)(rad - 16) : (float)(rad - 10);
            float r1 = (float)(rad - 4);
            agfx_draw_line(cx + (i32)(a_cosf(ang) * r0), cy + (i32)(a_sinf(ang) * r0),
                           cx + (i32)(a_cosf(ang) * r1), cy + (i32)(a_sinf(ang) * r1),
                           (i % 3 == 0) ? g_th->text_primary : g_th->text_muted, (i % 3 == 0) ? 3 : 2);
        }

        u64 secs = up_s % 60ULL;
        u64 mins = (up_s / 60ULL) % 60ULL;
        u64 hrs = (up_s / 3600ULL) % 12ULL;
        float a_h = ((float)hrs + (float)mins / 60.0f) * (6.2831853f / 12.0f) - 1.5707963f;
        float a_m = ((float)mins + (float)secs / 60.0f) * (6.2831853f / 60.0f) - 1.5707963f;
        float a_s = (float)secs * (6.2831853f / 60.0f) - 1.5707963f;

        agfx_draw_line(cx, cy, cx + (i32)(a_cosf(a_h) * (rad * 0.50f)), cy + (i32)(a_sinf(a_h) * (rad * 0.50f)), g_th->text_primary, 4);
        agfx_draw_line(cx, cy, cx + (i32)(a_cosf(a_m) * (rad * 0.72f)), cy + (i32)(a_sinf(a_m) * (rad * 0.72f)), g_th->text_secondary, 3);
        agfx_draw_line(cx, cy, cx + (i32)(a_cosf(a_s) * (rad * 0.80f)), cy + (i32)(a_sinf(a_s) * (rad * 0.80f)), g_th->accent, 2);
        agfx_fill_circle(cx, cy, 5, g_th->accent);

        char dig[32];
        fmt_mmss_ms(dig, sizeof(dig), up_s * 1000ULL, false);
        agfx_draw_text_center(&g_font_ui28, (ARect){ 0, h - 76, w, 34 }, dig, g_th->text_primary);
        agfx_draw_text_center(&g_font_ui12, (ARect){ 0, h - 42, w, 20 }, "Session Uptime (no RTC sync)", g_th->text_muted);
        return;
    }

    if (g_tab == 1) {
        u64 ms = sw_elapsed_ms(now);
        char s[32];
        fmt_mmss_ms(s, sizeof(s), ms, true);
        aui_card(20, 62, w - 40, 86);
        agfx_draw_text_center(&g_font_ui28, (ARect){ 20, 68, w - 40, 74 }, s, g_th->text_primary);

        i32 bw = (w - 40 - 16) / 3;
        aui_button((ARect){ 20, 162, bw, 36 }, g_sw_run ? "Pause" : "Start", true, g_hov == 10);
        aui_button((ARect){ 20 + bw + 8, 162, bw, 36 }, "Lap", false, g_hov == 11);
        aui_button((ARect){ 20 + 2 * (bw + 8), 162, bw, 36 }, "Reset", false, g_hov == 12);

        aui_card(20, 212, w - 40, h - 230);
        if (g_lap_cnt == 0) {
            agfx_draw_text_center(&g_font_ui12, (ARect){ 20, 212, w - 40, h - 230 }, "No laps recorded", g_th->text_muted);
        } else {
            for (int i = 0; i < g_lap_cnt; i++) {
                i32 ly = 224 + i * 24;
                if (ly + 20 > h - 22) break;
                char lbl[48];
                usize p = 0;
                a_append(lbl, &p, sizeof(lbl), "Lap ");
                p += a_fmt_u64(lbl + p, sizeof(lbl) - p, (u64)(g_lap_cnt - i));
                agfx_draw_text(&g_font_ui12, 34, ly, lbl, g_th->text_secondary);
                char ls[24];
                fmt_mmss_ms(ls, sizeof(ls), g_laps[i], true);
                i32 lw = agfx_text_w(&g_font_mono13, ls);
                agfx_draw_text(&g_font_mono13, w - 34 - lw, ly, ls, g_th->accent);
            }
        }
        return;
    }

    /* Countdown Timer */
    u64 rem = tm_remaining_ms(now);
    char s[32];
    fmt_mmss_ms(s, sizeof(s), rem, false);
    aui_card(20, 66, w - 40, 118);
    agfx_draw_text_center(&g_font_ui28, (ARect){ 20, 78, w - 40, 92 }, s, rem == 0 ? g_th->danger : g_th->text_primary);

    /* Presets */
    static const char *plbls[4] = { "1 min", "3 min", "5 min", "10 min" };
    i32 pw = (w - 40 - 18) / 4;
    for (int i = 0; i < 4; i++) {
        aui_button((ARect){ 20 + i * (pw + 6), 202, pw, 32 }, plbls[i], false, g_hov == 20 + i);
    }

    i32 bw = (w - 40 - 10) / 2;
    aui_button((ARect){ 20, 250, bw, 38 }, g_tm_run ? "Pause" : "Start Timer", true, g_hov == 30);
    aui_button((ARect){ 20 + bw + 10, 250, bw, 38 }, "Reset", false, g_hov == 31);
}

static void clock_mouse(i32 x, i32 y, i32 dx, i32 dy, u32 buttons, u32 evt_type, u32 btn_code, bool pressed) {
    (void)dx; (void)dy; (void)buttons; (void)btn_code;
    g_hov = -1;
    for (int i = 0; i < 3; i++) {
        if (apt_in(x, y, tab_rect(g_w, i))) {
            g_hov = i;
            if (evt_type == OLIVE_EVT_MOUSE_BTN && pressed) {
                g_tab = i;
                app_set_tick(i == 1 ? 200 : 1000);
            }
            return;
        }
    }
    u64 now = sys_get_time_ns();
    if (g_tab == 1) {
        i32 bw = (g_w - 40 - 16) / 3;
        ARect b0 = { 20, 162, bw, 36 }, b1 = { 20 + bw + 8, 162, bw, 36 }, b2 = { 20 + 2 * (bw + 8), 162, bw, 36 };
        if (apt_in(x, y, b0)) {
            g_hov = 10;
            if (evt_type == OLIVE_EVT_MOUSE_BTN && pressed) {
                if (g_sw_run) { g_sw_accum_ns += now - g_sw_start_ns; g_sw_run = false; }
                else { g_sw_start_ns = now; g_sw_run = true; }
            }
        } else if (apt_in(x, y, b1)) {
            g_hov = 11;
            if (evt_type == OLIVE_EVT_MOUSE_BTN && pressed && g_sw_run) {
                u64 el = sw_elapsed_ms(now);
                for (int i = 7; i > 0; i--) g_laps[i] = g_laps[i - 1];
                g_laps[0] = el;
                if (g_lap_cnt < 8) g_lap_cnt++;
            }
        } else if (apt_in(x, y, b2)) {
            g_hov = 12;
            if (evt_type == OLIVE_EVT_MOUSE_BTN && pressed) {
                g_sw_run = false; g_sw_accum_ns = 0; g_lap_cnt = 0;
            }
        }
    } else if (g_tab == 2) {
        static const u64 pms[4] = { 60000, 180000, 300000, 600000 };
        i32 pw = (g_w - 40 - 18) / 4;
        for (int i = 0; i < 4; i++) {
            if (apt_in(x, y, (ARect){ 20 + i * (pw + 6), 202, pw, 32 })) {
                g_hov = 20 + i;
                if (evt_type == OLIVE_EVT_MOUSE_BTN && pressed) {
                    g_tm_run = false;
                    g_tm_rem_ms = pms[i];
                }
            }
        }
        i32 bw = (g_w - 40 - 10) / 2;
        if (apt_in(x, y, (ARect){ 20, 250, bw, 38 })) {
            g_hov = 30;
            if (evt_type == OLIVE_EVT_MOUSE_BTN && pressed) {
                if (g_tm_run) { g_tm_rem_ms = tm_remaining_ms(now); g_tm_run = false; }
                else if (g_tm_rem_ms > 0) { g_tm_end_ns = now + g_tm_rem_ms * 1000000ULL; g_tm_run = true; }
            }
        } else if (apt_in(x, y, (ARect){ 20 + bw + 10, 250, bw, 38 })) {
            g_hov = 31;
            if (evt_type == OLIVE_EVT_MOUSE_BTN && pressed) { g_tm_run = false; g_tm_rem_ms = 300000; }
        }
    }
}

static const AppCallbacks g_cb = {
    .init = clock_init,
    .draw = clock_draw,
    .on_mouse = clock_mouse,
    .on_tick = clock_tick,
};
const AppCallbacks *app_clock_cb(void) { return &g_cb; }
