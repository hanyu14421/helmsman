/*
 * Type=forking: the unit is a daemon the program handed off to.
 *
 * Every other type names its process by the fork that made it -- the child the
 * manager spawned is the unit. A forking program does the opposite: the process
 * the manager spawned exits on purpose and the real work continues in a
 * descendant. "It forked" is therefore not "it is up", and the launcher's exit
 * is not the unit's exit.
 *
 * The question a start has to answer is only ever one: *which process is the
 * unit now?* A pid file is the program's answer, and a pid is a name the kernel
 * reuses, so the file is not believed on its own. Three things are checked, and
 * each has its own answer:
 *
 *   - the file exists           -> no: keep asking until the start budget ends
 *   - it names a running pid    -> no: the start failed, and says which way
 *   - that pid began no earlier -> no: it is a stranger (a pid file from a
 *     than this start began           previous boot, or a pid handed out again)
 *
 * Only then is the pid adopted, and the start time recorded with it: from here
 * on the same number with a different start time is a different process, and a
 * stop that meets one is not allowed to signal it (docs/DESIGN.md 10.0.10).
 */
#include "supervisor-internal.h"

#include "helmsman/clock.h"
#include "helmsman/file.h"
#include "helmsman/log.h"
#include "helmsman/proc.h"
#include "helmsman/service.h"
#include "helmsman/supervise.h"

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static void fail_start(struct hs_service *svc, const char *detail);
static void look(struct hs_service *svc);
static void on_retry(struct hs_loop *loop, void *user);

/* How often the pid file is looked at again while a start waits for it. Short
 * enough to be invisible next to a start, long enough not to spin: a daemon
 * that writes its pid immediately is adopted on the first look, and one that
 * takes a second costs fifty reads of a small file, not a busy loop. */
#define HS_PIDFILE_RETRY_MS 20u

/* A pid file that is longer than this is not a pid file. Bounded so a unit can
 * point PIDFile= at /dev/zero without the manager reading forever. */
#define HS_PIDFILE_MAX 64u

/* The largest pid Linux can hand out: /proc/sys/kernel/pid_max defaults to
 * 4194304 (1<<22). Anything above is a number no process can have. */
#define HS_PID_MAX_VALUE 4194304l

/*
 * Read a pid out of `path`.
 *
 * Returns 0 and *out; -ENOENT, -EACCES or -EAGAIN when the answer is not in
 * yet (no file, not readable yet, or created and still empty) -- all three are
 * a start that may keep waiting; or -EINVAL when the file is there and does not
 * hold one usable pid, which is not a race and must not be waited out: a file
 * with "abc" in it will still say "abc" in twenty milliseconds.
 */
int hs_forking_read_pid(const char *path, pid_t *out)
{
    char *buf;
    char *p;
    char *end;
    long v;
    size_t len = 0;

    buf = hs_file_read(path, HS_PIDFILE_MAX, &len);
    if (!buf)
        return -errno;
    p = buf;
    while (*p == ' ' || *p == '\t' || *p == '\n')
        p++;
    if (*p == '\0') {
        /* The file exists and holds nothing: a daemon that creates its pid
         * file and truncates it before writing is a moment away from an
         * answer, not wrong. The same answer as "no file yet". */
        free(buf);
        return -EAGAIN;
    }
    errno = 0;
    v = strtol(p, &end, 10);
    if (end == p || errno != 0 || v <= 0 || v > HS_PID_MAX_VALUE) {
        free(buf);
        return -EINVAL;
    }
    /* Nothing but whitespace may follow: a file with two numbers is a file
     * that means something else, and picking the first would be guessing. */
    for (p = end; *p; p++) {
        if (*p != ' ' && *p != '\t' && *p != '\n' && *p != '\r') {
            free(buf);
            return -EINVAL;
        }
    }
    free(buf);
    *out = (pid_t)v;
    return 0;
}

/*
 * Is this pid the process this start produced?
 *
 * The launcher's own start time is the bound: the daemon is forked by the
 * launcher, so it cannot have begun before it. Both numbers come from field 22
 * of /proc/<pid>/stat, so they are the same clock measured the same way and no
 * tolerance is needed -- a pid that began even one tick before the launcher is
 * a process that was already running when this start began, which is exactly
 * the two cases that matter: a pid file left by an earlier generation, and a
 * number the kernel has given to somebody else.
 *
 * Equality is allowed on purpose: a daemon forked inside the launcher's own
 * tick is still the launcher's child. On a fast machine the *manager* can
 * share that tick with the launcher, which would make it indistinguishable
 * from the daemon by time alone -- so it is excluded by name, below.
 */
static enum hs_forking_pid pid_verdict(const struct hs_service *svc, pid_t pid,
                                       unsigned long long *ticks_out)
{
    unsigned long long ticks = 0;

    if (hs_proc_start_ticks(pid, &ticks) != 0)
        return HS_FORKING_PID_GONE;
    if (ticks_out)
        *ticks_out = ticks;
    if (svc->start_ticks == 0)
        return HS_FORKING_PID_MAIN; /* the launcher's time was not readable */
    return ticks < svc->start_ticks ? HS_FORKING_PID_OTHER
                                    : HS_FORKING_PID_MAIN;
}

/* The stop clock is not a start clock: from here on the number must name the
 * very same process, so the comparison is exact. */
enum hs_forking_pid hs_forking_check_main(const struct hs_service *svc)
{
    unsigned long long ticks = 0;

    if (!svc || svc->pid <= 0)
        return HS_FORKING_PID_GONE;
    if (svc->main_start_ticks == 0)
        return HS_FORKING_PID_MAIN; /* never verified: nothing to compare */
    if (hs_proc_start_ticks(svc->pid, &ticks) != 0)
        return HS_FORKING_PID_GONE;
    return ticks == svc->main_start_ticks ? HS_FORKING_PID_MAIN
                                          : HS_FORKING_PID_OTHER;
}

static void cancel_retry(struct hs_service *svc)
{
    if (svc->pidfile_timer) {
        hs_loop_timer_del(svc->pidfile_timer);
        svc->pidfile_timer = NULL;
    }
}

/* Ask again in HS_PIDFILE_RETRY_MS, or fail the start when even that cannot be
 * arranged: a wait with no clock is a unit stuck in STARTING forever. */
static void arm_retry(struct hs_service *svc)
{
    int rc = hs_loop_timer_add(svc->sup->loop,
                               hs_clock_monotonic_msec() + HS_PIDFILE_RETRY_MS,
                               on_retry, svc, &svc->pidfile_timer);

    if (rc != 0) {
        svc->pidfile_timer = NULL;
        fail_start(svc, "the wait for the pid file could not be armed");
    }
}

/* Forget this generation's identity: the next start has its own. */
void hs_forking_forget(struct hs_service *svc)
{
    if (!svc)
        return;
    cancel_retry(svc);
    svc->main_start_ticks = 0;
}

/* The start is over without a daemon. The reason is recorded before the state
 * moves, so the status a client reads names what actually went wrong.
 *
 * A start that runs out of budget is not this function's business: the start
 * deadline is one clock with one reaction (deadlines.c), and a second one here
 * would be a second place that decides what "timed out" means. Everything that
 * lands here failed for a reason the manager read. */
static void fail_start(struct hs_service *svc, const char *detail)
{
    cancel_retry(svc);
    /* Whatever the detail, the log line carries it: the reason enum is a
     * published word and cannot grow a case per kind of bad file. */
    hs_log(HS_LOG_ERR, "service %s: %s", svc->name, detail);
    (void)hs_state_apply(&svc->rt, HS_EV_START_ABORTED, NULL);
    hs_service_after_stop(svc);
}

/* The daemon answered: make it the unit. */
static void adopt(struct hs_service *svc, pid_t pid, unsigned long long ticks)
{
    cancel_retry(svc);
    svc->pid = pid;
    svc->main_start_ticks = ticks;
    /* A fresh generation: the clock that drives RestartLimit= counts from the
     * moment the daemon took over, not from the launcher's fork. */
    svc->started_ms = hs_clock_monotonic_msec();
    if (hs_state_apply(&svc->rt, HS_EV_STARTED, NULL) != 0) {
        /* A stop arrived while the pid file was being read: the adoption is
         * still recorded, so the stop has a process to end -- the state just
         * cannot move, and the stop's own path will do it. */
        hs_log(HS_LOG_NOTICE,
               "service %s: daemon %ld took over while %s", svc->name,
               (long)pid, hs_state_name(svc->rt.state));
        return;
    }
    hs_log(HS_LOG_NOTICE, "service %s: daemon %ld took over (%s)", svc->name,
           (long)pid, svc->cfg.pid_file);
    hs_service_deadline_clear(svc);
    if (hs_start_post_begin(svc) < 0)
        hs_start_post_fail(svc, NULL);
    (void)hs_service_watchdog_arm(svc);
    hs_supervisor_report_state(svc);
    hs_deps_notify(svc->sup);
    hs_supervisor_maybe_quit(svc->sup);
}

/*
 * One look at the pid file: adopt, fail, or leave the start as it is so the
 * caller can arrange another look.
 */
static void look(struct hs_service *svc)
{
    char detail[HS_SERVICE_NAME_MAX + 160];
    unsigned long long ticks = 0;
    pid_t pid = -1;
    int rc;

    if (!svc->cfg.pid_file || !svc->cfg.pid_file[0]) {
        /* The loader refuses this, so reaching it means a config built in
         * code: say why the start cannot be decided rather than waiting out a
         * budget on a path that does not exist. */
        fail_start(svc,
                   "Type=forking has no PIDFile=: there is no way to name the "
                   "daemon this start produced");
        return;
    }
    rc = hs_forking_read_pid(svc->cfg.pid_file, &pid);
    if (rc == -ENOENT || rc == -EACCES || rc == -EAGAIN) {
        /* Not written yet, or not readable yet. Both can change while the
         * start budget lasts, so the answer is "ask again", never "failed" --
         * a daemon that writes the file through a helper that runs a moment
         * later is early, not broken. */
        return;
    }
    if (rc != 0) {
        (void)snprintf(detail, sizeof(detail),
                       "PIDFile= %s does not hold a pid", svc->cfg.pid_file);
        fail_start(svc, detail);
        return;
    }
    if (pid == getpid()) {
        /* The one process a service is never allowed to be. Time cannot say
         * so on a fast machine -- see the note on pid_verdict() -- and the
         * consequence of getting it wrong is a stop that signals the manager
         * itself. */
        (void)snprintf(detail, sizeof(detail),
                       "PIDFile= %s names pid %ld, which is this manager: the "
                       "unit is not the process supervising it",
                       svc->cfg.pid_file, (long)pid);
        fail_start(svc, detail);
        return;
    }
    switch (pid_verdict(svc, pid, &ticks)) {
    case HS_FORKING_PID_GONE:
        (void)snprintf(detail, sizeof(detail),
                       "PIDFile= %s names pid %ld, which is not running: the "
                       "daemon it describes ended before the start could take "
                       "it over",
                       svc->cfg.pid_file, (long)pid);
        fail_start(svc, detail);
        return;
    case HS_FORKING_PID_OTHER:
        (void)snprintf(detail, sizeof(detail),
                       "PIDFile= %s names pid %ld, which began before this "
                       "start did: a file left from an earlier generation, or "
                       "a pid the kernel has given to another process",
                       svc->cfg.pid_file, (long)pid);
        fail_start(svc, detail);
        return;
    case HS_FORKING_PID_MAIN:
        adopt(svc, pid, ticks);
        return;
    }
}

static void on_retry(struct hs_loop *loop, void *user)
{
    struct hs_service *svc = user;

    (void)loop;
    cancel_retry(svc);
    if (svc->rt.state != HS_SVC_STARTING)
        return; /* stopped or timed out while waiting; nothing to adopt */
    look(svc);
    if (svc->rt.state == HS_SVC_STARTING && !svc->pidfile_timer)
        arm_retry(svc);
}

/*
 * The launcher is gone. Returns true when this exit was the launcher's and has
 * been answered here; false when it is an ordinary exit that the reap path
 * must read -- a forking unit that is already STARTED (this is the daemon
 * itself), or one that is stopping.
 */
bool hs_forking_launcher_exit(struct hs_service *svc, int status)
{
    struct hs_svc_status st = { -1, 0 };

    if (!svc || svc->cfg.type != HS_SVC_TYPE_FORKING)
        return false;
    if (svc->rt.state != HS_SVC_STARTING)
        return false;
    svc->pid = -1;
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        /* The program said it started a daemon and then fell over: there is
         * no pid to look for, and no honest way to call this a start. */
        if (WIFEXITED(status))
            st.exit_code = WEXITSTATUS(status);
        else if (WIFSIGNALED(status))
            st.term_signal = WTERMSIG(status);
        hs_log(HS_LOG_ERR,
               "service %s: the launcher ended (exit %d, signal %d) without "
               "handing over a daemon",
               svc->name, st.exit_code, st.term_signal);
        (void)hs_state_apply(&svc->rt, HS_EV_EXIT, &st);
        hs_service_after_stop(svc);
        return true;
    }
    look(svc);
    if (svc->rt.state == HS_SVC_STARTING && !svc->pidfile_timer)
        arm_retry(svc);
    return true;
}

/*
 * A stop arrived before a daemon was adopted: the launcher is gone (or dying)
 * and the pid file may already name the daemon that was meant to be adopted.
 * Take it if it verifies, so the stop has something to end; if it does not,
 * the ordinary "nothing is running" path is the right one -- a stranger must
 * not be signalled on the way out.
 */
void hs_forking_stop_before_adopt(struct hs_service *svc)
{
    unsigned long long ticks = 0;
    pid_t pid = -1;

    if (!svc || svc->cfg.type != HS_SVC_TYPE_FORKING || svc->pid > 0)
        return;
    cancel_retry(svc);
    if (!svc->cfg.pid_file || hs_forking_read_pid(svc->cfg.pid_file, &pid) != 0)
        return;
    if (pid == getpid()) {
        hs_log(HS_LOG_NOTICE,
               "service %s: the pid in %s is this manager; the stop will not "
               "signal it",
               svc->name, svc->cfg.pid_file);
        return;
    }
    if (pid_verdict(svc, pid, &ticks) != HS_FORKING_PID_MAIN) {
        hs_log(HS_LOG_NOTICE,
               "service %s: the pid in %s is not this start's daemon; the stop "
               "will not signal it",
               svc->name, svc->cfg.pid_file);
        return;
    }
    svc->pid = pid;
    svc->main_start_ticks = ticks;
}

/*
 * A stop is about to signal svc->pid. For a forking unit that number was taken
 * from a file the process wrote, so before anything is sent it has to still be
 * the process that wrote it: the kernel hands pids out again, and a service
 * that died a moment ago is the one case where the number is a lie.
 *
 * Returns true when the stop is already finished -- the main process is gone,
 * or the number now belongs to somebody else -- and the caller must not signal
 * anything. A stop is not allowed to hang on a process that no longer exists,
 * and it is not allowed to send SIGTERM to a stranger.
 */
bool hs_forking_stop_if_gone(struct hs_service *svc)
{
    enum hs_forking_pid v;

    if (!svc || svc->cfg.type != HS_SVC_TYPE_FORKING || svc->pid <= 0)
        return false;
    v = hs_forking_check_main(svc);
    if (v == HS_FORKING_PID_MAIN)
        return false;
    hs_log(HS_LOG_NOTICE,
           "service %s: pid %ld is %s; the stop does not signal it", svc->name,
           (long)svc->pid,
           v == HS_FORKING_PID_GONE
               ? "gone (its daemon ended without a reap this manager saw)"
               : "another process now (the daemon ended and the kernel reused "
                 "the number)");
    /* The number named the unit a moment ago and names nobody now: the stop
     * is what was being asked for, so the record is a request that is done. */
    svc->pid = -1;
    (void)hs_state_apply(&svc->rt, HS_EV_STOPPED, NULL);
    hs_service_after_stop(svc);
    return true;
}
