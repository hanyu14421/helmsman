/*
 * Control protocol parsing and formatting. No sockets: the wire format is the
 * thing worth pinning down, and it is also what the fuzzer drives.
 */
#include "helmsman/compat.h"
#include "helmsman/control.h"
#include "helmsman/event.h"
#include "helmsman/mount.h"
#include "helmsman/supervise.h"

#include "framework/hs_test.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>

static int parse(const char *text, struct hs_ctl_request *req)
{
    char err[96];

    return hs_ctl_parse(text, strlen(text), req, err, sizeof(err));
}

/* The line `status <unit>` answers with. Two shapes, because a file system is
 * not a process: it has no pid to signal and no restart count to read, and
 * printing -1 and 0 for them says "not running" in the wrong vocabulary. */
static void test_unit_line(void)
{
    struct hs_service svc;
    char line[256];

    memset(&svc, 0, sizeof(svc));
    (void)snprintf(svc.name, sizeof(svc.name), "%s", "app.service");
    svc.cfg.kind = HS_UNIT_SERVICE;
    svc.rt.state = HS_SVC_STARTED;
    svc.rt.reason = HS_STOP_NORMAL;
    svc.pid = 42;
    svc.rt.restarts = 3;
    hs_ctl_unit_line(&svc, "enabled", line, sizeof(line));
    HS_EQ_STR(line, "app.service started normal pid=42 restarts=3 install=enabled");
    /* A unit whose install state could not be read is "unknown", not an empty
     * field that reads as "not installed". */
    hs_ctl_unit_line(&svc, NULL, line, sizeof(line));
    HS_EQ_STR(line, "app.service started normal pid=42 restarts=3 install=unknown");

    memset(&svc, 0, sizeof(svc));
    (void)snprintf(svc.name, sizeof(svc.name), "%s", "tmp-x.mount");
    svc.cfg.kind = HS_UNIT_MOUNT;
    svc.rt.state = HS_SVC_STARTED;
    svc.mount_reason = HS_MOUNT_EPERM;
    hs_ctl_unit_line(&svc, "enabled", line, sizeof(line));
    HS_EQ_STR(line, "tmp-x.mount mounted eperm install=enabled");

    /* A failed mount is still "failed", and the reason says it was the kernel
     * saying no rather than a process dying. */
    svc.rt.state = HS_SVC_STOPPED;
    svc.rt.reason = HS_STOP_EXECFAILED;
    hs_ctl_unit_line(&svc, "enabled", line, sizeof(line));
    HS_EQ_STR(line, "tmp-x.mount failed eperm install=enabled");

    /* Description= is the one line of the unit file written for a person, and
     * nothing read it: the help text promised status would show it. It is
     * appended, so every field before it keeps its position, and a quote or a
     * tab inside it cannot break the line for a reader. */
    memset(&svc, 0, sizeof(svc));
    (void)snprintf(svc.name, sizeof(svc.name), "%s", "app.service");
    svc.cfg.kind = HS_UNIT_SERVICE;
    svc.rt.state = HS_SVC_STARTED;
    char desc[] = "The \"web\" front\tend";

    svc.cfg.description = desc;
    hs_ctl_unit_line(&svc, "enabled", line, sizeof(line));
    HS_EQ_STR(line, "app.service started normal pid=0 restarts=0 install=enabled "
                    "desc=\"The 'web' front end\"");

    /* A unit that is stopped because it is waiting says so: "stopped" alone
     * cannot tell an unmet gate from a conflict from a generation that is
     * still going down, and those are three different things to go and fix.
     * The field is appended only when there is something to say, so every
     * position before it is unchanged. */
    memset(&svc, 0, sizeof(svc));
    (void)snprintf(svc.name, sizeof(svc.name), "%s", "app.service");
    svc.cfg.kind = HS_UNIT_SERVICE;
    svc.rt.state = HS_SVC_STOPPED;
    svc.rt.reason = HS_STOP_NORMAL;
    svc.waiting_deps = true;
    hs_ctl_unit_line(&svc, "enabled", line, sizeof(line));
    HS_EQ_STR(line, "app.service stopped normal pid=0 restarts=0 install=enabled "
                    "wait=\"waiting for dependencies\"");

    /* A start queued behind a stop outranks the two graph reasons, and it is
     * the one the operator can only wait out. */
    svc.waiting_deps = false;
    svc.waiting_conflicts = true;
    svc.park.used = true;
    hs_ctl_unit_line(&svc, "enabled", line, sizeof(line));
    HS_EQ_STR(line, "app.service stopped normal pid=0 restarts=0 install=enabled "
                    "wait=\"waiting for a stop to finish\"");
}

/* One request, one reason. The three marks a start leaves -- queued behind a
 * stop, held by Conflicts=, parked on its gate -- used to be read one flag at a
 * time at the reply site, and everything that was not a conflict was called "a
 * dependency". Which is how a start refused behind a stop came back as "ok".
 * The precedence is the order the checks run in, so a state that somehow
 * carries two marks still answers with the first one that has to be fixed. */
static void test_wait_words(void)
{
    struct hs_service svc;

    memset(&svc, 0, sizeof(svc));
    HS_EQ_I64(hs_service_wait(&svc), HS_WAIT_NONE);
    HS_EQ_STR(hs_service_wait_word(HS_WAIT_NONE), "not waiting");

    svc.waiting_deps = true;
    HS_EQ_I64(hs_service_wait(&svc), HS_WAIT_DEPS);
    HS_EQ_STR(hs_service_wait_word(HS_WAIT_DEPS), "waiting for dependencies");

    svc.waiting_conflicts = true;
    HS_EQ_I64(hs_service_wait(&svc), HS_WAIT_CONFLICT);
    HS_EQ_STR(hs_service_wait_word(HS_WAIT_CONFLICT), "waiting for conflicts");

    /* A start queued behind a stop outranks both: the stop has to finish
     * before either of the other two can even be asked. */
    svc.park.used = true;
    HS_EQ_I64(hs_service_wait(&svc), HS_WAIT_STOP);
    HS_EQ_STR(hs_service_wait_word(HS_WAIT_STOP),
              "waiting for a stop to finish");

    /* And a NULL service is "nothing to say", not a crash: the reply path
     * builds the word from a service it may have failed to find. */
    HS_EQ_I64(hs_service_wait(NULL), HS_WAIT_NONE);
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

    /* The hyphen is part of the verb: the tokenizer splits on spaces. */
    HS_EQ_ERR(parse("list-sockets", &req), 0);
    HS_EQ_I64(req.verb, HS_CTL_LIST_SOCKETS);
    HS_EQ_ERR(parse("list-sockets echo", &req), EINVAL);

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

/* `status` is the one verb whose argument is optional: alone it asks about the
 * machine, with a name about a unit. "Optional" must mean exactly that --
 * absent is fine, two names is still a client bug. */
static void test_status_optional_arg(void)
{
    struct hs_ctl_request req;

    HS_EQ_ERR(parse("status", &req), 0);
    HS_EQ_I64(req.verb, HS_CTL_STATUS);
    HS_EQ_STR(req.arg, "");

    HS_EQ_ERR(parse("9 status", &req), 0);
    HS_EQ_I64(req.id, 9);
    HS_EQ_STR(req.arg, "");

    HS_EQ_ERR(parse("status sshd", &req), 0);
    HS_EQ_STR(req.arg, "sshd");

    HS_CHECK(parse("status sshd dbus", &req) < 0);
    /* The verbs that always needed a name still do. */
    HS_CHECK(parse("start", &req) < 0);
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

/* The two control verbs that came with the log and reload work: one takes a
 * unit and an optional count, the other takes nothing. */
static void test_reload_and_catlog(void)
{
    struct hs_ctl_request req;

    HS_EQ_ERR(parse("3 reload", &req), 0);
    HS_EQ_I64(req.verb, HS_CTL_RELOAD);
    HS_EQ_STR(req.arg, "");
    HS_EQ_STR(req.rest, "");
    HS_EQ_STR(hs_ctl_verb_name(HS_CTL_RELOAD), "reload");

    /* With a unit the same verb asks that unit to reload itself. */
    HS_EQ_ERR(parse("7 reload sshd.service", &req), 0);
    HS_EQ_I64(req.verb, HS_CTL_RELOAD);
    HS_EQ_STR(req.arg, "sshd.service");
    HS_EQ_ERR(parse("8 reload a b", &req), EINVAL);

    HS_EQ_ERR(parse("4 catlog sshd.service", &req), 0);
    HS_EQ_I64(req.verb, HS_CTL_CATLOG);
    HS_EQ_STR(req.arg, "sshd.service");
    HS_CHECK(hs_ctl_verb_needs_arg(HS_CTL_CATLOG));

    HS_EQ_ERR(parse("5 catlog sshd.service 2048", &req), 0);
    HS_EQ_STR(req.arg, "sshd.service");
    HS_EQ_STR(req.rest, "2048");

    HS_EQ_ERR(parse("6 catlog", &req), EINVAL);
}

/* A DATA chunk carries arbitrary bytes: the escape has to survive every one of
 * them and give back exactly what went in. */
static void test_escape_round_trip(void)
{
    char plain[64];
    char esc[256];
    char back[64];
    size_t i;
    size_t n;
    size_t m;

    /* Every byte value, in order: control characters, backslashes, spaces. */
    for (i = 0; i < sizeof(plain); i++)
        plain[i] = (char)(i * 3 + 1);
    n = hs_ctl_escape(esc, sizeof(esc), plain, sizeof(plain));
    HS_CHECK(n > sizeof(plain));
    /* One byte short of the buffer: the decode keeps a terminator. */
    m = hs_ctl_unescape(back, sizeof(back), esc, n);
    HS_EQ_U64(m, sizeof(plain) - 1);
    HS_CHECK(memcmp(back, plain, m) == 0);

    /* A space survives, so a chunk can hold one without confusing the client. */
    n = hs_ctl_escape(esc, sizeof(esc), "a b\nc", 5);
    HS_EQ_STR(esc, "a b\\nc");
    HS_EQ_U64(hs_ctl_unescape(back, sizeof(back), esc, n), 5);
    HS_CHECK(memcmp(back, "a b\nc", 5) == 0);
}

/* Bad input on the unescape side is refused by count, not by guess. */
static void test_escape_rejects(void)
{
    char out[16];

    HS_EQ_U64(hs_ctl_escape(out, 0, "x", 1), 0);
    HS_EQ_U64(hs_ctl_escape(out, sizeof(out), NULL, 3), 0);
    HS_EQ_U64(hs_ctl_escape(out, 2, "abc", 3), 0);

    /* A malformed escape is not a reason to lose bytes: the backslash is kept
     * and decoding continues, so a corrupt chunk still comes out whole. */
    HS_EQ_U64(hs_ctl_unescape(out, sizeof(out), "abc\\", 4), 4);
    HS_EQ_STR(out, "abc\\");
    HS_EQ_U64(hs_ctl_unescape(out, sizeof(out), "abc\\x4", 6), 6);
    HS_EQ_STR(out, "abc\\x4");
    HS_EQ_U64(hs_ctl_unescape(out, sizeof(out), "abc\\q", 5), 5);
    HS_EQ_STR(out, "abc\\q");
    HS_EQ_U64(hs_ctl_unescape(out, sizeof(out), "ab\\x41", 6), 3);
    HS_EQ_STR(out, "abA");
    /* Room for three bytes and a terminator, but not the fourth. */
    HS_EQ_U64(hs_ctl_unescape(out, 4, "abcdef", 6), 3);
    HS_EQ_STR(out, "abc");
}

static void test_data_reply(void)
{
    char buf[64];
    char esc[64];
    size_t n;
    int len;

    n = hs_ctl_escape(esc, sizeof(esc), "hi\nthere", 8);
    HS_CHECK(n > 0);
    len = hs_ctl_reply_data(buf, sizeof(buf), 9, esc);
    HS_CHECK(len > 0);
    HS_EQ_STR(buf, "DATA 9 hi\\nthere\n");

    HS_EQ_ERR(hs_ctl_reply_data(buf, 8, 9, "x"), ENOSPC);
}

/* "Takes an argument" and "cannot be sent alone" are two questions: `status`
 * and `reload` answer yes to the first and no to the second, and a caller that
 * conflates them concludes the parser is broken when it accepts `status`.
 * The fuzzer found exactly that: `status` with a trailing space parsed fine
 * while hs_ctl_verb_needs_arg() insisted an argument was missing. */
static void test_verb_optional_arg(void)
{
    struct hs_ctl_request req;

    HS_CHECK(hs_ctl_verb_needs_arg(HS_CTL_STATUS));
    HS_CHECK(hs_ctl_verb_arg_optional(HS_CTL_STATUS));
    HS_EQ_I64(parse("status", &req), 0);
    HS_EQ_I64(req.verb, HS_CTL_STATUS);
    HS_EQ_STR(req.arg, "");

    HS_CHECK(hs_ctl_verb_arg_optional(HS_CTL_RELOAD));

    /* And the second field has its own optionality: `catlog <unit>` needs no
     * count, `signal <unit>` without a signal is a refusal. */
    HS_CHECK(hs_ctl_verb_needs_rest(HS_CTL_CATLOG));
    HS_CHECK(hs_ctl_verb_rest_optional(HS_CTL_CATLOG));
    HS_EQ_I64(parse("catlog sshd.service", &req), 0);
    HS_EQ_STR(req.arg, "sshd.service");
    HS_EQ_STR(req.rest, "");
    HS_CHECK(hs_ctl_verb_needs_rest(HS_CTL_SIGNAL));
    HS_CHECK(!hs_ctl_verb_rest_optional(HS_CTL_SIGNAL));
    HS_EQ_ERR(parse("signal sshd.service", &req), EINVAL);

    HS_CHECK(hs_ctl_verb_needs_arg(HS_CTL_START));
    HS_CHECK(!hs_ctl_verb_arg_optional(HS_CTL_START));
    HS_CHECK(!hs_ctl_verb_arg_optional(HS_CTL_LIST));
    HS_CHECK(!hs_ctl_verb_arg_optional(HS_CTL_UNKNOWN));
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

/* `subscribe` takes no argument: it is about the connection, not a unit. */
static void test_subscribe(void)
{
    struct hs_ctl_request req;

    HS_EQ_I64(parse("subscribe", &req), 0);
    HS_CHECK(req.verb == HS_CTL_SUBSCRIBE);
    HS_CHECK(!hs_ctl_verb_needs_arg(HS_CTL_SUBSCRIBE));
    HS_EQ_I64(parse("unsubscribe", &req), 0);
    HS_CHECK(req.verb == HS_CTL_UNSUBSCRIBE);
    HS_EQ_STR(hs_ctl_verb_name(HS_CTL_SUBSCRIBE), "subscribe");
}

static void test_event_line(void)
{
    struct hs_event ev = {
        .kind = HS_EVENT_STATE,
        .unit = "web.service",
        .state = "failed",
        .reason = "exited-nonzero",
        .has_process = true,
        .exit_code = 3,
        .term_signal = 0,
    };
    char buf[HS_CTL_LINE_MAX];
    int n;

    n = hs_ctl_reply_event(buf, sizeof(buf), &ev);
    HS_CHECK(n > 0);
    HS_EQ_STR(buf, "EVENT web.service failed reason=exited-nonzero exit=3 signal=0\n");

    /* Every field is mandatory: a half-filled event would print "(null)". */
    HS_EQ_I64(hs_ctl_reply_event(buf, sizeof(buf), NULL), -ENOSPC);
    ev.unit = NULL;
    HS_EQ_I64(hs_ctl_reply_event(buf, sizeof(buf), &ev), -ENOSPC);
    ev.unit = "x";
    ev.state = NULL;
    HS_EQ_I64(hs_ctl_reply_event(buf, sizeof(buf), &ev), -ENOSPC);

    /* A .mount unit has no process: its line ends at the reason rather than
     * printing -1 and 0 about something that does not exist. */
    ev.unit = "srv-data.mount";
    ev.state = "mounted";
    ev.reason = "ok";
    ev.has_process = false;
    n = hs_ctl_reply_event(buf, sizeof(buf), &ev);
    HS_CHECK(n > 0);
    HS_EQ_STR(buf, "EVENT srv-data.mount mounted reason=ok\n");

    /* A buffer one byte short of the line is refused, not truncated. */
    ev.has_process = true;
    ev.state = "started";
    ev.reason = "normal";
    n = hs_ctl_reply_event(buf, 100, &ev);
    HS_CHECK(n > 0);
    HS_EQ_I64(hs_ctl_reply_event(buf, (size_t)n, &ev), -ENOSPC);
}

/*
 * The outgoing queue: whole replies only, compaction before giving up, and a
 * connection that really is full is told so instead of being half-written.
 */
static void test_out_queue(void)
{
    struct hs_ctl_out out;
    char big[64];

    hs_ctl_out_reset(&out);
    HS_EQ_U64(hs_ctl_out_pending(&out), 0);
    HS_CHECK(hs_ctl_out_append(&out, "abc", 3));
    HS_CHECK(hs_ctl_out_append(&out, "de", 2));
    HS_EQ_U64(hs_ctl_out_pending(&out), 5);
    HS_CHECK(memcmp(hs_ctl_out_data(&out), "abcde", 5) == 0);

    hs_ctl_out_consume(&out, 2);
    HS_EQ_U64(hs_ctl_out_pending(&out), 3);
    HS_CHECK(memcmp(hs_ctl_out_data(&out), "cde", 3) == 0);
    hs_ctl_out_consume(&out, 3);
    HS_EQ_U64(hs_ctl_out_pending(&out), 0);

    /* Fill with sent bytes plus a live tail, then force a compaction. */
    hs_ctl_out_reset(&out);
    (void)memset(big, 'x', sizeof(big));
    while (hs_ctl_out_pending(&out) < HS_CTL_OUT_MAX - 10) {
        if (!hs_ctl_out_append(&out, big, sizeof(big)))
            break;
    }
    hs_ctl_out_consume(&out, HS_CTL_OUT_MAX - 20);
    HS_EQ_U64(hs_ctl_out_pending(&out), 20);
    (void)memset(big, 'y', sizeof(big));
    HS_CHECK(hs_ctl_out_append(&out, big, sizeof(big)));
    HS_EQ_U64(hs_ctl_out_pending(&out), 20 + sizeof(big));

    /* An append that cannot fit anywhere is refused as a whole. The request
     * has to be backed by a buffer that large: handing it `big` and asking
     * for HS_CTL_OUT_MAX is a read past the end the moment the early return
     * stops being enough, and -O3 with LTO inlines far enough to say so
     * (`-Wstringop-overread`, which is right). */
    {
        static char too_much[HS_CTL_OUT_MAX];

        HS_CHECK(!hs_ctl_out_append(&out, too_much, HS_CTL_OUT_MAX));
    }
    HS_EQ_U64(hs_ctl_out_pending(&out), 20 + sizeof(big));
}

/* `list-jobs` is a verb and a word, not a table of its own: the verb parses
 * like `list` (no argument, hyphen inside the token) and the DONE line names
 * the empty answer differently, because an idle manager is not an empty disk. */
static void test_list_jobs(void)
{
    struct hs_ctl_request req;

    HS_EQ_ERR(parse("list-jobs", &req), 0);
    HS_EQ_I64(req.verb, HS_CTL_LIST_JOBS);
    HS_EQ_STR(req.arg, "");
    HS_EQ_ERR(parse("9 list-jobs", &req), 0);
    HS_EQ_I64(req.id, 9);
    HS_EQ_I64(req.verb, HS_CTL_LIST_JOBS);
    HS_EQ_ERR(parse("list-jobs data.service", &req), EINVAL);
    HS_EQ_STR(hs_ctl_verb_name(HS_CTL_LIST_JOBS), "list-jobs");
    HS_CHECK(!hs_ctl_verb_needs_arg(HS_CTL_LIST_JOBS));

    HS_EQ_STR(hs_ctl_list_done_word(false, 0), "none");
    HS_EQ_STR(hs_ctl_list_done_word(false, 3), "units listed");
    HS_EQ_STR(hs_ctl_list_done_word(true, 0), "no jobs");
    HS_EQ_STR(hs_ctl_list_done_word(true, 2), "jobs listed");
}

/* `list-done` is the sibling of `list-jobs` with the opposite tense: a verb
 * that takes one optionally-missing number. The parser says *that* a count may
 * be there; what counts as a count is the command's judgement (0 and 17 are
 * refused with a named bound, judged in `list-done.sh` against a live ring). */
static void test_list_done(void)
{
    struct hs_ctl_request req;

    HS_EQ_ERR(parse("list-done", &req), 0);
    HS_EQ_I64(req.verb, HS_CTL_LIST_DONE);
    HS_EQ_STR(req.arg, "");
    HS_EQ_ERR(parse("7 list-done 3", &req), 0);
    HS_EQ_I64(req.id, 7);
    HS_EQ_I64(req.verb, HS_CTL_LIST_DONE);
    HS_EQ_STR(req.arg, "3");
    /* The verb takes at most one field: a unit name has no place here, and
     * accepting one would let `list-done foo.service` look like a filter. */
    HS_EQ_ERR(parse("list-done 3 data.service", &req), EINVAL);
    HS_EQ_STR(hs_ctl_verb_name(HS_CTL_LIST_DONE), "list-done");
    HS_CHECK(hs_ctl_verb_needs_arg(HS_CTL_LIST_DONE));
    HS_CHECK(hs_ctl_verb_arg_optional(HS_CTL_LIST_DONE));
}

/* `cancel` takes a number that is not a unit name, so the verb parser cannot
 * judge it: it only says the argument is required, and the number is the
 * command's business. Both halves are pinned here so the split stays visible. */
static void test_cancel(void)
{
    struct hs_ctl_request req;

    HS_EQ_ERR(parse("cancel", &req), EINVAL);
    HS_EQ_ERR(parse("4 cancel 17", &req), 0);
    HS_EQ_I64(req.id, 4);
    HS_EQ_I64(req.verb, HS_CTL_CANCEL);
    HS_EQ_STR(req.arg, "17");
    HS_EQ_STR(hs_ctl_verb_name(HS_CTL_CANCEL), "cancel");
    HS_CHECK(hs_ctl_verb_needs_arg(HS_CTL_CANCEL));
}

int main(int argc, char **argv)
{
    static const struct hs_test_case cases[] = {
        { "hello", test_hello },
        { "unit-line", test_unit_line },
        { "wait-words", test_wait_words },
        { "list-jobs", test_list_jobs },
        { "list-done", test_list_done },
        { "cancel", test_cancel },
        { "commands", test_commands },
        { "status-optional-arg", test_status_optional_arg },
        { "two-fields", test_two_fields },
        { "signal-numbers", test_signal_numbers },
        { "rejects", test_rejects },
        { "name-too-long", test_name_too_long },
        { "explicit-length", test_explicit_length },
        { "replies", test_replies },
        { "reload-and-catlog", test_reload_and_catlog },
        { "escape-round-trip", test_escape_round_trip },
        { "escape-rejects", test_escape_rejects },
        { "data-reply", test_data_reply },
        { "verb-names", test_verb_names },
        { "verb-optional-arg", test_verb_optional_arg },
        { "subscribe", test_subscribe },
        { "event-line", test_event_line },
        { "out-queue", test_out_queue },
    };

    return hs_test_run(cases, HS_ARRAY_LEN(cases), argc, argv);
}
