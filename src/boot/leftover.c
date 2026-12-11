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

#include <errno.h>
#include <dirent.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <time.h>
#include <unistd.h>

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

int hs_leftover_end(const struct hs_leftover_ops *ops, void *user,
                    unsigned grace_ms, unsigned wait_ms,
                    struct hs_leftover_report *out)
{
    struct hs_leftover_report rep = { 0, 0, 0, 0, 0 };
    pid_t *pids = NULL;
    bool *gone = NULL;
    size_t n = 0;
    size_t left = 0;
    size_t i;
    int rc;

    if (!ops || !ops->list || !ops->send || !ops->alive || !ops->wait_ms)
        return -EINVAL;
    rc = ops->list(&pids, &n, user);
    if (rc < 0)
        return rc;
    if (n == 0) {
        free(pids);
        if (out)
            *out = rep;
        return 0;
    }
    rep.found = n;
    gone = calloc(n, sizeof(*gone));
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
        wait_until_gone(ops, user, pids, n, gone, &left, wait_ms, 50);
    }
    rep.survived = left;
    free(gone);
    free(pids);
    if (out)
        *out = rep;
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

static const struct hs_leftover_ops real_ops = {
    real_list, real_send, real_alive, real_wait_ms,
};

int hs_leftover_end_rest(unsigned grace_ms, unsigned wait_ms,
                         struct hs_leftover_report *out)
{
    return hs_leftover_end(&real_ops, NULL, grace_ms, wait_ms, out);
}
