/*
 * ExecStartPost=: what runs after the main process is up -- register with a
 * discovery service, write a readiness file, warm a cache. It is the head of a
 * start, the mirror of ExecStopPost=, and the two are deliberately not
 * symmetric in what their exit means: a cleanup command that fails is a
 * message, a start-up command that fails means the start did not happen.
 *
 * For oneshot the unit is not reported started until the list is spent: the
 * commands are part of the start, so "started" keeps meaning "everything it
 * had to do at start-up is done". The exit it is holding is kept in
 * start_post_status and replayed once the commands succeed.
 *
 * For simple and notify the service is already running and cannot be
 * un-started: a failing command asks the service to stop, and the stop's
 * reason is rewritten to exec-failed (start_post_broke), because the unit did
 * not fail by itself and did not fail because somebody asked it to.
 */
#include "helmsman/compat.h"
#include "helmsman/log.h"
#include "helmsman/proc.h"
#include "helmsman/supervise.h"

#include "supervisor-internal.h"

#include <errno.h>
#include <sys/wait.h>

/* Spawn the next command. 1: one is running. 0: the list is spent. <0: it
 * could not be started at all. */
int hs_start_post_step(struct hs_service *svc)
{
    while (svc->start_post_done < svc->cfg.exec_start_post.len) {
        const char *line = svc->cfg.exec_start_post.items[svc->start_post_done];
        pid_t pid = -1;
        int rc;

        svc->start_post_done++;
        rc = hs_proc_spawn_line(&svc->cfg, line, svc->name, &svc->sup->env,
                                &pid);
        if (rc != 0)
            return rc;
        svc->start_post_pid = pid;
        return 1;
    }
    return 0;
}

/* 0: nothing to do (or the list is spent). 1: a command is running, the start
 * is not finished. <0: one could not be started at all -- which is a failed
 * start, not a finished one, and callers must not fold it into success. */
int hs_start_post_begin(struct hs_service *svc)
{
    int rc;

    if (svc->start_post_ran || svc->cfg.exec_start_post.len == 0)
        return 0;
    svc->start_post_ran = true;
    svc->start_post_done = 0;
    rc = hs_start_post_step(svc);
    if (rc < 0) {
        hs_log_errno(HS_LOG_WARN, -rc, "service %s: cannot run ExecStartPost",
                     svc->name);
        return rc;
    }
    return rc;
}

/* A start-up command could not be created, or failed. There is no status to
 * report when it was never created: the log has the errno, and the state says
 * exec-failed, which is the truth for a start that never got its work done. */
void hs_start_post_fail(struct hs_service *svc, const struct hs_svc_status *st)
{
    if (svc->cfg.type == HS_SVC_TYPE_ONESHOT) {
        (void)hs_state_apply(&svc->rt, HS_EV_START_FAILED, st);
        hs_service_after_stop(svc);
        return;
    }
    /* Already up. It cannot be un-started, so it comes down, and the reason
     * will say the start-up command, not the stop, is why. */
    svc->start_post_broke = true;
    (void)hs_supervisor_stop(svc->sup, svc);
    hs_supervisor_maybe_quit(svc->sup);
}

/* A command exited. Unlike a stop's tail, this decides something: the start
 * either continues or fails. */
void hs_start_post_exit(struct hs_service *svc, int status)
{
    int rc;

    svc->start_post_pid = -1;
    if (svc->start_post_abandoned) {
        /* A stop, or the start budget, gave up on this start; its exit
         * decides nothing. If the budget was the one that gave up, the state
         * already says timed out and the tail was never run: it runs now,
         * with the command really gone -- the same order the main process
         * gets, so a restart cannot overlap a command nobody reaped. */
        svc->start_post_abandoned = false;
        if (svc->start_post_timeout) {
            svc->start_post_timeout = false;
            hs_service_after_stop(svc);
            return;
        }
        hs_supervisor_maybe_quit(svc->sup);
        return;
    }
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        int code = WIFEXITED(status) ? WEXITSTATUS(status) : 0;
        int sig = WIFSIGNALED(status) ? WTERMSIG(status) : 0;
        struct hs_svc_status st = { code, sig };

        hs_log(HS_LOG_ERR, "service %s: ExecStartPost failed (%s%d)",
               svc->name, sig ? "signal " : "status ", sig ? sig : code);
        hs_start_post_fail(svc, &st);
        return;
    }
    rc = hs_start_post_step(svc);
    if (rc < 0) {
        hs_log_errno(HS_LOG_WARN, -rc, "service %s: cannot run ExecStartPost",
                     svc->name);
        /* The next command never existed: that is a start that did not
         * finish, not a list that ran out. */
        hs_start_post_fail(svc, NULL);
        return;
    }
    if (rc > 0)
        return;
    if (svc->cfg.type == HS_SVC_TYPE_ONESHOT) {
        /* The list is spent: now the exit it was holding means what it says. */
        (void)hs_state_apply(&svc->rt, HS_EV_EXIT, &svc->start_post_status);
        hs_service_after_stop(svc);
        return;
    }
    hs_supervisor_maybe_quit(svc->sup);
}
