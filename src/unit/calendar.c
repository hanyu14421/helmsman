/*
 * Calendar events, both halves: parsing the expression and answering "when
 * next".
 *
 * The trick that keeps this honest is that every field is a set of inclusive
 * spans with a step. `1,3..5/2` is two spans; `*` is the flag `any`. Nothing
 * enumerates the value space at parse time, so `*-*-* *:*:*` costs the same as
 * `daily`.
 */
#include "helmsman/calendar.h"

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>

#define HS_CAL_USEC_MINUTE 60000000

static bool span_push(struct hs_cal_comp *c, int64_t lo, int64_t hi,
                      int64_t step, bool from_end)
{
    struct hs_cal_span *sp;

    if (c->n >= HS_CAL_SPANS_MAX)
        return false;
    if (step < 1)
        step = 1;
    if (lo > hi)
        return false;
    sp = &c->spans[c->n++];
    sp->lo = (int32_t)lo;
    sp->hi = (int32_t)hi;
    sp->step = (int32_t)step;
    sp->from_end = from_end;
    return true;
}

static bool usec_push(struct hs_calendar *cal, int64_t lo, int64_t hi,
                      int64_t step)
{
    struct hs_cal_usec_span *sp;

    if (cal->nsecond >= HS_CAL_SPANS_MAX)
        return false;
    if (step < 1)
        step = 1;
    if (lo > hi)
        return false;
    sp = &cal->second[cal->nsecond++];
    sp->lo = lo;
    sp->hi = hi;
    sp->step = step;
    return true;
}

/* A strictly decimal non-negative integer, no sign, no space. */
static bool parse_uint(const char *s, size_t len, long *out)
{
    long v = 0;
    size_t i;

    if (len == 0 || len > 9)
        return false;
    for (i = 0; i < len; i++) {
        if (s[i] < '0' || s[i] > '9')
            return false;
        v = v * 10 + (s[i] - '0');
    }
    *out = v;
    return true;
}

/* One component list: `a`, `a,b`, `a..b`, `a/step`, `a..b/step`, and for the
 * day field `~a` / `~a..b/step`. */
static int parse_comp(const char *text, long min, long max, bool allow_end,
                      bool allow_step, struct hs_cal_comp *out, char *err,
                      size_t cap)
{
    const char *p = text;

    if (strcmp(text, "*") == 0) {
        out->any = true;
        return 0;
    }
    while (*p) {
        const char *comma = strchr(p, ',');
        const char *end = comma ? comma : p + strlen(p);
        const char *dots = NULL;
        const char *slash = NULL;
        bool from_end = false;
        long lo, hi, step = 1;
        const char *q;

        if (comma && comma == p) {
            (void)snprintf(err, cap, "empty value in \"%s\"", text);
            return -EINVAL;
        }
        for (q = p; q < end; q++) {
            if (q + 1 < end && q[0] == '.' && q[1] == '.') {
                dots = q;
                q++;
            } else if (q[0] == '/') {
                slash = q;
            }
        }
        if (p[0] == '~') {
            if (!allow_end) {
                (void)snprintf(err, cap, "\"~\" is only allowed for the day");
                return -EINVAL;
            }
            from_end = true;
            p++;
        }
        {
            const char *num_end = dots ? dots : (slash ? slash : end);

            if (!parse_uint(p, (size_t)(num_end - p), &lo)) {
                (void)snprintf(err, cap, "not a number: \"%.*s\"",
                               (int)(num_end - p), p);
                return -EINVAL;
            }
        }
        hi = lo;
        /* `5/2` means "5, 7, 9, ... as far as the field goes": the repetition
         * form carries an implicit upper bound. */
        if (slash && !dots)
            hi = max;
        if (dots) {
            const char *hs = dots + 2;
            const char *he = slash ? slash : end;

            if (!parse_uint(hs, (size_t)(he - hs), &hi)) {
                (void)snprintf(err, cap, "not a number after \"..\"");
                return -EINVAL;
            }
        }
        if (slash) {
            if (!allow_step) {
                (void)snprintf(err, cap, "a step is not allowed here");
                return -EINVAL;
            }
            if (!parse_uint(slash + 1, (size_t)(end - slash - 1), &step)) {
                (void)snprintf(err, cap, "not a step: \"%s\"", slash + 1);
                return -EINVAL;
            }
            if (step == 0) {
                (void)snprintf(err, cap, "a step of zero matches nothing");
                return -EINVAL;
            }
        }
        if (lo < min || hi > max || lo > hi) {
            (void)snprintf(err, cap, "%ld..%ld is outside %ld..%ld", lo, hi,
                           min, max);
            return -EINVAL;
        }
        if (!span_push(out, lo, hi, step, from_end)) {
            (void)snprintf(err, cap, "too many values");
            return -EINVAL;
        }
        p = comma ? comma + 1 : end;
    }
    return 0;
}

/* Seconds: `5`, `5.25`, `5/2`, `5.25/0.5`, `10..20`, and comma lists of
 * those. Fractions are rounded to microseconds, as systemd does. */
static int parse_second(const char *text, struct hs_calendar *cal, char *err,
                        size_t cap)
{
    const char *p = text;

    if (strcmp(text, "*") == 0) {
        cal->second_any = true;
        return 0;
    }
    while (*p) {
        const char *comma = strchr(p, ',');
        const char *end = comma ? comma : p + strlen(p);
        const char *dots = NULL;
        const char *slash = NULL;
        const char *q;
        long whole, frac = 0;
        int64_t lo, hi, step;
        const char *dot;

        for (q = p; q < end; q++) {
            if (q + 1 < end && q[0] == '.' && q[1] == '.') {
                dots = q;
                q++;
            } else if (q[0] == '/') {
                slash = q;
            }
        }
        /* The fraction is the dot that is not part of "..". */
        dot = NULL;
        for (q = p; q < (dots ? dots : (slash ? slash : end)); q++) {
            if (q[0] == '.')
                dot = q;
        }
        {
            const char *wend = dot ? dot : (dots ? dots : (slash ? slash : end));

            if (!parse_uint(p, (size_t)(wend - p), &whole)) {
                (void)snprintf(err, cap, "not a second: \"%.*s\"",
                               (int)(wend - p), p);
                return -EINVAL;
            }
        }
        if (dot) {
            const char *fend = dots ? dots : (slash ? slash : end);
            const char *d = dot + 1;
            int digits = 0;
            int round_up = 0;

            if (d == fend) {
                (void)snprintf(err, cap, "a fraction needs digits");
                return -EINVAL;
            }
            for (; d < fend; d++) {
                if (*d < '0' || *d > '9') {
                    (void)snprintf(err, cap, "not a fraction");
                    return -EINVAL;
                }
                if (digits < 6)
                    frac = frac * 10 + (*d - '0');
                else if (digits == 6)
                    round_up = *d - '0';
                digits++;
            }
            while (digits < 6) {
                frac *= 10;
                digits++;
            }
            /* systemd rounds to microseconds rather than truncating. */
            if (round_up >= 5) {
                frac++;
                if (frac >= 1000000) {
                    frac = 0;
                    whole++;
                }
            }
            if (digits > 7) {
                (void)snprintf(err, cap, "a fraction has at most 6 digits");
                return -EINVAL;
            }
        }
        hi = whole * 1000000 + frac;
        lo = hi;
        if (slash && !dots)
            hi = HS_CAL_USEC_MINUTE - 1;
        if (dots) {
            long hi_whole = whole, hi_frac = frac;
            const char *hs = dots + 2;
            const char *he = slash ? slash : end;

            if (!parse_uint(hs, (size_t)(he - hs), &hi_whole)) {
                (void)snprintf(err, cap, "not a second after \"..\"");
                return -EINVAL;
            }
            hi = hi_whole * 1000000 + hi_frac;
        }
        step = 1000000;
        if (slash) {
            const char *sd = slash + 1;
            const char *sdot = strchr(sd, '.');
            long sw, sf = 0;
            const char *wend = sdot ? sdot : end;

            if (!parse_uint(sd, (size_t)(wend - sd), &sw)) {
                (void)snprintf(err, cap, "not a step: \"%.*s\"",
                               (int)(end - sd), sd);
                return -EINVAL;
            }
            if (sdot) {
                const char *d = sdot + 1;
                int digits = 0;
                int round_up = 0;

                for (; d < end; d++) {
                    if (*d < '0' || *d > '9' || digits > 7) {
                        (void)snprintf(err, cap, "not a fraction in the step");
                        return -EINVAL;
                    }
                    if (digits < 6)
                        sf = sf * 10 + (*d - '0');
                    else if (digits == 6)
                        round_up = *d - '0';
                    digits++;
                }
                if (digits == 0) {
                    (void)snprintf(err, cap, "the step has no fraction");
                    return -EINVAL;
                }
                while (digits < 6) {
                    sf *= 10;
                    digits++;
                }
                if (round_up >= 5)
                    sf++;
            }
            step = sw * 1000000 + sf;
            if (step == 0) {
                (void)snprintf(err, cap, "a step of zero matches nothing");
                return -EINVAL;
            }
        }
        if (whole > 59 || hi > HS_CAL_USEC_MINUTE - 1) {
            (void)snprintf(err, cap, "a second is 0..59");
            return -EINVAL;
        }
        if (!usec_push(cal, lo, hi, step)) {
            (void)snprintf(err, cap, "too many values");
            return -EINVAL;
        }
        p = comma ? comma + 1 : end;
    }
    return 0;
}

static bool looks_like_zone(const char *s)
{
    size_t len = strlen(s);

    if (strcmp(s, "UTC") == 0 || strcmp(s, "Z") == 0 ||
        strcmp(s, "GMT") == 0)
        return true;
    /* A zone offset is at least `+HH`: a single digit is a day or an hour. */
    if (s[0] == '+' || s[0] == '-')
        return len >= 3 && len <= 6 && isdigit((unsigned char)s[1]);
    /* An IANA name has a slash but starts with a letter; `5/0` is a day and a
     * step, not a zone. */
    if (strchr(s, '/'))
        return isalpha((unsigned char)s[0]) != 0;
    /* An IANA name without a slash ("CET") is accepted only when it is all
     * uppercase letters, which is what the database uses for the short ones. */
    if (len >= 3 && len < HS_CAL_TZ_MAX) {
        size_t i;

        for (i = 0; i < len; i++) {
            if (!isupper((unsigned char)s[i]))
                return false;
        }
        return true;
    }
    return false;
}

static int parse_date(const char *text, struct hs_calendar *cal, char *err,
                      size_t cap)
{
    char buf[128];
    char *parts[3];
    size_t n = 0;
    char *p;

    if (strlen(text) >= sizeof(buf)) {
        (void)snprintf(err, cap, "date too long");
        return -EINVAL;
    }
    (void)snprintf(buf, sizeof(buf), "%s", text);
    p = buf;
    parts[n++] = p;
    while (*p) {
        if (*p == '-') {
            *p = '\0';
            if (n == 3) {
                (void)snprintf(err, cap, "too many date fields");
                return -EINVAL;
            }
            parts[n++] = p + 1;
        }
        p++;
    }
    /* `*-02~03` is February, third last day: the `~` separates month and day
     * without a dash. */
    {
        const char *tilde = strchr(text, '~');

        if (tilde) {
            char left[64];
            char right[64];
            size_t llen = (size_t)(tilde - text);

            if (llen >= sizeof(left) || strlen(tilde + 1) >= sizeof(right)) {
                (void)snprintf(err, cap, "date too long");
                return -EINVAL;
            }
            memcpy(left, text, llen);
            left[llen] = '\0';
            (void)snprintf(right, sizeof(right), "%s", tilde + 1);
            {
                char *dash = strchr(left, '-');
                const char *mon = left;

                if (dash) {
                    *dash = '\0';
                    mon = dash + 1;
                    if (parse_comp(left, 0, 9999, false, true, &cal->year,
                                   err, cap) != 0)
                        return -EINVAL;
                }
                if (parse_comp(mon, 1, 12, false, true, &cal->month, err,
                               cap) != 0)
                    return -EINVAL;
            }
            {
                char with_tilde[80];

                (void)snprintf(with_tilde, sizeof(with_tilde), "~%s", right);
                if (parse_comp(with_tilde, 1, 31, true, true, &cal->day, err,
                               cap) != 0)
                    return -EINVAL;
            }
            return 0;
        }
    }
    /* Fields are right aligned: `10` is a day, `10-15` is a month and a day. */
    if (n == 1) {
        if (parse_comp(parts[0], 1, 31, true, true, &cal->day, err, cap) != 0)
            return -EINVAL;
    } else if (n == 2) {
        if (parse_comp(parts[0], 1, 12, false, true, &cal->month, err, cap) != 0)
            return -EINVAL;
        if (parse_comp(parts[1], 1, 31, true, true, &cal->day, err, cap) != 0)
            return -EINVAL;
    } else {
        if (parse_comp(parts[0], 0, 9999, false, true, &cal->year, err,
                       cap) != 0)
            return -EINVAL;
        {
            /* Two-digit years mean this century, as in `12-10-15`. */
            size_t i;

            for (i = 0; i < cal->year.n; i++) {
                if (cal->year.spans[i].hi < 100) {
                    cal->year.spans[i].lo += 2000;
                    cal->year.spans[i].hi += 2000;
                }
            }
        }
        if (parse_comp(parts[1], 1, 12, false, true, &cal->month, err, cap) != 0)
            return -EINVAL;
        if (parse_comp(parts[2], 1, 31, true, true, &cal->day, err, cap) != 0)
            return -EINVAL;
    }
    return 0;
}

static int parse_time(const char *text, struct hs_calendar *cal, char *err,
                      size_t cap)
{
    char buf[160];
    char *parts[3];
    size_t n = 0;
    char *p;

    if (strlen(text) >= sizeof(buf)) {
        (void)snprintf(err, cap, "time too long");
        return -EINVAL;
    }
    (void)snprintf(buf, sizeof(buf), "%s", text);
    p = buf;
    parts[n++] = p;
    while (*p) {
        if (*p == ':') {
            *p = '\0';
            if (n == 3) {
                (void)snprintf(err, cap, "too many time fields");
                return -EINVAL;
            }
            parts[n++] = p + 1;
        }
        p++;
    }
    if (n < 2) {
        (void)snprintf(err, cap, "a time needs hours and minutes");
        return -EINVAL;
    }
    if (parse_comp(parts[0], 0, 23, false, true, &cal->hour, err, cap) != 0)
        return -EINVAL;
    if (parse_comp(parts[1], 0, 59, false, true, &cal->minute, err, cap) != 0)
        return -EINVAL;
    if (n == 3 && parse_second(parts[2], cal, err, cap) != 0)
        return -EINVAL;
    if (n == 2)
        (void)usec_push(cal, 0, 0, 1000000);
    return 0;
}

struct cal_alias {
    const char *name;
    const char *expansion;
};

static const struct cal_alias aliases[] = {
    { "minutely", "*-*-* *:*:00" },
    { "hourly", "*-*-* *:00:00" },
    { "daily", "*-*-* 00:00:00" },
    { "monthly", "*-*-01 00:00:00" },
    { "weekly", "Mon *-*-* 00:00:00" },
    { "yearly", "*-01-01 00:00:00" },
    { "annually", "*-01-01 00:00:00" },
    { "quarterly", "*-01,04,07,10-01 00:00:00" },
    { "semiannually", "*-01,07-01 00:00:00" },
    { "semi-annually", "*-01,07-01 00:00:00" },
};

static const char *alias_expand(const char *text, char *buf, size_t cap)
{
    size_t i;
    size_t len = strlen(text);
    size_t used;

    for (i = 0; i < sizeof(aliases) / sizeof(aliases[0]); i++) {
        size_t alen = strlen(aliases[i].name);

        if (len < alen || strncasecmp(text, aliases[i].name, alen) != 0)
            continue;
        used = (size_t)snprintf(buf, cap, "%s%s", aliases[i].expansion,
                                text + alen);
        if (used >= cap)
            return NULL;
        return buf;
    }
    return NULL;
}

static void calendar_init(struct hs_calendar *cal)
{
    memset(cal, 0, sizeof(*cal));
}

bool hs_calendar_ok(const char *text)
{
    struct hs_calendar cal;
    char err[HS_CAL_ERR_MAX];

    err[0] = '\0';
    return text && hs_calendar_parse(text, &cal, err, sizeof(err)) == 0;
}

int hs_calendar_parse(const char *text, struct hs_calendar *out, char *err,
                      size_t cap)
{
    char buf[HS_CAL_ERR_MAX + 64];
    char expanded[HS_CAL_ERR_MAX + 64];
    char *tok[8];
    size_t ntok = 0;
    const char *p;
    bool have_date = false;
    bool have_time = false;
    size_t i;
    const char *src;

    if (!out || !text) {
        (void)snprintf(err, cap, "no expression");
        return -EINVAL;
    }
    /* Trim: leading and trailing blanks are not a syntax error. */
    p = text;
    while (*p == ' ' || *p == '\t')
        p++;
    {
        size_t len = strlen(p);

        while (len > 0 && (p[len - 1] == ' ' || p[len - 1] == '\t'))
            len--;
        if (len == 0) {
            (void)snprintf(err, cap, "empty expression");
            return -EINVAL;
        }
        if (len >= sizeof(buf)) {
            (void)snprintf(err, cap, "expression too long");
            return -EINVAL;
        }
        memcpy(buf, p, len);
        buf[len] = '\0';
    }
    src = alias_expand(buf, expanded, sizeof(expanded));
    if (src)
        (void)snprintf(buf, sizeof(buf), "%s", src);

    calendar_init(out);
    {
        char *q = buf;

        while (*q && ntok < 8) {
            char *start;

            while (*q == ' ')
                q++;
            if (!*q)
                break;
            start = q;
            while (*q && *q != ' ')
                q++;
            if (*q)
                *q++ = '\0';
            tok[ntok++] = start;
        }
        if (*q) {
            (void)snprintf(err, cap, "too many fields");
            return -EINVAL;
        }
    }
    if (ntok == 0) {
        (void)snprintf(err, cap, "empty expression");
        return -EINVAL;
    }
    for (i = 0; i < ntok; i++) {
        const char *t = tok[i];

        /* `+05:30` has a colon but is a zone, not a time. */
        if (strchr(t, ':') && !(i == ntok - 1 && looks_like_zone(t))) {
            if (have_time) {
                (void)snprintf(err, cap, "two times in one expression");
                return -EINVAL;
            }
            if (parse_time(t, out, err, cap) != 0)
                return -EINVAL;
            have_time = true;
            continue;
        }
        if (!have_date && !have_time && hs_cal_looks_like_weekday(t)) {
            if (hs_cal_parse_weekday(t, &out->weekday, err, cap) != 0)
                return -EINVAL;
            continue;
        }
        /* A zone is only a zone in the last position; anywhere else the same
         * text is a mistake and should be reported as one. */
        if (i == ntok - 1 && looks_like_zone(t)) {
            if (strcmp(t, "Z") == 0 || strcmp(t, "GMT") == 0)
                (void)snprintf(out->tz, sizeof(out->tz), "UTC");
            else
                (void)snprintf(out->tz, sizeof(out->tz), "%s", t);
            continue;
        }
        if (have_date) {
            (void)snprintf(err, cap, "two dates in one expression");
            return -EINVAL;
        }
        if (parse_date(t, out, err, cap) != 0)
            return -EINVAL;
        have_date = true;
    }
    /* Omitted fields: any date, midnight. */
    if (!have_date) {
        out->year.any = out->month.any = out->day.any = true;
    }
    if (!have_time) {
        /* An omitted time is midnight, not "any moment of the day". */
        (void)span_push(&out->hour, 0, 0, 1, false);
        (void)span_push(&out->minute, 0, 0, 1, false);
        (void)usec_push(out, 0, 0, 1000000);
    }
    return 0;
}

