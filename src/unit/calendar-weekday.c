#include "helmsman/calendar.h"

#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>

static const char *const weekday_names[7] = {
    "Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"
};

static const char *const weekday_full[7] = {
    "Sunday", "Monday", "Tuesday", "Wednesday",
    "Thursday", "Friday", "Saturday"
};

/* Weekday names: full and three-letter forms, any case, and ranges that may
 * wrap around the end of the week (`Sat..Sun`). */

static bool wd_push(struct hs_cal_comp *c, int64_t lo, int64_t hi)
{
    if (c->n >= HS_CAL_SPANS_MAX)
        return false;
    c->spans[c->n].lo = lo;
    c->spans[c->n].hi = hi;
    c->spans[c->n].step = 1;
    c->spans[c->n].from_end = false;
    c->n++;
    return true;
}

static int weekday_index(const char *name, size_t len)
{
    int i;

    for (i = 0; i < 7; i++) {
        if (strlen(weekday_names[i]) == len &&
            strncasecmp(name, weekday_names[i], len) == 0)
            return i;
        if (strlen(weekday_full[i]) == len &&
            strncasecmp(name, weekday_full[i], len) == 0)
            return i;
    }
    return -1;
}

bool hs_cal_looks_like_weekday(const char *s)
{
    const char *p = s;

    while (*p) {
        const char *comma = strchr(p, ',');
        const char *end = comma ? comma : p + strlen(p);
        const char *dots = NULL;
        const char *q;

        for (q = p; q + 1 < end; q++) {
            if (q[0] == '.' && q[1] == '.') {
                dots = q;
                break;
            }
        }
        if (weekday_index(p, (size_t)((dots ? dots : end) - p)) < 0)
            return false;
        if (dots && weekday_index(dots + 2, (size_t)(end - dots - 2)) < 0)
            return false;
        p = comma ? comma + 1 : end;
    }
    return true;
}

int hs_cal_parse_weekday(const char *text, struct hs_cal_comp *out, char *err,
                         size_t cap)
{
    const char *p = text;

    while (*p) {
        const char *comma = strchr(p, ',');
        const char *end = comma ? comma : p + strlen(p);
        const char *dots = NULL;
        const char *q;
        int a, b;

        for (q = p; q + 1 < end; q++) {
            if (q[0] == '.' && q[1] == '.') {
                dots = q;
                break;
            }
        }
        a = weekday_index(p, (size_t)((dots ? dots : end) - p));
        if (a < 0) {
            (void)snprintf(err, cap, "not a weekday: \"%.*s\"",
                           (int)((dots ? dots : end) - p), p);
            return -EINVAL;
        }
        b = a;
        if (dots) {
            b = weekday_index(dots + 2, (size_t)(end - dots - 2));
            if (b < 0) {
                (void)snprintf(err, cap, "not a weekday after \"..\"");
                return -EINVAL;
            }
        }
        if (a <= b) {
            if (!wd_push(out, a, b))
                return -EINVAL;
        } else {
            /* Sat..Sun wraps through the end of the week. */
            if (!wd_push(out, a, 6) ||
                !wd_push(out, 0, b))
                return -EINVAL;
        }
        p = comma ? comma + 1 : end;
    }
    return 0;
}

