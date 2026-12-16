/*
 * The state machine, cell by cell.
 *
 * The matrix below is the specification. Every one of the 40 (state, event)
 * pairs is listed, including the illegal ones, so "this event cannot arrive
 * here" is an assertion rather than an assumption.
 */
#include "helmsman/compat.h"
#include "helmsman/service.h"
#include "helmsman/unit.h"

#include "framework/hs_test.h"

#include <errno.h>
#include <signal.h>

struct cell {
    enum hs_svc_state from;
    enum hs_svc_event ev;
    int rc;
    enum hs_svc_state to;
};

static const struct cell matrix[] = {
    /* stopped */
    { HS_SVC_STOPPED, HS_EV_START, 0, HS_SVC_STARTING },
    { HS_SVC_STOPPED, HS_EV_STARTED, -EPERM, HS_SVC_STOPPED },
    { HS_SVC_STOPPED, HS_EV_START_FAILED, -EPERM, HS_SVC_STOPPED },
    { HS_SVC_STOPPED, HS_EV_START_ABORTED, -EPERM, HS_SVC_STOPPED },
    { HS_SVC_STOPPED, HS_EV_EXIT, -EPERM, HS_SVC_STOPPED },
    { HS_SVC_STOPPED, HS_EV_STOP, 0, HS_SVC_STOPPED }, /* no-op */
    { HS_SVC_STOPPED, HS_EV_STOPPED, -EPERM, HS_SVC_STOPPED },
    { HS_SVC_STOPPED, HS_EV_START_TIMEOUT, -EPERM, HS_SVC_STOPPED },
    { HS_SVC_STOPPED, HS_EV_STOP_TIMEOUT, -EPERM, HS_SVC_STOPPED },
    { HS_SVC_STOPPED, HS_EV_DEP_FAILED, 0, HS_SVC_STOPPED }, /* records the reason */
    { HS_SVC_STOPPED, HS_EV_WATCHDOG, -EPERM, HS_SVC_STOPPED },

    /* starting */
    { HS_SVC_STARTING, HS_EV_START, -EALREADY, HS_SVC_STARTING }, /* already on the way up */
    { HS_SVC_STARTING, HS_EV_STARTED, 0, HS_SVC_STARTED },
    { HS_SVC_STARTING, HS_EV_START_FAILED, 0, HS_SVC_STOPPED },
    { HS_SVC_STARTING, HS_EV_START_ABORTED, 0, HS_SVC_STOPPED },
    { HS_SVC_STARTING, HS_EV_EXIT, 0, HS_SVC_STOPPED },
    { HS_SVC_STARTING, HS_EV_STOP, 0, HS_SVC_STOPPING },
    { HS_SVC_STARTING, HS_EV_STOPPED, 0, HS_SVC_STOPPED },
    { HS_SVC_STARTING, HS_EV_START_TIMEOUT, 0, HS_SVC_STOPPED },
    { HS_SVC_STARTING, HS_EV_STOP_TIMEOUT, -EPERM, HS_SVC_STARTING },
    { HS_SVC_STARTING, HS_EV_DEP_FAILED, 0, HS_SVC_STOPPED },
    { HS_SVC_STARTING, HS_EV_WATCHDOG, -EPERM, HS_SVC_STARTING },

    /* started */
    { HS_SVC_STARTED, HS_EV_START, -EALREADY, HS_SVC_STARTED }, /* idempotent */
    { HS_SVC_STARTED, HS_EV_STARTED, -EALREADY, HS_SVC_STARTED }, /* READY=1 twice */
    { HS_SVC_STARTED, HS_EV_START_FAILED, -EPERM, HS_SVC_STARTED },
    { HS_SVC_STARTED, HS_EV_START_ABORTED, -EPERM, HS_SVC_STARTED },
    { HS_SVC_STARTED, HS_EV_EXIT, 0, HS_SVC_STOPPED },
    { HS_SVC_STARTED, HS_EV_STOP, 0, HS_SVC_STOPPING },
    { HS_SVC_STARTED, HS_EV_STOPPED, -EPERM, HS_SVC_STARTED },
    { HS_SVC_STARTED, HS_EV_START_TIMEOUT, -EPERM, HS_SVC_STARTED },
    { HS_SVC_STARTED, HS_EV_STOP_TIMEOUT, -EPERM, HS_SVC_STARTED },
    { HS_SVC_STARTED, HS_EV_DEP_FAILED, 0, HS_SVC_STOPPING },
    { HS_SVC_STARTED, HS_EV_WATCHDOG, 0, HS_SVC_STOPPING },

    /* stopping */
    { HS_SVC_STOPPING, HS_EV_START, -EBUSY, HS_SVC_STOPPING },
    { HS_SVC_STOPPING, HS_EV_STARTED, -EPERM, HS_SVC_STOPPING },
    { HS_SVC_STOPPING, HS_EV_START_FAILED, -EPERM, HS_SVC_STOPPING },
    { HS_SVC_STOPPING, HS_EV_START_ABORTED, -EPERM, HS_SVC_STOPPING },
    { HS_SVC_STOPPING, HS_EV_EXIT, 0, HS_SVC_STOPPED },
    { HS_SVC_STOPPING, HS_EV_STOP, 0, HS_SVC_STOPPING }, /* no-op */
    { HS_SVC_STOPPING, HS_EV_STOPPED, 0, HS_SVC_STOPPED },
    { HS_SVC_STOPPING, HS_EV_START_TIMEOUT, -EPERM, HS_SVC_STOPPING },
    { HS_SVC_STOPPING, HS_EV_STOP_TIMEOUT, 0, HS_SVC_STOPPING },
    { HS_SVC_STOPPING, HS_EV_DEP_FAILED, -EPERM, HS_SVC_STOPPING },
    { HS_SVC_STOPPING, HS_EV_WATCHDOG, -EPERM, HS_SVC_STOPPING },
};

static void test_matrix(void)
{
    const struct hs_svc_status ok_exit = { 0, 0 };
    size_t i;

    for (i = 0; i < HS_ARRAY_LEN(matrix); i++) {
        struct hs_svc_runtime rt;
        int rc;

        hs_svc_runtime_init(&rt);
        rt.state = matrix[i].from;
        rc = hs_state_apply(&rt, matrix[i].ev, &ok_exit);
        HS_CHECK_MSG(rc == matrix[i].rc,
                     "cell %zu: from=%s ev=%d rc=%d want %d", i,
                     hs_state_name(matrix[i].from), (int)matrix[i].ev, rc,
                     matrix[i].rc);
        HS_CHECK_MSG(rt.state == matrix[i].to,
                     "cell %zu: from=%s ev=%d ended in %s, want %s", i,
                     hs_state_name(matrix[i].from), (int)matrix[i].ev,
                     hs_state_name(rt.state), hs_state_name(matrix[i].to));
    }
}

static void test_reasons(void)
{
    struct hs_svc_runtime rt;
    const struct hs_svc_status clean = { 0, 0 };
    const struct hs_svc_status bad = { 3, 0 };
    const struct hs_svc_status killed = { -1, SIGKILL };

    /* exit 0 is a normal stop, not a failure */
    hs_svc_runtime_init(&rt);
    (void)hs_state_apply(&rt, HS_EV_START, NULL);
    (void)hs_state_apply(&rt, HS_EV_STARTED, NULL);
    (void)hs_state_apply(&rt, HS_EV_EXIT, &clean);
    HS_EQ_I64(rt.reason, HS_STOP_NORMAL);
    HS_CHECK(!hs_state_is_failed(&rt));

    /* exit 3 is a failure */
    hs_svc_runtime_init(&rt);
    (void)hs_state_apply(&rt, HS_EV_START, NULL);
    (void)hs_state_apply(&rt, HS_EV_STARTED, NULL);
    (void)hs_state_apply(&rt, HS_EV_EXIT, &bad);
    HS_EQ_I64(rt.reason, HS_STOP_SIGNALED);
    HS_CHECK(hs_state_is_failed(&rt));
    HS_EQ_I64(rt.last.exit_code, 3);

    /* death by signal is not a normal stop even with exit code 0 */
    hs_svc_runtime_init(&rt);
    (void)hs_state_apply(&rt, HS_EV_START, NULL);
    (void)hs_state_apply(&rt, HS_EV_STARTED, NULL);
    (void)hs_state_apply(&rt, HS_EV_EXIT, &killed);
    HS_EQ_I64(rt.reason, HS_STOP_TERMSIGNAL);
    HS_CHECK(hs_state_is_failed(&rt));

    /* A watchdog kill is recorded as the watchdog's, not as the SIGABRT it
     * happens to be: the reason has to say why we sent the signal. */
    hs_svc_runtime_init(&rt);
    (void)hs_state_apply(&rt, HS_EV_START, NULL);
    (void)hs_state_apply(&rt, HS_EV_STARTED, NULL);
    HS_EQ_I64(hs_state_apply(&rt, HS_EV_WATCHDOG, NULL), 0);
    HS_CHECK(rt.watchdog_fired);
    HS_EQ_I64(rt.state, HS_SVC_STOPPING);
    (void)hs_state_apply(&rt, HS_EV_EXIT, &killed);
    HS_EQ_I64(rt.reason, HS_STOP_WATCHDOG);
    HS_CHECK(hs_state_is_failed(&rt));
    HS_EQ_STR(hs_stop_reason_name(rt.reason), "watchdog");
    HS_CHECK(!rt.watchdog_fired);

    /* exec failure */
    hs_svc_runtime_init(&rt);
    (void)hs_state_apply(&rt, HS_EV_START, NULL);
    (void)hs_state_apply(&rt, HS_EV_START_FAILED, NULL);
    HS_EQ_I64(rt.reason, HS_STOP_EXECFAILED);
    HS_CHECK(hs_state_is_failed(&rt));

    /* A start that never reached a process is not an exec failure: a mount
     * has no exec, and neither does a socket whose bind(2) was refused. The
     * word is its own, and it still counts as a failure. */
    hs_svc_runtime_init(&rt);
    (void)hs_state_apply(&rt, HS_EV_START, NULL);
    (void)hs_state_apply(&rt, HS_EV_START_ABORTED, NULL);
    HS_EQ_I64(rt.reason, HS_STOP_STARTFAILED);
    HS_EQ_STR(hs_stop_reason_name(rt.reason), "start-failed");
    HS_CHECK(hs_state_is_failed(&rt));

    /* A failed preparation that exited has a number, and `status` shows it:
     * exec-failed without the code is a sentence with the reason cut off. */
    {
        struct hs_svc_status pre = { 3, 0 };

        hs_svc_runtime_init(&rt);
        (void)hs_state_apply(&rt, HS_EV_START, NULL);
        (void)hs_state_apply(&rt, HS_EV_START_FAILED, &pre);
        HS_EQ_I64(rt.reason, HS_STOP_EXECFAILED);
        HS_EQ_I64(rt.last.exit_code, 3);
        HS_EQ_I64(rt.last.term_signal, 0);
    }

    /* an ignored SIGTERM escalates and is reported as timed out */
    hs_svc_runtime_init(&rt);
    (void)hs_state_apply(&rt, HS_EV_START, NULL);
    (void)hs_state_apply(&rt, HS_EV_STARTED, NULL);
    (void)hs_state_apply(&rt, HS_EV_STOP, NULL);
    HS_EQ_I64(hs_state_apply(&rt, HS_EV_STOP_TIMEOUT, NULL), 0);
    HS_CHECK(rt.stop_escalated);
    (void)hs_state_apply(&rt, HS_EV_STOPPED, &killed);
    HS_EQ_I64(rt.reason, HS_STOP_TIMEDOUT);
    HS_CHECK(hs_state_is_failed(&rt));

    /* stopping on request, obeyed, is not a failure */
    hs_svc_runtime_init(&rt);
    (void)hs_state_apply(&rt, HS_EV_START, NULL);
    (void)hs_state_apply(&rt, HS_EV_STARTED, NULL);
    (void)hs_state_apply(&rt, HS_EV_STOP, NULL);
    (void)hs_state_apply(&rt, HS_EV_STOPPED, &clean);
    HS_EQ_I64(rt.reason, HS_STOP_TERMREQUEST);
    HS_CHECK(!hs_state_is_failed(&rt));
}

static void test_restart_decisions(void)
{
    struct hs_service_config cfg;
    struct hs_svc_runtime rt;
    const struct hs_svc_status bad = { 1, 0 };
    const struct hs_svc_status clean = { 0, 0 };

    hs_service_config_init(&cfg);
    cfg.restart = HS_RESTART_NO;
    hs_svc_runtime_init(&rt);
    HS_EQ_I64(hs_state_restart_decision(&rt, &cfg), HS_RESTART_NONE);

    cfg.restart = HS_RESTART_ALWAYS;
    HS_EQ_I64(hs_state_restart_decision(&rt, &cfg), HS_RESTART_NOW);

    cfg.restart = HS_RESTART_ON_FAILURE;
    HS_EQ_I64(hs_state_restart_decision(&rt, &cfg), HS_RESTART_NONE);

    (void)hs_state_apply(&rt, HS_EV_START, NULL);
    (void)hs_state_apply(&rt, HS_EV_STARTED, NULL);
    (void)hs_state_apply(&rt, HS_EV_EXIT, &bad);
    HS_EQ_I64(hs_state_restart_decision(&rt, &cfg), HS_RESTART_NOW);

    /* limit reached: give up instead of looping forever */
    rt.restarts = 3;
    cfg.restart_limit = 3;
    HS_EQ_I64(hs_state_restart_decision(&rt, &cfg), HS_RESTART_GIVE_UP);

    /* -1 means unlimited */
    cfg.restart_limit = -1;
    HS_EQ_I64(hs_state_restart_decision(&rt, &cfg), HS_RESTART_NOW);

    /* a clean exit does not restart under on-failure, even with -1 */
    hs_svc_runtime_init(&rt);
    rt.restarts = 5;
    (void)hs_state_apply(&rt, HS_EV_START, NULL);
    (void)hs_state_apply(&rt, HS_EV_STARTED, NULL);
    (void)hs_state_apply(&rt, HS_EV_EXIT, &clean);
    HS_EQ_I64(hs_state_restart_decision(&rt, &cfg), HS_RESTART_NONE);

    /* a service that is not stopped yet never restarts */
    (void)hs_state_apply(&rt, HS_EV_START, NULL);
    HS_EQ_I64(hs_state_restart_decision(&rt, &cfg), HS_RESTART_NONE);

    hs_service_config_free(&cfg);
}

static void test_illegal_leaves_state_untouched(void)
{
    struct hs_svc_runtime rt;
    struct hs_svc_runtime before;

    hs_svc_runtime_init(&rt);
    rt.state = HS_SVC_STARTED;
    rt.reason = HS_STOP_NORMAL;
    before = rt;

    /* A repeated READY=1 is inert but legal now (-EALREADY), so the case that
     * proves "refused and nothing moved" uses an event that stays illegal. */
    HS_EQ_I64(hs_state_apply(&rt, HS_EV_START_FAILED, NULL), -EPERM);
    HS_CHECK(rt.state == before.state);
    HS_CHECK(rt.reason == before.reason);
    HS_EQ_I64(rt.last.exit_code, before.last.exit_code);
}

/* The four states under the name each kind publishes them by. A .mount unit is
 * a file system coming up or going away, so "started" would name the wrong
 * thing twice; every other kind keeps the table's words. */
static void test_unit_words(void)
{
    HS_EQ_STR(hs_unit_state_name(HS_UNIT_MOUNT, HS_SVC_STOPPED), "unmounted");
    HS_EQ_STR(hs_unit_state_name(HS_UNIT_MOUNT, HS_SVC_STARTING), "mounting");
    HS_EQ_STR(hs_unit_state_name(HS_UNIT_MOUNT, HS_SVC_STARTED), "mounted");
    HS_EQ_STR(hs_unit_state_name(HS_UNIT_MOUNT, HS_SVC_STOPPING), "unmounting");
    HS_EQ_STR(hs_unit_state_name(HS_UNIT_SERVICE, HS_SVC_STARTED), "started");
    HS_EQ_STR(hs_unit_state_name(HS_UNIT_SOCKET, HS_SVC_STOPPING), "stopping");
    HS_EQ_STR(hs_unit_state_name(HS_UNIT_TIMER, HS_SVC_STOPPED), "stopped");
}

int main(int argc, char **argv)
{
    static const struct hs_test_case cases[] = {
        { "matrix", test_matrix },
        { "reasons", test_reasons },
        { "restart-decisions", test_restart_decisions },
        { "illegal-is-inert", test_illegal_leaves_state_untouched },
        { "unit-words", test_unit_words },
    };

    return hs_test_run(cases, HS_ARRAY_LEN(cases), argc, argv);
}
