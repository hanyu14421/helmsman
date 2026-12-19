/*
 * The supervisor: owns the children, feeds the state machine, enforces the
 * restart policy.
 *
 * Invariants:
 *   - A service's pid field is the only place the child is remembered; it is
 *     set only after the exec succeeded and cleared when the child is reaped.
 *     No service ever runs with a pid that is not its own child.
 *   - Every waitpid result is matched to a service. An unmatched child means
 *     something else forked (a service's own children, later, will be adopted
 *     and must not be confused with ours) and is logged, not guessed at.
 *   - Restart timers and deadline timers belong to the service; stopping it
 *     cancels both. A stale timer firing on a stopped service is a bug we test
 *     for, not a race we tolerate.
 */
#ifndef HELMSMAN_SUPERVISE_H
#define HELMSMAN_SUPERVISE_H

#include "helmsman/compat.h"
#include "helmsman/ring.h"
#include "helmsman/env.h"
#include "helmsman/event.h"
#include "helmsman/loop.h"
#include "helmsman/mount.h"
#include "helmsman/service.h"
#include "helmsman/scope.h"
#include "helmsman/unit.h"

#include <sys/types.h>

#define HS_SUPERVISOR_MAX_SERVICES 32
/* Slots an accepted connection may not take. The table is one array shared by
 * units read from disk, units pull-in fetched and instances born from a
 * connection -- and a socket busy enough to fill every slot used to leave the
 * manager unable to load a single new unit, including the ones a start was
 * about to need. Eight slots are kept for the two callers that have no way to
 * wait: the loader and pull-in. */
#define HS_SUPERVISOR_UNIT_RESERVE 8
#define HS_SUPERVISOR_MAX_INSTANCES \
    (HS_SUPERVISOR_MAX_SERVICES - HS_SUPERVISOR_UNIT_RESERVE)
#define HS_SERVICE_NAME_MAX 64
/* /run/helmsman/notify/ plus a 64-byte name, inside sun_path's 108. */
#define HS_NOTIFY_PATH_MAX 96
#define HS_NOTIFY_DIR_MAX 128
/* Longest --runtime-dir / --state-dir prefix we store. A path, not a tree. */
#define HS_DIRS_ROOT_MAX 256
#define HS_NOTIFY_DIR "/run/helmsman/notify"
#define HS_DEPS_MAX 16
/* HS_ENV_NAME_MAX / HS_ENV_VALUE_MAX / HS_ENV_MAX live in env.h */

struct hs_supervisor;
struct hs_event;

/* One stop buys one start.
 *
 * A start that arrives while the unit is still going down cannot be attempted
 * yet and cannot be dropped -- the caller is waiting. It is kept here, on the
 * unit, because that is what it is: one intent, not one per client. Two
 * clients asking for the same start share this one, and a stop that arrives
 * later takes it away from both, which is why cancelling it answers every
 * waiter.
 *
 * The number exists for the same reason the request number does: a row in
 * `list-jobs` and a line in the log have to point at the same thing. It is
 * handed out once, when the intent is recorded; it is a label, not something a
 * client holds (clients hold request numbers, and those are never reused).
 */
struct hs_park {
    bool used;
    unsigned long id;
    uint64_t since_ms;
};

/* Record a start that cannot be attempted yet; returns its number. A park that
 * is already standing keeps its number -- the second caller joins it. */
unsigned long hs_service_park(struct hs_service *svc);
/* Take the park away. True when there was one, so the caller does not have to
 * ask twice before running the start it just withdrew. */
bool hs_service_unpark(struct hs_service *svc);

/*
 * What the manager has finished lately, kept where a reader can ask.
 *
 * `list-jobs` shows what is still owed; the log shows what ended, once, with a
 * timestamp nobody can query. Both facts are the same fact at different times,
 * so the line that says a job ended is written by one function -- which also
 * files it here -- and the same fields are printed in both places. A record is
 * whatever the job's answer or the activation's line already carried: no new
 * vocabulary, only a place to read it back from.
 *
 * The ring is small and fixed on purpose: it is a window onto the log, not a
 * second history, and nothing here is on a path any operation depends on.
 */
#define HS_OUTCOME_KEEP 16
#define HS_OUTCOME_WORD_MAX 12
#define HS_OUTCOME_WHY_MAX 128
/* The longest word either producer has: "trigger" and "restart". A word that
 * outgrew the field would be cut in silence at every use, so the width is
 * checked where it is declared. */
#define HS_OUTCOME_WORD_LONGEST 7

enum hs_outcome_kind {
    HS_OUTCOME_JOB = 0,  /* a request a client made */
    HS_OUTCOME_ACTIVATION /* a start the manager began */
};

struct hs_outcome {
    enum hs_outcome_kind kind;
    unsigned long job;  /* the job's number; 0 for an activation */
    char verb[HS_OUTCOME_WORD_MAX];  /* start, stop, restart; "" otherwise */
    char unit[HS_SERVICE_NAME_MAX];
    char cause[HS_OUTCOME_WORD_MAX]; /* a boot, gate, ... word; "" for a job */
    bool ok;
    char why[HS_OUTCOME_WHY_MAX]; /* the answer's word: "ok", or why not */
    unsigned long age_ms;         /* how long the thing lived */
};

/* Say how something ended: the log line and the ring entry, from one record,
 * so the readable view cannot drift from the log. */
void hs_supervisor_say_outcome(struct hs_supervisor *sup,
                               const struct hs_outcome *o);

/* The last `want` finishes, oldest first. Returns how many were written; the
 * caller passes `want` no larger than HS_OUTCOME_KEEP. */
size_t hs_supervisor_recent_outcomes(const struct hs_supervisor *sup,
                                     struct hs_outcome *out, size_t want);

/* One address a socket unit listens on, and the loop watch that turns a
 * connection into a service start. */
#define HS_LISTEN_MAX 8
#define HS_LISTEN_SPEC_MAX 64

struct hs_listen {
    int fd;
    struct hs_loop_source *src;
    /* The file bind() created, by identity, not by name: the name may be
     * replaced while the listener lives, and removing the replacement would
     * be deleting something this unit never made. Zero for the abstract
     * namespace, which has no file at all. */
    dev_t dev;
    ino_t ino;
    char spec[HS_LISTEN_SPEC_MAX];
};

struct hs_helper;

/*
 * Why a unit is coming up when no client asked for it.
 *
 * A `start` typed by a person has a job to answer to; a unit the machine
 * brought up has nobody. The reason is knowledge only the caller has -- the
 * boot loop knows it is booting, the gate knows it is satisfying a requirement
 * -- so it is recorded where the decision is made and spent where the start
 * settles: one `activation` line per start the machine began. A client's start
 * records nothing, because its outcome is already the job's answer; two lines
 * for one start would be two truths.
 */
enum hs_activation {
    HS_ACT_NONE = 0,
    HS_ACT_BOOT,    /* AtBoot=, from the boot loop */
    HS_ACT_GATE,    /* a Gate= requirement of a unit that is starting */
    HS_ACT_ASK,     /* Ask=, fire and forget */
    HS_ACT_TRIGGER, /* OnFailure= / OnSuccess= / Chain-to= */
    HS_ACT_SOCKET,  /* a connection on a .socket */
    HS_ACT_TIMER,   /* a .timer that came due */
    HS_ACT_RESTART  /* the restart policy bringing a unit back */
};

struct hs_service {
    char name[HS_SERVICE_NAME_MAX];
    struct hs_service_config cfg;
    struct hs_svc_runtime rt;
    pid_t pid;      /* -1 when nothing is running */
    /* The unit's own cgroup, when the machine delegated one. This is what makes
     * KillMode=control-group mean the subtree: a service that calls setsid()
     * leaves the process group and stays in here. cg_on false means there is
     * no scope and every stop is the process group, exactly as before. */
    struct hs_scope cg;
    bool cg_on;
    /* The scope exists but does not hold this generation (the child's join
     * failed). Asked when a stop first needs the answer, not at fork time: at
     * fork time a service that exits at once looks the same as one that never
     * joined. */
    bool cg_miss;
    /* Accept=yes: the connection this instance answers on. Given to the child
     * as stdin and stdout, then closed here -- the instance is its process,
     * not the descriptor. -1 for everything else. */
    int conn_fd;
    /* Made from a foo@.service template by a socket, not loaded from a file:
     * only these are recycled when the table is full, and only these have a
     * template to go back to when they stop. */
    bool is_instance;
    pid_t stop_pid; /* -1, or the RunStop= child we are waiting for */
    /* Socket activation health, on a .socket unit: the target failed in exec,
     * which leaves the listener readable, so re-arming at once is a loop. See
     * hs_socket_rearm(). */
    unsigned act_failures;
    uint32_t act_backoff_ms;
    struct hs_loop_timer *act_timer;
    /* RunBefore= runs one child at a time before the main process: pre_pid
     * is the one alive now (or -1), pre_done how many of the list are spent. */
    pid_t pre_pid;
    size_t pre_done;
    /* RunStopPost=: the tail of a stop, one child at a time. post_ran says
     * this generation's stop has already been given its commands, so the
     * several paths that reach "stopped" do not run them again. */
    pid_t stop_post_pid;
    size_t stop_post_done;
    bool stop_post_ran;
    bool stop_post_abandoned; /* a forced shutdown stopped the cleanup */
    /* RunAfter=: the head of a start, one child at a time. For oneshot
     * the unit waits here before it is reported started, so the exit it is
     * holding is kept until the list is spent. For simple and notify the
     * service is already up; a failure asks it to stop. */
    /* RunReload= while it runs: the service stays up, the command is a child
     * of ours that decides nothing about the state. */
    pid_t reload_pid;
    bool reload_abandoned; /* a forced shutdown ended it; its exit says nothing */
    /* RuntimeDirectory= is owed a removal, once RunStopPost= is spent: the
     * cleanup script gets to see its own directory. */
    bool dirs_remove_pending;
    pid_t start_post_pid;
    size_t start_post_done;
    bool start_post_ran;
    bool start_post_abandoned; /* a stop arrived while it was running */
    bool start_post_broke;     /* it failed on an already-running service */
    bool start_post_timeout;   /* the start budget killed it; finish after */
    /* When this stop began. The stop budget is a total from here, not a delay
     * each step may renew: a shutdown script that spends it leaves the main
     * process nothing, exactly as systemd's deactivating window does. */
    uint64_t stop_started_ms;
    /* What is left of that window when the cleanup starts: the cleanup must
     * spend the same budget, not a fresh copy of it. */
    uint64_t stop_post_budget_ms;
    struct hs_svc_status start_post_status;
    /* A stop arrived while RunBefore= was still running: the child was
     * killed and its exit must not move the start on. */
    bool pre_abandoned;
    /* .mount / .swap: why the last start or stop ended as it did. Zero means
     * "nothing to add" -- a clean mount, a clean unmount, or a unit that never
     * mounted anything. */
    enum hs_mount_reason mount_reason;
    /* The mount(2) or umount2(2) running out of process, while the unit is in
     * the middle of a start or a stop (DESIGN 10.0.3, helmsman/helper.h). NULL
     * when nothing is in flight; the answer arrives through the reap path. */
    struct hs_helper *mount_helper;
    /* The shutdown override for the unmount that is in flight: computed once,
     * before the fork, because the child reads a frozen copy of this struct
     * and must not go looking at the supervisor's flags. */
    bool mount_detach;
    /* A stop that arrived while a mount(2) was still in flight. The request
     * cannot become a second syscall yet and must not be dropped: the child
     * may already have made the mount, and a unit in `stopping` holding a
     * mount nobody will take down is the one state that never converges. The
     * answer handler runs the stop as soon as the child is reaped. */
    bool mount_stop_pending;
    struct hs_loop_timer *deadline;
    struct hs_loop_timer *restart_timer;
    /* Ready=pid: the wait for PIDFile= to appear, and the two readings that
     * make the pid in it mean this start's daemon and not a stranger --
     * `start_ticks` when this generation began, `main_start_ticks` what the
     * adopted process said about itself. Zero means "not known", and an
     * unknown adopts nothing: a pid that cannot be bound to this generation is
     * refused at start and not signalled at stop. */
    struct hs_loop_timer *pidfile_timer;
    unsigned long long start_ticks;
    unsigned long long main_start_ticks;
    struct hs_supervisor *sup;
    /* StandardOutput=pipe: the read end of the service's output pipe, and the
     * bytes kept from it (DESIGN 14.1, `catlog`). */
    int out_fd;
    struct hs_loop_source *out_src;
    struct hs_ring out;
    /* Ready=notify: the datagram socket the child reports readiness on. The
     * path is what goes into $NOTIFY_SOCKET, so it outlives the fd only long
     * enough for the environment to be built. */
    int notify_fd;
    struct hs_loop_source *notify_src;
    char notify_path[HS_NOTIFY_PATH_MAX];
    /* The inode this generation bound. The name can be replaced while the unit
     * runs, and closing must take away only what it created. */
    dev_t notify_dev;
    ino_t notify_ino;
    /* WatchdogSec=: the one timer that asks whether the service still
     * answers, and the monotonic millisecond of its last WATCHDOG=1. */
    struct hs_loop_timer *watchdog;
    uint64_t watchdog_last_ms;
    /* A start requested while stopping: the park above, which is the same
     * fact with a name and a number. */
    struct hs_park park;
    /* The intent table (DESIGN 9.1.3): what the manager means to do, as
     * opposed to what the unit is -- one target, last voice wins. */
    enum hs_intent intent;
    /* Bumped when the intent really changes: one intent, one generation. */
    unsigned long intent_gen;
    /* The generation whose start was accepted: a job is queued exactly while
     * `begun_gen < job->gen` -- one flip point, not a guess from the park. */
    unsigned long begun_gen;
    /* Held back because a unit this one conflicts with is still up, or still
     * on its way down. Conflicts= promises the two are never both up, and a
     * unit in `stopping` is still a process: this flag is what turns the
     * promise from a state into a window. Cleared by the conflict's own stop,
     * which retries the start through the same gate. */
    bool waiting_conflicts;
    /* Someone asked for this stop -- the control plane, a dependent, or the
     * shutdown path. It survives until the next start, so the restart policy
     * can tell "it died" from "it was ended": a service that exits nonzero
     * while being stopped is still a stop, and Restart= must not undo a
     * request a human made. The reason recorded is still the real one, so
     * `status` keeps showing the failure. */
    bool stop_requested;
    /* A start deadline passed and the child was killed: the exit that follows
     * is the one we caused, so the state machine does not need to see it. */
    bool start_timeout_reap;
    /* [Socket]: bound while the socket unit is active, empty otherwise. The
     * descriptors belong to the socket unit, not to the service they start. */
    struct hs_listen listen[HS_LISTEN_MAX];
    size_t nlisten;
    /* When this generation was spawned: the only thing that can tell a burst
     * of crashes from a machine that has been up for a week. */
    uint64_t started_ms;
    /* When the last generation was reaped: OnUnitInactiveSec= counts from
     * here, and zero means "not since boot". */
    uint64_t stopped_ms;
    /* Why this generation is coming up when no client asked, and when the
     * decision was made -- the two halves of the `activation` line's cause and
     * age. HS_ACT_NONE for a start a client asked for, and again once the start
     * has settled and been said out loud. */
    enum hs_activation act;
    uint64_t act_ms;
    /* [Timer]: the single loop timer, the monotonic deadline it was armed
     * for, and the two one-shot triggers already spent. */
    struct hs_loop_timer *timer;
    uint64_t timer_due_ms;
    uint64_t active_since_ms;
    bool timer_boot_done;
    bool timer_active_done;
    /* An OnCalendar= trigger is a wall-clock promise, so it keeps its own
     * wall-clock state: `cal_last` is the last instant already handled (the
     * mark the next search starts from, which is what makes a clock stepped
     * back stop re-firing), `cal_point` the instant the armed deadline
     * stands for, `cal_jitter` the RandomizedDelaySec= draw fixed for that
     * point, and `cal_fire` when to actually fire (point + AccuracySec +
     * jitter). Zero means "no calendar trigger armed". */
    uint64_t cal_last_usec;
    uint64_t cal_point_usec;
    uint64_t cal_fire_usec;
    uint64_t cal_jitter_us;
    /* The other triggers cache their grained deadline too: a supervision
     * tick that recomputed the jitter would move it on every tick. */
    uint64_t other_point_ms;
    uint64_t other_due_ms;
    uint64_t other_jitter_ms;
    bool waiting_deps;  /* start is queued behind a dependency */
    /* This unit's gate is being evaluated right now, one frame up the stack.
     * Ask= starts its target the way anybody does, so a Ask= ring would
     * otherwise re-enter the gate without end -- the load-time cycle check
     * covers the hard edges and milestones, not the soft ones. */
    bool gating;
    bool dep_missing;   /* a Gate= named a unit that does not exist */
    /* A declared constraint could not be recorded in full -- a conflict with no
     * room on one side, a trigger past the ceiling, a dependent the target
     * cannot remember. A half-built promise is not a weaker promise: the unit
     * must not start, because after it started nothing here would be true. */
    bool deps_incomplete;
    bool from_dirs;     /* loaded by a directory scan, not by `load <file>` */
    /* Masked while loaded: the file is a symlink to /dev/null (or empty) as of
     * the last reload. A mask is an operator saying "not this one", and it has
     * to survive the fact that the unit is already in the table -- `reload`
     * cannot always take it out (a hard dependent pins it), and reading a name
     * that is in the table never looks at the disk again. */
    bool masked;

    /* Resolved once by hs_supervisor_link_deps(); names never outlive a
     * config, so these are only valid after that call. */
    struct hs_service *req[HS_DEPS_MAX];  /* Gate=, hard */
    size_t nreq;
    struct hs_service *mil[HS_DEPS_MAX];  /* Reach=, must start once */
    size_t nmil;
    struct hs_service *want[HS_DEPS_MAX]; /* Ask=, best effort */
    size_t nwant;
    /* Ordering edges (Order=after , and Order=before  of the other unit, turned around):
     * "do not start me before this one". They never start anything and never
     * stop anything -- they only say "not yet" while that unit is on its way. */
    struct hs_service *ord[HS_DEPS_MAX];
    size_t nord;
    /* A start for this unit is in flight from the same requester (the boot
     * pass, a client): the reason an ordering edge has something to wait for
     * when the other unit has not been touched yet. */
    bool order_pending;
    struct hs_service *rdep[HS_DEPS_MAX]; /* hard dependents, for stop order */
    size_t nrdep;
    /* Conflicts=, resolved both ways: starting either side stops the other.
     * A trigger, not a gate -- it has no say in whether this unit may start. */
    struct hs_service *con[HS_DEPS_MAX];
    size_t ncon;
    /* OnFailure= / OnSuccess=: what to hand the failure to. Also not gates. */
    struct hs_service *ofail[HS_DEPS_MAX];
    size_t nofail;
    struct hs_service *osucc[HS_DEPS_MAX];
    size_t nosucc;
    /* Chain-to=, resolved: one edge, followed when this unit ends. */
    struct hs_service *chain;
    /* This generation was started by a trigger (OnFailure= / OnSuccess=). A
     * trigger started unit that fails does not fire its own: A fails, B comes
     * up, B fails, A comes up -- a ring with no exit, and this manager has no
     * start rate limiter to break it. */
    bool triggered;
};

/*
 * Why a start that was asked for has not produced anything yet.
 *
 * There is no job object to ask (gate.c: the state machine is the queue), so
 * the request leaves three marks -- start_pending, waiting_conflicts,
 * waiting_deps -- and until now the only reader that had to name the reason
 * guessed between two of them by testing one flag and calling everything else
 * "a dependency". This is that guess spelled out once: one request has one
 * reason, and the reason is derived from the flags rather than stored beside
 * them, so the two cannot drift apart.
 *
 * Precedence is the order in which a start passes the checks, which is also
 * the order of the fixes: a stop has to finish, then the conflicting unit has
 * to be down, then the dependency has to come up.
 */
enum hs_wait {
    HS_WAIT_NONE = 0,
    HS_WAIT_STOP,     /* the previous generation (or its RunStop=) is still going */
    HS_WAIT_CONFLICT, /* a Conflicts= partner is still up, or still leaving */
    HS_WAIT_DEPS      /* a Gate= / Ask= / Order= is not satisfied yet */
};

enum hs_wait hs_service_wait(const struct hs_service *svc);
/* The one word `status` and a refused start both print for that reason. */
const char *hs_service_wait_word(enum hs_wait wait);

const char *hs_activation_word(enum hs_activation act);

/* Record why this start is happening, if nothing is recorded yet. The first
 * reason wins: a unit pulled up by two dependents started once. */
void hs_service_activate_mark(struct hs_service *svc, enum hs_activation act);

/* Record, then start with dependencies -- the one call every manager-initiated
 * start goes through, so the mark and the attempt cannot come apart. */
int hs_supervisor_activate(struct hs_supervisor *sup,
                           struct hs_service *svc, enum hs_activation act);

/*
 * What came of a start, in one word: `ok`, or the unit's own failure reason --
 * the same word `status` prints and a refused `start` answers with. One fact,
 * one word, whichever door the reader came in by (a job's result line, an
 * activation line, a `cancel` reply).
 */
bool hs_service_outcome(const struct hs_service *svc, char *why, size_t cap);

/* The intent table (DESIGN 9.1.3): record a target, want one, take a step,
 * spend a target that has been reached. */
void hs_coord_record(struct hs_service *svc, enum hs_intent target);
void hs_coord_want(struct hs_supervisor *sup, struct hs_service *svc,
                   enum hs_intent target);
int hs_coord_step(struct hs_supervisor *sup, struct hs_service *svc);
void hs_coord_spend(struct hs_service *svc);

/* The service a socket unit starts: `Service=` if it was written, otherwise
 * the service of the same name. Public because `list-sockets` prints it. */
void hs_socket_target_name(const struct hs_service *svc, char *buf, size_t cap);

int hs_supervisor_new(struct hs_loop *loop, struct hs_supervisor **out);

/* How the machine is doing, counted rather than remembered: a unit that is
 * stopped with a failure reason is a failed unit, and nothing has to keep a
 * tally in sync with the state machine for `status` to be right. */
struct hs_supervisor_counts {
    size_t total;
    size_t started;
    size_t failed;
};

void hs_supervisor_counts(struct hs_supervisor *sup,
                          struct hs_supervisor_counts *out);

/*
 * Where to announce state changes. Passing NULL (or closing the control
 * plane) turns publishing off again; every call site tolerates a missing
 * sink, because a manager without a control socket is a normal manager.
 */
void hs_supervisor_set_event_sink(struct hs_supervisor *sup,
                                  hs_event_publish_fn fn, void *user);

/* Where to say "this unit settled": a .mount start or stop answers when its
 * helper child is done, not when the request is accepted (DESIGN 10.0.3). The
 * control plane is the only user; a manager without one is a normal manager. */
typedef void (*hs_settled_fn)(struct hs_supervisor *sup,
                              struct hs_service *svc, void *user);
void hs_supervisor_set_settled_sink(struct hs_supervisor *sup,
                                    hs_settled_fn fn, void *user);

/*
 * Called for every word a unit reports -- started, stopped, failed, mounted --
 * right after it has been logged and published. Deliberately not the settle
 * sink above: "the operation you asked for is over" and "the unit just said
 * something" are two different moments, and a .mount answers its stop at the
 * second one while a start that was queued behind a stop answers at the first
 * one that is not "still on its way".
 *
 * The control plane uses it for exactly that: a `start` that found the unit
 * stopping is held, and answered from here when the queued start lands or
 * dies. Nothing else needs the words, so a manager without a control plane
 * never registers one.
 */
typedef void (*hs_state_word_fn)(struct hs_supervisor *sup,
                                 struct hs_service *svc, void *user);
void hs_supervisor_set_state_sink(struct hs_supervisor *sup,
                                  hs_state_word_fn fn, void *user);
void hs_supervisor_free(struct hs_supervisor *sup);

struct hs_service *hs_service_create(struct hs_supervisor *sup, const char *name);
void hs_service_destroy(struct hs_service *svc);

/* Start or stop; returns 0, -EBUSY when the request was queued, or -errno. */
int hs_supervisor_start(struct hs_supervisor *sup, struct hs_service *svc);
int hs_supervisor_stop(struct hs_supervisor *sup, struct hs_service *svc);

/*
 * Ask a running service to reload itself (RunReload=): -EOPNOTSUPP when the
 * unit has no such command, -EBUSY when it is not started, -EALREADY while a
 * previous reload is still running. Its exit changes nothing about the unit.
 */
int hs_supervisor_reload_unit(struct hs_supervisor *sup,
                              struct hs_service *svc);

/*
 * The last `cap` bytes the service wrote to a StandardOutput=pipe output, in
 * order. Returns the number copied, and sets *dropped to the bytes the ring
 * had already discarded (0 when nothing was lost). Reading does not consume.
 */
size_t hs_supervisor_catlog(struct hs_supervisor *sup, const char *name,
                            char *buf, size_t cap, uint64_t *dropped);

/*
 * Resolve dependency names into service pointers. Call once, after every unit
 * is created. A missing hard requirement is not a load error here (the unit
 * file may be fine and the file simply absent), but the dependent services are
 * marked dependency-failed so they never start silently.
 * Returns 0, -ENOENT when something named was missing, -ENOSPC when a unit
 * declares more dependencies than HS_DEPS_MAX.
 */
int hs_supervisor_link_deps(struct hs_supervisor *sup);

/* The dependency ring found by the last link pass, as "a -> b", or "" when the
 * graph is clean. Read by the control plane so `load` and `start` can name the
 * ring instead of just saying a dependency failed. */
const char *hs_supervisor_cycle(const struct hs_supervisor *sup);

/* Start `svc` and everything it hard-requires, in order. Same return contract
 * as hs_supervisor_start(), plus -EAGAIN when it is queued behind a dependency
 * that is still coming up. */
int hs_supervisor_start_with_deps(struct hs_supervisor *sup,
                                  struct hs_service *svc);

/* Re-run the gate of every parked unit once. Called after anything that could
 * have satisfied a wait -- a unit started, stopped or failed, an ordering
 * request withdrawn -- and cheap enough that there is no reason not to. */
void hs_deps_notify(struct hs_supervisor *sup);

/* Stop every service that hard-depends on `svc`, dependents first. */
void hs_supervisor_stop_dependents(struct hs_supervisor *sup,
                                   struct hs_service *svc);

/*
 * The same edges, for the case where the service did not stop because anyone
 * asked: a service on the other end of a Bound=/Follow= edge goes down just
 * the same, and the log says why. Gate= is not a stop edge, so its failure
 * leaves the dependent running -- use Bound= to get the other behaviour.
 */
void hs_supervisor_fail_dependents(struct hs_supervisor *sup,
                                   struct hs_service *svc);

/* Look up a service by unit name; ".service" may be omitted on either side. */
struct hs_service *hs_supervisor_find(struct hs_supervisor *sup,
                                      const char *name);

/*
 * Add a unit loaded at run time. `text` is the unit file's contents; nothing
 * is started. Diagnostics go to `diags`; `err` gets a one-line reason for a
 * refusal (already loaded, parse error, out of slots).
 * Dependency edges are re-resolved for every service afterwards.
 */
int hs_supervisor_load_text(struct hs_supervisor *sup, const char *name,
                            const char *text, size_t len,
                            struct hs_diag_list *diags, char *err, size_t cap);
int hs_supervisor_load_file(struct hs_supervisor *sup, const char *path,
                            struct hs_diag_list *diags, char *err, size_t cap);

/*
 * Load every unit in the two install directories, honouring mask and enable
 * links. One bad unit is logged and skipped, never fatal: the machine still
 * boots. `err` gets a one-line summary ("3 loaded, 1 masked, 0 rejected").
 */
struct hs_unit_dirs;
int hs_supervisor_load_dirs(struct hs_supervisor *sup,
                            const struct hs_unit_dirs *dirs,
                            char *err, size_t cap);

/*
 * Re-read the unit directories against what is already loaded: new files are
 * added, files that vanished are unloaded (when nothing is running on them),
 * and a stopped unit whose file changed gets the new configuration. A unit
 * that is active keeps the configuration its process was started from --
 * changing it in place would make `status` describe a child that never
 * existed -- and is counted as "active" in the summary, with a warning that a
 * restart is what applies the change.
 *
 * `err` receives the one-line summary:
 *     "2 new, 3 updated, 1 removed, 4 active, 0 failed"
 */
int hs_supervisor_reload_dirs(struct hs_supervisor *sup,
                              const struct hs_unit_dirs *dirs,
                              char *err, size_t cap);

/*
 * Remove a unit. Refused with -EBUSY when it is not quiescent or when another
 * unit still names it; -ENOENT when there is no such unit. On success the
 * service is freed and must not be touched again.
 */
int hs_supervisor_unload(struct hs_supervisor *sup, const char *name,
                         char *err, size_t cap);

/* Drop one service from the supervisor's list and free it. Internal to
 * unloading; exposed because the array is private otherwise. */
void hs_supervisor_forget(struct hs_supervisor *sup, struct hs_service *svc);

/* Read-only iteration over the services, in creation order. */
size_t hs_supervisor_service_count(const struct hs_supervisor *sup);
struct hs_service *hs_supervisor_service_at(const struct hs_supervisor *sup,
                                            size_t index);

/*
 * The manager's own environment: the outermost layer a service inherits, on
 * top of what the manager itself was started with and below the unit's
 * Environment=. Setting one affects services started from now on; it never
 * touches a running child.
 *
 * hs_supervisor_setenv() takes "NAME=VALUE"; an existing NAME is replaced.
 * hs_supervisor_unsetenv() returns -ENOENT when the name was not set.
 * Invalid names and oversized values are refused with -EINVAL / -ENOSPC.
 */
int hs_supervisor_setenv(struct hs_supervisor *sup, const char *assign);
int hs_supervisor_unsetenv(struct hs_supervisor *sup, const char *name);
size_t hs_supervisor_env_count(const struct hs_supervisor *sup);
const char *hs_supervisor_env_at(const struct hs_supervisor *sup, size_t index);

/*
 * Send `sig` to a running service. -ESRCH when nothing is running: a control
 * client gets an honest answer instead of a signal to a recycled pid.
 */
int hs_supervisor_signal(struct hs_supervisor *sup, struct hs_service *svc,
                         int sig);

/* Stop everything and never restart. */
void hs_supervisor_shutdown(struct hs_supervisor *sup);

/*
 * The same, but without asking: no RunStop=, no SIGTERM, no stop timeout --
 * SIGKILL to every running service on the spot. This is what the immediate
 * signal verbs mean (SIGRTMIN+13/14/15 in systemd's numbering), for the case
 * where a service is why the machine is not going down. The children still
 * have to be reaped, so the loop keeps running until they are.
 */
void hs_supervisor_shutdown_force(struct hs_supervisor *sup);

/*
 * Where the readiness sockets live. Default is /run/helmsman/notify; a test
 * (or a manager started with its own run directory) has no business writing
 * there. Returns -EINVAL for an empty or over-long path.
 */
int hs_supervisor_set_notify_dir(struct hs_supervisor *sup, const char *dir);
/* Where the four directory keys are created. Defaults are /run, /var/lib,
 * /var/cache and /var/log; a test or a container points them somewhere
 * harmless. NULL leaves a root at its default. */
int hs_supervisor_set_directory_roots(struct hs_supervisor *sup,
                                      const char *runtime, const char *state,
                                      const char *cache, const char *logs);

/* True when nothing is running and no restart is pending. */
bool hs_supervisor_idle(const struct hs_supervisor *sup);

/* Quit the loop as soon as the supervisor is idle. Used by --unit dev mode. */
void hs_supervisor_set_quit_when_idle(struct hs_supervisor *sup, bool on);

/*
 * Quit once everything has settled: every service either started or stopped,
 * nothing starting, stopping, waiting on a dependency or waiting to restart.
 * This is the "boot finished" point a test or a one-shot developer run wants,
 * as opposed to "nothing running at all".
 */
void hs_supervisor_set_quit_when_settled(struct hs_supervisor *sup, bool on);
bool hs_supervisor_settled(const struct hs_supervisor *sup);

#endif /* HELMSMAN_SUPERVISE_H */
