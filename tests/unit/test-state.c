/*
 * The state machine, cell by cell.
 *
 * The matrix is the specification. Every legal and illegal (state, event) pair
 * is listed, and each row now pins four things: the answer, the state it lands
 * in, the reason it lands there with, and the three booleans that outlive a
 * transition. Rows repeat a pair on purpose -- `exit 3` and `exit SIGKILL` are
 * one cell answering differently, and the contract covers both answers.
 *
 * The extra columns are here because `reason` used to be checked only by the
 * hand-written sequences below. A cell could stop recording why a unit died and
 * the table would not notice: the row for `stopped` + `dependency-failed` even
 * says "records the reason" in a comment. A comment cannot fail; a column can.
 */
#include "helmsman/compat.h"
#include "helmsman/service.h"
#include "helmsman/unit.h"

#include "framework/hs_test.h"

#include <errno.h>
#include <signal.h>

/* The booleans a transition may leave behind. `preset` seeds them before the
 * event arrives; `flags` is what the cell must leave in place afterwards. */
#define F_WATCHDOG 1u
#define F_ESCALATED 2u
#define F_OVERDUE 4u
/* The two causes the machine only learned to keep when the three booleans
 * became one field: a stop the caller asked for, and one a failed requirement
 * asked for. Before, a cell ending in "stopping" from those two events could
 * assert nothing about why. */
#define F_REQUEST 8u
#define F_DEPFAILED 16u
#define F_KILLED 32u

struct cell {
    enum hs_svc_state from;
    enum hs_svc_event ev;
    int rc;
    enum hs_svc_state to;
    enum hs_stop_reason reason;
    const struct hs_svc_status *status;
    unsigned preset;
    unsigned flags;
};

static const struct hs_svc_status exit_ok = { 0 };
static const struct hs_svc_status exit_bad = { .exit_code = 3 };
static const struct hs_svc_status exit_signal = { .exit_code = -1, .term_signal = SIGKILL };

static const struct cell matrix[] = {
    /* stopped: only start and a failed requirement may arrive, and the second
     * leaves a reason that tells it apart from a unit nobody asked to run. */
    { HS_SVC_STOPPED, HS_EV_START, 0, HS_SVC_STARTING,
      HS_STOP_UNKNOWN, NULL, 0, 0 },
    { HS_SVC_STOPPED, HS_EV_STARTED, -EPERM, HS_SVC_STOPPED,
      HS_STOP_UNKNOWN, NULL, 0, 0 },
    { HS_SVC_STOPPED, HS_EV_START_FAILED, -EPERM, HS_SVC_STOPPED,
      HS_STOP_UNKNOWN, NULL, 0, 0 },
    { HS_SVC_STOPPED, HS_EV_START_ABORTED, -EPERM, HS_SVC_STOPPED,
      HS_STOP_UNKNOWN, NULL, 0, 0 },
    { HS_SVC_STOPPED, HS_EV_EXIT, -EPERM, HS_SVC_STOPPED,
      HS_STOP_UNKNOWN, &exit_ok, 0, 0 },
    { HS_SVC_STOPPED, HS_EV_STOP, 0, HS_SVC_STOPPED,
      HS_STOP_UNKNOWN, NULL, 0, 0 }, /* no-op */
    { HS_SVC_STOPPED, HS_EV_STOPPED, -EPERM, HS_SVC_STOPPED,
      HS_STOP_UNKNOWN, &exit_signal, 0, 0 },
    { HS_SVC_STOPPED, HS_EV_START_TIMEOUT, -EPERM, HS_SVC_STOPPED,
      HS_STOP_UNKNOWN, NULL, 0, 0 },
    { HS_SVC_STOPPED, HS_EV_STOP_TIMEOUT, -EPERM, HS_SVC_STOPPED,
      HS_STOP_UNKNOWN, NULL, 0, 0 },
    { HS_SVC_STOPPED, HS_EV_DEP_FAILED, 0, HS_SVC_STOPPED,
      HS_STOP_DEPFAILED, NULL, 0, 0 }, /* records the reason */
    { HS_SVC_STOPPED, HS_EV_WATCHDOG, -EPERM, HS_SVC_STOPPED,
      HS_STOP_UNKNOWN, NULL, 0, 0 },

    /* starting: every way of not making it up has its own word, and the two
     * that never reached a process are not "exec-failed". */
    { HS_SVC_STARTING, HS_EV_START, -EALREADY, HS_SVC_STARTING,
      HS_STOP_UNKNOWN, NULL, 0, 0 }, /* already on the way up */
    { HS_SVC_STARTING, HS_EV_STARTED, 0, HS_SVC_STARTED,
      HS_STOP_UNKNOWN, NULL, 0, 0 },
    { HS_SVC_STARTING, HS_EV_START_FAILED, 0, HS_SVC_STOPPED,
      HS_STOP_EXECFAILED, &exit_ok, 0, 0 },
    { HS_SVC_STARTING, HS_EV_START_ABORTED, 0, HS_SVC_STOPPED,
      HS_STOP_STARTFAILED, &exit_ok, 0, 0 },
    { HS_SVC_STARTING, HS_EV_EXIT, 0, HS_SVC_STOPPED,
      HS_STOP_NORMAL, &exit_ok, 0, 0 },
    { HS_SVC_STARTING, HS_EV_STOP, 0, HS_SVC_STOPPING,
      HS_STOP_UNKNOWN, NULL, 0, 0 },
    { HS_SVC_STARTING, HS_EV_STOPPED, 0, HS_SVC_STOPPED,
      HS_STOP_TERMREQUEST, &exit_signal, 0, 0 },
    { HS_SVC_STARTING, HS_EV_START_TIMEOUT, 0, HS_SVC_STOPPED,
      HS_STOP_TIMEDOUT, NULL, 0, 0 },
    { HS_SVC_STARTING, HS_EV_STOP_TIMEOUT, -EPERM, HS_SVC_STARTING,
      HS_STOP_UNKNOWN, NULL, 0, 0 },
    { HS_SVC_STARTING, HS_EV_DEP_FAILED, 0, HS_SVC_STOPPED,
      HS_STOP_DEPFAILED, NULL, 0, 0 },
    { HS_SVC_STARTING, HS_EV_WATCHDOG, -EPERM, HS_SVC_STARTING,
      HS_STOP_UNKNOWN, NULL, 0, 0 },

    /* started: idempotent for the two ways of asking for "running", and the
     * exit's reason comes from what the process reported. */
    { HS_SVC_STARTED, HS_EV_START, -EALREADY, HS_SVC_STARTED,
      HS_STOP_UNKNOWN, NULL, 0, 0 }, /* idempotent */
    { HS_SVC_STARTED, HS_EV_STARTED, -EALREADY, HS_SVC_STARTED,
      HS_STOP_UNKNOWN, NULL, 0, 0 }, /* READY=1 twice */
    { HS_SVC_STARTED, HS_EV_START_FAILED, -EPERM, HS_SVC_STARTED,
      HS_STOP_UNKNOWN, NULL, 0, 0 },
    { HS_SVC_STARTED, HS_EV_START_ABORTED, -EPERM, HS_SVC_STARTED,
      HS_STOP_UNKNOWN, NULL, 0, 0 },
    { HS_SVC_STARTED, HS_EV_EXIT, 0, HS_SVC_STOPPED,
      HS_STOP_NORMAL, &exit_ok, 0, 0 },
    { HS_SVC_STARTED, HS_EV_EXIT, 0, HS_SVC_STOPPED,
      HS_STOP_SIGNALED, &exit_bad, 0, 0 },
    { HS_SVC_STARTED, HS_EV_EXIT, 0, HS_SVC_STOPPED,
      HS_STOP_TERMSIGNAL, &exit_signal, 0, 0 },
    { HS_SVC_STARTED, HS_EV_STOP, 0, HS_SVC_STOPPING,
      HS_STOP_UNKNOWN, NULL, 0, F_REQUEST },
    { HS_SVC_STARTED, HS_EV_STOPPED, -EPERM, HS_SVC_STARTED,
      HS_STOP_UNKNOWN, &exit_signal, 0, 0 },
    { HS_SVC_STARTED, HS_EV_START_TIMEOUT, -EPERM, HS_SVC_STARTED,
      HS_STOP_UNKNOWN, NULL, 0, 0 },
    { HS_SVC_STARTED, HS_EV_STOP_TIMEOUT, -EPERM, HS_SVC_STARTED,
      HS_STOP_UNKNOWN, NULL, 0, 0 },
    { HS_SVC_STARTED, HS_EV_DEP_FAILED, 0, HS_SVC_STOPPING,
      HS_STOP_UNKNOWN, NULL, 0, F_DEPFAILED },
    { HS_SVC_STARTED, HS_EV_WATCHDOG, 0, HS_SVC_STOPPING,
      HS_STOP_UNKNOWN, NULL, 0, F_WATCHDOG },

    /* stopping: the reason is decided here, and the three booleans decide it:
     * the watchdog's kill is ours, an overdue stop is a timeout, and a stop we
     * asked for is neither a failure nor a signal. */
    { HS_SVC_STOPPING, HS_EV_START, -EBUSY, HS_SVC_STOPPING,
      HS_STOP_UNKNOWN, NULL, 0, 0 },
    { HS_SVC_STOPPING, HS_EV_STARTED, -EPERM, HS_SVC_STOPPING,
      HS_STOP_UNKNOWN, NULL, 0, 0 },
    { HS_SVC_STOPPING, HS_EV_START_FAILED, -EPERM, HS_SVC_STOPPING,
      HS_STOP_UNKNOWN, NULL, 0, 0 },
    { HS_SVC_STOPPING, HS_EV_START_ABORTED, -EPERM, HS_SVC_STOPPING,
      HS_STOP_UNKNOWN, NULL, 0, 0 },
    { HS_SVC_STOPPING, HS_EV_EXIT, 0, HS_SVC_STOPPED,
      HS_STOP_TERMSIGNAL, &exit_signal, 0, 0 },
    { HS_SVC_STOPPING, HS_EV_EXIT, 0, HS_SVC_STOPPED,
      HS_STOP_WATCHDOG, &exit_signal, F_WATCHDOG, 0 },
    { HS_SVC_STOPPING, HS_EV_STOP, 0, HS_SVC_STOPPING,
      HS_STOP_UNKNOWN, NULL, 0, 0 }, /* no-op */
    { HS_SVC_STOPPING, HS_EV_STOPPED, 0, HS_SVC_STOPPED,
      HS_STOP_TERMREQUEST, &exit_signal, 0, 0 },
    { HS_SVC_STOPPING, HS_EV_STOPPED, 0, HS_SVC_STOPPED,
      HS_STOP_TIMEDOUT, &exit_signal, F_OVERDUE, 0 },
    /* A kill the manager ordered is not a timeout: same dead process, and the
     * reason has to say who decided. */
    { HS_SVC_STOPPING, HS_EV_STOPPED, 0, HS_SVC_STOPPED,
      HS_STOP_TERMREQUEST, &exit_signal, F_KILLED, 0 },
    { HS_SVC_STOPPING, HS_EV_STOPPED, 0, HS_SVC_STOPPED,
      HS_STOP_WATCHDOG, &exit_signal, F_WATCHDOG | F_OVERDUE, 0 },
    { HS_SVC_STOPPING, HS_EV_START_TIMEOUT, -EPERM, HS_SVC_STOPPING,
      HS_STOP_UNKNOWN, NULL, 0, 0 },
    { HS_SVC_STOPPING, HS_EV_STOP_TIMEOUT, 0, HS_SVC_STOPPING,
      HS_STOP_UNKNOWN, NULL, 0, F_ESCALATED | F_OVERDUE },
    /* The SIGKILL that carries out a watchdog stop is the means, not a second
     * cause: the unit still died of not answering, and `status` has to say so
     * after the deadline passed. This cell is why the escalation keeps the
     * watchdog cause instead of overwriting it. */
    { HS_SVC_STOPPING, HS_EV_STOP_TIMEOUT, 0, HS_SVC_STOPPING,
      HS_STOP_UNKNOWN, NULL, F_WATCHDOG, F_WATCHDOG },
    { HS_SVC_STOPPING, HS_EV_DEP_FAILED, -EPERM, HS_SVC_STOPPING,
      HS_STOP_UNKNOWN, NULL, 0, 0 },
    { HS_SVC_STOPPING, HS_EV_WATCHDOG, -EPERM, HS_SVC_STOPPING,
      HS_STOP_UNKNOWN, NULL, 0, 0 },
};

/* The three preset bits name the three answers a stop can have; the runtime
 * keeps one cause instead of three booleans, so a cell is translated once
 * here instead of being asserted three times. Strongest wins, the same order
 * the machine uses: a watchdog stop keeps its cause even after the escalation
 * that carried it out. */
static enum hs_stop_cause cause_of(unsigned bits)
{
    if (bits & F_WATCHDOG)
        return HS_STOP_CAUSE_WATCHDOG;
    if (bits & (F_ESCALATED | F_OVERDUE))
        return HS_STOP_CAUSE_ESCALATED;
    if (bits & F_KILLED)
        return HS_STOP_CAUSE_KILLED;
    if (bits & F_REQUEST)
        return HS_STOP_CAUSE_REQUEST;
    if (bits & F_DEPFAILED)
        return HS_STOP_CAUSE_DEPFAILED;
    return HS_STOP_CAUSE_NONE;
}

static const char *cause_name(enum hs_stop_cause c)
{
    switch (c) {
    case HS_STOP_CAUSE_NONE:
        return "none";
    case HS_STOP_CAUSE_REQUEST:
        return "request";
    case HS_STOP_CAUSE_DEPFAILED:
        return "dep-failed";
    case HS_STOP_CAUSE_WATCHDOG:
        return "watchdog";
    case HS_STOP_CAUSE_ESCALATED:
        return "escalated";
    case HS_STOP_CAUSE_KILLED:
        return "killed";
    }
    return "?";
}

static void test_matrix(void)
{
    size_t i;

    for (i = 0; i < HS_ARRAY_LEN(matrix); i++) {
        const struct cell *c = &matrix[i];
        struct hs_svc_runtime rt;
        int rc;

        hs_svc_runtime_init(&rt);
        rt.state = c->from;
        rt.stop_cause = cause_of(c->preset);

        rc = hs_state_apply(&rt, c->ev, c->status);

        HS_CHECK_MSG(rc == c->rc, "cell %zu: from=%s ev=%d rc=%d want %d", i,
                     hs_state_name(c->from), (int)c->ev, rc, c->rc);
        HS_CHECK_MSG(rt.state == c->to,
                     "cell %zu: from=%s ev=%d ended in %s, want %s", i,
                     hs_state_name(c->from), (int)c->ev,
                     hs_state_name(rt.state), hs_state_name(c->to));
        HS_CHECK_MSG(rt.reason == c->reason,
                     "cell %zu: from=%s ev=%d reason=%s, want %s", i,
                     hs_state_name(c->from), (int)c->ev,
                     hs_stop_reason_name(rt.reason),
                     hs_stop_reason_name(c->reason));
        HS_CHECK_MSG(rt.stop_cause == cause_of(c->flags),
                     "cell %zu: from=%s ev=%d cause=%s, want %s", i,
                     hs_state_name(c->from), (int)c->ev,
                     cause_name(rt.stop_cause), cause_name(cause_of(c->flags)));
    }
}

static void test_reasons(void)
{
    struct hs_svc_runtime rt;
    const struct hs_svc_status clean = { 0 };
    const struct hs_svc_status bad = { .exit_code = 3 };
    const struct hs_svc_status killed = { .exit_code = -1,
                                        .term_signal = SIGKILL };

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
    HS_EQ_I64(rt.stop_cause, HS_STOP_CAUSE_WATCHDOG);
    HS_EQ_I64(rt.state, HS_SVC_STOPPING);
    (void)hs_state_apply(&rt, HS_EV_EXIT, &killed);
    HS_EQ_I64(rt.reason, HS_STOP_WATCHDOG);
    HS_CHECK(hs_state_is_failed(&rt));
    HS_EQ_STR(hs_stop_reason_name(rt.reason), "watchdog");
    HS_EQ_I64(rt.stop_cause, HS_STOP_CAUSE_NONE);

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
        struct hs_svc_status pre = { .exit_code = 3 };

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
    HS_EQ_I64(rt.stop_cause, HS_STOP_CAUSE_ESCALATED);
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

    /* A dependency failing after the unit already ran and failed must not
     * overwrite the reason: `status` owes the reader the sentence about what
     * this unit did, not one about a start that never happened. */
    hs_svc_runtime_init(&rt);
    (void)hs_state_apply(&rt, HS_EV_START, NULL);
    (void)hs_state_apply(&rt, HS_EV_START_FAILED, NULL);
    HS_EQ_I64(rt.reason, HS_STOP_EXECFAILED);
    HS_EQ_I64(hs_state_apply(&rt, HS_EV_DEP_FAILED, NULL), 0);
    HS_EQ_I64(rt.reason, HS_STOP_EXECFAILED);
    HS_CHECK(hs_state_is_failed(&rt));

    /* Having no reason yet is the one case a dependency may fill in: before
     * this event the unit had nothing to say for itself. */
    hs_svc_runtime_init(&rt);
    HS_EQ_I64(hs_state_apply(&rt, HS_EV_DEP_FAILED, NULL), 0);
    HS_EQ_I64(rt.reason, HS_STOP_DEPFAILED);
    HS_EQ_STR(hs_stop_reason_name(rt.reason), "dependency-failed");

    /* The three booleans are cleared by landing in stopped, not by the event
     * that reports it: a unit that escalates and then exits has neither flag
     * left, so the next stop starts from a clean slate. */
    hs_svc_runtime_init(&rt);
    (void)hs_state_apply(&rt, HS_EV_START, NULL);
    (void)hs_state_apply(&rt, HS_EV_STARTED, NULL);
    (void)hs_state_apply(&rt, HS_EV_STOP, NULL);
    (void)hs_state_apply(&rt, HS_EV_STOP_TIMEOUT, NULL);
    (void)hs_state_apply(&rt, HS_EV_STOPPED, &killed);
    HS_EQ_I64(rt.stop_cause, HS_STOP_CAUSE_NONE);
}

static void test_restart_decisions(void)
{
    struct hs_service_config cfg;
    struct hs_svc_runtime rt;
    const struct hs_svc_status bad = { .exit_code = 1 };
    const struct hs_svc_status clean = { 0 };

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

    /* We asked it to stop and it did: not a failure, and not a reason to come
     * back -- otherwise Restart=always turns `stop` into a restart one
     * RestartSec= later. Every restart policy has to answer NONE here. */
    {
        static const enum hs_restart_policy policies[] = {
            HS_RESTART_NO,
            HS_RESTART_ALWAYS,
            HS_RESTART_ON_FAILURE,
        };
        size_t i;

        for (i = 0; i < HS_ARRAY_LEN(policies); i++) {
            hs_svc_runtime_init(&rt);
            cfg.restart = policies[i];
            cfg.restart_limit = -1;
            (void)hs_state_apply(&rt, HS_EV_START, NULL);
            (void)hs_state_apply(&rt, HS_EV_STARTED, NULL);
            (void)hs_state_apply(&rt, HS_EV_STOP, NULL);
            (void)hs_state_apply(&rt, HS_EV_STOPPED, &clean);
            HS_EQ_I64(rt.reason, HS_STOP_TERMREQUEST);
            HS_EQ_I64(hs_state_restart_decision(&rt, &cfg), HS_RESTART_NONE);
        }
    }

    /* The unit named this end as final: `Restart=` must not undo it. */
    {
        hs_svc_runtime_init(&rt);
        cfg.restart = HS_RESTART_ALWAYS;
        cfg.restart_limit = -1;
        (void)hs_state_apply(&rt, HS_EV_START, NULL);
        (void)hs_state_apply(&rt, HS_EV_STARTED, NULL);
        (void)hs_state_apply(&rt, HS_EV_EXIT, &bad);
        rt.last.prevented = true;
        HS_EQ_I64(hs_state_restart_decision(&rt, &cfg), HS_RESTART_NONE);
    }

    hs_service_config_free(&cfg);
}

static void test_illegal_leaves_state_untouched(void)
{
    struct hs_svc_runtime rt;
    struct hs_svc_runtime before;

    hs_svc_runtime_init(&rt);
    rt.state = HS_SVC_STARTED;
    rt.reason = HS_STOP_NORMAL;
    rt.stop_cause = HS_STOP_CAUSE_ESCALATED;
    before = rt;

    /* A repeated READY=1 is inert but legal now (-EALREADY), so the case that
     * proves "refused and nothing moved" uses an event that stays illegal. */
    HS_EQ_I64(hs_state_apply(&rt, HS_EV_START_FAILED, NULL), -EPERM);
    HS_CHECK(rt.state == before.state);
    HS_CHECK(rt.reason == before.reason);
    HS_EQ_I64(rt.last.exit_code, before.last.exit_code);
    HS_CHECK(rt.stop_cause == before.stop_cause);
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
