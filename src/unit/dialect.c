/*
 * The spellings this manager refuses to guess at.
 *
 * A systemd unit file can carry three things an Exec line here cannot mean: a
 * leading '-' ("ignore this failure"), "%i"-style specifiers, and $VAR
 * expansion. None of them are wrong to write -- they are wrong to *pass
 * through*, because a program that receives a literal "$HOME" or "%i" keeps
 * running and quietly does the wrong thing, and a start that "worked" is the
 * worst outcome available.
 *
 * Two severities, and the line between them is "could this have been meant?".
 * A leading '-' cannot: the first argument of an Exec line is a path, and no
 * path starts with '-'. That is an error. '%%', '%x' and '$x' all can: a shell
 * fragment is full of them -- "${dir%%:*}" is how a shell trims a suffix, and
 * printf's own formats use '%s' -- so they are warnings. The cost of the
 * warning is one line at load time on a unit that was right; the cost of the
 * error would be refusing a unit that is right, which teaches people to
 * disable the check.
 */
#include "helmsman/compat.h"
#include "helmsman/unit.h"

#include "value.h"

#include <stdio.h>

static void dialect_note(struct hs_diag_list *diags, unsigned lineno,
                         enum hs_diag_severity severity, const char *msg,
                         const char *hint)
{
    hs_diag_add(diags, lineno, severity, msg, hint);
}

void hs_unit_check_dialect(const char *key, const char *line,
                           struct hs_diag_list *diags)
{
    char msg[192];
    size_t i;

    if (!line)
        return;
    if (line[0] == '-') {
        (void)snprintf(msg, sizeof(msg),
                       "%s starts with '-': the ignore-failure prefix is not "
                       "supported", key);
        dialect_note(diags, 0, HS_DIAG_ERROR, msg,
                     "drop the '-': the exit status is recorded, not ignored");
        return;
    }
    for (i = 0; line[i] != '\0'; i++) {
        if (line[i] == '%' && line[i + 1] != '\0') {
            if (line[i + 1] == '%') {
                (void)snprintf(msg, sizeof(msg),
                               "%s has \"%%%%\": systemd would read one "
                               "percent sign, and nothing is expanded here, "
                               "so the program receives both", key);
                dialect_note(diags, 0, HS_DIAG_WARN, msg,
                             "write a single '%' unless this is a shell "
                             "fragment (${x%%y} trims, printf uses %%)");
                /* Both characters are one mistake: "%" -> "%%" is how the
                 * pair got there, and reporting the second '%' as a fresh
                 * mistake would put two lines of advice on one typo. */
                i++;
                continue;
            }
            (void)snprintf(msg, sizeof(msg),
                           "%s has %%%c: systemd would expand it, this manager "
                           "passes it through as text", key, line[i + 1]);
            dialect_note(diags, 0, HS_DIAG_WARN, msg,
                         "quote it in a shell: /bin/sh -c '...'");
        }
        if (line[i] == '$' && line[i + 1] != '\0' &&
            (line[i + 1] == '{' || line[i + 1] == '_' || line[i + 1] == '$' ||
             (line[i + 1] >= 'A' && line[i + 1] <= 'Z') ||
             (line[i + 1] >= 'a' && line[i + 1] <= 'z'))) {
            (void)snprintf(msg, sizeof(msg),
                           "%s has $%c: nothing is expanded here, the program "
                           "receives the dollar sign", key, line[i + 1]);
            dialect_note(diags, 0, HS_DIAG_WARN, msg,
                         "Environment= reaches the program as it is; expand in "
                         "a shell when a value has to be substituted");
        }
    }
}

void hs_unit_check_lines(const char *key, const struct hs_strvec *vec,
                         struct hs_diag_list *diags)
{
    size_t i;

    for (i = 0; i < vec->len; i++)
        hs_unit_check_dialect(key, vec->items[i], diags);
}
