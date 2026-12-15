/*
 * The per-service half of the cgroup support: see cgroup.h for why it exists.
 *
 * Two moments. Setup runs just before the child is forked, so the directory
 * exists by the time there is a process to put in it. Release runs when the
 * unit is down, which for a restart is the same moment: a new generation gets
 * a new directory, and whatever the old one left behind is dealt with before
 * the new one can hide among it.
 *
 * Everything here is allowed to fail without failing the unit. A container
 * without a delegated hierarchy is a normal place to run a service manager,
 * and the promise made to the user in that case -- the process group, the same
 * as before this file existed -- is one the manager can keep.
 */
#include "helmsman/compat.h"

#include "helmsman/cgroup.h"
#include "helmsman/log.h"
#include "helmsman/scope.h"
#include "helmsman/service.h"
#include "helmsman/supervise.h"
#include "helmsman/unit.h"

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* Said once per run: a hundred services on the same machine would otherwise
 * repeat one fact a hundred times. */
static bool said_unavailable;

/*
 * One directory per unit. A unit name cannot contain a slash (it came from a
 * file name), but it can contain almost anything else, and the template form
 * foo@instance.service is legitimate, so only what is clearly safe is kept and
 * the rest becomes '_'. Two names that collide after that would share a
 * directory, which is the one outcome worth avoiding: it would put two
 * services under one cgroup.kill.
 */
static void leaf_name(const char *name, char *out, size_t cap)
{
    size_t i;

    for (i = 0; name[i] != '\0' && i + 1 < cap; i++) {
        unsigned char c = (unsigned char)name[i];

        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '@' ||
            c == '-')
            out[i] = (char)c;
        else
            out[i] = '_';
    }
    out[i] = '\0';
}

/* A test tree points this at a directory of its own, where mkdir works and
 * cgroup.procs is an ordinary file: that is the only way to exercise this half
 * of the contract on a machine whose /sys/fs/cgroup is read-only. A real boot
 * never sets it. Same rule as hs_scope_open(): the path is not assembled behind
 * the caller's back when the caller asked for a different world. */
static const char *root(void)
{
    const char *env = getenv("HELMSMAN_CGROUP_ROOT");

    return env != NULL && env[0] != '\0' ? env : HS_CGROUP_ROOT;
}

bool hs_cgroup_available(void)
{
    return access(root(), W_OK | X_OK) == 0;
}

int hs_cgroup_unit_setup(struct hs_service *svc)
{
    char dir[HS_SCOPE_PATH_MAX];
    char leaf[HS_CGROUP_NAME_MAX];
    int n;
    int rc;

    if (!svc)
        return -EINVAL;
    /* Already in one: a second call in the same generation must not reset
     * cg_on, or the directory would be adopted again while the child that
     * joined it is still running. */
    if (svc->cg_on)
        return 0;
    svc->cg_on = false;
    /* An internal unit has no process of its own, so there is nothing to put
     * in a directory. */
    if (svc->cfg.type == HS_SVC_TYPE_INTERNAL)
        return 0;
    leaf_name(svc->name, leaf, sizeof(leaf));
    n = snprintf(dir, sizeof(dir), "%s/%s", root(), leaf);
    if (n < 0 || (size_t)n >= sizeof(dir))
        return -ENAMETOOLONG;
    rc = hs_scope_mkdir(&svc->cg, dir);
    if (rc < 0) {
        /* EROFS and EPERM are the two a container gives back, and both mean
         * the same thing: no delegation, so no scope. */
        if (!said_unavailable) {
            said_unavailable = true;
            hs_log_errno(HS_LOG_NOTICE, -rc,
                         "per-service cgroups unavailable, using process groups");
        }
        return 0;
    }
    svc->cg_on = true;
    return 0;
}

/* Kill what is left, if this unit's KillMode= says a stop reaches beyond the
 * main process. Returns how many processes remain afterwards. */
static size_t reap(struct hs_service *svc)
{
    pid_t *pids = NULL;
    size_t n = 0;
    size_t i;

    if (hs_scope_empty(&svc->cg))
        return 0;
    if (svc->cfg.kill_mode == HS_KILL_PROCESS ||
        svc->cfg.kill_mode == HS_KILL_NONE) {
        /* The unit said this process group is its own business, and outside a
         * stop there is no deadline to overrule it with. Count them, say so,
         * and leave the directory where the next look can find it. */
        if (hs_scope_pids(&svc->cg, &pids, &n) != 0)
            return 1;
        free(pids);
        return n;
    }
    if (svc->cg.have_kill) {
        (void)hs_scope_kill(&svc->cg);
    } else if (hs_scope_pids(&svc->cg, &pids, &n) == 0) {
        for (i = 0; i < n; i++) {
            if (pids[i] > 1 && pids[i] != getpid())
                (void)kill(pids[i], SIGKILL);
        }
        free(pids);
    }
    return hs_scope_empty(&svc->cg) ? 0 : 1;
}

void hs_cgroup_unit_release(struct hs_service *svc)
{
    size_t left;

    if (!svc || !svc->cg_on)
        return;
    left = reap(svc);
    if (left > 0) {
        hs_log(HS_LOG_WARN,
               "service %s: %zu process(es) outlived the stop, kept in %s",
               svc->name, left, svc->cg.dir);
        svc->cg_on = false;
        return;
    }
    (void)hs_scope_remove(&svc->cg);
    svc->cg_on = false;
}
