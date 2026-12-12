/*
 * Unmounting the machine, in the one order that works.
 *
 * Everything comes from /proc/self/mountinfo: mount point is the fifth field,
 * and paths carry octal escapes (\040 for a space) that mount(2) will not
 * accept back un-decoded. Depth decides the order -- a child before its
 * parent, always, because a parent with something still on it cannot be
 * unmounted at all.
 */
#include "helmsman/compat.h"
#include "helmsman/file.h"
#include "helmsman/log.h"
#include "helmsman/str.h"
#include "helmsman/shutdown.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <sys/mount.h>
#include <unistd.h>

#include "boot/internal.h"
#include "core/alloc.h"

/* mountinfo escapes are exactly these four; anything else after a backslash is
 * literal (and must not happen in practice). */
static size_t unescape(char *out, const char *in, size_t n)
{
    size_t o = 0;
    size_t i;

    for (i = 0; i < n; i++) {
        if (in[i] == '\\' && i + 3 < n && in[i + 1] == '0' &&
            in[i + 2] == '4' && in[i + 3] == '0') {
            out[o++] = ' ';
            i += 3;
        } else if (in[i] == '\\' && i + 3 < n && in[i + 1] == '0' &&
                   in[i + 2] == '1' && in[i + 3] == '1') {
            out[o++] = '\t';
            i += 3;
        } else if (in[i] == '\\' && i + 3 < n && in[i + 1] == '0' &&
                   in[i + 2] == '1' && in[i + 3] == '2') {
            out[o++] = '\n';
            i += 3;
        } else if (in[i] == '\\' && i + 3 < n && in[i + 1] == '1' &&
                   in[i + 2] == '3' && in[i + 3] == '4') {
            out[o++] = '\\';
            i += 3;
        } else if (in[i] != '\\') {
            out[o++] = in[i];
        }
        /* A lone backslash at the end is dropped: nothing to decode and a
         * path ending in one cannot be a mount point anyway. */
    }
    out[o] = '\0';
    return o;
}

static size_t depth_of(const char *path)
{
    size_t n = 0;
    const char *p;

    for (p = path; *p; p++) {
        if (*p == '/')
            n++;
    }
    return n;
}

/*
 * Append one mount point. Duplicates are kept: two records with the same mount
 * point are two mounts on top of each other, and each takes its own umount2(2)
 * to remove. Folding them would leave every layer but the top one mounted --
 * and mountinfo would say so while the report claimed success.
 */
/* Grows by doubling: the count is not known until the file has been read, and
 * a fixed array here was the bug -- 64 was a number that a container host walks
 * straight past, and the unmounting then stopped instead of finishing. */
struct mount_acc {
    char **v;
    size_t n;
    size_t cap;
    struct hs_mount_list *list;
};

static int acc_push(struct mount_acc *a, const char *path)
{
    char *copy;
    char **grown;

    if (strcmp(path, "/") == 0)
        return 0; /* the root is remounted read-only, not unmounted */
    if (a->n >= HS_MOUNT_MAX)
        return -ENOSPC;
    if (a->n == a->cap) {
        size_t want = a->cap ? a->cap * 2 : 16;

        grown = realloc(a->v, want * sizeof(*grown));
        if (!grown)
            return -ENOMEM;
        a->v = grown;
        a->cap = want;
    }
    copy = hs_strdup(path);
    if (!copy)
        return -ENOMEM;
    a->v[a->n++] = copy;
    a->list->path = a->v;
    a->list->count = a->n;
    return 0;
}

void hs_shutdown_list_free(struct hs_mount_list *list)
{
    size_t i;

    if (!list)
        return;
    for (i = 0; i < list->count; i++)
        free(list->path[i]);
    free(list->path);
    list->path = NULL;
    list->count = 0;
}

/* Deepest first; at the same depth, longer path first (so /a/b jumps /c/d
 * only when it is actually deeper), then plain byte order for stability. */
static int compare_paths(const void *a, const void *b)
{
    const char *pa = *(const char *const *)a;
    const char *pb = *(const char *const *)b;
    size_t da = depth_of(pa);
    size_t db = depth_of(pb);

    if (da != db)
        return da > db ? -1 : 1;
    if (strlen(pa) != strlen(pb))
        return strlen(pa) > strlen(pb) ? -1 : 1;
    return strcmp(pa, pb);
}

int hs_shutdown_order(const char *mountinfo, size_t len,
                      struct hs_mount_list *out)
{
    struct mount_acc acc = { NULL, 0, 0, out };
    size_t pos = 0;

    if (!mountinfo || !out)
        return -EINVAL;
    out->count = 0;
    out->path = NULL;

    while (pos < len) {
        const char *line = mountinfo + pos;
        const char *end = memchr(line, '\n', len - pos);
        size_t line_len = end ? (size_t)(end - line) : len - pos;
        const char *field;
        size_t i;
        size_t field_no = 0;
        const char *mp = NULL;
        size_t mp_len = 0;
        char *decoded;
        int rc;

        pos += line_len + (end ? 1 : 0);

        /* Field 5 (1-based) is the mount point. Spaces inside it are escaped,
         * so splitting on single spaces is safe. */
        field = line;
        for (i = 0; i <= line_len; i++) {
            if (i == line_len || line[i] == ' ') {
                field_no++;
                if (field_no == 5) {
                    mp = field;
                    mp_len = (size_t)((line + i) - field);
                    break;
                }
                field = line + i + 1;
            }
        }
        if (!mp || mp_len == 0)
            continue; /* not a line we understand: skip it, do not guess */
        /* No fixed limit on the path: a mount point the kernel reports is a
         * mount point that has to be unmounted, however long it is. Failing
         * to allocate is reported, never turned into "nothing to do". */
        decoded = hs_alloc(mp_len + 1);
        if (!decoded) {
            hs_shutdown_list_free(out);
            return -ENOMEM;
        }
        (void)unescape(decoded, mp, mp_len);
        if (decoded[0] != '/') {
            free(decoded);
            continue;
        }
        rc = acc_push(&acc, decoded);
        free(decoded);
        if (rc < 0) {
            hs_shutdown_list_free(out);
            return rc;
        }
    }

    if (out->count > 0)
        qsort(out->path, out->count, sizeof(*out->path), compare_paths);
    return 0;
}

int hs_shutdown_unmount(const struct hs_mount_list *list,
                        int (*umount_fn)(const char *path, bool lazy,
                                         void *user),
                        void *user, struct hs_shutdown_report *out)
{
    struct hs_shutdown_report rep = { 0, 0, 0, HS_MOUNT_LEFT_UNKNOWN };
    bool *stuck;
    bool any_stuck = false;
    size_t i;
    int rc = 0;

    if (!list || !umount_fn)
        return -EINVAL;
    /* Write the report before any early return: a caller that asked for one
     * must never be left reading an uninitialised struct, and "nothing to
     * unmount" is a defined result, not the absence of one. */
    if (out)
        *out = rep;
    if (list->count == 0)
        return 0;
    stuck = calloc(list->count, sizeof(*stuck));
    if (!stuck)
        return -ENOMEM;

    for (i = 0; i < list->count; i++) {
        int r = umount_fn(list->path[i], false, user);

        if (r == 0 || r == -EINVAL || r == -ENOENT) {
            /* Gone, or never was: nothing to do is not a failure. */
            rep.unmounted++;
            continue;
        }
        stuck[i] = true;
        any_stuck = true;
        rep.failed++;
    }

    /* Second pass, lazy, and only for what is still there. A busy mount
     * holding a process nobody can see (a service that outlived its stop)
     * must not keep the machine from going down: detaching it lets the kernel
     * flush it and drop it with the last reference. */
    if (any_stuck) {
        for (i = 0; i < list->count; i++) {
            int r;

            if (!stuck[i])
                continue;
            r = umount_fn(list->path[i], true, user);
            if (r == 0 || r == -EINVAL || r == -ENOENT) {
                rep.failed--;
                rep.retried++;
            } else {
                hs_log(HS_LOG_WARN, "shutdown: cannot even detach %s: %s",
                       list->path[i], strerror(-r));
                rc = r;
            }
        }
    }

    free(stuck);
    if (out)
        *out = rep;
    return rc;
}

static int real_umount(const char *path, bool lazy, void *user)
{
    int flags = lazy ? MNT_DETACH : 0;

    (void)user;
    if (umount2(path, flags) != 0) {
        int err = errno;

        if (!lazy)
            hs_log(HS_LOG_WARN, "shutdown: umount %s: %s", path, strerror(err));
        return -err;
    }
    return 0;
}

static void merge_report(struct hs_shutdown_report *into,
                         const struct hs_shutdown_report *from)
{
    into->unmounted += from->unmounted;
    into->failed += from->failed;
    into->retried += from->retried;
}

int hs_shutdown_remaining_of(const char *mountinfo, size_t len, size_t *left)
{
    struct hs_mount_list list = { 0, NULL };
    size_t n = 0;
    size_t i;
    int rc;

    if (!left)
        return -EINVAL;
    rc = hs_shutdown_order(mountinfo, len, &list);
    if (rc < 0)
        return rc;
    for (i = 0; i < list.count; i++) {
        if (strcmp(list.path[i], "/proc") == 0)
            n++;
    }
    *left = list.count - n;
    hs_shutdown_list_free(&list);
    return 0;
}

/*
 * The real sequence, with every outside effect passed in: read the mounts,
 * take down everything, read the mounts back while that is still possible,
 * then take /proc down last. It is split this way because the interesting
 * behaviour -- the order and what the report means -- is exactly the part that
 * cannot be exercised by unmounting the test machine.
 */
int hs_shutdown_take_down(const char *mountinfo, size_t len,
                          int (*umount_fn)(const char *path, bool lazy,
                                           void *user),
                          int (*left_fn)(void *user, size_t *left),
                          void *user, struct hs_shutdown_report *out)
{
    struct hs_shutdown_report early = { 0, 0, 0, HS_MOUNT_LEFT_UNKNOWN };
    struct hs_shutdown_report late = { 0, 0, 0, HS_MOUNT_LEFT_UNKNOWN };
    struct hs_mount_list list = { 0, NULL };
    struct hs_mount_list head;
    struct hs_mount_list tail;
    size_t n = 0;
    size_t i;
    int rc;
    int rc_late;

    if (out) {
        out->unmounted = 0;
        out->failed = 0;
        out->retried = 0;
        out->left = HS_MOUNT_LEFT_UNKNOWN;
    }
    if (!mountinfo || !umount_fn || !left_fn)
        return -EINVAL;
    rc = hs_shutdown_order(mountinfo, len, &list);
    if (rc < 0)
        return rc;
    for (i = 0; i < list.count; i++) {
        if (strcmp(list.path[i], "/proc") != 0) {
            char *keep = list.path[i];

            list.path[i] = list.path[n];
            list.path[n] = keep;
            n++;
        }
    }
    head.count = n;
    head.path = list.path;
    tail.count = list.count - n;
    tail.path = list.path + n;

    rc = hs_shutdown_unmount(&head, umount_fn, user, &early);
    /* The one honest look at the mount table, while /proc can still answer.
     * The reading is taken here, but it is a fact about the machine at this
     * moment -- so it is not the inside of the pass being unmounted, it is the
     * mountinfo we were handed, filtered the same way. */
    if (left_fn(user, &early.left) < 0)
        early.left = HS_MOUNT_LEFT_UNKNOWN;
    rc_late = hs_shutdown_unmount(&tail, umount_fn, user, &late);
    merge_report(&late, &early);
    /* The measurement is not a counter to add up: it belongs to the moment
     * before /proc went away, and it is the last one that can be taken. */
    late.left = early.left;
    if (rc == 0 && rc_late != 0)
        rc = rc_late;
    hs_shutdown_list_free(&list);
    if (out)
        *out = late;
    return rc;
}

int hs_shutdown_remaining(size_t *left)
{
    char *text;
    size_t len = 0;
    int rc;

    if (!left)
        return -EINVAL;
    text = hs_file_read("/proc/self/mountinfo", 1u << 20, &len);
    if (!text)
        return -errno;
    rc = hs_shutdown_remaining_of(text, len, left);
    free(text);
    return rc;
}

static int real_left(void *user, size_t *left)
{
    (void)user;
    return hs_shutdown_remaining(left);
}

/* The real thing: mountinfo from /proc, umount2 from syscalls. */
int hs_shutdown_unmount_all(struct hs_shutdown_report *out)
{
    char *text;
    size_t len = 0;
    int rc;

    text = hs_file_read("/proc/self/mountinfo", 1u << 20, &len);
    if (!text)
        return -errno;
    rc = hs_shutdown_take_down(text, len, real_umount, real_left, NULL, out);
    free(text);
    return rc;
}

int hs_shutdown_root_read_only(void)
{
    unsigned long flags = 0;
    bool ro = false;

    if (hs_boot_root_flags("/", &flags, &ro) < 0)
        return -errno;
    flags |= MS_RDONLY;
    if (mount(NULL, "/", NULL, MS_REMOUNT | flags, NULL) != 0)
        return -errno;
    return 0;
}
