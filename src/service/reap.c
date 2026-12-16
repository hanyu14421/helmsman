/*
 * What a child's exit means.
 *
 * The supervisor registers one signalfd reader, and this is it: reaping every
 * child it owns, and reading each status into one of the state machine's two
 * "it is gone" events. It lives apart from the state machine because the
 * question it answers -- "what did this exit do?" -- is not a transition; it
 * is the interpretation the transition is built on.
 */
#include "supervisor-internal.h"

#include "helmsman/clock.h"
#include "helmsman/log.h"
#include "helmsman/unit.h"

#include <signal.h>
#include <unistd.h>

#include <sys/signalfd.h>
#include <sys/wait.h>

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

void hs_service_on_reap(struct hs_loop *loop, int fd, uint32_t events,
                        void *user)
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
            /* An adopted process: a service's descendant whose own parent is
             * gone, reparented to us because PID 1 -- or a subreaper -- runs
             * this manager. It is not any unit's main process, so it cannot
             * move a state machine, but its status is still the only record
             * that it ended: a helper that died of SIGSEGV is exactly what
             * someone reading the log wants to find. A warning per helper
             * would make every daemonizing service look broken, so the line
             * says what it is and says it once, at NOTICE. */
            hs_log(HS_LOG_NOTICE,
                   "adopted process %ld ended (exit %d, signal %d), not the "
                   "main process of any unit",
                   (long)pid,
                   WIFEXITED(status) ? WEXITSTATUS(status) : -1,
                   WIFSIGNALED(status) ? WTERMSIG(status) : 0);
            continue;
        }
        if (WIFEXITED(status))
            st.exit_code = WEXITSTATUS(status);
        else if (WIFSIGNALED(status))
            st.term_signal = WTERMSIG(status);
        else
            st.exit_code = -1;
        /* Type=forking: the process that exited may be the launcher, not the
         * unit. Its exit is answered there -- the pid file decides -- and the
         * status sets below must not read it as the unit's own end. */
        if (hs_forking_launcher_exit(svc, status))
            continue;
        /* The two configured sets, read from the raw status before anything
         * is rewritten. RestartPreventExitStatus= names the end this
         * generation just had; SuccessExitStatus= may turn a nonzero exit
         * into "exited 0" for the rest of the machine, because every later
         * question -- failed? restart on failure? oneshot done? -- is the
         * same question. */
        svc->rt.restart_prevented =
            hs_unit_status_prevents_restart(&svc->cfg, status);
        /* Both sets are read here, from the raw status, and both survive the
         * clean rewrite below: SuccessExitStatus= may turn the end into
         * "exited 0", but the two restart sets are about what the unit asked
         * for, not about what the exit now reads as. */
        svc->rt.restart_forced = hs_unit_status_forces_restart(&svc->cfg,
                                                               status);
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
