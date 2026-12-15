/*
 * ExecStopPost=: what runs after a service is gone -- cleanly, by crash, by a
 * start that failed before it ever ran, or by a stop somebody asked for. It is
 * the one hook that sees every way a generation can end, which is exactly what
 * cleanup wants: release the lock, remove the socket file, tell the outside
 * world.
 *
 * Its exit does not change the unit's state: the service is already stopped,
 * and a cleanup script that fails is a message, not a verdict. The commands
 * run one at a time, in written order, so "remove the pid file, then the
 * socket" means what it says.
 *
 * Nothing waits for it. A restart may already be on its way; what it does
 * hold is the manager's own "I have nothing left running", which is why
 * stop_post_pid is part of idle and settled.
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
int hs_stop_post_step(struct hs_service *svc)
{
    while (svc->stop_post_done < svc->cfg.exec_stop_post.len) {
        const char *line = svc->cfg.exec_stop_post.items[svc->stop_post_done];
        pid_t pid = -1;
        int rc;

        svc->stop_post_done++;
        rc = hs_proc_spawn_line(&svc->cfg, line, svc->name, &svc->sup->env,
                                &pid, NULL);
        if (rc != 0)
            return rc;
        svc->stop_post_pid = pid;
        return 1;
    }
    return 0;
}

/* The entry point: once per ended generation, from hs_service_after_stop(). */
void hs_stop_post_begin(struct hs_service *svc)
{
    int rc;

    if (svc->stop_post_ran || svc->cfg.exec_stop_post.len == 0)
        return;
    svc->stop_post_ran = true;
    svc->stop_post_done = 0;
    svc->stop_post_budget_ms = hs_service_stop_left_ms(svc);
    rc = hs_stop_post_step(svc);
    if (rc < 0) {
        hs_log_errno(HS_LOG_WARN, -rc,
                     "service %s: cannot run ExecStopPost", svc->name);
        return;
    }
    /* The cleanup runs under the same clock the stop had: it is the unit
     * still not gone, and nothing waits for this -- which is exactly why a
     * hung one has to be ended by the manager rather than by hope. */
    if (rc > 0)
        hs_service_deadline_stop_post(svc);
}

/* A command exited. Its status is recorded in the log and nowhere else. */
void hs_stop_post_exit(struct hs_service *svc, int status)
{
    int rc;

    svc->stop_post_pid = -1;
    hs_service_deadline_clear(svc);
    if (svc->stop_post_abandoned) {
        /* A forced shutdown took it down: the rest of the list is not going
         * to run on a machine that is already leaving. */
        svc->stop_post_abandoned = false;
        hs_supervisor_maybe_quit(svc->sup);
        return;
    }
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        int code = WIFEXITED(status) ? WEXITSTATUS(status) : 0;
        int sig = WIFSIGNALED(status) ? WTERMSIG(status) : 0;

        hs_log(HS_LOG_WARN, "service %s: ExecStopPost exited (%s%d)",
               svc->name, sig ? "signal " : "status ",
               sig ? sig : code);
    }
    rc = hs_stop_post_step(svc);
    if (rc < 0) {
        hs_log_errno(HS_LOG_WARN, -rc,
                     "service %s: cannot run ExecStopPost", svc->name);
        return;
    }
    if (rc == 0) {
        /* The cleanup is spent: the runtime directories may go now. */
        hs_dirs_maybe_teardown(svc);
        hs_supervisor_maybe_quit(svc->sup);
    }
    else if (rc > 0)
        hs_service_deadline_stop_post(svc);
}
