/*
 * ExecStartPre=: commands that run, in order, before the service's own
 * process. Each is a separate child of PID 1 with the service's environment
 * and working directory -- "prepare the ground" means exactly what it says --
 * and each is waited for asynchronously, because a blocking wait in PID 1 is a
 * stalled boot.
 *
 * A non-zero exit fails the start: the main process is never spawned and the
 * unit goes to failed. Restart= then sees it the same way it sees a fork that
 * never happened, which is the honest reading -- nothing ran.
 */
#include "helmsman/compat.h"
#include "helmsman/log.h"
#include "helmsman/proc.h"
#include "helmsman/service.h"
#include "helmsman/supervise.h"

#include "supervisor-internal.h"

#include <errno.h>
#include <signal.h>
#include <sys/wait.h>

static void fail_start(struct hs_service *svc,
                       const struct hs_svc_status *st, int rc)
{
    (void)hs_state_apply(&svc->rt, HS_EV_START_FAILED, st);
    svc->pre_done = 0;
    hs_service_after_stop(svc);
    if (rc != 0)
        hs_log_errno(HS_LOG_ERR, -rc, "service %s: ExecStartPre failed",
                     svc->name);
}

/* Spawn the next command in the list. 1: one is running now. 0: the list is
 * spent and the caller may spawn the main process. <0: it could not be run. */
int hs_exec_pre_step(struct hs_service *svc)
{
    while (svc->pre_done < svc->cfg.exec_start_pre.len) {
        const char *line = svc->cfg.exec_start_pre.items[svc->pre_done];
        pid_t pid = -1;
        int rc;
        const char *scope = svc->cg_on ? svc->cg.dir : NULL;

        svc->pre_done++;
        rc = hs_proc_spawn_pre(&svc->cfg, line, svc->name, &svc->sup->env,
                               &pid, scope);
        if (rc != 0)
            return rc;
        svc->pre_pid = pid;
        return 1;
    }
    return 0;
}

/* An ExecStartPre= child exited: either the next one starts, or the main
 * process does, or the start is over before it began. */
void hs_exec_pre_exit(struct hs_service *svc, int status)
{
    struct hs_svc_status st = { -1, 0 };
    int rc;

    svc->pre_pid = -1;
    if (WIFEXITED(status))
        st.exit_code = WEXITSTATUS(status);
    else if (WIFSIGNALED(status))
        st.term_signal = WTERMSIG(status);

    if (st.exit_code != 0 || st.term_signal != 0) {
        hs_log(HS_LOG_WARN,
               "service %s: ExecStartPre exited (%s%d), not starting it",
               svc->name, st.term_signal ? "signal " : "status ",
               st.term_signal ? st.term_signal : st.exit_code);
        fail_start(svc, &st, 0);
        return;
    }
    rc = hs_exec_pre_step(svc);
    if (rc > 0)
        return; /* the next preparation step is running */
    if (rc < 0) {
        fail_start(svc, NULL, rc);
        return;
    }
    rc = hs_supervisor_spawn_main(svc);
    if (rc != 0)
        hs_log_errno(HS_LOG_ERR, -rc, "service %s: cannot spawn it",
                     svc->name);
}
