#pragma once

#include <olive/types.h>

/* Freestanding, integer-only civil calendar, DST, and IANA time zone library.
 * Safe for kernel (-mno-sse -mno-80387), UEFI, Ring 3 apps, and host unit tests. */

typedef enum {
    OLIVE_DST_NONE = 0,
    OLIVE_DST_US   = 1, /* 2nd Sun Mar 02:00 local -> 1st Sun Nov 02:00 local */
    OLIVE_DST_EU   = 2, /* last Sun Mar 01:00 UTC  -> last Sun Oct 01:00 UTC */
    OLIVE_DST_IL   = 3, /* Fri before last Sun Mar 02:00 local -> last Sun Oct 02:00 local */
    OLIVE_DST_AU   = 4, /* 1st Sun Oct 02:00 local -> 1st Sun Apr 03:00 local */
    OLIVE_DST_NZ   = 5, /* last Sun Sep 02:00 local -> 1st Sun Apr 03:00 local */
} OliveTzDstRule;

typedef struct {
    const char *name;
    const char *region;
    const char *std_abbr;
    const char *dst_abbr;
    i16         std_offset_min;
    u8          dst_rule;
} OliveTzEntry;

typedef struct {
    u64  unix_sec;        /* current UTC Unix epoch seconds (0 if unavailable) */
    i16  tz_offset_min;   /* base standard offset in minutes east of UTC (-720..+840) */
    u8   tz_dst_rule;     /* OliveTzDstRule */
    u8   wall_valid;      /* 1 if valid, 0 if unavailable */
    char tz_name[32];     /* IANA name e.g. "UTC", "Asia/Jerusalem", or "UTC+02:00" */
    char tz_std_abbr[8];  /* e.g. "IST", "EST", "UTC" */
    char tz_dst_abbr[8];  /* e.g. "IDT", "EDT", "UTC" */
    u32  _pad;
} OliveTimeInfo;

_Static_assert(sizeof(OliveTimeInfo) == 64, "OliveTimeInfo must be 64 bytes");

typedef struct {
    i32  year;
    u8   month;          /* 1..12 */
    u8   day;            /* 1..31 */
    u8   hour;           /* 0..23 */
    u8   minute;         /* 0..59 */
    u8   second;         /* 0..59 */
    u8   wday;           /* 0=Sun..6=Sat */
    u16  yday;           /* 1..366 */
    i16  tz_offset_min;  /* effective offset east of UTC (includes DST) */
    bool is_dst;
    char tz_abbr[8];
} OliveDateTime;

/* ==================== Tiny freestanding string helpers ==================== */

static inline char olive_tz_lower(char c) {
    return (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c;
}

static inline bool olive_tz_isdigit(char c) {
    return c >= '0' && c <= '9';
}

static inline usize olive_tz_strlen(const char *s) {
    usize n = 0;
    if (!s) return 0;
    while (s[n]) n++;
    return n;
}

static inline void olive_tz_copy(char *dst, const char *src, usize cap) {
    if (!dst || cap == 0) return;
    usize i = 0;
    if (src) {
        while (src[i] && i + 1 < cap) {
            dst[i] = src[i];
            i++;
        }
    }
    dst[i] = 0;
}

static inline void olive_tz_zero(void *dst, usize n) {
    u8 *p = (u8 *)dst;
    for (usize i = 0; i < n; i++) p[i] = 0;
}

static inline bool olive_tz_streq_ci(const char *a, const char *b) {
    if (!a || !b) return false;
    while (*a && *b) {
        if (olive_tz_lower(*a) != olive_tz_lower(*b)) return false;
        a++;
        b++;
    }
    return *a == 0 && *b == 0;
}

static inline bool olive_tz_starts_ci(const char *s, const char *prefix) {
    if (!s || !prefix) return false;
    while (*prefix) {
        if (olive_tz_lower(*s) != olive_tz_lower(*prefix)) return false;
        s++;
        prefix++;
    }
    return true;
}

static inline bool olive_tz_contains_ci(const char *hay, const char *needle) {
    if (!hay || !needle || !needle[0]) return true;
    for (usize i = 0; hay[i]; i++) {
        usize j = 0;
        while (needle[j] && hay[i + j] &&
               olive_tz_lower(hay[i + j]) == olive_tz_lower(needle[j])) {
            j++;
        }
        if (needle[j] == 0) return true;
    }
    return false;
}

static inline const char *olive_tz_city_suffix(const char *name) {
    const char *last = name;
    if (!name) return "";
    for (const char *p = name; *p; p++) {
        if (*p == '/') last = p + 1;
    }
    return last;
}

/* ==================== Built-in IANA Time Zone Catalog (35 zones) ==================== */

static inline const OliveTzEntry *olive_tz_table(void) {
    static const OliveTzEntry k_zones[35] = {
        { "UTC",                            "Universal", "UTC",  "UTC",  0,    OLIVE_DST_NONE },
        { "Pacific/Honolulu",               "Pacific",   "HST",  "HST",  -600, OLIVE_DST_NONE },
        { "America/Anchorage",              "Americas",  "AKST", "AKDT", -540, OLIVE_DST_US   },
        { "America/Los_Angeles",            "Americas",  "PST",  "PDT",  -480, OLIVE_DST_US   },
        { "America/Denver",                 "Americas",  "MST",  "MDT",  -420, OLIVE_DST_US   },
        { "America/Phoenix",                "Americas",  "MST",  "MST",  -420, OLIVE_DST_NONE },
        { "America/Chicago",                "Americas",  "CST",  "CDT",  -360, OLIVE_DST_US   },
        { "America/Mexico_City",            "Americas",  "CST",  "CST",  -360, OLIVE_DST_NONE },
        { "America/New_York",               "Americas",  "EST",  "EDT",  -300, OLIVE_DST_US   },
        { "America/Toronto",                "Americas",  "EST",  "EDT",  -300, OLIVE_DST_US   },
        { "America/Sao_Paulo",              "Americas",  "BRT",  "BRT",  -180, OLIVE_DST_NONE },
        { "America/Argentina/Buenos_Aires", "Americas",  "ART",  "ART",  -180, OLIVE_DST_NONE },
        { "Atlantic/Reykjavik",             "Europe",    "GMT",  "GMT",  0,    OLIVE_DST_NONE },
        { "Europe/London",                  "Europe",    "GMT",  "BST",  0,    OLIVE_DST_EU   },
        { "Europe/Dublin",                  "Europe",    "GMT",  "IST",  0,    OLIVE_DST_EU   },
        { "Europe/Paris",                   "Europe",    "CET",  "CEST", 60,   OLIVE_DST_EU   },
        { "Europe/Berlin",                  "Europe",    "CET",  "CEST", 60,   OLIVE_DST_EU   },
        { "Europe/Zurich",                  "Europe",    "CET",  "CEST", 60,   OLIVE_DST_EU   },
        { "Europe/Athens",                  "Europe",    "EET",  "EEST", 120,  OLIVE_DST_EU   },
        { "Africa/Cairo",                   "Africa",    "EET",  "EET",  120,  OLIVE_DST_NONE },
        { "Africa/Johannesburg",            "Africa",    "SAST", "SAST", 120,  OLIVE_DST_NONE },
        { "Asia/Jerusalem",                 "Middle East","IST", "IDT",  120,  OLIVE_DST_IL   },
        { "Europe/Istanbul",                "Europe",    "TRT",  "TRT",  180,  OLIVE_DST_NONE },
        { "Asia/Riyadh",                    "Middle East","AST", "AST",  180,  OLIVE_DST_NONE },
        { "Asia/Dubai",                     "Middle East","GST", "GST",  240,  OLIVE_DST_NONE },
        { "Asia/Kolkata",                   "Asia",      "IST",  "IST",  330,  OLIVE_DST_NONE },
        { "Asia/Kathmandu",                 "Asia",      "NPT",  "NPT",  345,  OLIVE_DST_NONE },
        { "Asia/Bangkok",                   "Asia",      "ICT",  "ICT",  420,  OLIVE_DST_NONE },
        { "Asia/Singapore",                 "Asia",      "SGT",  "SGT",  480,  OLIVE_DST_NONE },
        { "Asia/Shanghai",                  "Asia",      "CST",  "CST",  480,  OLIVE_DST_NONE },
        { "Asia/Tokyo",                     "Asia",      "JST",  "JST",  540,  OLIVE_DST_NONE },
        { "Asia/Seoul",                     "Asia",      "KST",  "KST",  540,  OLIVE_DST_NONE },
        { "Australia/Adelaide",             "Oceania",   "ACST", "ACDT", 570,  OLIVE_DST_AU   },
        { "Australia/Sydney",               "Oceania",   "AEST", "AEDT", 600,  OLIVE_DST_AU   },
        { "Pacific/Auckland",               "Oceania",   "NZST", "NZDT", 720,  OLIVE_DST_NZ   },
    };
    return k_zones;
}

static inline usize olive_tz_count(void) {
    return 35U;
}

/* ==================== Civil Calendar Math (Howard Hinnant O(1)) ==================== */

static inline bool olive_is_leap_year(i32 y) {
    return ((y % 4 == 0) && (y % 100 != 0)) || (y % 400 == 0);
}

static inline u32 olive_days_in_month(i32 y, u32 m) {
    static const u8 k_dim[12] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
    if (m < 1U || m > 12U) return 0U;
    if (m == 2U && olive_is_leap_year(y)) return 29U;
    return k_dim[m - 1U];
}

/* Days since 1970-01-01 (can be negative for dates before 1970). */
static inline i64 olive_days_from_civil(i32 y, u32 m, u32 d) {
    i64 yr = (i64)y - (m <= 2U ? 1 : 0);
    i64 era = (yr >= 0 ? yr : yr - 399) / 400;
    u64 yoe = (u64)(yr - era * 400);
    u64 mp = (u64)(m > 2U ? m - 3U : m + 9U);
    u64 doy = (153ULL * mp + 2ULL) / 5ULL + (u64)d - 1ULL;
    u64 doe = yoe * 365ULL + yoe / 4ULL - yoe / 100ULL + doy;
    return era * 146097LL + (i64)doe - 719468LL;
}

static inline void olive_civil_from_days(i64 z, i32 *out_y, u32 *out_m, u32 *out_d) {
    i64 zz = z + 719468LL;
    i64 era = (zz >= 0 ? zz : zz - 146096LL) / 146097LL;
    u64 doe = (u64)(zz - era * 146097LL);
    u64 yoe = (doe - doe / 1460ULL + doe / 36524ULL - doe / 146096ULL) / 365ULL;
    i64 y = (i64)yoe + era * 400LL;
    u64 doy = doe - (365ULL * yoe + yoe / 4ULL - yoe / 100ULL);
    u64 mp = (5ULL * doy + 2ULL) / 153ULL;
    u32 d = (u32)(doy - (153ULL * mp + 2ULL) / 5ULL + 1ULL);
    u32 m = (u32)(mp < 10ULL ? mp + 3ULL : mp - 9ULL);
    if (m <= 2U) y += 1LL;
    if (out_y) *out_y = (i32)y;
    if (out_m) *out_m = m;
    if (out_d) *out_d = d;
}

/* 0=Sun, 1=Mon, ..., 6=Sat */
static inline u8 olive_weekday_from_days(i64 z) {
    i64 w = (z + 4LL) % 7LL;
    if (w < 0) w += 7LL;
    return (u8)w;
}

/* Returns day-of-month (1..31) for the N-th weekday (nth=1..4) or last (nth<0). */
static inline u32 olive_nth_weekday_day(i32 y, u32 m, u32 target_wday, int nth) {
    u32 dim = olive_days_in_month(y, m);
    if (dim == 0U) return 1U;
    if (nth < 0) {
        i64 last_d = olive_days_from_civil(y, m, dim);
        u32 last_w = olive_weekday_from_days(last_d);
        u32 back = (last_w + 7U - (target_wday % 7U)) % 7U;
        return dim - back;
    }
    if (nth == 0) nth = 1;
    i64 first_d = olive_days_from_civil(y, m, 1U);
    u32 first_w = olive_weekday_from_days(first_d);
    u32 fwd = ((target_wday % 7U) + 7U - first_w) % 7U;
    u32 day = 1U + fwd + (u32)(nth - 1) * 7U;
    if (day > dim) day -= 7U;
    return day;
}

/* Convert a local standard civil time to UTC epoch seconds given std_off_min. */
static inline i64 olive_local_std_to_utc_i64(i32 y, u32 m, u32 d, u32 h, u32 mn, u32 s, i16 std_off_min) {
    i64 days = olive_days_from_civil(y, m, d);
    i64 local_sec = days * 86400LL + (i64)h * 3600LL + (i64)mn * 60LL + (i64)s;
    return local_sec - (i64)std_off_min * 60LL;
}

/* ==================== DST & Effective Offset Calculation ==================== */

static inline i16 olive_tz_effective_offset(i16 std_off_min, u8 dst_rule, u64 utc_sec, bool *out_is_dst) {
    bool is_dst = false;
    i64 utc = (i64)utc_sec;
    i64 std_days = (utc + (i64)std_off_min * 60LL);
    if (std_days >= 0) std_days /= 86400LL;
    else std_days = (std_days - 86399LL) / 86400LL;
    i32 y = 1970;
    u32 m = 1, d = 1;
    olive_civil_from_days(std_days, &y, &m, &d);
    /* Also determine UTC year for EU rule */
    i32 uy = 1970;
    olive_civil_from_days(utc / 86400LL, &uy, NULL, NULL);

    switch (dst_rule) {
    case OLIVE_DST_US: {
        u32 start_d = olive_nth_weekday_day(y, 3U, 0U, 2);  /* 2nd Sun Mar */
        u32 end_d   = olive_nth_weekday_day(y, 11U, 0U, 1); /* 1st Sun Nov */
        i64 start_u = olive_local_std_to_utc_i64(y, 3U, start_d, 2U, 0U, 0U, std_off_min);
        /* Ends at 02:00 local DST = 01:00 local standard */
        i64 end_u   = olive_local_std_to_utc_i64(y, 11U, end_d, 1U, 0U, 0U, std_off_min);
        is_dst = (utc >= start_u && utc < end_u);
        break;
    }
    case OLIVE_DST_EU: {
        u32 start_d = olive_nth_weekday_day(uy, 3U, 0U, -1);  /* Last Sun Mar */
        u32 end_d   = olive_nth_weekday_day(uy, 10U, 0U, -1); /* Last Sun Oct */
        i64 start_u = olive_days_from_civil(uy, 3U, start_d) * 86400LL + 3600LL;
        i64 end_u   = olive_days_from_civil(uy, 10U, end_d) * 86400LL + 3600LL;
        is_dst = (utc >= start_u && utc < end_u);
        break;
    }
    case OLIVE_DST_IL: {
        /* Israel: Friday before last Sunday of March 02:00 IST -> last Sunday of Oct 02:00 IDT (01:00 IST) */
        u32 last_sun_mar = olive_nth_weekday_day(y, 3U, 0U, -1);
        u32 start_d = (last_sun_mar > 2U) ? (last_sun_mar - 2U) : 1U;
        u32 end_d   = olive_nth_weekday_day(y, 10U, 0U, -1);
        i64 start_u = olive_local_std_to_utc_i64(y, 3U, start_d, 2U, 0U, 0U, std_off_min);
        i64 end_u   = olive_local_std_to_utc_i64(y, 10U, end_d, 1U, 0U, 0U, std_off_min);
        is_dst = (utc >= start_u && utc < end_u);
        break;
    }
    case OLIVE_DST_AU: {
        /* Australia: 1st Sun Oct 02:00 std -> 1st Sun Apr 03:00 DST (02:00 std), wraps year boundary */
        u32 end_d   = olive_nth_weekday_day(y, 4U, 0U, 1);
        u32 start_d = olive_nth_weekday_day(y, 10U, 0U, 1);
        i64 end_u   = olive_local_std_to_utc_i64(y, 4U, end_d, 2U, 0U, 0U, std_off_min);
        i64 start_u = olive_local_std_to_utc_i64(y, 10U, start_d, 2U, 0U, 0U, std_off_min);
        is_dst = (utc < end_u || utc >= start_u);
        break;
    }
    case OLIVE_DST_NZ: {
        /* New Zealand: last Sun Sep 02:00 std -> 1st Sun Apr 03:00 DST (02:00 std) */
        u32 end_d   = olive_nth_weekday_day(y, 4U, 0U, 1);
        u32 start_d = olive_nth_weekday_day(y, 9U, 0U, -1);
        i64 end_u   = olive_local_std_to_utc_i64(y, 4U, end_d, 2U, 0U, 0U, std_off_min);
        i64 start_u = olive_local_std_to_utc_i64(y, 9U, start_d, 2U, 0U, 0U, std_off_min);
        is_dst = (utc < end_u || utc >= start_u);
        break;
    }
    default:
        is_dst = false;
        break;
    }

    if (out_is_dst) *out_is_dst = is_dst;
    return is_dst ? (i16)(std_off_min + 60) : std_off_min;
}

/* ==================== Formatting Offset & Time Zone Resolution ==================== */

static inline usize olive_format_offset(i16 off_min, bool colon, char *buf, usize cap) {
    if (!buf || cap == 0) return 0;
    bool neg = off_min < 0;
    i32 a = neg ? -(i32)off_min : (i32)off_min;
    u32 hh = (u32)(a / 60);
    u32 mm = (u32)(a % 60);
    usize p = 0;
    if (p + 1 < cap) buf[p++] = neg ? '-' : '+';
    if (p + 1 < cap) buf[p++] = (char)('0' + ((hh / 10U) % 10U));
    if (p + 1 < cap) buf[p++] = (char)('0' + (hh % 10U));
    if (colon && p + 1 < cap) buf[p++] = ':';
    if (p + 1 < cap) buf[p++] = (char)('0' + ((mm / 10U) % 10U));
    if (p + 1 < cap) buf[p++] = (char)('0' + (mm % 10U));
    buf[p] = 0;
    return p;
}

static inline bool olive_tz_parse_offset(const char *s, i16 *out_min) {
    if (!s || !s[0] || !out_min) return false;
    const char *p = s;
    if (olive_tz_starts_ci(p, "UTC")) p += 3;
    else if (olive_tz_starts_ci(p, "GMT")) p += 3;
    if (*p == 0) {
        if (p == s) return false;
        *out_min = 0;
        return true;
    }
    if (*p != '+' && *p != '-') return false;
    bool neg = (*p == '-');
    p++;
    if (!olive_tz_isdigit(*p)) return false;

    u32 hh = 0, mm = 0;
    u32 hdigits = 0;
    while (olive_tz_isdigit(*p) && hdigits < 4U) {
        hh = hh * 10U + (u32)(*p - '0');
        p++;
        hdigits++;
    }
    if (*p == ':') {
        p++;
        if (!olive_tz_isdigit(p[0]) || !olive_tz_isdigit(p[1])) return false;
        mm = (u32)(p[0] - '0') * 10U + (u32)(p[1] - '0');
        p += 2;
    } else if (hdigits == 4U) {
        mm = hh % 100U;
        hh = hh / 100U;
    } else if (hdigits == 3U) {
        mm = hh % 100U;
        hh = hh / 100U;
    }
    if (*p != 0) return false;
    if (hh > 14U || mm > 59U) return false;
    i32 total = (i32)hh * 60 + (i32)mm;
    if (neg) total = -total;
    if (total < -720 || total > 840) return false;
    *out_min = (i16)total;
    return true;
}

static inline bool olive_tz_resolve(const char *spec, OliveTimeInfo *out) {
    if (!spec || !spec[0] || !out) return false;
    /* Trim leading/trailing ASCII whitespace */
    while (*spec == ' ' || *spec == '\t') spec++;
    usize len = olive_tz_strlen(spec);
    while (len > 0 && (spec[len - 1] == ' ' || spec[len - 1] == '\t' || spec[len - 1] == '\n' || spec[len - 1] == '\r')) {
        len--;
    }
    if (len == 0 || len >= 32U) return false;
    char clean[32];
    for (usize i = 0; i < len; i++) clean[i] = spec[i];
    clean[len] = 0;

    const OliveTzEntry *matched = NULL;
    const OliveTzEntry *tbl = olive_tz_table();
    usize cnt = olive_tz_count();

    /* 1. Exact IANA name match (case-insensitive) */
    for (usize i = 0; i < cnt; i++) {
        if (olive_tz_streq_ci(clean, tbl[i].name)) {
            matched = &tbl[i];
            break;
        }
    }
    /* 2. Common aliases / abbreviations */
    if (!matched) {
        if (olive_tz_streq_ci(clean, "Z") || olive_tz_streq_ci(clean, "GMT") ||
            olive_tz_streq_ci(clean, "Etc/UTC") || olive_tz_streq_ci(clean, "Etc/GMT")) {
            matched = &tbl[0]; /* UTC */
        } else if (olive_tz_streq_ci(clean, "Tel_Aviv") || olive_tz_streq_ci(clean, "Asia/Tel_Aviv") ||
                   olive_tz_streq_ci(clean, "Israel") || olive_tz_streq_ci(clean, "IL")) {
            return olive_tz_resolve("Asia/Jerusalem", out);
        } else if (olive_tz_streq_ci(clean, "EST") || olive_tz_streq_ci(clean, "US/Eastern")) {
            return olive_tz_resolve("America/New_York", out);
        } else if (olive_tz_streq_ci(clean, "CST") || olive_tz_streq_ci(clean, "US/Central")) {
            return olive_tz_resolve("America/Chicago", out);
        } else if (olive_tz_streq_ci(clean, "MST") || olive_tz_streq_ci(clean, "US/Mountain")) {
            return olive_tz_resolve("America/Denver", out);
        } else if (olive_tz_streq_ci(clean, "PST") || olive_tz_streq_ci(clean, "US/Pacific")) {
            return olive_tz_resolve("America/Los_Angeles", out);
        } else if (olive_tz_streq_ci(clean, "CET") || olive_tz_streq_ci(clean, "EU")) {
            return olive_tz_resolve("Europe/Berlin", out);
        } else if (olive_tz_streq_ci(clean, "EET")) {
            return olive_tz_resolve("Europe/Athens", out);
        } else if (olive_tz_streq_ci(clean, "JST")) {
            return olive_tz_resolve("Asia/Tokyo", out);
        } else if (olive_tz_streq_ci(clean, "KST")) {
            return olive_tz_resolve("Asia/Seoul", out);
        } else if (olive_tz_streq_ci(clean, "BST") || olive_tz_streq_ci(clean, "UK")) {
            return olive_tz_resolve("Europe/London", out);
        }
    }
    /* 3. City suffix match (e.g. "Jerusalem", "New_York", "Tokyo") */
    if (!matched) {
        for (usize i = 0; i < cnt; i++) {
            if (olive_tz_streq_ci(clean, olive_tz_city_suffix(tbl[i].name))) {
                matched = &tbl[i];
                break;
            }
        }
    }

    if (matched) {
        out->tz_offset_min = matched->std_offset_min;
        out->tz_dst_rule = matched->dst_rule;
        olive_tz_copy(out->tz_name, matched->name, sizeof(out->tz_name));
        olive_tz_copy(out->tz_std_abbr, matched->std_abbr, sizeof(out->tz_std_abbr));
        olive_tz_copy(out->tz_dst_abbr, matched->dst_abbr, sizeof(out->tz_dst_abbr));
        return true;
    }

    /* 4. Fixed offset syntax (e.g. "UTC+2", "UTC+02:00", "GMT-5", "+05:30", "-0500") */
    i16 off = 0;
    if (olive_tz_parse_offset(clean, &off)) {
        out->tz_offset_min = off;
        out->tz_dst_rule = OLIVE_DST_NONE;
        if (off == 0) {
            olive_tz_copy(out->tz_name, "UTC", sizeof(out->tz_name));
            olive_tz_copy(out->tz_std_abbr, "UTC", sizeof(out->tz_std_abbr));
            olive_tz_copy(out->tz_dst_abbr, "UTC", sizeof(out->tz_dst_abbr));
        } else {
            char obuf[8];
            olive_format_offset(off, true, obuf, sizeof(obuf));
            olive_tz_copy(out->tz_name, "UTC", sizeof(out->tz_name));
            usize tl = olive_tz_strlen(out->tz_name);
            olive_tz_copy(out->tz_name + tl, obuf, sizeof(out->tz_name) - tl);
            olive_tz_copy(out->tz_std_abbr, "UTC", sizeof(out->tz_std_abbr));
            if (off % 60 == 0) {
                i32 hr = off / 60;
                usize p = 3;
                out->tz_std_abbr[p++] = hr < 0 ? '-' : '+';
                u32 ah = (u32)(hr < 0 ? -hr : hr);
                if (ah >= 10U && p + 1 < sizeof(out->tz_std_abbr)) {
                    out->tz_std_abbr[p++] = (char)('0' + (ah / 10U));
                }
                if (p + 1 < sizeof(out->tz_std_abbr)) {
                    out->tz_std_abbr[p++] = (char)('0' + (ah % 10U));
                }
                out->tz_std_abbr[p] = 0;
            } else {
                olive_format_offset(off, false, out->tz_std_abbr, sizeof(out->tz_std_abbr));
            }
            olive_tz_copy(out->tz_dst_abbr, out->tz_std_abbr, sizeof(out->tz_dst_abbr));
        }
        return true;
    }

    return false;
}

/* ==================== Epoch <-> OliveDateTime Conversions ==================== */

static inline void olive_unix_to_datetime(u64 utc_sec, const OliveTimeInfo *tz, OliveDateTime *out) {
    if (!out) return;
    olive_tz_zero(out, sizeof(*out));
    i16 std_off = tz ? tz->tz_offset_min : 0;
    u8 dst_rule = tz ? tz->tz_dst_rule : OLIVE_DST_NONE;
    bool is_dst = false;
    i16 eff_off = olive_tz_effective_offset(std_off, dst_rule, utc_sec, &is_dst);

    i64 local = (i64)utc_sec + (i64)eff_off * 60LL;
    i64 days;
    i64 sod;
    if (local >= 0) {
        days = local / 86400LL;
        sod  = local % 86400LL;
    } else {
        days = (local - 86399LL) / 86400LL;
        sod  = local - days * 86400LL;
    }

    i32 y = 1970;
    u32 m = 1, d = 1;
    olive_civil_from_days(days, &y, &m, &d);

    out->year = y;
    out->month = (u8)m;
    out->day = (u8)d;
    out->hour = (u8)(sod / 3600LL);
    out->minute = (u8)((sod % 3600LL) / 60LL);
    out->second = (u8)(sod % 60LL);
    out->wday = olive_weekday_from_days(days);
    i64 jan1 = olive_days_from_civil(y, 1U, 1U);
    out->yday = (u16)(days - jan1 + 1LL);
    out->tz_offset_min = eff_off;
    out->is_dst = is_dst;
    if (tz && tz->tz_std_abbr[0]) {
        olive_tz_copy(out->tz_abbr, (is_dst && tz->tz_dst_abbr[0]) ? tz->tz_dst_abbr : tz->tz_std_abbr,
                      sizeof(out->tz_abbr));
    } else {
        olive_tz_copy(out->tz_abbr, "UTC", sizeof(out->tz_abbr));
    }
}

static inline bool olive_datetime_to_unix(const OliveDateTime *dt, u64 *out_utc) {
    if (!dt || !out_utc) return false;
    if (dt->year < 1970 || dt->year > 2199) return false;
    if (dt->month < 1U || dt->month > 12U) return false;
    u32 mdays = olive_days_in_month(dt->year, dt->month);
    if (dt->day < 1U || dt->day > mdays) return false;
    if (dt->hour > 23U || dt->minute > 59U || dt->second > 59U) return false;
    if (dt->tz_offset_min < -720 || dt->tz_offset_min > 840) return false;

    i64 days = olive_days_from_civil(dt->year, dt->month, dt->day);
    i64 sec = days * 86400LL + (i64)dt->hour * 3600LL + (i64)dt->minute * 60LL + (i64)dt->second;
    sec -= (i64)dt->tz_offset_min * 60LL;
    if (sec < 0) return false;
    *out_utc = (u64)sec;
    return true;
}

/* ==================== strftime-style Formatter ==================== */

static inline void olive_tz_putc(char *buf, usize *pos, usize cap, char c) {
    if (*pos + 1 < cap) buf[(*pos)++] = c;
}

static inline void olive_tz_puts(char *buf, usize *pos, usize cap, const char *s) {
    if (!s) return;
    while (*s && *pos + 1 < cap) buf[(*pos)++] = *s++;
}

static inline void olive_tz_put_num(char *buf, usize *pos, usize cap, u64 v, int width, char pad) {
    char tmp[24];
    int n = 0;
    if (v == 0) {
        tmp[n++] = '0';
    } else {
        while (v > 0 && n < 24) {
            tmp[n++] = (char)('0' + (v % 10ULL));
            v /= 10ULL;
        }
    }
    while (n < width) {
        olive_tz_putc(buf, pos, cap, pad);
        width--;
    }
    for (int i = n - 1; i >= 0; i--) olive_tz_putc(buf, pos, cap, tmp[i]);
}

static inline usize olive_format_datetime(const OliveDateTime *dt, u64 utc_sec,
                                          const char *fmt, char *buf, usize cap) {
    static const char *const k_wshort[7] = { "Sun","Mon","Tue","Wed","Thu","Fri","Sat" };
    static const char *const k_wlong[7]  = { "Sunday","Monday","Tuesday","Wednesday","Thursday","Friday","Saturday" };
    static const char *const k_mshort[12] = { "Jan","Feb","Mar","Apr","May","Jun","Jul","Aug","Sep","Oct","Nov","Dec" };
    static const char *const k_mlong[12]  = { "January","February","March","April","May","June",
                                              "July","August","September","October","November","December" };
    if (!buf || cap == 0) return 0;
    buf[0] = 0;
    if (!dt || !fmt) return 0;
    usize p = 0;
    u32 wd = dt->wday < 7U ? dt->wday : 0U;
    u32 mo = (dt->month >= 1U && dt->month <= 12U) ? (dt->month - 1U) : 0U;
    u32 h12 = dt->hour % 12U;
    if (h12 == 0U) h12 = 12U;

    for (const char *s = fmt; *s && p + 1 < cap; s++) {
        if (*s != '%') {
            olive_tz_putc(buf, &p, cap, *s);
            continue;
        }
        s++;
        if (!*s) {
            olive_tz_putc(buf, &p, cap, '%');
            break;
        }
        switch (*s) {
        case '%': olive_tz_putc(buf, &p, cap, '%'); break;
        case 'n': olive_tz_putc(buf, &p, cap, '\n'); break;
        case 't': olive_tz_putc(buf, &p, cap, '\t'); break;
        case 'Y': olive_tz_put_num(buf, &p, cap, (u64)(dt->year > 0 ? dt->year : 0), 4, '0'); break;
        case 'y': olive_tz_put_num(buf, &p, cap, (u64)((dt->year > 0 ? dt->year : 0) % 100), 2, '0'); break;
        case 'm': olive_tz_put_num(buf, &p, cap, dt->month, 2, '0'); break;
        case 'd': olive_tz_put_num(buf, &p, cap, dt->day, 2, '0'); break;
        case 'e': olive_tz_put_num(buf, &p, cap, dt->day, 2, ' '); break;
        case 'H': olive_tz_put_num(buf, &p, cap, dt->hour, 2, '0'); break;
        case 'I': olive_tz_put_num(buf, &p, cap, h12, 2, '0'); break;
        case 'k': olive_tz_put_num(buf, &p, cap, dt->hour, 2, ' '); break;
        case 'l': olive_tz_put_num(buf, &p, cap, h12, 2, ' '); break;
        case 'M': olive_tz_put_num(buf, &p, cap, dt->minute, 2, '0'); break;
        case 'S': olive_tz_put_num(buf, &p, cap, dt->second, 2, '0'); break;
        case 'p': olive_tz_puts(buf, &p, cap, dt->hour < 12U ? "AM" : "PM"); break;
        case 'P': olive_tz_puts(buf, &p, cap, dt->hour < 12U ? "am" : "pm"); break;
        case 'a': olive_tz_puts(buf, &p, cap, k_wshort[wd]); break;
        case 'A': olive_tz_puts(buf, &p, cap, k_wlong[wd]); break;
        case 'b':
        case 'h': olive_tz_puts(buf, &p, cap, k_mshort[mo]); break;
        case 'B': olive_tz_puts(buf, &p, cap, k_mlong[mo]); break;
        case 'Z': olive_tz_puts(buf, &p, cap, dt->tz_abbr[0] ? dt->tz_abbr : "UTC"); break;
        case 'z': {
            char ob[8];
            olive_format_offset(dt->tz_offset_min, false, ob, sizeof(ob));
            olive_tz_puts(buf, &p, cap, ob);
            break;
        }
        case 's': olive_tz_put_num(buf, &p, cap, utc_sec, 1, '0'); break;
        case 'w': olive_tz_put_num(buf, &p, cap, wd, 1, '0'); break;
        case 'u': olive_tz_put_num(buf, &p, cap, wd == 0U ? 7U : wd, 1, '0'); break;
        case 'j': olive_tz_put_num(buf, &p, cap, dt->yday, 3, '0'); break;
        case 'F':
            olive_tz_put_num(buf, &p, cap, (u64)(dt->year > 0 ? dt->year : 0), 4, '0');
            olive_tz_putc(buf, &p, cap, '-');
            olive_tz_put_num(buf, &p, cap, dt->month, 2, '0');
            olive_tz_putc(buf, &p, cap, '-');
            olive_tz_put_num(buf, &p, cap, dt->day, 2, '0');
            break;
        case 'T':
            olive_tz_put_num(buf, &p, cap, dt->hour, 2, '0');
            olive_tz_putc(buf, &p, cap, ':');
            olive_tz_put_num(buf, &p, cap, dt->minute, 2, '0');
            olive_tz_putc(buf, &p, cap, ':');
            olive_tz_put_num(buf, &p, cap, dt->second, 2, '0');
            break;
        case 'R':
            olive_tz_put_num(buf, &p, cap, dt->hour, 2, '0');
            olive_tz_putc(buf, &p, cap, ':');
            olive_tz_put_num(buf, &p, cap, dt->minute, 2, '0');
            break;
        case 'r':
            olive_tz_put_num(buf, &p, cap, h12, 2, '0');
            olive_tz_putc(buf, &p, cap, ':');
            olive_tz_put_num(buf, &p, cap, dt->minute, 2, '0');
            olive_tz_putc(buf, &p, cap, ':');
            olive_tz_put_num(buf, &p, cap, dt->second, 2, '0');
            olive_tz_putc(buf, &p, cap, ' ');
            olive_tz_puts(buf, &p, cap, dt->hour < 12U ? "AM" : "PM");
            break;
        case 'D':
            olive_tz_put_num(buf, &p, cap, dt->month, 2, '0');
            olive_tz_putc(buf, &p, cap, '/');
            olive_tz_put_num(buf, &p, cap, dt->day, 2, '0');
            olive_tz_putc(buf, &p, cap, '/');
            olive_tz_put_num(buf, &p, cap, (u64)((dt->year > 0 ? dt->year : 0) % 100), 2, '0');
            break;
        case 'c': {
            char sub[80];
            olive_format_datetime(dt, utc_sec, "%a %b %e %H:%M:%S %Z %Y", sub, sizeof(sub));
            olive_tz_puts(buf, &p, cap, sub);
            break;
        }
        default:
            olive_tz_putc(buf, &p, cap, '%');
            olive_tz_putc(buf, &p, cap, *s);
            break;
        }
    }
    buf[p] = 0;
    return p;
}

/* ==================== Datetime String Parser ==================== */

static inline bool olive_parse_fixed_digits(const char *s, usize n, u32 *out) {
    u32 v = 0;
    for (usize i = 0; i < n; i++) {
        if (!olive_tz_isdigit(s[i])) return false;
        v = v * 10U + (u32)(s[i] - '0');
    }
    *out = v;
    return true;
}

/* Supports "@<epoch>", "YYYY-MM-DD HH:MM:SS", "YYYY-MM-DDTHH:MM:SS[Z]", "YYYY-MM-DD HH:MM". */
static inline bool olive_parse_datetime_str(const char *s, const OliveTimeInfo *tz, u64 *out_utc) {
    if (!s || !out_utc) return false;
    while (*s == ' ' || *s == '\t') s++;
    if (!*s) return false;

    if (*s == '@') {
        s++;
        if (!olive_tz_isdigit(*s)) return false;
        u64 ep = 0;
        while (olive_tz_isdigit(*s)) {
            if (ep > 410244480ULL) return false;
            ep = ep * 10ULL + (u64)(*s - '0');
            s++;
        }
        while (*s == ' ' || *s == '\t') s++;
        if (*s != 0) return false;
        *out_utc = ep;
        return true;
    }

    usize len = olive_tz_strlen(s);
    while (len > 0 && (s[len - 1] == ' ' || s[len - 1] == '\t' || s[len - 1] == '\n')) len--;
    if (len < 16U) return false;

    u32 y = 0, mo = 0, d = 0, hh = 0, mm = 0, ss = 0;
    if (!olive_parse_fixed_digits(s, 4, &y) || s[4] != '-' ||
        !olive_parse_fixed_digits(s + 5, 2, &mo) || s[7] != '-' ||
        !olive_parse_fixed_digits(s + 8, 2, &d)) {
        return false;
    }
    if (s[10] != ' ' && s[10] != 'T' && s[10] != 't') return false;
    if (!olive_parse_fixed_digits(s + 11, 2, &hh) || s[13] != ':' ||
        !olive_parse_fixed_digits(s + 14, 2, &mm)) {
        return false;
    }
    bool force_utc = false;
    usize pos = 16U;
    if (pos < len && s[pos] == ':') {
        if (pos + 3U > len || !olive_parse_fixed_digits(s + pos + 1U, 2, &ss)) return false;
        pos += 3U;
    }
    if (pos < len) {
        if (pos + 1U == len && (s[pos] == 'Z' || s[pos] == 'z')) {
            force_utc = true;
            pos++;
        } else {
            return false;
        }
    }

    if (y < 1970U || y > 2199U || mo < 1U || mo > 12U) return false;
    u32 mdays = olive_days_in_month((i32)y, mo);
    if (d < 1U || d > mdays || hh > 23U || mm > 59U || ss > 59U) return false;

    OliveDateTime dt;
    olive_tz_zero(&dt, sizeof(dt));
    dt.year = (i32)y;
    dt.month = (u8)mo;
    dt.day = (u8)d;
    dt.hour = (u8)hh;
    dt.minute = (u8)mm;
    dt.second = (u8)ss;

    if (force_utc || !tz) {
        dt.tz_offset_min = 0;
        return olive_datetime_to_unix(&dt, out_utc);
    }

    /* Iterative resolution for DST-aware local -> UTC conversion */
    dt.tz_offset_min = tz->tz_offset_min;
    u64 guess = 0;
    if (!olive_datetime_to_unix(&dt, &guess)) return false;
    i16 eff = olive_tz_effective_offset(tz->tz_offset_min, tz->tz_dst_rule, guess, NULL);
    dt.tz_offset_min = eff;
    return olive_datetime_to_unix(&dt, out_utc);
}
