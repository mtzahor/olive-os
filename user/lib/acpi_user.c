#include "acpi_user.h"
#include "../olive.h"

/* Pure integer freestanding Ring 3 ACPI & AML bytecode parser library.
 * Zero float/SSE, zero libc dependencies, bounded op-budget & scope stack. */

#define UACPI_SCOPE_MAX 16
#define UACPI_OP_BUDGET 524288U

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
    for (int i = 0; i < 4; i++) {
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
        /* Trim trailing underscores only for display */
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
    } else {
        return false;
    }
    *pos = i;
    *out_val = v;
    return true;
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

static i32 current_dev_idx(const AmlScope *stk, int sp) {
    for (int i = sp - 1; i >= 0; i--) {
        if (stk[i].dev_idx >= 0) return stk[i].dev_idx;
    }
    return -1;
}

void uacpi_aml_parse(const u8 *aml, usize len, UAcpiAmlSummary *out) {
    if (!aml || !out || len == 0) return;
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
        /* Extended prefix 0x5B: DeviceOp (0x82), ProcessorOp (0x83), PowerResOp (0x84), ThermalZoneOp (0x85) */
        if (op == 0x5B && i + 1 < len) {
            u8 sub = aml[i + 1];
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
            i += 2;
            continue;
        }

        /* NameOp (0x08): _HID, _CID, _S0_.._S5_ */
        if (op == 0x08 && i + 5 < len) {
            usize p = i + 1;
            char name[16], last_seg[5];
            if (read_name_string(aml, len, &p, name, last_seg)) {
                if (ua_eq(last_seg, "_HID") || ua_eq(last_seg, "_CID")) {
                    i32 didx = current_dev_idx(stk, sp);
                    if (didx >= 0 && didx < (i32)out->dev_count && out->devs[didx].hid[0] == 0) {
                        char hid[16];
                        ua_memset(hid, 0, sizeof(hid));
                        if (p < len && aml[p] == 0x0D) { /* StringPrefix */
                            p++;
                            usize hp = 0;
                            while (p < len && aml[p] != 0 && hp + 1 < sizeof(hid)) {
                                u8 c = aml[p++];
                                hid[hp++] = (c >= 0x20 && c < 0x7F) ? (char)c : '?';
                            }
                            if (p < len && aml[p] == 0) p++;
                        } else {
                            u64 val = 0;
                            if (read_aml_int(aml, len, &p, &val) && val != 0 && val <= 0xFFFFFFFFULL) {
                                char eisa[8];
                                uacpi_decode_eisa_id((u32)val, eisa);
                                ua_strcpy(hid, eisa, sizeof(hid));
                            }
                        }
                        if (hid[0]) {
                            ua_strcpy(out->devs[didx].hid, hid, sizeof(out->devs[didx].hid));
                            out->devs[didx].kind = classify_hid(hid, out->devs[didx].is_thermal_zone != 0);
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
}

bool uacpi_query(u32 sysinfo_cap, UAcpiState *out) {
    if (!out) return false;
    ua_memset(out, 0, sizeof(*out));
    if (sys_acpi_info(sysinfo_cap, &out->info) != OLIVE_OK || !out->info.valid) {
        return false;
    }
    (void)sys_acpi_ctl(sysinfo_cap, OLIVE_ACPI_OP_TELEMETRY, (u64)&out->tel, 0);

    /* Parse DSDT and all SSDT tables in userspace via temporary VMO */
    for (u32 t = 0; t < out->info.table_count; t++) {
        const OliveAcpiTableDesc *d = &out->info.tables[t];
        if (!d->is_dsdt && !ua_eq(d->signature, "SSDT")) continue;
        if (d->length <= 36 || d->length > OLIVE_ACPI_MAX_TABLE_READ) continue;
        u32 aml_len = d->length - 36;
        i64 vmo = sys_vmo_create(aml_len);
        if (vmo <= 0) continue;
        u64 va = 0;
        if (sys_vmo_map((u32)vmo, 0, VMO_PROT_READ | VMO_PROT_WRITE, &va) != OLIVE_OK) {
            sys_cap_close((u32)vmo);
            continue;
        }
        OliveAcpiReadReq req = { .offset = 36, .max_len = aml_len, .buf_ptr = va };
        i64 got = sys_acpi_ctl(sysinfo_cap, OLIVE_ACPI_OP_READ_TABLE, t, (u64)&req);
        if (got > 0) {
            uacpi_aml_parse((const u8 *)va, (usize)got, &out->aml);
        }
        sys_vmo_unmap(va, aml_len);
        sys_cap_close((u32)vmo);
    }
    return true;
}

bool uacpi_poll_power_button(u32 sysinfo_cap, OliveAcpiTelemetry *out_tel) {
    OliveAcpiTelemetry tel;
    ua_memset(&tel, 0, sizeof(tel));
    if (sys_acpi_ctl(sysinfo_cap, OLIVE_ACPI_OP_TELEMETRY, (u64)&tel, 0) != OLIVE_OK) {
        return false;
    }
    if (out_tel) *out_tel = tel;
    if (tel.pm1_valid && (tel.pm1_sts & OLIVE_ACPI_PM1_PWRBTN_STS)) {
        (void)sys_acpi_ctl(sysinfo_cap, OLIVE_ACPI_OP_CLEAR_PM1_STS, OLIVE_ACPI_PM1_PWRBTN_STS, 0);
        return true;
    }
    return false;
}

void uacpi_read_battery(u32 sysinfo_cap, const UAcpiState *st, UAcpiBattery *out) {
    if (!out) return;
    ua_memset(out, 0, sizeof(*out));
    if (!st || !st->info.valid) {
        out->ac_online = 1;
        ua_strcpy(out->source, "AC Power", sizeof(out->source));
        ua_strcpy(out->status_text, "AC Power", sizeof(out->status_text));
        return;
    }

    bool found_ec = false;
    for (u32 i = 0; i < st->aml.dev_count; i++) {
        u32 k = st->aml.devs[i].kind;
        if (k == UACPI_DEV_BATTERY) out->has_battery = 1;
        else if (k == UACPI_DEV_AC) out->has_ac_dev = 1;
        else if (k == UACPI_DEV_EC) found_ec = true;
        else if (k == UACPI_DEV_LID) out->has_lid = 1;
    }
    out->has_ec = (st->info.ec_present || found_ec) ? 1 : 0;
    out->ec_status = st->tel.ec_status;

    if (!out->has_battery) {
        out->ac_online = 1;
        ua_strcpy(out->source, "AC Power (ACPI)", sizeof(out->source));
        ua_strcpy(out->status_text, "AC Power", sizeof(out->status_text));
        return;
    }

    /* Battery device discovered via AML (PNP0C0A).
     * Never fabricate bogus percentages; only report EC percentage when a
     * safe read-only EC register read returns a plausible 1..100 value. */
    ua_strcpy(out->source, "ACPI BAT0 (AML)", sizeof(out->source));
    ua_strcpy(out->status_text, "Battery Detected", sizeof(out->status_text));

    if (st->info.ec_present && sysinfo_cap != 0) {
        u8 bstat = 0, ac_reg = 0, rsoc = 0;
        /* Common ASUS/Intel EC relative state-of-charge & AC/BAT status registers (RO) */
        bool ok_rsoc = (sys_acpi_ctl(sysinfo_cap, OLIVE_ACPI_OP_EC_READ, 0x05U, (u64)&rsoc) == OLIVE_OK);
        if (!ok_rsoc || rsoc == 0 || rsoc > 100) {
            ok_rsoc = (sys_acpi_ctl(sysinfo_cap, OLIVE_ACPI_OP_EC_READ, 0x20U, (u64)&rsoc) == OLIVE_OK);
        }
        bool ok_st = (sys_acpi_ctl(sysinfo_cap, OLIVE_ACPI_OP_EC_READ, 0x04U, (u64)&bstat) == OLIVE_OK);
        bool ok_ac = (sys_acpi_ctl(sysinfo_cap, OLIVE_ACPI_OP_EC_READ, 0x03U, (u64)&ac_reg) == OLIVE_OK);

        if (ok_rsoc && rsoc >= 1 && rsoc <= 100) {
            out->pct_valid = 1;
            out->pct = rsoc;
            ua_strcpy(out->source, "BAT0 (ACPI EC)", sizeof(out->source));
            if (ok_ac && (ac_reg & 0x01U)) out->ac_online = 1;
            if (ok_st && (bstat & 0x02U)) {
                out->charging = 1;
                out->ac_online = 1;
                ua_strcpy(out->status_text, "Charging", sizeof(out->status_text));
            } else if (ok_st && (bstat & 0x01U)) {
                out->discharging = 1;
                ua_strcpy(out->status_text, "Discharging", sizeof(out->status_text));
            } else if (out->pct >= 99) {
                out->full = 1;
                out->ac_online = 1;
                ua_strcpy(out->status_text, "Fully Charged", sizeof(out->status_text));
            } else {
                ua_strcpy(out->status_text, out->ac_online ? "On AC Power" : "On Battery", sizeof(out->status_text));
            }
        }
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
    ua_append(buf, &p, cap, "\n  Battery:  "); ua_append(buf, &p, cap, bat->has_battery ? "PNP0C0A present" : "none");
    ua_append(buf, &p, cap, "  AC_Dev="); ua_append(buf, &p, cap, bat->has_ac_dev ? "yes" : "no");
    ua_append(buf, &p, cap, "  Lid="); ua_append(buf, &p, cap, bat->has_lid ? "yes" : "no");
    ua_append(buf, &p, cap, "\n  EC:       "); ua_append(buf, &p, cap, bat->has_ec ? "present" : "none");
    if (st) {
        ua_append(buf, &p, cap, "  Profile="); ua_append(buf, &p, cap, uacpi_profile_name(st->info.preferred_pm_profile));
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
    ua_append(buf, &p, cap, "\n  AML:      ");
    ua_append_u64(buf, &p, cap, st->aml.tables_parsed);
    ua_append(buf, &p, cap, " tables, ");
    ua_append_u64(buf, &p, cap, st->aml.aml_bytes_parsed);
    ua_append(buf, &p, cap, " B -> ");
    ua_append_u64(buf, &p, cap, st->aml.dev_count);
    ua_append(buf, &p, cap, " devs, ");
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
