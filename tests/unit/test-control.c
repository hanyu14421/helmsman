/*
 * Control protocol parsing and formatting. No sockets: the wire format is the
 * thing worth pinning down, and it is also what the fuzzer drives.
 */
#include "helmsman/compat.h"
#include "helmsman/control.h"

#include "framework/hs_test.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>

static int parse(const char *text, struct hs_ctl_request *req)
{
    char err[96];

    return hs_ctl_parse(text, strlen(text), req, err, sizeof(err));
}

static void test_hello(void)
{
    struct hs_ctl_request req;

    HS_EQ_ERR(parse("HELMSMAN 1", &req), 0);
    HS_EQ_I64(req.verb, HS_CTL_HELLO);
    HS_EQ_I64(req.id, 1);

    /* A newer client is allowed to ask; the server decides. Parsing must not
     * reject it, or a version mismatch would look like a syntax error. */
    HS_EQ_ERR(parse("HELMSMAN 7", &req), 0);
    HS_EQ_I64(req.id, 7);

    HS_EQ_ERR(parse("HELMSMAN", &req), EPROTO);
    HS_EQ_ERR(parse("HELMSMAN x", &req), EPROTO);
}

static void test_commands(void)
{
    struct hs_ctl_request req;

    HS_EQ_ERR(parse("list", &req), 0);
    HS_EQ_I64(req.verb, HS_CTL_LIST);
    HS_EQ_I64(req.id, 0);

    HS_EQ_ERR(parse("status sshd", &req), 0);
    HS_EQ_I64(req.verb, HS_CTL_STATUS);
    HS_EQ_STR(req.arg, "sshd");

    HS_EQ_ERR(parse("17 start sshd.service", &req), 0);
    HS_EQ_I64(req.id, 17);
    HS_EQ_I64(req.verb, HS_CTL_START);
    HS_EQ_STR(req.arg, "sshd.service");

    HS_EQ_ERR(parse("  42   stop   dbus  ", &req), 0);
    HS_EQ_I64(req.id, 42);
    HS_EQ_I64(req.verb, HS_CTL_STOP);
    HS_EQ_STR(req.arg, "dbus");

    HS_EQ_ERR(parse("shutdown", &req), 0);
    HS_EQ_I64(req.verb, HS_CTL_SHUTDOWN);
}

static void test_two_fields(void)
{
    struct hs_ctl_request req;

    HS_EQ_ERR(parse("signal sleeper TERM", &req), 0);
    HS_EQ_I64(req.verb, HS_CTL_SIGNAL);
    HS_EQ_STR(req.arg, "sleeper");
    HS_EQ_STR(req.rest, "TERM");

    /* The second field is the rest of the line, trimmed: a value with spaces
     * needs no quoting scheme, which is the whole point. */
    HS_EQ_ERR(parse("setenv HELMSMAN_X=two words  ", &req), 0);
    HS_EQ_I64(req.verb, HS_CTL_SETENV);
    HS_EQ_STR(req.rest, "HELMSMAN_X=two words");

    HS_EQ_ERR(parse("env", &req), 0);
    HS_EQ_I64(req.verb, HS_CTL_ENV);

    HS_EQ_ERR(parse("unsetenv HELMSMAN_X", &req), 0);
    HS_EQ_I64(req.verb, HS_CTL_UNSETENV);
    HS_EQ_STR(req.arg, "HELMSMAN_X");

    /* Missing, empty and overlong second fields are refusals, not guesses. */
    HS_EQ_ERR(parse("signal sleeper", &req), EINVAL);
    HS_EQ_ERR(parse("signal sleeper   ", &req), EINVAL);
    HS_EQ_ERR(parse("setenv", &req), EINVAL);
    (void)memset(req.rest, 0, sizeof(req.rest));
    {
        char line[HS_CTL_ARG_MAX + 40];

        (void)memset(line, 'v', sizeof(line) - 1);
        line[sizeof(line) - 1] = '\0';
        memmove(line, "setenv ", 7);
        HS_EQ_ERR(parse(line, &req), ENOSPC);
    }
}

static void test_signal_numbers(void)
{
    HS_EQ_I64(hs_ctl_signal_number("TERM"), 15);
    HS_EQ_I64(hs_ctl_signal_number("SIGTERM"), 15);
    HS_EQ_I64(hs_ctl_signal_number("term"), 15);
    HS_EQ_I64(hs_ctl_signal_number("KILL"), 9);
    HS_EQ_I64(hs_ctl_signal_number("9"), 9);
    HS_EQ_I64(hs_ctl_signal_number("HUP"), 1);

    /* Zero is "no signal": a typo must not be sent as signal 0 (which a
     * running process would interpret as a liveness probe). */
    HS_EQ_I64(hs_ctl_signal_number("NOSUCH"), 0);
    HS_EQ_I64(hs_ctl_signal_number("0"), 0);
    HS_EQ_I64(hs_ctl_signal_number("65"), 0);
    HS_EQ_I64(hs_ctl_signal_number(""), 0);
    HS_EQ_I64(hs_ctl_signal_number(NULL), 0);
    HS_EQ_I64(hs_ctl_signal_number("SEGV"), 0); /* an accident, not a request */
}

static void test_rejects(void)
{
    struct hs_ctl_request req;
    char longname[HS_CTL_ARG_MAX + 4];

    HS_EQ_ERR(parse("", &req), EINVAL);
    HS_EQ_ERR(parse("   ", &req), EINVAL);
    HS_EQ_ERR(parse("frobnicate", &req), EPROTO);
    HS_EQ_ERR(parse("start", &req), EINVAL);      /* needs a unit */
    HS_EQ_ERR(parse("list extra", &req), EINVAL); /* takes none */
    HS_EQ_ERR(parse("9", &req), EINVAL);          /* id, then nothing */

    (void)memset(longname, 'x', sizeof(longname) - 1);
    longname[sizeof(longname) - 1] = '\0';
    HS_EQ_ERR(parse(longname, &req), EPROTO); /* unknown verb, first of all */
}

static void test_name_too_long(void)
{
    struct hs_ctl_request req;
    char line[HS_CTL_ARG_MAX + 32];
    char name[HS_CTL_ARG_MAX + 8];

    /* One byte more than the field can hold. */
    (void)memset(name, 'a', sizeof(name) - 1);
    name[sizeof(name) - 1] = '\0';
    (void)snprintf(line, sizeof(line), "status %s", name);
    HS_EQ_ERR(parse(line, &req), ENOSPC);
}

static void test_explicit_length(void)
{
    struct hs_ctl_request req;
    const char buf[] = "list\nstatus foo";

    /* The parser must stop at `len`, not at the first NUL it can find. */
    HS_EQ_ERR(hs_ctl_parse(buf, 4, &req, NULL, 0), 0);
    HS_EQ_I64(req.verb, HS_CTL_LIST);
}

static void test_replies(void)
{
    char buf[64];
    int n;

    n = hs_ctl_reply_hello(buf, sizeof(buf));
    HS_CHECK(n > 0);
    HS_EQ_STR(buf, "OK 1\n");

    n = hs_ctl_reply_done(buf, sizeof(buf), 7, "ok");
    HS_CHECK(n > 0);
    HS_EQ_STR(buf, "DONE 7 ok\n");

    n = hs_ctl_reply_failed(buf, sizeof(buf), 0, "no such unit");
    HS_CHECK(n > 0);
    HS_EQ_STR(buf, "FAILED 0 no such unit\n");

    /* A payload that does not fit is refused, never silently cut: a client
     * reading half a line would act on half an answer. */
    HS_EQ_ERR(hs_ctl_reply_done(buf, 8, 7, "ok"), ENOSPC);
    HS_EQ_ERR(hs_ctl_reply_done(buf, 10, 7, "ok"), ENOSPC);
}

static void test_verb_names(void)
{
    HS_EQ_STR(hs_ctl_verb_name(HS_CTL_LIST), "list");
    HS_EQ_STR(hs_ctl_verb_name(HS_CTL_STATUS), "status");
    HS_EQ_STR(hs_ctl_verb_name(HS_CTL_HELLO), "HELMSMAN");
    HS_EQ_STR(hs_ctl_verb_name(HS_CTL_UNKNOWN), "?");
    HS_CHECK(hs_ctl_verb_needs_arg(HS_CTL_START));
    HS_CHECK(!hs_ctl_verb_needs_arg(HS_CTL_LIST));
    HS_CHECK(!hs_ctl_verb_needs_arg(HS_CTL_UNKNOWN));
}

int main(int argc, char **argv)
{
    static const struct hs_test_case cases[] = {
        { "hello", test_hello },
        { "commands", test_commands },
        { "two-fields", test_two_fields },
        { "signal-numbers", test_signal_numbers },
        { "rejects", test_rejects },
        { "name-too-long", test_name_too_long },
        { "explicit-length", test_explicit_length },
        { "replies", test_replies },
        { "verb-names", test_verb_names },
    };

    return hs_test_run(cases, HS_ARRAY_LEN(cases), argc, argv);
}
