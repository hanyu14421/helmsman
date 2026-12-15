/*
 * The cgroup helmsman puts itself in, so the end of the machine has a list.
 *
 * Scanning /proc answers "every process on this machine", which is a different
 * question from "every process this boot started" -- and it is answered from a
 * snapshot, so anything that forks after the snapshot is missed. A cgroup2
 * directory that init joins at boot answers the right question, and the kernel
 * keeps the membership current without being asked.
 *
 * Three things come out of it, in increasing order of what they claim:
 *
 *   cgroup.procs   the processes in the subtree, now: the list to signal
 *   cgroup.kill    (kernel 5.14) one write ends the subtree, including
 *                  anything forked between the SIGTERM and the SIGKILL
 *   cgroup.events  "populated 0" is the kernel saying the subtree is empty,
 *                  which is stronger than polling each pid and hoping
 *
 * None of it is required. A container whose runtime did not delegate the
 * hierarchy has no directory to create, an old kernel has no cgroup.kill, and
 * a machine may have no cgroup2 at all; every function here reports that
 * plainly and the shutdown falls back to /proc. This is an improvement in what
 * can be *known*, not a new requirement for booting.
 */
#ifndef HELMSMAN_SCOPE_H
#define HELMSMAN_SCOPE_H

#include <stdbool.h>
#include <stddef.h>
#include <sys/types.h>

/* Where a real boot puts it. A test tree passes its own directory to
 * hs_scope_open() instead; the path is never assembled behind the caller's
 * back. */
#define HS_SCOPE_DIR "/sys/fs/cgroup/helmsman.scope"
#define HS_SCOPE_PATH_MAX 256

struct hs_scope {
    char dir[HS_SCOPE_PATH_MAX];
    /* The kernel knows cgroup.kill from 5.14. False means the escalation has to
     * be a list of pids again -- which is exactly what it was before. */
    bool have_kill;
};

/*
 * 1 when `dir` is a cgroup we can read, 0 when it is not there (the normal
 * answer in a container without delegation), -errno when it is there and
 * broken. Fills *s on 1.
 */
int hs_scope_open(struct hs_scope *s, const char *dir);

/* mkdir + open + join, in that order, for the boot stage. -EEXIST on the mkdir
 * is not an error: a reload of a boot that already ran finds its own scope. */
int hs_scope_create(struct hs_scope *s, const char *dir);

/* Put this process in the scope. Everything it forks afterwards inherits it,
 * which is the whole point: no per-child race, no moving children one by one. */
int hs_scope_join(const struct hs_scope *s);

/* mkdir + open, without joining. A per-service scope is joined by the service's
 * own child, so the manager must be able to hand out a directory it is not in:
 * were it inside, cgroup.kill would end the manager too. */
int hs_scope_mkdir(struct hs_scope *s, const char *dir);

/* Join a scope by path, for the child between fork and exec: it has the path
 * and must not build (or share) anything else. */
int hs_scope_join_path(const char *dir);

/* rmdir. Refused while the kernel still counts a process, which is what makes
 * it safe to call this on every stop without looking first. */
int hs_scope_remove(const struct hs_scope *s);

/* Put one more process into the scope. Used once, at S5.4, for what the boot
 * chain had already started: those are children of PID 1 and therefore ours,
 * but they were forked before this directory existed, so they inherited the
 * root cgroup and the subtree would not list them. -errno on refusal (a kernel
 * thread, a process that just died, no permission to move it). */
int hs_scope_add(const struct hs_scope *s, pid_t pid);

/* Every pid in the subtree except this process, from cgroup.procs. Does not
 * judge whether a pid is worth signalling -- leftover.c does that. */
int hs_scope_pids(const struct hs_scope *s, pid_t **pids, size_t *n);

/* True when this process is the only thing left in the subtree. The kernel's
 * "populated" cannot answer that while we are still inside -- and if we could
 * not leave, we are still inside. An unreadable list is not "alone". */
bool hs_scope_alone(const struct hs_scope *s);

/* True only when the kernel says the subtree is empty. An unreadable
 * cgroup.events is "not empty": the caller must not conclude that the machine
 * is clear from a file it could not read. */
bool hs_scope_empty(const struct hs_scope *s);

/* Move out to the parent before killing the subtree: the scope contains this
 * process too. The root cgroup is exempt from the no-internal-process rule,
 * which is why the parent can take us while the child is being emptied. */
int hs_scope_leave(const struct hs_scope *s);

/* Write to cgroup.kill. Ends every process in the subtree, atomically. */
int hs_scope_kill(const struct hs_scope *s);

/* "populated 0" in a cgroup.events text, for the parser and its test. */
bool hs_scope_events_empty(const char *text);

#endif /* HELMSMAN_SCOPE_H */
