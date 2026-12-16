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
#include "helmsman/unit.h"
#include "helmsman/supervise.h"
#include "helmsman/unit.h"

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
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
/* The name of a unit as a directory may spell it. One implementation, shared
 * with mount unit names: two dialects in one tree is how a name stops being a
 * reliable key (DESIGN 10.5). */
static bool leaf_name(const char *name, char *out, size_t cap)
{
    return hs_unit_name_escape(name, out, cap);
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
    char parent[HS_SCOPE_PATH_MAX];
    const char *base = root();
    const char *slash;
    size_t n;

    if (access(base, W_OK | X_OK) == 0)
        return true;
    /* Not there yet is the normal answer before the first unit starts: this
     * manager makes the slice itself (see hs_cgroup_unit_setup). The honest
     * question is therefore whether the directory that would hold it accepts
     * a mkdir -- otherwise every boot would be told "no cgroups" by the one
     * component responsible for making them. */
    slash = strrchr(base, '/');
    if (!slash || slash == base)
        return false;
    n = (size_t)(slash - base);
    if (n + 1 > sizeof(parent))
        return false;
    memcpy(parent, base, n);
    parent[n] = '\0';
    return access(parent, W_OK | X_OK) == 0;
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
    svc->cg_miss = false;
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
    /* The slice is this manager's to make. On a boot where helmsman is PID 1
     * there is no runtime above it to have delegated one, and a parent that
     * never appears means every unit degrades forever -- the feature would be
     * present in the source and absent on the machine it was written for. */
    if (mkdir(root(), 0755) != 0 && errno != EEXIST) {
        degrade(-errno);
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

/*
 * cgroup.kill is a request, not a fact: the kernel delivers SIGKILL and the
 * tasks leave when they are next scheduled. Asking cgroup.events on the next
 * line answers "populated 1" for a subtree whose every member is already
 * dying, and the release then reports stragglers that do not exist and gives
 * up a directory it could have removed. 5ms a try, 20 tries.
 *
 * That wait is synchronous and runs in the loop: it holds the loop for up to
 * 100ms per released scope, and services released together queue behind one
 * another. Said plainly because an earlier version of this comment claimed the
 * opposite, and then justified the cost with `TimeoutStopSec=` -- which only
 * explains the requested-stop path. Release runs after every end: a requested
 * stop, a crash, a clean exit, a failed start. So the cost is stated on its own
 * terms instead.
 *
 * It is paid only where there is something to wait for. A scope with nothing
 * in it answers the first read and returns -- no sleep, no measurable delay,
 * which is the common case for a clean exit. The whole 100ms is spent only
 * when the subtree still holds processes that were just sent SIGKILL, and
 * those have to leave before the directory can be removed by anyone. The
 * alternative is not "no wait": it is rmdir(EBUSY) now, and a directory nobody
 * will ever look at again. Moving the wait off the loop (a timer that retries
 * the release, a poll on cgroup.events) is the honest way to buy the latency
 * back, at the price of a state machine on the release path -- where a mistake
 * leaves exactly that abandoned directory.
 *
 * Where that latency belongs is the other half of the decision. A requested
 * stop pays it because the alternative is a straggler report about a subtree
 * that emptied 60ms later: a false statement, and one that costs a generation
 * of the directory. A shutdown pays it once per released scope, one after
 * another: a hundred stops, each able to spend its full 200ms, are twenty
 * seconds before unmounting even begins. So a shared budget for the whole
 * shutdown (or a timer that retries the release) has a reason to exist on that
 * path and not on this one -- and the arithmetic only hurts after something
 * refuses to die under SIGKILL, which is the case that has not been seen yet.
 */
/* How long a stop waits for a killed subtree to disappear: 40 x 5 ms, and only
 * ever spent in full when something really is still inside. It used to be 20
 * (100 ms), which was close enough to the delays a test uses to flip
 * `populated` that a loaded runner reported "still holding processes" about a
 * subtree that had emptied 60 ms later -- and SIGKILL followed by the kernel
 * reclaiming the task is not instant on a busy machine either. */
#define HS_REAP_TRIES 40
#define HS_REAP_NS 5000000L

static bool wait_empty(const struct hs_scope *s)
{
    struct timespec nap;
    unsigned i;

    nap.tv_sec = 0;
    nap.tv_nsec = HS_REAP_NS;
    for (i = 0; i < HS_REAP_TRIES; i++) {
        if (hs_scope_empty(s))
            return true;
        (void)nanosleep(&nap, NULL);
    }
    return hs_scope_empty(s);
}

/* Kill what is left, if this unit's KillMode= says a stop reaches beyond the
 * main process.
 *
 * Three answers, because two were being printed as one: 0 nothing left,
 * 1 `left` processes are still inside, -1 the subtree could not be read. The
 * third used to come out as "1 process(es) outlived the stop" -- a count
 * invented by an errno, pointing whoever reads the log at the wrong thing. */
static int reap(struct hs_service *svc, size_t *left)
{
    pid_t *pids = NULL;
    size_t n = 0;
    size_t i;

    *left = 0;
    if (hs_scope_empty(&svc->cg))
        return 0;
    if (svc->cfg.kill_mode == HS_KILL_PROCESS ||
        svc->cfg.kill_mode == HS_KILL_NONE) {
        /* The unit said this process group is its own business, and outside a
         * stop there is no deadline to overrule it with. Count them, say so,
         * and leave the directory where the next look can find it. */
        if (hs_scope_pids(&svc->cg, &pids, &n) != 0)
            return -1;
        free(pids);
        *left = n;
        return n > 0 ? 1 : 0;
    }
    if (svc->cg.have_kill) {
        (void)hs_scope_kill(&svc->cg);
    } else {
        if (hs_scope_pids(&svc->cg, &pids, &n) != 0)
            return -1;
        for (i = 0; i < n; i++) {
            if (pids[i] > 1 && pids[i] != getpid())
                (void)kill(pids[i], SIGKILL);
        }
        free(pids);
    }
    if (wait_empty(&svc->cg))
        return 0;
    if (hs_scope_pids(&svc->cg, &pids, &n) != 0)
        return -1;
    *left = n;
    free(pids);
    return n > 0 ? 1 : 0;
}

void hs_cgroup_unit_release(struct hs_service *svc)
{
    size_t left = 0;
    int rc;

    if (!svc || !svc->cg_on)
        return;
    rc = reap(svc, &left);
    if (rc < 0) {
        hs_log(HS_LOG_WARN,
               "service %s: could not read %s; kept it, the stop may not have "
               "reached everything",
               svc->name, svc->cg.dir);
        svc->cg_on = false;
        return;
    }
    if (rc > 0) {
        hs_log(HS_LOG_WARN,
               "service %s: %zu process(es) outlived the stop, kept in %s",
               svc->name, left, svc->cg.dir);
        svc->cg_on = false;
        return;
    }
    (void)hs_scope_remove(&svc->cg);
    svc->cg_on = false;
}
