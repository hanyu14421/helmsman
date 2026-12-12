/* When a calendar expression matches next.
 *
 * The search walks days and, inside a matching day, climbs hours, minutes and
 * seconds with "smallest value at least this" queries on the span sets. A
 * spring-forward gap is skipped by comparing what mktime() gave back with what
 * was asked for: a wall clock that does not exist must not produce a wakeup.
 */
#include "helmsman/calendar.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define HS_CAL_DAYS_MAX (366 * 8)
#define HS_CAL_USEC_MINUTE 60000000
#define HS_CAL_USEC_DAY (86400LL * 1000000)

/* --- matching ------------------------------------------------------------ */

static bool comp_match(const struct hs_cal_comp *c, int v)
{
    size_t i;

    if (c->any)
        return true;
    for (i = 0; i < c->n; i++) {
        const struct hs_cal_span *sp = &c->spans[i];

        if (v >= sp->lo && v <= sp->hi && (v - sp->lo) % sp->step == 0)
            return true;
    }
    return false;
}

/* Smallest value >= from that the component matches, or -1. */
static int comp_next(const struct hs_cal_comp *c, int from)
{
    int best = -1;
    size_t i;

    if (from < 0)
        from = 0;
    if (c->any)
        return from;
    for (i = 0; i < c->n; i++) {
        const struct hs_cal_span *sp = &c->spans[i];
        int cand;

        if (from > sp->hi || (sp->from_end && sp->hi < 0))
            continue;
        if (from <= sp->lo)
            cand = sp->lo;
        else
            cand = sp->lo + ((from - sp->lo + sp->step - 1) / sp->step) *
                                sp->step;
        if (cand > sp->hi)
            continue;
        if (best < 0 || cand < best)
            best = cand;
    }
    return best;
}

static int days_in_month(int year, int month)
{
    static const int days[12] = { 31, 28, 31, 30, 31, 30,
                                  31, 31, 30, 31, 30, 31 };

    if (month == 2 && ((year % 4 == 0 && year % 100 != 0) || year % 400 == 0))
        return 29;
    if (month < 1 || month > 12)
        return 31;
    return days[month - 1];
}

static int64_t usec_next(const struct hs_calendar *cal, int64_t from)
{
    int64_t best = -1;
    size_t i;

    if (from < 0)
        from = 0;
    if (cal->second_any) {
        /* `*` in the seconds field names every whole second, not every
         * instant: a `from` halfway through a second is answered with the
         * start of the next one. */
        int64_t v = ((from + 999999) / 1000000) * 1000000;

        return v < HS_CAL_USEC_MINUTE ? v : -1;
    }
    for (i = 0; i < cal->nsecond; i++) {
        const struct hs_cal_usec_span *sp = &cal->second[i];
        int64_t cand;

        if (from > sp->hi)
            continue;
        if (from <= sp->lo)
            cand = sp->lo;
        else
            cand = sp->lo + ((from - sp->lo + sp->step - 1) / sp->step) *
                                sp->step;
        if (cand > sp->hi)
            continue;
        if (cand >= HS_CAL_USEC_MINUTE)
            continue;
        if (best < 0 || cand < best)
            best = cand;
    }
    return best;
}

/* Does the day-of-month set name this day? `mlen` is the month's length. */
static bool day_match(const struct hs_cal_comp *c, int day, int mlen)
{
    size_t i;

    if (c->any)
        return true;
    for (i = 0; i < c->n; i++) {
        const struct hs_cal_span *sp = &c->spans[i];
        int v = sp->from_end ? (mlen - day + 1) : day;

        if (v >= sp->lo && v <= sp->hi && (v - sp->lo) % sp->step == 0)
            return true;
    }
    return false;
}

static bool date_match(const struct hs_calendar *cal, const struct tm *tm)
{
    int y = tm->tm_year + 1900;
    int mo = tm->tm_mon + 1;

    if (!comp_match(&cal->year, y) || !comp_match(&cal->month, mo))
        return false;
    if (!day_match(&cal->day, tm->tm_mday, days_in_month(y, mo)))
        return false;
    if (cal->weekday.n > 0 && !comp_match(&cal->weekday, tm->tm_wday))
        return false;
    return true;
}

/* POSIX counts offsets west of Greenwich positive, so `+05:30` reads back as
 * the string `XXX-5:30`. glibc understands that; it does not understand the
 * ISO form. */
static void zone_to_posix(const char *tz, char *out, size_t cap)
{
    int hh = 0;
    int mm = 0;
    const char *p = tz + 1;

    while (*p >= '0' && *p <= '9')
        hh = hh * 10 + (*p++ - '0');
    if (*p == ':')
        p++;
    while (*p >= '0' && *p <= '9')
        mm = mm * 10 + (*p++ - '0');
    (void)snprintf(out, cap, "XXX%c%d:%02d", tz[0] == '+' ? '-' : '+', hh,
                   mm);
}

static bool set_timezone(const struct hs_calendar *cal, char *saved, size_t cap)
{
    const char *cur;

    if (cal->tz[0] == '\0')
        return false;
    cur = getenv("TZ");
    if (cur)
        (void)snprintf(saved, cap, "%s", cur);
    else
        saved[0] = '\0';
    /* glibc keys its zone cache on the TZ pointer, and setenv often hands back
     * the buffer it was given, so the value changes while the cache does not.
     * Clearing the variable first forces the next tzset to parse afresh. */
    unsetenv("TZ");
    if (strcmp(cal->tz, "UTC") == 0) {
        /* UTC as an offset, not as a zone file: some images ship a replaced
         * /usr/share/zoneinfo/UTC, and a fixed offset cannot be replaced. */
        if (setenv("TZ", "XXX+0", 1) != 0)
            return false;
    } else if (cal->tz[0] == '+' || cal->tz[0] == '-') {
        char posix[32];

        zone_to_posix(cal->tz, posix, sizeof(posix));
        if (setenv("TZ", posix, 1) != 0)
            return false;
    } else if (setenv("TZ", cal->tz, 1) != 0) {
        return false;
    }
    tzset();
    return true;
}

static void restore_timezone(const char *saved, bool changed)
{
    if (!changed)
        return;
    (void)unsetenv("TZ");
    if (saved[0] != '\0')
        (void)setenv("TZ", saved, 1);
    tzset();
}

/* The earliest instant this wall clock names that is strictly after
 * `from_usec`, or 0. Normally there is one; the hour a fall-back repeats has
 * two, and after the first was served the second is still ahead. */
static int to_epochs(struct tm *tm, time_t out[2]);

static int64_t instant_after(struct tm *cand, int64_t u, int64_t from_usec)
{
    time_t secs[2];
    int n = to_epochs(cand, secs);
    int64_t at = 0;
    int k;

    for (k = 0; k < n; k++) {
        int64_t e = (int64_t)secs[k] * 1000000 + (u % 1000000);

        if (e <= from_usec)
            continue;
        if (at == 0 || e < at)
            at = e;
    }
    return at;
}

/* The wall clock `tm` as instants since the epoch, ascending.
 *
 * One wall clock usually names one instant, and mktime() with tm_isdst = -1
 * finds it. The hour a fall-back repeats names two: asking separately for the
 * daylight and the standard reading finds both, and both are real triggers --
 * a calendar that says 01:30 fires at 01:30 daylight and again at 01:30
 * standard. Asking for each reading also rejects the spring-forward gap for
 * the same reason: the reading it produced is not the one requested. */
static int to_epochs(struct tm *tm, time_t out[2])
{
    int n = 0;
    int d;

    for (d = 1; d >= 0; d--) {
        struct tm copy = *tm;
        struct tm back;
        time_t t;

        copy.tm_isdst = d;
        t = mktime(&copy);
        if (t == (time_t)-1)
            continue;
        /* Ask the zone what that instant looks like: mktime() normalizes an
         * impossible wall clock (02:30 in a spring gap) to the nearest one
         * that exists, and a reading the zone does not use is not this
         * wall clock at all. */
        if (localtime_r(&t, &back) == NULL)
            continue;
        if (back.tm_hour != tm->tm_hour || back.tm_min != tm->tm_min ||
            back.tm_sec != tm->tm_sec || back.tm_mday != tm->tm_mday ||
            back.tm_mon != tm->tm_mon || back.tm_year != tm->tm_year)
            continue;
        if (n > 0 && out[0] == t)
            continue;
        out[n++] = t;
    }
    if (n == 2 && out[0] > out[1]) {
        time_t t = out[0];

        out[0] = out[1];
        out[1] = t;
    }
    return n;
}

/* One candidate reading of the day, as the earliest instant it names that is
 * strictly after `from_usec`, or 0. `same_minute` is the minute `from` sits in:
 * its first reading may be behind `from` while the repeated one is ahead, so
 * that minute is asked from its head and from strictly after. */
static int64_t candidate_at(const struct hs_calendar *cal, const struct tm *day,
                            int h, int m, bool same_minute, int64_t uf,
                            int64_t from_usec)
{
    struct tm cand = *day;
    int64_t u;
    int64_t at;

    cand.tm_hour = h;
    cand.tm_min = m;
    u = usec_next(cal, 0);
    if (u < 0)
        return 0;
    cand.tm_sec = (int)(u / 1000000);
    at = instant_after(&cand, u, from_usec);
    if (same_minute) {
        int64_t later = usec_next(cal, uf);

        if (later >= 0) {
            int64_t e;

            cand.tm_sec = (int)(later / 1000000);
            e = instant_after(&cand, later, from_usec);
            if (e != 0 && (at == 0 || e < at))
                at = e;
        }
    }
    return at;
}

/* Does this local day run its readings and its instants in the same order? A
 * day that is exactly 86400 seconds long, from midnight to midnight, has no
 * reading repeated and none skipped: every wall clock on it names one instant
 * and the order is the clock's. That is the normal day, and it is worth
 * knowing because then the first candidate past `from` is the answer, instead
 * of the whole day being walked to find the smallest.
 *
 * The one shape this cannot see is a day with two offset changes that cancel
 * out -- forward one hour in the morning and back one hour at night, leaving
 * the length at 86400 while the middle runs out of order. tzdata has never
 * recorded such a day, and the assumption is written down here rather than
 * left implicit: if one ever appears, this returns a late instant, not a
 * wrong one, and the day is still handled by the scan that owns the order. */
static bool flat_day(struct tm *day_tm, time_t day_start)
{
    struct tm next_tm = *day_tm;
    time_t next;

    next_tm.tm_mday++;
    next_tm.tm_hour = 0;
    next_tm.tm_min = 0;
    next_tm.tm_sec = 0;
    next_tm.tm_isdst = -1;
    next = mktime(&next_tm);
    return next != (time_t)-1 && next - day_start == 86400;
}

int64_t hs_calendar_next(const struct hs_calendar *cal, int64_t from_usec)
{
    char saved_tz[HS_CAL_TZ_MAX];
    bool tz_changed;
    time_t base;
    struct tm tm;
    struct tm day_tm;
    int hf, mf;
    int64_t uf;
    time_t day_start = (time_t)-1;
    int day_count = 0;

    if (!cal || from_usec <= 0)
        return 0;
    tz_changed = set_timezone(cal, saved_tz, sizeof(saved_tz));
    base = (time_t)(from_usec / 1000000);
    if (localtime_r(&base, &tm) == NULL) {
        restore_timezone(saved_tz, tz_changed);
        return 0;
    }
    /* The minute `from` sits in, and the first usec strictly after it.
     * A fall-back repeats local readings, so that same minute is also asked
     * from its head below: the first reading may be behind `from` while the
     * second is ahead. */
    hf = tm.tm_hour;
    mf = tm.tm_min;
    uf = ((int64_t)tm.tm_sec * 1000000 + from_usec % 1000000) + 1;
    if (uf >= HS_CAL_USEC_MINUTE) {
        uf -= HS_CAL_USEC_MINUTE;
        mf++;
        if (mf >= 60) {
            mf = 0;
            hf++;
        }
    }

    /* Walk the whole local day that holds `from`, from its midnight, and keep
     * the smallest instant found. The boundary is the local day itself, not a
     * fixed number of hours: no assumption is made about how far a zone can
     * turn its clock back. Within the day, a later local minute can name an
     * earlier instant (the repeated hour), so the day is walked out and the
     * smallest wins. */
    day_tm = tm;
    day_tm.tm_hour = 0;
    day_tm.tm_min = 0;
    day_tm.tm_sec = 0;
    {
        struct tm norm = day_tm;
        time_t day;

        norm.tm_isdst = -1;
        day = mktime(&norm);
        if (day == (time_t)-1 || localtime_r(&day, &tm) == NULL) {
            restore_timezone(saved_tz, tz_changed);
            return 0;
        }
        day_start = day;
    }

    while (day_count < HS_CAL_DAYS_MAX) {
        if (date_match(cal, &tm)) {
            int h, m;
            int64_t best = 0;
            bool flat = day_start != (time_t)-1 && flat_day(&tm, day_start);

            /* On a day whose clock runs in order, the first reading past
             * `from` is the earliest instant, so the walk stops there. On a
             * day that turns its clock back, a later reading can name an
             * earlier instant, and only the smallest of the whole day will
             * do -- that is the scan with no early exit. */
            for (h = comp_next(&cal->hour, day_count == 0 && flat ? hf : 0);
                 h >= 0 && h < 24; h = comp_next(&cal->hour, h + 1)) {
                int m0 = (day_count == 0 && flat && h == hf) ? mf : 0;

                for (m = comp_next(&cal->minute, m0);
                     m >= 0 && m < 60; m = comp_next(&cal->minute, m + 1)) {
                    bool same = day_count == 0 && h == hf && m == mf;
                    int64_t at = candidate_at(cal, &tm, h, m, same, uf,
                                              from_usec);

                    if (at == 0)
                        continue;
                    if (flat) {
                        restore_timezone(saved_tz, tz_changed);
                        return at;
                    }
                    if (best == 0 || at < best)
                        best = at;
                }
            }
            if (best != 0) {
                restore_timezone(saved_tz, tz_changed);
                return best;
            }
        }
        /* Next day, at midnight local time. Going through mktime keeps
         * month lengths, leap years and DST right. */
        tm.tm_mday++;
        tm.tm_hour = 0;
        tm.tm_min = 0;
        tm.tm_sec = 0;
        {
            struct tm norm = tm;
            time_t next;

            norm.tm_isdst = -1;
            next = mktime(&norm);
            if (next == (time_t)-1)
                break;
            if (localtime_r(&next, &tm) == NULL)
                break;
            day_start = next;
        }
        day_count++;
    }
    restore_timezone(saved_tz, tz_changed);
    return 0;
}

bool hs_calendar_valid(const struct hs_calendar *cal)
{
    int64_t now;
    struct timespec ts;

    if (!cal)
        return false;
    if (clock_gettime(CLOCK_REALTIME, &ts) != 0)
        return true; /* cannot tell; do not reject a unit over it */
    now = (int64_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
    return hs_calendar_next(cal, now) != 0;
}
