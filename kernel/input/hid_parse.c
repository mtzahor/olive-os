#include "hid_parse.h"
#include "pointer.h"
#include "time/timer.h"
#include "lib/string.h"

#define MAX_LOCAL_USAGES 32
#define MAX_REPORT_IDS   16
#define MAX_GSTACK       4

typedef struct {
    u32 usage_page;
    i32 log_min;
    i32 log_max;
    u32 report_size;
    u32 report_count;
    u8  report_id;
} GlobalState;

typedef struct {
    u8  id;
    u16 bit_pos;
} RepBitOff;

static i32 read_item_s32(const u8 *p, u8 sz) {
    if (sz == 0) return 0;
    if (sz == 1) return (i32)(i8)p[0];
    if (sz == 2) return (i32)(i16)((u16)p[0] | ((u16)p[1] << 8));
    return (i32)((u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24));
}

static u32 read_item_u32(const u8 *p, u8 sz) {
    if (sz == 0) return 0;
    if (sz == 1) return (u32)p[0];
    if (sz == 2) return (u32)p[0] | ((u32)p[1] << 8);
    return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24);
}

static u16 *get_bit_off(RepBitOff map[MAX_REPORT_IDS], u32 *cnt, u8 id) {
    for (u32 i = 0; i < *cnt; i++) {
        if (map[i].id == id) return &map[i].bit_pos;
    }
    if (*cnt >= MAX_REPORT_IDS) return &map[0].bit_pos;
    map[*cnt].id = id;
    map[*cnt].bit_pos = 0;
    return &map[(*cnt)++].bit_pos;
}

static bool cand_is_complete(const HidPointerLayout *c) {
    return c->x.present && c->y.present;
}

bool hid_parse_descriptor_ex(const u8 *desc, usize len, HidPointerLayout *primary, HidPointerLayout *alt_mouse) {
    if (!desc || !primary || len == 0) return false;
    memset(primary, 0, sizeof(*primary));
    if (alt_mouse) memset(alt_mouse, 0, sizeof(*alt_mouse));

    GlobalState gs;
    memset(&gs, 0, sizeof(gs));
    GlobalState gstack[MAX_GSTACK];
    u32 gsp = 0;

    u32 local_usages[MAX_LOCAL_USAGES];
    u32 local_cnt = 0;
    u32 local_umin = 0, local_umax = 0;
    bool has_urange = false;

    RepBitOff in_bits[MAX_REPORT_IDS];
    u32 in_cnt = 0;
    RepBitOff feat_bits[MAX_REPORT_IDS];
    u32 feat_cnt = 0;
    bool any_report_id = false;

    HidPointerLayout cands[MAX_REPORT_IDS];
    u32 cand_cnt = 0;
    memset(cands, 0, sizeof(cands));

    u8  input_mode_rid = 0;
    u8  input_mode_len = 0;
    bool seen_digitizer_page = false;
    bool seen_touchpad_usage = false;

    usize i = 0;
    while (i < len) {
        u8 prefix = desc[i++];
        if (prefix == 0xFE) {
            /* Long item */
            if (i + 2 > len) break;
            u8 dlen = desc[i];
            i += 2 + dlen;
            continue;
        }
        u8 sz_code = prefix & 0x03U;
        u8 sz = (sz_code == 3) ? 4 : sz_code;
        u8 tag = prefix & 0xFCU;
        if (i + sz > len) break;
        const u8 *data = desc + i;
        i += sz;

        switch (tag) {
        /* Global items */
        case 0x04: /* Usage Page */
            gs.usage_page = read_item_u32(data, sz);
            if (gs.usage_page == 0x0D) seen_digitizer_page = true;
            break;
        case 0x14: gs.log_min = read_item_s32(data, sz); break;
        case 0x24: gs.log_max = read_item_s32(data, sz); break;
        case 0x74: gs.report_size = read_item_u32(data, sz); break;
        case 0x84:
            gs.report_id = (u8)read_item_u32(data, sz);
            any_report_id = true;
            break;
        case 0x94: gs.report_count = read_item_u32(data, sz); break;
        case 0xA4:
            if (gsp < MAX_GSTACK) gstack[gsp++] = gs;
            break;
        case 0xB4:
            if (gsp > 0) gs = gstack[--gsp];
            break;

        /* Local items */
        case 0x08: {
            u32 u = read_item_u32(data, sz);
            if (local_cnt < MAX_LOCAL_USAGES) local_usages[local_cnt++] = u;
            if (gs.usage_page == 0x0D && u == 0x05) seen_touchpad_usage = true;
            break;
        }
        case 0x18:
            local_umin = read_item_u32(data, sz);
            has_urange = true;
            break;
        case 0x28:
            local_umax = read_item_u32(data, sz);
            has_urange = true;
            break;

        /* Main items */
        case 0xA0: /* Collection */
        case 0xC0: /* End Collection */
            local_cnt = 0;
            has_urange = false;
            break;

        case 0x80: { /* Input */
            u32 flags = read_item_u32(data, sz);
            bool is_rel = (flags & (1U << 2)) != 0;
            bool is_const = (flags & (1U << 0)) != 0;
            u16 *bpos = get_bit_off(in_bits, &in_cnt, gs.report_id);

            /* Find or allocate candidate layout for this Report ID */
            HidPointerLayout *cand = NULL;
            for (u32 ci = 0; ci < cand_cnt; ci++) {
                if (cands[ci].report_id == gs.report_id) { cand = &cands[ci]; break; }
            }
            if (!cand && cand_cnt < MAX_REPORT_IDS) {
                cand = &cands[cand_cnt++];
                memset(cand, 0, sizeof(*cand));
                cand->report_id = gs.report_id;
            }

            u32 count = gs.report_count > 256U ? 256U : gs.report_count;
            u32 size_bits = gs.report_size > 256U ? 256U : gs.report_size;
            if (!is_const && cand && gs.report_size > 0 && gs.report_size <= 32) {
                bool is_signed = (gs.log_min < 0);
                /* Button range (Usage Page 0x09) */
                if (gs.usage_page == 0x09) {
                    if (seen_digitizer_page && count == 1 && !cand->click_btn.present) {
                        cand->click_btn = (HidField){ true, false, *bpos, (u8)gs.report_size, gs.log_min, gs.log_max };
                    } else if (!cand->buttons.present) {
                        u32 bsz = gs.report_size * count;
                        if (bsz > 8) bsz = 8;
                        cand->buttons = (HidField){ true, false, *bpos, (u8)bsz, gs.log_min, gs.log_max };
                    }
                } else {
                    for (u32 idx = 0; idx < count; idx++) {
                        u32 u = 0;
                        if (local_cnt > 0) {
                            u = local_usages[idx < local_cnt ? idx : (local_cnt - 1)];
                        } else if (has_urange) {
                            if (local_umax >= local_umin && idx <= local_umax - local_umin) {
                                u = local_umin + idx;
                            } else {
                                u = local_umax;
                            }
                        }
                        u32 foff32 = (u32)(*bpos) + idx * gs.report_size;
                        if (foff32 > 0xFFFFU) break;
                        u16 foff = (u16)foff32;
                        if (gs.usage_page == 0x01) {
                            if (u == 0x30 && !cand->x.present) {
                                cand->x = (HidField){ true, is_signed, foff, (u8)gs.report_size, gs.log_min, gs.log_max };
                                cand->is_abs = !is_rel;
                            } else if (u == 0x31 && !cand->y.present) {
                                cand->y = (HidField){ true, is_signed, foff, (u8)gs.report_size, gs.log_min, gs.log_max };
                                cand->is_abs = !is_rel;
                            } else if (u == 0x38 && !cand->wheel.present) {
                                cand->wheel = (HidField){ true, true, foff, (u8)gs.report_size, gs.log_min, gs.log_max };
                            }
                        } else if (gs.usage_page == 0x0D) {
                            if (u == 0x42 && !cand->tip.present) {
                                cand->tip = (HidField){ true, false, foff, (u8)gs.report_size, gs.log_min, gs.log_max };
                                cand->is_touchpad = true;
                            } else if (u == 0x54 && !cand->contact_count.present) {
                                cand->contact_count = (HidField){ true, false, foff, (u8)gs.report_size, gs.log_min, gs.log_max };
                                cand->is_touchpad = true;
                            }
                        }
                    }
                }
            }
            u32 in_inc = size_bits * count;
            if ((u32)(*bpos) + in_inc > 0xFFFFU) *bpos = 0xFFFFU;
            else *bpos = (u16)(*bpos + in_inc);
            local_cnt = 0;
            has_urange = false;
            break;
        }

        case 0xB0: { /* Feature */
            u16 *fpos = get_bit_off(feat_bits, &feat_cnt, gs.report_id);
            u32 fcount = gs.report_count > 256U ? 256U : gs.report_count;
            u32 fsize_bits = gs.report_size > 256U ? 256U : gs.report_size;
            u32 feat_inc = fsize_bits * fcount;
            if (gs.usage_page == 0x0D) {
                for (u32 idx = 0; idx < local_cnt; idx++) {
                    if (local_usages[idx] == 0x52) { /* Input Mode */
                        input_mode_rid = gs.report_id;
                        u32 total_bytes = ((u32)(*fpos) + feat_inc + 7) / 8;
                        input_mode_len = (u8)(total_bytes > 0 ? (total_bytes > 255U ? 255U : total_bytes) : 1);
                    }
                }
            }
            if ((u32)(*fpos) + feat_inc > 0xFFFFU) *fpos = 0xFFFFU;
            else *fpos = (u16)(*fpos + feat_inc);
            local_cnt = 0;
            has_urange = false;
            break;
        }

        case 0x90: /* Output */
            local_cnt = 0;
            has_urange = false;
            break;

        default:
            break;
        }
    }

    /* Prefer a Precision Touchpad candidate (tip + X + Y), then any X + Y pointer */
    i32 best = -1;
    for (u32 ci = 0; ci < cand_cnt; ci++) {
        if (!cand_is_complete(&cands[ci])) continue;
        if (cands[ci].is_touchpad || cands[ci].tip.present) {
            best = (i32)ci;
            break;
        }
        if (best < 0) best = (i32)ci;
    }
    if (best < 0) return false;

    *primary = cands[best];
    primary->valid = true;
    primary->has_report_id = any_report_id;
    if (seen_touchpad_usage && primary->is_abs) primary->is_touchpad = true;
    if (input_mode_rid != 0) {
        primary->input_mode_report_id = input_mode_rid;
        primary->input_mode_len = input_mode_len;
    }

    if (alt_mouse) {
        for (u32 ci = 0; ci < cand_cnt; ci++) {
            if ((i32)ci == best || !cand_is_complete(&cands[ci])) continue;
            if (!cands[ci].is_abs && !cands[ci].is_touchpad && !cands[ci].tip.present &&
                cands[ci].report_id != primary->report_id) {
                *alt_mouse = cands[ci];
                alt_mouse->valid = true;
                alt_mouse->has_report_id = any_report_id;
                break;
            }
        }
    }
    return true;
}

bool hid_parse_descriptor(const u8 *desc, usize len, HidPointerLayout *out) {
    return hid_parse_descriptor_ex(desc, len, out, NULL);
}

static i32 extract_field(const u8 *buf, usize len, const HidField *f) {
    if (!f->present || f->bit_size == 0 || f->bit_size > 32) return 0;
    u32 val = 0;
    for (u8 b = 0; b < f->bit_size; b++) {
        u32 bit = (u32)f->bit_off + (u32)b;
        u32 byte_idx = bit >> 3;
        if (byte_idx >= len) break;
        if ((buf[byte_idx] >> (bit & 7)) & 1U) {
            val |= (1U << b);
        }
    }
    if (f->is_signed && f->bit_size < 32) {
        u32 sign = 1U << (f->bit_size - 1);
        if (val & sign) val |= ~(sign - 1U);
    }
    return (i32)val;
}

void hid_process_pointer_report(HidPointerState *st, const u8 *buf, usize len) {
    if (!st || !buf || len == 0) return;

    const HidPointerLayout *L = NULL;
    if (st->layout.valid && (!st->layout.has_report_id || buf[0] == st->layout.report_id)) {
        L = &st->layout;
    } else if (st->has_alt && st->alt_layout.valid &&
               (!st->alt_layout.has_report_id || buf[0] == st->alt_layout.report_id)) {
        L = &st->alt_layout;
    } else {
        return;
    }

    const u8 *payload = buf;
    usize plen = len;
    if (L->has_report_id) {
        if (len < 2) return;
        payload = buf + 1;
        plen = len - 1;
    }

    st->rx_packets++;

    u32 btns = 0;
    if (L->click_btn.present && extract_field(payload, plen, &L->click_btn)) btns |= OLIVE_BTN_LEFT;
    if (L->buttons.present) {
        u32 raw_b = (u32)extract_field(payload, plen, &L->buttons);
        if (raw_b & 1U) btns |= OLIVE_BTN_LEFT;
        if (raw_b & 2U) btns |= OLIVE_BTN_RIGHT;
        if (raw_b & 4U) btns |= OLIVE_BTN_MIDDLE;
    }

    if (!L->is_abs) {
        i32 dx = extract_field(payload, plen, &L->x);
        i32 dy = extract_field(payload, plen, &L->y);
        i32 wheel = L->wheel.present ? extract_field(payload, plen, &L->wheel) : 0;
        st->prev_btns = btns;
        input_push_rel(dx, dy, wheel, btns);
        return;
    }

    u32 scr_w = 1280, scr_h = 800;
    input_screen_size(&scr_w, &scr_h);
    if (scr_w == 0) scr_w = 1280;
    if (scr_h == 0) scr_h = 800;
    if (scr_w > 65535U) scr_w = 65535U;
    if (scr_h > 65535U) scr_h = 65535U;

    i32 x = extract_field(payload, plen, &L->x);
    i32 y = extract_field(payload, plen, &L->y);
    i32 min_x = L->x.log_min;
    i32 min_y = L->y.log_min;
    i64 span_x = (i64)L->x.log_max - (i64)L->x.log_min;
    i64 span_y = (i64)L->y.log_max - (i64)L->y.log_min;
    if (span_x <= 0) span_x = 1280;
    if (span_y <= 0) span_y = 800;

    /* Absolute pointer without Tip Switch (e.g. QEMU usb-tablet / touchscreen digitizer) */
    if (!L->tip.present) {
        i64 sw = (i64)(scr_w - 1U);
        i64 sh = (i64)(scr_h - 1U);
        i64 sx64 = (((i64)x - (i64)min_x) * sw) / span_x;
        i64 sy64 = (((i64)y - (i64)min_y) * sh) / span_y;
        if (sx64 < 0) sx64 = 0; else if (sx64 > sw) sx64 = sw;
        if (sy64 < 0) sy64 = 0; else if (sy64 > sh) sy64 = sh;
        st->prev_btns = btns;
        input_push_abs((i32)sx64, (i32)sy64, btns);
        return;
    }

    /* Precision Touchpad with Tip Switch */
    bool tip = extract_field(payload, plen, &L->tip) != 0;
    i32 contacts = L->contact_count.present ? extract_field(payload, plen, &L->contact_count) : (tip ? 1 : 0);

    if (tip) {
        if (!st->touch_down) {
            st->touch_down = true;
            st->scrolling = (contacts >= 2);
            st->last_x = st->start_x = x;
            st->last_y = st->start_y = y;
            st->acc_x = 0;
            st->acc_y = 0;
            st->touch_start_ns = timer_now_ns();
            if (btns != st->prev_btns) {
                st->prev_btns = btns;
                input_push_rel(0, 0, 0, btns);
            }
        } else {
            i64 raw_dx = (i64)x - (i64)st->last_x;
            i64 raw_dy = (i64)y - (i64)st->last_y;
            st->last_x = x;
            st->last_y = y;
            if (contacts >= 2) {
                st->scrolling = true;
                i64 scroll64 = (-raw_dy * 12LL) / span_y;
                if (scroll64 > 127) scroll64 = 127; else if (scroll64 < -127) scroll64 = -127;
                i32 scroll = (i32)scroll64;
                if (scroll != 0) input_push_rel(0, 0, scroll, btns);
            } else {
                i64 nx = st->acc_x + raw_dx * (i64)scr_w;
                i64 ny = st->acc_y + raw_dy * (i64)scr_h;
                i64 dx64 = nx / span_x;
                i64 dy64 = ny / span_y;
                st->acc_x = nx % span_x;
                st->acc_y = ny % span_y;
                if (dx64 > 32767) dx64 = 32767; else if (dx64 < -32767) dx64 = -32767;
                if (dy64 > 32767) dy64 = 32767; else if (dy64 < -32767) dy64 = -32767;
                i32 dx = (i32)dx64;
                i32 dy = (i32)dy64;
                bool btn_changed = (btns != st->prev_btns);
                st->prev_btns = btns;
                if (dx != 0 || dy != 0 || btn_changed) {
                    input_push_rel(dx, dy, 0, btns);
                }
            }
        }
    } else if (st->touch_down) {
        bool was_scroll = st->scrolling;
        st->touch_down = false;
        st->scrolling = false;
        u64 dur_ms = (timer_now_ns() - st->touch_start_ns) / 1000000ULL;
        i64 mdx = (i64)st->last_x - (i64)st->start_x; if (mdx < 0) mdx = -mdx;
        i64 mdy = (i64)st->last_y - (i64)st->start_y; if (mdy < 0) mdy = -mdy;
        i64 thr_x = span_x / 50; if (thr_x < 12) thr_x = 12;
        i64 thr_y = span_y / 50; if (thr_y < 12) thr_y = 12;
        if (!was_scroll && dur_ms < 200 && mdx < thr_x && mdy < thr_y && btns == 0) {
            /* Tap-to-click */
            input_push_rel(0, 0, 0, OLIVE_BTN_LEFT);
            input_push_rel(0, 0, 0, 0);
        } else if (btns != st->prev_btns) {
            st->prev_btns = btns;
            input_push_rel(0, 0, 0, btns);
        }
    } else if (btns != st->prev_btns) {
        st->prev_btns = btns;
        input_push_rel(0, 0, 0, btns);
    }
}

bool hid_parse_selftest(void) {
    /* Test 1: Standard 4-byte Relative Mouse with Wheel */
    static const u8 mouse_desc[] = {
        0x05, 0x01, /* Usage Page (Generic Desktop) */
        0x09, 0x02, /* Usage (Mouse) */
        0xA1, 0x01, /* Collection (Application) */
        0x05, 0x09, /*   Usage Page (Button) */
        0x19, 0x01, 0x29, 0x03,
        0x15, 0x00, 0x25, 0x01,
        0x95, 0x03, 0x75, 0x01, 0x81, 0x02, /* 3 buttons */
        0x95, 0x01, 0x75, 0x05, 0x81, 0x03, /* 5 pad */
        0x05, 0x01, /*   Usage Page (Generic Desktop) */
        0x09, 0x30, 0x09, 0x31, 0x09, 0x38, /* X, Y, Wheel */
        0x15, 0x81, 0x25, 0x7F,
        0x75, 0x08, 0x95, 0x03, 0x81, 0x06, /* 3x s8 relative */
        0xC0,
    };
    HidPointerLayout ml;
    if (!hid_parse_descriptor(mouse_desc, sizeof(mouse_desc), &ml)) return false;
    if (ml.is_abs || ml.has_report_id || !ml.x.present || !ml.y.present || !ml.wheel.present) return false;
    if (ml.x.bit_off != 8 || ml.y.bit_off != 16 || ml.wheel.bit_off != 24) return false;

    /* Test 2: Windows Precision Touchpad (Report ID 4, Tip, 16-bit X/Y, Contact Count, Button, Input Mode ID 3) */
    static const u8 ptp_desc[] = {
        0x05, 0x0D, /* Usage Page (Digitizer) */
        0x09, 0x05, /* Usage (Touch Pad) */
        0xA1, 0x01, /* Collection (Application) */
        0x85, 0x04, /*   Report ID (4) */
        0x09, 0x42, /*   Usage (Tip Switch) */
        0x15, 0x00, 0x25, 0x01,
        0x75, 0x01, 0x95, 0x01, 0x81, 0x02,
        0x95, 0x07, 0x81, 0x03, /* 7 pad */
        0x05, 0x01, /*   Usage Page (Generic Desktop) */
        0x09, 0x30, /*   Usage (X) */
        0x15, 0x00, 0x26, 0x80, 0x0C, /* Logical Max 3200 */
        0x75, 0x10, 0x95, 0x01, 0x81, 0x02,
        0x09, 0x31, /*   Usage (Y) */
        0x15, 0x00, 0x26, 0x08, 0x07, /* Logical Max 1800 */
        0x75, 0x10, 0x95, 0x01, 0x81, 0x02,
        0x05, 0x0D, /*   Usage Page (Digitizer) */
        0x09, 0x54, /*   Usage (Contact Count) */
        0x15, 0x00, 0x25, 0x05,
        0x75, 0x08, 0x95, 0x01, 0x81, 0x02,
        0x05, 0x09, /*   Usage Page (Button) */
        0x09, 0x01, 0x15, 0x00, 0x25, 0x01,
        0x75, 0x01, 0x95, 0x01, 0x81, 0x02,
        0x95, 0x07, 0x81, 0x03,
        0x05, 0x0D, /*   Feature: Input Mode (Report ID 3) */
        0x85, 0x03,
        0x09, 0x52,
        0x15, 0x00, 0x25, 0x0A,
        0x75, 0x08, 0x95, 0x01, 0xB1, 0x02,
        0xC0,
    };
    HidPointerLayout pl;
    if (!hid_parse_descriptor(ptp_desc, sizeof(ptp_desc), &pl)) return false;
    if (!pl.is_abs || !pl.has_report_id || pl.report_id != 4) return false;
    if (!pl.tip.present || pl.x.log_max != 3200 || pl.y.log_max != 1800) return false;
    if (!pl.contact_count.present || !pl.click_btn.present) return false;
    if (pl.input_mode_report_id != 3 || pl.input_mode_len != 1) return false;

    /* Test 3: Dual-collection Mouse (Report ID 1) + Precision Touchpad (Report ID 4) */
    static const u8 dual_desc[] = {
        0x05, 0x01, 0x09, 0x02, 0xA1, 0x01,
        0x85, 0x01, /* Report ID 1: Relative Mouse */
        0x05, 0x09, 0x19, 0x01, 0x29, 0x03, 0x15, 0x00, 0x25, 0x01,
        0x95, 0x03, 0x75, 0x01, 0x81, 0x02,
        0x95, 0x01, 0x75, 0x05, 0x81, 0x03,
        0x05, 0x01, 0x09, 0x30, 0x09, 0x31, 0x15, 0x81, 0x25, 0x7F,
        0x75, 0x08, 0x95, 0x02, 0x81, 0x06,
        0xC0,
        0x05, 0x0D, 0x09, 0x05, 0xA1, 0x01,
        0x85, 0x04, /* Report ID 4: Precision Touchpad */
        0x09, 0x42, 0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x01, 0x81, 0x02,
        0x95, 0x07, 0x81, 0x03,
        0x05, 0x01, 0x09, 0x30, 0x15, 0x00, 0x26, 0x80, 0x0C, 0x75, 0x10, 0x95, 0x01, 0x81, 0x02,
        0x09, 0x31, 0x15, 0x00, 0x26, 0x08, 0x07, 0x75, 0x10, 0x95, 0x01, 0x81, 0x02,
        0x05, 0x0D, 0x09, 0x54, 0x15, 0x00, 0x25, 0x05, 0x75, 0x08, 0x95, 0x01, 0x81, 0x02,
        0xC0,
    };
    HidPointerLayout dp, dm;
    if (!hid_parse_descriptor_ex(dual_desc, sizeof(dual_desc), &dp, &dm)) return false;
    if (!dp.valid || !dp.is_touchpad || dp.report_id != 4) return false;
    if (!dm.valid || dm.is_abs || dm.report_id != 1 || !dm.x.present || !dm.y.present) return false;
    return true;
}
