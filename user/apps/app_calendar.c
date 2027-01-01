#include "app_sdk.h"

static int g_year = 2026;
static int g_month = 12; /* 1..12 */
static int g_today_y = 2026, g_today_m = 12, g_today_d = 25;
static int g_sel_d = 25;
static char g_day_notes[32][48];

static void cal_sync_today(bool jump_view) {
    OliveTimeInfo ti;
    a_memset(&ti, 0, sizeof(ti));
    if (sys_get_time_info(&ti) == OLIVE_OK && ti.wall_valid) {
        OliveDateTime dt;
        olive_unix_to_datetime(ti.unix_sec, &ti, &dt);
        g_today_y = dt.year;
        g_today_m = (int)dt.month;
        g_today_d = (int)dt.day;
        if (jump_view) {
            g_year = g_today_y;
            g_month = g_today_m;
            g_sel_d = g_today_d;
        }
    }
}

static void cal_init(void) {
    a_memset(g_day_notes, 0, sizeof(g_day_notes));
    cal_sync_today(true);
    a_strcpy(g_day_notes[g_today_d], "Today", sizeof(g_day_notes[g_today_d]));
    app_set_tick(5000);
}

static void cal_tick(u64 now_ns) {
    (void)now_ns;
    cal_sync_today(false);
    app_request_redraw();
}

static void cal_draw(i32 w, i32 h) {
    static const char *mnames[12] = {
        "January","February","March","April","May","June",
        "July","August","September","October","November","December"
    };
    static const char *wdays[7] = { "Sun","Mon","Tue","Wed","Thu","Fri","Sat" };

    /* Header */
    char hdr[48];
    usize hp = 0;
    a_append(hdr, &hp, sizeof(hdr), mnames[g_month - 1]);
    a_append(hdr, &hp, sizeof(hdr), " ");
    hp += a_fmt_u64(hdr + hp, sizeof(hdr) - hp, (u64)g_year);
    agfx_draw_text(&g_font_ui17, 22, 18, hdr, g_th->text_primary);

    /* Live local time & TZ badge */
    OliveTimeInfo ti;
    a_memset(&ti, 0, sizeof(ti));
    if (sys_get_time_info(&ti) == OLIVE_OK && ti.wall_valid) {
        OliveDateTime dt;
        olive_unix_to_datetime(ti.unix_sec, &ti, &dt);
        char tb[24];
        olive_format_datetime(&dt, ti.unix_sec, "%H:%M %Z", tb, sizeof(tb));
        i32 tw = agfx_text_w(&g_font_ui12, tb) + 14;
        ARect br = { w - 180 - tw, 19, tw, 24 };
        if (br.x > 160) {
            agfx_fill_rrect(br.x, br.y, br.w, br.h, 6, g_th->accent_soft);
            agfx_draw_text_center(&g_font_ui12, br, tb, g_th->accent);
        }
    }

    aui_button((ARect){ w - 170, 16, 60, 30 }, "Today", false, false);
    aui_button((ARect){ w - 104, 16, 36, 30 }, "<", false, false);
    aui_button((ARect){ w - 62, 16, 36, 30 }, ">", false, false);

    i32 grid_x = 20, grid_y = 64;
    i32 grid_w = w - 40;
    i32 cell_w = grid_w / 7;
    i32 cell_h = (h - 166) / 6;
    if (cell_h > 48) cell_h = 48;

    for (int d = 0; d < 7; d++) {
        agfx_draw_text_center(&g_font_ui12, (ARect){ grid_x + d * cell_w, grid_y, cell_w, 22 },
                              wdays[d], g_th->text_muted);
    }

    int start_wd = (int)olive_weekday_from_days(olive_days_from_civil(g_year, (u32)g_month, 1U));
    int dim = (int)olive_days_in_month(g_year, (u32)g_month);
    for (int day = 1; day <= dim; day++) {
        int slot = start_wd + (day - 1);
        int col = slot % 7, row = slot / 7;
        ARect cr = { grid_x + col * cell_w + 3, grid_y + 26 + row * cell_h + 2, cell_w - 6, cell_h - 4 };
        bool is_today = (g_year == g_today_y && g_month == g_today_m && day == g_today_d);
        bool is_sel = (day == g_sel_d);

        if (is_today) agfx_fill_rrect(cr.x, cr.y, cr.w, cr.h, 8, g_th->accent);
        else if (is_sel) agfx_fill_rrect(cr.x, cr.y, cr.w, cr.h, 8, g_th->card_bg_alt);
        else agfx_fill_rrect(cr.x, cr.y, cr.w, cr.h, 8, g_th->card_bg);

        if (is_sel && !is_today) agfx_stroke_rrect(cr.x, cr.y, cr.w, cr.h, 8, g_th->accent);
        char ds[8];
        a_fmt_u64(ds, sizeof(ds), (u64)day);
        agfx_draw_text_center(&g_font_ui14, cr, ds, is_today ? g_th->accent_text : g_th->text_primary);

        if (g_day_notes[day][0]) {
            agfx_fill_circle(cr.x + cr.w / 2, cr.y + cr.h - 6, 2, is_today ? g_th->accent_text : g_th->accent);
        }
    }

    /* Quick event / note card for selected day */
    i32 ny = h - 78;
    aui_card(20, ny, w - 40, 62);
    char ntitle[48];
    usize np = 0;
    a_append(ntitle, &np, sizeof(ntitle), mnames[g_month - 1]);
    a_append(ntitle, &np, sizeof(ntitle), " ");
    np += a_fmt_u64(ntitle + np, sizeof(ntitle) - np, (u64)g_sel_d);
    a_append(ntitle, &np, sizeof(ntitle), "  -  note (type to edit)");
    agfx_draw_text(&g_font_ui12, 34, ny + 10, ntitle, g_th->text_muted);
    const char *nt = g_day_notes[g_sel_d];
    agfx_draw_text(&g_font_ui14, 34, ny + 30, nt[0] ? nt : "(no note)", nt[0] ? g_th->text_primary : g_th->text_muted);
}

static void cal_mouse(i32 x, i32 y, i32 dx, i32 dy, u32 buttons, u32 evt_type, u32 btn_code, bool pressed) {
    (void)dx; (void)dy; (void)buttons; (void)btn_code;
    if (evt_type != OLIVE_EVT_MOUSE_BTN || !pressed) return;
    if (apt_in(x, y, (ARect){ g_w - 170, 16, 60, 30 })) {
        cal_sync_today(true);
        return;
    }
    if (apt_in(x, y, (ARect){ g_w - 104, 16, 36, 30 })) {
        g_month--; if (g_month < 1) { g_month = 12; g_year--; }
        g_sel_d = 1;
        return;
    }
    if (apt_in(x, y, (ARect){ g_w - 62, 16, 36, 30 })) {
        g_month++; if (g_month > 12) { g_month = 1; g_year++; }
        g_sel_d = 1;
        return;
    }
    i32 grid_x = 20, grid_y = 64, grid_w = g_w - 40;
    i32 cell_w = grid_w / 7;
    i32 cell_h = (g_h - 166) / 6;
    if (cell_h > 48) cell_h = 48;
    int start_wd = (int)olive_weekday_from_days(olive_days_from_civil(g_year, (u32)g_month, 1U));
    int dim = (int)olive_days_in_month(g_year, (u32)g_month);
    for (int day = 1; day <= dim; day++) {
        int slot = start_wd + (day - 1);
        ARect cr = { grid_x + (slot % 7) * cell_w + 3, grid_y + 26 + (slot / 7) * cell_h + 2, cell_w - 6, cell_h - 4 };
        if (apt_in(x, y, cr)) { g_sel_d = day; return; }
    }
}

static void cal_key(u32 key, u32 mods) {
    (void)mods;
    char *s = g_day_notes[g_sel_d];
    usize n = u_strlen(s);
    if (key == '\b' || key == 127) {
        if (n > 0) s[n - 1] = 0;
    } else if (key >= 0x20 && key < 0x7F && n + 1 < 48) {
        s[n] = (char)key;
        s[n + 1] = 0;
    }
}

static const AppCallbacks g_cb = {
    .init = cal_init,
    .draw = cal_draw,
    .on_mouse = cal_mouse,
    .on_key = cal_key,
    .on_tick = cal_tick,
};
const AppCallbacks *app_calendar_cb(void) { return &g_cb; }
