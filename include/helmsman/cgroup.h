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
#include <sys/types.h>

struct hs_service;

/* The parent of every per-unit directory. Made here on first use: on a boot
 * where helmsman is PID 1 there is no runtime above it to have delegated the
 * hierarchy, and a feature that waits for one would never run on the machine
 * it was written for. */
#define HS_CGROUP_ROOT "/sys/fs/cgroup/helmsman.slice"
/* Per generation, in case a directory is still held: the base, then .1 .2 ...
 *
 * Four is a trade, and the trade has a visible end: a KillMode=process unit
 * leaves its directory behind on every stop by design (it is told not to reach
 * outside), so those directories are what use the names up -- from the fifth
 * start such a unit runs without a scope and says so each time. Losing the
 * scope is the cheaper failure; sharing a directory with the previous
 * generation is the expensive one (one stop would kill the other's
 * leftovers). docs/DESIGN.md tells the same story for people who read docs. */
#define HS_CGROUP_GENERATIONS 4
/* A leaf after transliteration. The path budget is HS_SCOPE_PATH_MAX, so this
 * is the room the root leaves -- a name that does not fit gets no scope rather
 * than a truncated one. */
#define HS_CGROUP_NAME_MAX 200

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
