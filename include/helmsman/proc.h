/*
 * Process spawning: fork, exec, and telling the difference between "it is
 * running" and "the exec failed".
 *
 * The error pipe is the point. fork() succeeding means a clone of us exists;
 * it does not mean the program started. A child that writes errno into a
 * close-on-exec pipe gives the parent a synchronous answer: EOF means the exec
 * happened, four bytes means it did not, and the service never reaches
 * "started" carrying a lie.
 */
#ifndef HELMSMAN_PROC_H
#define HELMSMAN_PROC_H

#include "helmsman/compat.h"
#include "helmsman/unit.h"

#include <sys/types.h>

/*
 * Make this process the reaper of its orphaned descendants, so a service that
 * daemonizes cannot hand its daemon to init and outlive our ability to see it
 * die.
 *
 * PID 1 is already the reaper of everything in its namespace; the call exists
 * for every other mode, where a daemonized grandchild would otherwise be
 * reparented to the host's init and `waitpid()` would never answer. That is
 * the whole mechanism Type=forking needs, and the reason it is not optional:
 * a manager that cannot reap what its services leave behind cannot report when
 * those processes end.
 *
 * Returns 0, or -errno if the kernel refused. A refusal is not degradable
 * quietly -- it means exactly the mode above is unavailable -- so the caller
 * decides whether to run without it, in the open.
 */
int hs_proc_become_subreaper(void);

/*
 * The kernel's own answer to "is this the same process": field 22 of
 * /proc/<pid>/stat, the start time in clock ticks since boot. A pid is a name
 * the kernel reuses; this number is not. It is how Type=forking decides that
 * the pid in a pid file is the daemon this start produced rather than a
 * stranger that inherited the number.
 *
 * Returns 0 and *ticks, -ESRCH when there is no such process, or -errno. A
 * zombie still answers -- /proc/<pid>/stat is there until the reap, and its
 * start time is a real one -- so a caller that must not adopt a dead process
 * has to look at the state itself; this call answers "which process holds the
 * number and when it began", not "is it alive".
 */
int hs_proc_start_ticks(pid_t pid, unsigned long long *ticks);

/*
 * Spawn the program described by cfg. On success *pid_out is the child and it
 * has exec'd (or is about to; the error pipe has already told us). On failure
 * returns a negative errno and reaps the child if one was created.
 *
 * `name` is only used for diagnostics. `manager_env` is the outermost
 * NAME=VALUE layer (may be NULL); the unit's own Environment= is applied on
 * top of it, so a unit file always wins over a control client.
 */
/* Where RunAsConsole= points. Defaults to /dev/console; a manager started with
 * --console=PATH hands out that path instead, which is how a test without a
 * console can still prove the key claims one. */
void hs_proc_set_console_path(const char *path);
const char *hs_console_path(void);

/* Hand the child the console: its own session, the terminal as the controlling
 * tty, and descriptors 0, 1 and 2 on it. Never returns on failure. */
void hs_child_console(int err_fd);

/* The last thing a failed child does: hand its errno to the parent through the
 * pipe and refuse to exec. Not to be called from the manager itself. */
void hs_child_fail(int err_fd, int err);

int hs_proc_spawn(const struct hs_service_config *cfg, const char *name,
                  const struct hs_strvec *manager_env, pid_t *pid_out);

/*
 * Like hs_proc_spawn(), but a StandardOutput=pipe service has its output
 * captured: `capture_fd` receives the read end (non-blocking, CLOEXEC-free by
 * design -- the manager owns it). Other log targets leave *capture_fd at -1.
 * `extra_env` is one NAME=VALUE applied after the unit's own Environment=:
 * the manager's channels (today only NOTIFY_SOCKET) are not the unit's to
 * override, which is also how systemd orders it.
 * Returns 0, or -errno when the fork, the pipe or the exec failed.
 */
/*
 * `listen`/`nlisten` are inherited descriptors for a service started by a
 * socket unit: they land on fd 3..3+n-1 with close-on-exec cleared, and
 * $LISTEN_FDS/$LISTEN_PID are set to match. Pass 0 and NULL when there are
 * none.
 */
int hs_proc_spawn_fd(const struct hs_service_config *cfg, const char *name,
                     const struct hs_strvec *manager_env,
                     const char *extra_env, const int *listen, size_t nlisten,
                     pid_t *pid_out, int *capture_fd,
                     const char *cgroup);

/*
 * The Accept=yes instance: the same spawn, but the accepted connection is the
 * child's stdin and stdout. The program is a filter on one conversation; it
 * does not get a listener, a readiness channel or a loop of its own.
 */
int hs_proc_spawn_conn(const struct hs_service_config *cfg, const char *name,
                       const struct hs_strvec *manager_env, const char *extra_env,
                       int conn_fd, pid_t *pid_out, int *capture_fd,
                       const char *cgroup);

/*
 * Same contract for the unit's ExecStop= command. The environment, working
 * directory and StandardOutput= are the service's: a shutdown command runs in
 * the same world the service ran in. -EINVAL when the unit has no ExecStop=.
 */
int hs_proc_spawn_stop(const struct hs_service_config *cfg, const char *name,
                       const struct hs_strvec *manager_env, pid_t *pid_out);

/*
 * The unit's ExecReload= command: the same world as ExecStop=, run while the
 * service keeps running. -EINVAL when the unit has no ExecReload=.
 */
int hs_proc_spawn_reload(const struct hs_service_config *cfg, const char *name,
                         const struct hs_strvec *manager_env, pid_t *pid_out);
/*
 * One ExecStartPre= line. No inherited descriptors and no readiness channel:
 * a preparation command is not the service, and whatever it opens is for the
 * filesystem, not for fd 3.
 */
int hs_proc_spawn_pre(const struct hs_service_config *cfg, const char *line,
                      const char *name, const struct hs_strvec *manager_env,
                      pid_t *pid_out, const char *cgroup);

/*
 * Any single line that is not the service: ExecStartPre=, ExecStopPost=. Same
 * environment, working directory and StandardOutput= as the service, no
 * inherited descriptors, no readiness channel.
 */
int hs_proc_spawn_line(const struct hs_service_config *cfg, const char *line,
                       const char *name, const struct hs_strvec *manager_env,
                       pid_t *pid_out, const char *cgroup);
#endif /* HELMSMAN_PROC_H */
