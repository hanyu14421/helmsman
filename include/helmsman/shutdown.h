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

#define HS_MOUNT_PATH_MAX 256
#define HS_MOUNT_MAX 64

struct hs_mount_list {
    size_t count;
    char path[HS_MOUNT_MAX][HS_MOUNT_PATH_MAX];
};

struct hs_shutdown_report {
    size_t unmounted;
    size_t failed;
    size_t retried; /* unmounted only by the lazy second pass */
};

/*
 * Turns /proc/self/mountinfo text into the order things must be unmounted in:
 * deepest path first, "/" left out, duplicates dropped, octal escapes decoded.
 * Returns 0, or -ENOSPC when there are more mounts than HS_MOUNT_MAX.
 */
int hs_shutdown_order(const char *mountinfo, size_t len,
                      struct hs_mount_list *out);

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

/* Puts / back to read-only. Returns 0, or -errno from the remount. */
int hs_shutdown_root_read_only(void);

#endif /* HELMSMAN_SHUTDOWN_H */
