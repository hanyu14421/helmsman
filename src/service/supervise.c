#include "helmsman/compat.h"
#include "helmsman/clock.h"
#include "helmsman/install.h"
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
 * Exit 0 is the stop. So is death by SIGTERM: that is the signal the stop
 * sends, and being ended by it is doing what it asked. So is death by SIGKILL
 * after we escalated, because we sent that one too -- and the state machine
 * turns the escalation into timed-out on its own (rt.stop_escalated). Anything
 * else -- a nonzero exit, a SIGSEGV, a SIGKILL from somewhere that is not us
 * -- is an exit with its own reason, however convenient the timing.
 */
static enum hs_svc_event stop_event(const struct hs_service *svc, int status)
{
    if (svc->rt.state != HS_SVC_STOPPING)
        return HS_EV_EXIT;
    if (WIFEXITED(status) && WEXITSTATUS(status) == 0)
        return HS_EV_STOPPED;
    if (WIFSIGNALED(status)) {
        if (WTERMSIG(status) == SIGTERM)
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
    (void)snprintf(sup->notify_dir, sizeof(sup->notify_dir), "%s",
                   HS_NOTIFY_DIR);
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

        if (svc->waiting_deps || svc->restart_timer != NULL ||
            svc->stop_pid > 0)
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

        if (svc->pid >= 0 || svc->stop_pid > 0 ||
            svc->restart_timer != NULL || svc->rt.state != HS_SVC_STOPPED)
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

static void on_restart_timer(struct hs_loop *loop, void *user)
{
    struct hs_service *svc = user;

    (void)loop;
    if (svc->restart_timer) {
        hs_loop_timer_del(svc->restart_timer);
        svc->restart_timer = NULL;
    }
    if (svc->sup->shutting_down) {
        /* The timer is gone and the service is not coming back: this may be
         * the last thing the manager was waiting for, so ask. Returning in
         * silence here leaves the loop running with every process dead. */
        hs_supervisor_maybe_quit(svc->sup);
        return;
    }
    hs_log(HS_LOG_NOTICE, "service %s: restarting (attempt %u)", svc->name,
           svc->rt.restarts);
    (void)hs_supervisor_start(svc->sup, svc);
}

static void after_stop(struct hs_service *svc)
{
    struct hs_supervisor *sup = svc->sup;
    enum hs_restart_action action;

    hs_supervisor_report_state(svc);
    /* Anything parked on this service may now be able to move. */
    hs_deps_notify(sup);
    if (sup->shutting_down) {
        hs_supervisor_maybe_quit(sup);
        return;
    }
    if (svc->rt.state != HS_SVC_STOPPED)
        return;

    /* The service this socket was waiting on is gone: a new connection may
     * start it again. Without this a level-triggered descriptor stays disarmed
     * after the first activation, and the socket unit is a one-shot. */
    hs_socket_rearm(svc);

    /* A run that outlived the burst window has earned a clean slate: without
     * this the counter is a lifetime total, and a machine that has been up for
     * a week gives up on the sixth crash of the year. */
    if (svc->rt.restarts > 0 && svc->cfg.restart_interval_ms > 0 &&
        svc->started_ms != 0 &&
        hs_clock_monotonic_msec() - svc->started_ms >=
            svc->cfg.restart_interval_ms)
        svc->rt.restarts = 0;

    action = hs_state_restart_decision(&svc->rt, &svc->cfg);
    if (action == HS_RESTART_NOW && svc->stop_pid > 0) {
        /* The process died while its ExecStop= was still running. Restarting
         * now would put two generations of the service in one stop command's
         * hands; wait for it to be reaped. */
        svc->rt.restarts++;
        svc->start_pending = true;
        return;
    }
    if (action == HS_RESTART_GIVE_UP)
        hs_log(HS_LOG_WARN, "service %s: giving up after %u restart(s)",
               svc->name, svc->rt.restarts);
    /* A start asked for while this generation was still stopping is a request
     * from outside, and outside does not queue behind the restart delay: the
     * policy would have brought the service back anyway, but a caller asked and
     * is waiting for it. The flag is cleared here because nothing else will:
     * it is set by start-while-stopping and read exactly once. */
    if (svc->start_pending) {
        svc->start_pending = false;
        (void)hs_supervisor_start(sup, svc);
        return;
    }
    if (action == HS_RESTART_NOW) {
        svc->rt.restarts++;
        if (svc->cfg.restart_delay_ms != 0 &&
            hs_loop_timer_add(sup->loop,
                              hs_clock_monotonic_msec() +
                                  svc->cfg.restart_delay_ms,
                              on_restart_timer, svc,
                              &svc->restart_timer) == 0)
            return;
        svc->restart_timer = NULL;
        (void)hs_supervisor_start(sup, svc);
        return;
    }
    /* This stop is final: it is not a restart, and nothing is waiting to bring
     * the service back. Whatever sits on the other end of a stop edge follows
     * it down now -- and a failure is a stop too, which is why Requires= being
     * a start gate does not silence this: Requires= is not a stop edge. */
    if (hs_state_is_failed(&svc->rt))
        hs_supervisor_fail_dependents(sup, svc);
    else
        hs_supervisor_stop_dependents(sup, svc);
    hs_supervisor_maybe_quit(sup);
}


static struct hs_service *service_by_pid(struct hs_supervisor *sup, pid_t pid)
{
    size_t i;

    for (i = 0; i < sup->count; i++) {
        if (sup->services[i]->pid == pid)
            return sup->services[i];
    }
    return NULL;
}

static struct hs_service *service_by_stop_pid(struct hs_supervisor *sup,
                                              pid_t pid)
{
    size_t i;

    for (i = 0; i < sup->count; i++) {
        if (sup->services[i]->stop_pid == pid)
            return sup->services[i];
    }
    return NULL;
}

/*
 * ExecStop= has exited: now the service itself is asked to stop. Nothing here
 * decides state -- if the main process went away while the stop command was
 * running, the reap path has already finished the stop, and this only has to
 * notice that there is nobody left to signal.
 */
static void on_stop_command_done(struct hs_service *svc, int status)
{
    hs_log(HS_LOG_DEBUG, "service %s: ExecStop exited (%d)", svc->name, status);
    if (svc->rt.state != HS_SVC_STOPPING) {
        /* The stop already finished while the command ran; a restart that was
         * waiting for it can go now. */
        if (svc->rt.state == HS_SVC_STOPPED && svc->start_pending &&
            !svc->sup->shutting_down) {
            svc->start_pending = false;
            (void)hs_supervisor_start(svc->sup, svc);
        }
        return;
    }
    if (svc->pid <= 0)
        return;
    if (kill(svc->pid, SIGTERM) != 0 && errno != ESRCH)
        hs_log_errno(HS_LOG_WARN, errno, "service %s: SIGTERM failed",
                     svc->name);
    hs_service_deadline_stop(svc);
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
            svc = service_by_stop_pid(sup, pid);
            if (svc) {
                svc->stop_pid = -1;
                on_stop_command_done(svc, status);
                /* The service may have finished while the command was still
                 * running, in which case its own reap already asked whether to
                 * quit and got "not yet". Ask again now that it is clear. */
                hs_supervisor_maybe_quit(sup);
                continue;
            }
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

        svc->pid = -1;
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
            after_stop(svc);
            continue;
        }
        ev = stop_event(svc, status);
        if (hs_state_apply(&svc->rt, ev, &st) != 0)
            hs_log(HS_LOG_ERR, "service %s: %s in state %s", svc->name,
                   "unexpected exit event", hs_state_name(svc->rt.state));
        after_stop(svc);
    }
}

int hs_supervisor_start(struct hs_supervisor *sup, struct hs_service *svc)
{
    int rc;

    if (!sup || !svc)
        return -EINVAL;
    if (sup->shutting_down)
        return -ESHUTDOWN;
    if (svc->rt.state == HS_SVC_STARTING || svc->rt.state == HS_SVC_STARTED)
        return 0;
    if (svc->rt.state == HS_SVC_STOPPING) {
        svc->start_pending = true;
        return -EBUSY;
    }
    hs_supervisor_disarm_restart(svc);

    rc = hs_state_apply(&svc->rt, HS_EV_START, NULL);
    if (rc != 0) {
        hs_log(HS_LOG_ERR, "service %s: cannot start from %s", svc->name,
               hs_state_name(svc->rt.state));
        return rc;
    }

    if (svc->cfg.kind == HS_UNIT_SOCKET ||
        svc->cfg.type == HS_SVC_TYPE_INTERNAL) {
        if (svc->cfg.kind == HS_UNIT_SOCKET) {
            rc = hs_socket_open(svc);
            if (rc != 0) {
                (void)hs_state_apply(&svc->rt, HS_EV_START_FAILED, NULL);
                after_stop(svc);
                return rc;
            }
        }
        (void)hs_state_apply(&svc->rt, HS_EV_STARTED, NULL);
        hs_supervisor_report_state(svc);
        hs_deps_notify(sup);
        hs_supervisor_maybe_quit(sup);
        return 0;
    }

    /* The readiness channel has to exist before the fork: its path is part of
     * the child's environment, and a service that starts without one would be
     * STARTING forever with nothing to be ready on. */
    if (svc->cfg.type == HS_SVC_TYPE_NOTIFY) {
        rc = hs_notify_open(svc);
        if (rc != 0) {
            hs_log_errno(HS_LOG_ERR, -rc, "service %s: no readiness socket",
                         svc->name);
            (void)hs_state_apply(&svc->rt, HS_EV_START_FAILED, NULL);
            after_stop(svc);
            return rc;
        }
    }
    {
        char notify_env[HS_NOTIFY_PATH_MAX + 32];
        const char *extra = NULL;
        int listen[HS_LISTEN_MAX];
        size_t nlisten;
        pid_t pid = -1;
        int capture = -1;

        nlisten = hs_socket_inherit(sup, svc->name, listen, HS_LISTEN_MAX);
        if (svc->notify_fd >= 0) {
            (void)snprintf(notify_env, sizeof(notify_env), "NOTIFY_SOCKET=%s",
                           svc->notify_path);
            extra = notify_env;
        }
        rc = hs_proc_spawn_fd(&svc->cfg, svc->name, &sup->env, extra, listen,
                              nlisten, &pid, &capture);
        if (rc != 0) {
            hs_notify_close(svc);
            (void)hs_state_apply(&svc->rt, HS_EV_START_FAILED, NULL);
            after_stop(svc);
            return rc;
        }
        svc->pid = pid;
        svc->started_ms = hs_clock_monotonic_msec();
        if (capture >= 0 && hs_capture_attach(svc, capture) != 0)
            hs_log(HS_LOG_WARN, "service %s: output is not captured", svc->name);
        if (svc->notify_fd >= 0 && hs_notify_watch(svc) != 0)
            hs_log(HS_LOG_WARN, "service %s: readiness channel not watched",
                   svc->name);
    }
    if (svc->cfg.type == HS_SVC_TYPE_SIMPLE)
        (void)hs_state_apply(&svc->rt, HS_EV_STARTED, NULL);
    /* oneshot stays STARTING until it exits by itself -- and that is the only
     * state a start deadline can catch. */
    if (svc->rt.state == HS_SVC_STARTING && svc->cfg.start_timeout_ms > 0)
        hs_service_deadline_start(svc);
    hs_supervisor_report_state(svc);
    hs_deps_notify(sup);
    hs_supervisor_maybe_quit(sup);
    return 0;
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
    if (kill(svc->pid, SIGTERM) != 0 && errno != ESRCH)
        hs_log_errno(HS_LOG_WARN, errno, "service %s: SIGTERM failed", svc->name);
    hs_service_deadline_stop(svc);
}

int hs_supervisor_stop(struct hs_supervisor *sup, struct hs_service *svc)
{
    if (!sup || !svc)
        return -EINVAL;
    /* Hard dependents go down first: they must not outlive what they need. */
    hs_supervisor_stop_dependents(sup, svc);
    svc->start_pending = false;
    svc->waiting_deps = false;
    hs_supervisor_disarm_restart(svc);
    /* An explicit stop clears the restart history: the next failure starts
     * counting from zero, or a service stopped by hand would never restart. */
    svc->rt.restarts = 0;

    if (svc->rt.state == HS_SVC_STOPPED)
        return 0;

    if (hs_state_apply(&svc->rt, HS_EV_STOP, NULL) != 0)
        return -EPERM;

    if (hs_socket_unit_stop(svc))
        return 0;

    if (svc->pid <= 0) {
        /* Nothing was spawned (internal, or a start that failed early). */
        (void)hs_state_apply(&svc->rt, HS_EV_STOPPED, NULL);
        hs_supervisor_report_state(svc);
        hs_supervisor_maybe_quit(sup);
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
