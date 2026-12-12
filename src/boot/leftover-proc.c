/*
 * The real machine: /proc for the list, kill(2) for the signals.
 *
 * Split out of leftover.c because the sequence and the outside world are two
 * different things -- and because the sequence is easier to read when the
 * system calls are in another file. Nothing here is called by a test: it reads
 * the process table of whatever machine it runs on, which is the developer's
 * box during a test run and only the guest during QEMU.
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

#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>

/* syscall(2) is only declared with _DEFAULT_SOURCE, which this project does
 * not take: same treatment as sync(2) in main.c. The wrapper for pidfd_open
 * arrived in glibc 2.36 and never in musl, so the raw call is the portable
 * spelling. */
extern long syscall(long number, ...);

/* How many times the process table is re-read while adopting, and how long the
 * rereading may go on. Each pass that finds somebody new is a fork that
 * happened during the pass; a quiet boot needs two -- one to find, one to
 * confirm there is nothing else. A table is finite and a loop is not, so both
 * bounds exist: the round count keeps a pathological machine from being read
 * forever, the window keeps a boot from spending a fixed number of scans on a
 * machine where each scan is expensive. Whichever is reached first ends it,
 * and the unfinished boundary is reported rather than implied. */
#define HS_ADOPT_ROUNDS 16
#define HS_ADOPT_WINDOW_MS 250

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

/* Directory order is the filesystem's, not ours; a list that comes out of
 * adoption in pid order is one less thing for a test to be flaky about. */
static int cmp_pid(const void *a, const void *b)
{
    const pid_t *x = a;
    const pid_t *y = b;

    return (*x > *y) - (*x < *y);
}

/* May the next round be skipped? Split out so the bounds can be tested
 * without waiting for a machine that forks during adoption: `round` counts the
 * rounds already taken, `elapsed_ms` is the wall time spent in them, and
 * `moved` is what the round just did. A round that moved nobody is the answer
 * itself; anything else is bounded by the two limits. */
bool hs_adopt_round_done(unsigned round, uint64_t elapsed_ms, size_t moved)
{
    if (moved == 0)
        return true;
    if (round >= HS_ADOPT_ROUNDS)
        return true;
    if (elapsed_ms >= HS_ADOPT_WINDOW_MS)
        return true;
    return false;
}

/* Monotonic milliseconds: the round budget is about time spent, not about how
 * fast this machine reads /proc. */
static uint64_t now_ms(void)
{
    struct timespec ts;

    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
        return 0;
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

/* State and parent pid out of <dir>/<pid>/stat: the fields after the name are
 * "state ppid ...". The name can contain spaces and parentheses, so parsing
 * starts at the last ')'. `dir` is a parameter so a fixture tree can answer
 * the same question the way /proc would. */
static int stat_fields(const char *dir, pid_t pid, char *state, pid_t *ppid)
{
    char path[512];
    char *text;
    size_t len = 0;
    char *close;
    char st = '?';
    long parent = 0;
    int rc = 0;

    (void)snprintf(path, sizeof(path), "%s/%ld/stat", dir, (long)pid);
    text = hs_file_read(path, 4096, &len);
    if (!text)
        return -errno;
    close = strrchr(text, ')');
    if (!close || sscanf(close + 1, " %c %ld", &st, &parent) != 2)
        rc = -EINVAL;
    else {
        *state = st;
        if (ppid)
            *ppid = (pid_t)parent;
    }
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
    if (pid <= 0)
        return -EINVAL;
#if defined(SYS_pidfd_open) && defined(SYS_pidfd_send_signal)
    {
        int fd = (int)syscall(SYS_pidfd_open, pid, 0);

        if (fd >= 0) {
            int rc = (int)syscall(SYS_pidfd_send_signal, fd, sig, NULL, 0);
            int err = errno;

            (void)close(fd);
            errno = err;
            return rc == 0 ? 0 : -errno;
        }
        /* ENOSYS is "this kernel has no pidfd"; a dead pid gives ESRCH here
         * and must not fall through to a kill by number. */
        if (errno != ENOSYS)
            return -errno;
    }
#endif
    if (kill(pid, sig) != 0)
        return -errno;
    return 0;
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
    struct stat ref;
    int rc = hs_leftover_list_dir("/proc", pids, n);

    if (rc < 0)
        return rc;
    /* No /proc/self/ns means a kernel without PID namespaces, which means one
     * namespace and one owner. Anything else that stops us from reading our
     * own namespace leaves us unable to prove ownership, and this pass ends
     * only what it can prove. */
    if (hs_leftover_self_ns(&ref)) {
        hs_leftover_keep_owned("/proc", &ref, *pids, n);
        return 0;
    }
    if (errno == ENOENT)
        return 0;
    *n = 0;
    return 0;
}

/* The children of PID 1 that are already running, read from `dir`: at S5.4
 * that is the whole boot chain -- the initramfs's helpers, whatever /init
 * forked before it became us -- and nothing else, because nothing else has
 * started yet. A reparented orphan also lands here, which is exactly right:
 * nobody else is going to claim it either. */
/* One snapshot of the process table: every process that could be moved, with
 * its parent. Zombies and kernel threads are dropped here rather than later --
 * they are not candidates, and a zombie cannot be the ancestor worth
 * following. */
struct table_row {
    pid_t pid;
    pid_t ppid;
    bool ours;
};

static int read_table(const char *dir, struct table_row **out, size_t *count)
{
    struct table_row *v = NULL;
    size_t n = 0;
    size_t cap = 0;
    pid_t self = getpid();
    DIR *d;

    *out = NULL;
    *count = 0;
    d = opendir(dir);
    if (!d)
        return -errno;
    for (;;) {
        struct dirent *de;
        long pid;
        char *end;
        char state = '?';
        pid_t parent = 0;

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
        if (stat_fields(dir, (pid_t)pid, &state, &parent) < 0)
            continue;
        if (state == 'Z' || state == 'X')
            continue;
        if (n == cap) {
            size_t want = cap ? cap * 2 : 8;
            struct table_row *grown = realloc(v, want * sizeof(*grown));

            if (!grown) {
                free(v);
                (void)closedir(d);
                return -ENOMEM;
            }
            v = grown;
            cap = want;
        }
        v[n].pid = (pid_t)pid;
        v[n].ppid = parent;
        v[n].ours = false;
        n++;
    }
    (void)closedir(d);
    *out = v;
    *count = n;
    return 0;
}

static bool pid_in(const pid_t *set, size_t n, pid_t pid)
{
    size_t i;

    for (i = 0; i < n; i++) {
        if (set[i] == pid)
            return true;
    }
    return false;
}

/* Append one pid to a growing set, keeping the allocation rules in one place
 * so the caller has a single `acc` to give away or free. */
static int acc_add(pid_t **acc, size_t *n, size_t *cap, pid_t pid)
{
    if (*n == *cap) {
        size_t want = *cap ? *cap * 2 : 8;
        pid_t *grown = realloc(*acc, want * sizeof(**acc));

        if (!grown)
            return -ENOMEM;
        *acc = grown;
        *cap = want;
    }
    (*acc)[(*n)++] = pid;
    return 0;
}

int hs_leftover_boot_children(const char *dir, pid_t **pids, size_t *n)
{
    pid_t *acc = NULL;
    size_t nacc = 0;
    size_t capacc = 0;
    unsigned round;
    int rc = 0;

    if (!dir || !pids || !n)
        return -EINVAL;

    /*
     * The whole descent, not just the children, and read again until a pass
     * adds nothing.
     *
     * Moving a process into a cgroup does not move its existing children with
     * it -- the kernel only guarantees inheritance for forks that happen
     * afterwards. So "has PID 1 as an ancestor" is the filter, and a snapshot
     * alone is not enough: a helper can fork between the read and the write
     * that follows it, and that child is in no table we have. Each pass reads
     * the table afresh; the loop ends when a pass finds nobody new, which on a
     * quiet boot is the second pass.
     */
    for (round = 0; round < HS_ADOPT_ROUNDS; round++) {
        struct table_row *v = NULL;
        size_t count = 0;
        size_t i;
        bool grew = false;

        rc = read_table(dir, &v, &count);
        if (rc < 0)
            break;
        for (;;) {
            bool changed = false;

            for (i = 0; i < count; i++) {
                size_t j;

                if (v[i].ours)
                    continue;
                if (v[i].ppid == 1) {
                    v[i].ours = true;
                    changed = true;
                    continue;
                }
                for (j = 0; j < count; j++) {
                    if (v[j].ours && v[j].pid == v[i].ppid) {
                        v[i].ours = true;
                        changed = true;
                        break;
                    }
                }
            }
            if (!changed)
                break;
        }
        for (i = 0; i < count && rc == 0; i++) {
            if (!v[i].ours || pid_in(acc, nacc, v[i].pid))
                continue;
            rc = acc_add(&acc, &nacc, &capacc, v[i].pid);
            if (rc == 0)
                grew = true;
        }
        free(v);
        if (rc != 0 || !grew)
            break;
    }
    if (rc < 0) {
        free(acc);
        return rc;
    }

    if (nacc > 1)
        qsort(acc, nacc, sizeof(*acc), cmp_pid);
    *pids = acc;
    *n = nacc;
    return 0;
}/*
 * Ownership without a cgroup: the PID namespace.
 *
 * A container that shares the host's PID namespace, or that has the host's
 * /proc bind-mounted, shows us processes we do not own -- and without a scope
 * /proc is the only list there is. The kernel already answers "whose namespace
 * is this": /proc/<pid>/ns/pid is a link to the namespace object, and two
 * processes in the same namespace stat to the same inode. A process we cannot
 * prove is in ours is not ours.
 */
void hs_leftover_keep_owned(const char *dir, const struct stat *ref, pid_t *pids,
                            size_t *n)
{
    size_t i;
    size_t kept = 0;

    for (i = 0; i < *n; i++) {
        char path[512];
        struct stat st;

        (void)snprintf(path, sizeof(path), "%s/%ld/ns/pid", dir,
                       (long)pids[i]);
        if (stat(path, &st) != 0)
            continue;
        if (st.st_dev != ref->st_dev || st.st_ino != ref->st_ino)
            continue;
        pids[kept++] = pids[i];
    }
    *n = kept;
}

/* Our own namespace, or false when there is none to read. */
bool hs_leftover_self_ns(struct stat *ref)
{
    return stat("/proc/self/ns/pid", ref) == 0;
}

/*
 * Adopt, at S5.4, until nothing new turns up.
 *
 * The scope holds a boundary, and the boot chain's processes predate it: they
 * inherited the root cgroup, so they are outside until we put them inside.
 * One pass of that is not enough. A process forked between the last scan and
 * its parent's migration is in no snapshot we took, and the kernel does not
 * move existing children with the parent, so it would stay outside for the
 * life of the boot. Each round therefore re-reads the table, asks the scope
 * what it already holds, and moves only what is missing; a round that moves
 * nothing ends the loop.
 *
 * What a round cannot fix is reported instead of being swallowed: ESRCH means
 * the process left on its own, anything else (EPERM, mostly) means it is still
 * running outside the boundary we just claimed, which is exactly the thing the
 * shutdown pass would otherwise have to guess about.
 */
int hs_leftover_adopt_wave(const struct hs_scope *scope, const char *dir,
                           struct hs_adopt_report *out)
{
    struct hs_adopt_report rep = { 0, 0, 0, 0, 0, true };
    pid_t *seen = NULL;
    size_t nseen = 0;
    size_t capseen = 0;
    size_t last_moved = 0;
    uint64_t start;
    unsigned round;
    int rc = 0;

    if (!scope || !dir || !out)
        return -EINVAL;
    start = now_ms();

    for (round = 0; round < HS_ADOPT_ROUNDS; round++) {
        pid_t *kids = NULL;
        pid_t *inside = NULL;
        size_t nk = 0;
        size_t ni = 0;
        size_t i;
        size_t moved = 0;

        rc = hs_leftover_boot_children(dir, &kids, &nk);
        if (rc < 0) {
            rep.failed++;
            rep.err = rc;
            rc = 0;
            break;
        }
        /* Same namespace or it is not ours to move: in a container sharing the
         * host's PID namespace, "has PID 1 as an ancestor" can describe
         * somebody else's child. */
        {
            struct stat ref;

            if (hs_leftover_self_ns(&ref))
                hs_leftover_keep_owned(dir, &ref, kids, &nk);
            else
                nk = 0;
        }
        rc = hs_scope_pids(scope, &inside, &ni);
        if (rc < 0) {
            free(kids);
            rep.failed++;
            rep.err = rc;
            rc = 0;
            break;
        }
        for (i = 0; i < nk; i++) {
            int moved_one;

            if (pid_in(inside, ni, kids[i]) || pid_in(seen, nseen, kids[i]))
                continue;
            if (nseen == capseen) {
                size_t want = capseen ? capseen * 2 : 8;
                pid_t *grown = realloc(seen, want * sizeof(*grown));

                if (!grown) {
                    free(kids);
                    free(inside);
                    free(seen);
                    return -ENOMEM;
                }
                seen = grown;
                capseen = want;
            }
            seen[nseen++] = kids[i];
            rep.found++;
            moved_one = hs_scope_add(scope, kids[i]);
            if (moved_one == 0) {
                rep.moved++;
                moved++;
            } else if (moved_one == -ESRCH) {
                rep.gone++;
            } else {
                rep.failed++;
                if (rep.err == 0)
                    rep.err = moved_one;
            }
        }
        free(kids);
        free(inside);
        last_moved = moved;
        /* Nobody left to take means the boundary is as wide as it gets; the
         * two limits mean the scan is chasing something that forks faster than
         * it is read. Both end the loop, only one is a finished job. */
        if (hs_adopt_round_done(round + 1, now_ms() - start, moved))
            break;
    }
    if (last_moved != 0) {
        /* Do not report a boundary wider than it is: the caller gets the
         * counts and "not converged", and the log says which limit ran out. */
        uint64_t spent = now_ms() - start;

        rep.converged = false;
        hs_log(HS_LOG_WARN,
               "boot: adoption stopped at its bound with processes still "
               "turning up (%zu found, %zu moved, %u rounds, %llu ms): the "
               "boundary may be narrower than the boot chain",
               rep.found, rep.moved, round, (unsigned long long)spent);
    }
    free(seen);
    *out = rep;
    return rc;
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
