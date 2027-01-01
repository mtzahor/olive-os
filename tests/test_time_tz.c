#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <olive/time_tz.h>

static void test_leap_and_calendar(void) {
    assert(olive_is_leap_year(2000));
    assert(olive_is_leap_year(2024));
    assert(olive_is_leap_year(2028));
    assert(!olive_is_leap_year(1900));
    assert(!olive_is_leap_year(2100));
    assert(!olive_is_leap_year(2026));
    assert(olive_days_in_month(2024, 2) == 29);
    assert(olive_days_in_month(2026, 2) == 28);
    assert(olive_days_in_month(2100, 2) == 28);
    assert(olive_days_in_month(2026, 12) == 31);
    assert(olive_days_in_month(2026, 0) == 0);
    assert(olive_days_in_month(2026, 13) == 0);

    /* Unix epoch 1970-01-01 was Thursday (4) */
    assert(olive_days_from_civil(1970, 1, 1) == 0);
    assert(olive_weekday_from_days(0) == 4);

    /* Roundtrip every day from 1970-01-01 through 2099-12-31 */
    i64 end_d = olive_days_from_civil(2099, 12, 31);
    for (i64 d = 0; d <= end_d; d++) {
        i32 y = 0; u32 m = 0, day = 0;
        olive_civil_from_days(d, &y, &m, &day);
        assert(m >= 1 && m <= 12);
        assert(day >= 1 && day <= olive_days_in_month(y, m));
        assert(olive_days_from_civil(y, m, day) == d);
    }

    /* Known date: 2027-01-01 is Friday (5) */
    assert(olive_weekday_from_days(olive_days_from_civil(2027, 1, 1)) == 5);
    /* Known date: 2024-02-29 is Thursday (4) */
    assert(olive_weekday_from_days(olive_days_from_civil(2024, 2, 29)) == 4);
    printf("  [PASS] Leap years & civil roundtrip (1970..2099, %lld days)\n", (long long)(end_d + 1));
}

static void test_dst_transitions(void) {
    OliveTimeInfo ti;
    OliveDateTime dt;
    bool dst = false;

    /* US: 2026 spring forward 2nd Sun Mar = Mar 8 02:00 EST (07:00 UTC) */
    olive_tz_zero(&ti, sizeof(ti));
    assert(olive_tz_resolve("America/New_York", &ti));
    u64 us_pre = (u64)olive_days_from_civil(2026, 3, 8) * 86400ULL + 6ULL * 3600ULL + 59ULL * 60ULL + 59ULL;
    u64 us_on  = us_pre + 1ULL;
    assert(olive_tz_effective_offset(ti.tz_offset_min, ti.tz_dst_rule, us_pre, &dst) == -300 && !dst);
    assert(olive_tz_effective_offset(ti.tz_offset_min, ti.tz_dst_rule, us_on,  &dst) == -240 &&  dst);
    olive_unix_to_datetime(us_pre, &ti, &dt);
    assert(dt.hour == 1 && dt.minute == 59 && strcmp(dt.tz_abbr, "EST") == 0);
    olive_unix_to_datetime(us_on, &ti, &dt);
    assert(dt.hour == 3 && dt.minute == 0 && strcmp(dt.tz_abbr, "EDT") == 0);

    /* US: 2026 fall back 1st Sun Nov = Nov 1 02:00 EDT (06:00 UTC) */
    u64 us_fb_pre = (u64)olive_days_from_civil(2026, 11, 1) * 86400ULL + 5ULL * 3600ULL + 59ULL * 60ULL + 59ULL;
    assert(olive_tz_effective_offset(ti.tz_offset_min, ti.tz_dst_rule, us_fb_pre, &dst) == -240 && dst);
    assert(olive_tz_effective_offset(ti.tz_offset_min, ti.tz_dst_rule, us_fb_pre + 1ULL, &dst) == -300 && !dst);

    /* EU: 2026 last Sun Mar = Mar 29 01:00 UTC -> last Sun Oct = Oct 25 01:00 UTC */
    olive_tz_zero(&ti, sizeof(ti));
    assert(olive_tz_resolve("Europe/Berlin", &ti));
    u64 eu_start = (u64)olive_days_from_civil(2026, 3, 29) * 86400ULL + 3600ULL;
    u64 eu_end   = (u64)olive_days_from_civil(2026, 10, 25) * 86400ULL + 3600ULL;
    assert(olive_tz_effective_offset(ti.tz_offset_min, ti.tz_dst_rule, eu_start - 1ULL, &dst) == 60 && !dst);
    assert(olive_tz_effective_offset(ti.tz_offset_min, ti.tz_dst_rule, eu_start, &dst) == 120 && dst);
    assert(olive_tz_effective_offset(ti.tz_offset_min, ti.tz_dst_rule, eu_end - 1ULL, &dst) == 120 && dst);
    assert(olive_tz_effective_offset(ti.tz_offset_min, ti.tz_dst_rule, eu_end, &dst) == 60 && !dst);

    /* Israel: 2026 last Sun Mar = Mar 29, so Fri before = Mar 27 02:00 IST (00:00 UTC) -> Oct 25 02:00 IDT (23:00 UTC Oct 24) */
    olive_tz_zero(&ti, sizeof(ti));
    assert(olive_tz_resolve("Asia/Jerusalem", &ti));
    u64 il_start = (u64)olive_days_from_civil(2026, 3, 27) * 86400ULL;
    u64 il_end   = (u64)olive_days_from_civil(2026, 10, 24) * 86400ULL + 23ULL * 3600ULL;
    assert(olive_tz_effective_offset(ti.tz_offset_min, ti.tz_dst_rule, il_start - 1ULL, &dst) == 120 && !dst);
    olive_unix_to_datetime(il_start, &ti, &dt);
    assert(dt.is_dst && dt.hour == 3 && strcmp(dt.tz_abbr, "IDT") == 0);
    olive_unix_to_datetime(il_end, &ti, &dt);
    assert(!dt.is_dst && dt.hour == 1 && strcmp(dt.tz_abbr, "IST") == 0);

    /* Southern Hemisphere: Australia/Sydney (Jan = AEDT +660, Jul = AEST +600) */
    olive_tz_zero(&ti, sizeof(ti));
    assert(olive_tz_resolve("Australia/Sydney", &ti));
    u64 jan = (u64)olive_days_from_civil(2026, 1, 15) * 86400ULL;
    u64 jul = (u64)olive_days_from_civil(2026, 7, 15) * 86400ULL;
    assert(olive_tz_effective_offset(ti.tz_offset_min, ti.tz_dst_rule, jan, &dst) == 660 && dst);
    assert(olive_tz_effective_offset(ti.tz_offset_min, ti.tz_dst_rule, jul, &dst) == 600 && !dst);

    /* Southern Hemisphere: Pacific/Auckland (Jan = NZDT +780, Jul = NZST +720) */
    olive_tz_zero(&ti, sizeof(ti));
    assert(olive_tz_resolve("Pacific/Auckland", &ti));
    assert(olive_tz_effective_offset(ti.tz_offset_min, ti.tz_dst_rule, jan, &dst) == 780 && dst);
    assert(olive_tz_effective_offset(ti.tz_offset_min, ti.tz_dst_rule, jul, &dst) == 720 && !dst);

    printf("  [PASS] DST transitions (US, EU, IL, AU, NZ)\n");
}

static void test_resolve_and_offsets(void) {
    OliveTimeInfo ti;
    OliveDateTime dt;
    u64 noon_utc = (u64)olive_days_from_civil(2027, 1, 1) * 86400ULL + 12ULL * 3600ULL;

    /* Half-hour and 45-minute zones */
    olive_tz_zero(&ti, sizeof(ti));
    assert(olive_tz_resolve("Asia/Kolkata", &ti));
    olive_unix_to_datetime(noon_utc, &ti, &dt);
    assert(dt.hour == 17 && dt.minute == 30 && dt.tz_offset_min == 330);

    olive_tz_zero(&ti, sizeof(ti));
    assert(olive_tz_resolve("Asia/Kathmandu", &ti));
    olive_unix_to_datetime(noon_utc, &ti, &dt);
    assert(dt.hour == 17 && dt.minute == 45 && dt.tz_offset_min == 345);

    /* City alias, case-insensitivity, fixed offset */
    assert(olive_tz_resolve("jerusalem", &ti) && strcmp(ti.tz_name, "Asia/Jerusalem") == 0);
    assert(olive_tz_resolve("Tel_Aviv", &ti) && strcmp(ti.tz_name, "Asia/Jerusalem") == 0);
    assert(olive_tz_resolve("JST", &ti) && strcmp(ti.tz_name, "Asia/Tokyo") == 0);
    assert(olive_tz_resolve("UTC+2", &ti) && ti.tz_offset_min == 120 && strcmp(ti.tz_name, "UTC+02:00") == 0);
    assert(olive_tz_resolve("UTC-05:30", &ti) && ti.tz_offset_min == -330);
    assert(olive_tz_resolve("+0900", &ti) && ti.tz_offset_min == 540);
    assert(olive_tz_resolve("GMT+0", &ti) && ti.tz_offset_min == 0 && strcmp(ti.tz_name, "UTC") == 0);

    /* Invalid specs rejected */
    assert(!olive_tz_resolve("", &ti));
    assert(!olive_tz_resolve("Mars/Olympus", &ti));
    assert(!olive_tz_resolve("UTC+15", &ti));
    assert(!olive_tz_resolve("UTC-13", &ti));
    assert(!olive_tz_resolve("UTC+02:99", &ti));
    printf("  [PASS] Zone resolution, aliases & fractional offsets\n");
}

static void test_format_and_parse(void) {
    OliveTimeInfo ti;
    OliveDateTime dt;
    char buf[128];

    olive_tz_zero(&ti, sizeof(ti));
    assert(olive_tz_resolve("Asia/Tokyo", &ti));
    u64 ep = (u64)olive_days_from_civil(2027, 1, 1) * 86400ULL + 8ULL * 3600ULL + 24ULL * 60ULL + 5ULL;
    olive_unix_to_datetime(ep, &ti, &dt);

    olive_format_datetime(&dt, ep, "%Y-%m-%d %H:%M:%S %Z %z", buf, sizeof(buf));
    assert(strcmp(buf, "2027-01-01 17:24:05 JST +0900") == 0);
    olive_format_datetime(&dt, ep, "%a %b %e %I:%M %p %u %w %j", buf, sizeof(buf));
    assert(strcmp(buf, "Fri Jan  1 05:24 PM 5 5 001") == 0);
    olive_format_datetime(&dt, ep, "%F %T %%", buf, sizeof(buf));
    assert(strcmp(buf, "2027-01-01 17:24:05 %") == 0);

    /* Truncation safety */
    char tiny[6];
    olive_format_datetime(&dt, ep, "%Y-%m-%d", tiny, sizeof(tiny));
    assert(strcmp(tiny, "2027-") == 0);

    /* Parsing */
    u64 parsed = 0;
    assert(olive_parse_datetime_str("2027-01-01T08:24:05Z", &ti, &parsed) && parsed == ep);
    assert(olive_parse_datetime_str("2027-01-01 17:24:05", &ti, &parsed) && parsed == ep);
    assert(olive_parse_datetime_str("@1767225600", &ti, &parsed) && parsed == 1767225600ULL);
    assert(!olive_parse_datetime_str("2026-02-29 12:00:00", &ti, &parsed));
    assert(!olive_parse_datetime_str("2026-13-01 00:00:00", &ti, &parsed));
    assert(!olive_parse_datetime_str("not-a-date", &ti, &parsed));
    assert(olive_parse_datetime_str("2024-02-29T00:00:00Z", &ti, &parsed));
    printf("  [PASS] strftime formatting, truncation & datetime parsing\n");
}

int main(void) {
    printf("[TIME-TEST] Running civil calendar, DST & time zone unit tests...\n");
    test_leap_and_calendar();
    test_dst_transitions();
    test_resolve_and_offsets();
    test_format_and_parse();
    printf("[TIME-TEST] ALL CHECKS PASSED\n");
    return 0;
}
