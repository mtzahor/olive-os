#include "acpi_user.h"
#include "../olive.h"

/* Pure integer freestanding Ring 3 ACPI & AML bytecode parser library.
 * Zero float/SSE, zero libc dependencies, bounded op-budget & scope stack. */

#define UACPI_SCOPE_MAX 24
#define UACPI_OP_BUDGET 2097152U

typedef struct {
    usize end_off;
    i32   dev_idx; /* -1 if non-device scope */
} AmlScope;

static void ua_memset(void *dst, int v, usize n) {
    u8 *p = (u8 *)dst;
    while (n--) *p++ = (u8)v;
}

static void ua_memcpy(void *dst, const void *src, usize n) {
    u8 *d = (u8 *)dst;
    const u8 *s = (const u8 *)src;
    while (n--) *d++ = *s++;
}

static usize ua_strlen(const char *s) {
    usize n = 0;
    while (s[n]) n++;
    return n;
}

static bool ua_eq(const char *a, const char *b) {
    while (*a && *a == *b) { a++; b++; }
    return *a == 0 && *b == 0;
}

static bool ua_eq4(const char a[5], const char *b) {
    return a[0] == b[0] && a[1] == b[1] && a[2] == b[2] && a[3] == b[3] && b[4] == 0;
}

static bool ua_starts(const char *s, const char *pfx) {
    while (*pfx) {
        if (*s++ != *pfx++) return false;
    }
    return true;
}

static void ua_strcpy(char *dst, const char *src, usize cap) {
    if (!cap) return;
    usize i = 0;
    while (src[i] && i + 1 < cap) { dst[i] = src[i]; i++; }
    dst[i] = 0;
}

static void ua_append(char *dst, usize *pos, usize cap, const char *s) {
    if (!dst || !pos || !cap) return;
    while (*s && *pos + 1 < cap) dst[(*pos)++] = *s++;
    dst[*pos] = 0;
}

static void ua_append_ch(char *dst, usize *pos, usize cap, char c) {
    if (!dst || !pos || !cap) return;
    if (*pos + 1 < cap) {
        dst[(*pos)++] = c;
        dst[*pos] = 0;
    }
}

static void ua_append_u64(char *dst, usize *pos, usize cap, u64 v) {
    char tmp[24];
    int n = 0;
    if (v == 0) tmp[n++] = '0';
    else while (v > 0) { tmp[n++] = (char)('0' + (v % 10ULL)); v /= 10ULL; }
    while (n > 0) ua_append_ch(dst, pos, cap, tmp[--n]);
}

static void ua_append_hex(char *dst, usize *pos, usize cap, u64 v, int digits) {
    static const char h[] = "0123456789abcdef";
    for (int i = digits - 1; i >= 0; i--) {
        ua_append_ch(dst, pos, cap, h[(v >> (i * 4)) & 0xFU]);
    }
}

static void ua_pad_to(char *dst, usize *pos, usize cap, usize line_start, usize col) {
    if (*pos > line_start && (*pos - line_start) >= col && *pos + 1 < cap) {
        dst[(*pos)++] = ' ';
    }
    while ((*pos - line_start) < col && *pos + 1 < cap) {
        dst[(*pos)++] = ' ';
    }
    if (*pos < cap) dst[*pos] = 0;
}

void uacpi_decode_eisa_id(u32 eisa, char out[8]) {
    static const char h[] = "0123456789ABCDEF";
    /* Big-endian compressed 3-letter vendor + 4-hex-digit product (ACPI 6.x) */
    u32 b0 = eisa & 0xFFU;
    u32 b1 = (eisa >> 8) & 0xFFU;
    u32 b2 = (eisa >> 16) & 0xFFU;
    u32 b3 = (eisa >> 24) & 0xFFU;

    u32 c1 = (b0 >> 2) & 0x1FU;
    u32 c2 = ((b0 & 0x03U) << 3) | ((b1 >> 5) & 0x07U);
    u32 c3 = b1 & 0x1FU;

    out[0] = (char)('A' + (c1 > 0 && c1 <= 26 ? c1 - 1 : 0));
    out[1] = (char)('A' + (c2 > 0 && c2 <= 26 ? c2 - 1 : 0));
    out[2] = (char)('A' + (c3 > 0 && c3 <= 26 ? c3 - 1 : 0));
    out[3] = h[(b2 >> 4) & 0xFU];
    out[4] = h[b2 & 0xFU];
    out[5] = h[(b3 >> 4) & 0xFU];
    out[6] = h[b3 & 0xFU];
    out[7] = 0;
}

static u32 classify_hid(const char *hid, bool is_tz) {
    if (is_tz) return UACPI_DEV_THERMAL;
    if (ua_eq(hid, "PNP0C0A")) return UACPI_DEV_BATTERY;
    if (ua_eq(hid, "ACPI0003")) return UACPI_DEV_AC;
    if (ua_eq(hid, "PNP0C09")) return UACPI_DEV_EC;
    if (ua_eq(hid, "PNP0C0C")) return UACPI_DEV_PWRBTN;
    if (ua_eq(hid, "PNP0C0E")) return UACPI_DEV_SLPBTN;
    if (ua_eq(hid, "PNP0C0D")) return UACPI_DEV_LID;
    if (ua_eq(hid, "PNP0A03") || ua_eq(hid, "PNP0A08")) return UACPI_DEV_PCI_ROOT;
    if (ua_eq(hid, "PNP0C50") || ua_starts(hid, "ELAN") || ua_starts(hid, "SYNA")) {
        return UACPI_DEV_INPUT_I2C;
    }
    return UACPI_DEV_OTHER;
}

static bool is_name_lead_char(u8 c) {
    return (c >= 'A' && c <= 'Z') || c == '_';
}

static bool is_name_char(u8 c) {
    return (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
}

static bool read_pkg_length(const u8 *aml, usize len, usize *pos, usize *out_pkg_len) {
    if (*pos >= len) return false;
    usize start = *pos;
    u8 lead = aml[(*pos)++];
    u32 extra = (u32)((lead >> 6) & 0x03U);
    if (extra == 0) {
        *out_pkg_len = (usize)(lead & 0x3FU);
        return true;
    }
    if (*pos + extra > len) return false;
    usize val = (usize)(lead & 0x0FU);
    for (u32 i = 0; i < extra; i++) {
        val |= (usize)aml[(*pos)++] << (4U + i * 8U);
    }
    if (val < (*pos - start)) return false;
    *out_pkg_len = val;
    return true;
}

static bool read_name_seg(const u8 *aml, usize len, usize *pos, char seg[5]) {
    if (*pos + 4 > len) return false;
    if (!is_name_lead_char(aml[*pos])) return false;
    for (int i = 1; i < 4; i++) {
        if (!is_name_char(aml[*pos + (usize)i])) return false;
    }
    ua_memcpy(seg, aml + *pos, 4);
    seg[4] = 0;
    *pos += 4;
    return true;
}

static bool read_name_string(const u8 *aml, usize len, usize *pos, char out[16], char last_seg[5]) {
    usize i = *pos;
    out[0] = 0;
    last_seg[0] = 0;
    if (i >= len) return false;

    while (i < len && (aml[i] == '\\' || aml[i] == '^')) {
        i++;
    }
    if (i >= len) return false;

    u32 segs = 1;
    if (aml[i] == 0x00) {
        *pos = i + 1;
        return false;
    } else if (aml[i] == 0x2E) { /* DualNamePrefix */
        i++;
        segs = 2;
    } else if (aml[i] == 0x2F) { /* MultiNamePrefix */
        i++;
        if (i >= len) return false;
        segs = aml[i++];
        if (segs == 0 || segs > 16) return false;
    }

    usize op = 0;
    for (u32 s = 0; s < segs; s++) {
        char seg[5];
        if (!read_name_seg(aml, len, &i, seg)) return false;
        ua_strcpy(last_seg, seg, 5);
        if (s > 0 && op + 1 < 16) out[op++] = '.';
        for (int k = 0; k < 4 && op + 1 < 16; k++) out[op++] = seg[k];
        out[op] = 0;
    }
    while (op > 0 && out[op - 1] == '_') out[--op] = 0;
    *pos = i;
    return op > 0;
}

static bool read_aml_int(const u8 *aml, usize len, usize *pos, u64 *out_val) {
    usize i = *pos;
    if (i >= len) return false;
    u8 op = aml[i++];
    u64 v = 0;
    if (op == 0x00) {
        v = 0;
    } else if (op == 0x01) {
        v = 1;
    } else if (op == 0x0A) {
        if (i + 1 > len) return false;
        v = aml[i++];
    } else if (op == 0x0B) {
        if (i + 2 > len) return false;
        v = (u64)aml[i] | ((u64)aml[i + 1] << 8);
        i += 2;
    } else if (op == 0x0C) {
        if (i + 4 > len) return false;
        v = (u64)aml[i] | ((u64)aml[i + 1] << 8) |
            ((u64)aml[i + 2] << 16) | ((u64)aml[i + 3] << 24);
        i += 4;
    } else if (op == 0x0E) {
        if (i + 8 > len) return false;
        for (int b = 0; b < 8; b++) v |= (u64)aml[i + (usize)b] << (b * 8);
        i += 8;
    } else if (op == 0xFF) { /* OnesOp */
        v = 0xFFFFFFFFFFFFFFFFULL;
    } else {
        return false;
    }
    *pos = i;
    *out_val = v;
    return true;
}

static void init_bat_map_once(UAcpiAmlSummary *out) {
    if (out->bat_map_init) return;
    out->bat_map.rsoc = -1;
    out->bat_map.rem_lo = -1;
    out->bat_map.rem_hi = -1;
    out->bat_map.full_lo = -1;
    out->bat_map.full_hi = -1;
    out->bat_map.design_lo = -1;
    out->bat_map.design_hi = -1;
    out->bat_map.state = -1;
    out->bat_map.chg_bit = -1;
    out->bat_map.dischg_bit = -1;
    out->bat_map.full_bit = -1;
    out->bat_map.ac_bit = -1;
    out->bat_map.volt_lo = -1;
    out->bat_map.volt_hi = -1;
    out->bat_map.rate_lo = -1;
    out->bat_map.rate_hi = -1;
    out->lid_map.lid_bit = -1;
    out->lid_map.inverted = 0;
    out->lid_map.from_method = 0;
    out->lid_map.dev_name[0] = 0;
    out->bat_map_init = 1;
}

static i32 find_ec_region(const UAcpiAmlSummary *out, const char seg[5]) {
    for (u32 i = 0; i < out->ec_region_count; i++) {
        if (ua_eq4(out->ec_regions[i], seg)) return (i32)i;
    }
    return -1;
}

static i32 find_ec_field(const UAcpiAmlSummary *out, const char *name) {
    for (u32 i = 0; i < out->ec_field_count; i++) {
        if (ua_eq4(out->ec_fields[i].name, name)) return (i32)i;
    }
    return -1;
}

static i32 find_device_by_name(const UAcpiAmlSummary *out, const char *name) {
    if (!name || !name[0]) return -1;
    for (i32 i = (i32)out->dev_count - 1; i >= 0; i--) {
        if (ua_eq(out->devs[i].name, name)) return i;
    }
    return -1;
}

static i32 add_device(UAcpiAmlSummary *out, const char *name, bool is_tz, bool is_pr) {
    if (out->dev_count >= UACPI_MAX_DEVS) return -1;
    u32 idx = out->dev_count++;
    UAcpiDevice *d = &out->devs[idx];
    ua_memset(d, 0, sizeof(*d));
    ua_strcpy(d->name, name, sizeof(d->name));
    d->is_thermal_zone = is_tz ? 1 : 0;
    d->is_power_res = is_pr ? 1 : 0;
    d->kind = is_tz ? UACPI_DEV_THERMAL : UACPI_DEV_OTHER;
    return (i32)idx;
}

static void record_special_hid(UAcpiAmlSummary *out, u32 kind, const char *hid, const char *fallback_name) {
    if (kind == UACPI_DEV_BATTERY) out->has_battery = 1;
    else if (kind == UACPI_DEV_AC) out->has_ac = 1;
    else if (kind == UACPI_DEV_EC) out->has_ec = 1;
    else if (kind == UACPI_DEV_LID) {
        out->has_lid = 1;
        if (out->lid_map.dev_name[0] == 0 && fallback_name && fallback_name[0]) {
            ua_strcpy(out->lid_map.dev_name, fallback_name, sizeof(out->lid_map.dev_name));
        }
    }
    else return;

    /* Ensure important ACPI devices are preserved even if dev_count hit UACPI_MAX_DEVS */
    if (out->dev_count >= UACPI_MAX_DEVS) {
        for (i32 j = (i32)UACPI_MAX_DEVS - 1; j >= 0; j--) {
            if (out->devs[j].kind == UACPI_DEV_OTHER) {
                ua_memset(&out->devs[j], 0, sizeof(out->devs[j]));
                ua_strcpy(out->devs[j].name, fallback_name, sizeof(out->devs[j].name));
                ua_strcpy(out->devs[j].hid, hid, sizeof(out->devs[j].hid));
                out->devs[j].kind = kind;
                break;
            }
        }
    }
}

static i32 current_dev_idx(const AmlScope *stk, int sp) {
    for (int i = sp - 1; i >= 0; i--) {
        if (stk[i].dev_idx >= 0) return stk[i].dev_idx;
    }
    return -1;
}

/* Parse a simple AML expression referencing 1 or 2 EC fields (direct or ShiftLeft+Or/Add). */
static bool match_ec_expr(const u8 *aml, usize end, usize *pos, const UAcpiAmlSummary *out,
                          i16 *out_lo, i16 *out_hi) {
    usize p = *pos;
    *out_lo = -1;
    *out_hi = -1;
    if (p >= end) return false;

    u8 op = aml[p];
    if (op == 0x7D || op == 0x72) { /* OrOp / AddOp (combining hi<<8 and lo) */
        usize q = p + 1;
        i16 f1 = -1, f2 = -1;
        bool hi1 = false, hi2 = false;
        /* Term 1 */
        if (q < end && aml[q] == 0x79) { /* ShiftLeft */
            q++;
            char nm[16], seg[5];
            u64 sh = 0;
            if (read_name_string(aml, end, &q, nm, seg) &&
                read_aml_int(aml, end, &q, &sh) && sh == 8) {
                f1 = (i16)find_ec_field(out, seg);
                hi1 = true;
            } else {
                return false;
            }
        } else {
            char nm[16], seg[5];
            if (read_name_string(aml, end, &q, nm, seg)) {
                f1 = (i16)find_ec_field(out, seg);
            } else {
                return false;
            }
        }
        /* Term 2 */
        if (q < end && aml[q] == 0x79) { /* ShiftLeft */
            q++;
            char nm[16], seg[5];
            u64 sh = 0;
            if (read_name_string(aml, end, &q, nm, seg) &&
                read_aml_int(aml, end, &q, &sh) && sh == 8) {
                f2 = (i16)find_ec_field(out, seg);
                hi2 = true;
            } else {
                return false;
            }
        } else {
            char nm[16], seg[5];
            if (read_name_string(aml, end, &q, nm, seg)) {
                f2 = (i16)find_ec_field(out, seg);
            } else {
                return false;
            }
        }
        if (f1 >= 0 && f2 >= 0 && (hi1 != hi2)) {
            *out_hi = hi1 ? f1 : f2;
            *out_lo = hi1 ? f2 : f1;
            *pos = q;
            return true;
        }
        return false;
    }

    char nm[16], seg[5];
    usize q = p;
    if (read_name_string(aml, end, &q, nm, seg)) {
        i32 fi = find_ec_field(out, seg);
        if (fi >= 0) {
            *out_lo = (i16)fi;
            *pos = q;
            return true;
        }
    }
    return false;
}

static bool skip_aml_simple_term(const u8 *aml, usize end, usize *pos) {
    usize p = *pos;
    if (p >= end) return false;
    u8 op = aml[p];
    if (op == 0x60 || op == 0x61 || op == 0x62 || op == 0x63 ||
        op == 0x64 || op == 0x65 || op == 0x66 || op == 0x67) { /* Local0..7 */
        *pos = p + 1;
        return true;
    }
    char nm[16], seg[5];
    if (read_name_string(aml, end, &p, nm, seg)) {
        *pos = p;
        return true;
    }
    return false;
}

static bool is_ec_guard_field(const char seg[5]) {
    return ua_eq4(seg, "ECAV") || ua_eq4(seg, "ECON") || ua_eq4(seg, "ECOK") ||
           ua_eq4(seg, "ECFL") || ua_eq4(seg, "ECRD") || ua_eq4(seg, "FLG0");
}

static bool decode_hid_value(const u8 *aml, usize len, usize *pos, char hid[16]) {
    usize p = *pos;
    ua_memset(hid, 0, 16);
    if (p < len && aml[p] == 0x0D) { /* StringPrefix */
        p++;
        usize hp = 0;
        while (p < len && aml[p] != 0 && hp + 1 < 16) {
            u8 c = aml[p++];
            hid[hp++] = (c >= 0x20 && c < 0x7F) ? (char)c : '?';
        }
        if (p < len && aml[p] == 0) p++;
        *pos = p;
        return hid[0] != 0;
    }
    u64 val = 0;
    if (read_aml_int(aml, len, &p, &val) && val != 0 && val <= 0xFFFFFFFFULL) {
        char eisa[8];
        uacpi_decode_eisa_id((u32)val, eisa);
        ua_strcpy(hid, eisa, 16);
        *pos = p;
        return hid[0] != 0;
    }
    return false;
}

static void record_hid_on_scope(UAcpiAmlSummary *out, const AmlScope *stk, int sp,
                                const char *hid, const char *fallback_name) {
    if (!hid || !hid[0]) return;
    u32 kind = classify_hid(hid, false);
    i32 didx = current_dev_idx(stk, sp);
    if (didx >= 0 && didx < (i32)out->dev_count && out->devs[didx].hid[0] == 0) {
        ua_strcpy(out->devs[didx].hid, hid, sizeof(out->devs[didx].hid));
        out->devs[didx].kind = classify_hid(hid, out->devs[didx].is_thermal_zone != 0);
        if (out->devs[didx].kind == UACPI_DEV_LID && out->lid_map.dev_name[0] == 0) {
            ua_strcpy(out->lid_map.dev_name, out->devs[didx].name, sizeof(out->lid_map.dev_name));
        }
    }
    record_special_hid(out, kind, hid, fallback_name);
}

static void scan_hid_method(const u8 *aml, usize m_start, usize m_end,
                            UAcpiAmlSummary *out, const AmlScope *stk, int sp,
                            const char *fallback_name) {
    for (usize i = m_start; i < m_end; i++) {
        if (aml[i] != 0xA4) continue; /* ReturnOp */
        usize p = i + 1;
        char hid[16];
        if (decode_hid_value(aml, m_end, &p, hid)) {
            record_hid_on_scope(out, stk, sp, hid, fallback_name);
            return;
        }
    }
}

static void scan_lid_method(const u8 *aml, usize m_start, usize m_end, UAcpiAmlSummary *out) {
    if (out->lid_map.lid_bit >= 0 || out->ec_field_count == 0) return;
    i16 loc_field[8];
    u8  loc_inv[8];
    for (int k = 0; k < 8; k++) { loc_field[k] = -1; loc_inv[k] = 0; }
    i16 fallback = -1;
    u8  saw_inv_branch = 0;
    u32 ops = 0;

    for (usize i = m_start; i < m_end && ops < 2048U; i++, ops++) {
        u8 op = aml[i];
        /* ReturnOp (0xA4) */
        if (op == 0xA4) {
            usize q = i + 1;
            u8 inv = 0;
            if (q < m_end && aml[q] == 0x92) { /* LNotOp */
                inv = 1;
                q++;
            }
            if (q < m_end && aml[q] >= 0x60 && aml[q] <= 0x67) {
                u8 li = (u8)(aml[q] - 0x60);
                if (loc_field[li] >= 0) {
                    out->lid_map.lid_bit = loc_field[li];
                    out->lid_map.inverted = (u8)((loc_inv[li] ^ inv) & 1U);
                    out->lid_map.from_method = 1;
                    return;
                }
            } else {
                char nm[16], seg[5];
                if (read_name_string(aml, m_end, &q, nm, seg)) {
                    i32 fi = find_ec_field(out, seg);
                    if (fi >= 0 && !is_ec_guard_field(seg)) {
                        out->lid_map.lid_bit = (i16)fi;
                        out->lid_map.inverted = inv;
                        out->lid_map.from_method = 1;
                        return;
                    }
                }
            }
        }
        /* StoreOp (0x70) (<field> | LNot(<field>) | XOr(<field>, One)) LocalN */
        if (op == 0x70) {
            usize p = i + 1;
            u8 inv = 0;
            i16 fi = -1;
            if (p < m_end && aml[p] == 0x92) { /* LNotOp */
                inv = 1;
                p++;
                char nm[16], seg[5];
                if (read_name_string(aml, m_end, &p, nm, seg)) {
                    i32 idx = find_ec_field(out, seg);
                    if (idx >= 0 && !is_ec_guard_field(seg)) fi = (i16)idx;
                }
            } else if (p < m_end && aml[p] == 0x7F) { /* XOrOp */
                p++;
                char nm[16], seg[5];
                if (read_name_string(aml, m_end, &p, nm, seg)) {
                    i32 idx = find_ec_field(out, seg);
                    u64 mask = 0;
                    if (idx >= 0 && !is_ec_guard_field(seg) &&
                        read_aml_int(aml, m_end, &p, &mask) && mask == 1ULL) {
                        fi = (i16)idx;
                        inv = 1;
                        /* Skip optional XOr target LocalN if followed by Return/Zero */
                        if (p < m_end && aml[p] >= 0x60 && aml[p] <= 0x67) {
                            u8 dst_l = (u8)(aml[p] - 0x60);
                            loc_field[dst_l] = fi;
                            loc_inv[dst_l] = inv;
                            if (fallback < 0) fallback = fi;
                            i = p;
                            continue;
                        }
                    }
                }
            } else {
                i16 fhi = -1;
                if (match_ec_expr(aml, m_end, &p, out, &fi, &fhi) &&
                    fi >= 0 && is_ec_guard_field(out->ec_fields[fi].name)) {
                    fi = -1;
                }
            }
            if (fi >= 0 && p < m_end && aml[p] >= 0x60 && aml[p] <= 0x67) {
                u8 li = (u8)(aml[p] - 0x60);
                loc_field[li] = fi;
                loc_inv[li] = inv;
                if (fallback < 0) fallback = fi;
                i = p;
                continue;
            }
        }
        /* Standalone XOrOp (0x7F) <field|LocalM> One LocalN */
        if (op == 0x7F) {
            usize p = i + 1;
            i16 fi = -1;
            u8 prev_inv = 0;
            if (p < m_end && aml[p] >= 0x60 && aml[p] <= 0x67) {
                u8 src_l = (u8)(aml[p] - 0x60);
                if (loc_field[src_l] >= 0) {
                    fi = loc_field[src_l];
                    prev_inv = loc_inv[src_l];
                    p++;
                }
            } else {
                char nm[16], seg[5];
                if (read_name_string(aml, m_end, &p, nm, seg)) {
                    i32 idx = find_ec_field(out, seg);
                    if (idx >= 0 && !is_ec_guard_field(seg)) fi = (i16)idx;
                }
            }
            u64 mask = 0;
            if (fi >= 0 && read_aml_int(aml, m_end, &p, &mask) && mask == 1ULL &&
                p < m_end && aml[p] >= 0x60 && aml[p] <= 0x67) {
                u8 dst_l = (u8)(aml[p] - 0x60);
                loc_field[dst_l] = fi;
                loc_inv[dst_l] = (u8)(prev_inv ^ 1U);
                if (fallback < 0) fallback = fi;
                i = p;
                continue;
            }
        }
        /* Detect inverted If (LEqual(f, Zero)) Return(One) or If (f) Return(Zero) */
        if (op == 0xA0) { /* IfOp */
            usize p = i + 1;
            usize pkg_start = p;
            usize pkg_len = 0;
            if (read_pkg_length(aml, m_end, &p, &pkg_len) && pkg_len <= m_end - pkg_start) {
                usize if_end = pkg_start + pkg_len;
                bool eq_zero = false;
                if (p < if_end && aml[p] == 0x93) { /* LEqualOp */
                    p++;
                    char nm[16], seg[5];
                    if (read_name_string(aml, if_end, &p, nm, seg)) {
                        i32 idx = find_ec_field(out, seg);
                        u64 cmp = 99;
                        if (idx >= 0 && !is_ec_guard_field(seg) &&
                            read_aml_int(aml, if_end, &p, &cmp) && cmp == 0ULL) {
                            if (fallback < 0) fallback = (i16)idx;
                            eq_zero = true;
                        }
                    }
                } else {
                    char nm[16], seg[5];
                    if (read_name_string(aml, if_end, &p, nm, seg)) {
                        i32 idx = find_ec_field(out, seg);
                        if (idx >= 0 && !is_ec_guard_field(seg) && fallback < 0) {
                            fallback = (i16)idx;
                        }
                    }
                }
                if (p + 1 < if_end && aml[p] == 0xA4) {
                    if ((eq_zero && aml[p + 1] == 0x01) || (!eq_zero && aml[p + 1] == 0x00)) {
                        saw_inv_branch = 1;
                    }
                }
            }
        }
        /* Track first non-guard EC field reference as fallback */
        if (fallback < 0 && i + 4 <= m_end && is_name_lead_char(op)) {
            char seg[5];
            usize q = i;
            if (read_name_seg(aml, m_end, &q, seg)) {
                i32 fi = find_ec_field(out, seg);
                if (fi >= 0 && !is_ec_guard_field(seg)) {
                    fallback = (i16)fi;
                }
            }
        }
    }

    if (fallback >= 0) {
        out->lid_map.lid_bit = fallback;
        out->lid_map.inverted = saw_inv_branch;
        out->lid_map.from_method = 1;
    }
}

static void scan_battery_method(const char last_seg[5], const u8 *aml, usize m_start, usize m_end,
                                UAcpiAmlSummary *out) {
    int kind = 0; /* 1=BST, 2=BIF, 3=BIX, 4=PSR, 5=LID */
    if (ua_eq4(last_seg, "_BST") || ua_eq4(last_seg, "FBST") ||
        ua_eq4(last_seg, "UPBS") || ua_eq4(last_seg, "GBST")) {
        kind = 1;
    } else if (ua_eq4(last_seg, "_BIF") || ua_eq4(last_seg, "FBIF") ||
               ua_eq4(last_seg, "UPBI") || ua_eq4(last_seg, "GBIF")) {
        kind = 2;
    } else if (ua_eq4(last_seg, "_BIX") || ua_eq4(last_seg, "FBIX")) {
        kind = 3;
    } else if (ua_eq4(last_seg, "_PSR")) {
        kind = 4;
    } else if (ua_eq4(last_seg, "_LID") || ua_eq4(last_seg, "GLID") ||
               ua_eq4(last_seg, "RLID") || ua_eq4(last_seg, "LIDV") ||
               ua_eq4(last_seg, "CLID")) {
        scan_lid_method(aml, m_start, m_end, out);
        return;
    } else {
        return;
    }
    if (out->ec_field_count == 0) return;

    UAcpiBatMap *bm = &out->bat_map;
    i16 loc_lo[8], loc_hi[8];
    for (int k = 0; k < 8; k++) { loc_lo[k] = -1; loc_hi[k] = -1; }
    i16 psr_fallback = -1;

    u32 limit_ops = 0;
    for (usize i = m_start; i < m_end && limit_ops < 4096U; i++, limit_ops++) {
        if (kind == 4) {
            if (bm->ac_bit >= 0) return;
            /* Priority 1: ReturnOp (0xA4) <ec_field | LocalN> */
            if (aml[i] == 0xA4) {
                usize q = i + 1;
                if (q < m_end && aml[q] >= 0x60 && aml[q] <= 0x67) {
                    i16 lf = loc_lo[aml[q] - 0x60];
                    if (lf >= 0 && !is_ec_guard_field(out->ec_fields[lf].name)) {
                        bm->ac_bit = lf;
                        return;
                    }
                } else {
                    char nm[16], seg[5];
                    if (read_name_string(aml, m_end, &q, nm, seg)) {
                        i32 fi = find_ec_field(out, seg);
                        if (fi >= 0 && !is_ec_guard_field(seg)) {
                            bm->ac_bit = (i16)fi;
                            return;
                        }
                    }
                }
            }
            /* Track StoreOp (0x70) <ec_field> LocalN */
            if (aml[i] == 0x70) {
                usize p = i + 1;
                i16 flo = -1, fhi = -1;
                if (match_ec_expr(aml, m_end, &p, out, &flo, &fhi) &&
                    flo >= 0 && !is_ec_guard_field(out->ec_fields[flo].name) &&
                    p < m_end && aml[p] >= 0x60 && aml[p] <= 0x67) {
                    u8 li = (u8)(aml[p] - 0x60);
                    loc_lo[li] = flo;
                    loc_hi[li] = fhi;
                    if (psr_fallback < 0) psr_fallback = flo;
                    i = p;
                    continue;
                }
            }
            /* Lowest priority: first non-guard EC field mentioned in _PSR */
            if (psr_fallback < 0 && i + 4 <= m_end && is_name_lead_char(aml[i])) {
                char seg[5];
                usize q = i;
                if (read_name_seg(aml, m_end, &q, seg)) {
                    i32 fi = find_ec_field(out, seg);
                    if (fi >= 0 && !is_ec_guard_field(seg)) {
                        psr_fallback = (i16)fi;
                    }
                }
            }
            continue;
        }

        /* StoreOp (0x70) <ec_expr | LocalN> (LocalM | [DerefOf] IndexOp (0x88) <pkg> <idx>) */
        if (aml[i] != 0x70) continue;
        usize p = i + 1;
        i16 flo = -1, fhi = -1;
        if (p < m_end && aml[p] >= 0x60 && aml[p] <= 0x67) {
            u8 li = (u8)(aml[p] - 0x60);
            if (loc_lo[li] < 0) continue;
            flo = loc_lo[li];
            fhi = loc_hi[li];
            p++;
        } else if (!match_ec_expr(aml, m_end, &p, out, &flo, &fhi)) {
            continue;
        }

        if (p < m_end && aml[p] >= 0x60 && aml[p] <= 0x67) {
            u8 dst_l = (u8)(aml[p] - 0x60);
            loc_lo[dst_l] = flo;
            loc_hi[dst_l] = fhi;
            i = p;
            continue;
        }

        if (p < m_end && aml[p] == 0x83) p++; /* Optional DerefOfOp */
        if (p >= m_end || aml[p] != 0x88) continue; /* IndexOp */
        p++;
        if (!skip_aml_simple_term(aml, m_end, &p)) continue;
        u64 idx = 0;
        if (!read_aml_int(aml, m_end, &p, &idx)) continue;

        if (kind == 1) { /* _BST */
            if (idx == 0 && bm->state < 0) bm->state = flo;
            else if (idx == 1 && bm->rate_lo < 0) { bm->rate_lo = flo; bm->rate_hi = fhi; }
            else if (idx == 2 && bm->rem_lo < 0) { bm->rem_lo = flo; bm->rem_hi = fhi; }
            else if (idx == 3 && bm->volt_lo < 0) { bm->volt_lo = flo; bm->volt_hi = fhi; }
        } else if (kind == 2) { /* _BIF */
            if (idx == 1 && bm->design_lo < 0) { bm->design_lo = flo; bm->design_hi = fhi; }
            else if (idx == 2 && bm->full_lo < 0) { bm->full_lo = flo; bm->full_hi = fhi; }
        } else if (kind == 3) { /* _BIX */
            if (idx == 2 && bm->design_lo < 0) { bm->design_lo = flo; bm->design_hi = fhi; }
            else if (idx == 3 && bm->full_lo < 0) { bm->full_lo = flo; bm->full_hi = fhi; }
        }
        if (p > i) i = p - 1;
    }

    if (kind == 4 && bm->ac_bit < 0 && psr_fallback >= 0) {
        bm->ac_bit = psr_fallback;
    }
}

void uacpi_aml_register_mmio_region(UAcpiAmlSummary *out, const char reg_name[5]) {
    if (!out || !reg_name || !reg_name[0]) return;
    i32 idx = find_ec_region(out, reg_name);
    if (idx >= 0) {
        out->ec_region_is_mmio[idx] = 1;
        return;
    }
    if (out->ec_region_count < UACPI_MAX_EC_REGIONS) {
        u32 ri = out->ec_region_count++;
        ua_memcpy(out->ec_regions[ri], reg_name, 5);
        out->ec_regions[ri][4] = 0;
        out->ec_region_base[ri] = 0;
        out->ec_region_is_mmio[ri] = 1;
    }
}

static bool parse_ec_field_list(const u8 *aml, usize field_start, usize field_end,
                                u32 base_byte_off, UAcpiAmlSummary *out) {
    usize p = field_start;
    if (p >= field_end) return false;
    char reg_name[16], reg_seg[5];
    if (!read_name_string(aml, field_end, &p, reg_name, reg_seg)) return false;
    i32 ridx = find_ec_region(out, reg_seg);
    if (ridx < 0) return false;
    if (p >= field_end) return false;
    p++; /* FieldFlags byte */

    u8 is_mmio = out->ec_region_is_mmio[ridx];
    u32 max_bits = is_mmio ? 32768U : 2048U;
    u32 bit_pos = ((u32)out->ec_region_base[ridx] + base_byte_off) * 8U;
    u32 guard = 0;
    u32 parsed_items = 0;
    while (p < field_end && guard < 1024U) {
        guard++;
        u8 b = aml[p];
        if (b == 0x00) { /* ReservedField */
            p++;
            usize skip_bits = 0;
            if (!read_pkg_length(aml, field_end, &p, &skip_bits)) break;
            if (skip_bits > max_bits || bit_pos > max_bits) break;
            bit_pos += (u32)skip_bits;
            parsed_items++;
        } else if (b == 0x01) { /* AccessField */
            if (p + 3 > field_end) break;
            p += 3;
            parsed_items++;
        } else if (b == 0x02) { /* ConnectField */
            break;
        } else if (b == 0x03) { /* ExtendedAccessField */
            if (p + 4 > field_end) break;
            p += 4;
            parsed_items++;
        } else if (is_name_lead_char(b)) { /* NamedField */
            char seg[5];
            if (!read_name_seg(aml, field_end, &p, seg)) break;
            usize bit_len = 0;
            if (!read_pkg_length(aml, field_end, &p, &bit_len)) break;
            if (bit_len == 0 || bit_len > 4096U) break;
            if (bit_len <= 32U && bit_pos < max_bits && out->ec_field_count < UACPI_MAX_EC_FIELDS) {
                /* Avoid exact duplicate field names with identical offset */
                if (find_ec_field(out, seg) < 0) {
                    UAcpiEcField *f = &out->ec_fields[out->ec_field_count++];
                    ua_memcpy(f->name, seg, 5);
                    f->is_mmio = is_mmio;
                    f->byte_off = (u16)(bit_pos / 8U);
                    f->bit_off = (u8)(bit_pos % 8U);
                    f->bit_len = (u8)bit_len;
                    f->pad[0] = 0;
                    f->pad[1] = 0;
                }
            }
            parsed_items++;
            if (bit_pos > max_bits - (u32)bit_len) break;
            bit_pos += (u32)bit_len;
        } else {
            break;
        }
    }
    return parsed_items > 0 || p == field_end;
}

void uacpi_aml_scan_methods(const u8 *aml, usize len, UAcpiAmlSummary *out) {
    if (!aml || !out || len == 0 || out->ec_field_count == 0) return;
    init_bat_map_once(out);
    u32 ops = 0;
    usize i = 0;
    while (i < len && ops < UACPI_OP_BUDGET) {
        ops++;
        if (aml[i] == 0x14) { /* MethodOp */
            usize p = i + 1;
            usize pkg_start = p;
            usize pkg_len = 0;
            if (read_pkg_length(aml, len, &p, &pkg_len) && pkg_len <= len - pkg_start) {
                usize m_end = pkg_start + pkg_len;
                char name[16], last_seg[5];
                if (read_name_string(aml, m_end, &p, name, last_seg) && p < m_end) {
                    p++; /* MethodFlags */
                    scan_battery_method(last_seg, aml, p, m_end, out);
                    i = p;
                    continue;
                }
            }
        }
        i++;
    }
}

void uacpi_aml_parse(const u8 *aml, usize len, UAcpiAmlSummary *out) {
    if (!aml || !out || len == 0) return;
    init_bat_map_once(out);
    out->aml_bytes_parsed += (u32)len;
    out->tables_parsed++;

    AmlScope stk[UACPI_SCOPE_MAX];
    int sp = 0;
    u32 ops = 0;

    usize i = 0;
    while (i < len && ops < UACPI_OP_BUDGET) {
        ops++;
        while (sp > 0 && i >= stk[sp - 1].end_off) sp--;

        u8 op = aml[i];

        /* ScopeOp (0x10) */
        if (op == 0x10) {
            usize p = i + 1;
            usize pkg_start = p;
            usize pkg_len = 0;
            if (read_pkg_length(aml, len, &p, &pkg_len) && pkg_len <= len - pkg_start) {
                usize scope_end = pkg_start + pkg_len;
                char name[16], last_seg[5];
                if (read_name_string(aml, scope_end, &p, name, last_seg)) {
                    i32 didx = find_device_by_name(out, name);
                    if (didx < 0) didx = find_device_by_name(out, last_seg);
                    if (sp < UACPI_SCOPE_MAX && scope_end > p) {
                        stk[sp].end_off = scope_end;
                        stk[sp].dev_idx = didx;
                        sp++;
                    }
                    i = p;
                    continue;
                }
            }
        }

        /* MethodOp (0x14): inspect _HID/_CID, _BST, _BIF, _BIX, _PSR */
        if (op == 0x14) {
            usize p = i + 1;
            usize pkg_start = p;
            usize pkg_len = 0;
            if (read_pkg_length(aml, len, &p, &pkg_len) && pkg_len <= len - pkg_start) {
                usize m_end = pkg_start + pkg_len;
                char name[16], last_seg[5];
                if (read_name_string(aml, m_end, &p, name, last_seg) && p < m_end) {
                    p++; /* MethodFlags */
                    if (ua_eq(last_seg, "_HID") || ua_eq(last_seg, "_CID")) {
                        scan_hid_method(aml, p, m_end, out, stk, sp, name);
                    } else {
                        scan_battery_method(last_seg, aml, p, m_end, out);
                    }
                    i = p;
                    continue;
                }
            }
        }

        /* Extended prefix 0x5B */
        if (op == 0x5B && i + 1 < len) {
            u8 sub = aml[i + 1];
            /* OperationRegionOp (0x5B 0x80) */
            if (sub == 0x80) {
                usize p = i + 2;
                char name[16], last_seg[5];
                if (read_name_string(aml, len, &p, name, last_seg) && p < len) {
                    u8 rspace = aml[p++];
                    u64 roff = 0, rlen = 0;
                    bool got_off = read_aml_int(aml, len, &p, &roff);
                    bool got_len = got_off ? read_aml_int(aml, len, &p, &rlen) : false;
                    if (rspace == 0x03 && out->ec_region_count < UACPI_MAX_EC_REGIONS) {
                        if (find_ec_region(out, last_seg) < 0) {
                            u32 ri = out->ec_region_count++;
                            ua_memcpy(out->ec_regions[ri], last_seg, 5);
                            out->ec_region_base[ri] = (got_off && roff < 256ULL) ? (u8)roff : 0;
                            out->ec_region_is_mmio[ri] = 0;
                        }
                    }
                    if (got_len) {
                        i = p;
                        continue;
                    }
                }
            }
            /* FieldOp (0x5B 0x81): only advance to f_end if valid EC FieldOp! */
            if (sub == 0x81) {
                usize p = i + 2;
                usize pkg_start = p;
                usize pkg_len = 0;
                if (read_pkg_length(aml, len, &p, &pkg_len) && pkg_len <= len - pkg_start) {
                    usize f_end = pkg_start + pkg_len;
                    if (parse_ec_field_list(aml, p, f_end, 0, out)) {
                        i = f_end;
                        continue;
                    }
                }
                i++;
                continue;
            }
            /* DeviceOp (0x82), ProcessorOp (0x83), PowerResOp (0x84), ThermalZoneOp (0x85) */
            if (sub == 0x82 || sub == 0x83 || sub == 0x84 || sub == 0x85) {
                usize p = i + 2;
                usize pkg_start = p;
                usize pkg_len = 0;
                if (read_pkg_length(aml, len, &p, &pkg_len) && pkg_len <= len - pkg_start) {
                    usize scope_end = pkg_start + pkg_len;
                    char name[16], last_seg[5];
                    if (read_name_string(aml, scope_end, &p, name, last_seg)) {
                        i32 dev_idx = -1;
                        if (sub == 0x82) {
                            dev_idx = add_device(out, name, false, false);
                        } else if (sub == 0x85) {
                            out->thermal_zones++;
                            dev_idx = add_device(out, name, true, false);
                        } else if (sub == 0x84) {
                            out->power_resources++;
                        } else if (sub == 0x83) {
                            out->processors++;
                        }
                        if (sp < UACPI_SCOPE_MAX && scope_end > p) {
                            stk[sp].end_off = scope_end;
                            stk[sp].dev_idx = dev_idx;
                            sp++;
                        }
                        i = p;
                        continue;
                    }
                }
            }
            i++;
            continue;
        }

        /* NameOp (0x08): _HID, _CID, _S0_.._S5_ */
        if (op == 0x08 && i + 5 < len) {
            usize p = i + 1;
            char name[16], last_seg[5];
            if (read_name_string(aml, len, &p, name, last_seg)) {
                if (ua_eq(last_seg, "_HID") || ua_eq(last_seg, "_CID")) {
                    if (p < len && aml[p] == 0x12) { /* PackageOp: Name(_CID, Package{...}) */
                        usize qp = p + 1;
                        usize pkg_start = qp;
                        usize pkg_len = 0;
                        if (read_pkg_length(aml, len, &qp, &pkg_len) && pkg_len <= len - pkg_start) {
                            usize pkg_end = pkg_start + pkg_len;
                            if (qp < pkg_end) {
                                u8 num_elem = aml[qp++];
                                bool any = false;
                                for (u32 e = 0; e < num_elem && qp < pkg_end; e++) {
                                    char hid[16];
                                    if (!decode_hid_value(aml, pkg_end, &qp, hid)) break;
                                    record_hid_on_scope(out, stk, sp, hid, name);
                                    any = true;
                                }
                                if (any) {
                                    i = pkg_end;
                                    continue;
                                }
                            }
                        }
                    } else {
                        char hid[16];
                        if (decode_hid_value(aml, len, &p, hid)) {
                            record_hid_on_scope(out, stk, sp, hid, name);
                            i = p;
                            continue;
                        }
                    }
                } else if (last_seg[0] == '_' && last_seg[1] == 'S' &&
                           last_seg[2] >= '0' && last_seg[2] <= '5' && last_seg[3] == '_') {
                    u32 sn = (u32)(last_seg[2] - '0');
                    if (p < len && aml[p] == 0x12) { /* PackageOp */
                        p++;
                        usize pkg_len = 0;
                        if (read_pkg_length(aml, len, &p, &pkg_len) && p < len) {
                            u8 num_elem = aml[p++];
                            u64 ta = 0, tb = 0;
                            if (num_elem >= 2 && read_aml_int(aml, len, &p, &ta) &&
                                read_aml_int(aml, len, &p, &tb)) {
                                out->sleep[sn].present = 1;
                                out->sleep[sn].typa = (u8)(ta & 0x07U);
                                out->sleep[sn].typb = (u8)(tb & 0x07U);
                                i = p;
                                continue;
                            }
                        }
                    }
                }
            }
        }
        i++;
    }

    /* Pass 2 inside single AML table: resolve methods placed before OperationRegion/Field */
    if (out->ec_field_count > 0) {
        uacpi_aml_scan_methods(aml, len, out);
    }
}

static i16 pick_first_field(const UAcpiAmlSummary *aml, const char *const *names, usize n) {
    for (usize i = 0; i < n; i++) {
        i32 fi = find_ec_field(aml, names[i]);
        if (fi >= 0) return (i16)fi;
    }
    return -1;
}

static bool pick_first_pair(const UAcpiAmlSummary *aml, const char *const (*pairs)[2], usize n,
                            i16 *out_lo, i16 *out_hi) {
    for (usize i = 0; i < n; i++) {
        i32 fl = find_ec_field(aml, pairs[i][0]);
        i32 fh = find_ec_field(aml, pairs[i][1]);
        if (fl >= 0 && fh >= 0) {
            *out_lo = (i16)fl;
            *out_hi = (i16)fh;
            return true;
        }
    }
    return false;
}

/* Layer 2: fill any battery EC field slots not discovered via AML method dataflow */
void uacpi_resolve_bat_map(UAcpiAmlSummary *aml) {
    if (!aml) return;
    init_bat_map_once(aml);
    UAcpiBatMap *bm = &aml->bat_map;

    static const char *const k_rsoc[] = {
        "RSOC", "B0RS", "B1RS", "BRSC", "B0PC", "B1PC", "BPCT",
        "B0CP", "B1CP", "BSOC", "CBAT", "BPER", "BATC"
    };
    static const char *const k_rem[] = {
        "B0RC", "B1RC", "B0C3", "B1C3", "B0RM", "B1RM", "BRC0", "BRC1",
        "BRCM", "BREM", "BARC", "RMCP", "RMC0", "BRCP", "CAPR", "BRCA",
        "B0CA", "B1CA", "MB0R", "MBRC", "R0RC", "LBRC",
        "B0CR", "B0PR", "B0RP"
    };
    static const char *const k_rem_pairs[][2] = {
        { "B0RL", "B0RH" }, { "B1RL", "B1RH" }, { "BRCL", "BRCH" },
        { "RMCL", "RMCH" }, { "B0R0", "B0R1" }, { "RCL0", "RCH0" },
        { "RC0L", "RC0H" }, { "B0AL", "B0AH" }
    };
    static const char *const k_full[] = {
        "B0FC", "B1FC", "B0LF", "B1LF", "BFC0", "BFC1", "BFCM", "BAFC",
        "FCC0", "FCCA", "LFCC", "B0MC", "B1MC", "BMFC", "MB0F", "MBFC",
        "R0FC", "LBFC",
        "BFCP", "B0CF"
    };
    static const char *const k_full_pairs[][2] = {
        { "B0FL", "B0FH" }, { "B1FL", "B1FH" }, { "BFCL", "BFCH" },
        { "FCCL", "FCCH" }, { "FCL0", "FCH0" }, { "FC0L", "FC0H" },
        { "LFL0", "LFH0" }
    };
    static const char *const k_design[] = {
        "B0DC", "B1DC", "BDC0", "DCAP", "B0DG",
        "BDCP", "B0DV"
    };
    static const char *const k_design_pairs[][2] = {
        { "BDCL", "BDCH" }, { "B0DL", "B0DH" }, { "B1DL", "B1DH" }
    };
    static const char *const k_state[] = {
        "B0ST", "B1ST", "B0C1", "B1C1", "BST0", "BST1", "BAST", "BSTS",
        "BTST", "B0SB", "B1SB", "BCST",
        "BSTA", "B0MD", "B0BS", "BATP", "BT0P"
    };
    static const char *const k_chg[] = { "B0CH", "CHRG" };
    static const char *const k_dis[] = { "B0DS", "DISC" };
    static const char *const k_ful[] = { "B0FU", "BFUL" };
    static const char *const k_volt[] = {
        "B0VL", "B1VL", "B0PV", "B1PV", "B0C4", "B1C4", "BPV0", "BVOL"
    };
    static const char *const k_volt_pairs[][2] = {
        { "B0VL", "B0VH" }, { "B1VL", "B1VH" }
    };
    static const char *const k_ac[] = {
        "ACST", "ADPT", "AC0P", "ACIN", "ADPR", "APWR", "ACPS", "ACON",
        "RACP", "EACP", "PWRS", "RPWR", "EXAC", "ACEX", "ADP0", "ACOK",
        "B0AC", "BACS", "CHGA", "ACFL", "ADPN", "AC0S", "ADP1", "AC0_", "PWR0",
        "EPWS"
    };
    static const char *const k_rate[] = {
        "B0CC", "B1CC", "B0PR", "B0CR"
    };

    if (bm->rsoc < 0) bm->rsoc = pick_first_field(aml, k_rsoc, sizeof(k_rsoc) / sizeof(k_rsoc[0]));
    if (bm->rem_lo < 0) {
        bm->rem_lo = pick_first_field(aml, k_rem, sizeof(k_rem) / sizeof(k_rem[0]));
        if (bm->rem_lo < 0) (void)pick_first_pair(aml, k_rem_pairs, sizeof(k_rem_pairs) / sizeof(k_rem_pairs[0]), &bm->rem_lo, &bm->rem_hi);
    }
    if (bm->full_lo < 0) {
        bm->full_lo = pick_first_field(aml, k_full, sizeof(k_full) / sizeof(k_full[0]));
        if (bm->full_lo < 0) (void)pick_first_pair(aml, k_full_pairs, sizeof(k_full_pairs) / sizeof(k_full_pairs[0]), &bm->full_lo, &bm->full_hi);
    }
    if (bm->design_lo < 0) {
        bm->design_lo = pick_first_field(aml, k_design, sizeof(k_design) / sizeof(k_design[0]));
        if (bm->design_lo < 0) (void)pick_first_pair(aml, k_design_pairs, sizeof(k_design_pairs) / sizeof(k_design_pairs[0]), &bm->design_lo, &bm->design_hi);
    }
    if (bm->state < 0) bm->state = pick_first_field(aml, k_state, sizeof(k_state) / sizeof(k_state[0]));
    if (bm->chg_bit < 0) bm->chg_bit = pick_first_field(aml, k_chg, sizeof(k_chg) / sizeof(k_chg[0]));
    if (bm->dischg_bit < 0) bm->dischg_bit = pick_first_field(aml, k_dis, sizeof(k_dis) / sizeof(k_dis[0]));
    if (bm->full_bit < 0) bm->full_bit = pick_first_field(aml, k_ful, sizeof(k_ful) / sizeof(k_ful[0]));
    if (bm->volt_lo < 0) {
        if (!pick_first_pair(aml, k_volt_pairs, sizeof(k_volt_pairs) / sizeof(k_volt_pairs[0]), &bm->volt_lo, &bm->volt_hi)) {
            bm->volt_lo = pick_first_field(aml, k_volt, sizeof(k_volt) / sizeof(k_volt[0]));
        }
    }
    if (bm->ac_bit < 0) bm->ac_bit = pick_first_field(aml, k_ac, sizeof(k_ac) / sizeof(k_ac[0]));
    if (bm->rate_lo < 0) bm->rate_lo = pick_first_field(aml, k_rate, sizeof(k_rate) / sizeof(k_rate[0]));

    if (aml->lid_map.lid_bit < 0 && aml->has_lid && aml->ec_field_count > 0) {
        static const char *const k_lid_pos[] = {
            "LIDS", "LID0", "LID1", "LIDF", "LSTE", "LIDB", "SLID",
            "PLID", "ELID", "ALID", "LID_", "LIDP", "GLID"
        };
        static const char *const k_lid_inv[] = { "LIDC", "CLID" };
        i16 li = pick_first_field(aml, k_lid_pos, sizeof(k_lid_pos) / sizeof(k_lid_pos[0]));
        if (li >= 0) {
            aml->lid_map.lid_bit = li;
            aml->lid_map.inverted = 0;
            aml->lid_map.from_method = 0;
        } else {
            li = pick_first_field(aml, k_lid_inv, sizeof(k_lid_inv) / sizeof(k_lid_inv[0]));
            if (li >= 0) {
                aml->lid_map.lid_bit = li;
                aml->lid_map.inverted = 1;
                aml->lid_map.from_method = 0;
            }
        }
    }
}

/* ==================== User-Space PECM / RAMB / ECW1 AML Discovery ==================== */

#define UACPI_MAX_NAME_CONSTS 64U
#define UACPI_MAX_BAT_CANDS   16U

typedef struct {
    char seg[5];
    u64  val;
} UAcpiNameConst;

typedef struct {
    char seg[5];
    u32  hits;
} UAcpiBatCand;

typedef struct {
    u8   found_ramb;
    char idx_seg[5];
    char dat_seg[5];
    u32  ramb_off;

    u8   found_pecm_field;
    char pecm_reg[5];
    u32  eind_off;
    u32  edat_off;

    u8   found_pecm_opreg;
    u8   pecm_space;
    u64  pecm_addr;

    u8   ramb_valid;
    u32  ramb_val;

    u8   found_bat_opreg;
    char bat_reg[5];
    u32  bat_hits;
    u8   bat_phys_ok;
    u64  bat_phys;
    u32  bat_len;

    UAcpiNameConst consts[UACPI_MAX_NAME_CONSTS];
    u32 nconsts;
    UAcpiBatCand cands[UACPI_MAX_BAT_CANDS];
    u32 ncands;
} UAcpiEcMmioScan;

static bool pe_read_pkg_len(const u8 *aml, usize len, usize *pos, usize *out_len) {
    usize p = *pos;
    if (p >= len) return false;
    u8 lead = aml[p++];
    u32 extra = (u32)((lead >> 6) & 0x03U);
    if (extra == 0) {
        *out_len = (usize)(lead & 0x3FU);
        *pos = p;
        return true;
    }
    if (p + extra > len) return false;
    usize v = (usize)(lead & 0x0FU);
    for (u32 k = 0; k < extra; k++) {
        v |= (usize)aml[p++] << (4U + k * 8U);
    }
    *out_len = v;
    *pos = p;
    return true;
}

static bool pe_read_name_seg(const u8 *aml, usize len, usize *pos, char out5[5]) {
    usize p = *pos;
    if (p + 4 > len) return false;
    if (!is_name_lead_char(aml[p])) return false;
    for (u32 k = 1; k < 4; k++) {
        if (!is_name_char(aml[p + k])) return false;
    }
    out5[0] = (char)aml[p];
    out5[1] = (char)aml[p + 1];
    out5[2] = (char)aml[p + 2];
    out5[3] = (char)aml[p + 3];
    out5[4] = 0;
    *pos = p + 4;
    return true;
}

static bool pe_read_name_string(const u8 *aml, usize len, usize *pos, char last_seg[5]) {
    usize p = *pos;
    if (p >= len) return false;
    while (p < len && (aml[p] == '\\' || aml[p] == '^')) p++;
    if (p >= len) return false;
    u8 b = aml[p];
    if (b == 0x00) {
        last_seg[0] = 0;
        *pos = p + 1;
        return true;
    }
    if (b == 0x2E) {
        p++;
        char tmp[5];
        if (!pe_read_name_seg(aml, len, &p, tmp)) return false;
        if (!pe_read_name_seg(aml, len, &p, last_seg)) return false;
        *pos = p;
        return true;
    }
    if (b == 0x2F) {
        p++;
        if (p >= len) return false;
        u8 cnt = aml[p++];
        if (cnt == 0 || cnt > 64) return false;
        for (u8 k = 0; k < cnt; k++) {
            if (!pe_read_name_seg(aml, len, &p, last_seg)) return false;
        }
        *pos = p;
        return true;
    }
    if (!pe_read_name_seg(aml, len, &p, last_seg)) return false;
    *pos = p;
    return true;
}

static bool pe_read_int_const(const u8 *aml, usize len, usize *pos, u64 *out_val) {
    usize p = *pos;
    if (p >= len) return false;
    u8 op = aml[p++];
    if (op == 0x00) { *out_val = 0; *pos = p; return true; }
    if (op == 0x01) { *out_val = 1; *pos = p; return true; }
    if (op == 0xFF) { *out_val = ~0ULL; *pos = p; return true; }
    if (op == 0x0A) {
        if (p + 1 > len) return false;
        *out_val = aml[p];
        *pos = p + 1;
        return true;
    }
    if (op == 0x0B) {
        if (p + 2 > len) return false;
        *out_val = (u64)aml[p] | ((u64)aml[p + 1] << 8);
        *pos = p + 2;
        return true;
    }
    if (op == 0x0C) {
        if (p + 4 > len) return false;
        *out_val = (u64)aml[p] | ((u64)aml[p + 1] << 8) |
                   ((u64)aml[p + 2] << 16) | ((u64)aml[p + 3] << 24);
        *pos = p + 4;
        return true;
    }
    if (op == 0x0E) {
        if (p + 8 > len) return false;
        u64 v = 0;
        for (u32 k = 0; k < 8; k++) v |= (u64)aml[p + k] << (k * 8U);
        *out_val = v;
        *pos = p + 8;
        return true;
    }
    return false;
}

static bool pe_skip_target(const u8 *aml, usize len, usize *pos) {
    usize p = *pos;
    if (p >= len) return false;
    u8 b = aml[p];
    if (b == 0x00 || (b >= 0x60 && b <= 0x6E)) {
        *pos = p + 1;
        return true;
    }
    char dummy[5];
    return pe_read_name_string(aml, len, pos, dummy);
}

static bool pe_lookup_const(const UAcpiNameConst *consts, u32 nconsts, const char seg[5], u64 *out_val) {
    for (u32 i = 0; i < nconsts; i++) {
        if (ua_eq4(consts[i].seg, seg)) {
            *out_val = consts[i].val;
            return true;
        }
    }
    return false;
}

static void pe_collect_consts(const u8 *aml, usize len, UAcpiEcMmioScan *sc) {
    for (usize i = 0; i < len && sc->nconsts < UACPI_MAX_NAME_CONSTS; i++) {
        if (aml[i] != 0x08) continue;
        usize p = i + 1;
        char seg[5];
        if (!pe_read_name_seg(aml, len, &p, seg)) continue;
        u64 val = 0, existing = 0;
        if (!pe_read_int_const(aml, len, &p, &val)) continue;
        if (pe_lookup_const(sc->consts, sc->nconsts, seg, &existing)) continue;
        UAcpiNameConst *c = &sc->consts[sc->nconsts++];
        ua_memcpy(c->seg, seg, 5);
        c->val = val;
    }
}

static bool pe_eval_expr(const u8 *aml, usize len, usize *pos,
                         const UAcpiEcMmioScan *sc, u32 depth, u64 *out_val) {
    if (depth > 2 || *pos >= len) return false;
    usize p = *pos;
    if (pe_read_int_const(aml, len, &p, out_val)) {
        *pos = p;
        return true;
    }
    u8 op = aml[*pos];
    if (op == 0x72) { /* DefAdd */
        p = *pos + 1;
        u64 a = 0, b = 0;
        if (!pe_eval_expr(aml, len, &p, sc, depth + 1, &a)) return false;
        if (!pe_eval_expr(aml, len, &p, sc, depth + 1, &b)) return false;
        if (!pe_skip_target(aml, len, &p)) return false;
        *out_val = a + b;
        *pos = p;
        return true;
    }
    if (op == '\\' || op == '^' || op == 0x2E || op == 0x2F || is_name_lead_char(op)) {
        p = *pos;
        char seg[5];
        if (!pe_read_name_string(aml, len, &p, seg) || !seg[0]) return false;
        if (ua_eq4(seg, "RAMB") && sc->ramb_valid) {
            *out_val = (u64)sc->ramb_val;
            *pos = p;
            return true;
        }
        if (pe_lookup_const(sc->consts, sc->nconsts, seg, out_val)) {
            *pos = p;
            return true;
        }
    }
    return false;
}

static bool pe_is_bat_sig(const char seg[5]) {
    static const char *const k_sigs[] = {
        "B0RC", "B0FC", "B0ST", "B0VL", "EPWS", "B0DC", "B1RC", "B1FC", "RSOC"
    };
    for (usize i = 0; i < sizeof(k_sigs) / sizeof(k_sigs[0]); i++) {
        if (ua_eq4(seg, k_sigs[i])) return true;
    }
    return false;
}

static void pe_scan_pass1_ramb(const u8 *aml, usize len, UAcpiEcMmioScan *sc) {
    if (sc->found_ramb) return;
    for (usize i = 0; i + 2 < len; i++) {
        if (aml[i] != 0x5B || aml[i + 1] != 0x86) continue; /* IndexFieldOp */
        usize p = i + 2, ps = p, pl = 0;
        if (!pe_read_pkg_len(aml, len, &p, &pl) || pl > len - ps) continue;
        usize fe = ps + pl;
        char idx_seg[5], dat_seg[5];
        if (!pe_read_name_string(aml, fe, &p, idx_seg) || !idx_seg[0]) continue;
        if (!pe_read_name_string(aml, fe, &p, dat_seg) || !dat_seg[0]) continue;
        if (p >= fe) continue;
        p++; /* FieldFlags */
        u32 bit_pos = 0, guard = 0;
        while (p < fe && guard < 1024U) {
            guard++;
            u8 b = aml[p];
            if (b == 0x00) {
                p++;
                usize skip = 0;
                if (!pe_read_pkg_len(aml, fe, &p, &skip) || skip > 32768U) break;
                bit_pos += (u32)skip;
            } else if (b == 0x01) {
                if (p + 3 > fe) break;
                p += 3;
            } else if (b == 0x02) {
                break;
            } else if (b == 0x03) {
                if (p + 4 > fe) break;
                p += 4;
            } else if (is_name_lead_char(b)) {
                char seg[5];
                usize blen = 0;
                if (!pe_read_name_seg(aml, fe, &p, seg)) break;
                if (!pe_read_pkg_len(aml, fe, &p, &blen) || blen == 0 || blen > 32768U) break;
                if (ua_eq4(seg, "RAMB") && blen == 32U && (bit_pos & 7U) == 0) {
                    u32 off = bit_pos / 8U;
                    if (off <= 0xFCU) {
                        sc->found_ramb = 1;
                        ua_memcpy(sc->idx_seg, idx_seg, 5);
                        ua_memcpy(sc->dat_seg, dat_seg, 5);
                        sc->ramb_off = off;
                        return;
                    }
                }
                bit_pos += (u32)blen;
            } else {
                break;
            }
        }
    }
}

static void pe_scan_pass2_pecm_field(const u8 *aml, usize len, UAcpiEcMmioScan *sc) {
    if (!sc->found_ramb || sc->found_pecm_field) return;
    for (usize i = 0; i + 2 < len; i++) {
        if (aml[i] != 0x5B || aml[i + 1] != 0x81) continue; /* FieldOp */
        usize p = i + 2, ps = p, pl = 0;
        if (!pe_read_pkg_len(aml, len, &p, &pl) || pl > len - ps) continue;
        usize fe = ps + pl;
        char rseg[5];
        if (!pe_read_name_string(aml, fe, &p, rseg) || !rseg[0]) continue;
        if (p >= fe) continue;
        p++; /* FieldFlags */
        u32 bit_pos = 0, guard = 0;
        bool has_idx = false, has_dat = false;
        u32 idx_off = 0, dat_off = 0;
        while (p < fe && guard < 1024U) {
            guard++;
            u8 b = aml[p];
            if (b == 0x00) {
                p++;
                usize skip = 0;
                if (!pe_read_pkg_len(aml, fe, &p, &skip) || skip > 32768U) break;
                bit_pos += (u32)skip;
            } else if (b == 0x01) {
                if (p + 3 > fe) break;
                p += 3;
            } else if (b == 0x02) {
                break;
            } else if (b == 0x03) {
                if (p + 4 > fe) break;
                p += 4;
            } else if (is_name_lead_char(b)) {
                char seg[5];
                usize blen = 0;
                if (!pe_read_name_seg(aml, fe, &p, seg)) break;
                if (!pe_read_pkg_len(aml, fe, &p, &blen) || blen == 0 || blen > 32768U) break;
                if (blen == 8U && (bit_pos & 7U) == 0) {
                    if (ua_eq4(seg, sc->idx_seg)) {
                        has_idx = true;
                        idx_off = bit_pos / 8U;
                    } else if (ua_eq4(seg, sc->dat_seg)) {
                        has_dat = true;
                        dat_off = bit_pos / 8U;
                    }
                }
                bit_pos += (u32)blen;
            } else {
                break;
            }
        }
        if (has_idx && has_dat && idx_off <= 0xFFU && dat_off <= 0xFFU) {
            sc->found_pecm_field = 1;
            ua_memcpy(sc->pecm_reg, rseg, 5);
            sc->eind_off = idx_off;
            sc->edat_off = dat_off;
            return;
        }
    }
}

static void pe_scan_pass3_pecm_opreg(const u8 *aml, usize len, UAcpiEcMmioScan *sc) {
    if (!sc->found_pecm_field || sc->found_pecm_opreg) return;
    for (usize i = 0; i + 2 < len; i++) {
        if (aml[i] != 0x5B || aml[i + 1] != 0x80) continue; /* OperationRegionOp */
        usize p = i + 2;
        char rseg[5];
        if (!pe_read_name_string(aml, len, &p, rseg) || !rseg[0]) continue;
        if (!ua_eq4(rseg, sc->pecm_reg)) continue;
        if (p >= len) continue;
        u8 space = aml[p++];
        if (space != 0x00 && space != 0x01) continue;
        u64 addr = 0;
        if (!pe_eval_expr(aml, len, &p, sc, 0, &addr)) continue;
        sc->found_pecm_opreg = 1;
        sc->pecm_space = space;
        sc->pecm_addr = addr;
        return;
    }
}

static void pe_scan_bat_cands(const u8 *aml, usize len, UAcpiEcMmioScan *sc) {
    for (usize i = 0; i + 2 < len; i++) {
        if (aml[i] != 0x5B || aml[i + 1] != 0x81) continue; /* FieldOp */
        usize p = i + 2, ps = p, pl = 0;
        if (!pe_read_pkg_len(aml, len, &p, &pl) || pl > len - ps) continue;
        usize fe = ps + pl;
        char rseg[5];
        if (!pe_read_name_string(aml, fe, &p, rseg) || !rseg[0]) continue;
        if (p >= fe) continue;
        p++; /* FieldFlags */
        u32 hits = 0, guard = 0;
        while (p < fe && guard < 1024U) {
            guard++;
            u8 b = aml[p];
            if (b == 0x00) {
                p++;
                usize skip = 0;
                if (!pe_read_pkg_len(aml, fe, &p, &skip) || skip > 32768U) break;
            } else if (b == 0x01) {
                if (p + 3 > fe) break;
                p += 3;
            } else if (b == 0x02) {
                break;
            } else if (b == 0x03) {
                if (p + 4 > fe) break;
                p += 4;
            } else if (is_name_lead_char(b)) {
                char seg[5];
                usize blen = 0;
                if (!pe_read_name_seg(aml, fe, &p, seg)) break;
                if (!pe_read_pkg_len(aml, fe, &p, &blen) || blen == 0 || blen > 32768U) break;
                if (pe_is_bat_sig(seg)) hits++;
            } else {
                break;
            }
        }
        if (hits == 0) continue;
        bool merged = false;
        for (u32 k = 0; k < sc->ncands; k++) {
            if (ua_eq4(sc->cands[k].seg, rseg)) {
                sc->cands[k].hits += hits;
                merged = true;
                break;
            }
        }
        if (!merged && sc->ncands < UACPI_MAX_BAT_CANDS) {
            ua_memcpy(sc->cands[sc->ncands].seg, rseg, 5);
            sc->cands[sc->ncands].hits = hits;
            sc->ncands++;
        }
    }
}

static void pe_scan_pass4_bat_opreg(const u8 *aml, usize len, UAcpiEcMmioScan *sc) {
    for (usize i = 0; i + 2 < len; i++) {
        if (aml[i] != 0x5B || aml[i + 1] != 0x80) continue; /* OperationRegionOp */
        usize p = i + 2;
        char rseg[5];
        if (!pe_read_name_string(aml, len, &p, rseg) || !rseg[0]) continue;
        u32 hits = 0;
        for (u32 k = 0; k < sc->ncands; k++) {
            if (ua_eq4(sc->cands[k].seg, rseg)) {
                hits = sc->cands[k].hits;
                break;
            }
        }
        if (hits < 2) continue;
        if (p >= len) continue;
        u8 space = aml[p++];
        if (space != 0x00) continue; /* SystemMemory only */
        if (sc->found_bat_opreg && hits <= sc->bat_hits) continue;

        u64 phys = 0, rlen = 0x100ULL;
        bool phys_ok = pe_eval_expr(aml, len, &p, sc, 0, &phys);
        if (phys_ok) {
            u64 tmp_len = 0;
            if (pe_eval_expr(aml, len, &p, sc, 0, &tmp_len) && tmp_len > 0) {
                rlen = tmp_len;
            }
        }
        if (rlen < 0x60ULL) rlen = 0x60ULL;
        if (rlen > OLIVE_ACPI_MAX_EC_MMIO_LEN) rlen = OLIVE_ACPI_MAX_EC_MMIO_LEN;

        sc->found_bat_opreg = 1;
        ua_memcpy(sc->bat_reg, rseg, 5);
        sc->bat_hits = hits;
        sc->bat_phys_ok = phys_ok ? 1 : 0;
        sc->bat_phys = phys;
        sc->bat_len = (u32)rlen;
    }
}

static void pe_finalize_scan(UAcpiEcMmioScan *sc, u32 sysinfo_cap,
                             const OliveAcpiInfo *info, bool allow_map, UAcpiEcMmio *out) {
    ua_memset(out, 0, sizeof(*out));
    out->pecm_space = sc->found_pecm_opreg ? sc->pecm_space : 0xFF;
    out->pecm_addr = sc->found_pecm_opreg ? sc->pecm_addr : 0ULL;
    out->ramb_val = sc->ramb_val;
    if (sc->found_bat_opreg) {
        ua_memcpy(out->region, sc->bat_reg, 5);
        out->region[4] = 0;
    }

    if (info && info->ec_mmio_present) {
        out->present = 1;
        out->phys = info->ec_mmio_phys;
        out->len = info->ec_mmio_len;
        return;
    }

    if (allow_map && sc->found_bat_opreg && sc->bat_phys_ok && sysinfo_cap != 0) {
        OliveAcpiEcMapReq mreq;
        ua_memset(&mreq, 0, sizeof(mreq));
        mreq.phys_addr = sc->bat_phys;
        mreq.length = sc->bat_len;
        if (sys_acpi_ctl(sysinfo_cap, OLIVE_ACPI_OP_EC_MEM_MAP, (u64)&mreq, 0) == OLIVE_OK) {
            out->present = 1;
            out->phys = sc->bat_phys;
            out->len = (u16)sc->bat_len;
        }
    }
}

void uacpi_discover_ec_mmio_aml(const u8 *aml, usize len, u32 sysinfo_cap, UAcpiEcMmio *out) {
    if (!out) return;
    ua_memset(out, 0, sizeof(*out));
    out->pecm_space = 0xFF;
    if (!aml || len == 0) return;

    static UAcpiEcMmioScan s_sc;
    ua_memset(&s_sc, 0, sizeof(s_sc));
    s_sc.pecm_space = 0xFF;

    pe_collect_consts(aml, len, &s_sc);
    pe_scan_pass1_ramb(aml, len, &s_sc);
    pe_scan_pass2_pecm_field(aml, len, &s_sc);
    pe_scan_pass3_pecm_opreg(aml, len, &s_sc);

    if (s_sc.found_pecm_opreg && sysinfo_cap != 0) {
        OliveAcpiEcIndexRegReq rreq;
        ua_memset(&rreq, 0, sizeof(rreq));
        rreq.space = s_sc.pecm_space;
        rreq.eind_off = (u8)s_sc.eind_off;
        rreq.edat_off = (u8)s_sc.edat_off;
        rreq.base_addr = s_sc.pecm_addr;
        if (sys_acpi_ctl(sysinfo_cap, OLIVE_ACPI_OP_EC_INDEX_REG, (u64)&rreq, 0) == OLIVE_OK) {
            OliveAcpiEcIndexReq ireq;
            ua_memset(&ireq, 0, sizeof(ireq));
            ireq.space = s_sc.pecm_space;
            ireq.eind_off = (u8)s_sc.eind_off;
            ireq.edat_off = (u8)s_sc.edat_off;
            ireq.reg_off = (u8)s_sc.ramb_off;
            ireq.count = 4U;
            ireq.base_addr = s_sc.pecm_addr;
            u32 ramb_val = 0;
            if (sys_acpi_ctl(sysinfo_cap, OLIVE_ACPI_OP_EC_INDEX_READ, (u64)&ireq, (u64)&ramb_val) == OLIVE_OK) {
                s_sc.ramb_val = ramb_val;
                s_sc.ramb_valid = (ramb_val >= 0x100000U && ramb_val != 0xFFFFFFFFU) ? 1 : 0;
            }
        }
    }

    pe_scan_bat_cands(aml, len, &s_sc);
    pe_scan_pass4_bat_opreg(aml, len, &s_sc);
    pe_finalize_scan(&s_sc, sysinfo_cap, NULL, true, out);
}

static bool uacpi_load_table_aml(u32 sysinfo_cap, u32 t_idx, u32 aml_len, i64 *out_vmo, u64 *out_va, i64 *out_got) {
    i64 vmo = sys_vmo_create(aml_len);
    if (vmo <= 0) return false;
    u64 va = 0;
    if (sys_vmo_map((u32)vmo, 0, VMO_PROT_READ | VMO_PROT_WRITE, &va) != OLIVE_OK) {
        sys_cap_close((u32)vmo);
        return false;
    }
    OliveAcpiReadReq req = { .offset = 36, .max_len = aml_len, .buf_ptr = va };
    i64 got = sys_acpi_ctl(sysinfo_cap, OLIVE_ACPI_OP_READ_TABLE, t_idx, (u64)&req);
    if (got <= 0) {
        sys_vmo_unmap(va, aml_len);
        sys_cap_close((u32)vmo);
        return false;
    }
    *out_vmo = vmo;
    *out_va = va;
    *out_got = got;
    return true;
}

static void uacpi_scan_ec_tables(u32 sysinfo_cap, const OliveAcpiInfo *info,
                                 bool allow_reg, UAcpiEcMmio *out) {
    static UAcpiEcMmioScan s_ec_scan;
    ua_memset(&s_ec_scan, 0, sizeof(s_ec_scan));
    s_ec_scan.pecm_space = 0xFF;

    for (u32 t = 0; t < info->table_count; t++) {
        const OliveAcpiTableDesc *d = &info->tables[t];
        if (!d->is_dsdt && !ua_eq(d->signature, "SSDT")) continue;
        if (d->length <= 36 || d->length > OLIVE_ACPI_MAX_TABLE_READ) continue;
        u32 aml_len = d->length - 36;
        i64 vmo = 0, got = 0;
        u64 va = 0;
        if (!uacpi_load_table_aml(sysinfo_cap, t, aml_len, &vmo, &va, &got)) continue;
        const u8 *buf = (const u8 *)va;
        pe_collect_consts(buf, (usize)got, &s_ec_scan);
        pe_scan_pass1_ramb(buf, (usize)got, &s_ec_scan);
        pe_scan_bat_cands(buf, (usize)got, &s_ec_scan);
        sys_vmo_unmap(va, aml_len);
        sys_cap_close((u32)vmo);
    }

    if (s_ec_scan.found_ramb) {
        for (u32 t = 0; t < info->table_count && !s_ec_scan.found_pecm_field; t++) {
            const OliveAcpiTableDesc *d = &info->tables[t];
            if (!d->is_dsdt && !ua_eq(d->signature, "SSDT")) continue;
            if (d->length <= 36 || d->length > OLIVE_ACPI_MAX_TABLE_READ) continue;
            u32 aml_len = d->length - 36;
            i64 vmo = 0, got = 0;
            u64 va = 0;
            if (!uacpi_load_table_aml(sysinfo_cap, t, aml_len, &vmo, &va, &got)) continue;
            pe_scan_pass2_pecm_field((const u8 *)va, (usize)got, &s_ec_scan);
            sys_vmo_unmap(va, aml_len);
            sys_cap_close((u32)vmo);
        }
    }

    if (s_ec_scan.found_pecm_field) {
        for (u32 t = 0; t < info->table_count && !s_ec_scan.found_pecm_opreg; t++) {
            const OliveAcpiTableDesc *d = &info->tables[t];
            if (!d->is_dsdt && !ua_eq(d->signature, "SSDT")) continue;
            if (d->length <= 36 || d->length > OLIVE_ACPI_MAX_TABLE_READ) continue;
            u32 aml_len = d->length - 36;
            i64 vmo = 0, got = 0;
            u64 va = 0;
            if (!uacpi_load_table_aml(sysinfo_cap, t, aml_len, &vmo, &va, &got)) continue;
            pe_scan_pass3_pecm_opreg((const u8 *)va, (usize)got, &s_ec_scan);
            sys_vmo_unmap(va, aml_len);
            sys_cap_close((u32)vmo);
        }
    }

    if (s_ec_scan.found_pecm_opreg) {
        bool can_read = false;
        if (allow_reg && !info->ec_index_present) {
            OliveAcpiEcIndexRegReq rreq;
            ua_memset(&rreq, 0, sizeof(rreq));
            rreq.space = s_ec_scan.pecm_space;
            rreq.eind_off = (u8)s_ec_scan.eind_off;
            rreq.edat_off = (u8)s_ec_scan.edat_off;
            rreq.base_addr = s_ec_scan.pecm_addr;
            if (sys_acpi_ctl(sysinfo_cap, OLIVE_ACPI_OP_EC_INDEX_REG, (u64)&rreq, 0) == OLIVE_OK) {
                can_read = true;
            }
        } else if (info->ec_index_present &&
                   info->ec_index_space == s_ec_scan.pecm_space &&
                   info->ec_index_base == s_ec_scan.pecm_addr &&
                   info->ec_index_eind_off == (u8)s_ec_scan.eind_off &&
                   info->ec_index_edat_off == (u8)s_ec_scan.edat_off) {
            can_read = true;
        }
        if (can_read) {
            OliveAcpiEcIndexReq ireq;
            ua_memset(&ireq, 0, sizeof(ireq));
            ireq.space = s_ec_scan.pecm_space;
            ireq.eind_off = (u8)s_ec_scan.eind_off;
            ireq.edat_off = (u8)s_ec_scan.edat_off;
            ireq.reg_off = (u8)s_ec_scan.ramb_off;
            ireq.count = 4U;
            ireq.base_addr = s_ec_scan.pecm_addr;
            u32 ramb_val = 0;
            if (sys_acpi_ctl(sysinfo_cap, OLIVE_ACPI_OP_EC_INDEX_READ, (u64)&ireq, (u64)&ramb_val) == OLIVE_OK) {
                s_ec_scan.ramb_val = ramb_val;
                s_ec_scan.ramb_valid = (ramb_val >= 0x100000U && ramb_val != 0xFFFFFFFFU) ? 1 : 0;
            }
        }
    }

    if (s_ec_scan.ncands > 0) {
        for (u32 t = 0; t < info->table_count; t++) {
            const OliveAcpiTableDesc *d = &info->tables[t];
            if (!d->is_dsdt && !ua_eq(d->signature, "SSDT")) continue;
            if (d->length <= 36 || d->length > OLIVE_ACPI_MAX_TABLE_READ) continue;
            u32 aml_len = d->length - 36;
            i64 vmo = 0, got = 0;
            u64 va = 0;
            if (!uacpi_load_table_aml(sysinfo_cap, t, aml_len, &vmo, &va, &got)) continue;
            pe_scan_pass4_bat_opreg((const u8 *)va, (usize)got, &s_ec_scan);
            sys_vmo_unmap(va, aml_len);
            sys_cap_close((u32)vmo);
        }
    }

    pe_finalize_scan(&s_ec_scan, sysinfo_cap, info, allow_reg, out);
}

bool uacpi_find_mcfg_base(u32 sysinfo_cap, const OliveAcpiInfo *info, u64 *out_base) {
    if (!info || !out_base) return false;
    *out_base = 0;
    for (u32 t = 0; t < info->table_count; t++) {
        const OliveAcpiTableDesc *d = &info->tables[t];
        if (!ua_eq(d->signature, "MCFG") || d->length < 60) continue;
        u8 buf[60];
        ua_memset(buf, 0, sizeof(buf));
        OliveAcpiReadReq req = { .offset = 0, .max_len = sizeof(buf), .buf_ptr = (u64)buf };
        if (sys_acpi_ctl(sysinfo_cap, OLIVE_ACPI_OP_READ_TABLE, t, (u64)&req) == (i64)sizeof(buf)) {
            u64 base = 0;
            for (u32 k = 0; k < 8; k++) base |= (u64)buf[44 + k] << (k * 8U);
            if (base != 0) {
                *out_base = base;
                return true;
            }
        }
    }
    return false;
}

bool uacpi_init_register_ec(u32 sysinfo_cap, UAcpiEcMmio *out) {
    static OliveAcpiInfo s_info;
    UAcpiEcMmio local;
    UAcpiEcMmio *dst = out ? out : &local;
    ua_memset(dst, 0, sizeof(*dst));
    dst->pecm_space = 0xFF;

    bool ok = false;
    if (sys_acpi_info(sysinfo_cap, &s_info) == OLIVE_OK && s_info.valid) {
        uacpi_scan_ec_tables(sysinfo_cap, &s_info, true, dst);
        ok = true;
    }
    /* Permanently seal boot-time EC registration even if no PECM/ECW1 exists. */
    (void)sys_acpi_ctl(sysinfo_cap, OLIVE_ACPI_OP_EC_LOCK, 0, 0);
    return ok;
}

bool uacpi_query(u32 sysinfo_cap, UAcpiState *out) {
    if (!out) return false;
    ua_memset(out, 0, sizeof(*out));
    out->ec_mmio.pecm_space = 0xFF;
    init_bat_map_once(&out->aml);
    if (sys_acpi_info(sysinfo_cap, &out->info) != OLIVE_OK || !out->info.valid) {
        return false;
    }
    (void)sys_acpi_ctl(sysinfo_cap, OLIVE_ACPI_OP_TELEMETRY, (u64)&out->tel, 0);

    /* Read-only metadata scan: never registers or maps EC ports/MMIO here. */
    uacpi_scan_ec_tables(sysinfo_cap, &out->info, false, &out->ec_mmio);
    if (out->ec_mmio.present && out->ec_mmio.region[0] != 0) {
        uacpi_aml_register_mmio_region(&out->aml, out->ec_mmio.region);
    }

    /* Pass 1: Parse DSDT and all SSDT tables in userspace via temporary VMO */
    for (u32 t = 0; t < out->info.table_count; t++) {
        const OliveAcpiTableDesc *d = &out->info.tables[t];
        if (!d->is_dsdt && !ua_eq(d->signature, "SSDT")) continue;
        if (d->length <= 36 || d->length > OLIVE_ACPI_MAX_TABLE_READ) continue;
        u32 aml_len = d->length - 36;
        i64 vmo = 0, got = 0;
        u64 va = 0;
        if (!uacpi_load_table_aml(sysinfo_cap, t, aml_len, &vmo, &va, &got)) {
            continue;
        }
        uacpi_aml_parse((const u8 *)va, (usize)got, &out->aml);
        sys_vmo_unmap(va, aml_len);
        sys_cap_close((u32)vmo);
    }

    /* Pass 2: cross-table method scan so SSDTs referencing DSDT EC regions resolve */
    if (out->aml.ec_field_count > 0) {
        for (u32 t = 0; t < out->info.table_count; t++) {
            const OliveAcpiTableDesc *d = &out->info.tables[t];
            if (!d->is_dsdt && !ua_eq(d->signature, "SSDT")) continue;
            if (d->length <= 36 || d->length > OLIVE_ACPI_MAX_TABLE_READ) continue;
            u32 aml_len = d->length - 36;
            i64 vmo = 0, got = 0;
            u64 va = 0;
            if (!uacpi_load_table_aml(sysinfo_cap, t, aml_len, &vmo, &va, &got)) continue;
            uacpi_aml_scan_methods((const u8 *)va, (usize)got, &out->aml);
            sys_vmo_unmap(va, aml_len);
            sys_cap_close((u32)vmo);
        }
    }

    uacpi_resolve_bat_map(&out->aml);
    return true;
}

u32 uacpi_poll_buttons(u32 sysinfo_cap, OliveAcpiTelemetry *out_tel) {
    OliveAcpiTelemetry tel;
    ua_memset(&tel, 0, sizeof(tel));
    if (sys_acpi_ctl(sysinfo_cap, OLIVE_ACPI_OP_TELEMETRY, (u64)&tel, 0) != OLIVE_OK) {
        return 0U;
    }
    if (out_tel) *out_tel = tel;
    u32 hit = 0U;
    u16 clr = 0U;
    if (tel.pm1_valid && (tel.pm1_sts & OLIVE_ACPI_PM1_PWRBTN_STS)) {
        hit |= OLIVE_WAKE_PWRBTN;
        clr |= (u16)OLIVE_ACPI_PM1_PWRBTN_STS;
    }
    if (tel.pm1_valid && (tel.pm1_sts & OLIVE_ACPI_PM1_SLPBTN_STS)) {
        hit |= OLIVE_WAKE_SLPBTN;
        clr |= (u16)OLIVE_ACPI_PM1_SLPBTN_STS;
    }
    if (clr != 0U) {
        (void)sys_acpi_ctl(sysinfo_cap, OLIVE_ACPI_OP_CLEAR_PM1_STS, (u64)clr, 0);
    }
    return hit;
}

bool uacpi_poll_power_button(u32 sysinfo_cap, OliveAcpiTelemetry *out_tel) {
    return (uacpi_poll_buttons(sysinfo_cap, out_tel) & OLIVE_WAKE_PWRBTN) != 0U;
}

bool uacpi_sync_lid_map_to_kernel(u32 sysinfo_cap, const UAcpiState *st) {
    if (sysinfo_cap == 0 || !st || !st->info.valid) return false;
    OliveAcpiLidMap req;
    ua_memset(&req, 0, sizeof(req));
    i16 idx = st->aml.lid_map.lid_bit;
    if (idx < 0 || (u32)idx >= st->aml.ec_field_count) {
        req.source = OLIVE_LID_SRC_NONE;
        return sys_acpi_ctl(sysinfo_cap, OLIVE_ACPI_OP_LID_SET_MAP, (u64)&req, 0) == OLIVE_OK;
    }
    const UAcpiEcField *f = &st->aml.ec_fields[idx];
    if (f->is_mmio) {
        if (!st->info.ec_mmio_present || f->byte_off >= st->info.ec_mmio_len) return false;
        req.source = OLIVE_LID_SRC_EC_MMIO;
    } else {
        if (!st->info.ec_present || f->byte_off >= 256U) return false;
        req.source = OLIVE_LID_SRC_EC_IO;
    }
    req.byte_off = (u8)f->byte_off;
    req.bit_off = f->bit_off < 8U ? f->bit_off : 0U;
    u8 bl = f->bit_len ? f->bit_len : 1U;
    if ((u32)req.bit_off + (u32)bl > 8U) bl = (u8)(8U - req.bit_off);
    req.bit_len = bl;
    req.inverted = st->aml.lid_map.inverted ? 1U : 0U;
    req.from_method = st->aml.lid_map.from_method ? 1U : 0U;
    return sys_acpi_ctl(sysinfo_cap, OLIVE_ACPI_OP_LID_SET_MAP, (u64)&req, 0) == OLIVE_OK;
}

bool uacpi_pm_get_info(u32 sysinfo_cap, OlivePmInfo *out) {
    if (!out) return false;
    ua_memset(out, 0, sizeof(*out));
    return sys_acpi_ctl(sysinfo_cap, OLIVE_ACPI_OP_PM_INFO, (u64)out, 0) == OLIVE_OK;
}

const char *uacpi_lid_state_name(u8 state) {
    switch (state) {
    case OLIVE_LID_OPEN:   return "Open";
    case OLIVE_LID_CLOSED: return "Closed";
    default:               return "Unknown";
    }
}

const char *uacpi_lid_policy_name(u8 policy) {
    switch (policy) {
    case OLIVE_LID_ACT_SUSPEND:  return "suspend";
    case OLIVE_LID_ACT_BLANK:    return "blank";
    case OLIVE_LID_ACT_IGNORE:   return "ignore";
    case OLIVE_LID_ACT_POWEROFF: return "poweroff";
    default:                     return "unknown";
    }
}

const char *uacpi_wake_reason_name(u32 reason) {
    switch (reason) {
    case OLIVE_WAKE_PWRBTN:   return "power-button";
    case OLIVE_WAKE_SLPBTN:   return "sleep-button";
    case OLIVE_WAKE_LID_OPEN: return "lid-open";
    case OLIVE_WAKE_INPUT:    return "input";
    case OLIVE_WAKE_CONSOLE:  return "console";
    case OLIVE_WAKE_TIMER:    return "timer";
    default:                  return "none";
    }
}

static bool ec_read_u8(u32 sysinfo_cap, u8 reg, u8 *out_val) {
    return sys_acpi_ctl(sysinfo_cap, OLIVE_ACPI_OP_EC_READ, (u64)reg, (u64)out_val) == OLIVE_OK;
}

static bool ec_mem_read_u8(u32 sysinfo_cap, u32 offset, u8 *out_val) {
    return sys_acpi_ctl(sysinfo_cap, OLIVE_ACPI_OP_EC_MEM_READ, (u64)offset, (u64)out_val) == OLIVE_OK;
}

static bool read_ec_field_u32(u32 sysinfo_cap, const UAcpiAmlSummary *aml, i16 idx, u32 *out_val) {
    if (idx < 0 || (u32)idx >= aml->ec_field_count) return false;
    const UAcpiEcField *f = &aml->ec_fields[idx];
    if (f->bit_len == 0 || f->bit_len > 16U) return false;
    u32 total_bits = (u32)f->bit_off + (u32)f->bit_len;
    u32 nbytes = (total_bits + 7U) / 8U;
    if (nbytes == 0 || nbytes > 3U) return false;
    u32 raw = 0;
    for (u32 b = 0; b < nbytes; b++) {
        u8 v = 0;
        if (f->is_mmio) {
            if ((u32)f->byte_off + b >= 4096U) return false;
            if (!ec_mem_read_u8(sysinfo_cap, (u32)f->byte_off + b, &v)) return false;
        } else {
            if ((u32)f->byte_off + b > 255U) return false;
            if (!ec_read_u8(sysinfo_cap, (u8)(f->byte_off + b), &v)) return false;
        }
        raw |= (u32)v << (b * 8U);
    }
    raw >>= f->bit_off;
    u32 mask = (f->bit_len >= 32U) ? 0xFFFFFFFFU : ((1U << f->bit_len) - 1U);
    *out_val = raw & mask;
    return true;
}

static bool read_ec_val_pair(u32 sysinfo_cap, const UAcpiAmlSummary *aml, i16 lo_idx, i16 hi_idx, u32 *out_val) {
    if (lo_idx < 0) return false;
    u32 lo = 0;
    if (!read_ec_field_u32(sysinfo_cap, aml, lo_idx, &lo)) return false;
    if (hi_idx >= 0 && hi_idx != lo_idx) {
        u32 hi = 0;
        if (!read_ec_field_u32(sysinfo_cap, aml, hi_idx, &hi)) return false;
        *out_val = ((hi & 0xFFU) << 8) | (lo & 0xFFU);
    } else {
        *out_val = lo;
    }
    return true;
}

static void fmt_diag_field(char *dst, usize *p, usize cap, const UAcpiAmlSummary *aml, i16 idx) {
    if (idx < 0 || (u32)idx >= aml->ec_field_count) return;
    const UAcpiEcField *f = &aml->ec_fields[idx];
    ua_append(dst, p, cap, f->name);
    ua_append(dst, p, cap, "@0x");
    ua_append_hex(dst, p, cap, f->byte_off, 2);
}

void uacpi_read_battery(u32 sysinfo_cap, const UAcpiState *st, UAcpiBattery *out) {
    if (!out) return;
    ua_memset(out, 0, sizeof(*out));
    if (!st || !st->info.valid) {
        out->ac_online = 1;
        ua_strcpy(out->source, "AC Power", sizeof(out->source));
        ua_strcpy(out->status_text, "AC Power", sizeof(out->status_text));
        ua_strcpy(out->diag_reg, "ACPI n/a", sizeof(out->diag_reg));
        return;
    }

    bool found_ec = (st->aml.has_ec != 0);
    out->has_battery = st->aml.has_battery;
    out->has_ac_dev = st->aml.has_ac;
    out->has_lid = st->aml.has_lid;
    for (u32 i = 0; i < st->aml.dev_count; i++) {
        u32 k = st->aml.devs[i].kind;
        if (k == UACPI_DEV_BATTERY) out->has_battery = 1;
        else if (k == UACPI_DEV_AC) out->has_ac_dev = 1;
        else if (k == UACPI_DEV_EC) found_ec = true;
        else if (k == UACPI_DEV_LID) out->has_lid = 1;
    }
    bool mmio_present = (st->ec_mmio.present != 0 || st->info.ec_mmio_present != 0);
    out->has_ec = (st->info.ec_present || mmio_present || found_ec) ? 1 : 0;
    out->ec_status = st->tel.ec_status;

    bool is_mobile = (st->info.preferred_pm_profile == 2U || st->info.preferred_pm_profile == 8U);
    bool orig_has_bat = (out->has_battery != 0);

    if (!orig_has_bat && !is_mobile && !(out->has_ec && st->aml.ec_field_count > 0)) {
        out->ac_online = 1;
        ua_strcpy(out->source, "AC Power (ACPI)", sizeof(out->source));
        ua_strcpy(out->status_text, "AC Power", sizeof(out->status_text));
        ua_strcpy(out->diag_reg, out->has_ec ? "no PNP0C0A" : "EC none", sizeof(out->diag_reg));
        return;
    }

    if (orig_has_bat) {
        ua_strcpy(out->source, "ACPI BAT0 (AML)", sizeof(out->source));
        ua_strcpy(out->status_text, "Battery Unknown", sizeof(out->status_text));
    } else if (is_mobile) {
        out->has_battery = 1;
        ua_strcpy(out->source, "Mobile EC (ACPI)", sizeof(out->source));
        ua_strcpy(out->status_text, "Power Unknown", sizeof(out->status_text));
    } else {
        ua_strcpy(out->source, "ACPI EC", sizeof(out->source));
        ua_strcpy(out->status_text, "Power Unknown", sizeof(out->status_text));
    }

    if ((!st->info.ec_present && !mmio_present) || sysinfo_cap == 0) {
        ua_strcpy(out->diag_reg, "EC none", sizeof(out->diag_reg));
        return;
    }

    const UAcpiAmlSummary *aml = &st->aml;
    const UAcpiBatMap *bm = &aml->bat_map;
    usize dp = 0;
    bool used_mmio = false;

    if (aml->bat_map_init && aml->ec_field_count > 0) {
        /* Priority 1: remaining capacity / full (or design) capacity */
        u32 rem = 0, full = 0;
        i16 ref_full_lo = (bm->full_lo >= 0) ? bm->full_lo : bm->design_lo;
        i16 ref_full_hi = (bm->full_lo >= 0) ? bm->full_hi : bm->design_hi;
        if (bm->rem_lo >= 0 && ref_full_lo >= 0 &&
            read_ec_val_pair(sysinfo_cap, aml, bm->rem_lo, bm->rem_hi, &rem) &&
            read_ec_val_pair(sysinfo_cap, aml, ref_full_lo, ref_full_hi, &full)) {
            if (rem != 0xFFFFU && full != 0xFFFFU && full >= 100U && full <= 65000U &&
                rem <= full + (full / 10U)) {
                u32 pct = (rem * 100U + (full / 2U)) / full;
                if (pct > 100U) pct = 100U;
                out->pct_valid = 1;
                out->pct = (u8)pct;
                out->cap_valid = 1;
                out->rem_cap = (u16)(rem > 65535U ? 65535U : rem);
                out->full_cap = (u16)full;
                out->has_battery = 1;
                if (aml->ec_fields[bm->rem_lo].is_mmio) used_mmio = true;
                ua_strcpy(out->source, used_mmio ? "BAT0 (EC MMIO)" : "BAT0 (DSDT EC)", sizeof(out->source));
                fmt_diag_field(out->diag_reg, &dp, sizeof(out->diag_reg), aml, bm->rem_lo);
                ua_append_ch(out->diag_reg, &dp, sizeof(out->diag_reg), '/');
                fmt_diag_field(out->diag_reg, &dp, sizeof(out->diag_reg), aml, ref_full_lo);
            }
        }

        /* Priority 2: direct RSOC (0..100%) */
        if (!out->pct_valid && bm->rsoc >= 0) {
            u32 rsoc = 0;
            if (read_ec_field_u32(sysinfo_cap, aml, bm->rsoc, &rsoc) && rsoc <= 100U) {
                out->pct_valid = 1;
                out->pct = (u8)rsoc;
                out->has_battery = 1;
                if (aml->ec_fields[bm->rsoc].is_mmio) used_mmio = true;
                ua_strcpy(out->source, used_mmio ? "BAT0 (EC MMIO)" : "BAT0 (DSDT EC)", sizeof(out->source));
                dp = 0;
                fmt_diag_field(out->diag_reg, &dp, sizeof(out->diag_reg), aml, bm->rsoc);
            }
        }

        /* Read voltage if mapped */
        if (bm->volt_lo >= 0) {
            u32 mv = 0;
            if (read_ec_val_pair(sysinfo_cap, aml, bm->volt_lo, bm->volt_hi, &mv) &&
                mv >= 2000U && mv <= 30000U) {
                out->volt_valid = 1;
                out->voltage_mv = (u16)mv;
            }
        }

        /* Read AC / charging / discharging status bits */
        u32 acv = 0, stv = 0;
        bool has_acv = read_ec_field_u32(sysinfo_cap, aml, bm->ac_bit, &acv);
        bool has_stv = read_ec_field_u32(sysinfo_cap, aml, bm->state, &stv);
        if (has_acv && (acv & 1U)) out->ac_online = 1;

        if (bm->state >= 0 && (u32)bm->state < aml->ec_field_count &&
            aml->ec_fields[bm->state].bit_len == 16U) {
            /* Smart Battery Specification (SBS v1.1) 16-bit BatteryStatus:
             *   bit 5 (0x0020) = FULLY_CHARGED
             *   bit 6 (0x0040) = DISCHARGING
             * Refined with signed 16-bit current (e.g. B0CC mA) when present. */
            if (aml->ec_fields[bm->state].is_mmio) {
                used_mmio = true;
                if (out->has_battery) ua_strcpy(out->source, "BAT0 (EC MMIO)", sizeof(out->source));
            }
            u32 rate_raw = 0;
            bool has_rate = (bm->rate_lo >= 0 && (u32)bm->rate_lo < aml->ec_field_count &&
                             aml->ec_fields[bm->rate_lo].bit_len == 16U &&
                             read_ec_field_u32(sysinfo_cap, aml, bm->rate_lo, &rate_raw));
            i16 curr_ma = (i16)(rate_raw & 0xFFFFU);
            if (has_rate && curr_ma < -5) {
                out->discharging = 1;
                out->charging = 0;
            } else if (has_rate && curr_ma > 5) {
                out->charging = 1;
                out->discharging = 0;
            } else if (has_stv && (stv & 0x0020U)) {
                out->full = 1;
            } else if (has_stv && (stv & 0x0040U)) {
                out->discharging = 1;
            } else if (has_acv && out->ac_online) {
                out->charging = 1;
            }
        } else if (has_stv) {
            if (stv & 0x02U) out->charging = 1;
            else if (stv & 0x01U) out->discharging = 1;
        } else {
            u32 cv = 0, dv = 0, fv = 0;
            if (read_ec_field_u32(sysinfo_cap, aml, bm->chg_bit, &cv) && (cv & 1U)) out->charging = 1;
            if (read_ec_field_u32(sysinfo_cap, aml, bm->dischg_bit, &dv) && (dv & 1U)) out->discharging = 1;
            if (read_ec_field_u32(sysinfo_cap, aml, bm->full_bit, &fv) && (fv & 1U)) out->full = 1;
        }

        if (out->charging) {
            out->has_battery = 1;
            out->ac_online = 1;
            ua_strcpy(out->status_text, "Charging", sizeof(out->status_text));
        } else if (out->discharging) {
            out->has_battery = 1;
            ua_strcpy(out->status_text, "Discharging", sizeof(out->status_text));
        } else if (out->full || (out->pct_valid && out->pct >= 99 && (!has_acv || out->ac_online))) {
            out->full = 1;
            if (!has_acv || out->ac_online) out->ac_online = 1;
            ua_strcpy(out->status_text, "Fully Charged", sizeof(out->status_text));
        } else if (out->pct_valid) {
            ua_strcpy(out->status_text, out->ac_online ? "On AC Power" : "On Battery", sizeof(out->status_text));
        } else if (has_acv) {
            ua_strcpy(out->status_text, out->ac_online ? "On AC Power" : "On Battery", sizeof(out->status_text));
        } else if (!orig_has_bat && !is_mobile) {
            out->ac_online = 1;
            ua_strcpy(out->source, "AC Power (ACPI)", sizeof(out->source));
            ua_strcpy(out->status_text, "AC Power", sizeof(out->status_text));
        }

        if (dp == 0) {
            if (!orig_has_bat && is_mobile) {
                ua_append(out->diag_reg, &dp, sizeof(out->diag_reg), "no PNP0C0A (ECf=");
                ua_append_u64(out->diag_reg, &dp, sizeof(out->diag_reg), aml->ec_field_count);
                ua_append_ch(out->diag_reg, &dp, sizeof(out->diag_reg), ')');
            } else {
                ua_append(out->diag_reg, &dp, sizeof(out->diag_reg), "EC:");
                ua_append_u64(out->diag_reg, &dp, sizeof(out->diag_reg), aml->ec_field_count);
                for (u32 i = 0; i < aml->ec_field_count && i < 3 && dp + 6 < sizeof(out->diag_reg); i++) {
                    ua_append_ch(out->diag_reg, &dp, sizeof(out->diag_reg), ' ');
                    ua_append(out->diag_reg, &dp, sizeof(out->diag_reg), aml->ec_fields[i].name);
                }
            }
        }
        return;
    }

    if (!st->info.ec_present) {
        ua_strcpy(out->diag_reg, (st->ec_mmio.present || st->info.ec_mmio_present) ? "MMIO no fields" : "EC none", sizeof(out->diag_reg));
        return;
    }

    /* Fallback only when no DSDT EmbeddedControl fields were parsed */
    u8 bstat = 0, ac_reg = 0, rsoc = 0;
    bool ok_rsoc = ec_read_u8(sysinfo_cap, 0x05U, &rsoc);
    u8 used_reg = 0x05U;
    if (!ok_rsoc || rsoc == 0 || rsoc > 100) {
        ok_rsoc = ec_read_u8(sysinfo_cap, 0x20U, &rsoc);
        used_reg = 0x20U;
    }
    bool ok_st = ec_read_u8(sysinfo_cap, 0x04U, &bstat);
    bool ok_ac = ec_read_u8(sysinfo_cap, 0x03U, &ac_reg);

    if (ok_rsoc && rsoc >= 1 && rsoc <= 100) {
        out->pct_valid = 1;
        out->pct = rsoc;
        out->has_battery = 1;
        ua_strcpy(out->source, "BAT0 (ACPI EC)", sizeof(out->source));
        ua_append(out->diag_reg, &dp, sizeof(out->diag_reg), "reg 0x");
        ua_append_hex(out->diag_reg, &dp, sizeof(out->diag_reg), used_reg, 2);
        if (ok_ac && (ac_reg & 0x01U)) out->ac_online = 1;
        if (ok_st && (bstat & 0x02U)) {
            out->charging = 1;
            out->ac_online = 1;
            ua_strcpy(out->status_text, "Charging", sizeof(out->status_text));
        } else if (ok_st && (bstat & 0x01U)) {
            out->discharging = 1;
            ua_strcpy(out->status_text, "Discharging", sizeof(out->status_text));
        } else if (out->pct >= 99 && (!ok_ac || out->ac_online)) {
            out->full = 1;
            out->ac_online = 1;
            ua_strcpy(out->status_text, "Fully Charged", sizeof(out->status_text));
        } else {
            ua_strcpy(out->status_text, out->ac_online ? "On AC Power" : "On Battery", sizeof(out->status_text));
        }
    } else if (!orig_has_bat && !is_mobile) {
        out->ac_online = 1;
        ua_strcpy(out->source, "AC Power (ACPI)", sizeof(out->source));
        ua_strcpy(out->status_text, "AC Power", sizeof(out->status_text));
        ua_strcpy(out->diag_reg, "no PNP0C0A", sizeof(out->diag_reg));
    } else {
        ua_strcpy(out->diag_reg, !orig_has_bat ? "no PNP0C0A (ECf=0)" : "no EC map", sizeof(out->diag_reg));
    }
}

usize uacpi_fmt_battery(const UAcpiState *st, const UAcpiBattery *bat, char *buf, usize cap) {
    usize p = 0;
    if (!cap) return 0;
    buf[0] = 0;
    if (!bat) return 0;
    ua_append(buf, &p, cap, "Battery & Power Status:\n");
    ua_append(buf, &p, cap, "  Source:   "); ua_append(buf, &p, cap, bat->source);
    ua_append(buf, &p, cap, "\n  State:    "); ua_append(buf, &p, cap, bat->status_text);
    if (bat->pct_valid) {
        ua_append(buf, &p, cap, " (");
        ua_append_u64(buf, &p, cap, bat->pct);
        ua_append(buf, &p, cap, "%)");
    }
    if (bat->cap_valid) {
        ua_append(buf, &p, cap, "\n  Capacity: ");
        ua_append_u64(buf, &p, cap, bat->rem_cap);
        ua_append(buf, &p, cap, " / ");
        ua_append_u64(buf, &p, cap, bat->full_cap);
    }
    if (bat->volt_valid) {
        ua_append(buf, &p, cap, "\n  Voltage:  ");
        ua_append_u64(buf, &p, cap, bat->voltage_mv);
        ua_append(buf, &p, cap, " mV");
    }
    ua_append(buf, &p, cap, "\n  Battery:  "); ua_append(buf, &p, cap, bat->has_battery ? "PNP0C0A present" : "none");
    ua_append(buf, &p, cap, "  AC_Dev="); ua_append(buf, &p, cap, bat->has_ac_dev ? "yes" : "no");
    ua_append(buf, &p, cap, "  Lid="); ua_append(buf, &p, cap, bat->has_lid ? "yes" : "no");
    ua_append(buf, &p, cap, "\n  EC:       "); ua_append(buf, &p, cap, bat->has_ec ? "present" : "none");
    if (st && st->info.ec_present) {
        ua_append(buf, &p, cap, " (cmd=0x"); ua_append_hex(buf, &p, cap, st->info.ec_cmd_port, 2);
        ua_append(buf, &p, cap, " data=0x"); ua_append_hex(buf, &p, cap, st->info.ec_data_port, 2);
        ua_append(buf, &p, cap, ")");
    }
    if (st && (st->ec_mmio.present || st->info.ec_mmio_present)) {
        u64 mphys = st->ec_mmio.present ? st->ec_mmio.phys : st->info.ec_mmio_phys;
        ua_append(buf, &p, cap, "  MMIO=0x"); ua_append_hex(buf, &p, cap, mphys, 8);
        ua_append(buf, &p, cap, " (");
        ua_append(buf, &p, cap, st->ec_mmio.region[0] ? st->ec_mmio.region : "-");
        ua_append(buf, &p, cap, ")");
    } else if (st && st->ec_mmio.ramb_val != 0) {
        ua_append(buf, &p, cap, "  RAMB=0x"); ua_append_hex(buf, &p, cap, st->ec_mmio.ramb_val, 8);
    }
    if (bat->diag_reg[0]) {
        ua_append(buf, &p, cap, "  Map="); ua_append(buf, &p, cap, bat->diag_reg);
    }
    if (st) {
        ua_append(buf, &p, cap, "  Profile="); ua_append(buf, &p, cap, uacpi_profile_name(st->info.preferred_pm_profile));
        ua_append(buf, &p, cap, "\n  AML:      tables=");
        ua_append_u64(buf, &p, cap, st->aml.tables_parsed);
        ua_append(buf, &p, cap, " (");
        ua_append_u64(buf, &p, cap, st->aml.aml_bytes_parsed);
        ua_append(buf, &p, cap, " B) devs=");
        ua_append_u64(buf, &p, cap, st->aml.dev_count);
        ua_append(buf, &p, cap, " ec_regs=");
        ua_append_u64(buf, &p, cap, st->aml.ec_region_count);
        ua_append(buf, &p, cap, " ec_fields=");
        ua_append_u64(buf, &p, cap, st->aml.ec_field_count);
    }
    ua_append(buf, &p, cap, "\n");
    return p;
}

const char *uacpi_profile_name(u8 profile) {
    switch (profile) {
    case 1: return "Desktop";
    case 2: return "Mobile";
    case 3: return "Workstation";
    case 4: return "Enterprise";
    case 5: return "SOHO";
    case 6: return "Appliance";
    case 7: return "Performance";
    case 8: return "Tablet";
    default: return "Unspecified";
    }
}

const char *uacpi_dev_kind_name(u32 kind) {
    switch (kind) {
    case UACPI_DEV_BATTERY:   return "Battery";
    case UACPI_DEV_AC:        return "AC Adapter";
    case UACPI_DEV_EC:        return "Embedded Ctrl";
    case UACPI_DEV_PWRBTN:    return "Power Button";
    case UACPI_DEV_SLPBTN:    return "Sleep Button";
    case UACPI_DEV_LID:       return "Lid Switch";
    case UACPI_DEV_PCI_ROOT:  return "PCIe Root";
    case UACPI_DEV_THERMAL:   return "Thermal Zone";
    case UACPI_DEV_INPUT_I2C: return "I2C Input";
    default:                  return "Device";
    }
}

usize uacpi_fmt_summary(const UAcpiState *st, char *buf, usize cap) {
    usize p = 0;
    if (!cap) return 0;
    buf[0] = 0;
    if (!st || !st->info.valid) {
        ua_append(buf, &p, cap, "  ACPI not available\n");
        return p;
    }
    const OliveAcpiInfo *in = &st->info;
    const OliveAcpiTelemetry *t = &st->tel;

    ua_append(buf, &p, cap, "ACPI Firmware (userspace AML parser):\n");
    ua_append(buf, &p, cap, "  RSDP:     rev=");
    ua_append_u64(buf, &p, cap, in->rsdp_revision);
    ua_append(buf, &p, cap, (in->flags & OLIVE_ACPI_FLAG_XSDT) ? " (XSDT)" : " (RSDT)");
    ua_append(buf, &p, cap, "  OEM=");
    ua_append(buf, &p, cap, in->rsdp_oem_id);
    ua_append(buf, &p, cap, "  Profile=");
    ua_append(buf, &p, cap, uacpi_profile_name(in->preferred_pm_profile));
    ua_append(buf, &p, cap, "\n  Tables:   ");
    ua_append_u64(buf, &p, cap, in->table_count);
    ua_append(buf, &p, cap, "  CPUs=");
    ua_append_u64(buf, &p, cap, in->cpu_count);
    ua_append(buf, &p, cap, "  IOAPIC=");
    ua_append_u64(buf, &p, cap, in->ioapic_count);
    ua_append(buf, &p, cap, "  SCI=IRQ");
    ua_append_u64(buf, &p, cap, in->sci_int);
    ua_append(buf, &p, cap, "  8042=");
    ua_append(buf, &p, cap, in->has_8042 ? "yes" : "no");
    ua_append(buf, &p, cap, "\n  Sleep:    ");
    bool any_s = false;
    for (int s = 0; s < 6; s++) {
        if (st->aml.sleep[s].present) {
            ua_append_ch(buf, &p, cap, 'S');
            ua_append_u64(buf, &p, cap, (u64)s);
            ua_append_ch(buf, &p, cap, ' ');
            any_s = true;
        }
    }
    if (!any_s && in->has_s5) {
        ua_append(buf, &p, cap, "S5(typa=");
        ua_append_u64(buf, &p, cap, in->s5_typa);
        ua_append(buf, &p, cap, ") ");
    } else if (in->has_s5) {
        ua_append(buf, &p, cap, "(S5 ready)");
    }
    if (in->low_power_s0_idle) {
        ua_append(buf, &p, cap, "  S0ix=yes");
    }
    if (st->aml.has_lid) {
        ua_append(buf, &p, cap, "  Lid=");
        ua_append(buf, &p, cap, st->aml.lid_map.dev_name[0] ? st->aml.lid_map.dev_name : "PNP0C0D");
    }
    ua_append(buf, &p, cap, "\n  AML:      ");
    ua_append_u64(buf, &p, cap, st->aml.tables_parsed);
    ua_append(buf, &p, cap, " tables, ");
    ua_append_u64(buf, &p, cap, st->aml.aml_bytes_parsed);
    ua_append(buf, &p, cap, " B -> ");
    ua_append_u64(buf, &p, cap, st->aml.dev_count);
    ua_append(buf, &p, cap, " devs, ");
    ua_append_u64(buf, &p, cap, st->aml.ec_field_count);
    ua_append(buf, &p, cap, " ECf, ");
    ua_append_u64(buf, &p, cap, st->aml.thermal_zones);
    ua_append(buf, &p, cap, " thermal\n  PM Timer: ");
    if (t->pm_timer_valid) {
        ua_append_u64(buf, &p, cap, t->pm_timer_ticks);
        ua_append(buf, &p, cap, " ticks (3.579545 MHz, ");
        ua_append(buf, &p, cap, t->pm_timer_32 ? "32-bit)\n" : "24-bit)\n");
    } else {
        ua_append(buf, &p, cap, "unavailable\n");
    }
    ua_append(buf, &p, cap, "  PM1:      ");
    if (t->pm1_valid) {
        ua_append(buf, &p, cap, "sts=0x"); ua_append_hex(buf, &p, cap, t->pm1_sts, 4);
        ua_append(buf, &p, cap, "  en=0x"); ua_append_hex(buf, &p, cap, t->pm1_en, 4);
        ua_append(buf, &p, cap, "  cnt=0x"); ua_append_hex(buf, &p, cap, t->pm1_cnt, 4);
        ua_append(buf, &p, cap, "\n");
    } else {
        ua_append(buf, &p, cap, "unavailable\n");
    }
    ua_append(buf, &p, cap, "  Thermal:  ");
    if (t->pkg_temp_valid || t->cpu_temp_valid) {
        if (t->cpu_temp_valid) {
            ua_append(buf, &p, cap, "core=");
            ua_append_u64(buf, &p, cap, (u64)(t->cpu_temp_c > 0 ? t->cpu_temp_c : 0));
            ua_append(buf, &p, cap, "C  ");
        }
        if (t->pkg_temp_valid) {
            ua_append(buf, &p, cap, "pkg=");
            ua_append_u64(buf, &p, cap, (u64)(t->pkg_temp_c > 0 ? t->pkg_temp_c : 0));
            ua_append(buf, &p, cap, "C  ");
        }
        ua_append(buf, &p, cap, "TjMax=");
        ua_append_u64(buf, &p, cap, (u64)(t->tj_max_c > 0 ? t->tj_max_c : 0));
        ua_append(buf, &p, cap, "C\n");
    } else {
        ua_append(buf, &p, cap, "Intel DTS not exposed on this CPU\n");
    }
    ua_append(buf, &p, cap, "  EC:       ");
    if (in->ec_present) {
        ua_append(buf, &p, cap, "cmd=0x"); ua_append_hex(buf, &p, cap, in->ec_cmd_port, 2);
        ua_append(buf, &p, cap, " data=0x"); ua_append_hex(buf, &p, cap, in->ec_data_port, 2);
        if (t->ec_present) {
            ua_append(buf, &p, cap, " status=0x"); ua_append_hex(buf, &p, cap, t->ec_status, 2);
        }
        ua_append(buf, &p, cap, "\n");
    } else {
        ua_append(buf, &p, cap, "not present\n");
    }
    return p;
}

usize uacpi_fmt_tables(const OliveAcpiInfo *info, char *buf, usize cap) {
    usize p = 0;
    if (!cap) return 0;
    buf[0] = 0;
    ua_append(buf, &p, cap, "  #  SIG   REV  LEN      OEM     TABLE_ID  CHK\n");
    for (u32 i = 0; i < info->table_count && p + 64 < cap; i++) {
        const OliveAcpiTableDesc *t = &info->tables[i];
        usize ls = p;
        ua_append(buf, &p, cap, "  ");
        if (i < 10) ua_append_ch(buf, &p, cap, ' ');
        ua_append_u64(buf, &p, cap, i);
        ua_pad_to(buf, &p, cap, ls, 5);
        ua_append(buf, &p, cap, t->signature);
        ua_pad_to(buf, &p, cap, ls, 11);
        ua_append_u64(buf, &p, cap, t->revision);
        ua_pad_to(buf, &p, cap, ls, 16);
        ua_append_u64(buf, &p, cap, t->length);
        ua_pad_to(buf, &p, cap, ls, 25);
        ua_append(buf, &p, cap, t->oem_id);
        ua_pad_to(buf, &p, cap, ls, 33);
        ua_append(buf, &p, cap, t->oem_table_id);
        ua_pad_to(buf, &p, cap, ls, 43);
        ua_append(buf, &p, cap, t->checksum_ok ? "OK\n" : "BAD\n");
    }
    return p;
}

usize uacpi_fmt_devices(const UAcpiAmlSummary *aml, char *buf, usize cap) {
    usize p = 0;
    if (!cap) return 0;
    buf[0] = 0;
    if (aml->dev_count == 0) {
        ua_append(buf, &p, cap, "  (no AML devices parsed)\n");
        return p;
    }
    for (u32 i = 0; i < aml->dev_count && p + 48 < cap; i++) {
        const UAcpiDevice *d = &aml->devs[i];
        usize ls = p;
        ua_append(buf, &p, cap, "  ");
        ua_append(buf, &p, cap, d->name);
        ua_pad_to(buf, &p, cap, ls, 16);
        ua_append(buf, &p, cap, d->hid[0] ? d->hid : "-");
        ua_pad_to(buf, &p, cap, ls, 28);
        ua_append(buf, &p, cap, uacpi_dev_kind_name(d->kind));
        ua_append(buf, &p, cap, "\n");
    }
    return p;
}

usize uacpi_fmt_thermal(const UAcpiState *st, char *buf, usize cap) {
    usize p = 0;
    if (!cap) return 0;
    buf[0] = 0;
    const OliveAcpiTelemetry *t = &st->tel;
    ua_append(buf, &p, cap, "Thermal & Power Telemetry:\n");
    if (t->cpu_temp_valid) {
        ua_append(buf, &p, cap, "  Core DTS: ");
        if (t->cpu_temp_c < 0) { ua_append(buf, &p, cap, "-"); ua_append_u64(buf, &p, cap, (u64)(-(t->cpu_temp_c + 1)) + 1ULL); }
        else ua_append_u64(buf, &p, cap, (u64)t->cpu_temp_c);
        ua_append(buf, &p, cap, " C (TjMax=");
        if (t->tj_max_c < 0) { ua_append(buf, &p, cap, "-"); ua_append_u64(buf, &p, cap, (u64)(-(t->tj_max_c + 1)) + 1ULL); }
        else ua_append_u64(buf, &p, cap, (u64)t->tj_max_c);
        ua_append(buf, &p, cap, " C)\n");
    }
    if (t->pkg_temp_valid) {
        ua_append(buf, &p, cap, "  Pkg DTS:  ");
        if (t->pkg_temp_c < 0) { ua_append(buf, &p, cap, "-"); ua_append_u64(buf, &p, cap, (u64)(-(t->pkg_temp_c + 1)) + 1ULL); }
        else ua_append_u64(buf, &p, cap, (u64)t->pkg_temp_c);
        ua_append(buf, &p, cap, " C\n");
    }
    if (!t->cpu_temp_valid && !t->pkg_temp_valid) {
        ua_append(buf, &p, cap, "  DTS:      unavailable (QEMU or no CPUID.06h DTS)\n");
    }
    ua_append(buf, &p, cap, "  HWP="); ua_append(buf, &p, cap, t->hwp_supported ? "yes" : "no");
    ua_append(buf, &p, cap, "  Turbo="); ua_append(buf, &p, cap, t->turbo_supported ? "yes" : "no");
    ua_append(buf, &p, cap, "  AML_Zones="); ua_append_u64(buf, &p, cap, st->aml.thermal_zones);
    ua_append(buf, &p, cap, "\n  PM Timer: ");
    if (t->pm_timer_valid) {
        ua_append_u64(buf, &p, cap, t->pm_timer_ticks);
        ua_append(buf, &p, cap, " ticks @ 3579545 Hz\n");
    } else {
        ua_append(buf, &p, cap, "unavailable\n");
    }
    if (t->mperf != 0 || t->aperf != 0) {
        ua_append(buf, &p, cap, "  APERF=0x"); ua_append_hex(buf, &p, cap, t->aperf, 16);
        ua_append(buf, &p, cap, "  MPERF=0x"); ua_append_hex(buf, &p, cap, t->mperf, 16);
        ua_append(buf, &p, cap, "\n");
    }
    return p;
}

usize uacpi_fmt_hex_dump(const u8 *data, usize len, u32 base_off, char *buf, usize cap) {
    usize p = 0;
    if (!cap) return 0;
    buf[0] = 0;
    for (usize off = 0; off < len && p + 80 < cap; off += 16) {
        ua_append(buf, &p, cap, "  ");
        ua_append_hex(buf, &p, cap, (u64)(base_off + off), 4);
        ua_append(buf, &p, cap, ": ");
        for (usize j = 0; j < 16; j++) {
            if (off + j < len) {
                ua_append_hex(buf, &p, cap, data[off + j], 2);
                ua_append_ch(buf, &p, cap, ' ');
            } else {
                ua_append(buf, &p, cap, "   ");
            }
        }
        ua_append_ch(buf, &p, cap, ' ');
        for (usize j = 0; j < 16 && off + j < len; j++) {
            u8 c = data[off + j];
            ua_append_ch(buf, &p, cap, (c >= 0x20 && c < 0x7F) ? (char)c : '.');
        }
        ua_append_ch(buf, &p, cap, '\n');
    }
    (void)ua_strlen;
    return p;
}

/* ==================== ACPI Battery & EC Diagnostic (batdebug) ==================== */

#define BD_SCOPE_MAX       24
#define BD_MAX_INT_REGS    48
#define BD_MAX_DEVS_EMIT   40
#define BD_MAX_METH_EMIT   24
#define BD_MAX_FAIL_EMIT   8
#define BD_MAX_METH_HEX    160

typedef struct {
    usize end_off;
    char  name[16];
    u8    is_dev;
} BdScope;

static char g_bd_int_regs[BD_MAX_INT_REGS][5];
static u32  g_bd_int_reg_cnt = 0;
static char g_bd_line[256];
static char g_bd_refs[24][5];

static char bd_upper(char c) {
    return (c >= 'a' && c <= 'z') ? (char)(c - 32) : c;
}

static bool bd_contains_ci(const char *hay, const char *needle) {
    if (!hay || !needle || !needle[0]) return false;
    for (usize i = 0; hay[i]; i++) {
        usize j = 0;
        while (needle[j] && hay[i + j] && bd_upper(hay[i + j]) == bd_upper(needle[j])) j++;
        if (!needle[j]) return true;
    }
    return false;
}

static bool bd_starts_ci(const char *s, const char *pfx) {
    while (*pfx) {
        if (bd_upper(*s++) != bd_upper(*pfx++)) return false;
    }
    return true;
}

static const char *bd_rspace_name(u8 sp) {
    switch (sp) {
    case 0x00: return "SysMem";
    case 0x01: return "SysIO";
    case 0x02: return "PCI";
    case 0x03: return "EC";
    case 0x04: return "SMBus";
    case 0x05: return "CMOS";
    case 0x06: return "PciBar";
    case 0x07: return "IPMI";
    case 0x08: return "GPIO";
    case 0x09: return "GSB";
    case 0x0A: return "PCC";
    default:   return (sp >= 0x80U) ? "OEM" : "Unk";
    }
}

static bool bd_is_interesting_name(const char *s) {
    static const char *const k_kw[] = {
        "EC0", "H_EC", "ECW", "ERAM", "PECM", "RAMW", "ECOR",
        "RAM", "BAT", "ADP", "AC0", "AC_", "PWR", "CHG",
        "SMB", "I2C", "GSB", "ASUS", "ATKD", "LID", "ESPI", "LPCB",
        "SIO", "WM", "NVS"
    };
    for (usize i = 0; i < sizeof(k_kw) / sizeof(k_kw[0]); i++) {
        if (bd_contains_ci(s, k_kw[i])) return true;
    }
    return false;
}

static bool bd_is_interesting_dev(const char *name, const char *hid, const char *cid) {
    const char *ids[2] = { hid, cid };
    for (int k = 0; k < 2; k++) {
        const char *id = ids[k];
        if (!id || !id[0]) continue;
        if (ua_eq(id, "PNP0C09") || ua_eq(id, "PNP0C0A") || ua_eq(id, "ACPI0003") ||
            ua_eq(id, "PNP0C0D") || ua_eq(id, "ACPI0001") || ua_eq(id, "ACPI0002") ||
            bd_starts_ci(id, "INTC") || bd_starts_ci(id, "INT3") || bd_starts_ci(id, "8086")) {
            return true;
        }
    }
    static const char *const k_dkw[] = {
        "EC", "BAT", "ADP", "AC0", "CHG", "LID", "SMB", "I2C", "LPCB", "ESPI", "ATKD"
    };
    for (usize i = 0; i < sizeof(k_dkw) / sizeof(k_dkw[0]); i++) {
        if (bd_contains_ci(name, k_dkw[i])) return true;
    }
    return false;
}

static bool bd_is_primary_method(const char seg[5]) {
    static const char *const k_pri[] = {
        "_BST", "_BIF", "_BIX", "_PSR",
        "FBST", "FBIF", "UPBS", "UPBI", "GBST", "GBIF", "BT_P"
    };
    for (usize i = 0; i < sizeof(k_pri) / sizeof(k_pri[0]); i++) {
        if (ua_eq4(seg, k_pri[i])) return true;
    }
    return false;
}

static bool bd_is_interesting_method(const char seg[5], const char *scope_path) {
    if (ua_eq4(seg, "_DSM") || ua_eq4(seg, "_OSC")) return false;
    bool in_pwr = bd_contains_ci(scope_path, "BAT") || bd_contains_ci(scope_path, "EC0") ||
                  bd_contains_ci(scope_path, "EC_") || bd_contains_ci(scope_path, "ADP") ||
                  bd_contains_ci(scope_path, "AC0") || bd_contains_ci(scope_path, "CHG");
    if (ua_eq4(seg, "_STA") || ua_eq4(seg, "_CRS") || ua_eq4(seg, "_REG")) {
        return in_pwr;
    }
    static const char *const k_ms[] = {
        "_BST", "_BIF", "_BIX", "_BTP", "_PSR",
        "FBST", "FBIF", "FBIX", "UPBS", "UPBI", "GBST", "GBIF",
        "RBYT", "WBYT", "RECB", "RE1B", "ECRD", "ECWR", "RAMR", "RAMW",
        "BSTA", "BTST", "ACST", "BIF0", "BST0", "BIX0", "RBAT", "GBAT",
        "SBRW", "ECBR", "MHPF", "RDEC", "WREC", "EC0R", "SMBR", "SMBW"
    };
    for (usize i = 0; i < sizeof(k_ms) / sizeof(k_ms[0]); i++) {
        if (ua_eq4(seg, k_ms[i])) return true;
    }
    return in_pwr;
}

static void bd_scope_fmt(const BdScope *stk, int sp, char *out, usize cap) {
    if (!cap) return;
    usize p = 0;
    out[0] = 0;
    for (int i = 0; i < sp; i++) {
        if (!stk[i].name[0]) continue;
        if (p > 0) ua_append_ch(out, &p, cap, '.');
        ua_append(out, &p, cap, stk[i].name);
    }
    if (p == 0) ua_strcpy(out, "\\", cap);
}

static bool bd_has_int_reg(const char seg[5]) {
    for (u32 i = 0; i < g_bd_int_reg_cnt; i++) {
        if (ua_eq4(g_bd_int_regs[i], seg)) return true;
    }
    return false;
}

static void bd_add_int_reg(const char seg[5]) {
    if (g_bd_int_reg_cnt >= BD_MAX_INT_REGS || bd_has_int_reg(seg)) return;
    ua_memcpy(g_bd_int_regs[g_bd_int_reg_cnt++], seg, 5);
}

static void bd_append_raw_hex(char *dst, usize *pos, usize cap, const u8 *p, usize avail, usize max_n) {
    usize n = avail < max_n ? avail : max_n;
    for (usize i = 0; i < n; i++) {
        if (i > 0) ua_append_ch(dst, pos, cap, ' ');
        ua_append_hex(dst, pos, cap, p[i], 2);
    }
}

static void bd_emit_field_entries(const u8 *aml, usize p, usize f_end, u32 max_items,
                                  UAcpiEmitFn emit, void *ctx) {
    u32 bit_pos = 0;
    u32 emitted = 0;
    u32 on_line = 0;
    u32 guard = 0;
    usize lp = 0;
    g_bd_line[0] = 0;
    while (p < f_end && guard < 1024U && emitted < max_items) {
        guard++;
        u8 b = aml[p];
        if (b == 0x00) { /* ReservedField */
            p++;
            usize skip = 0;
            if (!read_pkg_length(aml, f_end, &p, &skip) || skip > 8192U) break;
            bit_pos += (u32)skip;
        } else if (b == 0x01) {
            if (p + 3 > f_end) break;
            p += 3;
        } else if (b == 0x02) {
            break;
        } else if (b == 0x03) {
            if (p + 4 > f_end) break;
            p += 4;
        } else if (is_name_lead_char(b)) {
            char seg[5];
            if (!read_name_seg(aml, f_end, &p, seg)) break;
            usize blen = 0;
            if (!read_pkg_length(aml, f_end, &p, &blen) || blen == 0 || blen > 4096U) break;
            if (on_line == 0) {
                lp = 0;
                ua_append(g_bd_line, &lp, sizeof(g_bd_line), "  ");
            } else {
                ua_append_ch(g_bd_line, &lp, sizeof(g_bd_line), ' ');
            }
            ua_append(g_bd_line, &lp, sizeof(g_bd_line), seg);
            ua_append(g_bd_line, &lp, sizeof(g_bd_line), "@0x");
            ua_append_hex(g_bd_line, &lp, sizeof(g_bd_line), bit_pos / 8U, 2);
            ua_append_ch(g_bd_line, &lp, sizeof(g_bd_line), '.');
            ua_append_u64(g_bd_line, &lp, sizeof(g_bd_line), bit_pos % 8U);
            ua_append_ch(g_bd_line, &lp, sizeof(g_bd_line), ':');
            ua_append_u64(g_bd_line, &lp, sizeof(g_bd_line), blen);
            emitted++;
            on_line++;
            if (on_line >= 6) {
                emit(ctx, g_bd_line);
                on_line = 0;
            }
            bit_pos += (u32)blen;
        } else {
            break;
        }
    }
    if (on_line > 0) emit(ctx, g_bd_line);
}

static bool bd_read_hid_or_cid(const u8 *aml, usize end, usize *pos, char out[16]) {
    usize p = *pos;
    if (p < end && aml[p] == 0x12) { /* PackageOp */
        p++;
        usize pstart = p, plen = 0;
        if (read_pkg_length(aml, end, &p, &plen) && plen <= end - pstart) {
            usize pend = pstart + plen;
            if (p < pend) {
                u8 n = aml[p++];
                if (n > 0 && decode_hid_value(aml, pend, &p, out)) {
                    *pos = pend;
                    return true;
                }
            }
        }
        return false;
    }
    return decode_hid_value(aml, end, pos, out);
}

static void bd_scan_dev_info(const u8 *aml, usize dstart, usize dend,
                             char hid[16], char cid[16],
                             u16 ios[4], u32 *io_cnt,
                             u32 mems[4], u32 *mem_cnt) {
    hid[0] = 0; cid[0] = 0;
    *io_cnt = 0; *mem_cnt = 0;
    for (usize i = dstart; i < dend; i++) {
        /* Stop descending into child DeviceOp blocks */
        if (aml[i] == 0x5B && i + 1 < dend && aml[i + 1] == 0x82) {
            usize p = i + 2, ps = p, pl = 0;
            if (read_pkg_length(aml, dend, &p, &pl) && pl <= dend - ps && ps + pl > i) {
                i = ps + pl - 1;
                continue;
            }
        }
        if (aml[i] == 0x08 && i + 5 < dend) {
            usize p = i + 1;
            char nm[16], seg[5];
            if (read_name_string(aml, dend, &p, nm, seg)) {
                if (ua_eq4(seg, "_HID") && !hid[0]) {
                    (void)bd_read_hid_or_cid(aml, dend, &p, hid);
                } else if (ua_eq4(seg, "_CID") && !cid[0]) {
                    (void)bd_read_hid_or_cid(aml, dend, &p, cid);
                } else if (ua_eq4(seg, "_CRS") && p < dend && aml[p] == 0x11) {
                    usize q = p + 1, qs = q, ql = 0;
                    if (read_pkg_length(aml, dend, &q, &ql) && ql <= dend - qs) {
                        usize qe = qs + ql;
                        for (usize r = q; r < qe; r++) {
                            if (aml[r] == 0x47 && r + 8 <= qe && *io_cnt < 4) {
                                u16 lo = (u16)aml[r + 2] | ((u16)aml[r + 3] << 8);
                                u16 hi = (u16)aml[r + 4] | ((u16)aml[r + 5] << 8);
                                u8 ln = aml[r + 7];
                                if (lo == hi && ln >= 1 && lo >= 0x10 && lo <= 0xFFF) {
                                    ios[(*io_cnt)++] = lo;
                                    r += 7;
                                }
                            } else if (aml[r] == 0x86 && r + 12 <= qe && *mem_cnt < 4) {
                                u32 base = (u32)aml[r + 4] | ((u32)aml[r + 5] << 8) |
                                           ((u32)aml[r + 6] << 16) | ((u32)aml[r + 7] << 24);
                                if (base >= 0x10000U) {
                                    mems[(*mem_cnt)++] = base;
                                    r += 11;
                                }
                            }
                        }
                    }
                }
            }
        } else if (aml[i] == 0x14 && (!hid[0] || !cid[0])) {
            usize p = i + 1, ps = p, pl = 0;
            if (read_pkg_length(aml, dend, &p, &pl) && pl <= dend - ps) {
                usize me = ps + pl;
                char nm[16], seg[5];
                if (read_name_string(aml, me, &p, nm, seg) && p < me) {
                    p++;
                    if (ua_eq4(seg, "_HID") && !hid[0]) {
                        for (usize j = p; j < me; j++) {
                            if (aml[j] == 0xA4) {
                                usize q = j + 1;
                                if (decode_hid_value(aml, me, &q, hid)) break;
                            }
                        }
                    } else if (ua_eq4(seg, "_CID") && !cid[0]) {
                        for (usize j = p; j < me; j++) {
                            if (aml[j] == 0xA4) {
                                usize q = j + 1;
                                if (decode_hid_value(aml, me, &q, cid)) break;
                            }
                        }
                    }
                }
            }
        }
    }
}

static bool bd_ref_seen(u32 cnt, const char seg[5]) {
    for (u32 i = 0; i < cnt; i++) {
        if (ua_eq4(g_bd_refs[i], seg)) return true;
    }
    return false;
}

static void bd_emit_method_refs(const u8 *aml, usize start, usize end, UAcpiEmitFn emit, void *ctx) {
    u32 cnt = 0;
    for (usize i = start; i + 4 <= end && cnt < 24; i++) {
        u8 b = aml[i];
        if (b == 0x0D) { /* Skip StringPrefix */
            i++;
            while (i < end && aml[i] != 0) i++;
            continue;
        }
        if (b == 0x0A && i + 1 < end) { i += 1; continue; }
        if (b == 0x0B && i + 2 < end) { i += 2; continue; }
        if (b == 0x0C && i + 4 < end) { i += 4; continue; }
        if (b == 0x0E && i + 8 < end) { i += 8; continue; }
        if (is_name_lead_char(b) && is_name_char(aml[i + 1]) &&
            is_name_char(aml[i + 2]) && is_name_char(aml[i + 3])) {
            char seg[5];
            ua_memcpy(seg, aml + i, 4);
            seg[4] = 0;
            if (!bd_ref_seen(cnt, seg)) {
                ua_memcpy(g_bd_refs[cnt++], seg, 5);
            }
            i += 3;
        }
    }
    if (cnt == 0) return;
    usize lp = 0;
    g_bd_line[0] = 0;
    ua_append(g_bd_line, &lp, sizeof(g_bd_line), "  refs:");
    for (u32 i = 0; i < cnt; i++) {
        ua_append_ch(g_bd_line, &lp, sizeof(g_bd_line), ' ');
        ua_append(g_bd_line, &lp, sizeof(g_bd_line), g_bd_refs[i]);
    }
    emit(ctx, g_bd_line);
}

void uacpi_batdebug_aml(const u8 *aml, usize len, u32 table_idx,
                        const char *table_label, UAcpiEmitFn emit, void *ctx) {
    if (!aml || !emit || len == 0) return;
    g_bd_int_reg_cnt = 0;

    static BdScope stk[BD_SCOPE_MAX];
    char scope_path[64];
    int sp = 0;

    u32 cnt_opreg = 0, cnt_field = 0, cnt_idxfield = 0, cnt_bankfield = 0;
    u32 cnt_datareg = 0, cnt_dev = 0;
    u32 hist[13]; /* 0..10=spaces, 11=OEM(>=0x80), 12=Other/Fail */
    u32 parse_fail = 0, fail_emitted = 0, opreg_emitted = 0;
    ua_memset(hist, 0, sizeof(hist));

    /* ---- Pass A0: Fast opcode & RegionSpace histogram printed FIRST ---- */
    for (usize i = 0; i < len; i++) {
        u8 op = aml[i];
        if (op != 0x5B || i + 1 >= len) continue;
        u8 sub = aml[i + 1];
        if (sub == 0x82) cnt_dev++;
        else if (sub == 0x81) cnt_field++;
        else if (sub == 0x86) cnt_idxfield++;
        else if (sub == 0x87) cnt_bankfield++;
        else if (sub == 0x88) cnt_datareg++;
        else if (sub == 0x80) {
            cnt_opreg++;
            usize p = i + 2;
            char nm[16], seg[5];
            if (!read_name_string(aml, len, &p, nm, seg) || p >= len) {
                parse_fail++;
            } else {
                u8 rspace = aml[p];
                if (rspace <= 10) hist[rspace]++;
                else if (rspace >= 0x80U) hist[11]++;
                else hist[12]++;
            }
        }
    }

    /* Emit per-table opcode summary + RegionSpace histogram FIRST */
    {
        usize lp = 0;
        g_bd_line[0] = 0;
        ua_append(g_bd_line, &lp, sizeof(g_bd_line), "[BATDEBUG] t");
        ua_append_u64(g_bd_line, &lp, sizeof(g_bd_line), table_idx);
        ua_append_ch(g_bd_line, &lp, sizeof(g_bd_line), ' ');
        ua_append(g_bd_line, &lp, sizeof(g_bd_line), table_label ? table_label : "AML");
        ua_append(g_bd_line, &lp, sizeof(g_bd_line), " len=");
        ua_append_u64(g_bd_line, &lp, sizeof(g_bd_line), len);
        ua_append(g_bd_line, &lp, sizeof(g_bd_line), " opreg=");
        ua_append_u64(g_bd_line, &lp, sizeof(g_bd_line), cnt_opreg);
        ua_append(g_bd_line, &lp, sizeof(g_bd_line), " fld=");
        ua_append_u64(g_bd_line, &lp, sizeof(g_bd_line), cnt_field);
        ua_append(g_bd_line, &lp, sizeof(g_bd_line), " idx=");
        ua_append_u64(g_bd_line, &lp, sizeof(g_bd_line), cnt_idxfield);
        ua_append(g_bd_line, &lp, sizeof(g_bd_line), " bnk=");
        ua_append_u64(g_bd_line, &lp, sizeof(g_bd_line), cnt_bankfield);
        ua_append(g_bd_line, &lp, sizeof(g_bd_line), " dreg=");
        ua_append_u64(g_bd_line, &lp, sizeof(g_bd_line), cnt_datareg);
        ua_append(g_bd_line, &lp, sizeof(g_bd_line), " dev=");
        ua_append_u64(g_bd_line, &lp, sizeof(g_bd_line), cnt_dev);
        emit(ctx, g_bd_line);

        static const char *const k_hn[13] = {
            "SysMem", "SysIO", "PCI", "EC", "SMBus", "CMOS",
            "PciBar", "IPMI", "GPIO", "GSB", "PCC", "OEM", "Other"
        };
        lp = 0;
        g_bd_line[0] = 0;
        ua_append(g_bd_line, &lp, sizeof(g_bd_line), "  spaces:");
        bool any = false;
        for (int h = 0; h < 13; h++) {
            if (!hist[h]) continue;
            ua_append_ch(g_bd_line, &lp, sizeof(g_bd_line), ' ');
            ua_append(g_bd_line, &lp, sizeof(g_bd_line), k_hn[h]);
            ua_append_ch(g_bd_line, &lp, sizeof(g_bd_line), '=');
            ua_append_u64(g_bd_line, &lp, sizeof(g_bd_line), hist[h]);
            any = true;
        }
        if (parse_fail) {
            ua_append(g_bd_line, &lp, sizeof(g_bd_line), " ParseFail=");
            ua_append_u64(g_bd_line, &lp, sizeof(g_bd_line), parse_fail);
            any = true;
        }
        if (!any) ua_append(g_bd_line, &lp, sizeof(g_bd_line), " (none)");
        emit(ctx, g_bd_line);
    }

    /* ---- Pass A: Linear byte-by-byte OpRegion, IndexField, BankField, Field, DataRegion ---- */
    for (usize i = 0; i < len; i++) {
        while (sp > 0 && i >= stk[sp - 1].end_off) sp--;
        u8 op = aml[i];

        if (op == 0x10) { /* ScopeOp */
            usize p = i + 1, ps = p, pl = 0;
            if (read_pkg_length(aml, len, &p, &pl) && pl <= len - ps) {
                usize se = ps + pl;
                char nm[16], seg[5];
                if (read_name_string(aml, se, &p, nm, seg) && sp < BD_SCOPE_MAX && se > p) {
                    stk[sp].end_off = se;
                    ua_strcpy(stk[sp].name, nm, sizeof(stk[sp].name));
                    stk[sp].is_dev = 0;
                    sp++;
                }
            }
            continue;
        }
        if (op != 0x5B || i + 1 >= len) continue;
        u8 sub = aml[i + 1];

        if (sub == 0x82) { /* DeviceOp */
            usize p = i + 2, ps = p, pl = 0;
            if (read_pkg_length(aml, len, &p, &pl) && pl <= len - ps) {
                usize se = ps + pl;
                char nm[16], seg[5];
                if (read_name_string(aml, se, &p, nm, seg) && sp < BD_SCOPE_MAX && se > p) {
                    stk[sp].end_off = se;
                    ua_strcpy(stk[sp].name, nm, sizeof(stk[sp].name));
                    stk[sp].is_dev = 1;
                    sp++;
                }
            }
            continue;
        }

        if (sub == 0x80) { /* OperationRegionOp */
            bd_scope_fmt(stk, sp, scope_path, sizeof(scope_path));
            usize p = i + 2;
            char nm[16], seg[5];
            if (!read_name_string(aml, len, &p, nm, seg) || p >= len) {
                if (fail_emitted < BD_MAX_FAIL_EMIT) {
                    usize lp = 0;
                    g_bd_line[0] = 0;
                    ua_append(g_bd_line, &lp, sizeof(g_bd_line), "  t");
                    ua_append_u64(g_bd_line, &lp, sizeof(g_bd_line), table_idx);
                    ua_append(g_bd_line, &lp, sizeof(g_bd_line), " OpReg-PARSEFAIL @0x");
                    ua_append_hex(g_bd_line, &lp, sizeof(g_bd_line), i, 5);
                    ua_append(g_bd_line, &lp, sizeof(g_bd_line), " raw=");
                    bd_append_raw_hex(g_bd_line, &lp, sizeof(g_bd_line), aml + i, len - i, 16);
                    emit(ctx, g_bd_line);
                    fail_emitted++;
                }
                continue;
            }
            u8 rspace = aml[p++];
            u64 roff = 0, rlen = 0;
            bool got_off = read_aml_int(aml, len, &p, &roff);
            bool got_len = got_off ? read_aml_int(aml, len, &p, &rlen) : false;
            bool interesting = false;
            if (rspace == 0x02 || rspace == 0x05) {
                interesting = false; /* Skip PCI_Config & CMOS noise */
            } else if (rspace == 0x03 || rspace == 0x04 || rspace == 0x08 ||
                       rspace == 0x09 || rspace == 0x0A || rspace >= 0x80U) {
                interesting = true; /* EC, SMBus, GPIO, GSB, PCC, OEM */
            } else if (rspace == 0x00) {
                interesting = bd_is_interesting_name(nm) || bd_is_interesting_name(scope_path);
            } else if (rspace == 0x01) {
                interesting = bd_is_interesting_name(nm) || bd_is_interesting_name(scope_path) ||
                              (got_off && (roff == 0x62ULL || roff == 0x66ULL ||
                                           (roff >= 0x200ULL && roff <= 0x3FFULL)));
            }
            if (interesting) {
                bd_add_int_reg(seg);
                if (opreg_emitted < BD_MAX_INT_REGS) {
                    usize lp = 0;
                    g_bd_line[0] = 0;
                    ua_append(g_bd_line, &lp, sizeof(g_bd_line), "  t");
                    ua_append_u64(g_bd_line, &lp, sizeof(g_bd_line), table_idx);
                    ua_append_ch(g_bd_line, &lp, sizeof(g_bd_line), ' ');
                    ua_append(g_bd_line, &lp, sizeof(g_bd_line), scope_path);
                    ua_append(g_bd_line, &lp, sizeof(g_bd_line), " OpReg ");
                    ua_append(g_bd_line, &lp, sizeof(g_bd_line), nm);
                    ua_append(g_bd_line, &lp, sizeof(g_bd_line), " sp=0x");
                    ua_append_hex(g_bd_line, &lp, sizeof(g_bd_line), rspace, 2);
                    ua_append_ch(g_bd_line, &lp, sizeof(g_bd_line), '(');
                    ua_append(g_bd_line, &lp, sizeof(g_bd_line), bd_rspace_name(rspace));
                    ua_append(g_bd_line, &lp, sizeof(g_bd_line), ") off=");
                    if (got_off) {
                        ua_append(g_bd_line, &lp, sizeof(g_bd_line), "0x");
                        ua_append_hex(g_bd_line, &lp, sizeof(g_bd_line), roff,
                                      roff > 0xFFFFFFFFULL ? 16 : (roff > 0xFFFFULL ? 8 : 4));
                    } else ua_append(g_bd_line, &lp, sizeof(g_bd_line), "expr");
                    ua_append(g_bd_line, &lp, sizeof(g_bd_line), " len=");
                    if (got_len) {
                        ua_append(g_bd_line, &lp, sizeof(g_bd_line), "0x");
                        ua_append_hex(g_bd_line, &lp, sizeof(g_bd_line), rlen,
                                      rlen > 0xFFFFULL ? 8 : (rlen > 0xFFULL ? 4 : 2));
                    } else ua_append(g_bd_line, &lp, sizeof(g_bd_line), "expr");
                    ua_append(g_bd_line, &lp, sizeof(g_bd_line), " raw=");
                    bd_append_raw_hex(g_bd_line, &lp, sizeof(g_bd_line), aml + i, len - i, 12);
                    emit(ctx, g_bd_line);
                    opreg_emitted++;
                }
            }
            continue;
        }

        if (sub == 0x86) { /* IndexFieldOp */
            bd_scope_fmt(stk, sp, scope_path, sizeof(scope_path));
            usize p = i + 2, ps = p, pl = 0;
            if (read_pkg_length(aml, len, &p, &pl) && pl <= len - ps) {
                usize fe = ps + pl;
                char inm[16], iseg[5], dnm[16], dseg[5];
                if (read_name_string(aml, fe, &p, inm, iseg) &&
                    read_name_string(aml, fe, &p, dnm, dseg) && p < fe) {
                    u8 flags = aml[p++];
                    usize lp = 0;
                    g_bd_line[0] = 0;
                    ua_append(g_bd_line, &lp, sizeof(g_bd_line), "  t");
                    ua_append_u64(g_bd_line, &lp, sizeof(g_bd_line), table_idx);
                    ua_append_ch(g_bd_line, &lp, sizeof(g_bd_line), ' ');
                    ua_append(g_bd_line, &lp, sizeof(g_bd_line), scope_path);
                    ua_append(g_bd_line, &lp, sizeof(g_bd_line), " IndexField idx=");
                    ua_append(g_bd_line, &lp, sizeof(g_bd_line), inm);
                    ua_append(g_bd_line, &lp, sizeof(g_bd_line), " data=");
                    ua_append(g_bd_line, &lp, sizeof(g_bd_line), dnm);
                    ua_append(g_bd_line, &lp, sizeof(g_bd_line), " flags=0x");
                    ua_append_hex(g_bd_line, &lp, sizeof(g_bd_line), flags, 2);
                    emit(ctx, g_bd_line);
                    bd_emit_field_entries(aml, p, fe, 20, emit, ctx);
                }
            }
            continue;
        }

        if (sub == 0x87) { /* BankFieldOp */
            bd_scope_fmt(stk, sp, scope_path, sizeof(scope_path));
            usize p = i + 2, ps = p, pl = 0;
            if (read_pkg_length(aml, len, &p, &pl) && pl <= len - ps) {
                usize fe = ps + pl;
                char rnm[16], rseg[5], bnm[16], bseg[5];
                u64 bval = 0;
                if (read_name_string(aml, fe, &p, rnm, rseg) &&
                    read_name_string(aml, fe, &p, bnm, bseg) &&
                    read_aml_int(aml, fe, &p, &bval) && p < fe) {
                    u8 flags = aml[p++];
                    usize lp = 0;
                    g_bd_line[0] = 0;
                    ua_append(g_bd_line, &lp, sizeof(g_bd_line), "  t");
                    ua_append_u64(g_bd_line, &lp, sizeof(g_bd_line), table_idx);
                    ua_append_ch(g_bd_line, &lp, sizeof(g_bd_line), ' ');
                    ua_append(g_bd_line, &lp, sizeof(g_bd_line), scope_path);
                    ua_append(g_bd_line, &lp, sizeof(g_bd_line), " BankField reg=");
                    ua_append(g_bd_line, &lp, sizeof(g_bd_line), rnm);
                    ua_append(g_bd_line, &lp, sizeof(g_bd_line), " bank=");
                    ua_append(g_bd_line, &lp, sizeof(g_bd_line), bnm);
                    ua_append(g_bd_line, &lp, sizeof(g_bd_line), "=0x");
                    ua_append_hex(g_bd_line, &lp, sizeof(g_bd_line), bval, 2);
                    ua_append(g_bd_line, &lp, sizeof(g_bd_line), " flags=0x");
                    ua_append_hex(g_bd_line, &lp, sizeof(g_bd_line), flags, 2);
                    emit(ctx, g_bd_line);
                    bd_emit_field_entries(aml, p, fe, 20, emit, ctx);
                }
            }
            continue;
        }

        if (sub == 0x81) { /* FieldOp: emit only for interesting OpRegions */
            bd_scope_fmt(stk, sp, scope_path, sizeof(scope_path));
            usize p = i + 2, ps = p, pl = 0;
            if (read_pkg_length(aml, len, &p, &pl) && pl <= len - ps) {
                usize fe = ps + pl;
                char rnm[16], rseg[5];
                if (read_name_string(aml, fe, &p, rnm, rseg) && p < fe) {
                    u8 flags = aml[p++];
                    if (bd_has_int_reg(rseg)) {
                        u32 max_it = ua_eq4(rseg, "GNVS") ? 12U : 48U;
                        usize lp = 0;
                        g_bd_line[0] = 0;
                        ua_append(g_bd_line, &lp, sizeof(g_bd_line), "  t");
                        ua_append_u64(g_bd_line, &lp, sizeof(g_bd_line), table_idx);
                        ua_append_ch(g_bd_line, &lp, sizeof(g_bd_line), ' ');
                        ua_append(g_bd_line, &lp, sizeof(g_bd_line), scope_path);
                        ua_append(g_bd_line, &lp, sizeof(g_bd_line), " Field ");
                        ua_append(g_bd_line, &lp, sizeof(g_bd_line), rnm);
                        ua_append(g_bd_line, &lp, sizeof(g_bd_line), " flags=0x");
                        ua_append_hex(g_bd_line, &lp, sizeof(g_bd_line), flags, 2);
                        emit(ctx, g_bd_line);
                        bd_emit_field_entries(aml, p, fe, max_it, emit, ctx);
                    }
                }
            }
            continue;
        }

        if (sub == 0x88) { /* DataRegionOp */
            bd_scope_fmt(stk, sp, scope_path, sizeof(scope_path));
            usize p = i + 2;
            char nm[16], seg[5];
            if (read_name_string(aml, len, &p, nm, seg)) {
                usize lp = 0;
                g_bd_line[0] = 0;
                ua_append(g_bd_line, &lp, sizeof(g_bd_line), "  t");
                ua_append_u64(g_bd_line, &lp, sizeof(g_bd_line), table_idx);
                ua_append_ch(g_bd_line, &lp, sizeof(g_bd_line), ' ');
                ua_append(g_bd_line, &lp, sizeof(g_bd_line), scope_path);
                ua_append(g_bd_line, &lp, sizeof(g_bd_line), " DataRegion ");
                ua_append(g_bd_line, &lp, sizeof(g_bd_line), nm);
                emit(ctx, g_bd_line);
            }
            continue;
        }
    }

    /* ---- Pass B: Interesting Devices (uncapped >256) ---- */
    sp = 0;
    u32 dev_emitted = 0;
    for (usize i = 0; i < len && dev_emitted < BD_MAX_DEVS_EMIT; i++) {
        while (sp > 0 && i >= stk[sp - 1].end_off) sp--;
        u8 op = aml[i];
        if (op == 0x10) {
            usize p = i + 1, ps = p, pl = 0;
            if (read_pkg_length(aml, len, &p, &pl) && pl <= len - ps) {
                usize se = ps + pl;
                char nm[16], seg[5];
                if (read_name_string(aml, se, &p, nm, seg) && sp < BD_SCOPE_MAX && se > p) {
                    stk[sp].end_off = se;
                    ua_strcpy(stk[sp].name, nm, sizeof(stk[sp].name));
                    stk[sp].is_dev = 0;
                    sp++;
                }
            }
            continue;
        }
        if (op == 0x5B && i + 1 < len && aml[i + 1] == 0x82) {
            usize p = i + 2, ps = p, pl = 0;
            if (read_pkg_length(aml, len, &p, &pl) && pl <= len - ps) {
                usize se = ps + pl;
                char nm[16], seg[5];
                if (read_name_string(aml, se, &p, nm, seg)) {
                    char hid[16], cid[16];
                    u16 ios[4]; u32 io_cnt = 0;
                    u32 mems[4]; u32 mem_cnt = 0;
                    bd_scan_dev_info(aml, p, se, hid, cid, ios, &io_cnt, mems, &mem_cnt);
                    if (bd_is_interesting_dev(nm, hid, cid)) {
                        bd_scope_fmt(stk, sp, scope_path, sizeof(scope_path));
                        usize lp = 0;
                        g_bd_line[0] = 0;
                        ua_append(g_bd_line, &lp, sizeof(g_bd_line), "  t");
                        ua_append_u64(g_bd_line, &lp, sizeof(g_bd_line), table_idx);
                        ua_append(g_bd_line, &lp, sizeof(g_bd_line), " Dev ");
                        if (!ua_eq(scope_path, "\\")) {
                            ua_append(g_bd_line, &lp, sizeof(g_bd_line), scope_path);
                            ua_append_ch(g_bd_line, &lp, sizeof(g_bd_line), '.');
                        }
                        ua_append(g_bd_line, &lp, sizeof(g_bd_line), nm);
                        ua_append(g_bd_line, &lp, sizeof(g_bd_line), " HID=");
                        ua_append(g_bd_line, &lp, sizeof(g_bd_line), hid[0] ? hid : "-");
                        ua_append(g_bd_line, &lp, sizeof(g_bd_line), " CID=");
                        ua_append(g_bd_line, &lp, sizeof(g_bd_line), cid[0] ? cid : "-");
                        if (io_cnt > 0) {
                            ua_append(g_bd_line, &lp, sizeof(g_bd_line), " IO=[");
                            for (u32 k = 0; k < io_cnt; k++) {
                                if (k > 0) ua_append_ch(g_bd_line, &lp, sizeof(g_bd_line), ',');
                                ua_append(g_bd_line, &lp, sizeof(g_bd_line), "0x");
                                ua_append_hex(g_bd_line, &lp, sizeof(g_bd_line), ios[k], 2);
                            }
                            ua_append_ch(g_bd_line, &lp, sizeof(g_bd_line), ']');
                        }
                        if (mem_cnt > 0) {
                            ua_append(g_bd_line, &lp, sizeof(g_bd_line), " MEM=[");
                            for (u32 k = 0; k < mem_cnt; k++) {
                                if (k > 0) ua_append_ch(g_bd_line, &lp, sizeof(g_bd_line), ',');
                                ua_append(g_bd_line, &lp, sizeof(g_bd_line), "0x");
                                ua_append_hex(g_bd_line, &lp, sizeof(g_bd_line), mems[k], 8);
                            }
                            ua_append_ch(g_bd_line, &lp, sizeof(g_bd_line), ']');
                        }
                        emit(ctx, g_bd_line);
                        dev_emitted++;
                    }
                    if (sp < BD_SCOPE_MAX && se > p) {
                        stk[sp].end_off = se;
                        ua_strcpy(stk[sp].name, nm, sizeof(stk[sp].name));
                        stk[sp].is_dev = 1;
                        sp++;
                    }
                }
            }
        }
    }

    /* ---- Pass C: Battery / AC / EC Methods (primary first, then secondary) ---- */
    u32 meth_emitted = 0;
    for (int pri_pass = 0; pri_pass < 2 && meth_emitted < BD_MAX_METH_EMIT; pri_pass++) {
        sp = 0;
        for (usize i = 0; i < len && meth_emitted < BD_MAX_METH_EMIT; i++) {
            while (sp > 0 && i >= stk[sp - 1].end_off) sp--;
            u8 op = aml[i];
            if (op == 0x10 || (op == 0x5B && i + 1 < len && aml[i + 1] == 0x82)) {
                usize p = (op == 0x10) ? (i + 1) : (i + 2);
                usize ps = p, pl = 0;
                if (read_pkg_length(aml, len, &p, &pl) && pl <= len - ps) {
                    usize se = ps + pl;
                    char nm[16], seg[5];
                    if (read_name_string(aml, se, &p, nm, seg) && sp < BD_SCOPE_MAX && se > p) {
                        stk[sp].end_off = se;
                        ua_strcpy(stk[sp].name, nm, sizeof(stk[sp].name));
                        stk[sp].is_dev = (op == 0x5B) ? 1 : 0;
                        sp++;
                    }
                }
                continue;
            }
            if (op != 0x14) continue;
            usize p = i + 1, ps = p, pl = 0;
            if (!read_pkg_length(aml, len, &p, &pl) || pl > len - ps) continue;
            usize me = ps + pl;
            char nm[16], seg[5];
            if (!read_name_string(aml, me, &p, nm, seg) || p >= me) continue;
            u8 mflags = aml[p++];
            bd_scope_fmt(stk, sp, scope_path, sizeof(scope_path));
            if (!bd_is_interesting_method(seg, scope_path)) continue;
            bool is_pri = bd_is_primary_method(seg);
            if ((pri_pass == 0) != is_pri) continue;
            usize body_len = me - p;
            if (body_len == 0 || body_len > 8192U) continue;

            usize lp = 0;
            g_bd_line[0] = 0;
            ua_append(g_bd_line, &lp, sizeof(g_bd_line), "  t");
            ua_append_u64(g_bd_line, &lp, sizeof(g_bd_line), table_idx);
            ua_append_ch(g_bd_line, &lp, sizeof(g_bd_line), ' ');
            ua_append(g_bd_line, &lp, sizeof(g_bd_line), scope_path);
            ua_append(g_bd_line, &lp, sizeof(g_bd_line), " Method ");
            ua_append(g_bd_line, &lp, sizeof(g_bd_line), nm);
            ua_append(g_bd_line, &lp, sizeof(g_bd_line), " len=");
            ua_append_u64(g_bd_line, &lp, sizeof(g_bd_line), body_len);
            ua_append(g_bd_line, &lp, sizeof(g_bd_line), " flags=0x");
            ua_append_hex(g_bd_line, &lp, sizeof(g_bd_line), mflags, 2);
            emit(ctx, g_bd_line);

            bd_emit_method_refs(aml, p, me, emit, ctx);

            usize hlen = body_len < BD_MAX_METH_HEX ? body_len : BD_MAX_METH_HEX;
            for (usize off = 0; off < hlen; off += 32) {
                lp = 0;
                g_bd_line[0] = 0;
                ua_append(g_bd_line, &lp, sizeof(g_bd_line), "  hex: ");
                bd_append_raw_hex(g_bd_line, &lp, sizeof(g_bd_line), aml + p + off, hlen - off, 32);
                emit(ctx, g_bd_line);
            }
            meth_emitted++;
        }
    }
}

void uacpi_batdebug(u32 sysinfo_cap, const UAcpiState *st, UAcpiEmitFn emit, void *ctx) {
    if (!st || !emit) return;
    UAcpiBattery bat;
    uacpi_read_battery(sysinfo_cap, st, &bat);

    /* Section 1: Hardware & ACPI Tables */
    emit(ctx, "[BATDEBUG] 1. Hardware & ACPI Tables");
    usize lp = 0;
    g_bd_line[0] = 0;
    ua_append(g_bd_line, &lp, sizeof(g_bd_line), "  profile=");
    ua_append(g_bd_line, &lp, sizeof(g_bd_line), uacpi_profile_name(st->info.preferred_pm_profile));
    ua_append_ch(g_bd_line, &lp, sizeof(g_bd_line), '(');
    ua_append_u64(g_bd_line, &lp, sizeof(g_bd_line), st->info.preferred_pm_profile);
    ua_append(g_bd_line, &lp, sizeof(g_bd_line), ") hw_reduced=");
    ua_append_u64(g_bd_line, &lp, sizeof(g_bd_line), st->info.hw_reduced);
    ua_append(g_bd_line, &lp, sizeof(g_bd_line), " ec=");
    ua_append_u64(g_bd_line, &lp, sizeof(g_bd_line), st->info.ec_present);
    ua_append(g_bd_line, &lp, sizeof(g_bd_line), " cmd=0x");
    ua_append_hex(g_bd_line, &lp, sizeof(g_bd_line), st->info.ec_cmd_port, 2);
    ua_append(g_bd_line, &lp, sizeof(g_bd_line), " data=0x");
    ua_append_hex(g_bd_line, &lp, sizeof(g_bd_line), st->info.ec_data_port, 2);
    ua_append(g_bd_line, &lp, sizeof(g_bd_line), " st=0x");
    ua_append_hex(g_bd_line, &lp, sizeof(g_bd_line), st->tel.ec_status, 2);
    if (st->tel.ec_present) {
        u8 s = st->tel.ec_status;
        ua_append(g_bd_line, &lp, sizeof(g_bd_line), "(");
        if (s & 0x01) ua_append(g_bd_line, &lp, sizeof(g_bd_line), "OBF ");
        if (s & 0x02) ua_append(g_bd_line, &lp, sizeof(g_bd_line), "IBF ");
        if (s & 0x10) ua_append(g_bd_line, &lp, sizeof(g_bd_line), "BURST ");
        if (s & 0x20) ua_append(g_bd_line, &lp, sizeof(g_bd_line), "SCI ");
        if (s & 0x40) ua_append(g_bd_line, &lp, sizeof(g_bd_line), "SMI ");
        ua_append(g_bd_line, &lp, sizeof(g_bd_line), ")");
    }
    emit(ctx, g_bd_line);

    lp = 0;
    g_bd_line[0] = 0;
    ua_append(g_bd_line, &lp, sizeof(g_bd_line), "  bat_src=");
    ua_append(g_bd_line, &lp, sizeof(g_bd_line), bat.source);
    ua_append(g_bd_line, &lp, sizeof(g_bd_line), " state=");
    ua_append(g_bd_line, &lp, sizeof(g_bd_line), bat.status_text);
    ua_append(g_bd_line, &lp, sizeof(g_bd_line), " map=");
    ua_append(g_bd_line, &lp, sizeof(g_bd_line), bat.diag_reg[0] ? bat.diag_reg : "-");
    ua_append(g_bd_line, &lp, sizeof(g_bd_line), " ec_regs=");
    ua_append_u64(g_bd_line, &lp, sizeof(g_bd_line), st->aml.ec_region_count);
    ua_append(g_bd_line, &lp, sizeof(g_bd_line), " ec_fields=");
    ua_append_u64(g_bd_line, &lp, sizeof(g_bd_line), st->aml.ec_field_count);
    ua_append(g_bd_line, &lp, sizeof(g_bd_line), " devs=");
    ua_append_u64(g_bd_line, &lp, sizeof(g_bd_line), st->aml.dev_count);
    emit(ctx, g_bd_line);

    u32 aml_cnt = 0;
    u64 aml_bytes = 0;
    for (u32 t = 0; t < st->info.table_count; t++) {
        const OliveAcpiTableDesc *d = &st->info.tables[t];
        if (d->is_dsdt || ua_eq(d->signature, "SSDT")) {
            aml_cnt++;
            if (d->length > 36) aml_bytes += (u64)(d->length - 36);
        }
        lp = 0;
        g_bd_line[0] = 0;
        ua_append(g_bd_line, &lp, sizeof(g_bd_line), "  T");
        ua_append_u64(g_bd_line, &lp, sizeof(g_bd_line), t);
        ua_append_ch(g_bd_line, &lp, sizeof(g_bd_line), ' ');
        ua_append(g_bd_line, &lp, sizeof(g_bd_line), d->signature);
        ua_append(g_bd_line, &lp, sizeof(g_bd_line), " len=");
        ua_append_u64(g_bd_line, &lp, sizeof(g_bd_line), d->length);
        ua_append_ch(g_bd_line, &lp, sizeof(g_bd_line), ' ');
        ua_append(g_bd_line, &lp, sizeof(g_bd_line), d->oem_id);
        ua_append_ch(g_bd_line, &lp, sizeof(g_bd_line), '/');
        ua_append(g_bd_line, &lp, sizeof(g_bd_line), d->oem_table_id);
        if (d->is_dsdt) ua_append(g_bd_line, &lp, sizeof(g_bd_line), " DSDT");
        ua_append(g_bd_line, &lp, sizeof(g_bd_line), d->checksum_ok ? " ok" : " BAD");
        emit(ctx, g_bd_line);

        /* Decode ECDT EC_ID & GPE bit */
        if (ua_eq(d->signature, "ECDT") && d->length >= 66) {
            u8 ecdt[196];
            ua_memset(ecdt, 0, sizeof(ecdt));
            u32 ask = d->length < sizeof(ecdt) ? d->length : (u32)(sizeof(ecdt) - 1);
            OliveAcpiReadReq ereq = { .offset = 0, .max_len = ask, .buf_ptr = (u64)ecdt };
            i64 egot = sys_acpi_ctl(sysinfo_cap, OLIVE_ACPI_OP_READ_TABLE, t, (u64)&ereq);
            if (egot >= 66) {
                lp = 0;
                g_bd_line[0] = 0;
                ua_append(g_bd_line, &lp, sizeof(g_bd_line), "  ECDT: gpe=0x");
                ua_append_hex(g_bd_line, &lp, sizeof(g_bd_line), ecdt[64], 2);
                ua_append(g_bd_line, &lp, sizeof(g_bd_line), " ec_id=");
                for (i64 k = 65; k < egot && ecdt[k] != 0; k++) {
                    u8 c = ecdt[k];
                    ua_append_ch(g_bd_line, &lp, sizeof(g_bd_line), (c >= 0x20 && c < 0x7F) ? (char)c : '?');
                }
                emit(ctx, g_bd_line);
            }
        }
    }

    /* Section 2: Live EC Probe (before AML dumps so it is always visible near top) */
    emit(ctx, "[BATDEBUG] 2. Live EC Probe");
    lp = 0;
    g_bd_line[0] = 0;
    u8 bd_mmio_present = (st->ec_mmio.present || st->info.ec_mmio_present) ? 1 : 0;
    u64 bd_mmio_phys = st->ec_mmio.present ? st->ec_mmio.phys : st->info.ec_mmio_phys;
    u16 bd_mmio_len = st->ec_mmio.present ? st->ec_mmio.len : st->info.ec_mmio_len;
    ua_append(g_bd_line, &lp, sizeof(g_bd_line), "  EC MMIO: present=");
    ua_append_u64(g_bd_line, &lp, sizeof(g_bd_line), bd_mmio_present);
    ua_append(g_bd_line, &lp, sizeof(g_bd_line), " reg=");
    ua_append(g_bd_line, &lp, sizeof(g_bd_line), st->ec_mmio.region[0] ? st->ec_mmio.region : "-");
    ua_append(g_bd_line, &lp, sizeof(g_bd_line), " phys=0x");
    ua_append_hex(g_bd_line, &lp, sizeof(g_bd_line), bd_mmio_phys, 8);
    ua_append(g_bd_line, &lp, sizeof(g_bd_line), " len=0x");
    ua_append_hex(g_bd_line, &lp, sizeof(g_bd_line), bd_mmio_len, 4);
    ua_append(g_bd_line, &lp, sizeof(g_bd_line), " pecm_sp=");
    ua_append_u64(g_bd_line, &lp, sizeof(g_bd_line), st->ec_mmio.pecm_space);
    ua_append(g_bd_line, &lp, sizeof(g_bd_line), " pecm_addr=0x");
    ua_append_hex(g_bd_line, &lp, sizeof(g_bd_line), st->ec_mmio.pecm_addr, 8);
    ua_append(g_bd_line, &lp, sizeof(g_bd_line), " ramb=0x");
    ua_append_hex(g_bd_line, &lp, sizeof(g_bd_line), st->ec_mmio.ramb_val, 8);
    emit(ctx, g_bd_line);

    if (bd_mmio_present && bd_mmio_len > 0) {
        u32 dlen = bd_mmio_len < 128U ? bd_mmio_len : 128U;
        u8 mbuf[128];
        u8 mok[128];
        ua_memset(mbuf, 0, sizeof(mbuf));
        ua_memset(mok, 0, sizeof(mok));
        for (u32 r = 0; r < dlen; r++) {
            u8 val = 0;
            if (ec_mem_read_u8(sysinfo_cap, r, &val)) {
                mbuf[r] = val;
                mok[r] = 1;
            }
        }
        for (u32 row = 0; row < dlen; row += 16) {
            lp = 0;
            g_bd_line[0] = 0;
            ua_append(g_bd_line, &lp, sizeof(g_bd_line), "  MMIO ");
            ua_append_hex(g_bd_line, &lp, sizeof(g_bd_line), row, 2);
            ua_append(g_bd_line, &lp, sizeof(g_bd_line), ":");
            for (u32 c = 0; c < 16 && row + c < dlen; c++) {
                ua_append_ch(g_bd_line, &lp, sizeof(g_bd_line), ' ');
                if (mok[row + c]) ua_append_hex(g_bd_line, &lp, sizeof(g_bd_line), mbuf[row + c], 2);
                else ua_append(g_bd_line, &lp, sizeof(g_bd_line), "--");
            }
            emit(ctx, g_bd_line);
        }
    }

    if (!st->info.ec_present || st->info.ec_cmd_port == 0) {
        emit(ctx, "  EC not present on this platform");
    } else {
        u8 ec_buf[256];
        u8 ec_ok[256];
        ua_memset(ec_buf, 0, sizeof(ec_buf));
        ua_memset(ec_ok, 0, sizeof(ec_ok));
        u32 consec_fail = 0;
        u32 ok_cnt = 0;
        for (u32 r = 0; r < 256; r++) {
            u8 val = 0;
            if (sys_acpi_ctl(sysinfo_cap, OLIVE_ACPI_OP_EC_READ, r, (u64)&val) == OLIVE_OK) {
                ec_buf[r] = val;
                ec_ok[r] = 1;
                ok_cnt++;
                consec_fail = 0;
            } else {
                consec_fail++;
                if (ok_cnt == 0 && consec_fail >= 4) break;
            }
        }
        if (ok_cnt == 0) {
            lp = 0;
            g_bd_line[0] = 0;
            ua_append(g_bd_line, &lp, sizeof(g_bd_line), "  EC read timed out / unsupported cmd=0x");
            ua_append_hex(g_bd_line, &lp, sizeof(g_bd_line), st->info.ec_cmd_port, 2);
            ua_append(g_bd_line, &lp, sizeof(g_bd_line), " data=0x");
            ua_append_hex(g_bd_line, &lp, sizeof(g_bd_line), st->info.ec_data_port, 2);
            ua_append(g_bd_line, &lp, sizeof(g_bd_line), " status=0x");
            ua_append_hex(g_bd_line, &lp, sizeof(g_bd_line), st->tel.ec_status, 2);
            emit(ctx, g_bd_line);
        } else {
            for (u32 row = 0; row < 256; row += 16) {
                lp = 0;
                g_bd_line[0] = 0;
                ua_append(g_bd_line, &lp, sizeof(g_bd_line), "  EC ");
                ua_append_hex(g_bd_line, &lp, sizeof(g_bd_line), row, 2);
                ua_append(g_bd_line, &lp, sizeof(g_bd_line), ":");
                for (u32 c = 0; c < 16; c++) {
                    ua_append_ch(g_bd_line, &lp, sizeof(g_bd_line), ' ');
                    if (ec_ok[row + c]) ua_append_hex(g_bd_line, &lp, sizeof(g_bd_line), ec_buf[row + c], 2);
                    else ua_append(g_bd_line, &lp, sizeof(g_bd_line), "--");
                }
                emit(ctx, g_bd_line);
            }
        }
    }

    lp = 0;
    g_bd_line[0] = 0;
    ua_append(g_bd_line, &lp, sizeof(g_bd_line), "[BATDEBUG] 3-5. AML Scan (");
    ua_append_u64(g_bd_line, &lp, sizeof(g_bd_line), aml_cnt);
    ua_append(g_bd_line, &lp, sizeof(g_bd_line), " tables, ");
    ua_append_u64(g_bd_line, &lp, sizeof(g_bd_line), aml_bytes);
    ua_append(g_bd_line, &lp, sizeof(g_bd_line), " B)");
    emit(ctx, g_bd_line);

    for (u32 t = 0; t < st->info.table_count; t++) {
        const OliveAcpiTableDesc *d = &st->info.tables[t];
        if (!d->is_dsdt && !ua_eq(d->signature, "SSDT")) continue;
        if (d->length <= 36 || d->length > OLIVE_ACPI_MAX_TABLE_READ) continue;
        u32 aml_len = d->length - 36;
        i64 vmo = sys_vmo_create(aml_len);
        if (vmo <= 0) {
            emit(ctx, "  [warn] VMO alloc failed for AML table");
            continue;
        }
        u64 va = 0;
        if (sys_vmo_map((u32)vmo, 0, VMO_PROT_READ | VMO_PROT_WRITE, &va) != OLIVE_OK) {
            sys_cap_close((u32)vmo);
            emit(ctx, "  [warn] VMO map failed for AML table");
            continue;
        }
        OliveAcpiReadReq req = { .offset = 36, .max_len = aml_len, .buf_ptr = va };
        i64 got = sys_acpi_ctl(sysinfo_cap, OLIVE_ACPI_OP_READ_TABLE, t, (u64)&req);
        if (got > 0) {
            uacpi_batdebug_aml((const u8 *)va, (usize)got, t,
                               d->is_dsdt ? "DSDT" : d->oem_table_id, emit, ctx);
        }
        sys_vmo_unmap(va, aml_len);
        sys_cap_close((u32)vmo);
    }

    emit(ctx, "[BATDEBUG] END (run 'savelog' to save full report to \\LOG.TXT)");
}

usize uacpi_fmt_pm(const OlivePmInfo *pm, const UAcpiState *st, char *buf, usize cap) {
    usize p = 0;
    if (!cap) return 0;
    buf[0] = 0;
    if (!pm) return 0;
    ua_append(buf, &p, cap, "Power Management & Laptop Lid:\n");
    ua_append(buf, &p, cap, "  Sleep:    s2idle=");
    ua_append(buf, &p, cap, pm->s2idle_supported ? "yes" : "no");
    ua_append(buf, &p, cap, "  S3=");
    ua_append(buf, &p, cap, pm->s3_present ? "yes" : "no");
    ua_append(buf, &p, cap, "  S0ix=");
    ua_append(buf, &p, cap, pm->low_power_s0_idle ? "yes" : "no");
    ua_append(buf, &p, cap, "  MWAIT=");
    ua_append(buf, &p, cap, pm->mwait_supported ? "yes" : "no");
    if (pm->mwait_supported) {
        ua_append(buf, &p, cap, "(0x");
        ua_append_hex(buf, &p, cap, pm->mwait_hint, 2);
        ua_append(buf, &p, cap, ")");
    }
    ua_append(buf, &p, cap, "\n  Lid:      state=");
    ua_append(buf, &p, cap, uacpi_lid_state_name(pm->lid_state));
    if (pm->lid_simulated) ua_append(buf, &p, cap, "(sim)");
    ua_append(buf, &p, cap, "  policy=");
    ua_append(buf, &p, cap, uacpi_lid_policy_name(pm->lid_policy));
    ua_append(buf, &p, cap, "  display_blanked=");
    ua_append(buf, &p, cap, pm->display_blanked ? "yes" : "no");
    ua_append(buf, &p, cap, "  events=");
    ua_append_u64(buf, &p, cap, pm->lid_events);
    ua_append(buf, &p, cap, "\n  LidMap:   src=");
    if (pm->lid_map.source == OLIVE_LID_SRC_EC_IO) ua_append(buf, &p, cap, "ec-io");
    else if (pm->lid_map.source == OLIVE_LID_SRC_EC_MMIO) ua_append(buf, &p, cap, "ec-mmio");
    else ua_append(buf, &p, cap, "none");
    if (pm->lid_map.source != OLIVE_LID_SRC_NONE) {
        ua_append(buf, &p, cap, " off=0x");
        ua_append_hex(buf, &p, cap, pm->lid_map.byte_off, 2);
        ua_append(buf, &p, cap, " bit=");
        ua_append_u64(buf, &p, cap, pm->lid_map.bit_off);
        ua_append_ch(buf, &p, cap, ':');
        ua_append_u64(buf, &p, cap, pm->lid_map.bit_len);
        ua_append(buf, &p, cap, " inv=");
        ua_append_u64(buf, &p, cap, pm->lid_map.inverted);
        ua_append(buf, &p, cap, pm->lid_map.from_method ? " (_LID)" : " (heuristic)");
    } else if (st && st->aml.has_lid) {
        ua_append(buf, &p, cap, " (PNP0C0D found, unmapped)");
    }
    ua_append(buf, &p, cap, "\n  History:  suspends=");
    ua_append_u64(buf, &p, cap, pm->suspend_count);
    ua_append(buf, &p, cap, "  last_wake=");
    ua_append(buf, &p, cap, uacpi_wake_reason_name(pm->last_wake_reason));
    ua_append(buf, &p, cap, "  last_ms=");
    ua_append_u64(buf, &p, cap, pm->last_sleep_ms);
    ua_append(buf, &p, cap, "  total_ms=");
    ua_append_u64(buf, &p, cap, pm->total_sleep_ms);
    ua_append(buf, &p, cap, "\n");
    return p;
}

void uacpi_liddebug(u32 sysinfo_cap, const UAcpiState *st, UAcpiEmitFn emit, void *ctx) {
    if (!emit || !st) return;
    OlivePmInfo pm;
    (void)uacpi_pm_get_info(sysinfo_cap, &pm);
    char line[192];
    usize p = 0;
    emit(ctx, "[LIDDEBUG] BEGIN");
    ua_append(line, &p, sizeof(line), "  PNP0C0D present=");
    ua_append(line, &p, sizeof(line), st->aml.has_lid ? "yes" : "no");
    ua_append(line, &p, sizeof(line), " dev=");
    ua_append(line, &p, sizeof(line), st->aml.lid_map.dev_name[0] ? st->aml.lid_map.dev_name : "none");
    ua_append(line, &p, sizeof(line), " ec_fields=");
    ua_append_u64(line, &p, sizeof(line), st->aml.ec_field_count);
    emit(ctx, line);
    p = 0; line[0] = 0;
    if (st->aml.lid_map.lid_bit >= 0 && (u32)st->aml.lid_map.lid_bit < st->aml.ec_field_count) {
        const UAcpiEcField *f = &st->aml.ec_fields[st->aml.lid_map.lid_bit];
        ua_append(line, &p, sizeof(line), "  AML lid field=");
        ua_append(line, &p, sizeof(line), f->name);
        ua_append(line, &p, sizeof(line), f->is_mmio ? " (EC MMIO)" : " (EC I/O)");
        ua_append(line, &p, sizeof(line), " off=0x");
        ua_append_hex(line, &p, sizeof(line), f->byte_off, 2);
        ua_append(line, &p, sizeof(line), " bit=");
        ua_append_u64(line, &p, sizeof(line), f->bit_off);
        ua_append_ch(line, &p, sizeof(line), ':');
        ua_append_u64(line, &p, sizeof(line), f->bit_len);
        ua_append(line, &p, sizeof(line), " inv=");
        ua_append_u64(line, &p, sizeof(line), st->aml.lid_map.inverted);
        ua_append(line, &p, sizeof(line), st->aml.lid_map.from_method ? " src=_LID" : " src=heuristic");
    } else {
        ua_append(line, &p, sizeof(line), "  AML lid field=unmapped");
    }
    emit(ctx, line);
    p = 0; line[0] = 0;
    ua_append(line, &p, sizeof(line), "  Kernel state=");
    ua_append(line, &p, sizeof(line), uacpi_lid_state_name(pm.lid_state));
    ua_append(line, &p, sizeof(line), " policy=");
    ua_append(line, &p, sizeof(line), uacpi_lid_policy_name(pm.lid_policy));
    ua_append(line, &p, sizeof(line), " sim=");
    ua_append(line, &p, sizeof(line), pm.lid_simulated ? "yes" : "no");
    ua_append(line, &p, sizeof(line), " suspends=");
    ua_append_u64(line, &p, sizeof(line), pm.suspend_count);
    emit(ctx, line);
    emit(ctx, "[LIDDEBUG] END");
}
