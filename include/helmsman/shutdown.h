/*
 * Going down: the other half of the boot stages.
 *
 * Boot mounted /proc, /sys, /dev, /dev/pts, /dev/shm, /run, whatever fstab
 * asked for, and made / writable. A machine that leaves those behind is not
 * "shut down", it is "stopped": the next boot finds a root filesystem with a
 * mount count it did not expect, /run holding the previous boot's state, and a
 * dirty superblock nobody flushed.
 *
 * So the sequence here is the mirror image of S5..S8: save the random seed
 * (S7), flush, unmount everything below / deepest-first -- including entries
 * this manager did not mount itself, because a partition fstab mounted is ours
 * to release -- and put / back to read-only.
 *
 * The unloading is driven by /proc/self/mountinfo rather than by a ledger of
 * what boot did. A ledger is only right if every path that mounted something
 * remembered to write to it; mountinfo is right by definition. It also gets
 * the ordering for free: the list is sorted by path depth.
 */
#ifndef HELMSMAN_SHUTDOWN_H
#define HELMSMAN_SHUTDOWN_H

#include "helmsman/compat.h"

/* No longer a limit on what the parser accepts: a mount point is copied at its
 * own length. It stays as the scratch size tests use when writing mountinfo. */
#define HS_MOUNT_PATH_MAX 256
/*
 * Not a table size: the list is allocated to fit. This is the point at which a
 * mountinfo file stops describing a machine and starts describing a fault, and
 * it is four thousand because a real one with containers, bind mounts and
 * overlay layers reaches the low hundreds -- 64 was a guess that a container
 * host would walk straight past.
 */
#define HS_MOUNT_MAX 4096

struct hs_mount_list {
    size_t count;
    char **path; /* count entries, each one mount point */
};

/* Set in `left` when the check could not be made: /proc was already gone, so
 * nothing could be read, and "unknown" must not be printed as "zero". */
#define HS_MOUNT_LEFT_UNKNOWN ((size_t)-1)

struct hs_shutdown_report {
    size_t unmounted;
    size_t failed;
    size_t retried; /* unmounted only by the lazy second pass */
    size_t left;    /* measured after the pass, before /proc itself came down */
};

/*
 * Turns /proc/self/mountinfo text into the order things must be unmounted in:
 * deepest path first, "/" left out, octal escapes decoded.
 *
 * One entry per mountinfo record, not per path. The same mount point twice in
 * mountinfo means two mounts stacked on each other, and umount2(2) removes one
 * layer at a time -- collapsing them would leave every layer but the top one
 * behind, which is the one way this list can be wrong while looking right.
 *
 * Allocates; release with hs_shutdown_list_free(). Returns 0, -ENOMEM, or
 * -ENOSPC when there are more than HS_MOUNT_MAX mounts.
 */
int hs_shutdown_order(const char *mountinfo, size_t len,
                      struct hs_mount_list *out);
void hs_shutdown_list_free(struct hs_mount_list *list);

/*
 * Unmounts everything in `list`, in order. `umount_fn` returns 0 or -errno;
 * the lazy second pass asks for MNT_DETACH and is only used for the ones that
 * failed the first time. Nothing here calls umount2 directly, so the order and
 * the retry rule can be tested without a mount namespace to break.
 */
int hs_shutdown_unmount(const struct hs_mount_list *list,
                        int (*umount_fn)(const char *path, bool lazy,
                                         void *user),
                        void *user, struct hs_shutdown_report *out);

/* The real thing: read mountinfo, unmount, then a lazy pass for stragglers. */
int hs_shutdown_unmount_all(struct hs_shutdown_report *out);

/*
 * The same sequence with the outside world passed in, so the part that can be
 * wrong -- /proc going last, the report meaning what it says -- can be tested
 * without unmounting the machine the tests run on.
 * `left_fn` re-reads the machine; it is called once, between the two passes.
 */
int hs_shutdown_take_down(const char *mountinfo, size_t len,
                          int (*umount_fn)(const char *path, bool lazy,
                                           void *user),
                          int (*left_fn)(void *user, size_t *left),
                          void *user, struct hs_shutdown_report *out);

/*
 * How many mount points other than "/" and "/proc" are still mounted right
 * now. Re-reads mountinfo, because "we tried" and "it is gone" are different
 * claims and only this one can be checked. /proc is excluded because it is the
 * only mount the check runs before: no /proc, no mountinfo.
 * Returns 0 with *left set, or -errno.
 */
int hs_shutdown_remaining(size_t *left);

/* The counting half, on mountinfo text handed in. Counts mount points other
 * than "/" and "/proc". */
int hs_shutdown_remaining_of(const char *mountinfo, size_t len, size_t *left);

/* Puts / back to read-only. Returns 0, or -errno from the remount. */
int hs_shutdown_root_read_only(void);

#endif /* HELMSMAN_SHUTDOWN_H */
