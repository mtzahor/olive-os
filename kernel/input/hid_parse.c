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
    u8 cur_slot[MAX_REPORT_IDS];
    u32 cand_cnt = 0;
    memset(cands, 0, sizeof(cands));
    memset(cur_slot, 0, sizeof(cur_slot));

    u8  input_mode_rid = 0;
    u8  input_mode_len = 0;
    bool seen_digitizer_page = false;
    bool seen_touchpad_usage = false;
    bool seen_finger_usage = false;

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
            if (gs.usage_page == 0x0D && u == 0x22) seen_finger_usage = true;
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
            if (seen_finger_usage) {
                for (u32 ci = 0; ci < cand_cnt; ci++) {
                    if (cands[ci].report_id == gs.report_id && cur_slot[ci] < HID_MAX_CONTACTS) {
                        HidContactSlot *sl = &cands[ci].slots[cur_slot[ci]];
                        if (sl->tip.present || sl->x.present || sl->y.present) {
                            cur_slot[ci]++;
                        }
                        break;
                    }
                }
                seen_finger_usage = false;
            }
            local_cnt = 0;
            has_urange = false;
            break;
        case 0xC0: /* End Collection */
            seen_finger_usage = false;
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
            u32 cand_idx = 0;
            for (u32 ci = 0; ci < cand_cnt; ci++) {
                if (cands[ci].report_id == gs.report_id) {
                    cand = &cands[ci];
                    cand_idx = ci;
                    break;
                }
            }
            if (!cand && cand_cnt < MAX_REPORT_IDS) {
                cand_idx = cand_cnt++;
                cand = &cands[cand_idx];
                memset(cand, 0, sizeof(*cand));
                cand->report_id = gs.report_id;
                cur_slot[cand_idx] = 0;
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
                            if (u == 0x30) {
                                u8 sidx = cur_slot[cand_idx];
                                if (sidx < HID_MAX_CONTACTS && cand->slots[sidx].x.present) {
                                    cur_slot[cand_idx]++;
                                    sidx = cur_slot[cand_idx];
                                }
                                if (sidx < HID_MAX_CONTACTS) {
                                    cand->slots[sidx].x = (HidField){ true, is_signed, foff, (u8)gs.report_size, gs.log_min, gs.log_max };
                                    if (sidx == 0) cand->x = cand->slots[0].x;
                                }
                                cand->is_abs = !is_rel;
                            } else if (u == 0x31) {
                                u8 sidx = cur_slot[cand_idx];
                                if (sidx < HID_MAX_CONTACTS && cand->slots[sidx].y.present) {
                                    cur_slot[cand_idx]++;
                                    sidx = cur_slot[cand_idx];
                                }
                                if (sidx < HID_MAX_CONTACTS) {
                                    cand->slots[sidx].y = (HidField){ true, is_signed, foff, (u8)gs.report_size, gs.log_min, gs.log_max };
                                    if (sidx == 0) cand->y = cand->slots[0].y;
                                }
                                cand->is_abs = !is_rel;
                            } else if (u == 0x38 && !cand->wheel.present) {
                                cand->wheel = (HidField){ true, true, foff, (u8)gs.report_size, gs.log_min, gs.log_max };
                            }
                        } else if (gs.usage_page == 0x0D) {
                            if (u == 0x42) {
                                u8 sidx = cur_slot[cand_idx];
                                if (sidx < HID_MAX_CONTACTS && cand->slots[sidx].tip.present) {
                                    cur_slot[cand_idx]++;
                                    sidx = cur_slot[cand_idx];
                                }
                                if (sidx < HID_MAX_CONTACTS) {
                                    cand->slots[sidx].tip = (HidField){ true, false, foff, (u8)gs.report_size, gs.log_min, gs.log_max };
                                    if (sidx == 0) cand->tip = cand->slots[0].tip;
                                }
                                cand->is_touchpad = true;
                            } else if (u == 0x47) {
                                u8 sidx = cur_slot[cand_idx];
                                if (sidx < HID_MAX_CONTACTS && cand->slots[sidx].confidence.present) {
                                    cur_slot[cand_idx]++;
                                    sidx = cur_slot[cand_idx];
                                }
                                if (sidx < HID_MAX_CONTACTS) {
                                    cand->slots[sidx].confidence = (HidField){ true, false, foff, (u8)gs.report_size, gs.log_min, gs.log_max };
                                }
                                cand->is_touchpad = true;
                            } else if (u == 0x51) {
                                u8 sidx = cur_slot[cand_idx];
                                if (sidx < HID_MAX_CONTACTS && cand->slots[sidx].contact_id.present) {
                                    cur_slot[cand_idx]++;
                                    sidx = cur_slot[cand_idx];
                                }
                                if (sidx < HID_MAX_CONTACTS) {
                                    cand->slots[sidx].contact_id = (HidField){ true, false, foff, (u8)gs.report_size, gs.log_min, gs.log_max };
                                }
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

    /* Compute contiguous valid slot counts for each candidate */
    for (u32 ci = 0; ci < cand_cnt; ci++) {
        u8 sc = 0;
        for (u8 s = 0; s < HID_MAX_CONTACTS; s++) {
            if (cands[ci].slots[s].x.present && cands[ci].slots[s].y.present) sc++;
            else break;
        }
        if (sc == 0 && cands[ci].x.present && cands[ci].y.present) sc = 1;
        cands[ci].slot_count = sc;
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

bool hid_state_needs_more_packets(const HidPointerState *st) {
    return st && st->frame_expected > 0 && st->frame_seen < st->frame_expected;
}

static void hid_process_ptp_frame(HidPointerState *st,
                                  const HidTouchContact *contacts, u8 active_cnt,
                                  u8 reported_cc, u32 raw_btns, bool click_pressed,
                                  u32 scr_w, u32 scr_h, i64 span_x, i64 span_y) {
    u8 effective_cc = (reported_cc > active_cnt) ? reported_cc : active_cnt;
    u32 btns = raw_btns;
    if (click_pressed) {
        btns |= (effective_cc >= 2) ? OLIVE_BTN_RIGHT : OLIVE_BTN_LEFT;
    }

    if (active_cnt == 0) {
        if (st->touch_down) {
            bool was_scroll = st->scroll_active;
            u8 max_cc = st->max_contacts_seen;
            u64 dur_ms = (timer_now_ns() - st->touch_start_ns) / 1000000ULL;
            i64 mdx = 0, mdy = 0;
            if (max_cc >= 2) {
                mdx = (i64)st->scroll_last_x - (i64)st->scroll_start_x;
                mdy = (i64)st->scroll_last_y - (i64)st->scroll_start_y;
            } else {
                mdx = (i64)st->last_x - (i64)st->start_x;
                mdy = (i64)st->last_y - (i64)st->start_y;
            }
            if (mdx < 0) mdx = -mdx;
            if (mdy < 0) mdy = -mdy;
            i64 thr_x = span_x / 50; if (thr_x < 12) thr_x = 12;
            i64 thr_y = span_y / 50; if (thr_y < 12) thr_y = 12;

            st->touch_down = false;
            st->scrolling = false;
            st->two_finger_down = false;
            st->scroll_active = false;
            st->max_contacts_seen = 0;
            st->scroll_acc_x = 0;
            st->scroll_acc_y = 0;
            st->acc_x = 0;
            st->acc_y = 0;
            st->prev_contact_cnt = 0;

            if (!was_scroll && dur_ms < 220 && mdx < thr_x && mdy < thr_y && btns == 0) {
                u32 tap_btn = (max_cc == 2) ? OLIVE_BTN_RIGHT : OLIVE_BTN_LEFT;
                st->prev_btns = 0;
                input_push_rel(0, 0, 0, tap_btn);
                input_push_rel(0, 0, 0, 0);
            } else if (btns != st->prev_btns) {
                st->prev_btns = btns;
                input_push_rel(0, 0, 0, btns);
            }
        } else if (btns != st->prev_btns) {
            st->prev_btns = btns;
            input_push_rel(0, 0, 0, btns);
        }
        return;
    }

    if (effective_cc >= 2) {
        i64 sum_x = 0, sum_y = 0;
        for (u8 i = 0; i < active_cnt; i++) {
            sum_x += (i64)contacts[i].x;
            sum_y += (i64)contacts[i].y;
        }
        i32 cx = (i32)(sum_x / (i64)active_cnt);
        i32 cy = (i32)(sum_y / (i64)active_cnt);

        if (!st->touch_down) {
            st->touch_down = true;
            st->touch_start_ns = timer_now_ns();
        }
        st->scrolling = true;
        if (effective_cc > st->max_contacts_seen) st->max_contacts_seen = effective_cc;

        if (!st->two_finger_down) {
            st->two_finger_down = true;
            st->scroll_start_x = st->scroll_last_x = cx;
            st->scroll_start_y = st->scroll_last_y = cy;
            st->scroll_acc_x = 0;
            st->scroll_acc_y = 0;
            st->acc_x = 0;
            st->acc_y = 0;
            if (btns != st->prev_btns) {
                st->prev_btns = btns;
                input_push_rel(0, 0, 0, btns);
            }
        } else {
            /* Match active contacts by ID against previous frame when possible */
            i64 match_dx = 0, match_dy = 0;
            u8 matched = 0;
            for (u8 i = 0; i < active_cnt; i++) {
                for (u8 j = 0; j < st->prev_contact_cnt; j++) {
                    if (contacts[i].id == st->prev_contacts[j].id) {
                        match_dx += (i64)contacts[i].x - (i64)st->prev_contacts[j].x;
                        match_dy += (i64)contacts[i].y - (i64)st->prev_contacts[j].y;
                        matched++;
                        break;
                    }
                }
            }
            i64 raw_dx, raw_dy;
            if (matched >= 2) {
                raw_dx = match_dx / (i64)matched;
                raw_dy = match_dy / (i64)matched;
            } else {
                raw_dx = (i64)cx - (i64)st->scroll_last_x;
                raw_dy = (i64)cy - (i64)st->scroll_last_y;
            }
            (void)raw_dx;
            st->scroll_last_x = cx;
            st->scroll_last_y = cy;

            i64 abs_dy = raw_dy < 0 ? -raw_dy : raw_dy;
            if (abs_dy <= span_y / 3) {
                i64 dz_y = span_y / 80;
                if (dz_y < 8) dz_y = 8;
                i64 total_dy = (i64)cy - (i64)st->scroll_start_y;
                if (total_dy < 0) total_dy = -total_dy;
                if (!st->scroll_active && total_dy >= dz_y) {
                    st->scroll_active = true;
                }
                if (st->scroll_active) {
                    i64 ny = st->scroll_acc_y + (-raw_dy) * 36LL;
                    i64 scroll64 = ny / span_y;
                    st->scroll_acc_y = ny % span_y;
                    if (scroll64 > 127) scroll64 = 127;
                    else if (scroll64 < -127) scroll64 = -127;
                    i32 scroll = (i32)scroll64;
                    bool btn_changed = (btns != st->prev_btns);
                    st->prev_btns = btns;
                    if (scroll != 0 || btn_changed) {
                        input_push_rel(0, 0, scroll, btns);
                    }
                } else if (btns != st->prev_btns) {
                    st->prev_btns = btns;
                    input_push_rel(0, 0, 0, btns);
                }
            } else if (btns != st->prev_btns) {
                st->prev_btns = btns;
                input_push_rel(0, 0, 0, btns);
            }
        }

        st->prev_contact_cnt = active_cnt;
        for (u8 i = 0; i < active_cnt; i++) st->prev_contacts[i] = contacts[i];
        return;
    }

    /* Single active finger */
    const HidTouchContact *c0 = &contacts[0];
    if (st->scrolling) {
        /* Post-scroll cursor lockout: keep cursor steady while lifting after a 2-finger swipe */
        st->two_finger_down = false;
        if (btns != st->prev_btns) {
            st->prev_btns = btns;
            input_push_rel(0, 0, 0, btns);
        }
        st->prev_contact_cnt = 1;
        st->prev_contacts[0] = *c0;
        return;
    }

    if (!st->touch_down) {
        st->touch_down = true;
        st->scrolling = false;
        st->two_finger_down = false;
        st->scroll_active = false;
        st->max_contacts_seen = 1;
        st->last_x = st->start_x = c0->x;
        st->last_y = st->start_y = c0->y;
        st->acc_x = 0;
        st->acc_y = 0;
        st->touch_start_ns = timer_now_ns();
        if (btns != st->prev_btns) {
            st->prev_btns = btns;
            input_push_rel(0, 0, 0, btns);
        }
    } else {
        bool same_id = (st->prev_contact_cnt == 0) || (st->prev_contacts[0].id == c0->id);
        i64 raw_dx = (i64)c0->x - (i64)st->last_x;
        i64 raw_dy = (i64)c0->y - (i64)st->last_y;
        st->last_x = c0->x;
        st->last_y = c0->y;
        i64 adx = raw_dx < 0 ? -raw_dx : raw_dx;
        i64 ady = raw_dy < 0 ? -raw_dy : raw_dy;
        if (!same_id || adx > span_x / 3 || ady > span_y / 3) {
            st->acc_x = 0;
            st->acc_y = 0;
            if (btns != st->prev_btns) {
                st->prev_btns = btns;
                input_push_rel(0, 0, 0, btns);
            }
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
    st->prev_contact_cnt = 1;
    st->prev_contacts[0] = *c0;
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

    bool click_pressed = L->click_btn.present && (extract_field(payload, plen, &L->click_btn) != 0);
    u32 raw_btns = 0;
    if (L->buttons.present) {
        u32 raw_b = (u32)extract_field(payload, plen, &L->buttons);
        if (raw_b & 1U) raw_btns |= OLIVE_BTN_LEFT;
        if (raw_b & 2U) raw_btns |= OLIVE_BTN_RIGHT;
        if (raw_b & 4U) raw_btns |= OLIVE_BTN_MIDDLE;
    }

    if (!L->is_abs) {
        u32 btns = raw_btns | (click_pressed ? OLIVE_BTN_LEFT : 0U);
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

    i32 min_x = L->x.log_min;
    i32 min_y = L->y.log_min;
    i64 span_x = (i64)L->x.log_max - (i64)L->x.log_min;
    i64 span_y = (i64)L->y.log_max - (i64)L->y.log_min;
    if (span_x <= 0) span_x = 1280;
    if (span_y <= 0) span_y = 800;

    /* Absolute pointer without Tip Switch (e.g. QEMU usb-tablet / touchscreen digitizer) */
    if (!L->tip.present) {
        u32 btns = raw_btns | (click_pressed ? OLIVE_BTN_LEFT : 0U);
        i32 x = extract_field(payload, plen, &L->x);
        i32 y = extract_field(payload, plen, &L->y);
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

    /* Precision Touchpad: assemble Parallel & Hybrid multi-contact frames */
    u64 now_ns = timer_now_ns();
    if (st->frame_expected > 0 && now_ns - st->frame_start_ns > 50000000ULL) {
        st->frame_expected = 0;
        st->frame_seen = 0;
        st->frame_active_cnt = 0;
        st->frame_reported_cc = 0;
    }

    bool is_lift_frame = false;
    if (L->contact_count.present) {
        i32 cc_raw = extract_field(payload, plen, &L->contact_count);
        if (cc_raw < 0) cc_raw = 0;
        if (cc_raw > 0) {
            if (st->frame_expected > 0 && st->frame_seen > 0) {
                HidTouchContact tmp[HID_MAX_CONTACTS];
                u8 tac = st->frame_active_cnt;
                u8 trc = st->frame_reported_cc;
                for (u8 i = 0; i < tac; i++) tmp[i] = st->frame_contacts[i];
                st->frame_expected = 0;
                st->frame_seen = 0;
                st->frame_active_cnt = 0;
                st->frame_reported_cc = 0;
                hid_process_ptp_frame(st, tmp, tac, trc, raw_btns, click_pressed,
                                      scr_w, scr_h, span_x, span_y);
            }
            st->frame_expected = (u8)(cc_raw > HID_MAX_CONTACTS ? HID_MAX_CONTACTS : cc_raw);
            st->frame_reported_cc = (u8)(cc_raw > 255 ? 255 : cc_raw);
            st->frame_seen = 0;
            st->frame_active_cnt = 0;
            st->frame_start_ns = now_ns;
        } else {
            if (st->frame_expected > 0 && st->frame_seen < st->frame_expected) {
                /* Hybrid continuation packet */
            } else {
                st->frame_expected = 0;
                st->frame_seen = 0;
                st->frame_active_cnt = 0;
                st->frame_reported_cc = 0;
                is_lift_frame = true;
            }
        }
    } else {
        st->frame_expected = 0;
        st->frame_seen = 0;
        st->frame_active_cnt = 0;
        st->frame_reported_cc = 0;
    }

    u8 nslots = L->slot_count > 0 ? L->slot_count : 1U;
    if (nslots > HID_MAX_CONTACTS) nslots = HID_MAX_CONTACTS;

    if (!is_lift_frame) {
        for (u8 s = 0; s < nslots; s++) {
            if (st->frame_expected > 0 && st->frame_seen >= st->frame_expected) break;
            const HidContactSlot *sl = &L->slots[s];
            const HidField *fx = sl->x.present ? &sl->x : &L->x;
            const HidField *fy = sl->y.present ? &sl->y : &L->y;
            const HidField *ft = sl->tip.present ? &sl->tip : &L->tip;
            if (st->frame_expected > 0) st->frame_seen++;

            bool tip = ft->present ? (extract_field(payload, plen, ft) != 0) : false;
            bool conf_ok = sl->confidence.present ? (extract_field(payload, plen, &sl->confidence) != 0) : true;
            if (tip && conf_ok && st->frame_active_cnt < HID_MAX_CONTACTS) {
                HidTouchContact *tc = &st->frame_contacts[st->frame_active_cnt++];
                tc->id = sl->contact_id.present ? (u16)extract_field(payload, plen, &sl->contact_id) : (u16)s;
                tc->x = extract_field(payload, plen, fx);
                tc->y = extract_field(payload, plen, fy);
                tc->active = true;
            }
        }
    }

    if (st->frame_expected > 0 && st->frame_seen < st->frame_expected) {
        return; /* Wait for Hybrid PTP continuation packet */
    }

    HidTouchContact done_c[HID_MAX_CONTACTS];
    u8 done_cnt = st->frame_active_cnt;
    u8 done_cc = st->frame_reported_cc;
    for (u8 i = 0; i < done_cnt; i++) done_c[i] = st->frame_contacts[i];
    st->frame_expected = 0;
    st->frame_seen = 0;
    st->frame_active_cnt = 0;
    st->frame_reported_cc = 0;

    hid_process_ptp_frame(st, done_c, done_cnt, done_cc, raw_btns, click_pressed,
                          scr_w, scr_h, span_x, span_y);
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

    /* Test 4: 2-slot Parallel PTP descriptor + slow 2-finger swipe + post-scroll lift lockout */
    static const u8 par_desc[] = {
        0x05, 0x0D, 0x09, 0x05, 0xA1, 0x01, /* Touch Pad */
        0x85, 0x04,                         /* Report ID 4 */
        /* Slot 0 */
        0x05, 0x0D, 0x09, 0x22, 0xA1, 0x02, /* Finger */
        0x09, 0x47, 0x09, 0x42,             /* Confidence, Tip */
        0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x02, 0x81, 0x02,
        0x09, 0x51, 0x75, 0x06, 0x95, 0x01, 0x25, 0x1F, 0x81, 0x02, /* Contact ID */
        0x05, 0x01, 0x09, 0x30, 0x15, 0x00, 0x26, 0x80, 0x0C, 0x75, 0x10, 0x95, 0x01, 0x81, 0x02,
        0x09, 0x31, 0x15, 0x00, 0x26, 0x08, 0x07, 0x75, 0x10, 0x95, 0x01, 0x81, 0x02,
        0xC0,
        /* Slot 1 */
        0x05, 0x0D, 0x09, 0x22, 0xA1, 0x02, /* Finger */
        0x09, 0x47, 0x09, 0x42,
        0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x02, 0x81, 0x02,
        0x09, 0x51, 0x75, 0x06, 0x95, 0x01, 0x25, 0x1F, 0x81, 0x02,
        0x05, 0x01, 0x09, 0x30, 0x15, 0x00, 0x26, 0x80, 0x0C, 0x75, 0x10, 0x95, 0x01, 0x81, 0x02,
        0x09, 0x31, 0x15, 0x00, 0x26, 0x08, 0x07, 0x75, 0x10, 0x95, 0x01, 0x81, 0x02,
        0xC0,
        0x05, 0x0D, 0x09, 0x54, 0x15, 0x00, 0x25, 0x05, 0x75, 0x08, 0x95, 0x01, 0x81, 0x02, /* Contact Count */
        0x05, 0x09, 0x09, 0x01, 0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x01, 0x81, 0x02, /* ClickBtn */
        0x95, 0x07, 0x81, 0x03,
        0xC0,
    };
    HidPointerState pst;
    memset(&pst, 0, sizeof(pst));
    if (!hid_parse_descriptor(par_desc, sizeof(par_desc), &pst.layout)) return false;
    if (pst.layout.slot_count != 2 || !pst.layout.slots[0].confidence.present ||
        !pst.layout.slots[1].contact_id.present) return false;

    input_init(1280, 800);
    for (int step = 0; step < 10; step++) {
        u16 y0 = (u16)(400 + step * 25);
        u16 y1 = (u16)(420 + step * 25);
        u8 pkt[13] = {
            4,
            (u8)(0x03U | (0U << 2)), 0xE8, 0x03, (u8)(y0 & 0xFF), (u8)(y0 >> 8),
            (u8)(0x03U | (1U << 2)), 0xDC, 0x05, (u8)(y1 & 0xFF), (u8)(y1 >> 8),
            2, 0
        };
        hid_process_pointer_report(&pst, pkt, sizeof(pkt));
    }
    u64 m0 = 0, s0 = 0, b0 = 0;
    input_event_counts(&m0, &s0, &b0);
    if (s0 == 0 || m0 != 0) { input_init(1280, 800); return false; }

    /* Lift finger 0 while finger 1 moves: post-scroll lockout must emit zero moves */
    {
        u8 pkt_lift1[13] = {
            4,
            (u8)(0x03U | (1U << 2)), 0xDC, 0x05, 0xBC, 0x02,
            0x00, 0, 0, 0, 0,
            1, 0
        };
        hid_process_pointer_report(&pst, pkt_lift1, sizeof(pkt_lift1));
        u64 m1 = 0, s1 = 0, b1 = 0;
        input_event_counts(&m1, &s1, &b1);
        if (m1 != 0) { input_init(1280, 800); return false; }
        u8 pkt_lift0[13] = { 4, 0,0,0,0,0, 0,0,0,0,0, 0, 0 };
        hid_process_pointer_report(&pst, pkt_lift0, sizeof(pkt_lift0));
    }

    /* Test 5: Hybrid PTP (1 slot per packet, CC=2 then CC=0 continuation) */
    static const u8 hyb_desc[] = {
        0x05, 0x0D, 0x09, 0x05, 0xA1, 0x01,
        0x85, 0x04,
        0x05, 0x0D, 0x09, 0x22, 0xA1, 0x02,
        0x09, 0x47, 0x09, 0x42,
        0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x02, 0x81, 0x02,
        0x09, 0x51, 0x75, 0x06, 0x95, 0x01, 0x25, 0x1F, 0x81, 0x02,
        0x05, 0x01, 0x09, 0x30, 0x15, 0x00, 0x26, 0x80, 0x0C, 0x75, 0x10, 0x95, 0x01, 0x81, 0x02,
        0x09, 0x31, 0x15, 0x00, 0x26, 0x08, 0x07, 0x75, 0x10, 0x95, 0x01, 0x81, 0x02,
        0xC0,
        0x05, 0x0D, 0x09, 0x54, 0x15, 0x00, 0x25, 0x05, 0x75, 0x08, 0x95, 0x01, 0x81, 0x02,
        0xC0,
    };
    memset(&pst, 0, sizeof(pst));
    if (!hid_parse_descriptor(hyb_desc, sizeof(hyb_desc), &pst.layout)) return false;
    if (pst.layout.slot_count != 1) return false;

    input_init(1280, 800);
    for (int step = 0; step < 10; step++) {
        u16 y0 = (u16)(400 + step * 25);
        u16 y1 = (u16)(420 + step * 25);
        u8 p1[7] = { 4, (u8)(0x03U | (0U << 2)), 0xE8, 0x03, (u8)(y0 & 0xFF), (u8)(y0 >> 8), 2 };
        u8 p2[7] = { 4, (u8)(0x03U | (1U << 2)), 0xDC, 0x05, (u8)(y1 & 0xFF), (u8)(y1 >> 8), 0 };
        hid_process_pointer_report(&pst, p1, sizeof(p1));
        if (!hid_state_needs_more_packets(&pst)) { input_init(1280, 800); return false; }
        hid_process_pointer_report(&pst, p2, sizeof(p2));
        if (hid_state_needs_more_packets(&pst)) { input_init(1280, 800); return false; }
    }
    u64 hm = 0, hs = 0, hb = 0;
    input_event_counts(&hm, &hs, &hb);
    input_init(1280, 800);
    if (hs == 0 || hm != 0) return false;
    return true;
}
