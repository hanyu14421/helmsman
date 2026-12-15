#include "helmsman/compat.h"
#include "helmsman/log.h"
#include "helmsman/kill-mode.h"
#include "helmsman/scope.h"
#include "helmsman/supervise.h"

#include <errno.h>
#include <stdbool.h>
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
/* Is this generation inside the scope? The only reader of the list here is
 * this question, so it is asked directly instead of through a helper that
 * would have to report "could not read" as a separate answer; a list that
 * cannot be read does not hold the process it was asked about. */
static bool holds(struct hs_service *svc)
{
    pid_t *pids = NULL;
    size_t n = 0;
    size_t i;
    bool found = false;

    if (hs_scope_pids(&svc->cg, &pids, &n) != 0)
        return false;
    for (i = 0; i < n; i++)
        if (pids[i] == svc->pid)
            found = true;
    free(pids);
    return found;
}

static int whole(struct hs_service *svc, int sig)
{
    pid_t *pids = NULL;
    size_t n = 0;
    size_t i;
    int rc = 0;

    if (!svc->cg_on)
        return group(svc->pid, sig);

    /* The scope is believed in only while it can answer for this generation.
     * The child joins by writing its own pid, and the manager never sees that
     * write: when it failed the directory is empty and a kill addressed to it
     * reaches nobody -- the service would keep running and the stop would look
     * like it had been obeyed. Asked here, where the belief is about to be
     * acted on, and asked once per generation.
     *
     * Not asked at fork time: there, a Type=oneshot that ran /bin/true and a
     * service that never joined look alike -- both are simply not in the list
     * any more -- and one of them is not a problem to report. */
    if (!svc->cg_miss && !holds(svc)) {
        svc->cg_miss = true;
        hs_log(HS_LOG_WARN,
               "service %s: %s does not hold this process, stops reach only its "
               "process group",
               svc->name, svc->cg.dir);
    }
    if (svc->cg_miss)
        return group(svc->pid, sig);

    /* SIGKILL goes through cgroup.kill when the kernel has it: one write, and
     * the kernel walks the subtree itself. Reading the list and signalling
     * each pid is not the same act -- between the read and the last signal the
     * service can fork again, and a child forked there is never named. That is
     * the one thing this file exists to prevent, so the atomic path is used
     * for the signal where it matters and nothing else is substituted for it. */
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
