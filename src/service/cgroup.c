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
#include <sys/stat.h>
#include <unistd.h>

/* Said once per run: a hundred services on the same machine would otherwise
 * repeat one fact a hundred times. */
static bool said_unavailable;

/*
 * One directory per unit, per generation -- and the two ways a name can make
 * that untrue.
 *
 * A unit name came from a file name, so it can hold almost any byte: only '/'
 * and whitespace are refused, and the template form foo@instance.service is
 * legitimate. The directory name has to be a name the kernel accepts, so the
 * spelling is a transliteration, and a transliteration that maps two names to
 * one directory is the one outcome worth ruling out: it would put two services
 * under one cgroup.kill. Mapping every unusual byte to '_' does exactly that
 * (a:b and a*b would share a directory here), so the mapping is reversible
 * instead: '%' plus two hex digits, and '%' itself is encoded so the escape
 * cannot be forged. A name that does not fit after encoding gets no scope --
 * it is not truncated, because a truncated name is a collision by another
 * route.
 */
static bool leaf_name(const char *name, char *out, size_t cap)
{
    static const char hex[] = "0123456789abcdef";
    size_t i;
    size_t o = 0;

    for (i = 0; name[i] != '\0'; i++) {
        unsigned char c = (unsigned char)name[i];

        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '@' ||
            c == '-') {
            if (o + 1 >= cap)
                return false;
            out[o++] = (char)c;
        } else {
            if (o + 3 >= cap)
                return false;
            out[o++] = '%';
            out[o++] = hex[c >> 4];
            out[o++] = hex[c & 0xf];
        }
    }
    out[o] = '\0';
    return true;
}

/* Is a directory that is already there ours to reuse? Only when the kernel
 * says it holds nothing: an empty directory carries no generation with it, but
 * a populated one is the last generation's, and adopting it would put two
 * generations of one unit in one cgroup.kill -- the new one's stop would end
 * the old one's stragglers, and the old stragglers would look like the new
 * service. */
static bool adoptable(const char *dir)
{
    struct hs_scope probe;

    if (hs_scope_open(&probe, dir) <= 0)
        return false; /* not a cgroup: not something to adopt at all */
    return hs_scope_empty(&probe);
}

/* One line, once per run: a hundred services on a machine without delegation
 * would otherwise repeat one fact a hundred times. */
static void degrade(int err)
{
    if (said_unavailable)
        return;
    said_unavailable = true;
    hs_log_errno(HS_LOG_NOTICE, err,
                 "per-service cgroups unavailable, using process groups");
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
    char leaf[HS_CGROUP_NAME_MAX];
    char dir[HS_SCOPE_PATH_MAX];
    unsigned gen;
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
    if (!leaf_name(svc->name, leaf, sizeof(leaf))) {
        hs_log(HS_LOG_NOTICE,
               "service %s: name too long once spelled for the slice, no scope",
               svc->name);
        return 0;
    }
    /* The base name first, then .1 .2 ... past whatever generations are still
     * holding a directory only because their stragglers outlived them. */
    for (gen = 0; gen < HS_CGROUP_GENERATIONS; gen++) {
        if (gen == 0)
            n = snprintf(dir, sizeof(dir), "%s/%s", root(), leaf);
        else
            n = snprintf(dir, sizeof(dir), "%s/%s.%u", root(), leaf, gen);
        if (n < 0 || (size_t)n >= sizeof(dir))
            return -ENAMETOOLONG;
        if (mkdir(dir, 0755) == 0) {
            /* Fresh: an object of this generation, made here. */
        } else if (errno != EEXIST) {
            /* EROFS and EPERM are the two a container gives back, and both
             * mean the same thing: no delegation, so no scope. */
            degrade(-errno);
            return 0;
        } else if (!adoptable(dir)) {
            /* Someone's processes are in there. Leave it to them and take the
             * next name; adopting it would be the mixing this file exists to
             * prevent. Said at NOTICE, once per start, because a machine that
             * keeps doing this wants the directory named. */
            hs_log(HS_LOG_NOTICE,
                   "service %s: %s is still held by an earlier generation, "
                   "not reusing it",
                   svc->name, dir);
            continue;
        }
        rc = hs_scope_open(&svc->cg, dir);
        if (rc <= 0) {
            /* A directory that is not a cgroup: made just now, so it is ours
             * to take back; the next candidate would answer the same. */
            if (rc == 0)
                (void)hs_scope_remove(&svc->cg);
            degrade(rc == 0 ? -ENOENT : rc);
            return 0;
        }
        svc->cg_on = true;
        return 0;
    }
    hs_log(HS_LOG_WARN,
           "service %s: %u generations of %s are still held, starting without "
           "a scope",
           svc->name, (unsigned)HS_CGROUP_GENERATIONS, leaf);
    return 0;
}

/* The child joins by writing its own pid, and that write can fail: a directory
 * whose cgroup.procs is not writable, a machine that delegated the parent but
 * not this, a race with an operator. The manager cannot see the write, so it
 * looks: either the pid is in the directory and the scope is this unit's, or it
 * is not and the scope is a promise nothing is keeping. */
void hs_cgroup_unit_verify(struct hs_service *svc, pid_t pid)
{
    pid_t *pids = NULL;
    size_t n = 0;
    size_t i;
    bool found = false;

    if (!svc || !svc->cg_on || pid <= 0)
        return;
    if (hs_scope_pids(&svc->cg, &pids, &n) != 0) {
        found = false;
    } else {
        for (i = 0; i < n; i++)
            if (pids[i] == pid)
                found = true;
        free(pids);
    }
    if (found)
        return;
    hs_log(HS_LOG_WARN,
           "service %s: did not join %s; stops reach the process group",
           svc->name, svc->cg.dir);
    svc->cg_on = false;
    /* Empty by definition -- this generation never got in -- so this only
     * takes the directory away. A straggler from an older generation would
     * make rmdir fail, which is the answer we want anyway. */
    (void)hs_scope_remove(&svc->cg);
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
