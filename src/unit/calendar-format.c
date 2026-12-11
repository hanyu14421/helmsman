/* Printing a calendar expression: the normalized form systemd shows, and the
 * only way a test can compare a parsed expression with the documented
 * examples without reaching into the structure. */
#include "helmsman/calendar.h"

#include <stdio.h>
#include <strings.h>
#include <stdlib.h>
#include <string.h>

#define HS_CAL_USEC_MINUTE 60000000

/* --- printing ------------------------------------------------------------ */

struct value_set {
    int v[256];
    int n;
    bool overflow;
};

static void collect_values(const struct hs_cal_comp *c, struct value_set *set)
{
    size_t i;

    set->n = 0;
    set->overflow = false;
    for (i = 0; i < c->n; i++) {
        const struct hs_cal_span *sp = &c->spans[i];
        int v;

        for (v = sp->lo; v <= sp->hi; v += sp->step) {
            if (set->n >= (int)(sizeof(set->v) / sizeof(set->v[0]))) {
                set->overflow = true;
                return;
            }
            set->v[set->n++] = v;
        }
    }
}

static int cmp_int(const void *a, const void *b)
{
    int x = *(const int *)a;
    int y = *(const int *)b;

    return (x > y) - (x < y);
}

/* Sorted, deduplicated, consecutive runs merged: `3,1,2` prints as `01..03`,
 * which is what systemd's own normalisation does. */
static void sort_values(struct value_set *set)
{
    int i;
    int w = 0;

    if (set->n <= 0)
        return;
    qsort(set->v, (size_t)set->n, sizeof(set->v[0]), cmp_int);
    for (i = 1; i < set->n; i++) {
        if (set->v[i] != set->v[w])
            set->v[++w] = set->v[i];
    }
    set->n = w + 1;
}

static int cmp_span(const void *a, const void *b)
{
    const struct hs_cal_span *x = a;
    const struct hs_cal_span *y = b;

    return (x->lo > y->lo) - (x->lo < y->lo);
}

/* One field, one span at a time. The structure is what was written: `12..14`
 * stays a range, `12,13,14` stays a list, and `1/2` keeps its repetition --
 * which is exactly how systemd prints them back. */
static void fmt_comp(const struct hs_cal_comp *c, int width, int max,
                     char *out, size_t cap)
{
    struct hs_cal_comp copy;
    size_t used = 0;
    size_t i;

    out[0] = '\0';
    if (c->any || c->n == 0) {
        (void)snprintf(out, cap, "*");
        return;
    }
    if (c->n > 1) {
        struct value_set set;

        /* A list is printed as a sorted, deduplicated list of values: `3,1,2`
         * reads back as `01,02,03`, and a value named twice appears once. */
        collect_values(c, &set);
        sort_values(&set);
        if (!set.overflow) {
            for (i = 0; i < (size_t)set.n; i++) {
                int n;

                n = snprintf(out + used, cap - used, "%s%0*d",
                             used ? "," : "", width, set.v[i]);
                if (n < 0 || (size_t)n >= cap - used)
                    return;
                used += (size_t)n;
            }
            return;
        }
    }
    copy = *c;
    qsort(copy.spans, copy.n, sizeof(copy.spans[0]), cmp_span);
    for (i = 0; i < copy.n; i++) {
        const struct hs_cal_span *sp = &copy.spans[i];
        int n;

        if (sp->from_end) {
            if (sp->lo == sp->hi)
                n = snprintf(out + used, cap - used, "%s~%0*d",
                             used ? "," : "", width, sp->lo);
            else if (sp->step > 1 && sp->hi >= max)
                n = snprintf(out + used, cap - used, "%s~%0*d/%d",
                             used ? "," : "", width, sp->lo, sp->step);
            else if (sp->step != 1)
                n = snprintf(out + used, cap - used, "%s~%0*d..%0*d/%d",
                             used ? "," : "", width, sp->lo, width, sp->hi,
                             sp->step);
            else
                n = snprintf(out + used, cap - used, "%s~%0*d..%0*d",
                             used ? "," : "", width, sp->lo, width, sp->hi);
        } else if (sp->step > 1) {
            if (sp->hi >= max)
                n = snprintf(out + used, cap - used, "%s%0*d/%d",
                             used ? "," : "", width, sp->lo, sp->step);
            else
                n = snprintf(out + used, cap - used, "%s%0*d..%0*d/%d",
                             used ? "," : "", width, sp->lo, width, sp->hi,
                             sp->step);
        } else if (sp->lo == sp->hi) {
            n = snprintf(out + used, cap - used, "%s%0*d", used ? "," : "",
                         width, sp->lo);
        } else {
            n = snprintf(out + used, cap - used, "%s%0*d..%0*d",
                         used ? "," : "", width, sp->lo, width, sp->hi);
        }
        if (n < 0 || (size_t)n >= cap - used)
            return;
        used += (size_t)n;
    }
}

static void fmt_second(const struct hs_calendar *cal, char *out, size_t cap)
{
    size_t used = 0;
    size_t i;

    if (cal->second_any) {
        (void)snprintf(out, cap, "*");
        return;
    }
    out[0] = '\0';
    for (i = 0; i < cal->nsecond; i++) {
        const struct hs_cal_usec_span *sp = &cal->second[i];
        int n;

        /* One span with a step keeps the repetition form: `05:40:23.42/3.17`
         * has to read back as itself, not as the values it stands for. */
        if (cal->nsecond == 1 && sp->step != 1000000) {
            int lo_sec = (int)(sp->lo / 1000000);
            int lo_f = (int)(sp->lo % 1000000);
            int st_sec = (int)(sp->step / 1000000);
            int st_f = (int)(sp->step % 1000000);

            if (lo_f || st_f)
                n = snprintf(out + used, cap - used, "%02d.%06d/%d.%06d",
                             lo_sec, lo_f, st_sec, st_f);
            else if (sp->hi >= HS_CAL_USEC_MINUTE - 1)
                n = snprintf(out + used, cap - used, "%02d/%d", lo_sec, st_sec);
            else
                n = snprintf(out + used, cap - used, "%02d..%02d/%d", lo_sec,
                             (int)(sp->hi / 1000000), st_sec);
            if (n < 0 || (size_t)n >= cap - used)
                return;
            used += (size_t)n;
            continue;
        }
        {
            int64_t v;

            for (v = sp->lo; v <= sp->hi; v += sp->step) {
                int sec = (int)(v / 1000000);
                int frac = (int)(v % 1000000);

                if (frac != 0)
                    n = snprintf(out + used, cap - used, "%s%02d.%06d",
                                 used ? "," : "", sec, frac);
                else
                    n = snprintf(out + used, cap - used, "%s%02d",
                                 used ? "," : "", sec);
                if (n < 0 || (size_t)n >= cap - used)
                    return;
                used += (size_t)n;
            }
        }
    }
}

static const char *hs_cal_weekday(int v)
{
    static const char *const names[8] = {
        "Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat", "Sun"
    };

    return names[v & 7];
}

/* The weekday prints Monday first, as systemd does: 0 (Sunday) sorts after
 * 6 (Saturday), not before 1 (Monday). */
static void fmt_weekday(const struct hs_cal_comp *c, char *out, size_t cap)
{
    struct value_set set;
    int i;
    size_t used = 0;

    collect_values(c, &set);
    for (i = 0; i < set.n; i++)
        if (set.v[i] == 0)
            set.v[i] = 7;
    sort_values(&set);
    out[0] = '\0';
    for (i = 0; i < set.n; i++) {
        int j = i;
        int n;

        while (j + 1 < set.n && set.v[j + 1] == set.v[j] + 1)
            j++;
        if (j - i >= 2) {
            n = snprintf(out + used, cap - used, "%s%s..%s",
                         used ? "," : "", hs_cal_weekday(set.v[i]),
                         hs_cal_weekday(set.v[j]));
        } else {
            /* Two adjacent days are `Sat,Sun`, not `Sat..Sun`: a range with
             * two members says less than the two names do. */
            n = snprintf(out + used, cap - used, "%s%s", used ? "," : "",
                         hs_cal_weekday(set.v[i]));
            j = i;
        }
        if (n < 0 || (size_t)n >= cap - used)
            return;
        used += (size_t)n;
        i = j;
    }
}

void hs_calendar_format(const struct hs_calendar *cal, char *buf, size_t cap)
{
    char year[64], month[32], day[32], hour[32], minute[32], second[64];
    size_t used;

    if (!cal || !buf || cap == 0)
        return;
    buf[0] = '\0';
    if (cal->weekday.n > 0) {
        char wd[64];

        fmt_weekday(&cal->weekday, wd, sizeof(wd));
        (void)snprintf(buf, cap, "%s ", wd);
    }
    used = strlen(buf);
    fmt_comp(&cal->year, 4, 9999, year, sizeof(year));
    fmt_comp(&cal->month, 2, 12, month, sizeof(month));
    fmt_comp(&cal->day, 2, 31, day, sizeof(day));
    fmt_comp(&cal->hour, 2, 23, hour, sizeof(hour));
    fmt_comp(&cal->minute, 2, 59, minute, sizeof(minute));
    fmt_second(cal, second, sizeof(second));
    /* `*-02~03`: a last-of-month day hangs off the month with `~`, not `-`. */
    (void)snprintf(buf + used, cap - used, "%s-%s%s%s %s:%s:%s%s%s", year,
                   month, day[0] == '~' ? "" : "-", day, hour, minute, second,
                   cal->tz[0] ? " " : "", cal->tz);
}

