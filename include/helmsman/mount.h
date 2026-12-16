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

/* Why a mount unit's last start or stop ended the way it did. The names are
 * what `status` shows; the errno mapping is deliberately coarse, because a
 * longer list of numbers does not tell anyone what to change. */
enum hs_mount_reason {
    HS_MOUNT_OK = 0,   /* mounted, or unmounted: nothing to add */
    HS_MOUNT_ALREADY,  /* already there when the start asked: adopted */
    HS_MOUNT_DRIFT,    /* there, but not as the unit describes it */
    HS_MOUNT_BADOPT,   /* an option mount(2) does not know, SloppyOptions= off */
    HS_MOUNT_ENOENT,
    HS_MOUNT_EBUSY,
    HS_MOUNT_EPERM,
    HS_MOUNT_EBADTYPE,
    HS_MOUNT_ENOTSUP,
    HS_MOUNT_SYMLINK,
    HS_MOUNT_NOTMOUNTED,
    HS_MOUNT_DETACHED, /* busy, and the lazy fallback took the last layer */
    HS_MOUNT_EIO,
    /* The call never reached the kernel: no child could be made (the helper
     * table was full, or fork failed). Separate from EIO on purpose -- EIO is
     * "the child ran and said nothing", and telling those two apart is the
     * difference between a process-resource problem and a kernel answer. */
    HS_MOUNT_NOSPAWN,
};

const char *hs_mount_reason_name(enum hs_mount_reason r);

struct hs_service;
struct hs_service_config;

/* The same start, in the three pieces it is made of, for a caller that runs
 * the middle one somewhere else (see helmsman/helper.h). prepare() answers
 * whether a call is needed at all -- 1 = already there, 0 = call, -errno =
 * refused; it reads options and the mount table, and cannot hang. call() is
 * the part that can: make_point() and mount(2)/swapon(2), no manager state,
 * safe in a child. finish() turns the answer into a reason, a log line and
 * the after-the-fact check. */
int hs_mount_unit_prepare(struct hs_service *svc);
int hs_mount_unit_call(const struct hs_service_config *cfg);
int hs_mount_unit_finish(struct hs_service *svc, int rc);

/* The stop's three pieces. call_stop() answers 0 = unmounted, 1 = detached
 * (busy, lazy fallback took the layer), -errno = refused. */
int hs_mount_unit_prepare_stop(struct hs_service *svc);
int hs_mount_unit_call_stop(const struct hs_service_config *cfg, bool detach_ok);
int hs_mount_unit_finish_stop(struct hs_service *svc, int rc);

/* Start or stop the mount this unit calls for, and set svc->mount_reason.
 *
 * These are the straight-line wrappers: prepare, call, finish on one stack. The
 * supervisor does not use them -- it hands call() to a helper child and answers
 * a client when the child reports (DESIGN 10.0.3) -- but a caller with no event
 * loop to keep turning can. 0 means the unit is now mounted (start) or
 * unmounted (stop); -errno means it is not, and the reason says which step
 * refused. A .swap unit goes through swapon(2)/swapoff(2) instead. */
int hs_mount_unit_start(struct hs_service *svc);

/* `detach_ok` is the shutdown override: during shutdown LazyUnmount= is not
 * consulted, so a unit that wrote `no` cannot leave the machine stuck on
 * EBUSY (DESIGN 11.4). Outside shutdown it is false and the key decides. */
int hs_mount_unit_stop(struct hs_service *svc, bool detach_ok);

/* Reload is the remount, and the only place this tree sets MS_REMOUNT: the
 * loader drops `remount` from Options= for exactly that reason. What= and
 * Type= are NULL in the call -- the options of what is already mounted are
 * being changed, not a new mount made. A changed Type= is not a remount (the
 * superblock stays), so it is reported and left for a stop and a start.
 * -EOPNOTSUPP for swap, -ENOENT when it is not mounted. */
int hs_mount_unit_reload(struct hs_service *svc);

#endif
