/*
 * Ending what is left of the machine.
 *
 * See include/helmsman/leftover.h for the contract. The split here is the same
 * one the rest of the boot code uses: the sequence lives here and is written
 * once, the outside world is a set of function pointers, and the real
 * implementations are the last forty lines.
 */
#include "helmsman/compat.h"
#include "helmsman/file.h"
#include "helmsman/leftover.h"
#include "helmsman/log.h"
#include "helmsman/scope.h"

#include <errno.h>
#include <dirent.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <time.h>
#include <unistd.h>

#include <sys/wait.h>

/*
 * Wait for `pids` to leave, but not for long: the answer is "who is still
 * here", and the caller decides what that means.
 */
static size_t wait_until_gone(const struct hs_leftover_ops *ops, void *user,
                              const pid_t *pids, size_t n, bool *gone,
                              size_t *left, unsigned budget_ms,
                              unsigned step_ms)
{
    unsigned waited = 0;
    size_t i;

    *left = 0;
    for (i = 0; i < n; i++)
        *left += gone[i] ? 0 : 1;
    while (*left > 0 && waited < budget_ms) {
        unsigned step = step_ms;

        if (step > budget_ms - waited)
            step = budget_ms - waited;
        ops->wait_ms(step, user);
        waited += step;
        *left = 0;
        for (i = 0; i < n; i++) {
            if (!gone[i] && !ops->alive(pids[i], user))
                gone[i] = true;
            if (!gone[i])
                (*left)++;
        }
    }
    return *left;
}

/*
 * Wait for the subtree to empty, by the kernel's own count.
 *
 * Not the same question as wait_until_gone(): that one asks about the pids we
 * listed, and a process forked on the way out was never listed. cgroup.events
 * counts the subtree, including what appeared after the snapshot. A zombie
 * still counts as populated, so the reaper runs between polls.
 *
 * The budget is a bound, not a promise: whatever is still there when it runs
 * out is reported, not waited for again.
 */
static void wait_scope_empty(const struct hs_scope *scope,
                             const struct hs_leftover_ops *ops, void *user,
                             unsigned budget_ms)
{
    unsigned waited = 0;

    while (!hs_scope_empty(scope) && waited < budget_ms) {
        unsigned step = 50;

        if (step > budget_ms - waited)
            step = budget_ms - waited;
        if (ops->reap)
            ops->reap(user);
        ops->wait_ms(step, user);
        waited += step;
    }
    if (ops->reap)
        ops->reap(user);
}

/*
 * The processes that appear after the list was taken.
 *
 * A parent forks on its way out and leaves a child no list ever held. The
 * blunt answer is one write to cgroup.kill, and it is the wrong first move:
 * it ends processes nobody named, including whatever happened to be flushing
 * data in the same subtree, and a log line about "the subtree" is not an
 * account of what was ended. So each one is treated the way a service is --
 * SIGTERM, a moment, then SIGKILL -- one at a time, and the write is kept for
 * the case where they keep forking.
 *
 * Bounded on purpose. A process that forks faster than we can signal is a fork
 * storm; past the cap we stop keeping score and say so, which is the caller's
 * cue to reach for the write.
 */
#define HS_SWEEP_MAX 256
#define HS_SWEEP_STEP_MS 50

struct swept_pid {
    pid_t pid;
    bool escalated; /* SIGKILL already sent: asking again is noise */
};

struct sweep {
    struct swept_pid seen[HS_SWEEP_MAX];
    size_t n;
    size_t ended; /* signalled for the first time by this pass */
    bool capped;  /* more than HS_SWEEP_MAX: no longer keeping score */
};

static bool sweep_known(const struct sweep *sw, pid_t pid, size_t *at)
{
    size_t i;

    for (i = 0; i < sw->n; i++) {
        if (sw->seen[i].pid == pid) {
            *at = i;
            return true;
        }
    }
    return false;
}

/* One round: whatever the list says is running now, treated once. `asked` is
 * what appeared for the first time; the return value is whether this round did
 * anything at all, which is what tells the caller it is finished. */
static bool sweep_round(const struct hs_scope *scope,
                        const struct hs_leftover_ops *ops, void *user,
                        struct sweep *sw, struct hs_leftover_report *rep,
                        size_t *asked)
{
    pid_t *found = NULL;
    size_t m = 0;
    size_t i;
    bool did = false;

    /* The same list the pass started from, taken again -- not a second
     * opinion. With a scope that is the subtree, and it is already current: a
     * child forked while we were waiting is in it before any snapshot could
     * be. Without one, /proc is the only table there is. */
    if (scope) {
        if (hs_scope_pids(scope, &found, &m) < 0)
            return false;
    } else if (ops->list(&found, &m, user) < 0) {
        return false;
    }
    if (!found)
        return false;
    for (i = 0; i < m; i++) {
        size_t at = 0;
        int src;

        if (sweep_known(sw, found[i], &at)) {
            if (sw->seen[at].escalated)
                continue; /* asked twice already: it is not listening */
            if (!ops->alive(found[i], user))
                continue;
            if (ops->send(found[i], SIGKILL, user) == 0)
                sw->seen[at].escalated = true;
            did = true;
            continue;
        }
        if (sw->n == HS_SWEEP_MAX) {
            sw->capped = true;
            continue;
        }
        if (!ops->alive(found[i], user))
            continue;
        /* First sighting: the gentle signal, as for any service. */
        src = ops->send(found[i], SIGTERM, user);
        if (src < 0 && src != -ESRCH)
            rep->refused++;
        sw->seen[sw->n].pid = found[i];
        sw->seen[sw->n].escalated = false;
        sw->n++;
        (*asked)++;
        did = true;
    }
    free(found);
    return did;
}

/* Nothing left in the subtree, from wherever we are standing: the kernel's
 * count when we are outside it, and "only this process" when we could not
 * leave. The second one cannot be asked of cgroup.events -- it counts us. */
static bool alone_in(const struct hs_scope *scope, bool can_kill_all)
{
    if (hs_scope_empty(scope))
        return true;
    return !can_kill_all && hs_scope_alone(scope);
}

/*
 * The processes on this machine that this pass is not ending, because they are
 * not in the subtree. Read-only, best effort, and deliberately just a number:
 * a container runtime that moved its processes out of our cgroup made a
 * decision, and the shutdown's job is to respect it, not to audit it. The
 * count exists so that "nothing left running" cannot be read as "the machine
 * was empty".
 */
static size_t count_outside(const struct hs_scope *scope,
                            const struct hs_leftover_ops *ops, void *user)
{
    pid_t *all = NULL;
    pid_t *ours = NULL;
    size_t na = 0;
    size_t no = 0;
    size_t i;
    size_t out = 0;

    if (ops->list(&all, &na, user) < 0)
        return 0;
    if (hs_scope_pids(scope, &ours, &no) < 0)
        no = 0;
    for (i = 0; i < na; i++) {
        size_t j;
        bool mine = false;

        for (j = 0; j < no && !mine; j++)
            mine = ours[j] == all[i];
        if (!mine && ops->alive(all[i], user))
            out++;
    }
    free(all);
    free(ours);
    return out;
}

int hs_leftover_scope_end(const struct hs_scope *scope,
                          const struct hs_leftover_ops *ops, void *user,
                          unsigned grace_ms, unsigned wait_ms,
                          struct hs_leftover_report *out)
{
    struct hs_leftover_report rep = { 0, 0, 0, 0, 0, 0, 0, false, false, false };
    pid_t *pids = NULL;
    bool *gone = NULL;
    size_t n = 0;
    size_t left = 0;
    size_t i;
    int rc;

    if (!ops || !ops->list || !ops->send || !ops->alive || !ops->wait_ms)
        return -EINVAL;
    /*
     * One list, and when there is a scope it is the scope's. /proc answers
     * "every process on this machine", and on this machine not everything is
     * ours: a container runtime moves its containers out of our subtree
     * precisely so that ending our boot does not end them. Reading /proc here
     * would overrule a boundary the kernel is already keeping, and ending
     * those processes is the one thing this pass must not do -- so it ends the
     * subtree and counts the rest.
     *
     * What the boot chain left behind is not a hole in that: those processes
     * were adopted into the scope at S5.4 (hs_leftover_adopt_wave), so "the
     * subtree" already contains them. Without a scope there is only /proc,
     * which is the degraded answer and says so in the report.
     */
    if (scope) {
        /* Fail closed. A scope that exists and cannot be read is not the same
         * machine as no scope at all: the first is a boundary we cannot see
         * through, the second is a machine with no boundary to keep. Widening
         * the second into /proc is right; doing it for the first would turn a
         * permission problem into a global kill. So an unreadable subtree ends
         * nothing and says so, and the shutdown goes on to the mounts. What is
         * left behind is not abandoned: the container runtime has its own last
         * word over the whole subtree, and we only declined to take a boundary
         * we could not see. */
        rc = hs_scope_pids(scope, &pids, &n);
        if (rc < 0)
            return rc;
        rep.by_cgroup = true;
    } else {
        rc = ops->list(&pids, &n, user);
        if (rc < 0)
            return rc;
    }
    rep.found = n;
    /* calloc(0) is allowed to return NULL and "nothing of ours is running" is a
     * real answer; one slot keeps the loops over an empty range harmless and
     * the sweep at the end is still attempted -- the snapshot is not the
     * subtree. */
    gone = calloc(n ? n : 1, sizeof(*gone));
    if (!gone) {
        free(pids);
        return -ENOMEM;
    }

    for (i = 0; i < n; i++) {
        int src;

        if (!ops->alive(pids[i], user)) {
            gone[i] = true; /* left between being listed and being asked */
            continue;
        }
        src = ops->send(pids[i], SIGTERM, user);
        if (src == 0) {
            rep.termed++;
            continue;
        }
        if (src == -ESRCH) {
            gone[i] = true; /* it left on its own between the two calls */
            continue;
        }
        /* Not allowed to ask -- EPERM, or something stranger. It is still
         * running, so it stays in the set: the escalation tries again below
         * and the report says what happened instead of assuming it left. */
        rep.refused++;
    }
    wait_until_gone(ops, user, pids, n, gone, &left, grace_ms, 100);
    if (left > 0) {
        for (i = 0; i < n; i++) {
            int src;

            if (gone[i])
                continue;
            src = ops->send(pids[i], SIGKILL, user);
            if (src == 0)
                rep.killed++;
            else if (src == -ESRCH)
                gone[i] = true;
        }
    }
    /*
     * What is left is answered by the same list, taken again -- and where
     * there is a scope, by the kernel's own count of it.
     *
     * `left` counts the processes the first list held. A parent that forks on
     * its way out leaves a child nobody listed; by the end of the grace period
     * the parent is gone and `left` is zero, so a decision gated on it would
     * skip exactly the case this pass exists for. So the pass does not stop on
     * `left`: it keeps taking the list again and ends whatever is in it, and
     * the list it takes is the subtree's when there is one. The subtree is
     * stepped out of first -- it contains this process, and "is the subtree
     * empty" cannot be true while we are still in it. Killing ourselves before
     * the mounts come down is the failure this file exists to prevent, so a
     * scope we cannot leave is a scope we do not write to.
     */
    {
        struct sweep sw;
        unsigned waited = 0;
        /* Being in the subtree and being able to leave it are two different
         * questions, and only the second one gates cgroup.kill. A PID 1 that
         * cannot leave is still inside, and still must not be handed a
         * subtree-wide write -- but it does not lose the list: the sweep keeps
         * going by pid, which never touches us (hs_scope_pids drops this
         * process), and "nothing left but me" is its stopping condition
         * instead of the kernel's count. What must not happen is falling back
         * to /proc here: that would be the boundary failing open. */
        bool in_scope = rep.by_cgroup;
        bool can_kill_all = in_scope && hs_scope_leave(scope) == 0;

        (void)memset(&sw, 0, sizeof(sw));
        /* The first list is in the sweep already: it has had its SIGTERM and,
         * if it is still here, its SIGKILL. Seeding keeps this pass from asking
         * a second time and counting it as new work. */
        for (i = 0; i < n && sw.n < HS_SWEEP_MAX; i++) {
            sw.seen[sw.n].pid = pids[i];
            sw.seen[sw.n].escalated = !gone[i];
            sw.n++;
        }
        if (n > HS_SWEEP_MAX)
            sw.capped = true;
        /* One at a time, and only what the list still holds. A round that found
         * nothing to do ends the pass when there is nothing left to wait for:
         * the subtree empty, or -- without one -- the list empty. */
        while (!sw.capped) {
            size_t asked = 0;
            bool did;

            did = sweep_round(in_scope ? scope : NULL, ops, user, &sw, &rep,
                              &asked);
            rep.swept += asked;
            if (ops->reap)
                ops->reap(user);
            left = 0;
            for (i = 0; i < n; i++) {
                if (!gone[i] && !ops->alive(pids[i], user))
                    gone[i] = true;
                if (!gone[i])
                    left++;
            }
            if (!did && (in_scope ? alone_in(scope, can_kill_all) : left == 0))
                break;
            if (waited >= wait_ms)
                break;
            {
                unsigned step = HS_SWEEP_STEP_MS;

                if (step > wait_ms - waited)
                    step = wait_ms - waited;
                ops->wait_ms(step, user);
                waited += step;
            }
        }
        /* Only now, and only if they are still there: the subtree in one
         * write. A fork storm is the one thing a per-process pass cannot
         * outrun, and a machine that will not go down because of one is the
         * worse failure. */
        if (can_kill_all && !hs_scope_empty(scope) &&
            hs_scope_kill(scope) == 0) {
            rep.cg_killed = true;
            wait_scope_empty(scope, ops, user, wait_ms);
        }
        if (in_scope) {
            /* The other half of "the subtree is the machine": what it does not
             * hold is somebody else's, and is left alone -- but counted, so
             * the log can say the machine went down with other people's
             * processes still running instead of implying it was empty. */
            rep.outside = count_outside(scope, ops, user);
            if (alone_in(scope, can_kill_all)) {
                left = 0;
            } else {
                /* The kernel's count beats our poll, and `survived` cannot
                 * speak for a process the list never held -- that is what this
                 * flag is for. */
                rep.scope_populated = true;
            }
        }
    }
    rep.survived = left;
    free(gone);
    free(pids);
    if (out)
        *out = rep;
    return 0;
}

int hs_leftover_end(const struct hs_leftover_ops *ops, void *user,
                    unsigned grace_ms, unsigned wait_ms,
                    struct hs_leftover_report *out)
{
    return hs_leftover_scope_end(NULL, ops, user, grace_ms, wait_ms, out);
}

