#include "helmsman/compat.h"
#include "helmsman/kill-mode.h"
#include "helmsman/scope.h"
#include "helmsman/supervise.h"

#include <errno.h>
#include <signal.h>
#include <stdlib.h>

/* The errno is turned into a return value here, before anything else can
 * overwrite it: the caller's decision ("is this ESRCH?") depends on it. */
static int raw(pid_t target, int sig)
{
    if (kill(target, sig) != 0)
        return -errno;
    return 0;
}

static int one(pid_t target, int sig)
{
    int rc = raw(target, sig);

    return rc == -ESRCH ? 0 : rc; /* nothing left to signal: a fact */
}

/* The process group, falling back to the process itself: the group exists only
 * if setpgid() succeeded, and a stop must not reach nobody because it did not.
 * The fallback has to test the group with raw() -- going through one() would
 * fold ESRCH into success and the branch would never be taken. */
static int group(pid_t pid, int sig)
{
    int rc = raw(-pid, sig);

    if (rc == -ESRCH)
        return one(pid, sig);
    return rc;
}

/* What "the whole service" means for this unit: the subtree when the machine
 * gave us one, the process group otherwise.
 *
 * The subtree is the better answer and the only one that is an answer at all:
 * a process group is decided by setpgid(), and a service is free to call
 * setsid() and leave it -- a daemonising program does exactly that. A cgroup
 * cannot be left that way, so with one the promise in kill-mode.h is kept.
 *
 * SIGKILL goes through cgroup.kill when the kernel has it (5.14), which is
 * atomic: nothing forked between the write and the kernel's walk can escape.
 * Anything else is a list of pids, read now: that is the older, weaker
 * promise, and the honest one to fall back to. */
static int whole(struct hs_service *svc, int sig)
{
    pid_t *pids = NULL;
    size_t n = 0;
    size_t i;
    int rc = 0;

    /* cg_on is asked, not assumed: hs_cgroup_unit_verify() withdraws it when
     * the child failed to join, which is the only way this directory can exist
     * without holding this generation. */
    if (!svc->cg_on)
        return group(svc->pid, sig);
    if (sig == SIGKILL && svc->cg.have_kill)
        return hs_scope_kill(&svc->cg);
    if (hs_scope_pids(&svc->cg, &pids, &n) != 0)
        return group(svc->pid, sig);
    /* The kernel lists the subtree in creation order; a parent that goes first
     * can reparent a child out of sight for one moment, so the list is used as
     * it comes and the caller's loop is what catches the rest. */
    for (i = 0; i < n; i++) {
        int r = one(pids[i], sig);

        if (r != 0 && rc == 0)
            rc = r;
    }
    free(pids);
    return rc;
}

int hs_service_send_stop_signal(struct hs_service *svc, int sig, bool escalation)
{
    if (!svc || svc->pid <= 0)
        return 0;
    switch (svc->cfg.kill_mode) {
    case HS_KILL_PROCESS:
        return one(svc->pid, sig);
    case HS_KILL_CONTROL_GROUP:
        return whole(svc, sig);
    case HS_KILL_MIXED:
        /* The gentle half stays with the main process; only the deadline
         * takes the whole group, which is exactly what mixed means. */
        return escalation ? whole(svc, sig) : one(svc->pid, sig);
    case HS_KILL_NONE:
        /* "No process is killed" until the deadline, and then the group. A
         * none that never killed anything would be a unit that cannot be
         * stopped at all. */
        return escalation ? whole(svc, sig) : 0;
    }
    return one(svc->pid, sig);
}
