#include "helmsman/compat.h"
#include "helmsman/kill-mode.h"
#include "helmsman/supervise.h"

#include <errno.h>
#include <signal.h>

static int one(pid_t target, int sig)
{
    if (kill(target, sig) != 0) {
        if (errno == ESRCH)
            return 0; /* nothing left to signal: not an error, a fact */
        return -errno;
    }
    return 0;
}

/* The process group, falling back to the process itself: setpgid() in the
 * child can lose a race with exec, and a stop must not silently reach nobody
 * because of it. */
static int group(pid_t pid, int sig)
{
    int rc = one(-pid, sig);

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
