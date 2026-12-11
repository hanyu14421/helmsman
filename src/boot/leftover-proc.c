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

/* Directory order is the filesystem's, not ours; a list that comes out of
 * adoption in pid order is one less thing for a test to be flaky about. */
static int cmp_pid(const void *a, const void *b)
{
    const pid_t *x = a;
    const pid_t *y = b;

    return (*x > *y) - (*x < *y);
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
int hs_leftover_boot_children(const char *dir, pid_t **pids, size_t *n)
{
    struct child {
        pid_t pid;
        pid_t ppid;
        bool ours;
    };
    struct child *v = NULL;
    size_t count = 0;
    size_t cap = 0;
    size_t i;
    pid_t self = getpid();
    DIR *d;
    bool changed;

    if (!dir || !pids || !n)
        return -EINVAL;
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
        /* A zombie is already gone for our purpose and will be reaped. A
         * kernel thread is not a process we can move or signal; its parent is
         * 2, so the walk below would never reach it anyway. */
        if (state == 'Z' || state == 'X')
            continue;
        if (count == cap) {
            size_t want = cap ? cap * 2 : 8;
            struct child *grown = realloc(v, want * sizeof(*grown));

            if (!grown) {
                free(v);
                (void)closedir(d);
                return -ENOMEM;
            }
            v = grown;
            cap = want;
        }
        v[count].pid = (pid_t)pid;
        v[count].ppid = parent;
        v[count].ours = false;
        count++;
    }
    (void)closedir(d);

    /*
     * The whole descent, not just the children.
     *
     * Moving a process into a cgroup does not move its existing children with
     * it -- the kernel only guarantees inheritance for forks that happen
     * afterwards. At S5.4 the boot chain is usually one level deep, but "the
     * initramfs started a helper that started a worker" is a shape that
     * exists, and taking only ppid == 1 would leave the worker outside the
     * boundary this pass is building. So the filter is "has PID 1 as an
     * ancestor", found by walking the table until it stops growing.
     */
    do {
        changed = false;
        for (i = 0; i < count; i++) {
            size_t j;

            if (v[i].ours || v[i].ppid == 1) {
                changed |= !v[i].ours;
                v[i].ours = true;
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
    } while (changed);

    {
        pid_t *out = NULL;
        size_t kept = 0;

        for (i = 0; i < count; i++) {
            if (!v[i].ours)
                continue;
            if (kept == 0) {
                out = malloc(count * sizeof(*out));
                if (!out) {
                    free(v);
                    return -ENOMEM;
                }
            }
            out[kept++] = v[i].pid;
        }
        free(v);
        if (kept > 1)
            qsort(out, kept, sizeof(*out), cmp_pid);
        *pids = out;
        *n = kept;
    }
    return 0;
}

/*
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

/* Adopt once, at S5.4. A process that refuses to move (a kernel thread, one
 * that died between the read and the write, one we may not touch) is not an
 * error: it simply is not in the scope, and the next boot will not have it
 * either. The count is the answer. */
int hs_leftover_adopt(const struct hs_scope *scope, size_t *adopted)
{
    pid_t *pids = NULL;
    size_t n = 0;
    size_t i;
    size_t ok = 0;
    int rc;

    if (!scope || !adopted)
        return -EINVAL;
    *adopted = 0;
    rc = hs_leftover_boot_children("/proc", &pids, &n);
    if (rc < 0)
        return rc;
    /* Same namespace or it is not ours to move: in a container sharing the
     * host's PID namespace, a ppid == 1 match can be somebody else's child. */
    {
        struct stat ref;

        if (hs_leftover_self_ns(&ref))
            hs_leftover_keep_owned("/proc", &ref, pids, &n);
        else
            n = 0;
    }
    for (i = 0; i < n; i++) {
        if (hs_scope_add(scope, pids[i]) == 0)
            ok++;
    }
    free(pids);
    *adopted = ok;
    return 0;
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
