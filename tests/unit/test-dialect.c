/*
 * The dialect rules, at the seam where they are decided.
 *
 * tests/integration/semantics.sh proves the rules reach an operator; this file
 * pins the matrix underneath it, including the cells a unit file can barely
 * express -- a '%' as the last character, a '%%%', a '$' before a digit -- and
 * the severity of each answer, which is the whole rule. '-' and '%%' are
 * errors because they cannot mean anything by accident; a single '%x' and a
 * '$x' are warnings because printf formats and shell fragments are ordinary
 * arguments, and a unit with one is not broken -- it is just not a systemd
 * unit any more.
 */
#include "helmsman/str.h"
#include "helmsman/unit.h"

#include "unit/value.h"

#include "framework/hs_test.h"

#include <string.h>

/* The first diagnostic, or a zeroed one, so an assertion reads in one line. */
static const struct hs_diag *first(const struct hs_diag_list *d)
{
    return d->count > 0 ? &d->items[0] : NULL;
}

/* A helper that returns the diagnostic rather than asserting inside, so the
 * cases below can say "this is a WARN" and "there is no second one". */
static size_t run(struct hs_diag_list *diags, const char *key, const char *line)
{
    hs_diag_init(diags);
    hs_unit_check_dialect(key, line, diags);
    return diags->count;
}

static void dash_is_an_error(void)
{
    struct hs_diag_list diags;
    const struct hs_diag *d;

    HS_EQ_U64(run(&diags, "ExecStart", "-/bin/false"), 1);
    d = first(&diags);
    HS_CHECK(d != NULL);
    HS_EQ_I64(d->severity, HS_DIAG_ERROR);
    /* The message names the key: two Exec lines in one file and "starts with
     * '-'" alone leaves the reader to guess which one. */
    HS_CHECK(strstr(d->message, "ExecStart") == d->message);
    HS_CHECK(strstr(d->message, "'-'") != NULL);
    /* And the hint says what to do about it, not what is wrong again. */
    HS_CHECK(strstr(d->hint, "drop the '-'") != NULL);
    /* A cross-key verdict has no line to point at, and saying "line 0" would
     * pretend it had one. */
    HS_EQ_U64(d->lineno, 0);
}

static void dash_only_counts_at_the_front(void)
{
    struct hs_diag_list diags;

    /* A '-' inside an argument is a '-' (echo -n, sort -r, grep -- -x). */
    HS_EQ_U64(run(&diags, "ExecStart", "/bin/echo -n"), 0);
    HS_EQ_U64(run(&diags, "ExecStart", "/bin/grep -- -x"), 0);
    HS_EQ_U64(run(&diags, "ExecStart", "/bin/echo a-b"), 0);
}

static void dash_wins_over_everything_else(void)
{
    struct hs_diag_list diags;
    const struct hs_diag *d;

    /* One verdict for one line: "-/bin/false" is not also "relative" and not
     * also "has a %", and three errors for one mistake is how a reader learns
     * to stop reading the list. */
    HS_EQ_U64(run(&diags, "ExecStart", "-/bin/echo 100%% $HOME"), 1);
    d = first(&diags);
    HS_CHECK(d != NULL);
    HS_EQ_I64(d->severity, HS_DIAG_ERROR);
    HS_CHECK(strstr(d->message, "'-'") != NULL);
}

static void percent_percent_is_a_warning(void)
{
    struct hs_diag_list diags;
    const struct hs_diag *d;

    /* '%' -> '%%' is what the writer did to keep one percent, and here that
     * buys two. A warning, not an error: "${dir%%:*}" is how a shell trims a
     * suffix, and refusing a unit that is right is worse than a line of noise
     * on a unit that is wrong. */
    HS_EQ_U64(run(&diags, "ExecStart", "/bin/echo 100%%"), 1);
    d = first(&diags);
    HS_CHECK(d != NULL);
    HS_EQ_I64(d->severity, HS_DIAG_WARN);
    HS_CHECK(strstr(d->message, "%%") != NULL);
    HS_CHECK(strstr(d->hint, "${x%%y}") != NULL);
}

static void one_percent_is_a_warning(void)
{
    struct hs_diag_list diags;
    const struct hs_diag *d;

    HS_EQ_U64(run(&diags, "ExecStart", "/bin/date +%Y"), 1);
    d = first(&diags);
    HS_CHECK(d != NULL);
    HS_EQ_I64(d->severity, HS_DIAG_WARN);
    /* The character after the '%' is named: "%Y" tells the reader what
     * systemd would have expanded, "%" alone does not. */
    HS_CHECK(strstr(d->message, "%Y") != NULL);
    HS_CHECK(strstr(d->hint, "/bin/sh -c") != NULL);
}

static void percent_edges(void)
{
    struct hs_diag_list diags;

    /* A trailing '%' is a literal; there is nothing to expand and nothing to
     * mistake it for. */
    HS_EQ_U64(run(&diags, "ExecStart", "/bin/echo 100%"), 0);
    /* "%%%" is one warning, not two: the pair is the mistake, and the
     * leftover single '%' is the same mistake seen twice. */
    HS_EQ_U64(run(&diags, "ExecStart", "/bin/echo %%%"), 1);
    HS_EQ_I64(first(&diags)->severity, HS_DIAG_WARN);
    HS_EQ_U64(run(&diags, "ExecStart", "/bin/echo %%Y"), 1);
    HS_EQ_I64(first(&diags)->severity, HS_DIAG_WARN);
    /* The shell idiom that made it a warning and not an error. It earns two
     * lines -- one for '%%' and one for '${' -- because it really does carry
     * both spellings; a reader who sees the pair learns the whole rule. */
    HS_EQ_U64(run(&diags, "ExecStart",
                  "/bin/sh -c 'd=${RUNTIME_DIRECTORY%%:*}'"), 2);
    HS_EQ_I64(diags.items[0].severity, HS_DIAG_WARN);
    HS_EQ_I64(diags.items[1].severity, HS_DIAG_WARN);
    /* printf's own format string is the ordinary case the warning exists for:
     * it is a warning, and there is exactly one of it. */
    HS_EQ_U64(run(&diags, "ExecStart", "/bin/printf %s hello"), 1);
    HS_EQ_I64(first(&diags)->severity, HS_DIAG_WARN);
}

static void dollar_is_a_warning(void)
{
    struct hs_diag_list diags;
    const struct hs_diag *d;

    HS_EQ_U64(run(&diags, "ExecStart", "/bin/echo $HOME"), 1);
    d = first(&diags);
    HS_CHECK(d != NULL);
    HS_EQ_I64(d->severity, HS_DIAG_WARN);
    HS_CHECK(strstr(d->message, "$H") != NULL);
    /* The hint names the key that does substitute, because "it does not work"
     * without "here is what does" is half an answer. */
    HS_CHECK(strstr(d->hint, "Environment=") != NULL);
}

static void dollar_shapes(void)
{
    struct hs_diag_list diags;

    HS_EQ_U64(run(&diags, "ExecStart", "/bin/echo ${HOME}"), 1);
    HS_EQ_U64(run(&diags, "ExecStart", "/bin/sh -c 'echo $_x'"), 1);
    /* "$$" is a pid in a shell and two characters here; either way it is not
     * what the author meant, so it is worth saying. */
    HS_EQ_U64(run(&diags, "ExecStart", "/bin/sh -c 'echo $$'"), 1);
    /* A lone '$' at the end, and a '$' before a digit, are text: there is no
     * name to expand, so warning about them would be noise. */
    HS_EQ_U64(run(&diags, "ExecStart", "/bin/echo 5$"), 0);
    HS_EQ_U64(run(&diags, "ExecStart", "/bin/echo $1"), 0);
    HS_EQ_U64(run(&diags, "ExecStart", "/bin/echo a$ b"), 0);
    /* awk programs are the canonical false positive: two warnings for one
     * field reference is the price of warning at all, and it is one the
     * warning text explains. */
    HS_EQ_U64(run(&diags, "ExecStart", "/bin/awk '{print $1}'"), 0);
    HS_EQ_U64(run(&diags, "ExecStart", "/bin/awk '{print $NF}'"), 1);
}

static void both_spellings_in_one_line(void)
{
    struct hs_diag_list diags;

    /* Two independent mistakes are two diagnostics; the deduplication above is
     * about one mistake, not about one line. */
    HS_EQ_U64(run(&diags, "ExecStart", "/bin/echo %Y $HOME"), 2);
    HS_EQ_I64(diags.items[0].severity, HS_DIAG_WARN);
    HS_EQ_I64(diags.items[1].severity, HS_DIAG_WARN);
}

static void the_key_is_whatever_the_caller_says(void)
{
    struct hs_diag_list diags;

    /* The same rule reads correctly on every key that can carry a command
     * line, including the three list keys that never reach check_command(). */
    HS_EQ_U64(run(&diags, "ExecStartPre", "-/bin/false"), 1);
    HS_CHECK(strstr(first(&diags)->message, "ExecStartPre") ==
             first(&diags)->message);
    HS_EQ_U64(run(&diags, "ExecStopPost", "-/bin/false"), 1);
    HS_CHECK(strstr(first(&diags)->message, "ExecStopPost") ==
             first(&diags)->message);
    HS_EQ_U64(run(&diags, "ExecReload", "%%"), 1);
}

static void a_list_checks_every_line(void)
{
    struct hs_strvec vec;
    struct hs_diag_list diags;

    memset(&vec, 0, sizeof(vec));
    hs_diag_init(&diags);
    /* An empty list is not a set of empty lines: a unit with no ExecStartPre=
     * must produce nothing at all. */
    hs_unit_check_lines("ExecStartPre", &vec, &diags);
    HS_EQ_U64(diags.count, 0);

    HS_CHECK(hs_strvec_push_dup(&vec, "/bin/echo ok") == 0);
    HS_CHECK(hs_strvec_push_dup(&vec, "-/bin/false") == 0);
    HS_CHECK(hs_strvec_push_dup(&vec, "/bin/echo 100%%") == 0);
    hs_diag_init(&diags);
    hs_unit_check_lines("ExecStartPre", &vec, &diags);
    HS_EQ_U64(diags.count, 2);
    HS_EQ_I64(diags.items[0].severity, HS_DIAG_ERROR);
    HS_EQ_I64(diags.items[1].severity, HS_DIAG_WARN);
    hs_strvec_clear(&vec);
}

static void a_null_line_is_not_a_line(void)
{
    struct hs_diag_list diags;

    /* check_command() passes NULL for a key the unit did not write. */
    hs_diag_init(&diags);
    hs_unit_check_dialect("ExecStop", NULL, &diags);
    HS_EQ_U64(diags.count, 0);
}

int main(int argc, char **argv)
{
    static const struct hs_test_case cases[] = {
        { "dash-is-an-error", dash_is_an_error },
        { "dash-position", dash_only_counts_at_the_front },
        { "dash-wins", dash_wins_over_everything_else },
        { "percent-percent", percent_percent_is_a_warning },
        { "one-percent", one_percent_is_a_warning },
        { "percent-edges", percent_edges },
        { "dollar", dollar_is_a_warning },
        { "dollar-shapes", dollar_shapes },
        { "both", both_spellings_in_one_line },
        { "key-name", the_key_is_whatever_the_caller_says },
        { "lines", a_list_checks_every_line },
        { "null", a_null_line_is_not_a_line },
    };

    return hs_test_run(cases, HS_ARRAY_LEN(cases), argc, argv);
}
