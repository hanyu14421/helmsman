/* Calendar expressions: the documented normal forms, and "when next".
 *
 * The first half is a table of examples from systemd.time(7) -- the same text
 * on both sides is the point, because the only way to know a parser is right is
 * to compare it with the thing it claims to be compatible with. The second
 * half fixes TZ=UTC and checks the arithmetic of a wakeup: leap years, ranges,
 * "last day of the month", DST-free because the zone is fixed. */
#include "helmsman/calendar.h"

#include "framework/hs_test.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static void expect_format(const char *text, const char *want)
{
    struct hs_calendar cal;
    char err[HS_CAL_ERR_MAX];
    char got[256];

    err[0] = '\0';
    if (hs_calendar_parse(text, &cal, err, sizeof(err)) != 0) {
        fprintf(stderr, "parse failed for \"%s\": %s\n", text, err);
        HS_REQUIRE(false);
        return;
    }
    hs_calendar_format(&cal, got, sizeof(got));
    if (strcmp(got, want) != 0)
        fprintf(stderr, "  got  \"%s\"\n  want \"%s\"\n", got, want);
    HS_REQUIRE(strcmp(got, want) == 0);
}

static void normal_forms(void)
{
    expect_format("Thu,Fri 2012-*-1,5 11:12:13",
                  "Thu,Fri 2012-*-01,05 11:12:13");
    expect_format("Sat,Thu,Mon..Wed,Sat..Sun", "Mon..Thu,Sat,Sun *-*-* 00:00:00");
    expect_format("Mon,Sun 12-*-* 2,1:23", "Mon,Sun 2012-*-* 01,02:23:00");
    expect_format("Wed *-1", "Wed *-*-01 00:00:00");
    expect_format("Wed..Wed,Wed *-1", "Wed *-*-01 00:00:00");
    expect_format("Wed, 17:48", "Wed *-*-* 17:48:00");
    expect_format("Wed..Sat,Tue 12-10-15 1:2:3", "Tue..Sat 2012-10-15 01:02:03");
    expect_format("*-*-7 0:0:0", "*-*-07 00:00:00");
    expect_format("10-15", "*-10-15 00:00:00");
    expect_format("monday *-12-* 17:00", "Mon *-12-* 17:00:00");
    expect_format("Mon,Fri *-*-3,1,2 *:30:45", "Mon,Fri *-*-01,02,03 *:30:45");
    expect_format("12,14,13,12:20,10,30", "*-*-* 12,13,14:10,20,30:00");
    expect_format("12..14:10,20,30", "*-*-* 12..14:10,20,30:00");
    expect_format("mon,fri *-1/2-1,3 *:30:45", "Mon,Fri *-01/2-01,03 *:30:45");
    expect_format("03-05 08:05:40", "*-03-05 08:05:40");
    expect_format("08:05:40", "*-*-* 08:05:40");
    expect_format("05:40", "*-*-* 05:40:00");
    expect_format("Sat,Sun 12-05 08:05:40", "Sat,Sun *-12-05 08:05:40");
    expect_format("Sat,Sun 08:05:40", "Sat,Sun *-*-* 08:05:40");
    expect_format("2003-03-05 05:40", "2003-03-05 05:40:00");
    expect_format("05:40:23.4200004/3.1700005",
                  "*-*-* 05:40:23.420000/3.170001");
    expect_format("2003-02..04-05", "2003-02..04-05 00:00:00");
    expect_format("2003-03-05 05:40 UTC", "2003-03-05 05:40:00 UTC");
    expect_format("2003-03-05", "2003-03-05 00:00:00");
    expect_format("03-05", "*-03-05 00:00:00");
    expect_format("hourly", "*-*-* *:00:00");
    expect_format("daily", "*-*-* 00:00:00");
    expect_format("daily UTC", "*-*-* 00:00:00 UTC");
    expect_format("monthly", "*-*-01 00:00:00");
    expect_format("weekly", "Mon *-*-* 00:00:00");
    expect_format("weekly Pacific/Auckland", "Mon *-*-* 00:00:00 Pacific/Auckland");
    expect_format("yearly", "*-01-01 00:00:00");
    expect_format("annually", "*-01-01 00:00:00");
    expect_format("quarterly", "*-01,04,07,10-01 00:00:00");
    expect_format("semiannually", "*-01,07-01 00:00:00");
    expect_format("*:2/3", "*-*-* *:02/3:00");
    /* Not in the manual page: the parser has to reject what cannot mean
     * anything, and to keep the forms it accepts in the same shape. */
    expect_format("minutely", "*-*-* *:*:00");
    expect_format("*-02~03", "*-02~03 00:00:00");
}

static void rejects(void)
{
    static const char *const bad[] = {
        "",
        "   ",
        "nonsense",
        "25:00",
        "12:61",
        "13-13",
        "2020-02-30 00:00",     /* parses, but matches nothing -- see below */
        "Mon..Funday",
        "1..0",
        "5/0",
        "*-*-* 00:00:00 extra-field"
    };
    size_t i;

    for (i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        struct hs_calendar cal;
        char err[HS_CAL_ERR_MAX];

        err[0] = '\0';
        if (hs_calendar_parse(bad[i], &cal, err, sizeof(err)) != 0)
            continue;
        /* `2020-02-30` is syntactically fine; it simply never matches. */
        if (i == 6) {
            HS_REQUIRE(!hs_calendar_valid(&cal));
            continue;
        }
        fprintf(stderr, "accepted \"%s\"\n", bad[i]);
        HS_REQUIRE(false);
    }
}

static int64_t stamp(int year, int mon, int day, int hour, int min, int sec)
{
    struct tm tm;
    time_t t;

    memset(&tm, 0, sizeof(tm));
    tm.tm_year = year - 1900;
    tm.tm_mon = mon - 1;
    tm.tm_mday = day;
    tm.tm_hour = hour;
    tm.tm_min = min;
    tm.tm_sec = sec;
    tm.tm_isdst = 0; /* TZ is UTC in this test */
    t = mktime(&tm);
    if (t == (time_t)-1) {
        fprintf(stderr, "stamp: mktime failed\n");
        abort();
    }
    return (int64_t)t * 1000000;
}

static void expect_next(const char *text, int64_t from, int64_t want)
{
    struct hs_calendar cal;
    char err[HS_CAL_ERR_MAX];
    int64_t got;

    err[0] = '\0';
    if (hs_calendar_parse(text, &cal, err, sizeof(err)) != 0) {
        fprintf(stderr, "parse failed for \"%s\": %s\n", text, err);
        HS_REQUIRE(false);
        return;
    }
    got = hs_calendar_next(&cal, from);
    if (got != want) {
        char g[32] = "0", w[32] = "0";
        time_t gt = (time_t)(got / 1000000), wt = (time_t)(want / 1000000);
        struct tm t;

        if (got && localtime_r(&gt, &t))
            (void)strftime(g, sizeof(g), "%F %T", &t);
        if (want && localtime_r(&wt, &t))
            (void)strftime(w, sizeof(w), "%F %T", &t);
        fprintf(stderr, "%s: got %s (%lld) want %s (%lld)\n", text, g,
                (long long)gt, w, (long long)wt);
    }
    HS_REQUIRE(got == want);
}

static void next_moments(void)
{
    /* Strictly after: a match on `from` itself is not "next". */
    expect_next("daily", stamp(2026, 3, 1, 12, 0, 0),
                stamp(2026, 3, 2, 0, 0, 0));
    expect_next("daily", stamp(2026, 3, 1, 0, 0, 0),
                stamp(2026, 3, 2, 0, 0, 0));
    expect_next("hourly", stamp(2026, 3, 1, 12, 34, 56),
                stamp(2026, 3, 1, 13, 0, 0));
    /* Strictly after means one microsecond after, not one second: every
     * second matches this expression. */
    /* Whole seconds: a match on `from` is not "next", so the next one is the
     * second after, not a microsecond after. */
    expect_next("*-*-* *:*:*", stamp(2026, 3, 1, 12, 34, 56),
                stamp(2026, 3, 1, 12, 34, 57));
    /* Friday after 09:00: the answer is Monday, not Saturday. */
    expect_next("Mon..Fri 09:00", stamp(2026, 3, 6, 10, 0, 0),
                stamp(2026, 3, 9, 9, 0, 0));
    /* The last day of February in a non-leap and a leap year. */
    expect_next("*-02~01", stamp(2026, 2, 15, 0, 0, 0),
                stamp(2026, 2, 28, 0, 0, 0));
    expect_next("*-02~01", stamp(2024, 2, 15, 0, 0, 0),
                stamp(2024, 2, 29, 0, 0, 0));
    /* The second last day: `~2`. */
    expect_next("*-02~02", stamp(2024, 2, 15, 0, 0, 0),
                stamp(2024, 2, 28, 0, 0, 0));
    /* A day that exists in some months only: 31st of every month. */
    expect_next("*-*-31", stamp(2026, 4, 1, 0, 0, 0),
                stamp(2026, 5, 31, 0, 0, 0));
    /* Leap day: next one after 2026 is 2028. */
    expect_next("*-02-29", stamp(2026, 3, 1, 0, 0, 0),
                stamp(2028, 2, 29, 0, 0, 0));
    /* A year that never comes back within the horizon. */
    expect_next("2003-03-05", stamp(2026, 3, 1, 0, 0, 0), 0);
    /* An hour that has already passed today lands tomorrow. */
    expect_next("10:00", stamp(2026, 3, 1, 12, 0, 0),
                stamp(2026, 3, 2, 10, 0, 0));
    expect_next("*-*-* 00:00:00", stamp(2026, 3, 1, 12, 0, 0),
                stamp(2026, 3, 2, 0, 0, 0));
    /* A weekday with no date: the next Monday. */
    expect_next("Mon 00:00:00", stamp(2026, 3, 4, 0, 0, 0),
                stamp(2026, 3, 9, 0, 0, 0));
    /* Zone forms that do not read /usr/share/zoneinfo: a numeric offset is
     * parsed by glibc from the string itself, so the test measures our code
     * and not the image's zone files. */
    expect_next("*-*-* 12:00:00 GMT", stamp(2026, 3, 1, 0, 0, 0),
                stamp(2026, 3, 1, 12, 0, 0));
    expect_next("*-*-* 12:00:00 +00:00", stamp(2026, 3, 1, 0, 0, 0),
                stamp(2026, 3, 1, 12, 0, 0));
    expect_next("*-*-* 12:00:00 +05:30", stamp(2026, 3, 1, 0, 0, 0),
                stamp(2026, 3, 1, 6, 30, 0));
    expect_next("*-*-* 12:00:00 -03", stamp(2026, 3, 1, 0, 0, 0),
                stamp(2026, 3, 1, 15, 0, 0));
    /* A non-positive start is not a time. */
    expect_next("daily", 0, 0);
    /* Sub-second: the first match after .500000 is .600000. */
    expect_next("*-*-* 00:00:00.5/0.1", stamp(2026, 3, 1, 0, 0, 0) + 500001,
                stamp(2026, 3, 1, 0, 0, 0) + 600000);
}


/* Every way a calendar expression can be wrong, one per line. Exercises the
 * error paths that a happy-path test never reaches. */
static void bad_inputs(void)
{
    static const char *const bad[] = {
        "*,",            /* empty list item */
        ",5",
        "5,,6",
        "1..",           /* range without an upper bound */
        "..5",
        "1...2",
        "abc",
        "*-*-*-*",       /* four date fields */
        "*-13-01",       /* month 13 */
        "*-*-32",        /* day 32 */
        "*-*-0",
        "1..0",          /* low above high */
        "99:00",         /* hour 99 */
        "00:99",
        "00:00:99",      /* second 99 */
        "00:00:00.",     /* fraction without digits */
        "00:00:00.12345678",
        "00:00:00/0",    /* zero step */
        "00:00:00.x",
        "00:00:00.5/x",
        "*-*-* 00:00:00 Mon",     /* weekday after the time */
        "Mon..Funday",
        "Mon..",
        "..Mon",
        "Xyz..Mon",
        "*-02~",         /* tilde without a day */
        "*-02~03..",     /* from_end range without an end */
        "*-02~03~04",
        "2012-13-01 00:00:00",
        "2012-01-32 00:00:00",
        "1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,"
        "26,27,28,29,30,31,32,33",   /* more spans than the array holds */
        "00:00:00,01,02,03,04,05,06,07,08,09,10,11,12,13,14,15,16,17,18,19,"
        "20,21,22,23,24,25,26,27,28,29,30,31,32,33",
        "*-*-* 00:00:00 -5",        /* a sign without digits */
        "*-*-* 00:00:00 cet"        /* short zone in lower case */
    };
    size_t i;

    for (i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        struct hs_calendar cal;
        char err[HS_CAL_ERR_MAX];
        int rc;

        err[0] = '\0';
        rc = hs_calendar_parse(bad[i], &cal, err, sizeof(err));
        if (rc == 0) {
            fprintf(stderr, "accepted bad input \"%s\"\n", bad[i]);
            HS_CHECK(rc != 0);
        } else {
            HS_CHECK(err[0] != '\0');
        }
    }
}

/* Shapes systemd prints back verbatim, including the ones with fractions and
 * last-of-month days. */
static void more_forms(void)
{
    static const struct {
        const char *in;
        const char *want;
    } cases[] = {
        {"*-02~01..05 00:00:00", "*-02~01..05 00:00:00"},
        {"*-02~03/2 00:00:00", "*-02~03/2 00:00:00"},
        {"*-*-* 00:00:00.5", "*-*-* 00:00:00.500000"},
        {"*-*-* 00:00:00.5/0.1", "*-*-* 00:00:00.500000/0.100000"},
        {"*-*-* 05:40:23.4200004/3.1700005",
         "*-*-* 05:40:23.420000/3.170001"},
        {"*-*-* 00:00:00 UTC", "*-*-* 00:00:00 UTC"},
        {"*-*-* 00:00:00 +05:30", "*-*-* 00:00:00 +05:30"},
        {"*-*-* 00:00:00 Asia/Shanghai", "*-*-* 00:00:00 Asia/Shanghai"},
        {"*:0/15:0", "*-*-* *:00/15:00"},
        {"Mon *-*-* 00:00:00", "Mon *-*-* 00:00:00"},
        {"Sat..Sun *-*-* 00:00:00", "Sat,Sun *-*-* 00:00:00"},
        {"Mon,Tue,Wed,Thu,Fri,Sat,Sun *-*-* 00:00:00",
         "Mon..Sun *-*-* 00:00:00"}
    };
    size_t i;

    for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        struct hs_calendar cal;
        char err[HS_CAL_ERR_MAX];
        char got[128];

        err[0] = '\0';
        if (hs_calendar_parse(cases[i].in, &cal, err, sizeof(err)) != 0) {
            fprintf(stderr, "parse failed for \"%s\": %s\n", cases[i].in,
                    err);
            HS_REQUIRE(false);
        }
        hs_calendar_format(&cal, got, sizeof(got));
        if (strcmp(got, cases[i].want) != 0)
            fprintf(stderr, "got  \"%s\"\n  want \"%s\"\n", got,
                    cases[i].want);
        HS_REQUIRE(strcmp(got, cases[i].want) == 0);
    }
}


/* Walk a handful of expressions from a fixed instant. The point is that the
 * search terminates with a plausible answer, which exercises month lengths,
 * year wrap and the day loop without hard-coding every calendar fact. */
static void walks(void)
{
    static const char *const exprs[] = {
        "*-*-31 00:00:00",           /* months without a 31st are skipped */
        "*-02-29 00:00:00",          /* leap day */
        "*-01,07-01 00:00:00",
        "*-12-31 23:59:59",
        "*-*-* 23:59:59",
        "Mon..Fri 09:00:00",
        "Thu,Fri *-*-1,5 11:12:13",
        "*-05~07/1 00:00:00",
        "00:00:00,01,02",
        "*-*-* *:00/15:00",
        "*-*-* 00:00:00.999999"
    };
    size_t i;

    for (i = 0; i < sizeof(exprs) / sizeof(exprs[0]); i++) {
        struct hs_calendar cal;
        char err[HS_CAL_ERR_MAX];
        int64_t got;

        err[0] = '\0';
        if (hs_calendar_parse(exprs[i], &cal, err, sizeof(err)) != 0) {
            fprintf(stderr, "walks: \"%s\": %s\n", exprs[i], err);
            HS_REQUIRE(false);
        }
        got = hs_calendar_next(&cal, stamp(2026, 3, 1, 12, 0, 0));
        /* Asserted on every pass, not only on failure: a case that checks
         * nothing proves nothing, and the framework says so. */
        HS_CHECK_MSG(got > stamp(2026, 3, 1, 12, 0, 0), "no future match for %s",
                     exprs[i]);
    }
}


/* The API is reachable with nothing to work on; none of it may crash. */
/* The fall-back must not skip a trigger that the repeated hour still holds
 * ahead. Asked from inside the first reading of 01:00 (00:45 UTC, local
 * 01:45 BST), the next wakeup is the second reading -- 01:00 UTC -- not
 * tomorrow. And a minutely expression asked mid-minute must answer the next
 * minute on the clock, not a point an hour away that merely sorts earlier in
 * local time. */
static void dst_no_skip(void)
{
    struct hs_calendar cal;
    char err[HS_CAL_ERR_MAX];
    struct tm t;
    time_t base;
    int64_t at;

    (void)setenv("TZ", "GMT", 1);
    tzset();
    memset(&t, 0, sizeof(t));
    t.tm_year = 126;
    t.tm_mon = 9;
    t.tm_mday = 25;
    t.tm_isdst = 0;
    base = mktime(&t);
    HS_REQUIRE(base != (time_t)-1);

    (void)setenv("TZ", "GMT0BST,M3.5.0/1,M10.5.0/2", 1);
    tzset();

    err[0] = '\0';
    if (hs_calendar_parse("*-*-* 01:00:00", &cal, err, sizeof(err)) != 0) {
        fprintf(stderr, "dst_no_skip: parse: %s\n", err);
        HS_REQUIRE(false);
        return;
    }
    at = hs_calendar_next(&cal, (int64_t)(base + 45 * 60) * 1000000);
    HS_EQ_I64(at / 1000000, (int64_t)(base + 60 * 60));

    err[0] = '\0';
    if (hs_calendar_parse("*-*-* *:*:00", &cal, err, sizeof(err)) != 0) {
        fprintf(stderr, "dst_no_skip: parse 2: %s\n", err);
        HS_REQUIRE(false);
        return;
    }
    at = hs_calendar_next(&cal, (int64_t)(base + 30 * 60) * 1000000 + 500000);
    HS_EQ_I64(at / 1000000, (int64_t)(base + 31 * 60));

    /* The mid-minute search is a property of today only. Tomorrow the same
     * wall clock minute is asked from its head, so the :00 second that is
     * behind `from` on the clock is still a trigger a day later. */
    err[0] = '\0';
    if (hs_calendar_parse("*-*-* 00:30:00", &cal, err, sizeof(err)) != 0) {
        fprintf(stderr, "dst_no_skip: parse 3: %s\n", err);
        HS_REQUIRE(false);
        return;
    }
    at = hs_calendar_next(&cal, (int64_t)(base + 30 * 60) * 1000000 + 500000);
    HS_EQ_I64(at / 1000000, (int64_t)(base + 24 * 3600 + 30 * 60));

    /* A wildcard second names whole seconds: a `from` half a second in is
     * answered with the start of the next second. */
    err[0] = '\0';
    if (hs_calendar_parse("*-*-* *:*:*", &cal, err, sizeof(err)) != 0) {
        fprintf(stderr, "dst_no_skip: parse 4: %s\n", err);
        HS_REQUIRE(false);
        return;
    }
    at = hs_calendar_next(&cal, (int64_t)(base + 30 * 60) * 1000000 + 500000);
    HS_EQ_I64(at, (int64_t)(base + 30 * 60 + 1) * 1000000);
}

static void empty_api(void)
{
    struct hs_calendar cal;
    char err[HS_CAL_ERR_MAX];
    char buf[32];

    err[0] = '\0';
    HS_CHECK(hs_calendar_parse(NULL, &cal, err, sizeof(err)) != 0);
    HS_CHECK(!hs_calendar_valid(NULL));
    HS_CHECK(hs_calendar_next(NULL, 1) == 0);
    hs_calendar_format(NULL, buf, sizeof(buf));
    HS_CHECK(hs_calendar_parse("daily", &cal, err, sizeof(err)) == 0);
    hs_calendar_format(&cal, NULL, sizeof(buf));
    hs_calendar_format(&cal, buf, 0);
    /* A buffer too small for the text stops at the limit instead of writing
     * past it. */
    hs_calendar_format(&cal, buf, 6);
    HS_CHECK(strlen(buf) < 6);
    /* The last weekday name. */
    {
        struct hs_calendar w;
        char full[64];

        HS_CHECK(hs_calendar_parse("Sun 00:00", &w, err, sizeof(err)) == 0);
        hs_calendar_format(&w, full, sizeof(full));
        HS_CHECK(strcmp(full, "Sun *-*-* 00:00:00") == 0);
    }
}


/* More shapes that must parse and print back without changing meaning. */
static void more_shapes(void)
{
    static const char *const ok[] = {
        "Monday 00:00",
        "Fri..Mon 00:00",
        "Sat..Sun 00:00",
        "*-1..3-1 00:00",
        "*-*-* 0/6:00",
        "*-*-* 00:00:0/5",
        "*-*-* *:0/10:00",
        "*-*-* 00:00:00..59"
    };
    static const char *const no[] = {
        "Mon..Xyz 00:00",
        "Xyz..Mon 00:00",
        "Xyz 00:00"
    };
    size_t i;

    for (i = 0; i < sizeof(ok) / sizeof(ok[0]); i++) {
        struct hs_calendar cal;
        char err[HS_CAL_ERR_MAX];
        char buf[128];

        err[0] = '\0';
        if (hs_calendar_parse(ok[i], &cal, err, sizeof(err)) != 0) {
            fprintf(stderr, "more_shapes: \"%s\": %s\n", ok[i], err);
            HS_CHECK(false);
            continue;
        }
        hs_calendar_format(&cal, buf, sizeof(buf));
        HS_CHECK(buf[0] != '\0');
    }
    for (i = 0; i < sizeof(no) / sizeof(no[0]); i++) {
        struct hs_calendar cal;
        char err[HS_CAL_ERR_MAX];

        err[0] = '\0';
        if (hs_calendar_parse(no[i], &cal, err, sizeof(err)) == 0) {
            fprintf(stderr, "more_shapes: accepted \"%s\"\n", no[i]);
            HS_CHECK(false);
        }
    }
}


/* The hour a fall-back repeats names two instants, and a calendar that says
 * 01:30 must fire at both -- otherwise a job scheduled inside that hour runs
 * once a year and silently skips. The zone is the British one, whose 2026
 * fall-back is 25 October: 02:00 BST becomes 01:00 GMT, so local 01:30 is
 * 00:30 and again 01:30 UTC. The spring gap the same rule creates (29 March,
 * 02:30 does not exist) must not produce a wakeup at all. */
/* A day that is exactly 24 hours long, from midnight to midnight, runs its
 * readings in the order the clock shows them. `hs_calendar_next` uses that to
 * stop at the first reading past `from` instead of walking the whole day; the
 * assertions here are the walking order itself -- the minute the search starts
 * from, the hour it may skip ahead to, and the day boundary. */
static void flat_day(void)
{
    struct hs_calendar cal;
    char err[HS_CAL_ERR_MAX];
    int64_t at;

    /* Every minute at second zero. */
    err[0] = '\0';
    HS_REQUIRE(hs_calendar_parse("*:*:00", &cal, err, sizeof(err)) == 0);
    at = hs_calendar_next(&cal, stamp(2026, 6, 15, 10, 50, 30));
    HS_EQ_I64(at, stamp(2026, 6, 15, 10, 51, 0));
    /* The last half minute of an hour: the next reading is the first minute
     * of the next hour, not the same minute number an hour later. */
    at = hs_calendar_next(&cal, stamp(2026, 6, 15, 10, 59, 30));
    HS_EQ_I64(at, stamp(2026, 6, 15, 11, 0, 0));

    /* Every second: a `from` inside a second waits for the second to turn. */
    err[0] = '\0';
    HS_REQUIRE(hs_calendar_parse("*:*:*", &cal, err, sizeof(err)) == 0);
    at = hs_calendar_next(&cal, stamp(2026, 6, 15, 10, 50, 30));
    HS_EQ_I64(at, stamp(2026, 6, 15, 10, 50, 31));
    /* Ten milliseconds before the minute turns. */
    at = hs_calendar_next(&cal, stamp(2026, 6, 15, 10, 50, 59) + 500000);
    HS_EQ_I64(at, stamp(2026, 6, 15, 10, 51, 0));

    err[0] = '\0';
    HS_REQUIRE(hs_calendar_parse("hourly", &cal, err, sizeof(err)) == 0);
    at = hs_calendar_next(&cal, stamp(2026, 6, 15, 10, 50, 30));
    HS_EQ_I64(at, stamp(2026, 6, 15, 11, 0, 0));

    /* Past midnight: the day loop advances, and the next day is flat too. */
    err[0] = '\0';
    HS_REQUIRE(hs_calendar_parse("*-*-* 00:00:00", &cal, err, sizeof(err)) == 0);
    at = hs_calendar_next(&cal, stamp(2026, 6, 15, 23, 30, 0));
    HS_EQ_I64(at, stamp(2026, 6, 16, 0, 0, 0));

    /* A month boundary, where the day is still 86400 seconds. */
    at = hs_calendar_next(&cal, stamp(2026, 1, 31, 23, 30, 0));
    HS_EQ_I64(at, stamp(2026, 2, 1, 0, 0, 0));

    /* A weekend, three days of flat days walked in order. */
    err[0] = '\0';
    HS_REQUIRE(hs_calendar_parse("Mon..Fri 09:00:00", &cal, err, sizeof(err)) == 0);
    at = hs_calendar_next(&cal, stamp(2026, 12, 11, 10, 0, 0)); /* Friday */
    HS_EQ_I64(at, stamp(2026, 12, 14, 9, 0, 0));               /* Monday */
}

static void dst_rollback(void)
{
    struct hs_calendar cal;
    char err[HS_CAL_ERR_MAX];
    struct tm t;
    time_t base;
    time_t first;
    time_t second;
    int64_t at;

    err[0] = '\0';
    if (hs_calendar_parse("*-*-* 01:30:00", &cal, err, sizeof(err)) != 0) {
        fprintf(stderr, "dst_rollback: parse: %s\n", err);
        HS_REQUIRE(false);
        return;
    }

    /* The test's own epochs are computed in a fixed zone first, then the
     * zone under test is installed. */
    (void)setenv("TZ", "GMT", 1);
    tzset();
    memset(&t, 0, sizeof(t));
    t.tm_year = 126;
    t.tm_mon = 9;
    t.tm_mday = 25;
    t.tm_isdst = 0;
    base = mktime(&t);
    HS_REQUIRE(base != (time_t)-1);
    first = base + 30 * 60;         /* 00:30 UTC, 01:30 BST */
    second = base + 90 * 60;        /* 01:30 UTC, 01:30 GMT */

    (void)setenv("TZ", "GMT0BST,M3.5.0/1,M10.5.0/2", 1);
    tzset();

    at = hs_calendar_next(&cal, (int64_t)base * 1000000);
    HS_EQ_I64(at / 1000000, (int64_t)first);
    /* Served once, the hour repeats: the same wall clock is still ahead. */
    at = hs_calendar_next(&cal, at);
    HS_EQ_I64(at / 1000000, (int64_t)second);
    /* Served twice, the next match is tomorrow -- which is past the fall-back,
     * so 01:30 local is 01:30 UTC again. */
    at = hs_calendar_next(&cal, at);
    HS_EQ_I64(at / 1000000, (int64_t)second + 24 * 3600);

    /* A reading from the first pass is served again in the second: asked
     * from 01:30 summer time, 01:00 still lies ahead as 01:00 standard. The
     * day is 25 hours long, so the search must not assume the clock runs in
     * order and start at the current hour. */
    err[0] = '\0';
    HS_REQUIRE(hs_calendar_parse("*-*-* 01:00:00", &cal, err, sizeof(err)) == 0);
    at = hs_calendar_next(&cal, (int64_t)(base + 30 * 60) * 1000000);
    HS_EQ_I64(at / 1000000, (int64_t)base + 60 * 60);

    /* 01:30 on 29 March happens nowhere: the clock jumps 01:00 -> 02:00. */
    err[0] = '\0';
    HS_REQUIRE(hs_calendar_parse("*-*-* 01:30:00", &cal, err, sizeof(err)) == 0);
    (void)setenv("TZ", "GMT", 1);
    tzset();
    memset(&t, 0, sizeof(t));
    t.tm_year = 126;
    t.tm_mon = 2;
    t.tm_mday = 29;
    t.tm_isdst = 0;
    base = mktime(&t);
    HS_REQUIRE(base != (time_t)-1);
    (void)setenv("TZ", "GMT0BST,M3.5.0/1,M10.5.0/2", 1);
    tzset();
    at = hs_calendar_next(&cal, (int64_t)base * 1000000);
    /* Tomorrow's 01:30 exists, on summer time, so it is 00:30 UTC. */
    HS_EQ_I64(at / 1000000, (int64_t)base + 24 * 3600 + 1800);

    (void)setenv("TZ", "GMT", 1);
    tzset();
}

int main(int argc, char **argv)
{
    const struct hs_test_case cases[] = {
        { "normal-forms", normal_forms },
        { "rejects", rejects },
        { "next-moments", next_moments },
        { "bad-inputs", bad_inputs },
        { "more-forms", more_forms },
        { "walks", walks },
        { "flat-day", flat_day },
        { "dst-rollback", dst_rollback },
        { "dst-no-skip", dst_no_skip },
        { "empty-api", empty_api },
        { "more-shapes", more_shapes },
    };

    /* Every arithmetic expectation below is in UTC, so the test does not
     * depend on the machine's zone or on DST. */
    /* GMT rather than UTC: some images replace the UTC zone file. Clearing
     * first forces glibc to re-read TZ instead of trusting its pointer. */
    (void)unsetenv("TZ");
    if (setenv("TZ", "GMT", 1) != 0)
        return 1;
    tzset();

    return hs_test_run(cases, HS_ARRAY_LEN(cases), argc, argv);
}
