/*
 * ExecReload=: the refusals, and the fact that the command's exit is a message.
 *
 * The interesting part of this feature is what it does *not* do: it does not
 * change the unit's state, and it does not touch the service's pid. Those are
 * cheap to assert here and they are what a reload must never cost you.
 */
#include "helmsman/service.h"
#include "helmsman/supervise.h"

#include "supervisor-internal.h"

#include "framework/hs_test.h"

#include <errno.h>
#include <string.h>


/* C23 makes string literals const, and the field is a mutable copy owner:
 * hand it an array we are allowed to point at. */
static char reload_true[] = "/bin/true";

static void prime(struct hs_supervisor *sup, struct hs_service *svc)
{
    memset(sup, 0, sizeof *sup);
    memset(svc, 0, sizeof *svc);
    svc->reload_pid = -1;
}

static void test_bad_args(void)
{
    struct hs_supervisor sup;
    struct hs_service svc;

    prime(&sup, &svc);
    HS_EQ_ERR(hs_supervisor_reload_unit(NULL, &svc), EINVAL);
    HS_EQ_ERR(hs_supervisor_reload_unit(&sup, NULL), EINVAL);
}

static void test_no_command(void)
{
    struct hs_supervisor sup;
    struct hs_service svc;

    prime(&sup, &svc);
    /* No ExecReload=: say so rather than guessing a signal is wanted. */
    HS_EQ_ERR(hs_supervisor_reload_unit(&sup, &svc), EOPNOTSUPP);
}

static void test_must_be_running(void)
{
    struct hs_supervisor sup;
    struct hs_service svc;

    prime(&sup, &svc);
    svc.cfg.exec_reload = reload_true;
    svc.rt.state = HS_SVC_STOPPED;
    /* Nothing to ask: a command run "instead" of a process is a start. */
    HS_EQ_ERR(hs_supervisor_reload_unit(&sup, &svc), EBUSY);
}

static void test_one_at_a_time(void)
{
    struct hs_supervisor sup;
    struct hs_service svc;

    prime(&sup, &svc);
    svc.cfg.exec_reload = reload_true;
    svc.rt.state = HS_SVC_STARTED;
    svc.reload_pid = 12345;
    HS_EQ_ERR(hs_supervisor_reload_unit(&sup, &svc), EALREADY);
}

static void test_exit_is_only_a_message(void)
{
    struct hs_service svc;

    memset(&svc, 0, sizeof svc);
    strcpy(svc.name, "web");
    svc.rt.state = HS_SVC_STARTED;
    svc.pid = 4242;

    /* Success: the service is the same service. */
    svc.reload_pid = 100;
    hs_reload_exit(&svc, 0);
    HS_EQ_I64(svc.reload_pid, -1);
    HS_EQ_I64(svc.pid, 4242);
    HS_CHECK(svc.rt.state == HS_SVC_STARTED);

    /* Non-zero: a message, not a verdict. */
    svc.reload_pid = 101;
    hs_reload_exit(&svc, 3 << 8);
    HS_EQ_I64(svc.reload_pid, -1);
    HS_EQ_I64(svc.pid, 4242);
    HS_CHECK(svc.rt.state == HS_SVC_STARTED);

    /* Killed by a signal. */
    svc.reload_pid = 102;
    hs_reload_exit(&svc, 9 /* WTERMSIG==9 */);
    HS_EQ_I64(svc.reload_pid, -1);
    HS_CHECK(svc.rt.state == HS_SVC_STARTED);
}

static void test_abandoned_is_quiet(void)
{
    struct hs_service svc;

    memset(&svc, 0, sizeof svc);
    strcpy(svc.name, "web");
    svc.rt.state = HS_SVC_STARTED;
    svc.pid = 4242;
    svc.reload_pid = 103;
    svc.reload_abandoned = true;

    /* Killed at shutdown by us: expected, not something to warn about. */
    hs_reload_exit(&svc, 9 /* WTERMSIG==9 */);
    HS_EQ_I64(svc.reload_pid, -1);
    HS_CHECK(!svc.reload_abandoned);
    HS_CHECK(svc.rt.state == HS_SVC_STARTED);
}

static const struct hs_test_case cases[] = {
    {"bad-args", test_bad_args},
    {"no-command", test_no_command},
    {"must-be-running", test_must_be_running},
    {"one-at-a-time", test_one_at_a_time},
    {"exit-is-a-message", test_exit_is_only_a_message},
    {"abandoned", test_abandoned_is_quiet},
};

int main(int argc, char **argv)
{
    return hs_test_run(cases, HS_ARRAY_LEN(cases), argc, argv);
}
