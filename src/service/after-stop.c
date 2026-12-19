/*
 * What happens when a service has stopped: report it, let the rest of the
 * graph move, and decide whether the restart policy wants it back.
 *
 * This lives in its own file because supervise.c sits at the line limit, and
 * the boundary is real: everything here runs after the exit, nothing here
 * touches the child.
 */
#include "helmsman/compat.h"
#include "helmsman/cgroup.h"
#include "helmsman/clock.h"
#include "helmsman/loop.h"
#include "helmsman/log.h"
#include "helmsman/service.h"
#include "helmsman/supervise.h"

#include "supervisor-internal.h"

static void on_restart_timer(struct hs_loop *loop, void *user)
{
    struct hs_service *svc = user;

    (void)loop;
    if (svc->restart_timer) {
        hs_loop_timer_del(svc->restart_timer);
        svc->restart_timer = NULL;
    }
    if (svc->sup->shutting_down) {
        /* The timer is gone and the service is not coming back: this may be
         * the last thing the manager was waiting for, so ask. Returning in
         * silence here leaves the loop running with every process dead. */
        hs_supervisor_maybe_quit(svc->sup);
        return;
    }
    /* A forced restart follows a log line that reads "stopped (normal), exit
     * 0" -- true, and yet a reader would take the restart for a mistake. The
     * reason the policy overrode a clean end belongs on this line, the one
     * that would otherwise contradict it. */
    hs_log(HS_LOG_NOTICE, "service %s: restarting (attempt %u)%s", svc->name,
           svc->rt.restarts,
           svc->rt.last.forced ? ", forced by RestartForceExitStatus=" : "");
    (void)hs_supervisor_activate(svc->sup, svc, HS_ACT_RESTART);
}




/* OnFailure= / OnSuccess= fire here, and only here: after the restart policy
 * has said it is not coming back. A unit that crashes and is restarted did not
 * "fail" in the sense this key means -- it is back.
 *
 * Three rules, each of which a wrong manager gets wrong:
 *
 *   - A stop someone asked for is not a failure. `stop` then OnFailure= would
 *     make the rescue unit part of every orderly shutdown.
 *   - A shutdown fires nothing: the machine is going down, and every unit is
 *     failing on its way out.
 *   - A unit that a trigger started does not fire its own. Otherwise A fails,
 *     its OnFailure= brings B up, B fails, its OnFailure= brings A up -- a ring
 *     with no exit and no rate limiter to break it (see `triggered`).
 *
 * The units are started, not gated: one of them failing changes nothing about
 * this unit's verdict, which is already final. */
static void fire_triggers(struct hs_service *svc)
{
    struct hs_supervisor *sup = svc->sup;
    struct hs_service **list;
    size_t n;
    size_t i;
    const char *key;
    bool was_triggered = svc->triggered;

    /* Read once and cleared: the next generation's verdict is its own. */
    svc->triggered = false;
    if (sup->shutting_down || svc->stop_requested || was_triggered)
        return;
    if (hs_state_is_failed(&svc->rt)) {
        list = svc->ofail;
        n = svc->nofail;
        key = "OnFailure=";
    } else {
        list = svc->osucc;
        n = svc->nosucc;
        key = "OnSuccess=";
    }
    for (i = 0; i < n; i++) {
        struct hs_service *t = list[i];

        if (t == svc)
            continue;
        if (t->rt.state == HS_SVC_STARTED || t->rt.state == HS_SVC_STARTING)
            continue;
        hs_log(HS_LOG_NOTICE, "service %s: %s %s", svc->name, key, t->name);
        t->triggered = true;
        (void)hs_supervisor_activate(sup, t, HS_ACT_TRIGGER);
    }
    /* dinit's chain-to: one key, either verdict, exactly where the two above
     * fire -- after the restart policy has said this unit is not coming back,
     * and under the same three rules. A chain that ran while the unit was
     * coming back would hand the next unit a stop that never happened. */
    if (svc->chain && svc->chain->rt.state != HS_SVC_STARTED &&
        svc->chain->rt.state != HS_SVC_STARTING)
    {
        struct hs_service *t = svc->chain;

        hs_log(HS_LOG_NOTICE, "service %s: Chain-to= %s", svc->name, t->name);
        t->triggered = true;
        (void)hs_supervisor_activate(sup, t, HS_ACT_TRIGGER);
    }
}

void hs_service_after_stop(struct hs_service *svc)
{
    struct hs_supervisor *sup = svc->sup;
    enum hs_restart_action action;

    /* Whatever ended it, the question "does it still answer" is over. */
    hs_service_watchdog_clear(svc);
    /* Ready=pid: this generation's process identity dies with it. A pid
     * and a start time carried into the next start would describe a process
     * that is not the one the next start produces -- and the stop of that
     * generation would then refuse to signal its own daemon. */
    hs_forking_forget(svc);

    /* And the unit's scope is settled here, before any decision to bring it
     * back: a restart gets a new directory, and the old one is where anything
     * that outlived this generation would otherwise have stayed -- invisible to
     * the next generation's stop. */
    hs_cgroup_unit_release(svc);

    /* A crash comes with no stop of ours in front of it, so the window for
     * getting rid of this unit starts now. A requested stop already has one,
     * and keeps it: that is what makes the budget hard. */
    if (svc->stop_started_ms == 0)
        svc->stop_started_ms = hs_clock_monotonic_msec();

    /* The service was brought down by its own RunAfter=, not by a
     * request and not by its own exit: say so, and let the restart policy
     * treat it as the failure it is. */
    if (svc->start_post_broke && svc->rt.state == HS_SVC_STOPPED) {
        svc->rt.reason = HS_STOP_EXECFAILED;
        svc->stop_requested = false;
        svc->start_post_broke = false;
    }
    hs_supervisor_report_state(svc);
    /* The tail of the stop starts here, before anything decides what happens
     * next: a cleanup command belongs to the generation that ended, not to the
     * restart that may already be coming. */
    hs_stop_post_begin(svc);
    /* Anything parked on this service may now be able to move. */
    hs_deps_notify(sup);
    if (sup->shutting_down) {
        hs_supervisor_maybe_quit(sup);
        return;
    }
    if (svc->rt.state != HS_SVC_STOPPED)
        return;

    /* The service this socket was waiting on is gone: a new connection may
     * start it again. Without this a level-triggered descriptor stays disarmed
     * after the first activation, and the socket unit is a one-shot. */
    hs_socket_rearm(svc);
    hs_timer_notify(svc);

    /* A run that outlived the burst window has earned a clean slate: without
     * this the counter is a lifetime total, and a machine that has been up for
     * a week gives up on the sixth crash of the year.
     *
     * That is uptime, deliberately, and not systemd's window around the
     * failures: RestartLimitInterval= is our own key and field.c says so.
     *
     * The two count different things, so they do not part company at one edge
     * case -- they answer differently in general. Ours counts consecutive runs
     * that all ended soon; systemd's counts failures seen in the last
     * interval. Crash every 10s with a 60s interval and RestartLimit=10: each
     * run is 1s, so this counter climbs to ten and the restarts stop. A
     * sliding window never holds more than six failures at that rate, so it
     * never reaches ten, and that service restarts forever. Dense crashes are
     * the case the window catches and this rule also catches; sparse ones are
     * where the window can be argued out of ever giving up.
     *
     * Turning this into a window would mean keeping the timestamps of the last
     * N failures and losing that bound, which is a trade nobody asked for. */
    if (svc->rt.restarts > 0 && svc->cfg.restart_interval_ms > 0 &&
        svc->started_ms != 0 &&
        hs_clock_monotonic_msec() - svc->started_ms >=
            svc->cfg.restart_interval_ms)
        svc->rt.restarts = 0;

    action = hs_state_restart_decision(&svc->rt, &svc->cfg);
    /* A stop someone asked for is final whatever the exit looked like. The
     * reason stays as recorded -- a service that exits 3 after SIGTERM is
     * still shown as failed -- but the policy does not argue with a request:
     * `stop` that a Restart= pointer turns back into a start is a manager
     * that cannot be told to stop. */
    if (svc->stop_requested)
        action = HS_RESTART_NONE;
    /* Coming back is this function's decision, so it is recorded here rather
     * than at each of the three starts below: the parked path, the delayed
     * one and the immediate one all end in the same line, and none of them
     * has to carry a reason of its own. */
    if (action == HS_RESTART_NOW)
        hs_service_activate_mark(svc, HS_ACT_RESTART);
    if (action == HS_RESTART_NOW && svc->stop_pid > 0) {
        /* The process died while its RunStop= was still running. Restarting
         * now would put two generations of the service in one stop command's
         * hands; wait for it to be reaped. */
        svc->rt.restarts++;
        (void)hs_service_park(svc);
        return;
    }
    if (action == HS_RESTART_GIVE_UP)
        hs_log(HS_LOG_WARN, "service %s: giving up after %u restart(s)",
               svc->name, svc->rt.restarts);
    /* A start asked for while this generation was still stopping is a request
     * from outside, and outside does not queue behind the restart delay: the
     * policy would have brought the service back anyway, but a caller asked and
     * is waiting for it. The flag is cleared here because nothing else will:
     * it is set by start-while-stopping and read exactly once. */
    if (hs_service_unpark(svc)) {
        /* The request parked here may be a client's or the policy's own; the
         * mark, if any, was set where the decision was made. */
        int rc = hs_supervisor_start_with_deps(sup, svc);

        hs_service_activation_report(svc, rc);
        return;
    }
    if (action == HS_RESTART_NOW) {
        svc->rt.restarts++;
        if (svc->cfg.restart_delay_ms != 0 &&
            hs_loop_timer_add(sup->loop,
                              hs_clock_monotonic_msec() +
                                  svc->cfg.restart_delay_ms,
                              on_restart_timer, svc,
                              &svc->restart_timer) == 0)
            return;
        svc->restart_timer = NULL;
        (void)hs_supervisor_activate(sup, svc, HS_ACT_RESTART);
        return;
    }
    /* It did what it was asked and is not coming back by itself: the target
     * has been reached and the wish is spent (DESIGN 9.1.3). Without this a
     * `Ready=exit` unit that ended well is a difference between "wanted up"
     * and "currently stopped" that someone would eventually try to close. */
    if (!svc->stop_requested && !hs_state_is_failed(&svc->rt))
        hs_coord_spend(svc);
    /* The unit is not coming back, so its runtime directories are owed a
     * removal -- but after RunStopPost= has had its look at them, because a
     * cleanup script that wants to remove its own socket file needs the
     * directory to still be there. Without a cleanup this removes them now. */
    svc->dirs_remove_pending = true;
    hs_dirs_maybe_teardown(svc);

    /* This stop is final: it is not a restart, and nothing is waiting to bring
     * the service back. Whatever sits on the other end of a stop edge follows
     * it down now -- and a failure is a stop too, which is why Gate= being
     * a start gate does not silence this: Gate= is not a stop edge. */
    if (hs_state_is_failed(&svc->rt))
        hs_supervisor_fail_dependents(sup, svc);
    else
        hs_supervisor_stop_dependents(sup, svc);
    /* Down for good in this generation: a start that was held back because it
     * conflicts with this unit may try again. The retry goes through
     * hs_supervisor_start_with_deps(), so dependencies and any second conflict
     * are asked again rather than assumed. */
    hs_conflicts_wake(sup, svc);
    fire_triggers(svc);
    hs_supervisor_maybe_quit(sup);
}

