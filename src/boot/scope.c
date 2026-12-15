/*
 * The scope, and the boot stage that joins it.
 *
 * See include/helmsman/scope.h for what the pieces are for. Everything here is
 * "try, and say what happened": the stage that calls it cannot fail a boot,
 * because a machine whose runtime never delegated cgroups is still a machine
 * that must start and must stop.
 */
#include "helmsman/compat.h"
#include "helmsman/file.h"
#include "helmsman/log.h"
#include "helmsman/leftover.h"
#include "helmsman/scope.h"
#include "helmsman/strerror.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <sys/stat.h>
#include <sys/statfs.h>

#include "internal.h"

#define CGROUP2_SUPER_MAGIC 0x63677270UL
#define CGROUPS_DIR "/sys/fs/cgroup"
/* 64 KiB of "pid\n" is a few thousand processes; a machine with more than that
 * in one subtree has other problems, and the read error is reported. */
#define SCOPE_PIDS_MAX (64u * 1024u)

static int join_path(char *buf, size_t cap, const char *dir, const char *name)
{
    int n = snprintf(buf, cap, "%s/%s", dir, name);

    if (n < 0 || (size_t)n >= cap) {
        if (cap > 0)
            buf[0] = '\0';
        return -ENAMETOOLONG;
    }
    return 0;
}

/* A kernel pseudo-file is written whole and reports success or an errno; there
 * is no partial write to loop over, and no need to keep the handle. */
static int write_text(const char *path, const char *text)
{
    size_t len = strlen(text);
    ssize_t got;
    int fd = open(path, O_WRONLY | O_CLOEXEC);

    if (fd < 0)
        return -errno;
    got = write(fd, text, len);
    if (got < 0) {
        int rc = -errno;

        (void)close(fd);
        return rc;
    }
    (void)close(fd);
    return (size_t)got == len ? 0 : -EIO;
}

int hs_scope_open(struct hs_scope *s, const char *dir)
{
    char path[HS_SCOPE_PATH_MAX];
    struct stat st;
    int n;
    int rc;

    if (!s || !dir)
        return -EINVAL;
    n = snprintf(s->dir, sizeof(s->dir), "%s", dir);
    if (n < 0 || (size_t)n >= sizeof(s->dir))
        return -ENAMETOOLONG;
    s->have_kill = false;
    if (join_path(path, sizeof(path), s->dir, "cgroup.procs") != 0)
        return -ENAMETOOLONG;
    if (stat(path, &st) != 0)
        return errno == ENOENT || errno == ENOTDIR ? 0 : -errno;
    rc = join_path(path, sizeof(path), s->dir, "cgroup.kill");
    if (rc == 0)
        s->have_kill = access(path, W_OK) == 0;
    return 1;
}

int hs_scope_mkdir(struct hs_scope *s, const char *dir)
{
    char path[HS_SCOPE_PATH_MAX];
    int rc;

    if (!s || !dir)
        return -EINVAL;
    if (mkdir(dir, 0755) != 0 && errno != EEXIST)
        return -errno;
    rc = hs_scope_open(s, dir);
    if (rc <= 0)
        return rc == 0 ? -ENOENT : rc;
    (void)join_path(path, sizeof(path), dir, "cgroup.kill");
    s->have_kill = access(path, W_OK) == 0;
    return 0;
}

int hs_scope_create(struct hs_scope *s, const char *dir)
{
    char path[HS_SCOPE_PATH_MAX];
    int rc = hs_scope_mkdir(s, dir);

    if (rc < 0)
        return rc;
    rc = hs_scope_join(s);
    if (rc < 0)
        return rc;
    /* Read the flag back with the process already inside: cgroup.kill only
     * appears once the kernel has a subtree to end. */
    (void)join_path(path, sizeof(path), dir, "cgroup.kill");
    s->have_kill = access(path, W_OK) == 0;
    return 0;
}

int hs_scope_join_path(const char *dir)
{
    char path[HS_SCOPE_PATH_MAX];
    char pid[32];

    if (!dir)
        return -EINVAL;
    if (join_path(path, sizeof(path), dir, "cgroup.procs") != 0)
        return -ENAMETOOLONG;
    (void)snprintf(pid, sizeof(pid), "%ld\n", (long)getpid());
    return write_text(path, pid);
}

int hs_scope_remove(const struct hs_scope *s)
{
    if (!s || s->dir[0] == '\0')
        return -EINVAL;
    if (rmdir(s->dir) != 0)
        return -errno;
    return 0;
}

int hs_scope_join(const struct hs_scope *s)
{
    char path[HS_SCOPE_PATH_MAX];
    char pid[32];

    if (!s)
        return -EINVAL;
    if (join_path(path, sizeof(path), s->dir, "cgroup.procs") != 0)
        return -ENAMETOOLONG;
    (void)snprintf(pid, sizeof(pid), "%ld\n", (long)getpid());
    return write_text(path, pid);
}

/* One pid per line, nothing else. `keep_self` decides whether this process is
 * part of the answer: the shutdown wants everybody else, the boot check wants
 * to know that we are in. */
static int parse_pids(const char *text, bool keep_self, pid_t **pids,
                      size_t *n)
{
    pid_t *v = NULL;
    size_t count = 0;
    size_t cap = 0;
    pid_t self = getpid();
    char *copy;
    char *line;
    char *save = NULL;

    copy = strdup(text);
    if (!copy)
        return -ENOMEM;
    for (line = strtok_r(copy, "\n", &save); line;
         line = strtok_r(NULL, "\n", &save)) {
        char *end;
        long pid;

        errno = 0;
        pid = strtol(line, &end, 10);
        if (errno != 0 || *end != '\0' || pid <= 0)
            continue;
        /* Nobody on this machine is allowed to end us, so the list we signal
         * never holds init or ourselves. The boot check asks the other
         * question -- "am I in there" -- and needs both kept. */
        if (!keep_self && (pid == (long)self || pid == 1))
            continue;
        if (count == cap) {
            size_t want = cap ? cap * 2 : 32;
            pid_t *grown = realloc(v, want * sizeof(*grown));

            if (!grown) {
                free(v);
                free(copy);
                return -ENOMEM;
            }
            v = grown;
            cap = want;
        }
        v[count++] = (pid_t)pid;
    }
    free(copy);
    *pids = v;
    *n = count;
    return 0;
}

static int read_pids(const struct hs_scope *s, bool keep_self, pid_t **pids,
                     size_t *n)
{
    char path[HS_SCOPE_PATH_MAX];
    char *text;
    size_t len = 0;
    int rc;

    if (join_path(path, sizeof(path), s->dir, "cgroup.procs") != 0)
        return -ENAMETOOLONG;
    text = hs_file_read(path, SCOPE_PIDS_MAX, &len);
    if (!text)
        return -errno;
    rc = parse_pids(text, keep_self, pids, n);
    free(text);
    return rc;
}

int hs_scope_pids(const struct hs_scope *s, pid_t **pids, size_t *n)
{
    if (!s || !pids || !n)
        return -EINVAL;
    return read_pids(s, false, pids, n);
}

bool hs_scope_events_empty(const char *text)
{
    const char *p = text;

    if (!text)
        return false;
    while (*p) {
        const char *eol;
        size_t len;

        eol = strchr(p, '\n');
        len = eol ? (size_t)(eol - p) : strlen(p);
        if (len > 10 && memcmp(p, "populated ", 10) == 0)
            return p[10] == '0' && (len == 11 || p[11] == ' ');
        if (!eol)
            break;
        p = eol + 1;
    }
    return false;
}

bool hs_scope_alone(const struct hs_scope *s)
{
    pid_t *pids = NULL;
    size_t n = 0;
    size_t i;
    pid_t self = getpid();
    bool alone;

    if (!s)
        return false;
    if (read_pids(s, true, &pids, &n) < 0)
        return false; /* an unreadable list is not "alone" */
    alone = n > 0;
    for (i = 0; i < n; i++) {
        if (pids[i] != self)
            alone = false;
    }
    free(pids);
    return alone;
}

bool hs_scope_empty(const struct hs_scope *s)
{
    char path[HS_SCOPE_PATH_MAX];
    char *text;
    bool empty;
    size_t len = 0;

    if (!s)
        return false;
    if (join_path(path, sizeof(path), s->dir, "cgroup.events") != 0)
        return false;
    text = hs_file_read(path, 4096, &len);
    if (!text)
        return false;
    empty = hs_scope_events_empty(text);
    free(text);
    return empty;
}

int hs_scope_leave(const struct hs_scope *s)
{
    char parent[HS_SCOPE_PATH_MAX];
    char path[HS_SCOPE_PATH_MAX];
    char pid[32];
    char *slash;

    if (!s)
        return -EINVAL;
    (void)snprintf(parent, sizeof(parent), "%s", s->dir);
    slash = strrchr(parent, '/');
    if (!slash)
        return -EINVAL;
    /* "/sys/fs/cgroup/helmsman.scope" leaves "/sys/fs/cgroup"; a directory
     * directly under "/" would leave "", which is not a cgroup to move to. */
    if (slash == parent)
        return -EINVAL;
    while (slash > parent && slash[-1] == '/')
        slash--;
    if (slash == parent)
        return -EINVAL;
    *slash = '\0';
    if (join_path(path, sizeof(path), parent, "cgroup.procs") != 0)
        return -ENAMETOOLONG;
    (void)snprintf(pid, sizeof(pid), "%ld\n", (long)getpid());
    return write_text(path, pid);
}

int hs_scope_add(const struct hs_scope *s, pid_t pid)
{
    char path[HS_SCOPE_PATH_MAX];
    char text[32];

    if (!s || pid <= 0)
        return -EINVAL;
    if (join_path(path, sizeof(path), s->dir, "cgroup.procs") != 0)
        return -ENAMETOOLONG;
    (void)snprintf(text, sizeof(text), "%ld\n", (long)pid);
    return write_text(path, text);
}

int hs_scope_kill(const struct hs_scope *s)
{
    char path[HS_SCOPE_PATH_MAX];

    if (!s)
        return -EINVAL;
    if (!s->have_kill)
        return -EOPNOTSUPP;
    if (join_path(path, sizeof(path), s->dir, "cgroup.kill") != 0)
        return -ENAMETOOLONG;
    return write_text(path, "1\n");
}

/* ---- S5.4: the scope ----------------------------------------------------- */

static int s54_pre(struct hs_boot *b)
{
    struct statfs fs;

    if (!hs_boot_is_machine(b))
        return 1;
    if (getpid() != 1) {
        hs_log(HS_LOG_INFO, "boot S5.4: not PID 1, no scope to keep");
        return 1;
    }
    if (statfs(CGROUPS_DIR, &fs) != 0 ||
        (unsigned long)fs.f_type != CGROUP2_SUPER_MAGIC) {
        /* Not a failure: it is the answer a container without delegation and a
         * kernel without cgroup2 both give, and /proc still works there. */
        hs_log(HS_LOG_INFO, "boot S5.4: no cgroup2 on %s, leftovers will be "
                            "found through /proc", CGROUPS_DIR);
        return 1;
    }
    return 0;
}

static int s54_exec(struct hs_boot *b)
{
    struct hs_scope sc;
    char dir[BOOT_PATH_MAX];
    int rc;

    if (hs_boot_path(b, dir, sizeof(dir), HS_SCOPE_DIR) != 0)
        return -ENAMETOOLONG;
    rc = hs_scope_create(&sc, dir);
    if (rc < 0) {
        char why[64];

        hs_log(HS_LOG_INFO, "boot S5.4: no scope (%s), leftovers will be "
                            "found through /proc",
               hs_strerror(-rc, why, sizeof(why)));
        return 0;
    }
    hs_log(HS_LOG_INFO, "boot S5.4: joined %s%s", dir,
           sc.have_kill ? " (cgroup.kill available)" : "");
    /* Everything already running when this directory appeared was started by
     * the boot chain -- initramfs helpers, whatever /init forked before it
     * became us -- and inherited the root cgroup. They are ours, so they go
     * into the scope once, here; the shutdown pass can then answer "the
     * machine" with one list instead of two. */
    {
        struct hs_adopt_report took;

        if (hs_leftover_adopt_wave(&sc, "/proc", &took) == 0) {
            if (took.moved > 0)
                hs_log(HS_LOG_INFO,
                       "boot S5.4: adopted %zu process(es) left by the boot "
                       "chain", took.moved);
            /* Not the same line: a process we were not allowed to move is
             * still outside the boundary, and the shutdown pass will count it
             * as somebody else's. Saying so at boot is the only chance to
             * notice that the scope is narrower than the machine. */
            if (took.failed > 0) {
                char why[64];

                hs_log(HS_LOG_WARN,
                       "boot S5.4: %zu process(es) could not be moved into the "
                       "scope (%s); the shutdown pass will treat them as "
                       "outside",
                       took.failed, hs_strerror(-took.err, why, sizeof(why)));
            }
            if (took.gone > 0)
                hs_log(HS_LOG_INFO,
                       "boot S5.4: %zu process(es) left before they could be "
                       "moved", took.gone);
            /* The scan hit its bound while still finding processes. Saying so
             * here is the point of the flag: the shutdown pass will treat
             * whatever stayed outside as somebody else's, and the operator
             * needs to know that answer is incomplete. */
            if (!took.converged)
                hs_log(HS_LOG_WARN,
                       "boot S5.4: adoption did not settle; processes still "
                       "outside the scope may be left to the shutdown pass");
        }
    }
    return 0;
}

/* The one thing worth checking: that we are in it. The list is read raw here
 * because hs_scope_pids() drops this process by design. */
static bool holds_self(const struct hs_scope *s)
{
    pid_t *pids = NULL;
    size_t n = 0;
    bool found = false;

    if (read_pids(s, true, &pids, &n) != 0)
        return false;
    found = n > 0;
    free(pids);
    return found;
}

static int s54_verify(struct hs_boot *b)
{
    struct hs_scope sc;
    char dir[BOOT_PATH_MAX];
    int rc;

    if (hs_boot_path(b, dir, sizeof(dir), HS_SCOPE_DIR) != 0)
        return -ENAMETOOLONG;
    rc = hs_scope_open(&sc, dir);
    if (rc <= 0)
        return 0;
    if (!holds_self(&sc))
        hs_log(HS_LOG_WARN, "boot S5.4: %s does not hold pid 1", dir);
    return 0;
}

const struct hs_stage hs_stage_s5_4 = { "S5.4", "scope", false, false, s54_pre,
                                        s54_exec, s54_verify };
