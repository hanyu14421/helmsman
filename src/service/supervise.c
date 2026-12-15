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

/*
 * Did this exit do what the stop asked for, or did something else happen while
 * we were stopping?
 *
 * The state machine has two events for "the process is gone", and the choice
 * between them is the whole meaning of the record. HS_EV_STOPPED says the stop
 * succeeded and the reason is the request; HS_EV_EXIT says the process ended
 * for a reason of its own, and the reason then comes from the status -- which
 * is what makes Restart=on-failure restart a service that crashed on its way
 * down instead of filing it as a tidy stop.
 *
 * Exit 0 is the stop. So is death by the stop signal -- SIGTERM unless
 * KillSignal= names another -- because being ended by it is doing what the
 * stop asked. So is death by SIGKILL
 * after we escalated, because we sent that one too -- and the state machine
 * turns the escalation into timed-out on its own (rt.stop_escalated). Anything
 * else -- a nonzero exit, a SIGSEGV, a SIGKILL from somewhere that is not us
 * -- is an exit with its own reason, however convenient the timing.
 */
static enum hs_svc_event stop_event(const struct hs_service *svc, int status)
{
    if (svc->rt.state != HS_SVC_STOPPING)
        return HS_EV_EXIT;
    /* Clean ends the unit configured were already rewritten to exit 0 where
     * the status was read, so `exit 0` here means "clean by its own
     * definition". A signal stays a signal, and which one a stop sends is the
     * unit's answer: SIGKILL only counts when the escalation was ours. */
    if (WIFEXITED(status) && WEXITSTATUS(status) == 0)
        return HS_EV_STOPPED;
    if (WIFSIGNALED(status)) {
        /* The signal this unit's stop sends, whatever the unit chose it to
         * be: death by it is doing what the stop asked. */
        if (WTERMSIG(status) == svc->cfg.kill_signal)
            return HS_EV_STOPPED;
        if (WTERMSIG(status) == SIGKILL && svc->rt.stop_escalated)
            return HS_EV_STOPPED;
    }
    return HS_EV_EXIT;
}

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
void hs_service_announce(const struct hs_service *svc, bool failed)
{
    struct hs_event ev;

    if (!svc->sup || !svc->sup->publish)
        return;
    ev.kind = HS_EVENT_STATE;
    ev.unit = svc->name;
    ev.state = failed ? "failed" : hs_state_name(svc->rt.state);
    ev.reason = hs_stop_reason_name(svc->rt.reason);
    ev.exit_code = svc->rt.last.exit_code;
    ev.term_signal = svc->rt.last.term_signal;
    svc->sup->publish(svc->sup->publish_user, &ev);
}

void hs_supervisor_report_state(const struct hs_service *svc)
{
    bool failed = hs_state_is_failed(&svc->rt);

    if (svc->rt.state == HS_SVC_STOPPED)
        hs_log(HS_LOG_NOTICE, "service %s: stopped (%s), exit %d, signal %d",
               svc->name, hs_stop_reason_name(svc->rt.reason),
               svc->rt.last.exit_code, svc->rt.last.term_signal);
    else
        hs_log(HS_LOG_NOTICE, "service %s: %s", svc->name,
               hs_state_name(svc->rt.state));

    hs_service_announce(svc, failed);
}

static void on_reap(struct hs_loop *loop, int fd, uint32_t events, void *user)
{
    struct hs_supervisor *sup = user;
    struct signalfd_siginfo info;

    (void)loop;
    (void)events;
    while (read(fd, &info, sizeof(info)) == (ssize_t)sizeof(info))
        continue;

    for (;;) {
        int status = 0;
        pid_t pid = waitpid(-1, &status, WNOHANG);
        struct hs_service *svc;
        struct hs_svc_status st = { -1, 0 };
        enum hs_svc_event ev;

        if (pid <= 0)
            return;
        svc = service_by_pid(sup, pid);
        if (!svc) {
            /* An ExecStop=, ExecStartPre=, ExecStopPost= or ExecStartPost=
             * child: each has its own owner and its own answer. */
            if (hs_reap_aux(sup, pid, status))
                continue;
            /* Not ours (or already reaped): report, do not guess. */
            hs_log(HS_LOG_WARN, "reaped unknown child %ld (status %d)",
                   (long)pid, status);
            continue;
        }
        if (WIFEXITED(status))
            st.exit_code = WEXITSTATUS(status);
        else if (WIFSIGNALED(status))
            st.term_signal = WTERMSIG(status);
        else
            st.exit_code = -1;
        /* The two configured sets, read from the raw status before anything
         * is rewritten. RestartPreventExitStatus= names the end this
         * generation just had; SuccessExitStatus= may turn a nonzero exit
         * into "exited 0" for the rest of the machine, because every later
         * question -- failed? restart on failure? oneshot done? -- is the
         * same question. */
        svc->rt.restart_prevented =
            hs_unit_status_prevents_restart(&svc->cfg, status);
        if (hs_unit_status_is_declared_clean(&svc->cfg, status)) {
            hs_log(HS_LOG_NOTICE,
                   "service %s: ended on status %d, named clean by "
                   "SuccessExitStatus=",
                   svc->name,
                   st.term_signal != 0 ? st.term_signal : st.exit_code);
            st.exit_code = 0;
            st.term_signal = 0;
        }

        svc->pid = -1;
        /* One generation is over. This is the moment OnUnitInactiveSec= counts
         * from, and it is recorded here -- at the only place that knows a
         * process really ended -- rather than after the state changed. A
         * failed start never had a generation, so it must not move the
         * reference point, and a stop that finds the unit already stopped must
         * not move it again: either would push a five-minute timer out by five
         * minutes every time something unrelated touched the unit. */
        svc->stopped_ms = hs_clock_monotonic_msec();
        /* The last words go into the ring before the pipe is closed, so a
         * service that dies mid-sentence still shows what it said. */
        hs_capture_close(svc);
        hs_notify_close(svc);
        hs_service_deadline_clear(svc);
        if (svc->start_timeout_reap && svc->rt.state == HS_SVC_STOPPED) {
            /* The start deadline already recorded this as timed out and this
             * exit is the kill it ordered: the state has an answer, and a
             * second event would only overwrite it with the signal's. */
            svc->start_timeout_reap = false;
            /* The status is the kill the deadline ordered; keeping it makes
             * the log say "signal 9" instead of leaving the cause blank. */
            svc->rt.last = st;
            hs_service_after_stop(svc);
            continue;
        }
        /* `st` is the status after the clean rewrite: a configured clean end
         * arrives here as exited 0, and a signal does not qualify even when
         * the unit calls that signal clean -- a oneshot killed during a stop
         * must not start the next command of its start-up. */
        if (svc->cfg.type == HS_SVC_TYPE_ONESHOT && st.exit_code == 0 &&
            st.term_signal == 0 && svc->cfg.exec_start_post.len > 0) {
            /* The unit is not started until its start-up commands are: keep
             * the exit it just produced and replay it when they are done. */
            int sp;

            /* The reap cleared the start budget because the service's own
             * process is gone. The start is not over -- the commands are
             * what it waits for now -- so put back what is left of the same
             * budget rather than a fresh one. */
            if (svc->cfg.start_timeout_ms > 0) {
                uint64_t spent = hs_clock_monotonic_msec() - svc->started_ms;

                hs_service_deadline_start_left(
                    svc, spent >= svc->cfg.start_timeout_ms
                             ? 1
                             : svc->cfg.start_timeout_ms - spent);
            }
            svc->start_post_status = st;
            sp = hs_start_post_begin(svc);
            if (sp > 0) {
                hs_supervisor_maybe_quit(sup);
                continue;
            }
            if (sp < 0) {
                /* One could not be created: the start failed, and the exit
                 * this branch was holding must not be replayed as success. */
                hs_start_post_fail(svc, NULL);
                continue;
            }
        }
        if (svc->cfg.type == HS_SVC_TYPE_ONESHOT &&
            svc->cfg.remain_after_exit && st.exit_code == 0 &&
            st.term_signal == 0) {
            /* Done, and meant to stay done: the unit is up with no process.
             * A failure never takes this road -- hs_oneshot_done() checks. */
            struct hs_svc_status ok = { 0, 0 };

            if (hs_oneshot_done(svc, &ok) == 0)
                continue;
            /* A stop got in first: the exit below is what actually happened,
             * and the stop's own machinery is already waiting for it. */
        }
        ev = stop_event(svc, status);
        if (hs_state_apply(&svc->rt, ev, &st) != 0)
            hs_log(HS_LOG_ERR, "service %s: %s in state %s", svc->name,
                   "unexpected exit event", hs_state_name(svc->rt.state));
        hs_service_after_stop(svc);
    }
}

int hs_supervisor_start(struct hs_supervisor *sup, struct hs_service *svc)
{
    int rc;

    if (!sup || !svc)
        return -EINVAL;
    if (sup->shutting_down)
        return -ESHUTDOWN;
    /* Ask the table first, and only then touch this generation's bookkeeping.
     * A start request that the unit already satisfies -- starting, or already
     * started -- must not disarm the restart timer or clear stop_requested on
     * a running service, so "is there anything to do" has to be answered
     * before the side effects rather than after them. */
    rc = hs_state_apply(&svc->rt, HS_EV_START, NULL);
    if (rc == -EALREADY)
        return 0; /* the request is already true; nothing to do */
    if (rc == -EBUSY) {
        /* Stopping: queue the start for when the stop settles. */
        svc->start_pending = true;
        return -EBUSY;
    }
    if (rc != 0) {
        hs_log(HS_LOG_ERR, "service %s: cannot start from %s", svc->name,
               hs_state_name(svc->rt.state));
        return rc;
    }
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
     * RuntimeDirectory= and StateDirectory= exist for ExecStartPre= too. */
    rc = hs_dirs_prepare(sup, svc);
    if (rc != 0) {
        (void)hs_state_apply(&svc->rt, HS_EV_START_FAILED, NULL);
        hs_service_after_stop(svc);
        return rc;
    }

    if (svc->cfg.kind == HS_UNIT_SOCKET ||
        svc->cfg.kind == HS_UNIT_TIMER ||
        svc->cfg.type == HS_SVC_TYPE_INTERNAL) {
        if (svc->cfg.kind == HS_UNIT_TIMER)
            hs_timer_arm(svc);
        if (svc->cfg.kind == HS_UNIT_SOCKET) {
            rc = hs_socket_open(svc);
            if (rc != 0) {
                (void)hs_state_apply(&svc->rt, HS_EV_START_FAILED, NULL);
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
         * ExecStartPre= has succeeded. The start budget covers this too, so
         * the deadline is armed here rather than in spawn_main(). */
        rc = hs_exec_pre_step(svc);
        if (rc < 0) {
            (void)hs_state_apply(&svc->rt, HS_EV_START_FAILED, NULL);
            hs_service_after_stop(svc);
            return rc;
        }
        if (svc->cfg.start_timeout_ms > 0)
            hs_service_deadline_start(svc);
        hs_supervisor_report_state(svc);
        hs_deps_notify(sup);
        hs_supervisor_maybe_quit(sup);
        return 0;
    }
    return hs_supervisor_spawn_main(svc);
}


/* The last step of a stop request: run ExecStop= first when the unit has one,
 * then ask the process to leave. */
static void begin_stop(struct hs_service *svc)
{
    pid_t sp = -1;

    if (svc->cfg.exec_stop &&
        hs_proc_spawn_stop(&svc->cfg, svc->name, &svc->sup->env, &sp) == 0) {
        svc->stop_pid = sp;
        hs_service_deadline_stop(svc);
        return;
    }
    if (svc->cfg.exec_stop)
        hs_log_errno(HS_LOG_WARN, errno, "service %s: ExecStop did not start",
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
    bool was_started;

    if (!sup || !svc)
        return -EINVAL;
    /* An ExecStop= is already the stop. A second request -- a client, then a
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
    svc->start_pending = false;
    svc->waiting_deps = false;
    hs_supervisor_disarm_restart(svc);
    svc->stop_requested = true;
    if (svc->start_post_pid > 0) {
        /* A start-up command is still running and the unit is coming down:
         * end it, and let its exit decide nothing. */
        svc->start_post_abandoned = true;
        svc->start_post_done = svc->cfg.exec_start_post.len;
        if (kill(svc->start_post_pid, SIGKILL) != 0 && errno != ESRCH)
            hs_log_errno(HS_LOG_WARN, errno,
                         "service %s: cannot end its ExecStartPost",
                         svc->name);
    }
    /* An explicit stop clears the restart history: the next failure starts
     * counting from zero, or a service stopped by hand would never restart. */
    svc->rt.restarts = 0;

    if (svc->rt.state == HS_SVC_STOPPED)
        return 0;

    /* A unit can be started without a process: a oneshot that stayed up with
     * RemainAfterExit=. Its ExecStop= is the only thing that undoes it, so it
     * still has to run -- there is just no main process to signal after. */
    was_started = svc->rt.state == HS_SVC_STARTED;
    if (hs_state_apply(&svc->rt, HS_EV_STOP, NULL) != 0)
        return -EPERM;

    if (hs_socket_unit_stop(svc))
        return 0;
    if (hs_timer_unit_stop(svc))
        return 0;

    if (svc->pid <= 0) {
        if (svc->pre_pid > 0) {
            /* The start never reached the main process: an ExecStartPre=
             * command is what is running. End it, and mark the list spent so
             * its exit cannot advance a unit that is already stopping. */
            svc->pre_abandoned = true;
            svc->pre_done = svc->cfg.exec_start_pre.len;
            if (kill(svc->pre_pid, SIGKILL) != 0 && errno != ESRCH)
                hs_log_errno(HS_LOG_WARN, errno,
                             "service %s: cannot end its ExecStartPre",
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
                         "service %s: ExecStop did not start", svc->name);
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
