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
#include "helmsman/shutdown.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <sys/mount.h>
#include <unistd.h>

#include "boot/internal.h"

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

static int add_entry(struct hs_mount_list *out, const char *path)
{
    size_t i;

    if (strcmp(path, "/") == 0)
        return 0; /* the root is remounted read-only, not unmounted */
    for (i = 0; i < out->count; i++) {
        if (strcmp(out->path[i], path) == 0)
            return 0; /* over-mounted paths appear more than once */
    }
    if (out->count >= HS_MOUNT_MAX)
        return -ENOSPC;
    (void)snprintf(out->path[out->count], HS_MOUNT_PATH_MAX, "%s", path);
    out->count++;
    return 0;
}

/* Deepest first; at the same depth, longer path first (so /a/b jumps /c/d
 * only when it is actually deeper), then plain byte order for stability. */
static int compare_paths(const void *a, const void *b)
{
    const char *pa = a;
    const char *pb = b;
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
    size_t pos = 0;

    if (!mountinfo || !out)
        return -EINVAL;
    out->count = 0;

    while (pos < len) {
        const char *line = mountinfo + pos;
        const char *end = memchr(line, '\n', len - pos);
        size_t line_len = end ? (size_t)(end - line) : len - pos;
        const char *field;
        size_t i;
        size_t field_no = 0;
        const char *mp = NULL;
        size_t mp_len = 0;
        char path[HS_MOUNT_PATH_MAX];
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
        if (!mp || mp_len == 0 || mp_len >= HS_MOUNT_PATH_MAX)
            continue; /* not a line we understand: skip it, do not guess */
        (void)unescape(path, mp, mp_len);
        if (path[0] != '/')
            continue;
        rc = add_entry(out, path);
        if (rc < 0)
            return rc;
    }

    qsort(out->path, out->count, HS_MOUNT_PATH_MAX, compare_paths);
    return 0;
}

int hs_shutdown_unmount(const struct hs_mount_list *list,
                        int (*umount_fn)(const char *path, bool lazy,
                                         void *user),
                        void *user, struct hs_shutdown_report *out)
{
    struct hs_shutdown_report rep = { 0, 0, 0 };
    bool stuck[HS_MOUNT_MAX] = { false };
    bool any_stuck = false;
    size_t i;
    int rc = 0;

    if (!list || !umount_fn)
        return -EINVAL;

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

int hs_shutdown_unmount_all(struct hs_shutdown_report *out)
{
    struct hs_mount_list *list;
    char *text;
    size_t len = 0;
    int rc;

    text = hs_file_read("/proc/self/mountinfo", 1u << 20, &len);
    if (!text)
        return -errno;
    list = malloc(sizeof(*list));
    if (!list) {
        free(text);
        return -ENOMEM;
    }
    rc = hs_shutdown_order(text, len, list);
    free(text);
    if (rc < 0) {
        free(list);
        return rc;
    }
    rc = hs_shutdown_unmount(list, real_umount, NULL, out);
    free(list);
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
