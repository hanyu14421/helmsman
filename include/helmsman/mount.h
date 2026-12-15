/*
 * Two questions about mounts, kept apart on purpose.
 *
 *   "Is this path a mount root?"        hs_mount_point()
 *   "What is mounted there?"            hs_mount_info()
 *
 * The first is a kernel attribute (STATX_ATTR_MOUNT_ROOT, 5.8) and nothing
 * else answers it correctly for an arbitrary path: a bind mount shares its
 * parent's filesystem type and device number, so f_type and st_dev both report
 * "not mounted" for the one case that matters most, and mounting again on top
 * is the mistake that is hardest to notice afterwards.
 *
 * The second can only come from mountinfo, because that is where the options
 * actually in force are written down. A boolean cannot say "somebody remounted
 * it read-only", and that is a difference worth reporting rather than papering
 * over with our own idea of how the mount was configured.
 */
#ifndef HELMSMAN_MOUNT_H
#define HELMSMAN_MOUNT_H

#include <stdbool.h>
#include <stddef.h>
#include <sys/types.h>

#define HS_MOUNT_WHAT_MAX 512
#define HS_MOUNT_WHERE_MAX 512
#define HS_MOUNT_FSTYPE_MAX 64
#define HS_MOUNT_OPTIONS_MAX 1024
/* A comma-joined list of options that mount(2) does not know as flags. */
#define HS_MOUNT_DATA_MAX 1024

struct hs_mount_info {
    char what[HS_MOUNT_WHAT_MAX];
    char where[HS_MOUNT_WHERE_MAX];
    char fstype[HS_MOUNT_FSTYPE_MAX];
    char options[HS_MOUNT_OPTIONS_MAX];
};

/* 1 = a mount root, 0 = not, -errno = could not tell. Never follows a symlink:
 * the question is about the path itself, and a link is never a mount root.
 *
 * On a kernel without STATX_ATTR_MOUNT_ROOT (-ENOSYS) the caller is told so
 * instead of being given a guess; hs_mount_point_fallback() is the old
 * device-number rule, which is right except for bind mounts. */
int hs_mount_point(const char *path);

/* The 4.11-5.7 answer: a mount point's device differs from its parent's.
 * Exposed because the boot stages still need something on old kernels, and
 * because a test can show exactly which case it gets wrong. */
int hs_mount_point_fallback(const char *path);

/* Find the mountinfo record whose mount point is `path`, decoding the octal
 * escapes the kernel writes (\040 for a space). 1 = found, 0 = not mounted,
 * -errno = mountinfo itself could not be read. A record with a missing field
 * is still a record: the fields are left empty rather than dropping it. */
int hs_mount_info(const char *path, struct hs_mount_info *out);

/* Is `where` a path a mount unit may own? 0 = yes, -errno = no:
 *   -EINVAL  not absolute, not already simplified (//, /./, /../, trailing /),
 *            or something that is neither a directory nor a regular file
 *   -ELOOP   a symlink, which mountinfo could not then name
 * A path that does not exist yet is fine: the mount unit creates it. */
int hs_mount_where_ok(const char *path);

/* mount(2) flags implied by an option string, with everything mount(2) does not
 * know as a flag appended to `data` (NUL-terminated, empty when nothing is
 * left). Options are applied in order and each one clears its whole family
 * first, so `ro,rw` and `rw,ro` differ only in which came last -- the same
 * answer the kernel would give, and no dependence on table order.
 *
 * `unknown` (may be NULL) is set when a non-`=` option was not recognised: the
 * unit then refuses to mount unless SloppyOptions= says otherwise. */
unsigned long hs_mount_flags(const char *options, char *data, size_t cap,
                             bool *unknown);

#endif
