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

/* Reads the state character out of /proc/<pid>/stat: "1234 (name) S ...".
 * The name can contain spaces and parentheses, so the state is whatever
 * follows the last ')'. Returns 0, or -errno. */
static int proc_state(pid_t pid, char *state)
{
    char path[64];
    char *text;
    size_t len = 0;
    char *close;
    int rc = 0;

    (void)snprintf(path, sizeof(path), "/proc/%ld/stat", (long)pid);
    text = hs_file_read(path, 4096, &len);
    if (!text)
        return -errno;
    close = strrchr(text, ')');
    if (!close || close[1] != ' ' || close[2] == '\0')
        rc = -EINVAL;
    else
        *state = close[2];
    free(text);
    return rc;
}

/* A kernel thread has no executable: readlink(/proc/<pid>/exe) fails with
 * ENOENT. Signalling one is harmless and pointless, and this keeps the log
 * honest about what was ended. */
static bool is_kernel_thread(pid_t pid)
{
    char path[64];
    char buf[2];

    (void)snprintf(path, sizeof(path), "/proc/%ld/exe", (long)pid);
    if (readlink(path, buf, sizeof(buf)) >= 0)
        return false;
    return errno == ENOENT;
}

enum hs_proc_kind hs_leftover_kind(pid_t pid)
{
    char state = '?';

    if (pid <= 0)
        return HS_PROC_GONE;
    if (proc_state(pid, &state) < 0)
        return HS_PROC_GONE;
    if (state == 'Z')
        return HS_PROC_ZOMBIE;
    if (is_kernel_thread(pid))
        return HS_PROC_KTHREAD;
    return HS_PROC_ALIVE;
}

int hs_leftover_signal(pid_t pid, int sig)
{
    if (kill(pid, sig) != 0)
        return -errno;
    return 0;
}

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

/* Append `more` to `*v`, skipping anything already in it. The two lists
 * overlap by design -- a process we started is in both -- and a pid signalled
 * twice is only a wasted kill(2), but a pid counted twice would make the
 * report lie about how many processes there were. */
static int merge_pids(pid_t **v, size_t *n, const pid_t *more, size_t m)
{
    size_t i;
    size_t j;

    if (m == 0)
        return 0;
    for (i = 0; i < m; i++) {
        bool seen = false;

        for (j = 0; j < *n; j++) {
            if ((*v)[j] == more[i]) {
                seen = true;
                break;
            }
        }
        if (seen)
            continue;
        {
            pid_t *grown = realloc(*v, (*n + 1) * sizeof(**v));

            if (!grown)
                return -ENOMEM;
            *v = grown;
            (*v)[(*n)++] = more[i];
        }
    }
    return 0;
}

int hs_leftover_scope_end(const struct hs_scope *scope,
                          const struct hs_leftover_ops *ops, void *user,
                          unsigned grace_ms, unsigned wait_ms,
                          struct hs_leftover_report *out)
{
    struct hs_leftover_report rep = { 0, 0, 0, 0, 0, false, false, false };
    pid_t *pids = NULL;
    pid_t *scoped = NULL;
    bool *gone = NULL;
    size_t n = 0;
    size_t m = 0;
    size_t left = 0;
    size_t i;
    int rc;

    if (!ops || !ops->list || !ops->send || !ops->alive || !ops->wait_ms)
        return -EINVAL;
    /*
     * Two lists, and both are needed. /proc is everything that is running,
     * including a process that moved itself to another cgroup -- a container
     * runtime puts its containers somewhere else. The scope is what this boot
     * started, and it is the only one the kernel can end in a single write and
     * report empty afterwards. Neither alone is the machine, so the answer is
     * the union, and the report says whether the scope was available.
     */
    rc = ops->list(&pids, &n, user);
    if (rc < 0)
        return rc;
    if (scope && hs_scope_pids(scope, &scoped, &m) == 0) {
        rep.by_cgroup = true;
        rc = merge_pids(&pids, &n, scoped, m);
        free(scoped);
        if (rc < 0) {
            free(pids);
            return rc;
        }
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
     * The last act is the subtree, and it is not conditional on `left`.
     *
     * `left` counts the processes we listed. A parent that forks on its way
     * out leaves a child nobody listed; by the time the grace period is over
     * the parent is gone, `left` is zero, and a write gated on `left > 0`
     * would skip exactly the case a cgroup exists to catch. So the write
     * happens whenever there is a scope that can take it -- cheap on an empty
     * subtree, and the kernel's answer afterwards is worth having either way.
     *
     * It is not a replacement for the signals above: it ends the subtree,
     * which is where a process that forked between the list and the kill ends
     * up, and it is also how the machine is declared empty. Step out first --
     * the subtree contains this process, and killing ourselves before the
     * mounts come down is the failure this file exists to prevent.
     */
    if (scope && hs_scope_leave(scope) == 0 && hs_scope_kill(scope) == 0)
        rep.cg_killed = true;
    if (rep.cg_killed) {
        /* The kernel's count beats our poll: a pid we cannot see any more is
         * not the same as a subtree the kernel has not finished emptying. */
        wait_scope_empty(scope, ops, user, wait_ms);
        if (hs_scope_empty(scope)) {
            left = 0;
        } else {
            rep.scope_populated = true;
            left = 0;
            for (i = 0; i < n; i++) {
                if (!gone[i] && ops->alive(pids[i], user))
                    left++;
            }
        }
    } else if (left > 0) {
        /* No subtree to end, so the pid list is the only answer there is.
         * Whatever is left when the wait is over is reported, not hidden: a
         * machine without cgroup.kill can only end what it was able to see. */
        wait_until_gone(ops, user, pids, n, gone, &left, wait_ms, 50);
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

/* ---- the real machine ---------------------------------------------------- */

/* The list does not signal anything, so it is safe to call and safe to test.
 * A directory that cannot be finished being read is an error, not a short
 * list: "these are all the processes" and "these are the ones I got through"
 * are not the same answer, and the caller acts on the difference. */
int hs_leftover_list_dir(const char *dir, pid_t **pids, size_t *n)
{
    pid_t self = getpid();
    pid_t *v = NULL;
    size_t count = 0;
    size_t cap = 0;
    DIR *d;

    if (!dir || !pids || !n)
        return -EINVAL;
    d = opendir(dir);
    if (!d)
        return -errno;
    for (;;) {
        struct dirent *de;
        long pid;
        char *end;

        errno = 0;
        de = readdir(d);
        if (!de) {
            int err = errno;

            if (err != 0) {
                free(v);
                (void)closedir(d);
                return -err;
            }
            break;
        }
        if (de->d_name[0] < '0' || de->d_name[0] > '9')
            continue;
        pid = strtol(de->d_name, &end, 10);
        if (*end != '\0' || pid <= 1 || pid == (long)self)
            continue;
        if (hs_leftover_kind((pid_t)pid) != HS_PROC_ALIVE)
            continue;
        if (count == cap) {
            size_t want = cap ? cap * 2 : 32;
            pid_t *grown = realloc(v, want * sizeof(*grown));

            if (!grown) {
                free(v);
                (void)closedir(d);
                return -ENOMEM;
            }
            v = grown;
            cap = want;
        }
        v[count++] = (pid_t)pid;
    }
    (void)closedir(d);
    *pids = v;
    *n = count;
    return 0;
}

int hs_leftover_list_rest(pid_t **pids, size_t *n)
{
    return hs_leftover_list_dir("/proc", pids, n);
}

/* kill(pid, 0) answers "could I signal it", which a zombie also says yes to.
 * The kind is the part that knows the difference. */
bool hs_leftover_alive_rest(pid_t pid)
{
    return hs_leftover_kind(pid) == HS_PROC_ALIVE;
}

void hs_leftover_wait_ms(unsigned ms)
{
    struct timespec ts;

    ts.tv_sec = (time_t)(ms / 1000u);
    ts.tv_nsec = (long)(ms % 1000u) * 1000000L;
    while (nanosleep(&ts, &ts) != 0 && errno == EINTR)
        ;
}

static int real_list(pid_t **pids, size_t *n, void *user)
{
    (void)user;
    return hs_leftover_list_rest(pids, n);
}

static int real_send(pid_t pid, int sig, void *user)
{
    (void)user;
    return hs_leftover_signal(pid, sig);
}

static bool real_alive(pid_t pid, void *user)
{
    (void)user;
    return hs_leftover_alive_rest(pid);
}

static void real_wait_ms(unsigned ms, void *user)
{
    (void)user;
    hs_leftover_wait_ms(ms);
}

/* Dead children keep their cgroup populated; collecting them is what turns
 * "still there" into "gone" for the kernel's own count. */
static void real_reap(void *user)
{
    (void)user;
    while (waitpid(-1, NULL, WNOHANG) > 0)
        ;
}

static const struct hs_leftover_ops real_ops = {
    real_list, real_send, real_alive, real_wait_ms, real_reap,
};

int hs_leftover_end_rest(unsigned grace_ms, unsigned wait_ms,
                         struct hs_leftover_report *out)
{
    struct hs_scope scope;

    /* 1 = we joined one at boot; 0 or an error = the /proc ladder. Both are
     * normal, and neither is a reason to refuse to go down. */
    if (hs_scope_open(&scope, HS_SCOPE_DIR) != 1)
        return hs_leftover_end(&real_ops, NULL, grace_ms, wait_ms, out);
    return hs_leftover_scope_end(&scope, &real_ops, NULL, grace_ms, wait_ms,
                                 out);
}
