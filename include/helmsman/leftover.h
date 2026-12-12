/*
 * Everything still running when the manager has finished stopping its services.
 *
 * A service that daemonises, a grandchild that outlived its parent, a helper
 * that never got the message -- none of them are known to the supervisor any
 * more, and all of them can hold a mount open or write to a filesystem that is
 * about to be unmounted. The end of a boot is not a state machine; it is the
 * one moment where the answer is "the machine, not the units".
 *
 * The rule is the usual one, and it is the last one: SIGTERM, a bounded grace
 * period, then SIGKILL. Nothing here waits forever -- a machine that cannot be
 * shut down because one process refuses to leave is worse than a process that
 * dies without a chance to clean up.
 *
 * Everything outside the process table is passed in, so the escalation can be
 * tested without signalling the machine the tests run on.
 */
#ifndef HELMSMAN_LEFTOVER_H
#define HELMSMAN_LEFTOVER_H

#include "helmsman/scope.h"

#include <stdbool.h>
#include <stddef.h>
#include <sys/stat.h>
#include <sys/types.h>

struct hs_leftover_ops {
    /* Every process that should be asked to leave: no init, no self, no kernel
     * threads, no zombies. Allocates *pids; the caller frees. */
    int (*list)(pid_t **pids, size_t *n, void *user);
    /* 0 on success or when the process is already gone; -errno otherwise. */
    int (*send)(pid_t pid, int sig, void *user);
    bool (*alive)(pid_t pid, void *user);
    void (*wait_ms)(unsigned ms, void *user);
    /* Optional: collect dead children. Only the cgroup path needs it, because
     * a zombie keeps its cgroup populated and the kernel would then say the
     * subtree is not empty. May be NULL. */
    void (*reap)(void *user);
};

struct hs_leftover_report {
    size_t found;    /* processes the pass started with */
    size_t termed;   /* SIGTERM delivered */
    size_t killed;   /* SIGKILL sent after the grace period */
    size_t refused;  /* signal not allowed: EPERM, not ESRCH */
    size_t survived; /* still alive after SIGKILL and its wait */
    /* Processes that were not in the list at all: a child forked on the way
     * out, discovered by re-reading the subtree and ended one at a time. */
    size_t swept;
    /* Processes on the machine that are not in the subtree and were therefore
     * not asked to leave -- other people's containers, mostly. Counted, never
     * signalled: the boundary is the whole point of using the scope as the
     * list. Only filled in when the pass had a scope. */
    size_t outside;
    /* Where the list came from, and whether the end was one write instead of
     * one signal per pid. Both are facts about *how* the machine was cleared,
     * which a log line is allowed to mention and a test is allowed to check. */
    bool by_cgroup;  /* the list came from cgroup.procs, not /proc */
    /* One write to cgroup.kill was needed after the per-process pass: the
     * subtree would not empty one at a time, so it was ended as a subtree. */
    bool cg_killed;
    /* The kernel still reports processes in the subtree after the write. It
     * counts things the pid list never saw, so it is the only field that can
     * speak for a child forked on its way out; `survived` cannot. */
    bool scope_populated;
};

/*
 * Why the pass needs a scope at all is in scope.h; this is the one call site.
 *
 * When there is a scope, it *is* the list: the subtree is what this boot
 * started, the kernel keeps it current, and everything outside it belongs to
 * somebody else -- a container runtime moved its processes out of our cgroup
 * precisely so that ending our boot would not end them. Reading /proc there
 * would overrule that, so this pass does not: it ends the subtree and counts
 * the rest (`outside`) instead of signalling it.
 *
 * NULL, or a scope that is not there, is the ladder this file always had:
 * /proc for the list, one signal per pid. That path is coarser by nature --
 * on a machine without cgroup2 there is only one table -- and it is the
 * degraded answer, not a second opinion.
 */
int hs_leftover_scope_end(const struct hs_scope *scope,
                          const struct hs_leftover_ops *ops, void *user,
                          unsigned grace_ms, unsigned wait_ms,
                          struct hs_leftover_report *out);

/*
 * SIGTERM, wait up to `grace_ms` in `wait_ms` steps, SIGKILL what is left,
 * then keep re-reading the subtree for up to `wait_ms` and end whatever
 * appeared since the list was taken -- one process at a time, the way a
 * service is stopped. A single write to cgroup.kill is the last resort, for a
 * subtree that will not empty one at a time. Sets *out and returns 0, or
 * -EINVAL / -ENOMEM. Surviving processes are reported, not an error: the
 * caller logs and goes on.
 *
 * A signal that cannot be sent is only "it is gone" when it failed with ESRCH.
 * Anything else -- EPERM, most obviously -- means the process is still there
 * and we were not allowed to ask it to leave, so it keeps its place in the
 * escalation and in the count; pretending it left would make the report lie
 * about a line the shutdown is supposed to guarantee.
 */
int hs_leftover_end(const struct hs_leftover_ops *ops, void *user,
                    unsigned grace_ms, unsigned wait_ms,
                    struct hs_leftover_report *out);

/* The real thing: /proc for the list, kill(2) for the signals. */
int hs_leftover_end_rest(unsigned grace_ms, unsigned wait_ms,
                         struct hs_leftover_report *out);

/*
 * The processes that were already running when the scope was created, which
 * the scope therefore does not hold: descendants of PID 1 at S5.4 -- the
 * initramfs's helpers, whatever /init forked before it became us. Read from
 * `dir` instead of /proc so the filter can be tested on a fixture; the caller
 * then writes each one into the scope (hs_scope_add) once, at boot.
 *
 * Reading is repeated until a pass adds nothing. A single snapshot cannot see
 * a child forked between the read and the migration that follows it, and the
 * kernel does not move existing children with their parent -- so the table is
 * read again, and again, until the answer stops growing. The bound exists
 * because a process table is finite but a loop is not.
 */
int hs_leftover_boot_children(const char *dir, pid_t **pids, size_t *n);

/*
 * Ownership without a cgroup. A process in another PID namespace is not ours,
 * however visible it is in /proc -- that is the container sharing the host's
 * namespace, and the host's /proc bind-mounted into it. Two processes in the
 * same namespace see the same namespace object, so <dir>/<pid>/ns/pid stats to
 * the same inode as the reference; anything we cannot prove is ours is dropped.
 */
void hs_leftover_keep_owned(const char *dir, const struct stat *ref,
                            pid_t *pids, size_t *n);

/* This process's namespace, as a stat to compare against. False when there is
 * no /proc/self/ns/pid to read, which on a kernel without PID namespaces is
 * the expected answer. */
bool hs_leftover_self_ns(struct stat *ref);

/* What one adoption pass came to. `found` counts distinct candidates, not
 * attempts: a process that would not move is looked at once, however many
 * rounds it takes to decide that nobody else is coming. `gone` is ESRCH -- it
 * died between the read and the write -- and `failed` is everything else,
 * which on a real machine is EPERM and is the only one worth a warning: those
 * processes keep running outside the boundary the scope is supposed to be.
 * `err` is the first of them, negated, so the caller can say why. */
struct hs_adopt_report {
    size_t found;
    size_t moved;
    size_t gone;
    size_t failed;
    int err;
    /* False when the scan used every round and was still finding processes it
     * had not seen: the boundary may be narrower than the boot chain. The
     * counts stay true; only the "no more to take" claim is withdrawn. */
    bool converged;
};

/*
 * The same, done for real: adopt into `scope` until nothing new turns up, and
 * report what happened to each candidate. Called from S5.4 only; failure to
 * move one process is not an error for the boot, so the counts are the answer
 * and the return value says only whether the process table could be read.
 *
 * One pass is not enough even after the read above: a process forked between
 * the last scan and its parent's migration is not in any snapshot we took and
 * stays outside the scope forever. So the pass repeats -- scan, compare
 * against what the scope already holds, move what is missing -- and stops when
 * a round moves nothing.
 */
int hs_leftover_adopt_wave(const struct hs_scope *scope, const char *dir,
                           struct hs_adopt_report *out);

/*
 * Whether adoption is finished: one round that moved nobody is the answer, and
 * otherwise the round count and the time window bound it. Exposed because the
 * decision is the part with judgement in it -- a fixture table cannot fork
 * during a scan, so the bounds would otherwise never be reached by a test.
 */
bool hs_adopt_round_done(unsigned round, uint64_t elapsed_ms, size_t moved);

/*
 * What the pass makes of one pid. Separated out because it is the part with
 * judgement in it -- a zombie answers kill(pid, 0), and a kernel thread answers
 * it too -- and a judgement call that cannot be tested is a guess.
 */
enum hs_proc_kind {
    HS_PROC_GONE = 0, /* no such process */
    HS_PROC_ZOMBIE,   /* died, waiting to be reaped: already gone for our purpose */
    HS_PROC_KTHREAD,  /* kernel thread: no executable, nothing to end */
    HS_PROC_ALIVE,
};

enum hs_proc_kind hs_leftover_kind(pid_t pid);

/* Signal one process, errno turned into a return value. 0 or -errno.
 *
 * By pidfd where the kernel has one: a pid is a number the kernel reuses, so
 * between the read that chose this process and the kill that ends it the
 * number can name somebody else. pidfd_open() names the process; the signal
 * goes through the handle, and a pid that died before the open is ESRCH
 * instead of a stranger's signal. Kernels before 5.3 have no pidfd_open, and
 * there kill(2) is the old answer with the old window. */
int hs_leftover_signal(pid_t pid, int sig);

/*
 * The three real operations, exposed one by one because none of them signals
 * anything and each can be checked cheaply: the list must hold a process the
 * test just forked and must not hold itself, aliveness must go false when a
 * child is reaped, and the wait must actually wait. What cannot be tested here
 * is the whole pass -- it signals the machine it runs on, which on a developer
 * box is the wrong machine.
 */
int hs_leftover_list_rest(pid_t **pids, size_t *n);
/* The same scan, read from `dir` instead of /proc, so the arithmetic around an
 * empty, a full or an unreadable directory can be had without a /proc. */
int hs_leftover_list_dir(const char *dir, pid_t **pids, size_t *n);
bool hs_leftover_alive_rest(pid_t pid);
void hs_leftover_wait_ms(unsigned ms);

#endif /* HELMSMAN_LEFTOVER_H */
