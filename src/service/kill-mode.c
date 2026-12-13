#include "helmsman/compat.h"
#include "helmsman/kill-mode.h"
#include "helmsman/supervise.h"

#include <errno.h>
#include <signal.h>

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

int hs_service_send_stop_signal(struct hs_service *svc, int sig, bool escalation)
{
    if (!svc || svc->pid <= 0)
        return 0;
    switch (svc->cfg.kill_mode) {
    case HS_KILL_PROCESS:
        return one(svc->pid, sig);
    case HS_KILL_CONTROL_GROUP:
        return group(svc->pid, sig);
    case HS_KILL_MIXED:
        /* The gentle half stays with the main process; only the deadline
         * takes the whole group, which is exactly what mixed means. */
        return escalation ? group(svc->pid, sig) : one(svc->pid, sig);
    case HS_KILL_NONE:
        /* "No process is killed" until the deadline, and then the group. A
         * none that never killed anything would be a unit that cannot be
         * stopped at all. */
        return escalation ? group(svc->pid, sig) : 0;
    }
    return one(svc->pid, sig);
}
