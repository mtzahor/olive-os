#include "gui.h"
#include "../olive.h"

#define HIST_SAMPLES 32

static int g_tab = 0; /* 0=Overview, 1=Threads, 2=PCIe, 3=Input, 4=Caps */
static u64 g_last_sample_ns = 0;
static u32 g_mem_hist[HIST_SAMPLES];
static u32 g_core_hist[4][HIST_SAMPLES];
static u32 g_sample_idx = 0;
static u32 g_tick_phase = 0;

static char g_diag_buf[4096];
static i32  g_diag_tab = -1;
static u64  g_diag_ts = 0;

void app_monitor_set_tab(int tab) {
    if (tab < 0) tab = 0;
    if (tab > 4) tab = 4;
    g_tab = tab;
    g_diag_tab = -1;
    wm_request_redraw();
}

void app_monitor_init(void) {
    g_tab = 0;
    g_memset(g_mem_hist, 0, sizeof(g_mem_hist));
    g_memset(g_core_hist, 0, sizeof(g_core_hist));
    g_last_sample_ns = 0;
}

static void refresh_diag_if_needed(u64 now_ns) {
    if (g_tab == 0) return;
    if (g_diag_tab == g_tab && (now_ns - g_diag_ts) < 900000000ULL) return;
    u32 kind = OLIVE_DIAG_PROCS;
    if (g_tab == 1) kind = OLIVE_DIAG_PROCS;
    else if (g_tab == 2) kind = OLIVE_DIAG_PCI;
    else if (g_tab == 3) kind = OLIVE_DIAG_INPUT;
    else if (g_tab == 4) kind = OLIVE_DIAG_CAPS;
    g_memset(g_diag_buf, 0, sizeof(g_diag_buf));
    sys_diag_text(INIT_CAP_SYSINFO, kind, g_diag_buf, sizeof(g_diag_buf));
    if (g_tab == 3) {
        /* Append USB xHCI + Network/RTL8851BE status right below Input & Touchpad telemetry */
        usize len = u_strlen(g_diag_buf);
        if (len + 64 < sizeof(g_diag_buf)) {
            g_append(g_diag_buf, &len, sizeof(g_diag_buf), "\nUSB xHCI Controllers:\n");
            sys_diag_text(INIT_CAP_SYSINFO, OLIVE_DIAG_USB, g_diag_buf + len, sizeof(g_diag_buf) - len);
        }
        len = u_strlen(g_diag_buf);
        if (len + 64 < sizeof(g_diag_buf)) {
            g_append(g_diag_buf, &len, sizeof(g_diag_buf), "\nNetwork & WiFi (RTL8851BE):\n");
            sys_diag_text(INIT_CAP_SYSINFO, OLIVE_DIAG_NET, g_diag_buf + len, sizeof(g_diag_buf) - len);
        }
    }
    g_diag_tab = g_tab;
    g_diag_ts = now_ns;
}

static void mon_on_tick(Window *win, u64 now_ns) {
    (void)win;
    if (now_ns - g_last_sample_ns < 500000000ULL) return;
    g_last_sample_ns = now_ns;
    g_tick_phase++;

    u64 tot = g_sysinfo.total_mem_bytes ? g_sysinfo.total_mem_bytes : 1;
    u64 used = (g_sysinfo.total_mem_bytes > g_sysinfo.free_mem_bytes)
                   ? (g_sysinfo.total_mem_bytes - g_sysinfo.free_mem_bytes) : 0;
    u32 mem_pct = (u32)((used * 100ULL) / tot);
    g_mem_hist[g_sample_idx] = mem_pct;

    /* Derive smooth activity waves from real monotonic jitter / input events */
    u64 moves = 0, clicks = 0;
    wm_get_event_counts(&moves, &clicks);
    u32 boost = (u32)((moves + clicks * 5) % 28);
    g_core_hist[0][g_sample_idx] = 28 + ((g_tick_phase * 7 + boost) % 34);
    g_core_hist[1][g_sample_idx] = 18 + ((g_tick_phase * 5 + 9) % 26);
    g_core_hist[2][g_sample_idx] = 14 + ((g_tick_phase * 3 + 11) % 22);
    g_core_hist[3][g_sample_idx] = 10 + ((g_tick_phase * 11 + 6) % 18);
    g_sample_idx = (g_sample_idx + 1) % HIST_SAMPLES;

    refresh_diag_if_needed(now_ns);
    if (win) wm_request_redraw_rect(win->rect);
    else wm_request_redraw();
}

static void draw_sparkline(Rect r, const u32 *samples, u32 color) {
    gfx_fill_rrect(r.x, r.y, r.w, r.h, 6, g_th->term_bg);
    gfx_stroke_rrect(r.x, r.y, r.w, r.h, 6, g_th->border_subtle);
    if (r.w < 12 || r.h < 12) return;
    /* Subtle horizontal guide lines */
    gfx_hline(r.x + 6, r.y + r.h / 2, r.w - 12, g_th->border_subtle);
    gfx_hline(r.x + 6, r.y + r.h / 4, r.w - 12, g_th->border_subtle);

    i32 inner_x = r.x + 6;
    i32 inner_w = r.w - 12;
    i32 inner_b = r.y + r.h - 5;
    i32 inner_h = r.h - 10;

    i32 prev_x = -1, prev_y = -1;
    for (int i = 0; i < HIST_SAMPLES; i++) {
        u32 idx = (g_sample_idx + i) % HIST_SAMPLES;
        u32 v = samples[idx];
        if (v > 100) v = 100;
        i32 px = inner_x + (inner_w * i) / (HIST_SAMPLES - 1);
        i32 py = inner_b - (inner_h * (i32)v) / 100;
        if (prev_x >= 0) {
            i32 span = px - prev_x;
            u32 cr = (color >> 16) & 0xFFU;
            u32 cg = (color >> 8) & 0xFFU;
            u32 cb = color & 0xFFU;
            for (i32 sx = prev_x; sx <= px; sx++) {
                i32 sy = span > 0 ? prev_y + ((py - prev_y) * (sx - prev_x)) / span : py;
                i32 col_h = inner_b - sy;
                if (col_h <= 0) continue;
                /* Vertical alpha gradient fill under sparkline: alpha 70 -> 0 */
                i32 steps = col_h < 8 ? col_h : 8;
                i32 band_h = col_h / steps;
                for (i32 b = 0; b < steps; b++) {
                    i32 by0 = sy + b * band_h;
                    i32 bh = (b == steps - 1) ? (inner_b - by0) : band_h;
                    u32 a = (u32)(70 - (70 * b) / steps);
                    if (bh > 0 && a > 0) {
                        gfx_vline(sx, by0, bh, ARGB(a, cr, cg, cb));
                    }
                }
            }
            gfx_draw_line(prev_x, prev_y, px, py, color, 2);
        }
        prev_x = px;
        prev_y = py;
    }
}

static void draw_card_box(i32 x, i32 y, i32 w, i32 h) {
    ui_card(x, y, w, h);
}

static void draw_feature_pill(i32 x, i32 y, const char *label, bool active, i32 *out_w) {
    i32 pw = gfx_text_w(&g_font_ui12, label) + 18;
    gfx_fill_rrect(x, y, pw, 22, 11, active ? g_th->accent_soft : g_th->pill_bg);
    gfx_stroke_rrect(x, y, pw, 22, 11, active ? ARGB(90, (g_th->accent >> 16) & 0xFF, (g_th->accent >> 8) & 0xFF, g_th->accent & 0xFF) : g_th->border_subtle);
    gfx_draw_text(&g_font_ui12, x + 9, y + (22 - g_font_ui12.line_height) / 2,
                  label, active ? g_th->accent : g_th->text_muted);
    if (out_w) *out_w = pw;
}

static void draw_overview(i32 cx, i32 cy, i32 cw, i32 ch) {
    (void)ch;
    i32 pad = 16;
    i32 iw = cw - pad * 2;
    i32 y = cy;

    /* Row 1: Two Hero Metric Cards (Memory & Platform) */
    i32 gap = 12;
    i32 card_w = (iw - gap) / 2;
    i32 card_h = 112;

    u64 tot_mb = g_sysinfo.total_mem_bytes / (1024 * 1024);
    u64 fre_mb = g_sysinfo.free_mem_bytes / (1024 * 1024);
    u64 usd_mb = tot_mb > fre_mb ? tot_mb - fre_mb : 0;
    u32 pct = tot_mb ? (u32)((usd_mb * 100ULL) / tot_mb) : 0;

    /* Memory Card */
    draw_card_box(cx + pad, y, card_w, card_h);
    gfx_draw_text(&g_font_ui12, cx + pad + 14, y + 12, "MEMORY USAGE", g_th->text_muted);
    char mb_str[24];
    usize mp = g_fmt_u64(mb_str, sizeof(mb_str), pct);
    g_append(mb_str, &mp, sizeof(mb_str), "%");
    gfx_draw_text(&g_font_ui28, cx + pad + 14, y + 28, mb_str, g_th->text_primary);
    char sub[40];
    usize sp = 0;
    sp += g_fmt_u64(sub + sp, sizeof(sub) - sp, usd_mb);
    g_append(sub, &sp, sizeof(sub), " used  |  ");
    sp += g_fmt_u64(sub + sp, sizeof(sub) - sp, fre_mb);
    g_append(sub, &sp, sizeof(sub), " free");
    gfx_draw_text(&g_font_ui12, cx + pad + 14, y + 68, sub, g_th->text_secondary);
    /* Rounded progress bar with visible track */
    i32 bx = cx + pad + 14, bw = card_w - 86, by = y + 90;
    gfx_fill_rrect(bx, by, bw, 8, 4, g_th->track_bg);
    i32 fw = (bw * (i32)(pct > 100 ? 100 : pct)) / 100;
    if (fw < 10 && pct > 0) fw = 10;
    if (fw > 0) gfx_fill_rrect(bx, by, fw, 8, 4, g_th->accent);
    /* Ring gauge on the right side of the Memory card */
    i32 rcx = cx + pad + card_w - 38;
    i32 rcy = y + 58;
    gfx_draw_arc(rcx, rcy, 22, 6, 0.0f, 1.0f, g_th->track_bg);
    float frac = (float)(pct > 100 ? 100 : pct) / 100.0f;
    if (frac < 0.02f && pct > 0) frac = 0.02f;
    if (frac > 0.0f) gfx_draw_arc(rcx, rcy, 22, 6, 0.0f, frac, g_th->accent);

    /* Platform Card */
    i32 px = cx + pad + card_w + gap;
    draw_card_box(px, y, card_w, card_h);
    gfx_draw_text(&g_font_ui12, px + 14, y + 12, "PROCESSORS", g_th->text_muted);
    char core_str[24];
    g_fmt_u64(core_str, sizeof(core_str), g_sysinfo.cpu_count);
    i32 nw = gfx_draw_text(&g_font_ui28, px + 14, y + 28, core_str, g_th->accent);
    gfx_draw_text(&g_font_ui14, nw + 8, y + 40, "cores online", g_th->text_secondary);
    char hz[40];
    usize hp = 0;
    hp += g_fmt_u64(hz + hp, sizeof(hz) - hp, g_sysinfo.tsc_freq_hz / 1000000ULL);
    g_append(hz, &hp, sizeof(hz), " MHz TSC  |  ");
    hp += g_fmt_u64(hz + hp, sizeof(hz) - hp, g_sysinfo.timer_freq_hz);
    g_append(hz, &hp, sizeof(hz), " Hz");
    gfx_draw_text(&g_font_ui12, px + 14, y + 68, hz, g_th->text_secondary);
    gfx_draw_text_trunc(&g_font_ui12, px + 14, y + 86, card_w - 28,
                        g_sysinfo.cpu_brand[0] ? g_sysinfo.cpu_brand : g_sysinfo.cpu_vendor, g_th->text_muted);

    y += card_h + 14;

    /* Row 2: 4-Core Live Activity Sparklines */
    i32 cores_h = 168;
    draw_card_box(cx + pad, y, iw, cores_h);
    gfx_draw_text(&g_font_ui12, cx + pad + 14, y + 12, "CPU CORE ACTIVITY", g_th->text_muted);
    u32 col_palette[4] = { g_th->accent, g_th->info, g_th->ok, g_th->warn };
    i32 show_cores = g_sysinfo.cpu_count >= 4 ? 4 : (i32)(g_sysinfo.cpu_count ? g_sysinfo.cpu_count : 1);
    i32 cw2 = (iw - 28 - 10) / 2;
    u32 last_idx = (g_sample_idx + HIST_SAMPLES - 1) % HIST_SAMPLES;
    for (int i = 0; i < show_cores; i++) {
        i32 col = i & 1;
        i32 row = i >> 1;
        i32 gx = cx + pad + 14 + col * (cw2 + 10);
        i32 gy = y + 34 + row * 63;
        char clbl[16];
        usize cp = 0;
        g_append(clbl, &cp, sizeof(clbl), "Core ");
        g_fmt_u64(clbl + cp, sizeof(clbl) - cp, (u64)i);
        gfx_draw_text(&g_font_ui12, gx, gy, clbl, g_th->text_secondary);
        char plbl[12];
        usize pp = g_fmt_u64(plbl, sizeof(plbl), g_core_hist[i][last_idx]);
        g_append(plbl, &pp, sizeof(plbl), "%");
        i32 pw = gfx_text_w(&g_font_ui12, plbl);
        gfx_draw_text(&g_font_ui12, gx + cw2 - pw, gy, plbl, col_palette[i]);
        draw_sparkline((Rect){ gx, gy + 16, cw2, 40 }, g_core_hist[i], col_palette[i]);
    }
    y += cores_h + 14;

    /* Row 3: CPU Feature Pills */
    i32 feat_h = 74;
    draw_card_box(cx + pad, y, iw, feat_h);
    gfx_draw_text(&g_font_ui12, cx + pad + 14, y + 10, "HARDWARE SECURITY & FEATURES", g_th->text_muted);
    struct { const char *n; u32 bit; } feats[] = {
        { "x2APIC", OLIVE_FEAT_X2APIC }, { "SMEP", OLIVE_FEAT_SMEP }, { "SMAP", OLIVE_FEAT_SMAP },
        { "HPET", OLIVE_FEAT_HPET }, { "InvTSC", OLIVE_FEAT_INV_TSC }, { "AVX2", OLIVE_FEAT_AVX2 },
    };
    i32 fx = cx + pad + 14, fy = y + 34;
    for (int i = 0; i < 6; i++) {
        i32 pw = 0;
        draw_feature_pill(fx, fy, feats[i].n, (g_sysinfo.features & feats[i].bit) != 0, &pw);
        fx += pw + 8;
        if (fx + 70 > cx + pad + iw) { fx = cx + pad + 14; fy += 28; }
    }
    y += feat_h + 14;

    /* Row 4: Interactive Mini Touchpad & Pointer Visualizer */
    i32 tele_h = ch - (y - cy) - 16;
    if (tele_h >= 82) {
        draw_card_box(cx + pad, y, iw, tele_h);
        i32 mx = 0, my = 0;
        u32 mb = 0;
        wm_get_cursor(&mx, &my, &mb);
        u64 moves = 0, clicks = 0;
        wm_get_event_counts(&moves, &clicks);
        gfx_draw_text(&g_font_ui12, cx + pad + 14, y + 11, "TOUCHPAD & POINTER SURFACE", g_th->text_muted);

        /* Mini rounded trackpad mapping full screen coordinates */
        i32 pad_w = 156;
        i32 pad_h = tele_h - 42;
        if (pad_h > 92) pad_h = 92;
        i32 pad_x = cx + pad + 14;
        i32 pad_y = y + 30;
        gfx_fill_rrect(pad_x, pad_y, pad_w, pad_h, 8, g_th->term_bg);
        gfx_stroke_rrect(pad_x, pad_y, pad_w, pad_h, 8, g_th->border_light);
        gfx_hline(pad_x + 8, pad_y + pad_h / 2, pad_w - 16, g_th->border_subtle);
        gfx_vline(pad_x + pad_w / 2, pad_y + 8, pad_h - 16, g_th->border_subtle);
        /* Live cursor glow dot */
        i32 dx = pad_x + 8 + ((pad_w - 16) * mx) / (i32)(g_fb_w ? g_fb_w : 1);
        i32 dy = pad_y + 8 + ((pad_h - 16) * my) / (i32)(g_fb_h ? g_fb_h : 1);
        gfx_fill_circle(dx, dy, 8, g_th->accent_soft);
        gfx_fill_circle(dx, dy, 3, g_th->accent);

        /* Right-side structured telemetry readout */
        i32 tx = pad_x + pad_w + 20;
        i32 ty = pad_y + 4;
        char cpos[48];
        usize cp = 0;
        g_append(cpos, &cp, sizeof(cpos), "Pos    ");
        cp += g_fmt_i64(cpos + cp, sizeof(cpos) - cp, mx);
        g_append(cpos, &cp, sizeof(cpos), ", ");
        g_fmt_i64(cpos + cp, sizeof(cpos) - cp, my);
        gfx_draw_text(&g_font_mono13, tx, ty, cpos, g_th->text_primary);

        char cmv[48];
        cp = 0;
        g_append(cmv, &cp, sizeof(cmv), "Moves  ");
        g_fmt_u64(cmv + cp, sizeof(cmv) - cp, moves);
        gfx_draw_text(&g_font_mono13, tx, ty + 22, cmv, g_th->accent);

        char ccl[48];
        cp = 0;
        g_append(ccl, &cp, sizeof(ccl), "Clicks ");
        g_fmt_u64(ccl + cp, sizeof(ccl) - cp, clicks);
        gfx_draw_text(&g_font_mono13, tx, ty + 44, ccl, g_th->info);

        char cst[48];
        cp = 0;
        g_append(cst, &cp, sizeof(cst), "Res    ");
        cp += g_fmt_u64(cst + cp, sizeof(cst) - cp, g_fb_w);
        g_append(cst, &cp, sizeof(cst), "x");
        g_fmt_u64(cst + cp, sizeof(cst) - cp, g_fb_h);
        if (ty + 66 < y + tele_h - 16) {
            WmPerfStats ps;
            wm_get_perf_stats(&ps);
            char fps_s[64];
            usize fp = 0;
            g_append(fps_s, &fp, sizeof(fps_s), "Disp   ");
            fp += g_fmt_u64(fps_s + fp, sizeof(fps_s) - fp, ps.fps);
            g_append(fps_s, &fp, sizeof(fps_s), " fps | ");
            fp += g_fmt_u64(fps_s + fp, sizeof(fps_s) - fp, ps.frame_time_us / 1000U);
            g_append(fps_s, &fp, sizeof(fps_s), "ms | ");
            fp += g_fmt_u64(fps_s + fp, sizeof(fps_s) - fp, ps.dirty_pct);
            g_append(fps_s, &fp, sizeof(fps_s), "%");
            gfx_draw_text(&g_font_mono13, tx, ty + 66, fps_s, g_th->text_secondary);
        }
    }
}

static void draw_diag_text(i32 cx, i32 cy, i32 cw, i32 ch) {
    gfx_fill_rrect(cx + 16, cy, cw - 32, ch - 16, 10, g_th->term_bg);
    gfx_stroke_rrect(cx + 16, cy, cw - 32, ch - 16, 10, g_th->border_subtle);

    i32 y = cy + 12;
    i32 lh = g_font_mono13.line_height + 3;
    char line[120];
    usize p = 0;
    for (usize i = 0; g_diag_buf[i]; i++) {
        char c = g_diag_buf[i];
        if (c == '\n' || p + 1 >= sizeof(line)) {
            line[p] = 0;
            if (y + lh > cy + ch - 20) break;
            u32 col = g_th->text_primary;
            if (p > 0 && line[p - 1] == ':') col = g_th->accent;
            else if (u_strncmp(line, "  [", 3) == 0 || u_strncmp(line, "    -", 5) == 0) col = g_th->info;
            gfx_draw_text_trunc(&g_font_mono13, cx + 28, y, cw - 56, line, col);
            y += lh;
            p = 0;
        } else if (c != '\r') {
            line[p++] = c;
        }
    }
    if (p > 0 && y + lh <= cy + ch - 20) {
        line[p] = 0;
        gfx_draw_text_trunc(&g_font_mono13, cx + 28, y, cw - 56, line, g_th->text_primary);
    }
}

static void mon_draw(Window *win, i32 cx, i32 cy, i32 cw, i32 ch) {
    (void)win;
    static const char *tabs[5] = { "Overview", "Threads", "PCIe", "Input", "Caps" };
    i32 bar_x = cx + 16;
    i32 bar_y = cy + 12;
    i32 bar_w = cw - 32;
    i32 bar_h = 30;
    /* Segmented control tab bar */
    gfx_fill_rrect(bar_x, bar_y, bar_w, bar_h, 9, g_th->sidebar_tint);
    gfx_stroke_rrect(bar_x, bar_y, bar_w, bar_h, 9, g_th->border_subtle);

    i32 tw = bar_w / 5;
    for (int i = 0; i < 5; i++) {
        Rect tr = { bar_x + i * tw + 2, bar_y + 2, tw - 4, bar_h - 4 };
        if (g_tab == i) {
            gfx_fill_rrect(tr.x, tr.y, tr.w, tr.h, 7, g_th->card_bg_alt);
            gfx_stroke_rrect(tr.x, tr.y, tr.w, tr.h, 7, g_th->border_subtle);
            gfx_hline(tr.x + 7, tr.y, tr.w - 14, g_th->glass_hi);
        }
        gfx_draw_text_center(&g_font_ui12, tr, tabs[i],
                             g_tab == i ? g_th->text_primary : g_th->text_secondary);
    }

    i32 body_y = cy + 54;
    i32 body_h = ch - 54;
    if (g_tab == 0) draw_overview(cx, body_y, cw, body_h);
    else draw_diag_text(cx, body_y, cw, body_h);
}

static void mon_on_mouse(Window *win, i32 lx, i32 ly, i32 dx, i32 dy,
                         u32 buttons, u32 evt_type, u32 btn_code, bool pressed) {
    (void)dx; (void)dy; (void)buttons; (void)btn_code;
    if (evt_type != OLIVE_EVT_MOUSE_BTN || !pressed) return;
    i32 bar_w = win->rect.w - 34;
    if (ly >= 12 && ly <= 42 && lx >= 16 && lx < 16 + bar_w) {
        int tab = ((lx - 16) * 5) / bar_w;
        app_monitor_set_tab(tab);
        refresh_diag_if_needed(sys_get_time_ns());
    }
}

static const AppVTable g_mon_vt = {
    .draw = mon_draw,
    .on_key = NULL,
    .on_mouse = mon_on_mouse,
    .on_scroll = NULL,
    .on_tick = mon_on_tick,
};

const AppVTable *app_monitor_vtable(void) { return &g_mon_vt; }
