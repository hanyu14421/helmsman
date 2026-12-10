#include "helmsman/compat.h"
#include "helmsman/clock.h"

#include "../test.h"

#include <stdlib.h>
#include <string.h>
#include <time.h>

static void test_days_from_civil(void)
{
    CHECK(hs_clock_days_from_civil(1970, 1, 1) == 0);
    CHECK(hs_clock_days_from_civil(1970, 1, 2) == 1);
    CHECK(hs_clock_days_from_civil(1969, 12, 31) == -1);
    CHECK(hs_clock_days_from_civil(2000, 1, 1) == 10957);
    CHECK(hs_clock_days_from_civil(2025, 12, 10) == 20432);
    /* Leap day: 2024-02-29 must be one day after 2024-02-28. */
    CHECK(hs_clock_days_from_civil(2024, 2, 29)
          - hs_clock_days_from_civil(2024, 2, 28) == 1);
    /* 2100 is not a leap year. */
    CHECK(hs_clock_days_from_civil(2100, 3, 1)
          - hs_clock_days_from_civil(2100, 2, 28) == 1);
}

static void test_format_utc(void)
{
    char buf[HS_CLOCK_STAMP_SIZE];
    size_t n;

    /* POSIX form, not bare "UTC": glibc keeps a stale cached offset for the
     * name form when TZ is rewritten at runtime. UTC0 is unambiguous on both
     * glibc and musl. */
    (void)setenv("TZ", "UTC0", 1);
    tzset();

    /* 2025-12-10T00:00:00Z */
    n = hs_clock_format_realtime(1765324800000000ULL, buf, sizeof(buf));
    CHECK(n > 0);
    CHECK(strcmp(buf, "2025-12-10T00:00:00.000000+00:00") == 0);
    CHECK(n == strlen(buf));
}

static void test_format_fraction(void)
{
    char buf[HS_CLOCK_STAMP_SIZE];

    /* POSIX form, not bare "UTC": glibc keeps a stale cached offset for the
     * name form when TZ is rewritten at runtime. UTC0 is unambiguous on both
     * glibc and musl. */
    (void)setenv("TZ", "UTC0", 1);
    tzset();

    CHECK(hs_clock_format_realtime(1765324800123456ULL, buf, sizeof(buf)) > 0);
    CHECK(strcmp(buf, "2025-12-10T00:00:00.123456+00:00") == 0);
}

static void test_small_buffer(void)
{
    char buf[8];

    CHECK(hs_clock_format_realtime(1765324800000000ULL, buf, sizeof(buf)) == 0);
    CHECK(hs_clock_format_realtime(1765324800000000ULL, NULL, 40) == 0);
}

static void test_monotonic_moves(void)
{
    uint64_t a = hs_clock_monotonic_msec();
    uint64_t b = hs_clock_realtime_usec();

    CHECK(b > 0);
    CHECK(hs_clock_monotonic_msec() >= a);
}

int main(void)
{
    test_days_from_civil();
    test_format_utc();
    test_format_fraction();
    test_small_buffer();
    test_monotonic_moves();
    TEST_REPORT("test-clock");
}
