/*
 * WatchdogSec=: a started service has to keep saying so.
 *
 * systemd's watchdog is a condition of the readiness channel: the program
 * sends WATCHDOG=1 on $NOTIFY_SOCKET, and silence past the interval means the
 * program is wedged -- a deadlock or a loop that stopped serving while the
 * process still exists and the port is still open. Nothing else in this
 * manager can see that: the process is alive, so no exit arrives, and the
 * stop budget only starts when someone asks for a stop.
 *
 * The reaction is the one systemd uses: send SIGABRT (so a crash handler can
 * still run and the process can dump core), record the failure as the
 * watchdog's rather than as an unexplained signal, and leave the restart
 * policy to decide whether it comes back. A service with WatchdogSec= but no
 * Restart= stops, failed, exactly like a service that crashed.
 *
 * One timer per service, rearmed on every ping. The deadline is remembered as
 * "last ping + interval" instead of as a countdown, so a ping arriving late
 * still moves the whole window: the contract is "at least this often", not
 * "no later than".
 */
#include "helmsman/compat.h"
#include "helmsman/clock.h"
#include "helmsman/loop.h"
#include "helmsman/log.h"
#include "helmsman/service.h"
#include "helmsman/supervise.h"

#include <errno.h>
#include <signal.h>

#include "supervisor-internal.h"

/* The handle outlives a firing. A timer that fired has left the active queue
 * but is still allocated and still on the loop's list of every timer; only
 * hs_loop_timer_del() takes it off and frees it. Dropping the pointer here
 * would leak one of those per expiry -- and a service that keeps wedging and
 * restarting would leak one per restart. The handle is kept, rearmed when the
 * window is not over, and released by hs_service_watchdog_clear(). */
static int arm_at(struct hs_service *svc, uint64_t deadline)
{
    if (svc->watchdog)
        return hs_loop_timer_rearm(svc->watchdog, deadline);
    return hs_loop_timer_add(svc->sup->loop, deadline,
                             hs_service_watchdog_expire, svc, &svc->watchdog);
}

void hs_service_watchdog_expire(struct hs_loop *loop, void *user)
{
    struct hs_service *svc = user;
    uint64_t now = hs_clock_monotonic_msec();

    (void)loop;
    if (svc->cfg.watchdog_ms == 0 || svc->rt.state != HS_SVC_STARTED)
        return;
    if (now < svc->watchdog_last_ms + svc->cfg.watchdog_ms) {
        /* A conservative clock or an early wakeup: nothing has been missed
         * yet, so wait out the rest of the interval instead of firing. */
        if (arm_at(svc, svc->watchdog_last_ms + svc->cfg.watchdog_ms) != 0)
            hs_log(HS_LOG_ERR,
                   "service %s: cannot rearm the watchdog; it is unwatched",
                   svc->name);
        return;
    }
    hs_log(HS_LOG_ERR, "service %s: no WATCHDOG=1 for %llu ms, ending it",
           svc->name, (unsigned long long)svc->cfg.watchdog_ms);
    if (hs_state_apply(&svc->rt, HS_EV_WATCHDOG, NULL) != 0) {
        /* The state moved between the timer and here (a stop started, the
         * process exited): nothing to end. */
        return;
    }
    /* SIGABRT, like systemd's default WatchdogSignal=: a fatal signal that a
     * crash handler can still catch, so the core and the last words survive. */
    if (svc->pid > 0 && kill(svc->pid, SIGABRT) != 0 && errno != ESRCH)
        hs_log_errno(HS_LOG_WARN, errno, "service %s: cannot end it", svc->name);
    /* The kill is not a stop request, so there is no ExecStop= to run -- but
     * the process still has to leave. Give it the stop budget, or a process
     * that ignores SIGABRT stays STOPPING forever. */
    hs_service_deadline_stop(svc);
    hs_supervisor_report_state(svc);
}

int hs_service_watchdog_arm(struct hs_service *svc)
{
    if (!svc || svc->cfg.watchdog_ms == 0)
        return 0;
    /* The window starts at "up", not at the fork: time spent preparing is
     * covered by the start budget, which fails a service that never answers
     * READY. Charging both budgets for the same seconds would make the
     * watchdog fire on a service that only started slowly. */
    svc->watchdog_last_ms = hs_clock_monotonic_msec();
    if (arm_at(svc, svc->watchdog_last_ms + svc->cfg.watchdog_ms) != 0) {
        /* Say it rather than let a configured watchdog quietly not exist: the
         * service is up and nothing will ever notice it wedging. There is no
         * timer to refuse the start with, so the honest answer is a log line
         * that shares the truth with the operator. */
        hs_log(HS_LOG_ERR,
               "service %s: cannot arm the watchdog (WatchdogSec=%llu ms); "
               "the service runs unwatched",
               svc->name, (unsigned long long)svc->cfg.watchdog_ms);
        return -1;
    }
    return 0;
}

void hs_service_watchdog_ping(struct hs_service *svc)
{
    if (!svc || svc->cfg.watchdog_ms == 0)
        return;
    svc->watchdog_last_ms = hs_clock_monotonic_msec();
    /* A ping before READY=1 is health, not readiness: remember it, but the
     * window is armed when the unit is actually up. */
    if (svc->rt.state != HS_SVC_STARTED)
        return;
    /* A rearm that fails here has already been reported by the arm that
     * created the window; repeating it every ping would only drown the log. */
    (void)arm_at(svc, svc->watchdog_last_ms + svc->cfg.watchdog_ms);
}

void hs_service_watchdog_clear(struct hs_service *svc)
{
    if (!svc)
        return;
    if (svc->watchdog) {
        hs_loop_timer_del(svc->watchdog);
        svc->watchdog = NULL;
    }
    svc->watchdog_last_ms = 0;
}
