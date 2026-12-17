/*
 * The transition table. Every cell is either a transition, a documented no-op
 * or an error; test-state.c walks all 4 x 11 cells against this file's
 * behaviour, so a change here that nobody intended fails the build.
 */
#include "helmsman/compat.h"
#include "helmsman/service.h"

#include <errno.h>
#include <string.h>

void hs_svc_runtime_init(struct hs_svc_runtime *rt)
{
    memset(rt, 0, sizeof(*rt));
    rt->state = HS_SVC_STOPPED;
    rt->reason = HS_STOP_UNKNOWN;
    rt->stop_cause = HS_STOP_CAUSE_NONE;
    rt->last.exit_code = -1;
}

const char *hs_state_name(enum hs_svc_state state)
{
    switch (state) {
    case HS_SVC_STOPPED:
        return "stopped";
    case HS_SVC_STARTING:
        return "starting";
    case HS_SVC_STARTED:
        return "started";
    case HS_SVC_STOPPING:
        return "stopping";
    }
    return "?";
}

const char *hs_unit_state_name(enum hs_unit_kind kind, enum hs_svc_state state)
{
    if (kind != HS_UNIT_MOUNT)
        return hs_state_name(state);
    switch (state) {
    case HS_SVC_STOPPED:
        return "unmounted";
    case HS_SVC_STARTING:
        return "mounting";
    case HS_SVC_STARTED:
        return "mounted";
    case HS_SVC_STOPPING:
        return "unmounting";
    }
    return "?";
}

const char *hs_stop_reason_name(enum hs_stop_reason reason)
{
    switch (reason) {
    case HS_STOP_NORMAL:
        return "normal";
    case HS_STOP_DEPFAILED:
        return "dependency-failed";
    case HS_STOP_TERMSIGNAL:
        return "terminated-by-signal";
    case HS_STOP_TERMREQUEST:
        return "stop-requested";
    case HS_STOP_EXECFAILED:
        return "exec-failed";
    case HS_STOP_STARTFAILED:
        return "start-failed";
    case HS_STOP_TIMEDOUT:
        return "timed-out";
    case HS_STOP_SIGNALED:
        return "exited-nonzero";
    case HS_STOP_WATCHDOG:
        return "watchdog";
    case HS_STOP_UNKNOWN:
        return "unknown";
    }
    return "?";
}

static enum hs_stop_reason reason_from_status(const struct hs_svc_status *status)
{
    if (!status)
        return HS_STOP_UNKNOWN;
    if (status->term_signal != 0)
        return HS_STOP_TERMSIGNAL;
    if (status->exit_code == 0)
        return HS_STOP_NORMAL;
    return HS_STOP_SIGNALED;
}

static void enter_stopped(struct hs_svc_runtime *rt, enum hs_stop_reason reason,
                          const struct hs_svc_status *status)
{
    rt->state = HS_SVC_STOPPED;
    rt->reason = reason;
    rt->stop_cause = HS_STOP_CAUSE_NONE;
    if (status)
        rt->last = *status;
    else {
        rt->last.exit_code = -1;
        rt->last.term_signal = 0;
    }
}

int hs_state_apply(struct hs_svc_runtime *rt, enum hs_svc_event ev,
                   const struct hs_svc_status *status)
{
    switch (rt->state) {
    case HS_SVC_STOPPED:
        switch (ev) {
        case HS_EV_START:
            rt->state = HS_SVC_STARTING;
            rt->stop_cause = HS_STOP_CAUSE_NONE;
            rt->last.exit_code = -1;
            rt->last.term_signal = 0;
            rt->last.prevented = false;
            rt->last.forced = false;
            return 0;
        case HS_EV_STOP:
            return 0; /* stopping what is already stopped is not an error */
        case HS_EV_DEP_FAILED:
            /* Never started because a requirement failed: still stopped, but
             * now with a reason, so `status` can tell this apart from a
             * service that was simply never asked to run.
             *
             * Only a unit that has no reason yet may take this one. A service
             * that ran and failed has already answered the question `status`
             * asks; a dependency failing afterwards describes a start that did
             * not happen, and must not overwrite the sentence describing one
             * that did. */
            if (rt->reason == HS_STOP_UNKNOWN)
                rt->reason = HS_STOP_DEPFAILED;
            return 0;
        case HS_EV_STARTED:
        case HS_EV_START_FAILED:
        case HS_EV_START_ABORTED:
        case HS_EV_EXIT:
        case HS_EV_STOPPED:
        case HS_EV_START_TIMEOUT:
        case HS_EV_STOP_TIMEOUT:
        case HS_EV_WATCHDOG:
            return -EPERM;
        }
        return -EPERM;

    case HS_SVC_STARTING:
        switch (ev) {
        case HS_EV_STARTED:
            rt->state = HS_SVC_STARTED;
            return 0;
        case HS_EV_START_FAILED:
            /* The status is whatever the caller saw: an RunBefore= exit
             * code, or nothing when the fork itself failed. Dropping it would
             * leave `status` saying "exec-failed" with no number, while the
             * log has one. */
            enter_stopped(rt, HS_STOP_EXECFAILED, status);
            return 0;
        case HS_EV_START_ABORTED:
            /* The step before the process refused: a directory, a socket, a
             * mount. There is no process status to keep, and the word is
             * "start-failed" rather than "exec-failed", because nothing was
             * ever exec'd. */
            enter_stopped(rt, HS_STOP_STARTFAILED, status);
            return 0;
        case HS_EV_START_TIMEOUT:
            enter_stopped(rt, HS_STOP_TIMEDOUT, NULL);
            return 0;
        case HS_EV_EXIT:
            enter_stopped(rt, reason_from_status(status), status);
            return 0;
        case HS_EV_STOP:
            rt->state = HS_SVC_STOPPING;
            return 0;
        case HS_EV_DEP_FAILED:
            enter_stopped(rt, HS_STOP_DEPFAILED, NULL);
            return 0;
        case HS_EV_STOPPED:
            enter_stopped(rt, HS_STOP_TERMREQUEST, status);
            return 0;
        case HS_EV_START:
            /* Already on the way up. A second request asks for a state we are
             * already heading to, so there is nothing to do -- -EALREADY says
             * that, where -EPERM would say "you may not", which is not true
             * and turns an idempotent call into a logged error. */
            return -EALREADY;
        case HS_EV_STOP_TIMEOUT:
        case HS_EV_WATCHDOG:
            return -EPERM;
        }
        return -EPERM;

    case HS_SVC_STARTED:
        switch (ev) {
        case HS_EV_EXIT:
            enter_stopped(rt, reason_from_status(status), status);
            return 0;
        case HS_EV_WATCHDOG:
            /* Not a stop request: the unit is being ended because it stopped
             * answering. The cause survives to the exit so the reason is
             * recorded as the watchdog's, not as a signal's. */
            rt->stop_cause = HS_STOP_CAUSE_WATCHDOG;
            rt->state = HS_SVC_STOPPING;
            return 0;
        case HS_EV_STOP:
            rt->stop_cause = HS_STOP_CAUSE_REQUEST;
            rt->state = HS_SVC_STOPPING;
            return 0;
        case HS_EV_DEP_FAILED:
            rt->stop_cause = HS_STOP_CAUSE_DEPFAILED;
            rt->state = HS_SVC_STOPPING;
            return 0;
        case HS_EV_START:
        case HS_EV_STARTED:
            /* Two ways of asking for the state the unit is already in: start
             * it again, or say READY=1 a second time. A daemon that notifies
             * twice is not making an error, and neither is a caller that
             * starts what is already running, so neither may be answered with
             * -EPERM. The same rule as STOP on a stopped unit. */
            return -EALREADY;
        case HS_EV_START_FAILED:
        case HS_EV_START_ABORTED:
        case HS_EV_STOPPED:
        case HS_EV_START_TIMEOUT:
        case HS_EV_STOP_TIMEOUT:
            return -EPERM;
        }
        return -EPERM;

    case HS_SVC_STOPPING:
        switch (ev) {
        case HS_EV_STOPPED:
            /* One cause, one sentence. The step from "we asked" to "the
             * deadline passed" to "the watchdog did it" is a strength order,
             * and the strongest one that applies is the reason recorded. */
            enter_stopped(rt, rt->stop_cause == HS_STOP_CAUSE_WATCHDOG
                                  ? HS_STOP_WATCHDOG
                              : rt->stop_cause == HS_STOP_CAUSE_ESCALATED
                                  ? HS_STOP_TIMEDOUT
                                  : HS_STOP_TERMREQUEST,
                          status);
            return 0;
        case HS_EV_EXIT:
            /* It died on its own while we were stopping it: same reason it
             * would have had otherwise, plus the stop request is satisfied.
             * A watchdog kill is the exception: the signal is ours, and the
             * reason has to say why we sent it. */
            enter_stopped(rt, rt->stop_cause == HS_STOP_CAUSE_WATCHDOG
                                  ? HS_STOP_WATCHDOG
                                  : reason_from_status(status),
                          status);
            return 0;
        case HS_EV_STOP_TIMEOUT:
            /* SIGKILL goes out and the stop is overdue: one cause, not two
             * flags. A watchdog stop keeps its cause -- the escalation is how
             * the watchdog's stop was carried out, not a second reason. */
            if (rt->stop_cause != HS_STOP_CAUSE_WATCHDOG)
                rt->stop_cause = HS_STOP_CAUSE_ESCALATED;
            return 0;
        case HS_EV_STOP:
            return 0; /* already stopping */
        case HS_EV_START:
            return -EBUSY; /* the caller queues this; we cannot start mid-stop */
        case HS_EV_STARTED:
        case HS_EV_START_FAILED:
        case HS_EV_START_ABORTED:
        case HS_EV_START_TIMEOUT:
        case HS_EV_DEP_FAILED:
        case HS_EV_WATCHDOG:
            return -EPERM;
        }
        return -EPERM;
    }
    return -EPERM;
}

void hs_svc_clear_derived_failure(struct hs_svc_runtime *rt)
{
    if (rt && rt->state == HS_SVC_STOPPED && rt->reason == HS_STOP_DEPFAILED)
        rt->reason = HS_STOP_NORMAL;
}

bool hs_state_is_failed(const struct hs_svc_runtime *rt)
{
    if (rt->state != HS_SVC_STOPPED)
        return false;
    switch (rt->reason) {
    case HS_STOP_DEPFAILED:
    case HS_STOP_EXECFAILED:
    case HS_STOP_STARTFAILED:
    case HS_STOP_TIMEDOUT:
    case HS_STOP_SIGNALED:
    case HS_STOP_TERMSIGNAL:
    case HS_STOP_WATCHDOG:
        return true;
    case HS_STOP_NORMAL:
    case HS_STOP_TERMREQUEST:
    case HS_STOP_UNKNOWN:
        return false;
    }
    return false;
}

enum hs_restart_action hs_state_restart_decision(const struct hs_svc_runtime *rt,
                                                 const struct hs_service_config *cfg)
{
    bool failed;

    if (rt->state != HS_SVC_STOPPED)
        return HS_RESTART_NONE;
    /* We asked it to stop and it did. That is not a failure, and it is not a
     * reason to come back: systemd keeps the same rule in forbid_restart.
     * Without it Restart=always turns `stop` into `restart` one RestartSec
     * later, and a --once run with such a unit never settles. */
    if (rt->reason == HS_STOP_TERMREQUEST)
        return HS_RESTART_NONE;
    /* The unit named this end as final: coming back would undo what it just
     * did, and "on-failure" must not read a chosen end as a crash. */
    if (rt->last.prevented)
        return HS_RESTART_NONE;
    failed = hs_state_is_failed(rt);
    /* RestartForceExitStatus= says this end is not a resting place even when
     * it reads clean. It is not a stronger Restart=: `no` still means no, and
     * the give-up limit still applies, because a status that recurs on every
     * run is a crash loop whatever the unit called it. */
    if (rt->last.forced)
        failed = true;

    if (cfg->restart == HS_RESTART_NO)
        return HS_RESTART_NONE;
    if (cfg->restart == HS_RESTART_ON_FAILURE && !failed)
        return HS_RESTART_NONE;
    if (cfg->restart_limit >= 0 && rt->restarts >= (unsigned)cfg->restart_limit)
        return HS_RESTART_GIVE_UP;
    return HS_RESTART_NOW;
}
