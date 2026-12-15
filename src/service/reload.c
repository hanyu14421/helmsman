/*
 * ExecReload=: asking a running service to read its configuration again.
 *
 * This is not a restart with a smaller word. Nothing about the unit changes
 * state: the process is the same process before and after, and a reload that
 * fails leaves the service exactly as up as it was. That is the whole point of
 * the key -- a daemon that can re-read its files should not have to be killed
 * to prove it.
 *
 * Kept out of supervise.c because it is a third kind of child: not the service
 * (whose exit is the generation), not a stop step (whose exit moves a stop),
 * and not a start step (whose exit decides whether a start happened). Its exit
 * decides nothing but what gets logged.
 */
#include "helmsman/compat.h"
#include "helmsman/log.h"
#include "helmsman/proc.h"
#include "helmsman/service.h"
#include "helmsman/supervise.h"

#include "supervisor-internal.h"

#include <errno.h>
#include <sys/wait.h>

int hs_supervisor_reload_unit(struct hs_supervisor *sup,
                              struct hs_service *svc)
{
    pid_t pid = -1;
    int rc;

    if (!sup || !svc)
        return -EINVAL;
    if (svc->cfg.kind == HS_UNIT_MOUNT) {
        /* A mount has no command to ask: reload is the remount, and the only
         * place MS_REMOUNT appears in this tree. Nothing changes state -- a
         * failed remount leaves the unit as mounted as it was. */
        if (svc->rt.state != HS_SVC_STARTED)
            return -EBUSY;
        return hs_mount_unit_reload(svc);
    }
    if (!svc->cfg.exec_reload)
        return -EOPNOTSUPP;
    /* Reloading a unit that is not up has no meaning: there is no process to
     * ask, and a command run "instead" of nothing would be a start with no
     * state to show for it. */
    if (svc->rt.state != HS_SVC_STARTED)
        return -EBUSY;
    if (svc->reload_pid > 0)
        return -EALREADY;
    rc = hs_proc_spawn_reload(&svc->cfg, svc->name, &sup->env, &pid);
    if (rc != 0)
        return rc;
    svc->reload_pid = pid;
    hs_log(HS_LOG_NOTICE, "service %s: reloading", svc->name);
    return 0;
}

/* The command left. Its exit is a message: the unit's state is what it was
 * before the reload began, because a failed reload does not make a running
 * service stop running. */
void hs_reload_exit(struct hs_service *svc, int status)
{
    svc->reload_pid = -1;
    if (svc->reload_abandoned) {
        svc->reload_abandoned = false;
        return;
    }
    if (WIFEXITED(status) && WEXITSTATUS(status) == 0) {
        hs_log(HS_LOG_NOTICE, "service %s: reloaded", svc->name);
        return;
    }
    if (WIFSIGNALED(status))
        hs_log(HS_LOG_WARN, "service %s: ExecReload killed by signal %d",
               svc->name, WTERMSIG(status));
    else
        hs_log(HS_LOG_WARN, "service %s: ExecReload exited (%d)", svc->name,
               WIFEXITED(status) ? WEXITSTATUS(status) : status);
}
