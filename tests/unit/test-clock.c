#include "helmsman/compat.h"
#include "helmsman/clock.h"

#include "framework/hs_test.h"

#include <stdlib.h>
#include <string.h>
#include <time.h>

/* 2025-12-10T00:00:00Z */
#define EPOCH_2025_12_10 1765324800000000ULL

static void set_tz(const char *tz)
{
    (void)setenv("TZ", tz, 1);
    tzset();
}

static void test_days_from_civil(void)
{
    HS_EQ_I64(hs_clock_days_from_civil(1970, 1, 1), 0);
    HS_EQ_I64(hs_clock_days_from_civil(1970, 1, 2), 1);
    HS_EQ_I64(hs_clock_days_from_civil(1969, 12, 31), -1);
    HS_EQ_I64(hs_clock_days_from_civil(2000, 1, 1), 10957);
    HS_EQ_I64(hs_clock_days_from_civil(2025, 12, 10), 20432);

    /* Leap day exists in 2024, does not exist in 2100. */
    HS_EQ_I64(hs_clock_days_from_civil(2024, 2, 29)
              - hs_clock_days_from_civil(2024, 2, 28), 1);
    HS_EQ_I64(hs_clock_days_from_civil(2100, 3, 1)
              - hs_clock_days_from_civil(2100, 2, 28), 1);
    HS_EQ_I64(hs_clock_days_from_civil(2026, 1, 1)
              - hs_clock_days_from_civil(2025, 12, 31), 1);
}

static void test_format_utc(void)
{
    char buf[HS_CLOCK_STAMP_SIZE];
    size_t n;

    set_tz("UTC0");
    n = hs_clock_format_realtime(EPOCH_2025_12_10, buf, sizeof(buf));
    HS_EQ_U64(n, strlen(buf));
    HS_EQ_U64(n, 32);
    HS_EQ_STR(buf, "2025-12-10T00:00:00.000000+00:00");
}

/*
 * POSIX TZ strings need no zoneinfo data, so these offsets hold in a bare
 * container too. The sign is inverted on purpose: in TZ, the offset is what
 * you add to local time to get UTC.
 */
static void test_format_positive_offset(void)
{
    char buf[HS_CLOCK_STAMP_SIZE];

    set_tz("XXX-5:30");
    HS_CHECK(hs_clock_format_realtime(EPOCH_2025_12_10, buf, sizeof(buf)) > 0);
    HS_EQ_STR(buf, "2025-12-10T05:30:00.000000+05:30");
}

static void test_format_negative_offset(void)
{
    char buf[HS_CLOCK_STAMP_SIZE];

    set_tz("XXX3");
    HS_CHECK(hs_clock_format_realtime(EPOCH_2025_12_10, buf, sizeof(buf)) > 0);
    HS_EQ_STR(buf, "2025-12-09T21:00:00.000000-03:00");
}

static void test_fraction_is_microseconds(void)
{
    char buf[HS_CLOCK_STAMP_SIZE];

    set_tz("UTC0");
    HS_CHECK(hs_clock_format_realtime(EPOCH_2025_12_10 + 123456ULL, buf,
                                      sizeof(buf)) > 0);
    HS_EQ_STR(buf, "2025-12-10T00:00:00.123456+00:00");
}

static void test_small_buffer_is_refused(void)
{
    char buf[HS_CLOCK_STAMP_SIZE];

    HS_EQ_U64(hs_clock_format_realtime(EPOCH_2025_12_10, buf, 8), 0);
    HS_EQ_U64(hs_clock_format_realtime(EPOCH_2025_12_10, NULL, 40), 0);
    HS_EQ_U64(hs_clock_format_realtime(EPOCH_2025_12_10, buf, 0), 0);
}

static uint64_t frozen_now(void)
{
    return 424242;
}

static void test_monotonic_hook(void)
{
    uint64_t real_before;

    hs_clock_set_monotonic_hook(NULL);
    real_before = hs_clock_monotonic_msec();
    HS_CHECK(real_before > 0);

    hs_clock_set_monotonic_hook(frozen_now);
    HS_EQ_U64(hs_clock_monotonic_msec(), 424242);
    HS_EQ_U64(hs_clock_monotonic_msec(), 424242);

    hs_clock_set_monotonic_hook(NULL);
    HS_CHECK(hs_clock_monotonic_msec() >= real_before);
}

static void test_realtime_is_sane(void)
{
    /* After 2020-01-01 and before 2200-01-01: catches a zero return or a
     * seconds/microseconds mix-up without depending on the wall clock. */
    uint64_t now = hs_clock_realtime_usec();

    HS_CHECK(now > 1577836800000000ULL);
    HS_CHECK(now < 7258118400000000ULL);
}

int main(int argc, char **argv)
{
    static const struct hs_test_case cases[] = {
        { "days_from_civil", test_days_from_civil },
        { "format_utc", test_format_utc },
        { "format_positive_offset", test_format_positive_offset },
        { "format_negative_offset", test_format_negative_offset },
        { "fraction_is_microseconds", test_fraction_is_microseconds },
        { "small_buffer_is_refused", test_small_buffer_is_refused },
        { "monotonic_hook", test_monotonic_hook },
        { "realtime_is_sane", test_realtime_is_sane },
    };

    return hs_test_run(cases, HS_ARRAY_LEN(cases), argc, argv);
}
