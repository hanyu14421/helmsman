/*
 * The supervisor's private shape. Public users see an opaque pointer; the
 * dependency module needs the service array, so it lives here rather than in
 * the installed header.
 */
#ifndef HELMSMAN_SUPERVISOR_INTERNAL_H
#define HELMSMAN_SUPERVISOR_INTERNAL_H

#include "helmsman/str.h"
#include "helmsman/unit.h"
#include "helmsman/supervise.h"

/* Not an errno: "a requirement failed", distinct from a fork failure so the
 * caller can report the right reason. */
#define HS_EDEPFAILED 2000

/* How long SIGKILL gets to be noticed before the supervisor says it is not. */
#define HS_STOP_KILL_WAIT_MS 5000u

/*
 * The two clocks a service runs on, in service/deadlines.c: the start budget
 * while it is STARTING, and the escalation while it is STOPPING. Four calls
 * instead of a handler argument, so the choice of clock and the choice of
 * reaction cannot drift apart.
 */
void hs_service_deadline_start(struct hs_service *svc);
/* How long a STARTING service may stay STARTING: TimeoutStartSec= if it was
 * written, the 90s default if it was not, 0 for "no deadline at all". One
 * number for every ready shape -- the budget belongs to the state. */
uint64_t hs_service_start_budget_ms(const struct hs_service *svc);
void hs_service_deadline_stop(struct hs_service *svc);
void hs_service_deadline_kill_wait(struct hs_service *svc);
void hs_service_deadline_clear(struct hs_service *svc);
void hs_service_deadline_start_left(struct hs_service *svc, uint64_t left_ms);
void hs_service_deadline_stop_post(struct hs_service *svc);
uint64_t hs_service_stop_left_ms(const struct hs_service *svc);

/* WatchdogSec=, in watchdog.c: arm the window when the unit is up, move it on
 * every WATCHDOG=1, drop it when the unit goes down. `expire` is the loop
 * callback itself; it is exposed only so the arm path can name it. */
int hs_service_watchdog_arm(struct hs_service *svc);
void hs_service_watchdog_ping(struct hs_service *svc);
void hs_service_watchdog_clear(struct hs_service *svc);
void hs_service_watchdog_expire(struct hs_loop *loop, void *user);

/* The second half of a start, in supervise.c: everything from the readiness
 * channel to the fork. hs_supervisor_start() runs RunBefore= first and
 * arrives here when the list is spent. */
int hs_supervisor_spawn_main(struct hs_service *svc);

/* The pid owners, in lookup.c. NULL when the pid is not ours. */
struct hs_service *service_by_pid(struct hs_supervisor *sup, pid_t pid);
struct hs_service *service_by_stop_pid(struct hs_supervisor *sup, pid_t pid);
struct hs_service *service_by_pre_pid(struct hs_supervisor *sup, pid_t pid);
struct hs_service *service_by_stop_post_pid(struct hs_supervisor *sup,
                                            pid_t pid);
struct hs_service *service_by_start_post_pid(struct hs_supervisor *sup,
                                             pid_t pid);

/* RunAfter=, in start-post.c: the head of a start, once per generation.
 * hs_start_post_begin() returns 1 while a command runs (the start is not
 * finished), 0 when there is nothing to do, and <0 when none could be
 * created -- a failed start, which callers must pass to hs_start_post_fail()
 * rather than run into the success path. */
int hs_start_post_begin(struct hs_service *svc);
int hs_start_post_step(struct hs_service *svc);
void hs_start_post_exit(struct hs_service *svc, int status);

/* A one-shot whose process has exited: "started" if it succeeded and is meant
 * to stay, "stopped"/"failed" otherwise. Both the direct reap path and the
 * RunAfter= tail end here, so there is one answer, not two. */
int hs_oneshot_done(struct hs_service *svc, const struct hs_svc_status *st);

/* RunReload= (reload.c): the exit that decides nothing. */
void hs_reload_exit(struct hs_service *svc, int status);
struct hs_service *service_by_reload_pid(struct hs_supervisor *sup,
                                         pid_t pid);
void hs_start_post_fail(struct hs_service *svc, const struct hs_svc_status *st);

/* The non-service children a reap can see, in reap-aux.c: an RunStop=, an
 * RunBefore=, an RunStopPost= or an RunAfter= command left. Returns
 * true when the pid was one of them and has been dealt with. */
bool hs_reap_aux(struct hs_supervisor *sup, pid_t pid, int status);

/* RunStopPost=, in stop-post.c: the tail of a stop, once per generation. */
void hs_stop_post_begin(struct hs_service *svc);
int hs_stop_post_step(struct hs_service *svc);
void hs_stop_post_exit(struct hs_service *svc, int status);

/* Instances, in instance.c: one unit per accepted connection. The slot is
 * recycled only when the instance is quiescent. */
struct hs_service *hs_supervisor_instantiate(struct hs_supervisor *sup,
                                             const char *tmpl_name,
                                             int conn_fd);
size_t hs_supervisor_active_instances(const struct hs_supervisor *sup,
                                      const char *tmpl_name);

/* Templates, in loading.c: a file named foo@.service, loaded once and cloned
 * for every connection the matching socket accepts. */
struct hs_template *hs_supervisor_find_template(struct hs_supervisor *sup,
                                                const char *name);

/* Drop a template: no new instances, running ones keep their clone. */
void hs_supervisor_forget_template(struct hs_supervisor *sup, const char *name);

/* RunBefore=, in exec-pre.c: one child at a time, in order. */
int hs_exec_pre_step(struct hs_service *svc);
void hs_exec_pre_exit(struct hs_service *svc, int status);

/* A unit file with no generation of its own: the shape every instance is
 * cloned from. Kept out of the service table because a template is not a
 * thing that can be started, stopped or reported -- it is a stamp. */
#define HS_SUPERVISOR_MAX_TEMPLATES 8

struct hs_template {
    char name[HS_SERVICE_NAME_MAX];
    struct hs_service_config cfg;
};

struct hs_supervisor {
    struct hs_loop *loop;
    struct hs_service *services[HS_SUPERVISOR_MAX_SERVICES];
    /* NAME=VALUE entries set through the control socket: the outer layer of
     * the environment every child inherits (DESIGN 9.4). */
    struct hs_strvec env;
    struct hs_template templates[HS_SUPERVISOR_MAX_TEMPLATES];
    size_t ntemplates;
    size_t count;
    char notify_dir[HS_NOTIFY_DIR_MAX];
    /* Prefixes for RuntimeDirectory= and StateDirectory=. Absolute paths in
     * the unit file are built from these, so the same code works on a test
     * tree and on a real machine. */
    char runtime_dir[HS_DIRS_ROOT_MAX];
    char cache_dir[HS_DIRS_ROOT_MAX];
    char logs_dir[HS_DIRS_ROOT_MAX];
    char state_dir[HS_DIRS_ROOT_MAX];
    int signal_fd;
    /* Monotonic milliseconds at construction: the reference for OnBootSec=. */
    uint64_t boot_ms;
    /* The next park number (src/service/park.c). A label for `list-jobs` and
     * the log, never something a client holds -- request numbers are, and
     * those are spent rather than wrapped. */
    unsigned long next_park;
    /* The last HS_OUTCOME_KEEP finishes, oldest overwritten first. A window
     * onto the log, not a second history: `list-done` reads it, and nothing on
     * the way to a decision reads it at all. */
    struct hs_outcome done[HS_OUTCOME_KEEP];
    size_t done_head;  /* where the next record goes */
    size_t done_count; /* how many of the slots are filled */
    bool shutting_down;
    /* A scan is reading the directory: files are being loaded one at a time,
     * so any link pass now would judge a half-built table. "x requires y",
     * with y still on the list to read, is not a missing requirement -- it is
     * a load that has not finished, and it is exactly the shape a boot has.
     * Loading is not linking: while this is set the loader loads, and the one
     * link pass at the end sees every name at once. */
    bool loading;
    /* The cycle in the start gates has already been reported once: re-linking
     * the same broken graph on every reload must not repeat the paragraph. */
    bool cycle_reported;
    /* The same ring, spelled for an operator: "a -> b". Kept because the log
     * line is written once and is gone by the time `ctl load` answers, and
     * "dependency failed" without the ring is a failure nobody can fix. */
    char cycle_names[192];
    /* The same one-shot rule for the two ways a chain cannot be followed: the
     * link pass runs once per loaded unit, and one bad file must not print the
     * same error eleven times. One flag each, so a self-edge does not silence a
     * cycle found in the same pass. */
    bool chain_self_reported;
    bool chain_cycle_reported;
    bool quit_when_idle;
    bool quit_when_settled;
    bool deps_linked;
    bool notifying; /* re-entry guard for hs_deps_notify() */
    /* Where state changes are announced (the control socket's subscribers).
     * NULL until a control plane opens; the manager runs fine without one. */
    hs_event_publish_fn publish;
    void *publish_user;
    /* Called after every state that is reported, so a client waiting on a
     * start can be answered when the unit settles. The control plane owns it;
     * the manager works without one. */
    void (*settled)(struct hs_supervisor *sup, struct hs_service *svc,
                    void *user);
    void *settled_user;
    /* Called after every reported word, which is a weaker promise than the
     * settle above and a different one: a start held behind a stop ends at the
     * first word that is not "still on its way", not at the end of one
     * operation. Same owner, same optionality. */
    void (*state_word)(struct hs_supervisor *sup, struct hs_service *svc,
                       void *user);
    void *state_word_user;
};

/* Defined in supervise.c: tell subscribers a service changed state. */
void hs_service_announce(struct hs_service *svc, bool failed);

/* Defined in dirs.c. */
int hs_dirs_prepare(struct hs_supervisor *sup, struct hs_service *svc);
/* Replace or append one KEY=value in a unit's environment. */
int hs_env_put(struct hs_strvec *vec, const char *key, const char *value);
/* Read every EnvironmentFile= of the unit into its environment. */
int hs_env_file_apply(struct hs_service_config *cfg);
void hs_dirs_teardown(struct hs_service *svc);
void hs_dirs_maybe_teardown(struct hs_service *svc);

/* Defined in supervise.c: drop a service's restart timer, and tell subscribers
 * it changed state. Both are used by the shutdown pass in stop-all.c. */
void hs_supervisor_disarm_restart(struct hs_service *svc);
void hs_supervisor_report_state(struct hs_service *svc);
/* Defined in supervise.c: tell a waiting client that a unit settled. */
void hs_supervisor_unit_settled(struct hs_service *svc);
/* Defined in outcome.c: say how a start no client holds ended, once. Called
 * after every reported state, so the line lands where the state lands; `rc` is
 * the start call's answer when the caller has it, zero otherwise. */
void hs_service_activation_report(struct hs_service *svc, int rc);

/* Defined in supervise.c: quit the loop if the configured condition holds.
 * Used by deps.c and commands.c too, so it is not static. */
void hs_supervisor_maybe_quit(struct hs_supervisor *sup);

/* Defined in deps.c. Gates a start on its dependencies:
 * 0 = go, -EAGAIN = queued (waiting_deps set), -HS_EDEPFAILED = a hard one failed. */
int hs_deps_gate(struct hs_supervisor *sup, struct hs_service *svc);

/* Defined in loading.c: nothing running, nothing pending, nothing armed. */
bool hs_service_is_quiescent(const struct hs_service *svc);

/* Defined in loading.c: swap a quiescent service's config from a file. */
int hs_supervisor_replace_file(struct hs_supervisor *sup,
                               struct hs_service *svc, const char *path,
                               struct hs_diag_list *diags, char *err,
                               size_t cap);

/*
 * Defined in forking.c: Ready=pid. The launcher's exit is not the unit's,
 * so it is read here before the ordinary reap logic rather than inside it.
 * Returns true when the exit was the launcher's and has been answered.
 */
bool hs_forking_launcher_exit(struct hs_service *svc, int status);
/* The pid in a rather small file, or why there is none yet: 0 and *out,
 * -ENOENT / -EACCES / -EAGAIN for "not yet", -EINVAL for "not a pid",
 * -ENOTSUP for "not a regular file" (a FIFO, a device, a directory: opening
 * one can wait forever, so it is refused before any read). Exported for its
 * own tests -- the parsing rules are the part that has to be right before any
 * identity check can mean anything. */
int hs_forking_read_pid(const char *path, pid_t *out);
/* Which process holds the pid the unit claims: the same one this start
 * produced, nobody, a stranger that inherited the number, or a number this
 * generation never had an identity to bind it to. */
enum hs_forking_pid {
    HS_FORKING_PID_MAIN = 0,
    HS_FORKING_PID_GONE,
    HS_FORKING_PID_OTHER,
    /* The start could not read its own start time, so the file's pid cannot be
     * told apart from one left by an earlier generation. Not "adopt it". */
    HS_FORKING_PID_UNBOUND,
};
/* The start-side decision on its own: does `pid_ticks` name a process that
 * began no earlier than `launcher_ticks`? Zero launcher ticks means the start
 * has no identity, which is UNBOUND, not MAIN. Pure so both answers can be
 * tested without a manager. */
enum hs_forking_pid hs_forking_bind(unsigned long long launcher_ticks,
                                    unsigned long long pid_ticks);
enum hs_forking_pid hs_forking_check_main(const struct hs_service *svc);
/* A stop that arrives before a daemon was adopted: adopt the pid file's
 * process if it verifies, so the stop has something to end. */
void hs_forking_stop_before_adopt(struct hs_service *svc);
/* The stop is about to signal the pid: true when it is already over because
 * the number no longer names this generation's daemon. */
bool hs_forking_stop_if_gone(struct hs_service *svc);
/* A new generation starts here; the previous generation's identity is not
 * the next one's. */
void hs_forking_forget(struct hs_service *svc);

/* Defined in after-stop.c: the exit path, after the child is reaped. */
void hs_service_after_stop(struct hs_service *svc);

/* The signalfd reader: reaps every child and reads each exit into an event. */
void hs_service_on_reap(struct hs_loop *loop, int fd, uint32_t events,
                        void *user);

/* .mount units: start or stop the mount and move the unit's state with it.
 * -EINPROGRESS means a helper child is asking the kernel and the answer is
 * still coming; 0 means it is already here, <0 that it failed (DESIGN 10.0.3). */
int hs_service_mount_start(struct hs_service *svc);
int hs_service_mount_stop(struct hs_service *svc);

/* Defined in timer.c. */
void hs_timer_arm(struct hs_service *svc);
bool hs_timer_unit_stop(struct hs_service *svc);
void hs_timer_notify(struct hs_service *svc);
void hs_timer_service_name(const char *timer, char *buf, size_t cap);
void hs_timer_unit_name(const char *service, char *buf, size_t cap);

/* Defined in output.c: the StandardOutput=pipe capture. */
int hs_capture_attach(struct hs_service *svc, int fd);
void hs_capture_close(struct hs_service *svc);
size_t hs_capture_tail(struct hs_service *svc, char *buf, size_t cap);

/* Defined in notify.c: the Ready=notify readiness channel. open() binds the
 * path before the fork, watch() hooks the fd into the loop after it, and
 * close() is safe to call at any point (it is also the cleanup after a failed
 * start). */
int hs_notify_open(struct hs_service *svc);
bool hs_notify_peer_ok(bool have_cred, pid_t peer, pid_t want);

/* One line out of a datagram. False when *off has reached len.
 *
 * The advance and the line length are two different numbers, and that is the
 * whole point of this function: a trailing \r is stripped from the line but
 * is still consumed. Computing the advance from the stripped length walks the
 * offset back by one on a datagram that ends in \r without a newline, and
 * the caller's loop then never terminates -- inside PID 1's event loop. */
bool hs_notify_next_line(const char *buf, size_t len, size_t *off,
                         const char **line, size_t *line_len);
int hs_notify_watch(struct hs_service *svc);
void hs_notify_close(struct hs_service *svc);

/* Defined in socket.c: .socket units. bind() owns every descriptor in the
 * unit file, disarm()/rearm() turn the loop watch off while a connection is
 * pending and back on once the service it started is gone. */
void hs_socket_service_name(const char *sock_name, char *buf, size_t cap);

/* Everything a [Socket] unit can ask for beyond the address itself. NULL
 * means the defaults: mode 0600, no chown, no socket options. */
struct hs_socket_opts {
    unsigned mode;
    const char *user;  /* NULL: leave the owner as the manager's */
    const char *group;
    bool reuse_port;
    bool free_bind;
    bool pass_credentials;
};

/* socket-file.c: the file an AF_UNIX address names, by identity. */
int hs_socket_file_clear(const char *path);
/* The same, for a file that may also belong to `owner` -- the identity the
 * name is about to be handed to. */
int hs_socket_file_clear_owned(const char *path, uid_t owner);
int hs_socket_file_identify(const char *path, dev_t *dev, ino_t *ino);
void hs_socket_file_remove(const char *path, dev_t dev, ino_t ino);
void hs_socket_file_warn_foreign(const char *path);

int hs_socket_bind(const char *spec, bool stream,
                   const struct hs_socket_opts *opts, int *out, dev_t *dev,
                   ino_t *ino);
int hs_socket_open(struct hs_service *svc);
void hs_socket_close(struct hs_service *svc);
void hs_socket_disarm(struct hs_service *svc);
/* socket-activate.c: whether to arm, when, and when to stop asking. */
void hs_socket_rearm(struct hs_service *svc);
void hs_listen_arm(struct hs_service *sock, struct hs_listen *l);
bool hs_socket_serves(const struct hs_service *sock, const char *name);
bool hs_socket_unit_stop(struct hs_service *svc);
size_t hs_socket_inherit(struct hs_supervisor *sup, const char *service_name,
                         int *fds, size_t max);

/* The name-to-unit lookup, one implementation for both graphs: dependencies
 * (deps.c) and chains (chain.c). "sshd" and "sshd.service" are the same unit. */
bool hs_unit_name_eq(const char *a, const char *b);
struct hs_service *hs_service_find_by_name(const struct hs_supervisor *sup,
                                           const char *name);
/* Chain-to=: resolve each unit's one edge and refuse cycles (chain.c). Called
 * from the link pass, after every unit exists. */
void hs_supervisor_resolve_chains(struct hs_supervisor *sup);

/*
 * Defined in units.c: the loading model. A name that some unit file mentions is
 * worth one read of the disk -- dinit's answer, not systemd's cached tree.
 * pull_in() returns the unit, reading it if this is the first time anyone named
 * it; pull_in_refs() walks the closure over every kind of reference the format
 * has and returns how many units it added.
 */
struct hs_service *hs_supervisor_pull_in(struct hs_supervisor *sup,
                                         const struct hs_unit_dirs *dirs,
                                         const char *name);
size_t hs_supervisor_pull_in_refs(struct hs_supervisor *sup,
                                  const struct hs_unit_dirs *dirs);

/* Re-examine every service that is waiting on dependencies. Called after any
 * state change that a dependency could be waiting for. */

/* Conflicts=: hold a start while the other side is up or still stopping,
 * and wake the held ones when this unit's own stop is final. */
bool hs_conflicts_hold(struct hs_supervisor *sup, struct hs_service *svc);
void hs_conflicts_wake(struct hs_supervisor *sup, struct hs_service *svc);

#endif /* HELMSMAN_SUPERVISOR_INTERNAL_H */
