/*
 * ExecStart= splitting.
 *
 * The useful half of systemd's shell-like syntax, and nothing else: double
 * quotes group and honour \" and \\, single quotes group with no escapes at
 * all, and a backslash before a quote, a backslash or a space produces that
 * character. Anything else after a backslash keeps the backslash, because
 * guessing that "\n" means a newline is how an argument silently changes
 * meaning between two managers.
 *
 * There is no variable expansion and no pipe, ever: a unit file is data.
 */
#include "helmsman/compat.h"
#include "helmsman/unit.h"

#include "core/alloc.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static bool is_space(char c)
{
    return c == ' ' || c == '\t' || c == '\r' || c == '\v' || c == '\f';
}

/* Escapable outside quotes: the characters that would otherwise change how
 * the line is split. Everything else keeps its backslash. */
static bool escapable(char c)
{
    return c == '"' || c == '\'' || c == '\\' || is_space(c);
}

static int fail(struct hs_cmdline *out, char *err, size_t cap, const char *why)
{
    if (err && cap > 0)
        (void)snprintf(err, cap, "%s", why);
    free(out->buf);
    memset(out, 0, sizeof(*out));
    return -EINVAL;
}

int hs_cmdline_split(const char *command, struct hs_cmdline *out, char *err,
                     size_t cap)
{
    size_t len;
    size_t i = 0;
    size_t w = 0;
    size_t argc = 0;
    char *buf;

    if (!command || !out)
        return -EINVAL;
    memset(out, 0, sizeof(*out));
    if (err && cap > 0)
        err[0] = '\0';

    len = strlen(command);
    buf = hs_alloc(len + 1);
    if (!buf)
        return -ENOMEM;
    out->buf = buf;

    while (i < len) {
        bool dq = false;
        bool sq = false;

        while (i < len && is_space(command[i]))
            i++;
        if (i >= len)
            break;
        if (argc >= HS_EXEC_MAX_ARGS) {
            char why[64];

            (void)snprintf(why, sizeof(why), "more than %d arguments",
                           HS_EXEC_MAX_ARGS);
            return fail(out, err, cap, why);
        }
        out->argv[argc++] = buf + w;

        while (i < len) {
            char c = command[i];

            if (dq) {
                if (c == '\\' && i + 1 < len &&
                    (command[i + 1] == '"' || command[i + 1] == '\\')) {
                    buf[w++] = command[i + 1];
                    i += 2;
                } else if (c == '"') {
                    dq = false;
                    i++;
                } else {
                    buf[w++] = c;
                    i++;
                }
            } else if (sq) {
                if (c == '\'') {
                    sq = false;
                    i++;
                } else {
                    buf[w++] = c;
                    i++;
                }
            } else if (is_space(c)) {
                break;
            } else if (c == '"') {
                dq = true;
                i++;
            } else if (c == '\'') {
                sq = true;
                i++;
            } else if (c == '\\' && i + 1 < len && escapable(command[i + 1])) {
                buf[w++] = command[i + 1];
                i += 2;
            } else {
                buf[w++] = c;
                i++;
            }
        }
        if (dq)
            return fail(out, err, cap, "the command line ends inside \"...\"");
        if (sq)
            return fail(out, err, cap, "the command line ends inside '...'");
        buf[w++] = '\0';
    }

    if (argc == 0)
        return fail(out, err, cap, "no program to run");
    if (out->argv[0][0] == '\0')
        return fail(out, err, cap, "the program name is empty");
    out->argv[argc] = NULL;
    out->argc = argc;
    return 0;
}
