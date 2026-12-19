#include "helmsman/compat.h"
#include "helmsman/clock.h"
#include "helmsman/install.h"
#include "helmsman/kill-mode.h"
#include "helmsman/log.h"
#include "helmsman/loop.h"
#include "helmsman/proc.h"
#include "helmsman/service.h"
#include "helmsman/str.h"
#include "helmsman/supervise.h"
#include "helmsman/unit.h"

#include "supervisor-internal.h"

#include <errno.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <sys/signalfd.h>
#include <sys/wait.h>

static void on_reap(struct hs_loop *loop, int fd, uint32_t events, void *user);

void hs_supervisor_counts(struct hs_supervisor *sup,
                          struct hs_supervisor_counts *out)
{
    size_t i;

    if (!out)
        return;
    out->total = 0;
    out->started = 0;
    out->failed = 0;
    if (!sup)
        return;
    for (i = 0; i < sup->count; i++) {
        const struct hs_service *svc = sup->services[i];

        out->total++;
        if (svc->rt.state == HS_SVC_STARTED)
            out->started++;
        if (svc->rt.state == HS_SVC_STOPPED && hs_state_is_failed(&svc->rt))
            out->failed++;
    }
}

int hs_supervisor_new(struct hs_loop *loop, struct hs_supervisor **out)
{
    struct hs_supervisor *sup;
    struct signalfd_siginfo info;
    sigset_t mask;
    ssize_t got;
    int rc;

    if (!loop || !out)
        return -EINVAL;
    sup = calloc(1, sizeof(*sup));
    if (!sup)
        return -ENOMEM;
    sup->loop = loop;
    sup->boot_ms = hs_clock_monotonic_msec();
    (void)snprintf(sup->notify_dir, sizeof(sup->notify_dir), "%s",
                   HS_NOTIFY_DIR);
    (void)snprintf(sup->runtime_dir, sizeof(sup->runtime_dir), "%s", "/run");
    (void)snprintf(sup->cache_dir, sizeof(sup->cache_dir), "%s", "/var/cache");
    (void)snprintf(sup->logs_dir, sizeof(sup->logs_dir), "%s", "/var/log");
    (void)snprintf(sup->state_dir, sizeof(sup->state_dir), "%s", "/var/lib");
    sup->signal_fd = -1;

    (void)sigemptyset(&mask);
    (void)sigaddset(&mask, SIGCHLD);
    if (sigprocmask(SIG_BLOCK, &mask, NULL) != 0) {
        rc = -errno;
        free(sup);
        return rc;
    }
    sup->signal_fd = signalfd(-1, &mask, SFD_CLOEXEC | SFD_NONBLOCK);
    if (sup->signal_fd < 0) {
        rc = -errno;
        free(sup);
        return rc;
    }
    /* Drain anything pending before the source is installed, so the first
     * loop iteration does not report a death that happened before we looked. */
    while ((got = read(sup->signal_fd, &info, sizeof(info))) ==
           (ssize_t)sizeof(info))
        continue;
    rc = hs_loop_add_fd(loop, sup->signal_fd, HS_EV_IN, on_reap, sup, NULL);
    if (rc < 0) {
        (void)close(sup->signal_fd);
        free(sup);
        return rc;
    }
    *out = sup;
    return 0;
}

void hs_service_destroy(struct hs_service *svc)
{
    if (!svc)
        return;
    if (svc->deadline) {
        hs_loop_timer_del(svc->deadline);
        svc->deadline = NULL;
    }
    if (svc->restart_timer) {
        hs_loop_timer_del(svc->restart_timer);
        svc->restart_timer = NULL;
    }
    hs_capture_close(svc);
    hs_notify_close(svc);
    hs_ring_free(&svc->out);
    hs_service_config_free(&svc->cfg);
    free(svc);
}

void hs_supervisor_free(struct hs_supervisor *sup)
{
    size_t i;

    if (!sup)
        return;
    for (i = 0; i < sup->count; i++)
        hs_service_destroy(sup->services[i]);
    for (i = 0; i < sup->ntemplates; i++)
        hs_service_config_free(&sup->templates[i].cfg);
    if (sup->signal_fd >= 0)
        (void)close(sup->signal_fd);
    hs_strvec_clear(&sup->env);
    free(sup);
}

void hs_supervisor_forget(struct hs_supervisor *sup, struct hs_service *svc)
{
    size_t i;

    if (!sup || !svc)
        return;
    for (i = 0; i < sup->count; i++) {
        if (sup->services[i] != svc)
            continue;
        for (; i + 1 < sup->count; i++)
            sup->services[i] = sup->services[i + 1];
        sup->count--;
        break;
    }
    hs_service_destroy(svc);
}

struct hs_service *hs_service_create(struct hs_supervisor *sup, const char *name)
{
    struct hs_service *svc;

    if (!sup || !name || strlen(name) >= HS_SERVICE_NAME_MAX) {
        errno = EINVAL;
        return NULL;
    }
    if (sup->count >= HS_SUPERVISOR_MAX_SERVICES) {
        errno = ENOSPC;
        return NULL;
    }
    svc = calloc(1, sizeof(*svc));
    if (!svc)
        return NULL;
    (void)snprintf(svc->name, sizeof(svc->name), "%s", name);
    hs_service_config_init(&svc->cfg);
    hs_svc_runtime_init(&svc->rt);
    svc->pid = -1;
    svc->stop_pid = -1;
    svc->reload_pid = -1;
    svc->conn_fd = -1;
    svc->out_fd = -1;
    svc->notify_fd = -1;
    svc->sup = sup;
    sup->services[sup->count++] = svc;
    return svc;
}


void hs_supervisor_disarm_restart(struct hs_service *svc)
{
    if (!svc->restart_timer)
        return;
    hs_loop_timer_del(svc->restart_timer);
    svc->restart_timer = NULL;
}

bool hs_supervisor_settled(const struct hs_supervisor *sup)
{
    size_t i;

    if (!sup)
        return true;
    for (i = 0; i < sup->count; i++) {
        const struct hs_service *svc = sup->services[i];

        /* "Settled" is about the world being quiet, and a preparation command
         * is a live child of ours: the unit may already be back in Stopped
         * while that child has not been reaped. Returning true here would let
         * the manager exit with its own process still running. */
        if (svc->waiting_deps || svc->restart_timer != NULL ||
            svc->stop_pid > 0 || svc->pre_pid > 0 ||
            svc->stop_post_pid > 0 || svc->start_post_pid > 0 ||
            svc->reload_pid > 0)
            return false;
        /* A mount(2) out of process is a live child of ours, and a stop that is
         * waiting for it has not happened yet: the state would say `stopping`
         * with a mount still up. Both are "not settled". */
        if (svc->mount_helper || svc->mount_stop_pending)
            return false;
        if (svc->rt.state == HS_SVC_STARTING || svc->rt.state == HS_SVC_STOPPING)
            return false;
    }
    return true;
}

void hs_supervisor_maybe_quit(struct hs_supervisor *sup)
{
    if (sup->quit_when_idle && hs_supervisor_idle(sup))
        hs_loop_quit(sup->loop);
    else if (sup->quit_when_settled && hs_supervisor_settled(sup))
        hs_loop_quit(sup->loop);
}

void hs_supervisor_set_quit_when_settled(struct hs_supervisor *sup, bool on)
{
    if (!sup)
        return;
    sup->quit_when_settled = on;
    hs_supervisor_maybe_quit(sup);
}

bool hs_supervisor_idle(const struct hs_supervisor *sup)
{
    size_t i;

    if (!sup)
        return true;
    for (i = 0; i < sup->count; i++) {
        const struct hs_service *svc = sup->services[i];

        if (svc->pid >= 0 || svc->stop_pid > 0 || svc->pre_pid > 0 ||
            svc->stop_post_pid > 0 || svc->start_post_pid > 0 ||
            svc->reload_pid > 0 || svc->restart_timer != NULL ||
            svc->rt.state != HS_SVC_STOPPED)
            return false;
    }
    return true;
}

void hs_supervisor_set_event_sink(struct hs_supervisor *sup,
                                  hs_event_publish_fn fn, void *user)
{
    if (!sup)
        return;
    sup->publish = fn;
    sup->publish_user = fn ? user : NULL;
}

void hs_supervisor_set_settled_sink(struct hs_supervisor *sup,
                                    hs_settled_fn fn, void *user)
{
    if (!sup)
        return;
    sup->settled = fn;
    sup->settled_user = fn ? user : NULL;
}

void hs_supervisor_set_state_sink(struct hs_supervisor *sup,
                                  hs_state_word_fn fn, void *user)
{
    if (!sup)
        return;
    sup->state_word = fn;
    sup->state_word_user = fn ? user : NULL;
}

void hs_supervisor_set_quit_when_idle(struct hs_supervisor *sup, bool on)
{
    if (!sup)
        return;
    sup->quit_when_idle = on;
    hs_supervisor_maybe_quit(sup);
}

/*
 * The one place a transition becomes visible. Everything that can change a
 * service's state ends here (start, exec failure, exit, stop, dependency
 * failure), which is why subscribers hear exactly one line per change and the
 * log says the same thing the socket says.
 */
/*
 * The event half of hs_supervisor_report_state(), also used by deps.c when a requirement
 * takes a service down before it ever ran: that is a transition too, and a
 * subscriber waiting for the service to come up has to hear about it.
 * "failed" is derived, not a state: stopped, and stopped for a reason that is
 * a failure. Subscribers get that word so they do not need the reason table.
 */
void hs_service_announce(struct hs_service *svc, bool failed)
{
    struct hs_event ev;

    if (!svc->sup)
        return;
    if (svc->sup->publish) {
        ev.kind = HS_EVENT_STATE;
        ev.unit = svc->name;
        ev.state = failed ? "failed"
                          : hs_unit_state_name(svc->cfg.kind, svc->rt.state);
        /* A .mount unit's reason is the mount's, not the stop's: "why did this
         * fail" is answered by an errno from mount(2), and hs_stop_reason has
         * no value for that. */
        ev.reason = svc->cfg.kind == HS_UNIT_MOUNT
                        ? hs_mount_reason_name(svc->mount_reason)
                        : hs_stop_reason_name(svc->rt.reason);
        /* A mount is not a process that ended: it has no exit code. */
        ev.has_process = svc->cfg.kind != HS_UNIT_MOUNT;
        ev.exit_code = svc->rt.last.exit_code;
        ev.term_signal = svc->rt.last.term_signal;
        svc->sup->publish(svc->sup->publish_user, &ev);
    }
    /* After the word has gone out, never before: a subscriber that reacts to
     * it must not be looking at a client that was answered first. This is also
     * the one place a dependency failure that never ran a process becomes
     * visible, which is why the control plane listens here and not at
     * report_state(): that one is not on that path. */
    if (svc->sup->state_word)
        svc->sup->state_word(svc->sup, svc, svc->sup->state_word_user);
}

/* A unit that was waiting for something outside the manager has its answer:
 * a client holding a connection for it can be answered now. Separate from
 * report_state because report_state takes a const view -- it describes a
 * state, it does not finish a transition. */
void hs_supervisor_unit_settled(struct hs_service *svc)
{
    if (svc->sup->settled)
        svc->sup->settled(svc->sup, svc, svc->sup->settled_user);
}

void hs_supervisor_report_state(struct hs_service *svc)
{
    bool failed = hs_state_is_failed(&svc->rt);

    /* The log says what the socket says (DESIGN 10.5): a .mount unit is
     * "mounted", and its reason is an errno from mount(2) rather than a way a
     * process ended, so it has no exit code to report. */
    if (svc->cfg.kind == HS_UNIT_MOUNT) {
        hs_log(HS_LOG_NOTICE, "service %s: %s (%s)", svc->name,
               hs_unit_state_name(svc->cfg.kind, svc->rt.state),
               hs_mount_reason_name(svc->mount_reason));
    } else if (svc->rt.state == HS_SVC_STOPPED) {
        hs_log(HS_LOG_NOTICE, "service %s: stopped (%s), exit %d, signal %d",
               svc->name, hs_stop_reason_name(svc->rt.reason),
               svc->rt.last.exit_code, svc->rt.last.term_signal);
    } else {
        hs_log(HS_LOG_NOTICE, "service %s: %s", svc->name,
               hs_state_name(svc->rt.state));
    }

    hs_service_announce(svc, failed);
    /* Said after the state word, so a reader of the log sees the transition
     * and then its verdict -- and only for a start nobody is holding. */
    hs_service_activation_report(svc, 0);
}

/* The reader itself is src/service/reap.c: reading an exit into one of the
 * two "it is gone" events is its own question, not a transition. */
static void on_reap(struct hs_loop *loop, int fd, uint32_t events, void *user)
{
    hs_service_on_reap(loop, fd, events, user);
}

int hs_supervisor_start(struct hs_supervisor *sup, struct hs_service *svc)
{
    int rc;

    if (!sup || !svc)
        return -EINVAL;
    if (sup->shutting_down)
        return -ESHUTDOWN;
    /* A mask outranks a start request, whether it arrived at load time or while
     * the unit was loaded (DESIGN 7.5). Refusing here and not at each caller
     * means every road to a start -- the control socket, a dependency gate, a
     * trigger, a template instance -- honours it with one check. */
    if (svc->masked) {
        hs_log(HS_LOG_WARN, "unit %s: masked, not started", svc->name);
        return -EPERM;
    }
    /* Ask the table first, and only then touch this generation's bookkeeping.
     * A start request that the unit already satisfies -- starting, or already
     * started -- must not disarm the restart timer or clear stop_requested on
     * a running service, so "is there anything to do" has to be answered
     * before the side effects rather than after them. */
    rc = hs_state_apply(&svc->rt, HS_EV_START, NULL);
    if (rc == -EALREADY) {
        /* The request is already true -- but "starting" is not "started". A
         * .mount mid-mount has a child asking the kernel right now, and a
         * client told "ok" here would be told it before the answer exists.
         * Joining the wait is the honest answer: the same state, the same
         * reply, one child. */
        if (svc->mount_helper)
            return -EINPROGRESS;
        return 0;
    }
    if (rc == -EBUSY) {
        /* Stopping: queue the start for when the stop settles. */
        (void)hs_service_park(svc);
        return -EBUSY;
    }
    if (rc != 0) {
        hs_log(HS_LOG_ERR, "service %s: cannot start from %s", svc->name,
               hs_state_name(svc->rt.state));
        return rc;
    }
    /* The machine accepted this generation's start: this is the one and only
     * moment a request stops being queued (DESIGN 9.1.3). Every later pass
     * through here bumps the generation first, so the flip point stays single
     * however many doors lead to a start. */
    svc->begun_gen = svc->intent_gen;
    hs_supervisor_disarm_restart(svc);
    svc->stop_requested = false;
    /* Every start walks the preparation list from the top: the previous
     * generation's progress is not this one's. The next stop is also this
     * generation's stop, and it has not run its tail yet. */
    svc->pre_done = 0;
    svc->stop_started_ms = 0;
    svc->stop_post_budget_ms = 0;
    svc->stop_post_ran = false;
    svc->start_post_ran = false;

    /* The directories come before the first command that might want them:
     * RuntimeDirectory= and StateDirectory= exist for RunBefore= too. */
    rc = hs_dirs_prepare(sup, svc);
    /* After the directories, so a file may name $RUNTIME_DIRECTORY that the
     * line just above created, and after Environment=, whose values it wins. */
    if (rc == 0)
        rc = hs_env_file_apply(&svc->cfg);
    if (rc != 0) {
        /* No process was reached: the directory the unit asked for could not
         * be made, which is not an exec failure. */
        (void)hs_state_apply(&svc->rt, HS_EV_START_ABORTED, NULL);
        hs_service_after_stop(svc);
        return rc;
    }

    /* A call, not a process: see src/service/mount-unit.c. */
    if (svc->cfg.kind == HS_UNIT_MOUNT)
        return hs_service_mount_start(svc);

    if (svc->cfg.kind == HS_UNIT_SOCKET ||
        svc->cfg.kind == HS_UNIT_TIMER ||
        svc->cfg.type == HS_SVC_TYPE_INTERNAL) {
        if (svc->cfg.kind == HS_UNIT_TIMER)
            hs_timer_arm(svc);
        if (svc->cfg.kind == HS_UNIT_SOCKET) {
            rc = hs_socket_open(svc);
            if (rc != 0) {
                /* bind(2) refused: a socket has no exec to fail, and the
                 * reason says "start-failed" rather than naming a fork. */
                (void)hs_state_apply(&svc->rt, HS_EV_START_ABORTED, NULL);
                hs_service_after_stop(svc);
                return rc;
            }
        }
        (void)hs_state_apply(&svc->rt, HS_EV_STARTED, NULL);
        hs_supervisor_report_state(svc);
        hs_deps_notify(sup);
        hs_supervisor_maybe_quit(sup);
        return 0;
    }

    if (svc->cfg.exec_start_pre.len > 0) {
        /* Preparation first: the main process must not exist until every
         * RunBefore= has succeeded. The start budget covers this too, so
         * the deadline is armed here rather than in spawn_main(). */
        rc = hs_exec_pre_step(svc);
        if (rc < 0) {
            (void)hs_state_apply(&svc->rt, HS_EV_START_FAILED, NULL);
            hs_service_after_stop(svc);
            return rc;
        }
        if (hs_service_start_budget_ms(svc) > 0)
            hs_service_deadline_start(svc);
        hs_supervisor_report_state(svc);
        hs_deps_notify(sup);
        hs_supervisor_maybe_quit(sup);
        return 0;
    }
    return hs_supervisor_spawn_main(svc);
}


/* The last step of a stop request: run RunStop= first when the unit has one,
 * then ask the process to leave. */
static void begin_stop(struct hs_service *svc)
{
    pid_t sp = -1;

    /* Ready=pid: the pid came out of a file, so it is checked before it is
     * used. A stop must not signal a stranger, nor wait out its budget for a
     * process that is already gone. */
    if (hs_forking_stop_if_gone(svc))
        return;
    if (svc->cfg.exec_stop &&
        hs_proc_spawn_stop(&svc->cfg, svc->name, &svc->sup->env, &sp) == 0) {
        svc->stop_pid = sp;
        hs_service_deadline_stop(svc);
        return;
    }
    if (svc->cfg.exec_stop)
        hs_log_errno(HS_LOG_WARN, errno, "service %s: RunStop did not start",
                     svc->name);
    {
        int rc = hs_service_send_stop_signal(svc, svc->cfg.kill_signal, false);

        if (rc < 0)
            hs_log_errno(HS_LOG_WARN, -rc, "service %s: %s failed", svc->name,
                         hs_signal_name(svc->cfg.kill_signal));
    }
    hs_service_deadline_stop(svc);
}

int hs_supervisor_stop(struct hs_supervisor *sup, struct hs_service *svc)
{
    /* A stop is a target too, and it is stated before the work: a start that
     * arrives behind it shares the queue it created. */
    hs_coord_record(svc, HS_INTENT_DOWN);

    bool was_started;

    if (!sup || !svc)
        return -EINVAL;
    /* Withdraw the start nobody has attempted yet, before deciding whether a
     * stop command has to run. The two are separate: a RunStop= that is
     * already in flight means `stop_pid > 0`, and this request only joins it --
     * but the park (`start_pending`) is this request's business, and a join
     * that returned above this clearing would leave it behind, so that
     * `after_stop()` runs the parked start and the stop starts the unit. That
     * is the same lie as answering `ok` for a request that never ran, one
     * layer lower. */
    (void)hs_service_unpark(svc);
    svc->waiting_deps = false;
    svc->waiting_conflicts = false;
    /* A generation that was asked to come up by a trigger and never got to
     * run was not that unit's failure and must not keep the flag that says
     * "my end does not fire my own". Clearing it here is what makes a start
     * cancelled mid-queue leave nothing behind. */
    svc->triggered = false;
    hs_supervisor_disarm_restart(svc);
    svc->stop_requested = true;
    /* An RunStop= is already the stop. A second request -- a client, then a
     * shutdown pass -- must join it, not spawn a second command and forget the
     * first one's pid: that pid would be reaped as somebody else's child, and
     * the service would get two shutdown scripts racing on the same files. */
    if (svc->stop_pid > 0)
        return 0;
    /* The stop budget is measured from here, once per stop: joining a stop
     * that is already running must not hand it a fresh clock. */
    if (svc->rt.state != HS_SVC_STOPPING)
        svc->stop_started_ms = hs_clock_monotonic_msec();
    /* Hard dependents go down first: they must not outlive what they need. */
    hs_supervisor_stop_dependents(sup, svc);
    if (svc->start_post_pid > 0) {
        /* A start-up command is still running and the unit is coming down:
         * end it, and let its exit decide nothing. */
        svc->start_post_abandoned = true;
        svc->start_post_done = svc->cfg.exec_start_post.len;
        if (kill(svc->start_post_pid, SIGKILL) != 0 && errno != ESRCH)
            hs_log_errno(HS_LOG_WARN, errno,
                         "service %s: cannot end its RunAfter",
                         svc->name);
    }
    /* An explicit stop clears the restart history: the next failure starts
     * counting from zero, or a service stopped by hand would never restart. */
    svc->rt.restarts = 0;

    if (svc->rt.state == HS_SVC_STOPPED)
        return 0;

    /* A unit can be started without a process: a oneshot that stayed up with
     * Stay=. Its RunStop= is the only thing that undoes it, so it
     * still has to run -- there is just no main process to signal after. */
    was_started = svc->rt.state == HS_SVC_STARTED;
    /* The unit past this line is stopped or starting to be: staying up or not
     * is decided, the clearing up is not done. Both the process and the time it
     * takes to go are real, so the transition is announced before anything is
     * signalled -- a subscriber that only ever sees "stopped" cannot tell a
     * stop that was asked for from one that took three seconds, and the log had
     * the same hole.
     *
     * A .mount unit's words are the mount's ("unmounting (eperm)"), and the
     * reason it can name at this point is the one from the last start; its own
     * stop path reports once the kernel has answered. */
    if (hs_state_apply(&svc->rt, HS_EV_STOP, NULL) != 0)
        return -EPERM;
    if (svc->cfg.kind != HS_UNIT_MOUNT)
        hs_supervisor_report_state(svc);

    if (hs_socket_unit_stop(svc))
        return 0;
    if (hs_timer_unit_stop(svc))
        return 0;
    if (svc->cfg.kind == HS_UNIT_MOUNT)
        return hs_service_mount_stop(svc);

    /* A forking unit that is still waiting for its pid file has nothing the
     * ordinary path below can see; the wait ends here, and nothing is adopted
     * from the file -- the retry that was already reading it owns that answer
     * (see hs_forking_stop_before_adopt). */
    hs_forking_stop_before_adopt(svc);
    if (svc->pid <= 0) {
        if (svc->pre_pid > 0) {
            /* The start never reached the main process: an RunBefore=
             * command is what is running. End it, and mark the list spent so
             * its exit cannot advance a unit that is already stopping. */
            svc->pre_abandoned = true;
            svc->pre_done = svc->cfg.exec_start_pre.len;
            if (kill(svc->pre_pid, SIGKILL) != 0 && errno != ESRCH)
                hs_log_errno(HS_LOG_WARN, errno,
                             "service %s: cannot end its RunBefore",
                             svc->name);
        }
        if (was_started && svc->cfg.exec_stop) {
            pid_t sp = -1;

            if (hs_proc_spawn_stop(&svc->cfg, svc->name, &svc->sup->env,
                                   &sp) == 0) {
                svc->stop_pid = sp;
                hs_service_deadline_stop(svc);
                return 0;
            }
            hs_log_errno(HS_LOG_WARN, errno,
                         "service %s: RunStop did not start", svc->name);
        }
        /* Nothing was spawned (internal, or a start that failed early). The
         * stop is still a stop, and it goes through the same tail as a reaped
         * one: a dependent parked on this unit, a socket waiting to re-arm and
         * a timer watching it all have to hear the news. Skipping the tail
         * here left them waiting for a state change nobody announced. */
        (void)hs_state_apply(&svc->rt, HS_EV_STOPPED, NULL);
        hs_service_after_stop(svc);
        return 0;
    }
    begin_stop(svc);
    return 0;
}

size_t hs_supervisor_service_count(const struct hs_supervisor *sup)
{
    return sup ? sup->count : 0;
}

struct hs_service *hs_supervisor_service_at(const struct hs_supervisor *sup,
                                            size_t index)
{
    if (!sup || index >= sup->count)
        return NULL;
    return sup->services[index];
}
