/*
 * A call that can block, run where blocking cannot hurt: a child process and
 * one int back through a pipe.
 *
 * mount(2) does not return until the filesystem is up. On a device that is
 * slow, or an NFS server that is gone, "until" is tens of seconds -- and while
 * it lasts, the manager is not stopped, it is stopped being a manager: no stop
 * deadline fires, no watchdog answers, SIGTERM cannot be handled. DESIGN 10.5
 * recorded that debt for .mount. This is the shape of the payment: the call
 * moves into a child, the manager stays in its loop, and the answer arrives
 * when the child is reaped.
 *
 * It is deliberately not an exec. The child is this program's own address
 * space, calling the same syscall with the same arguments; nothing is parsed
 * or re-derived from a command line, and no mount(8) behavior becomes ours.
 *
 * The answer travels through a pipe, not through the exit status, because an
 * errno does not fit in eight bits and the difference between EPERM and ENOTSUP
 * is the whole reason a mount failed. A child that dies without writing -- a
 * segfault, a SIGKILL from a stop deadline -- answers -EIO: "no answer", which
 * is not the same as "mount(2) said no".
 *
 * Not registered with the event loop, on purpose. The manager learns the
 * answer from the SIGCHLD it already reads, so a child stuck inside mount(2)
 * costs one entry in this table and nothing else. hs_helper_claim() is what the
 * reap path calls; the fd is read there, when the writer is gone and the read
 * cannot block.
 */
#ifndef HELMSMAN_HELPER_H
#define HELMSMAN_HELPER_H

#include <stdbool.h>

#include <sys/types.h>

struct hs_helper;

/* Runs in the child. Must not touch the manager's state: it is a copy of the
 * address space, not a second manager. Its return value is the answer. */
typedef int (*hs_helper_fn)(void *user);

/* Runs in the manager, once, after the child is gone. `rc` is what the child
 * returned, or -EIO when it died without saying. */
typedef void (*hs_helper_done)(void *user, int rc);

/* Forks. Returns 0 and fills *out, or a negative errno with nothing started.
 * A full table is -EAGAIN rather than an unbounded list: something is wrong if
 * eight of these are in flight at once. */
int hs_helper_spawn(hs_helper_fn fn, void *fn_user, hs_helper_done done,
                    void *done_user, struct hs_helper **out);

pid_t hs_helper_pid(const struct hs_helper *h);

/* Ask a child to end. The answer still arrives through hs_helper_claim(), as
 * -EIO if it never wrote one.
 *
 * SIGKILL is the only signal that works. The supervisor blocks SIGTERM and
 * SIGINT for its signalfd (supervise.c), and a child that never exec'd
 * inherits that mask: hs_helper_kill(h, SIGTERM) returns 0, the signal stays
 * pending in the child forever, and a mount(2) stuck on a dead server never
 * notices it. Ask for SIGKILL, or expect silence. */
int hs_helper_kill(struct hs_helper *h, int sig);

/* Called by the reap path for a pid the service tables do not know. Reads the
 * answer, runs the callback, frees the record, and returns true when the pid
 * was one of ours. */
bool hs_helper_claim(pid_t pid);

/* Tests: end and forget every child this module is holding. */
void hs_helper_reset(void);

#endif
