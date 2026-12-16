/*
 * The children that are not the service: an ExecStop=, an ExecStartPre=, an
 * ExecStopPost= or an ExecStartPost= command. Each of them has its own pid
 * owner and its own idea of what its exit means, and none of them is the
 * generation the service is counted by.
 *
 * This lives beside supervise.c rather than in it because the reap loop is the
 * busiest function in the manager and the dispatch is a table of small
 * decisions, not part of the state machine.
 */
#include "helmsman/compat.h"
#include "helmsman/helper.h"
#include "helmsman/clock.h"
#include "helmsman/kill-mode.h"
#include "helmsman/log.h"
#include "helmsman/supervise.h"

#include "supervisor-internal.h"

#include <errno.h>
#include <signal.h>

/*
 * ExecStop= has exited: now the service itself is asked to stop. Nothing here
 * decides state -- if the main process went away while the stop command was
 * running, the reap path has already finished the stop, and this only has to
 * notice that there is nobody left to signal.
 */
static void on_stop_command_done(struct hs_service *svc, int status)
{
    hs_log(HS_LOG_DEBUG, "service %s: ExecStop exited (%d)", svc->name, status);
    if (svc->rt.state != HS_SVC_STOPPING) {
        /* The stop already finished while the command ran; a restart that was
         * waiting for it can go now. */
        if (svc->rt.state == HS_SVC_STOPPED && svc->start_pending &&
            !svc->sup->shutting_down) {
            svc->start_pending = false;
            (void)hs_supervisor_start_with_deps(svc->sup, svc);
        }
        return;
    }
    if (svc->pid <= 0) {
        /* An active unit with nothing running: a oneshot that stayed up with
         * RemainAfterExit=. The command was its whole stop, and this exit is
         * the last thing the stop was waiting for. */
        (void)hs_state_apply(&svc->rt, HS_EV_STOPPED, NULL);
        hs_service_after_stop(svc);
        return;
    }
    /* The command ran, and the daemon may have died while it did: a forking
     * unit is signalled by a pid out of a file, so the number is checked
     * again before it is used. */
    if (hs_forking_stop_if_gone(svc))
        return;
    {
        int rc = hs_service_send_stop_signal(svc, svc->cfg.kill_signal, false);

        if (rc < 0)
            hs_log_errno(HS_LOG_WARN, -rc, "service %s: %s failed", svc->name,
                         hs_signal_name(svc->cfg.kill_signal));
    }
    hs_service_deadline_stop(svc);
}

bool hs_reap_aux(struct hs_supervisor *sup, pid_t pid, int status)
{
    struct hs_service *svc = service_by_stop_pid(sup, pid);

    if (svc) {
        svc->stop_pid = -1;
        on_stop_command_done(svc, status);
        /* The service may have finished while the command was still
         * running, in which case its own reap already asked whether to quit
         * and got "not yet". Ask again now that it is clear. */
        hs_supervisor_maybe_quit(sup);
        return true;
    }
    svc = service_by_pre_pid(sup, pid);
    if (svc) {
        /* An ExecStartPre= child left. It is not the service: its exit
         * decides whether the service ever runs, and nothing about the
         * service's own generation changes here. */
        svc->pre_pid = -1;
        if (svc->pre_abandoned) {
            /* A stop gave up on this start; the unit is already stopped and
             * this exit decides nothing. */
            svc->pre_abandoned = false;
            hs_supervisor_maybe_quit(sup);
            return true;
        }
        if (svc->start_timeout_reap) {
            /* The start deadline already gave up and this exit is the kill
             * it ordered. */
            svc->start_timeout_reap = false;
            hs_service_after_stop(svc);
            return true;
        }
        hs_exec_pre_exit(svc, status);
        hs_supervisor_maybe_quit(sup);
        return true;
    }
    svc = service_by_stop_post_pid(sup, pid);
    if (svc) {
        /* A cleanup command left. The unit is already stopped; this only
         * decides whether the next one runs and whether the manager may now
         * consider itself idle. */
        hs_stop_post_exit(svc, status);
        return true;
    }
    svc = service_by_start_post_pid(sup, pid);
    if (svc) {
        /* A start-up command left: this one does decide something. */
        hs_start_post_exit(svc, status);
        return true;
    }
    svc = service_by_reload_pid(sup, pid);
    if (svc) {
        /* A reload command left. Nothing depends on its answer, so the only
         * thing to do is say what it was. */
        hs_reload_exit(svc, status);
        hs_supervisor_maybe_quit(sup);
        return true;
    }
    /* A blocking call the manager ran out of process (see helmsman/helper.h):
     * its answer is the manager's, not any service's. */
    if (hs_helper_claim(pid))
        return true;
    return false;
}
