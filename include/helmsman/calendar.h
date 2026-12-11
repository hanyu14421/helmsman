/*
 * Calendar events: the `OnCalendar=` grammar.
 *
 * One expression names a set of points in time:
 *
 *     [Mon..Fri] [YYYY-MM-DD] [HH:MM:SS[.usec[/step]]] [UTC|Zone]
 *
 * Every field may be omitted, and every component may be `*`, a comma list, a
 * range `a..b`, a repetition `a/step` or `a..b/step`. A day may be written
 * `~N` for "the Nth last day of the month". The weekday is an additional
 * filter, not an alternative: `Thu 2012-*-1,5` is the first or fifth day only
 * when it is also a Thursday.
 *
 * Parsing and matching are separate: hs_calendar_parse() fills the structure,
 * hs_calendar_next() answers "the first match after this moment". The
 * structure is two bits per value at most, so a timer can hold several and
 * compare without allocating at each wakeup.
 */
#ifndef HELMSMAN_CALENDAR_H
#define HELMSMAN_CALENDAR_H

#include "helmsman/compat.h"

#include <stdint.h>

#define HS_CAL_SPANS_MAX 32
#define HS_CAL_TZ_MAX 64
#define HS_CAL_ERR_MAX 160

/* Inclusive, with a step; the same shape for dates and for times. */
struct hs_cal_span {
    int32_t lo;
    int32_t hi;
    int32_t step;
    /* Day only: lo/hi/step count back from the end of the month, so `~1` is
     * the last day and `~7/1` is the last seven. */
    bool from_end;
};

struct hs_cal_comp {
    struct hs_cal_span spans[HS_CAL_SPANS_MAX];
    size_t n;
    /* The field was `*`: any value matches and nothing is enumerated. */
    bool any;
};

/* Seconds carry fractions, and a fraction can have its own step, so this one
 * component is kept in microseconds since the start of the minute. */
struct hs_cal_usec_span {
    int64_t lo;
    int64_t hi;
    int64_t step;
};

struct hs_calendar {
    struct hs_cal_comp weekday; /* tm_wday numbering: 0 = Sunday */
    struct hs_cal_comp year;
    struct hs_cal_comp month;
    struct hs_cal_comp day;
    struct hs_cal_comp hour;
    struct hs_cal_comp minute;
    struct hs_cal_usec_span second[HS_CAL_SPANS_MAX];
    size_t nsecond;
    bool second_any;
    /* "" means the local timezone; "UTC" and IANA names switch to themselves. */
    char tz[HS_CAL_TZ_MAX];
};

/*
 * Parse one OnCalendar= value. Returns 0, or -EINVAL with a message in `err`.
 * An empty expression is an error: a timer that fires at no time is a typo,
 * not a disabled timer.
 */
int hs_calendar_parse(const char *text, struct hs_calendar *out, char *err,
                      size_t cap);

/*
 * The first matching moment strictly after `from_usec` (microseconds since the
 * epoch, wall clock). Returns 0 when nothing matches within the search
 * horizon -- an expression like `2030-02-30` matches nothing, and saying so is
 * better than looping.
 */
int64_t hs_calendar_next(const struct hs_calendar *cal, int64_t from_usec);

/*
 * The normalized form systemd prints (`Mon..Fri *-*-* 00:00:00`), for status
 * output and for tests that compare against documented examples.
 */
void hs_calendar_format(const struct hs_calendar *cal, char *buf, size_t cap);

/* True when the expression names at least one moment (used by the loader so a
 * typo is an error at load time, not at 3 a.m.). */
bool hs_calendar_valid(const struct hs_calendar *cal);

/* True when `text` parses. The load-time gate: a calendar that does not
 * parse is a typo, and a unit file with a typo is rejected, not ignored. */
bool hs_calendar_ok(const char *text);

/* Internal to the calendar implementation: weekday parsing lives in its own
 * file so no source crosses the line limit. */
bool hs_cal_looks_like_weekday(const char *s);
int hs_cal_parse_weekday(const char *text, struct hs_cal_comp *out, char *err,
                         size_t cap);

#endif /* HELMSMAN_CALENDAR_H */
