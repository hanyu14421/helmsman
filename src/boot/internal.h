/*
 * What the boot stages share: path joining under --root=, a "is this a
 * directory" test, and running a short-lived child with a deadline (fsck and
 * the like). Not public API -- stages are the only callers.
 */
#ifndef HELMSMAN_BOOT_INTERNAL_H
#define HELMSMAN_BOOT_INTERNAL_H

#include "helmsman/boot.h"

#include <stdbool.h>
#include <stddef.h>

/* Joins the boot root with `path` into `buf`. Returns 0 or -ENAMETOOLONG. */
int hs_boot_path(const struct hs_boot *b, char *buf, size_t cap,
                 const char *path);

bool hs_boot_is_dir(const char *path);

/* True when the boot root is the machine itself, not a test tree. Stages that
 * touch the running kernel (mounts, cgroups, reboot) ask this first. */
bool hs_boot_is_machine(const struct hs_boot *b);

/* mkdir -p. Returns 0, or -errno from the first directory that could not be
 * created (EEXIST is success). */
int hs_boot_mkdir_p(const char *path);

/* Runs argv (NULL terminated) with stdout/stderr on the console we already
 * have, and waits up to `timeout_ms`. Returns the exit status (>= 0), -errno
 * when the child could not be started or waited for, or -ETIMEDOUT after
 * killing it. */
int hs_boot_run_child(char *const argv[], int timeout_ms);

/* S5 does the root, S5.1 the check, S5.2 the write-back, S5.3 cgroups, S5.4
 * the scope init joins so shutdown knows what it started, S5.5 fstab, S6 the
 * machine id, S8 the hostname. */
extern const struct hs_stage hs_stage_s5;
extern const struct hs_stage hs_stage_s5_1;
extern const struct hs_stage hs_stage_s5_2;
extern const struct hs_stage hs_stage_s5_3;
extern const struct hs_stage hs_stage_s5_4;
extern const struct hs_stage hs_stage_s5_5;
extern const struct hs_stage hs_stage_s6;
extern const struct hs_stage hs_stage_s7;
extern const struct hs_stage hs_stage_s8;

/* The mount flags of `path` as the kernel reports them, plus whether MS_RDONLY
 * is among them. Defined in mounts.c; shutdown needs it to put / back. */
int hs_boot_root_flags(const char *path, unsigned long *out, bool *read_only);

/* S5.5, exposed so the mount loop can be tested where mount(2) is allowed. */
int hs_boot_fstab_mount(struct hs_boot *b, size_t *mounted, size_t *failed);

/* S5.3's second step, split out so it can be tested without a mount: the line
 * cgroup.subtree_control wants, built from the contents of cgroup.controllers,
 * and what a kernel accepts when it refuses that line as a whole. `write`
 * appends one line to the file and returns 0 or -errno. */
typedef int (*hs_cg_write_fn)(void *user, const char *line);

size_t hs_boot_cg_wanted(const char *list, char *out, size_t cap, size_t used);
size_t hs_boot_cg_delegate(const char *wanted, hs_cg_write_fn write, void *user,
                           char *effective, size_t cap);

#endif /* HELMSMAN_BOOT_INTERNAL_H */
