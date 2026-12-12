#include "helmsman/compat.h"
#include "helmsman/clock.h"

#include <stdio.h>
#include <time.h>

static uint64_t (*monotonic_hook)(void);
static uint64_t (*realtime_hook)(void);

void hs_clock_set_monotonic_hook(uint64_t (*hook)(void))
{
    monotonic_hook = hook;
}

uint64_t hs_clock_monotonic_msec(void)
{
    struct timespec ts;

    if (monotonic_hook)
        return monotonic_hook();
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
        return 0;
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

void hs_clock_set_realtime_hook(uint64_t (*hook)(void))
{
    realtime_hook = hook;
}

uint64_t hs_clock_realtime_usec(void)
{
    struct timespec ts;

    if (realtime_hook)
        return realtime_hook();
    if (clock_gettime(CLOCK_REALTIME, &ts) != 0)
        return 0;
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}

/*
 * Howard Hinnant's days_from_civil. Used instead of the usual
 * localtime-minus-gmtime trick because that one needs a per-platform tm_gmtoff
 * (hidden behind _GNU_SOURCE on glibc, absent on musl by default).
 */
long long hs_clock_days_from_civil(int year, unsigned month, unsigned day)
{
    int y = year - (month <= 2u);
    const int era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = (unsigned)(y - era * 400);
    const unsigned doy = (153u * (month > 2u ? month - 3u : month + 9u) + 2u) / 5u + day - 1u;
    const unsigned doe = yoe * 365u + yoe / 4u - yoe / 100u + doy;

    return (long long)era * 146097 + (long long)doe - 719468;
}

static long long tm_seconds_of_day(const struct tm *tm)
{
    return (long long)tm->tm_hour * 3600 + (long long)tm->tm_min * 60 + (long long)tm->tm_sec;
}

size_t hs_clock_format_realtime(uint64_t usec, char *buf, size_t cap)
{
    const time_t secs = (time_t)(usec / 1000000u);
    const unsigned frac = (unsigned)(usec % 1000000u);
    struct tm local;
    struct tm utc;
    long long offset;
    unsigned abs_min;
    char sign;
    int n;

    if (!buf || cap < HS_CLOCK_STAMP_SIZE)
        return 0;
    if (localtime_r(&secs, &local) == NULL || gmtime_r(&secs, &utc) == NULL)
        return 0;

    offset = (hs_clock_days_from_civil(local.tm_year + 1900, (unsigned)local.tm_mon + 1u,
                                       (unsigned)local.tm_mday) * 86400
              + tm_seconds_of_day(&local))
             - (hs_clock_days_from_civil(utc.tm_year + 1900, (unsigned)utc.tm_mon + 1u,
                                         (unsigned)utc.tm_mday) * 86400
                + tm_seconds_of_day(&utc));
    offset /= 60;
    sign = offset < 0 ? '-' : '+';
    abs_min = (unsigned)(offset < 0 ? -offset : offset);

    n = snprintf(buf, cap, "%04d-%02d-%02dT%02d:%02d:%02d.%06u%c%02u:%02u",
                 local.tm_year + 1900, local.tm_mon + 1, local.tm_mday,
                 local.tm_hour, local.tm_min, local.tm_sec,
                 frac, sign, abs_min / 60u, abs_min % 60u);
    if (n < 0 || (size_t)n >= cap)
        return 0;
    return (size_t)n;
}
