#include "app_sdk.h"

static int  g_tab = 0; /* 0=Clock, 1=Time Zones, 2=Stopwatch, 3=Timer */
static int  g_hov = -1;
static bool g_use_24h = true;

/* Time Zones tab state */
static char g_tz_filter[24];
static usize g_tz_flen = 0;
static int  g_tz_scroll = 0;
static int  g_tz_matches[40];
static int  g_tz_mcnt = 0;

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

static void tz_rebuild_matches(void) {
    const OliveTzEntry *tbl = olive_tz_table();
    usize cnt = olive_tz_count();
    g_tz_mcnt = 0;
    for (usize i = 0; i < cnt && g_tz_mcnt < 40; i++) {
        if (g_tz_flen == 0 ||
            olive_tz_contains_ci(tbl[i].name, g_tz_filter) ||
            olive_tz_contains_ci(tbl[i].region, g_tz_filter) ||
            olive_tz_contains_ci(tbl[i].std_abbr, g_tz_filter) ||
            olive_tz_contains_ci(tbl[i].dst_abbr, g_tz_filter)) {
            g_tz_matches[g_tz_mcnt++] = (int)i;
        }
    }
}

static void clock_init(void) {
    g_tab = 0;
    g_tz_flen = 0;
    g_tz_filter[0] = 0;
    g_tz_scroll = 0;
    tz_rebuild_matches();
    app_set_tick(1000);
}

static void clock_open_file(const char *name, const char *content, u32 len) {
    (void)content; (void)len;
    if (name && olive_tz_streq_ci(name, "tz")) {
        g_tab = 1;
        tz_rebuild_matches();
        app_set_tick(1000);
        app_request_redraw();
    }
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
    i32 tw = (w - 32 - 18) / 4;
    return (ARect){ 16 + i * (tw + 6), 14, tw, 30 };
}

static ARect fmt_toggle_rect(i32 w, i32 h) {
    return (ARect){ w - 72, h - 98, 52, 24 };
}

static void clock_draw(i32 w, i32 h) {
    u64 now = sys_get_time_ns();
    u64 up_s = (now > g_shm->boot_ns) ? (now - g_shm->boot_ns) / 1000000000ULL : 0;

    static const char *tabs[4] = { "Clock", "Time Zones", "Stopwatch", "Timer" };
    for (int i = 0; i < 4; i++) {
        ARect tr = tab_rect(w, i);
        bool act = (g_tab == i);
        agfx_fill_rrect(tr.x, tr.y, tr.w, tr.h, 8,
                        act ? g_th->accent : (g_hov == i ? g_th->surface_hover : g_th->pill_bg));
        if (!act) agfx_stroke_rrect(tr.x, tr.y, tr.w, tr.h, 8, g_th->border_subtle);
        agfx_draw_text_center(&g_font_ui12, tr, tabs[i], act ? g_th->accent_text : g_th->text_secondary);
    }

    OliveTimeInfo ti;
    a_memset(&ti, 0, sizeof(ti));
    bool valid = (sys_get_time_info(&ti) == OLIVE_OK && ti.wall_valid);

    if (g_tab == 0) {
        OliveDateTime dt;
        olive_tz_zero(&dt, sizeof(dt));
        if (valid) olive_unix_to_datetime(ti.unix_sec, &ti, &dt);

        /* Crisp anti-aliased analog clock face */
        i32 cx = w / 2;
        i32 cy = 58 + (h - 166) / 2;
        i32 rad = (h - 188) / 2;
        if (rad > 106) rad = 106;
        if (rad < 58) rad = 58;

        agfx_fill_circle(cx, cy, rad + 6, g_th->card_bg);
        agfx_stroke_circle(cx, cy, rad + 6, g_th->border_light);
        agfx_stroke_circle(cx, cy, rad, g_th->border_subtle);

        for (int i = 0; i < 12; i++) {
            float ang = (float)i * (6.2831853f / 12.0f) - 1.5707963f;
            float r0 = (i % 3 == 0) ? (float)(rad - 15) : (float)(rad - 9);
            float r1 = (float)(rad - 4);
            agfx_draw_line(cx + (i32)(a_cosf(ang) * r0), cy + (i32)(a_sinf(ang) * r0),
                           cx + (i32)(a_cosf(ang) * r1), cy + (i32)(a_sinf(ang) * r1),
                           (i % 3 == 0) ? g_th->text_primary : g_th->text_muted, (i % 3 == 0) ? 3 : 2);
        }

        u64 secs = valid ? (u64)dt.second : (up_s % 60ULL);
        u64 mins = valid ? (u64)dt.minute : ((up_s / 60ULL) % 60ULL);
        u64 hrs  = valid ? (u64)(dt.hour % 12U) : ((up_s / 3600ULL) % 12ULL);
        float a_h = ((float)hrs + (float)mins / 60.0f) * (6.2831853f / 12.0f) - 1.5707963f;
        float a_m = ((float)mins + (float)secs / 60.0f) * (6.2831853f / 60.0f) - 1.5707963f;
        float a_s = (float)secs * (6.2831853f / 60.0f) - 1.5707963f;

        agfx_draw_line(cx, cy, cx + (i32)(a_cosf(a_h) * (rad * 0.50f)), cy + (i32)(a_sinf(a_h) * (rad * 0.50f)), g_th->text_primary, 4);
        agfx_draw_line(cx, cy, cx + (i32)(a_cosf(a_m) * (rad * 0.72f)), cy + (i32)(a_sinf(a_m) * (rad * 0.72f)), g_th->text_secondary, 3);
        agfx_draw_line(cx, cy, cx + (i32)(a_cosf(a_s) * (rad * 0.80f)), cy + (i32)(a_sinf(a_s) * (rad * 0.80f)), g_th->accent, 2);
        agfx_fill_circle(cx, cy, 5, g_th->accent);

        char dig[32];
        if (valid) {
            olive_format_datetime(&dt, ti.unix_sec, g_use_24h ? "%H:%M:%S" : "%I:%M:%S %p", dig, sizeof(dig));
        } else {
            fmt_mmss_ms(dig, sizeof(dig), up_s * 1000ULL, false);
        }
        agfx_draw_text_center(&g_font_ui28, (ARect){ 0, h - 104, w, 34 }, dig, g_th->text_primary);

        ARect fr = fmt_toggle_rect(w, h);
        agfx_fill_rrect(fr.x, fr.y, fr.w, fr.h, 6, g_hov == 40 ? g_th->surface_hover : g_th->pill_bg);
        agfx_stroke_rrect(fr.x, fr.y, fr.w, fr.h, 6, g_th->border_subtle);
        agfx_draw_text_center(&g_font_ui12, fr, g_use_24h ? "24h" : "12h", g_th->accent);

        if (valid) {
            char date_line[64];
            olive_format_datetime(&dt, ti.unix_sec, "%A, %B %e, %Y", date_line, sizeof(date_line));
            agfx_draw_text_center(&g_font_ui14, (ARect){ 0, h - 68, w, 20 }, date_line, g_th->text_secondary);

            char obuf[8], zline[80];
            olive_format_offset(dt.tz_offset_min, true, obuf, sizeof(obuf));
            OliveTimeInfo utc_ti;
            olive_tz_zero(&utc_ti, sizeof(utc_ti));
            olive_tz_resolve("UTC", &utc_ti);
            OliveDateTime udt;
            olive_unix_to_datetime(ti.unix_sec, &utc_ti, &udt);
            char ustr[16];
            olive_format_datetime(&udt, ti.unix_sec, "%H:%M UTC", ustr, sizeof(ustr));
            usize zp = 0;
            a_append(zline, &zp, sizeof(zline), ti.tz_name);
            a_append(zline, &zp, sizeof(zline), "  |  ");
            a_append(zline, &zp, sizeof(zline), dt.tz_abbr);
            a_append(zline, &zp, sizeof(zline), " (UTC");
            a_append(zline, &zp, sizeof(zline), obuf);
            if (dt.is_dst) a_append(zline, &zp, sizeof(zline), ", DST");
            a_append(zline, &zp, sizeof(zline), ")  |  ");
            a_append(zline, &zp, sizeof(zline), ustr);
            agfx_draw_text_center(&g_font_ui12, (ARect){ 10, h - 42, w - 20, 20 }, zline, g_th->text_muted);
        } else {
            agfx_draw_text_center(&g_font_ui12, (ARect){ 0, h - 48, w, 20 }, "Session Uptime (no RTC sync)", g_th->text_muted);
        }
        return;
    }

    if (g_tab == 1) {
        /* Search / filter input */
        ARect sb = { 16, 56, w - 32, 32 };
        agfx_fill_rrect(sb.x, sb.y, sb.w, sb.h, 8, g_th->term_bg);
        agfx_stroke_rrect(sb.x, sb.y, sb.w, sb.h, 8, g_th->border_subtle);
        if (g_tz_flen == 0) {
            agfx_draw_text(&g_font_ui12, sb.x + 10, sb.y + 9,
                           "Type to filter 35 time zones (click a row to apply)...", g_th->text_muted);
        } else {
            agfx_draw_text(&g_font_ui12, sb.x + 10, sb.y + 9, g_tz_filter, g_th->text_primary);
        }

        const OliveTzEntry *tbl = olive_tz_table();
        i32 list_y = 98, row_h = 34;
        i32 max_rows = (h - list_y - 16) / row_h;
        if (max_rows < 1) max_rows = 1;
        if (g_tz_scroll > g_tz_mcnt - max_rows) g_tz_scroll = g_tz_mcnt - max_rows;
        if (g_tz_scroll < 0) g_tz_scroll = 0;

        for (int r = 0; r < max_rows; r++) {
            int mi = g_tz_scroll + r;
            if (mi >= g_tz_mcnt) break;
            const OliveTzEntry *z = &tbl[g_tz_matches[mi]];
            ARect rr = { 16, list_y + r * row_h, w - 32, row_h - 4 };
            bool is_cur = (ti.tz_name[0] && olive_tz_streq_ci(ti.tz_name, z->name));
            bool is_hov = (g_hov == 100 + r);
            u32 bg = is_cur ? g_th->accent_soft : (is_hov ? g_th->surface_hover : g_th->card_bg);
            agfx_fill_rrect(rr.x, rr.y, rr.w, rr.h, 8, bg);
            agfx_stroke_rrect(rr.x, rr.y, rr.w, rr.h, 8, is_cur ? g_th->accent : g_th->border_subtle);

            agfx_draw_text_trunc(&g_font_ui12, rr.x + 10, rr.y + 8, rr.w - 170,
                                 z->name, is_cur ? g_th->accent : g_th->text_primary);

            OliveTimeInfo zti;
            olive_tz_zero(&zti, sizeof(zti));
            olive_tz_resolve(z->name, &zti);
            OliveDateTime zdt;
            olive_unix_to_datetime(valid ? ti.unix_sec : 1767225600ULL, &zti, &zdt);
            char ob[8], right[36];
            olive_format_offset(zdt.tz_offset_min, true, ob, sizeof(ob));
            char tm[12];
            olive_format_datetime(&zdt, valid ? ti.unix_sec : 1767225600ULL,
                                  valid ? (g_use_24h ? "%H:%M" : "%I:%M%P") : "--:--", tm, sizeof(tm));
            usize rp = 0;
            a_append(right, &rp, sizeof(right), tm);
            a_append(right, &rp, sizeof(right), "  ");
            a_append(right, &rp, sizeof(right), zdt.tz_abbr);
            a_append(right, &rp, sizeof(right), " ");
            a_append(right, &rp, sizeof(right), ob);
            i32 rw = agfx_text_w(&g_font_mono13, right);
            agfx_draw_text(&g_font_mono13, rr.x + rr.w - rw - 10, rr.y + 8, right,
                           is_cur ? g_th->accent : g_th->text_secondary);
        }
        return;
    }

    if (g_tab == 2) {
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
    for (int i = 0; i < 4; i++) {
        if (apt_in(x, y, tab_rect(g_w, i))) {
            g_hov = i;
            if (evt_type == OLIVE_EVT_MOUSE_BTN && pressed) {
                g_tab = i;
                if (i == 1) tz_rebuild_matches();
                app_set_tick(i == 2 ? 200 : 1000);
            }
            return;
        }
    }
    if (g_tab == 0) {
        if (apt_in(x, y, fmt_toggle_rect(g_w, g_h))) {
            g_hov = 40;
            if (evt_type == OLIVE_EVT_MOUSE_BTN && pressed) {
                g_use_24h = !g_use_24h;
            }
        }
        return;
    }
    if (g_tab == 1) {
        const OliveTzEntry *tbl = olive_tz_table();
        i32 list_y = 98, row_h = 34;
        i32 max_rows = (g_h - list_y - 16) / row_h;
        if (max_rows < 1) max_rows = 1;
        for (int r = 0; r < max_rows; r++) {
            int mi = g_tz_scroll + r;
            if (mi >= g_tz_mcnt) break;
            ARect rr = { 16, list_y + r * row_h, g_w - 32, row_h - 4 };
            if (apt_in(x, y, rr)) {
                g_hov = 100 + r;
                if (evt_type == OLIVE_EVT_MOUSE_BTN && pressed) {
                    const char *name = tbl[g_tz_matches[mi]].name;
                    if (rpc_time_set_tz(name) != OLIVE_OK) {
                        app_toast("Failed to set timezone");
                    }
                    app_request_redraw();
                }
                return;
            }
        }
        return;
    }
    u64 now = sys_get_time_ns();
    if (g_tab == 2) {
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
    } else if (g_tab == 3) {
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

static void clock_scroll(i32 dy) {
    if (g_tab != 1) return;
    if (dy > 0) g_tz_scroll -= 2;
    else if (dy < 0) g_tz_scroll += 2;
    if (g_tz_scroll < 0) g_tz_scroll = 0;
    app_request_redraw();
}

static void clock_key(u32 key, u32 mods) {
    (void)mods;
    if (g_tab != 1) return;
    if (key == '\b' || key == 127) {
        if (g_tz_flen > 0) {
            g_tz_filter[--g_tz_flen] = 0;
            g_tz_scroll = 0;
            tz_rebuild_matches();
        }
    } else if (key == OLIVE_KEY_UP) {
        if (g_tz_scroll > 0) g_tz_scroll--;
    } else if (key == OLIVE_KEY_DOWN) {
        g_tz_scroll++;
    } else if (key >= 0x20 && key < 0x7F && g_tz_flen + 1 < sizeof(g_tz_filter)) {
        g_tz_filter[g_tz_flen++] = (char)key;
        g_tz_filter[g_tz_flen] = 0;
        g_tz_scroll = 0;
        tz_rebuild_matches();
    }
}

static const AppCallbacks g_cb = {
    .init = clock_init,
    .draw = clock_draw,
    .on_mouse = clock_mouse,
    .on_scroll = clock_scroll,
    .on_key = clock_key,
    .on_tick = clock_tick,
    .on_open_file = clock_open_file,
};
const AppCallbacks *app_clock_cb(void) { return &g_cb; }
