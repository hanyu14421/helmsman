/*
 * Ready=pid: the unit is a daemon the program handed off to.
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
#include "helmsman/log.h"
#include "helmsman/proc.h"
#include "helmsman/service.h"
#include "helmsman/supervise.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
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
 * Read the pid file, and only a pid file.
 *
 * Two rules meet here. The read is bounded, so a unit can point PIDFile= at
 * /dev/zero without the manager reading forever. And the read must not be able
 * to wait: open(2) on a FIFO blocks until somebody opens the other end, and
 * this runs on the manager's single event loop -- a wait here is the whole
 * system waiting, with SIGTERM in a signalfd and no EINTR to break it. So the
 * open is non-blocking, fstat refuses every object that is not a regular file
 * (a FIFO, a directory, a character device, a socket), and only then is a
 * regular file read.
 *
 * Returns a buffer of at most `max` bytes, or NULL with errno set: ENOENT,
 * EACCES, EAGAIN for "no answer yet", ENOTSUP for "not a file", EFBIG for
 * "longer than a pid file", and the rest as open/read/fstat answered.
 */
static char *read_regular(const char *path, size_t max, size_t *len)
{
    struct stat st;
    char *buf;
    ssize_t n;
    int fd;
    int saved;

    fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0)
        return NULL;
    if (fstat(fd, &st) != 0) {
        saved = errno;
        (void)close(fd);
        errno = saved;
        return NULL;
    }
    if (!S_ISREG(st.st_mode)) {
        (void)close(fd);
        errno = ENOTSUP;
        return NULL;
    }
    buf = malloc(max + 1);
    if (!buf) {
        (void)close(fd);
        errno = ENOMEM;
        return NULL;
    }
    do
        n = read(fd, buf, max + 1);
    while (n < 0 && errno == EINTR);
    saved = errno;
    (void)close(fd);
    if (n < 0) {
        free(buf);
        errno = saved;
        return NULL;
    }
    if ((size_t)n > max) {
        free(buf);
        errno = EFBIG;
        return NULL;
    }
    buf[n] = '\0';
    *len = (size_t)n;
    return buf;
}

/*
 * Read a pid out of `path`.
 *
 * Returns 0 and *out; -ENOENT, -EACCES or -EAGAIN when the answer is not in
 * yet (no file, not readable yet, or created and still empty) -- all three are
 * a start that may keep waiting; -EINVAL when the file is there and does not
 * hold one usable pid, which is not a race and must not be waited out: a file
 * with "abc" in it will still say "abc" in twenty milliseconds; or -ENOTSUP
 * when the path is not a regular file, which no amount of waiting changes
 * either and which the manager must not open in a way that can block.
 */
int hs_forking_read_pid(const char *path, pid_t *out)
{
    char *buf;
    char *p;
    char *end;
    long v;
    size_t len = 0;

    buf = read_regular(path, HS_PIDFILE_MAX, &len);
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
 * from the daemon by time alone -- so it is excluded by name in look().
 *
 * Zero launcher ticks is not "anything goes". A start that cannot read its own
 * start time has nothing to bind a pid file to, and the two processes it would
 * then be unable to tell apart are exactly the ones this check exists for. So
 * zero is UNBOUND: the start refuses and says /proc is what is missing. Kept
 * pure so both answers can be tested without a manager.
 */
enum hs_forking_pid hs_forking_bind(unsigned long long launcher_ticks,
                                    unsigned long long pid_ticks)
{
    if (launcher_ticks == 0)
        return HS_FORKING_PID_UNBOUND;
    return pid_ticks < launcher_ticks ? HS_FORKING_PID_OTHER
                                      : HS_FORKING_PID_MAIN;
}

/*
 * Is this process already some other unit's daemon?
 *
 * "Which process is this unit" is only half of identity; the other half is that
 * one process is one unit. Two units naming one pid file is a configuration
 * that would otherwise be adopted twice -- and both units would then hold the
 * same number, so either stop ends a process the other one believes is its
 * own. The comparison is the pair (pid, start ticks), because that pair is what
 * tells one process from another, and because the same number with a different
 * start time is a different process that may legitimately belong to a unit.
 *
 * Time alone cannot see this one: two launchers started a few milliseconds
 * apart share a tick, and equality of ticks is allowed on purpose (a daemon
 * forked inside its launcher's tick is still its child). Ownership is not a
 * question about time, so it is answered by looking at the other units.
 */
static const struct hs_service *adopted_elsewhere(const struct hs_service *svc,
                                                  pid_t pid,
                                                  unsigned long long ticks)
{
    size_t i;
    size_t n = hs_supervisor_service_count(svc->sup);

    for (i = 0; i < n; i++) {
        const struct hs_service *o = hs_supervisor_service_at(svc->sup, i);

        if (!o || o == svc)
            continue;
        if (o->pid != pid)
            continue;
        /* A unit whose main process the manager forked itself -- simple,
         * oneshot, notify -- never records a start time for it, because there
         * is nothing to record. Its number is therefore the whole identity,
         * and asking for a second number would make exactly those units
         * invisible to this question: the file's pid would fall through to the
         * clock, and a forking unit would adopt a simple unit's main process.
         * Where a number exists, both must match. */
        if (o->main_start_ticks != 0 && o->main_start_ticks != ticks)
            continue;
        /* Stopping counts: the signal has been sent and the process may still
         * be there, so a start that adopts it has adopted a process on its way
         * out -- and the stop that ends that unit would signal it too. */
        if (o->rt.state == HS_SVC_STARTED || o->rt.state == HS_SVC_STARTING ||
            o->rt.state == HS_SVC_STOPPING)
            return o;
    }
    return NULL;
}

/*
 * What the file's pid turns out to be: every question about it, asked in one
 * place and in one order, so that a given mistake always gets one answer.
 *
 * The order is what makes the answer deterministic. "This manager" comes first
 * because it is a fact about the number alone, and because it is the one answer
 * whose price is a stop that signals the supervisor. "Not running" comes next:
 * a number without a process is not evidence of anything. "Another unit's
 * daemon" comes before the start-time
 * bound because it is the more specific fact and the one a shared PIDFile=
 * produces: on a fast machine two launchers share a tick, so the bound would
 * let the file through, and only ownership refuses it -- while on a slow
 * machine the bound would refuse it first with a different sentence. One
 * misconfiguration, one sentence.
 */
enum hsf_discovery {
    HSF_GONE,    /* no such process: it ended before the start could take it */
    HSF_SELF,    /* the manager itself */
    HSF_OWNED,   /* already the main process of another unit */
    HSF_OTHER,   /* began before this start did: an older generation's file */
    HSF_UNBOUND, /* this start could not read its own start time */
    HSF_MAIN,    /* this start's daemon */
};

static enum hsf_discovery discover(const struct hs_service *svc, pid_t pid,
                                   unsigned long long *ticks_out,
                                   const struct hs_service **owner_out)
{
    unsigned long long ticks = 0;
    const struct hs_service *owner;

    /* Asked before anything is read: "this is the manager" is a fact about a
     * number, not about a clock, and /proc being unreadable must not turn it
     * into "nothing is running". */
    if (pid == getpid())
        return HSF_SELF;
    if (hs_proc_start_ticks(pid, &ticks) != 0)
        return HSF_GONE;
    if (ticks_out)
        *ticks_out = ticks;
    owner = adopted_elsewhere(svc, pid, ticks);
    if (owner) {
        if (owner_out)
            *owner_out = owner;
        return HSF_OWNED;
    }
    switch (hs_forking_bind(svc->start_ticks, ticks)) {
    case HS_FORKING_PID_UNBOUND:
        return HSF_UNBOUND;
    case HS_FORKING_PID_OTHER:
        return HSF_OTHER;
    case HS_FORKING_PID_MAIN:
    case HS_FORKING_PID_GONE: /* bind never says gone; MAIN is the only answer */
        return HSF_MAIN;
    }
    return HSF_MAIN;
}

/* The stop clock is not a start clock: from here on the number must name the
 * very same process, so the comparison is exact. Zero recorded ticks is not a
 * stranger: forking stays STARTING until adoption, so a unit with a pid and no
 * identity is holding the launcher this manager forked itself, and a stop in
 * that state is asking for that launcher to be ended. A pid that came out of
 * the file always carries ticks with it (the start refuses the file without
 * them), so "no ticks" cannot mean "unverified daemon". */
enum hs_forking_pid hs_forking_check_main(const struct hs_service *svc)
{
    unsigned long long ticks = 0;

    if (!svc || svc->pid <= 0)
        return HS_FORKING_PID_GONE;
    if (svc->main_start_ticks == 0)
        return HS_FORKING_PID_MAIN;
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
    const struct hs_service *owner = NULL;
    char detail[HS_SERVICE_NAME_MAX + 256];
    unsigned long long ticks = 0;
    pid_t pid = -1;
    int rc;

    if (!svc->cfg.pid_file || !svc->cfg.pid_file[0]) {
        /* The loader refuses this, so reaching it means a config built in
         * code: say why the start cannot be decided rather than waiting out a
         * budget on a path that does not exist. */
        fail_start(svc,
                   "Ready=pid has no PIDFile=: there is no way to name the "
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
    if (rc == -ENOTSUP) {
        /* The path is a FIFO, a device, a directory or a socket. Opening one
         * of those is a wait the manager cannot take (a FIFO with no writer
         * blocks open(2) forever, and SIGTERM sits in a signalfd), so the
         * answer is "this will never be a pid file", said once. */
        (void)snprintf(detail, sizeof(detail),
                       "PIDFile= %s is not a regular file: a pid file is bytes "
                       "on disk, not a pipe, a device or a directory",
                       svc->cfg.pid_file);
        fail_start(svc, detail);
        return;
    }
    if (rc != 0) {
        (void)snprintf(detail, sizeof(detail),
                       "PIDFile= %s does not hold a pid", svc->cfg.pid_file);
        fail_start(svc, detail);
        return;
    }
    switch (discover(svc, pid, &ticks, &owner)) {
    case HSF_GONE:
        (void)snprintf(detail, sizeof(detail),
                       "PIDFile= %s names pid %ld, which is not running: the "
                       "daemon it describes ended before the start could take "
                       "it over",
                       svc->cfg.pid_file, (long)pid);
        fail_start(svc, detail);
        return;
    case HSF_SELF:
        /* The one process a service is never allowed to be. Time cannot say
         * so on a fast machine -- see the note on discover() -- and the
         * consequence of getting it wrong is a stop that signals the manager
         * itself. */
        (void)snprintf(detail, sizeof(detail),
                       "PIDFile= %s names pid %ld, which is this manager: the "
                       "unit is not the process supervising it",
                       svc->cfg.pid_file, (long)pid);
        fail_start(svc, detail);
        return;
    case HSF_OWNED:
        (void)snprintf(detail, sizeof(detail),
                       "PIDFile= %s names pid %ld, which is already the main "
                       "process of %s: one process cannot be two units, and "
                       "the stop of either would signal it",
                       svc->cfg.pid_file, (long)pid, owner->name);
        fail_start(svc, detail);
        return;
    case HSF_OTHER:
        (void)snprintf(detail, sizeof(detail),
                       "PIDFile= %s names pid %ld, which began before this "
                       "start did: a file left from an earlier generation, or "
                       "a pid the kernel has given to another process",
                       svc->cfg.pid_file, (long)pid);
        fail_start(svc, detail);
        return;
    case HSF_UNBOUND:
        /* /proc could not say when this start began (not mounted yet, or
         * hidden). Without that number the file's pid cannot be tied to this
         * generation, and adopting on its word alone is the one thing the
         * check exists to prevent. Say which way, and refuse. */
        (void)snprintf(detail, sizeof(detail),
                       "PIDFile= %s names pid %ld, but this start's own start "
                       "time could not be read: the pid cannot be bound to this "
                       "generation, and Ready=pid needs /proc to say which "
                       "process a number is",
                       svc->cfg.pid_file, (long)pid);
        fail_start(svc, detail);
        return;
    case HSF_MAIN:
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
    struct hs_svc_status st = { .exit_code = -1 };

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
    if (!svc || svc->cfg.type != HS_SVC_TYPE_FORKING || svc->pid > 0)
        return;
    /* A unit still waiting for its file holds nothing but the launcher this
     * manager forked itself, and the pid file's number is already being read
     * every twenty milliseconds by the retry that armed the wait. A stop that
     * read it again would be a second reader with a second chance to hand out
     * an identity -- and two readers with one rule end up disagreeing about
     * who owns a number. So the stop only ends the wait; a daemon that appears
     * in the last tick before it is left unclaimed, which is the same boundary
     * as a pid that arrives after the start gave up. */
    cancel_retry(svc);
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
    const char *why;

    if (!svc || svc->cfg.type != HS_SVC_TYPE_FORKING || svc->pid <= 0)
        return false;
    v = hs_forking_check_main(svc);
    if (v == HS_FORKING_PID_MAIN)
        return false;
    if (v == HS_FORKING_PID_GONE)
        why = "gone (its daemon ended without a reap this manager saw)";
    else
        why = "another process now (the daemon ended and the kernel reused "
              "the number)";
    hs_log(HS_LOG_NOTICE,
           "service %s: pid %ld is %s; the stop does not signal it", svc->name,
           (long)svc->pid, why);
    /* The number named the unit a moment ago and names nobody now: the stop
     * is what was being asked for, so the record is a request that is done. */
    svc->pid = -1;
    (void)hs_state_apply(&svc->rt, HS_EV_STOPPED, NULL);
    hs_service_after_stop(svc);
    return true;
}
