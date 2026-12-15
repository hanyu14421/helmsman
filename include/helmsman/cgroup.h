/*
 * A cgroup per service: what makes KillMode=control-group mean the subtree.
 *
 * A process group is decided by setpgid(), and a service can undo it with
 * setsid() -- a daemonising program does exactly that on purpose, then forks
 * again. The group then holds the leader, and the subtree holds everything
 * else, so "control-group" with a process group is a promise the manager
 * cannot keep: the escape is not a bug in the service, it is a thing the
 * service is entitled to do.
 *
 * The scope itself is hs_scope's -- mkdir, cgroup.procs, cgroup.kill,
 * cgroup.events. What lives in this module is the policy: one directory per
 * unit, joined by the unit's own child, removed when the unit stops and the
 * kernel says the subtree is empty.
 *
 * Same degradation as the boot scope, deliberately: a machine that did not
 * delegate this hierarchy gets no directories and every unit behaves exactly
 * as it did before. Nothing here is required for a service to start.
 */
#ifndef HELMSMAN_CGROUP_H
#define HELMSMAN_CGROUP_H

#include <stdbool.h>

struct hs_service;

/* The parent of every per-unit directory. Not created here: a system that has
 * the parent is one whose runtime delegated the hierarchy, and one that does
 * not is one where the feature is simply absent. */
#define HS_CGROUP_ROOT "/sys/fs/cgroup/helmsman.slice"
#define HS_CGROUP_NAME_MAX 192

/*
 * Whether this machine can hold per-unit scopes at all: the parent directory
 * exists and we may write in it. A question about the machine, not about a
 * file -- which is why helmsman-check asks it before promising anything on a
 * unit's behalf.
 */
bool hs_cgroup_available(void);

/*
 * Give this unit a scope. Returns 0 whether or not one could be made: absent
 * cgroups are not a unit failure, and svc->cg_on says which happened. Idempotent
 * -- a restart calls it again with the old scope already released.
 */
int hs_cgroup_unit_setup(struct hs_service *svc);

/*
 * Take the scope away once the unit is down: kill what outlived it under the
 * unit's own KillMode=, then rmdir. A scope that still holds processes after
 * that is kept and reported, because removing the directory would hide them.
 */
void hs_cgroup_unit_release(struct hs_service *svc);

#endif /* HELMSMAN_CGROUP_H */
