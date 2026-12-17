/*
 * The two clocks a service runs on.
 *
 * A service has exactly two budgets that can run out, and both end the same
 * way: the supervisor stops waiting and does the thing itself. The start
 * budget covers a service that has not finished starting -- a oneshot still
 * running, or a preparation command that never returned; the stop budget
 * belongs to a process that has not left.
 *
 * They share one handle per service but not the same callback, and that is
 * the reason arm() never re-arms: hs_loop_timer_rearm() changes the deadline
 * and keeps whoever was attached to the handle. A service that is stopped
 * while its start budget is still armed would then have its stop timeout
 * delivered to on_start_deadline(), which sees a state that is no longer
 * STARTING and returns -- leaving an ignored stop signal in STOPPING forever.
 *
 * Kept out of supervise.c because both reactions are policies with numbers in
 * them, and a policy that lives next to the state machine reads like part of
 * it.
 */
#include "helmsman/compat.h"
#include "helmsman/clock.h"
#include "helmsman/kill-mode.h"
#include "helmsman/loop.h"
#include "helmsman/log.h"
#include "helmsman/service.h"

#include <errno.h>
#include <signal.h>

#include "supervisor-internal.h"

static void on_stop_deadline(struct hs_loop *loop, void *user);
static void on_start_deadline(struct hs_loop *loop, void *user);
static void on_stop_post_deadline(struct hs_loop *loop, void *user);

/* A fresh timer every time: the handler is part of what is being armed, and
 * re-arming would keep the old one. The allocation is the price of not having
 * two clocks that can silently swap their reactions. */
static void arm(struct hs_service *svc, uint64_t delay_ms,
                hs_loop_timer_handler handler)
{
    uint64_t deadline = hs_clock_monotonic_msec() + delay_ms;

    hs_service_deadline_clear(svc);
    if (hs_loop_timer_add(svc->sup->loop, deadline, handler, svc,
                          &svc->deadline) != 0)
        svc->deadline = NULL;
}

void hs_service_deadline_clear(struct hs_service *svc)
{
    if (!svc->deadline)
        return;
    hs_loop_timer_del(svc->deadline);
    svc->deadline = NULL;
}

/* What is left of the stop budget. The clock starts when the stop does and the
 * steps inside it -- RunStop=, then the stop-signal wait -- draw on the same
 * number; a step that finishes early leaves the rest to the next one, and a
 * step that spends it all leaves nothing. 0 means "no deadline", and returning
 * 0 for an exhausted budget is the same instruction: kill now. */
uint64_t hs_service_stop_left_ms(const struct hs_service *svc)
{
    uint64_t total = svc->cfg.stop_timeout_ms;
    uint64_t now = hs_clock_monotonic_msec();
    uint64_t spent;

    if (total == 0)
        return 0;
    spent = svc->stop_started_ms && now > svc->stop_started_ms
                ? now - svc->stop_started_ms
                : 0;
    return spent >= total ? 1 : total - spent;
}

void hs_service_deadline_stop(struct hs_service *svc)
{
    if (svc->cfg.stop_timeout_ms == 0)
        return; /* 0 is "no deadline", not "immediately" */
    arm(svc, hs_service_stop_left_ms(svc), on_stop_deadline);
}

void hs_service_deadline_stop_post(struct hs_service *svc)
{
    uint64_t ms = svc->stop_post_budget_ms;

    if (svc->cfg.stop_timeout_ms == 0)
        return;
    /* The cleanup is the last step in the same window, not a window of its
     * own: what RunStop= and the stop-signal wait did not spend is what it
     * gets.
     * systemd's TimeoutStopSec= covers deactivating as a whole; a cleanup that
     * hangs is the unit still not gone, so it must fit in the same number. */
    arm(svc, ms ? ms : hs_service_stop_left_ms(svc), on_stop_post_deadline);
}

void hs_service_deadline_kill_wait(struct hs_service *svc)
{
    arm(svc, HS_STOP_KILL_WAIT_MS, on_stop_deadline);
}

/* Only a oneshot and a forking unit's wait for its pid file are ever still
 * STARTING when this can fire: a simple service is STARTED as soon as it is
 * forked, so it has no start to time out. A oneshot that has not finished in
 * the time its own unit allowed is a service that will never finish, and it is
 * holding the boot.
 *
 * The budget belongs to the state, not to the shape: every service that is
 * STARTING has one, whether it is waiting for an exit, for READY=1, for a pid
 * file, or for its own RunAfter= commands to finish. So the clock is armed at
 * one place, from one number, and `TimeoutStartSec=0` means the same thing for
 * all of them: no deadline at all.
 *
 * That is why the field is tri-state. "Not written" is not the same answer as
 * "written as 0", and the difference used to be papered over by special-casing
 * Ready=pid here -- which made one shape keep a deadline its author had just
 * removed. HS_START_TIMEOUT_UNSET is the third value; 90s is systemd's default
 * budget, so a unit that said nothing gets what it would have got there
 * (DESIGN 10.0.10). */
#define HS_DEFAULT_START_BUDGET_MS 90000u

uint64_t hs_service_start_budget_ms(const struct hs_service *svc)
{
    if (svc->cfg.start_timeout_ms == HS_START_TIMEOUT_UNSET)
        return HS_DEFAULT_START_BUDGET_MS;
    return svc->cfg.start_timeout_ms; /* 0 is "no deadline", not "immediately" */
}

void hs_service_deadline_start(struct hs_service *svc)
{
    uint64_t ms = hs_service_start_budget_ms(svc);

    if (ms == 0)
        return;
    arm(svc, ms, on_start_deadline);
}

/* The oneshot's own process has finished and its start-up commands are now
 * what the start is waiting for: they run inside the same budget, not on a new
 * one. `left_ms` is what remains of it (at least a tick). */
void hs_service_deadline_start_left(struct hs_service *svc, uint64_t left_ms)
{
    arm(svc, left_ms ? left_ms : 1, on_start_deadline);
}

/* The start budget ran out. The record goes down before the kill: the state
 * machine has to have an answer for the exit that is about to arrive, and
 * "timed out" is the honest one. SIGKILL rather than SIGTERM because the
 * budget that just expired was the one configured for it -- another grace
 * period would be a second timeout nobody wrote down. */
static void on_start_deadline(struct hs_loop *loop, void *user)
{
    struct hs_service *svc = user;

    (void)loop;
    hs_service_deadline_clear(svc);
    if (svc->rt.state != HS_SVC_STARTING)
        return;
    hs_log(HS_LOG_WARN, "service %s: still starting after %llu ms, ending it",
           svc->name,
           (unsigned long long)hs_service_start_budget_ms(svc));
    (void)hs_state_apply(&svc->rt, HS_EV_START_TIMEOUT, NULL);
    if (svc->pid > 0) {
        /* Whatever the kill answers, the next exit of this pid is the one we
         * just ordered: "already gone" arrives as a reap too. */
        svc->start_timeout_reap = true;
        if (hs_service_send_stop_signal(svc, SIGKILL, true) != 0)
            hs_log_errno(HS_LOG_WARN, errno, "service %s: SIGKILL failed",
                         svc->name);
    } else if (svc->pre_pid > 0) {
        /* The budget ran out inside RunBefore=: there is no service to
         * kill yet, and the preparation command is the one holding the
         * start. Killing it lets the reap report the real reason. */
        svc->start_timeout_reap = true;
        if (kill(svc->pre_pid, SIGKILL) != 0 && errno != ESRCH)
            hs_log_errno(HS_LOG_WARN, errno,
                         "service %s: SIGKILL of RunBefore failed",
                         svc->name);
    } else if (svc->pidfile_timer) {
        /* Ready=pid, and the launcher is long gone: what the start is still
         * waiting for is a pid file that has not appeared. There is no process
         * to kill -- the daemon was never named, or never existed -- so the
         * only work left is to settle the unit: restart policy, dependents,
         * and the record that says "timed out". */
        hs_log(HS_LOG_WARN,
               "service %s: no pid in %s after %llu ms", svc->name,
               svc->cfg.pid_file, (unsigned long long)hs_service_start_budget_ms(svc));
        hs_forking_forget(svc);
        hs_service_after_stop(svc);
    } else if (svc->start_post_pid > 0) {
        /* A oneshot whose own process already finished: the only thing still
         * holding the start is an RunAfter= command. Without this branch
         * nothing is killed and the command outlives the timeout -- and its
         * exit would then try to apply EXIT to an already-stopped unit.
         * The list is marked spent and the tail waits for the reap to report
         * the real reason, exactly like RunBefore=. */
        hs_log(HS_LOG_WARN,
               "service %s: RunAfter still running after %llu ms, "
               "killing it",
               svc->name, (unsigned long long)svc->cfg.start_timeout_ms);
        svc->start_post_abandoned = true;
        svc->start_post_timeout = true;
        svc->start_post_done = svc->cfg.exec_start_post.len;
        if (kill(svc->start_post_pid, SIGKILL) != 0 && errno != ESRCH)
            hs_log_errno(HS_LOG_WARN, errno,
                         "service %s: SIGKILL of RunAfter failed",
                         svc->name);
    }
}

/* The cleanup after a stop has its own budget: it is the same number
 * (TimeoutStopSec=) because that is the one the author wrote for "how long may
 * this unit take to go away", and a cleanup command that hangs is that unit not
 * going away. Without it a single stuck RunStopPost= keeps the manager from
 * ever reaching "settled" -- the machine would not power off because a script
 * nobody is waiting for never returned. */
static void on_stop_post_deadline(struct hs_loop *loop, void *user)
{
    struct hs_service *svc = user;

    (void)loop;
    hs_service_deadline_clear(svc);
    if (svc->stop_post_pid <= 0)
        return;
    hs_log(HS_LOG_WARN,
           "service %s: RunStopPost still running after %llu ms, killing it",
           svc->name, (unsigned long long)svc->cfg.stop_timeout_ms);
    svc->stop_post_abandoned = true;
    svc->stop_post_done = svc->cfg.exec_stop_post.len;
    if (kill(svc->stop_post_pid, SIGKILL) != 0 && errno != ESRCH)
        hs_log_errno(HS_LOG_WARN, errno,
                     "service %s: cannot end its RunStopPost", svc->name);
}

static void on_stop_deadline(struct hs_loop *loop, void *user)
{
    struct hs_service *svc = user;

    (void)loop;
    /* Fired: the handle stays valid but unarmed; drop it so the next arm
     * creates a fresh one. */
    hs_service_deadline_clear(svc);
    if (svc->rt.state != HS_SVC_STOPPING)
        return;
    if (svc->stop_pid > 0) {
        /* RunStop= is a shutdown step, not a hostage situation. Its budget is
         * the same stop timeout; when it runs out the command dies, the
         * service gets its stop signal anyway, and the stop proceeds. */
        hs_log(HS_LOG_WARN,
               "service %s: RunStop still running after %llu ms, killing it",
               svc->name, (unsigned long long)svc->cfg.stop_timeout_ms);
        (void)kill(svc->stop_pid, SIGKILL);
        if (svc->pid > 0) {
            int rc = hs_service_send_stop_signal(svc, svc->cfg.kill_signal,
                                                 false);

            if (rc < 0)
                hs_log_errno(HS_LOG_WARN, -rc, "service %s: %s failed",
                             svc->name,
                             hs_signal_name(svc->cfg.kill_signal));
            /* The command just ate the budget; the process gets what is left
             * of it, which is usually nothing -- and "nothing" is SIGKILL,
             * not a second copy of the number the author wrote. */
            hs_service_deadline_stop(svc);
            return;
        }
        /* No process of its own: a Stay= unit whose RunStop= just
         * ran out of budget. Nothing is left to signal and nothing will ever
         * reap this stop -- closing the record here is the only way out of
         * STOPPING. */
        (void)hs_state_apply(&svc->rt, HS_EV_STOP_TIMEOUT, NULL);
        hs_service_after_stop(svc);
        return;
    }
    if (svc->rt.stop_cause != HS_STOP_CAUSE_ESCALATED &&
        svc->rt.stop_cause != HS_STOP_CAUSE_KILLED) {
        hs_log(HS_LOG_WARN, "service %s: ignored %s for %llu ms, killing",
               svc->name, hs_signal_name(svc->cfg.kill_signal),
               (unsigned long long)svc->cfg.stop_timeout_ms);
        if (svc->pid > 0)
            (void)hs_service_send_stop_signal(svc, SIGKILL, true);
        (void)hs_state_apply(&svc->rt, HS_EV_STOP_TIMEOUT, NULL);
        hs_service_deadline_kill_wait(svc);
        return;
    }
    /* SIGKILL has been sent and the child still is not reaped. Something is
     * very wrong with the kernel or with us; say so instead of hanging mute. */
    hs_log(HS_LOG_ERR, "service %s: child %ld still present %u ms after SIGKILL",
           svc->name, (long)svc->pid, HS_STOP_KILL_WAIT_MS);
}
