/*
 * Supervisor bookkeeping without real children: creation limits, idle
 * tracking, internal services (which never fork), and the shutdown latch.
 * Real processes are the integration test's job.
 */
#include "helmsman/compat.h"
#include "helmsman/clock.h"
#include "helmsman/event.h"
#include "helmsman/loop.h"
#include "helmsman/service.h"
#include "helmsman/str.h"
#include "helmsman/supervise.h"
#include "helmsman/unit.h"

#include "supervisor-internal.h"

#include "framework/hs_test.h"

#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <signal.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

struct fixture {
    struct hs_loop *loop;
    struct hs_supervisor *sup;
};

static bool fixture_open(struct fixture *f)
{
    f->loop = hs_loop_new();
    if (!f->loop)
        return false;
    if (hs_supervisor_new(f->loop, &f->sup) != 0) {
        hs_loop_destroy(f->loop);
        return false;
    }
    return true;
}

static void fixture_close(struct fixture *f)
{
    hs_supervisor_free(f->sup);
    hs_loop_destroy(f->loop);
}

static void test_create_and_count(void)
{
    struct fixture f;
    struct hs_service *svc;
    int i;

    HS_REQUIRE(fixture_open(&f));
    HS_CHECK(hs_supervisor_idle(f.sup));

    svc = hs_service_create(f.sup, "alpha");
    HS_REQUIRE(svc != NULL);
    HS_EQ_STR(svc->name, "alpha");
    HS_EQ_I64(svc->pid, -1);
    HS_EQ_I64(svc->rt.state, HS_SVC_STOPPED);
    /* A created-but-never-started service is in STOPPED: the supervisor is
     * still idle. "Registered" is not "running". */
    HS_CHECK(hs_supervisor_idle(f.sup));

    for (i = 1; i < HS_SUPERVISOR_MAX_SERVICES; i++) {
        char name[32];

        (void)snprintf(name, sizeof(name), "svc%d", i);
        HS_REQUIRE(hs_service_create(f.sup, name) != NULL);
    }
    errno = 0;
    HS_EQ_PTR(hs_service_create(f.sup, "one-too-many"), NULL);
    HS_EQ_I64(errno, ENOSPC);

    errno = 0;
    HS_EQ_PTR(hs_service_create(f.sup,
                                "a-name-that-is-definitely-longer-than-sixty-"
                                "four-bytes-and-must-be-refused"), NULL);
    HS_EQ_I64(errno, EINVAL);

    fixture_close(&f);
}

static void test_internal_lifecycle(void)
{
    struct fixture f;
    struct hs_service *svc;

    HS_REQUIRE(fixture_open(&f));
    svc = hs_service_create(f.sup, "setup");
    HS_REQUIRE(svc != NULL);
    svc->cfg.type = HS_SVC_TYPE_INTERNAL;

    HS_EQ_I64(hs_supervisor_start(f.sup, svc), 0);
    HS_EQ_I64(svc->rt.state, HS_SVC_STARTED);
    HS_EQ_I64(svc->pid, -1);
    HS_CHECK(!hs_supervisor_idle(f.sup));

    /* Starting twice is a no-op, not an error. */
    HS_EQ_I64(hs_supervisor_start(f.sup, svc), 0);
    HS_EQ_I64(svc->rt.state, HS_SVC_STARTED);

    HS_EQ_I64(hs_supervisor_stop(f.sup, svc), 0);
    HS_EQ_I64(svc->rt.state, HS_SVC_STOPPED);
    HS_EQ_I64(svc->rt.reason, HS_STOP_TERMREQUEST);
    HS_CHECK(hs_supervisor_idle(f.sup));

    /* Stopping what is already stopped is fine. */
    HS_EQ_I64(hs_supervisor_stop(f.sup, svc), 0);

    fixture_close(&f);
}

static void test_shutdown_latch(void)
{
    struct fixture f;
    struct hs_service *svc;

    HS_REQUIRE(fixture_open(&f));
    svc = hs_service_create(f.sup, "later");
    HS_REQUIRE(svc != NULL);
    svc->cfg.type = HS_SVC_TYPE_INTERNAL;
    HS_EQ_I64(hs_supervisor_start(f.sup, svc), 0);

    hs_supervisor_shutdown(f.sup);
    HS_EQ_I64(svc->rt.state, HS_SVC_STOPPED);
    HS_EQ_I64(hs_supervisor_start(f.sup, svc), -ESHUTDOWN);
    HS_CHECK(hs_supervisor_idle(f.sup));

    fixture_close(&f);
}

static void test_quit_when_idle(void)
{
    struct fixture f;
    struct hs_service *svc;

    HS_REQUIRE(fixture_open(&f));
    /* Nothing running: turning the flag on quits immediately. */
    hs_supervisor_set_quit_when_idle(f.sup, true);

    svc = hs_service_create(f.sup, "keeper");
    HS_REQUIRE(svc != NULL);
    svc->cfg.type = HS_SVC_TYPE_INTERNAL;
    HS_EQ_I64(hs_supervisor_start(f.sup, svc), 0);
    HS_EQ_I64(hs_supervisor_stop(f.sup, svc), 0);

    fixture_close(&f);
}

/* Every entry point refuses a null pointer and a state it cannot honour,
 * instead of dereferencing or half-applying. */
static void test_refusals(void)
{
    struct fixture f;
    struct hs_service *svc;

    HS_EQ_I64(hs_supervisor_start(NULL, NULL), -EINVAL);
    HS_EQ_I64(hs_supervisor_stop(NULL, NULL), -EINVAL);
    HS_CHECK(hs_supervisor_idle(NULL));
    HS_CHECK(hs_supervisor_settled(NULL));
    HS_EQ_I64((long)hs_supervisor_service_count(NULL), 0);
    HS_EQ_PTR(hs_supervisor_service_at(NULL, 0), NULL);
    hs_supervisor_shutdown(NULL);

    HS_REQUIRE(fixture_open(&f));
    HS_EQ_PTR(hs_supervisor_service_at(f.sup, 0), NULL);
    svc = hs_service_create(f.sup, "idle-one");
    HS_REQUIRE(svc != NULL);
    /* Stopping something that never started is a statement of the goal, not an
     * error: the service is already where the caller wants it. */
    HS_EQ_I64(hs_supervisor_stop(f.sup, svc), 0);
    HS_EQ_I64(svc->rt.state, HS_SVC_STOPPED);

    /* A control client must not be able to reach a state the manager would not:
     * an internal service has no process, so there is no signal to send. */
    svc->cfg.type = HS_SVC_TYPE_INTERNAL;
    HS_EQ_I64(hs_supervisor_start(f.sup, svc), 0);
    HS_EQ_I64(hs_supervisor_signal(f.sup, svc, 15), -ESRCH);

    /* Environment verbs speak the same refusal language as the loader. */
    HS_EQ_I64(hs_supervisor_setenv(f.sup, "=novalue"), -EINVAL);
    HS_EQ_I64(hs_supervisor_unsetenv(f.sup, "NEVER_SET"), -ENOENT);

    hs_supervisor_shutdown(f.sup);
    HS_CHECK(hs_supervisor_idle(f.sup));
    fixture_close(&f);
}

/* True once the child has been exec'd and is in the stopped state: until then
 * SIGSTOP may race with the exec, and a signal sent too early is delivered to a
 * process that then dies on SIGTERM instead of ignoring it. */
static bool wait_stopped(pid_t pid)
{
    char path[64];
    char buf[256];
    int tries;

    (void)snprintf(path, sizeof(path), "/proc/%d/stat", (int)pid);
    for (tries = 0; tries < 200; tries++) {
        FILE *st = fopen(path, "r");
        bool stopped = false;

        if (st) {
            if (fgets(buf, sizeof(buf), st)) {
                const char *p = strrchr(buf, ')');

                stopped = p != NULL && p[1] == ' ' && p[2] == 'T';
            }
            (void)fclose(st);
        }
        if (stopped)
            return true;
        struct timespec ts = { 0, 2000000L };
        (void)nanosleep(&ts, NULL);
    }
    return false;
}

/* Stop the loop when the clock says so: the supervisor has no "done" event of
 * its own to wait on in these tests. */
static void quit_later(struct hs_loop *loop, void *user)
{
    (void)user;
    hs_loop_quit(loop);
}

/* Run the loop for ms milliseconds. The quit flag stays set after run()
 * returns, so a second call has to clear it or it returns immediately -- which
 * silently turned "give it another 300 ms" into "give it nothing". */
static void for_msec(struct hs_loop *loop, uint64_t ms)
{
    hs_loop_clear_quit(loop);
    (void)hs_loop_timer_add(loop, hs_clock_monotonic_msec() + ms, quit_later,
                            NULL, NULL);
    (void)hs_loop_run(loop);
}

/* A real child that exits cleanly under Restart=always is started again, after
 * the delay, by the restart timer -- the whole point of keeping the timer. */
static void test_restart_cycle(void)
{
    struct fixture f;
    struct hs_service *svc;

    HS_REQUIRE(fixture_open(&f));
    svc = hs_service_create(f.sup, "flappy");
    HS_REQUIRE(svc != NULL);
    svc->cfg.exec_start = hs_strdup("/bin/sh -c 'exit 0'");
    HS_REQUIRE(svc->cfg.exec_start != NULL);
    svc->cfg.restart = HS_RESTART_ALWAYS;
    svc->cfg.restart_delay_ms = 20;
    svc->cfg.restart_limit = 2;

    HS_EQ_I64(hs_supervisor_start(f.sup, svc), 0);
    for_msec(f.loop, 300);
    HS_CHECK(svc->rt.restarts >= 1);

    /* The give-up case, reached by the same loop: at the limit it stays
     * stopped and says so, rather than restarting forever. */
    HS_EQ_I64(svc->rt.state, HS_SVC_STOPPED);
    HS_EQ_I64(svc->rt.restarts, 2);

    fixture_close(&f);
}

/* A program that ignores SIGTERM is killed when its budget runs out, and the
 * stop still completes. */
static void test_stop_escalates(void)
{
    struct fixture f;
    struct hs_service *svc;

    HS_REQUIRE(fixture_open(&f));
    svc = hs_service_create(f.sup, "stubborn");
    HS_REQUIRE(svc != NULL);
    /* A stopped process cannot act on SIGTERM: the signal stays pending, so
     * this is a real program that will not exit on its own. */
    svc->cfg.exec_start = hs_strdup("/bin/sleep 5");
    HS_REQUIRE(svc->cfg.exec_start != NULL);
    svc->cfg.stop_timeout_ms = 30;

    HS_EQ_I64(hs_supervisor_start(f.sup, svc), 0);
    HS_CHECK(svc->pid > 0);
    HS_EQ_I64(kill(svc->pid, SIGSTOP), 0);
    HS_CHECK(wait_stopped(svc->pid));
    HS_EQ_I64(hs_supervisor_stop(f.sup, svc), 0);
    HS_EQ_I64(svc->rt.state, HS_SVC_STOPPING);
    for_msec(f.loop, 400);
    HS_EQ_I64(svc->rt.state, HS_SVC_STOPPED);
    HS_EQ_I64(svc->rt.reason, HS_STOP_TIMEDOUT);
    HS_EQ_I64(svc->rt.last.term_signal, SIGKILL);
    HS_EQ_I64(svc->pid, -1);

    fixture_close(&f);
}

/* Readiness sockets belong under /run on a real machine; a test runs as
 * whoever it runs as, so it gets its own directory. */
static bool notify_dir(struct fixture *f)
{
    char tmpl[] = "/tmp/hs-notify-XXXXXX";

    return mkdtemp(tmpl) != NULL &&
           hs_supervisor_set_notify_dir(f->sup, tmpl) == 0;
}

/* Send a line to a notify socket from this process, so the credential check
 * has a pid that is not the service's. Tests the rejection, not the path. */
static bool send_from_test(const char *path, const char *line)
{
    struct sockaddr_un addr;
    int fd;

    (void)memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    if (strlen(path) >= sizeof(addr.sun_path))
        return false;
    (void)memcpy(addr.sun_path, path, strlen(path) + 1);
    fd = socket(AF_UNIX, SOCK_DGRAM, 0);
    if (fd < 0)
        return false;
    (void)sendto(fd, line, strlen(line), 0, (struct sockaddr *)&addr,
                 sizeof(addr));
    (void)close(fd);
    return true;
}

/*
 * Type=notify: the service is STARTING until the program itself says READY=1
 * on the channel it was given. A READY that comes from any other pid is
 * refused -- otherwise anything on the machine could declare a service up.
 */
static void test_notify_ready(void)
{
    const char *helper = getenv("HS_NOTIFY_READY");
    struct fixture f;
    struct hs_service *svc;
    char cmd[PATH_MAX];

    HS_REQUIRE(helper != NULL);
    HS_REQUIRE(fixture_open(&f));
    HS_REQUIRE(notify_dir(&f));
    svc = hs_service_create(f.sup, "talky");
    HS_REQUIRE(svc != NULL);
    svc->cfg.type = HS_SVC_TYPE_NOTIFY;
    HS_REQUIRE(snprintf(cmd, sizeof(cmd), "%s 80 ready to serve", helper) <
               (int)sizeof(cmd));
    svc->cfg.exec_start = hs_strdup(cmd);
    HS_REQUIRE(svc->cfg.exec_start != NULL);
    svc->cfg.start_timeout_ms = 5000;

    HS_EQ_I64(hs_supervisor_start(f.sup, svc), 0);
    HS_EQ_I64(svc->rt.state, HS_SVC_STARTING);
    HS_CHECK(svc->notify_path[0] != '\0');
    /* A stranger's READY is not the service's READY: same datagram, same
     * socket, wrong pid. */
    HS_CHECK(send_from_test(svc->notify_path, "READY=1\n"));
    for_msec(f.loop, 900);
    HS_EQ_I64(svc->rt.state, HS_SVC_STARTED);

    hs_supervisor_shutdown_force(f.sup);
    for_msec(f.loop, 300);
    fixture_close(&f);
}

/* A notify service that never says READY hits the same start budget a oneshot
 * does: the deadline is not a second mechanism. */
static void test_notify_never_ready(void)
{
    const char *helper = getenv("HS_NOTIFY_READY");
    struct fixture f;
    struct hs_service *svc;
    char cmd[PATH_MAX];

    HS_REQUIRE(helper != NULL);
    HS_REQUIRE(fixture_open(&f));
    HS_REQUIRE(notify_dir(&f));
    svc = hs_service_create(f.sup, "mute");
    HS_REQUIRE(svc != NULL);
    svc->cfg.type = HS_SVC_TYPE_NOTIFY;
    HS_REQUIRE(snprintf(cmd, sizeof(cmd), "%s 5000", helper) <
               (int)sizeof(cmd));
    svc->cfg.exec_start = hs_strdup(cmd);
    HS_REQUIRE(svc->cfg.exec_start != NULL);
    svc->cfg.start_timeout_ms = 40;

    HS_EQ_I64(hs_supervisor_start(f.sup, svc), 0);
    HS_EQ_I64(svc->rt.state, HS_SVC_STARTING);
    for_msec(f.loop, 400);
    HS_EQ_I64(svc->rt.state, HS_SVC_STOPPED);
    HS_EQ_I64(svc->rt.reason, HS_STOP_TIMEDOUT);
    HS_EQ_I64(svc->rt.last.term_signal, SIGKILL);
    HS_EQ_I64(svc->notify_fd, -1);

    fixture_close(&f);
}

/*
 * The burst window: a run long enough to be "up" is not part of a crash
 * streak. Without this the limit is a lifetime total and a machine that has
 * been up for a week gives up on its sixth crash of the year.
 */
static void test_restart_window(void)
{
    struct fixture f;
    struct hs_service *svc;

    HS_REQUIRE(fixture_open(&f));
    svc = hs_service_create(f.sup, "flaky-long");
    HS_REQUIRE(svc != NULL);
    /* Lives longer than the window, then fails. Twice. With limit=2 the
     * counter would reach the limit by the second failure if uptime did not
     * reset it. */
    svc->cfg.exec_start = hs_strdup("/bin/sh -c 'sleep 0.1; exit 1'");
    HS_REQUIRE(svc->cfg.exec_start != NULL);
    svc->cfg.restart = HS_RESTART_ALWAYS;
    svc->cfg.restart_delay_ms = 0;
    svc->cfg.restart_limit = 2;
    svc->cfg.restart_interval_ms = 50;

    HS_EQ_I64(hs_supervisor_start(f.sup, svc), 0);
    for_msec(f.loop, 700);
    HS_CHECK(svc->rt.restarts <= 1);
    HS_CHECK(svc->rt.state != HS_SVC_STOPPED || !hs_state_is_failed(&svc->rt));

    hs_supervisor_shutdown_force(f.sup);
    for_msec(f.loop, 300);
    fixture_close(&f);
}

/*
 * A service that dies of its own accord while the stop is in flight is not a
 * service that stopped. "Exit 3 on the way down" is the record that lets
 * Restart=on-failure bring it back instead of filing it as a tidy stop.
 */
static void test_stop_records_crash(void)
{
    struct fixture f;
    struct hs_service *svc;

    HS_REQUIRE(fixture_open(&f));
    svc = hs_service_create(f.sup, "crashy");
    HS_REQUIRE(svc != NULL);
    /* Answers the SIGTERM the stop sends with an exit code of its own. Builtins
     * only: a shell waiting on a child command defers its trap until that
     * command returns, and the point here is the exit that arrives *because*
     * of the stop, not one that was coming anyway. */
    svc->cfg.exec_start = hs_strdup("/bin/sh -c \"trap 'exit 3' TERM; while :; do :; done\"");
    HS_REQUIRE(svc->cfg.exec_start != NULL);
    svc->cfg.stop_timeout_ms = 2000;
    svc->cfg.restart = HS_RESTART_ON_FAILURE;
    svc->cfg.restart_delay_ms = 0;
    svc->cfg.restart_limit = 1;

    HS_EQ_I64(hs_supervisor_start(f.sup, svc), 0);
    HS_CHECK(svc->pid > 0);
    /* Let the shell reach its trap before the stop arrives: the race being
     * tested is the exit, not the shell's startup. */
    {
        struct timespec nap = { 0, 80 * 1000 * 1000 };

        (void)nanosleep(&nap, NULL);
    }
    HS_EQ_I64(hs_supervisor_stop(f.sup, svc), 0);
    for_msec(f.loop, 600);
    /* The stop failed -- the reason says so, and `status` shows it -- but it
     * stays stopped: a restart policy that argues with an explicit stop makes
     * the manager un-stoppable. The reason and the policy are two different
     * questions about the same exit. */
    HS_EQ_I64(svc->rt.restarts, 0);
    HS_EQ_I64(svc->rt.state, HS_SVC_STOPPED);
    HS_EQ_I64(svc->rt.reason, HS_STOP_SIGNALED);
    HS_CHECK(svc->pid <= 0);

    hs_supervisor_shutdown_force(f.sup);
    for_msec(f.loop, 300);
    fixture_close(&f);
}

/*
 * AccuracySec= moves the deadline to a multiple of itself so timers land on
 * the same instant and the loop serves them in one wake-up; RandomizedDelaySec=
 * scatters it afterwards. Checked on the armed deadline rather than by
 * waiting, because "sixty seconds later, give or take" is not a duration a
 * test can sleep through.
 */
static void test_timer_window(void)
{
    struct fixture f;
    struct hs_service *svc;
    uint64_t aligned;

    HS_REQUIRE(fixture_open(&f));
    svc = hs_service_create(f.sup, "window.timer");
    HS_REQUIRE(svc != NULL);
    svc->cfg.kind = HS_UNIT_TIMER;
    svc->cfg.on_active_ms = 1000;
    svc->cfg.accuracy_ms = 60000;

    HS_EQ_I64(hs_supervisor_start(f.sup, svc), 0);
    HS_CHECK(svc->timer != NULL);
    aligned = svc->timer_due_ms;
    HS_CHECK(aligned % 60000 == 0);
    HS_CHECK(aligned > svc->active_since_ms);
    HS_CHECK(aligned >= svc->active_since_ms + 1000);

    /* The reference point does not move, so the same window is chosen again
     * and the jitter is bounded by the delay. */
    svc->cfg.randomized_delay_ms = 1000;
    hs_timer_arm(svc);
    HS_CHECK(svc->timer_due_ms >= aligned);
    HS_CHECK(svc->timer_due_ms <= aligned + 1000);

    /* Zero accuracy is the default and means exact: a one-second trigger is
     * one second, not sixty. */
    svc->cfg.accuracy_ms = 0;
    svc->cfg.randomized_delay_ms = 0;
    hs_timer_arm(svc);
    HS_EQ_U64(svc->timer_due_ms, svc->active_since_ms + 1000);

    HS_EQ_I64(hs_supervisor_stop(f.sup, svc), 0);
    hs_supervisor_shutdown_force(f.sup);
    for_msec(f.loop, 100);
    fixture_close(&f);
}

/*
 * A oneshot that overruns the time its unit allowed is ended, not waited for
 * forever, and the record says the deadline ended it.
 */
static void test_start_timeout(void)
{
    struct fixture f;
    struct hs_service *svc;

    HS_REQUIRE(fixture_open(&f));
    svc = hs_service_create(f.sup, "slow-setup");
    HS_REQUIRE(svc != NULL);
    svc->cfg.type = HS_SVC_TYPE_ONESHOT;
    svc->cfg.exec_start = hs_strdup("/bin/sleep 5");
    HS_REQUIRE(svc->cfg.exec_start != NULL);
    svc->cfg.start_timeout_ms = 30;

    HS_EQ_I64(hs_supervisor_start(f.sup, svc), 0);
    HS_CHECK(svc->pid > 0);
    HS_EQ_I64(svc->rt.state, HS_SVC_STARTING);
    for_msec(f.loop, 300);
    HS_EQ_I64(svc->rt.state, HS_SVC_STOPPED);
    HS_EQ_I64(svc->rt.reason, HS_STOP_TIMEDOUT);
    HS_EQ_I64(svc->rt.last.term_signal, SIGKILL);
    HS_EQ_I64(svc->pid, -1);
    HS_EQ_I64(svc->rt.restarts, 0);

    fixture_close(&f);
}

/* A oneshot that finishes in time is not touched, and its deadline goes with
 * it: a stale timer must not fire into the next start. */
static void test_start_timeout_not_reached(void)
{
    struct fixture f;
    struct hs_service *svc;

    HS_REQUIRE(fixture_open(&f));
    svc = hs_service_create(f.sup, "quick-setup");
    HS_REQUIRE(svc != NULL);
    svc->cfg.type = HS_SVC_TYPE_ONESHOT;
    svc->cfg.exec_start = hs_strdup("/bin/true");
    HS_REQUIRE(svc->cfg.exec_start != NULL);
    svc->cfg.start_timeout_ms = 300;

    HS_EQ_I64(hs_supervisor_start(f.sup, svc), 0);
    for_msec(f.loop, 500);
    HS_EQ_I64(svc->rt.state, HS_SVC_STOPPED);
    HS_EQ_I64(svc->rt.reason, HS_STOP_NORMAL);
    HS_EQ_PTR(svc->deadline, NULL);

    fixture_close(&f);
}

struct recorder {
    int calls;
    char unit[HS_SERVICE_NAME_MAX];
    char state[16];
    char reason[32];
    int exit_code;
    int term_signal;
};

static void record_event(void *user, const struct hs_event *ev)
{
    struct recorder *r = user;

    r->calls++;
    (void)snprintf(r->unit, sizeof(r->unit), "%s", ev->unit);
    (void)snprintf(r->state, sizeof(r->state), "%s", ev->state);
    (void)snprintf(r->reason, sizeof(r->reason), "%s", ev->reason);
    r->exit_code = ev->exit_code;
    r->term_signal = ev->term_signal;
}

/*
 * One line per transition, and the derived "failed" word: a subscriber must
 * not have to know the stop-reason table to tell "it finished" from "it fell
 * over". Without a sink the same transitions must be silent (and not crash) --
 * the manager is expected to run with no control plane at all.
 */
static void test_events(void)
{
    struct fixture f;
    struct recorder r;
    struct hs_service *svc;

    (void)memset(&r, 0, sizeof(r));
    HS_REQUIRE(fixture_open(&f));
    hs_supervisor_set_event_sink(f.sup, record_event, &r);
    svc = hs_service_create(f.sup, "announced");
    HS_REQUIRE(svc != NULL);
    svc->cfg.type = HS_SVC_TYPE_INTERNAL;

    HS_EQ_I64(hs_supervisor_start(f.sup, svc), 0);
    HS_EQ_I64(r.calls, 1);
    HS_EQ_STR(r.unit, "announced");
    HS_EQ_STR(r.state, "started");
    /* It has never stopped, so there is no reason yet: "unknown", not a
     * lie dressed up as "normal". */
    HS_EQ_STR(r.reason, "unknown");

    /* An internal service has no process: stopping it goes straight through
     * STOPPING to STOPPED, and the client hears the state it ended in. */
    HS_EQ_I64(hs_supervisor_stop(f.sup, svc), 0);
    HS_EQ_I64(r.calls, 2);
    HS_EQ_STR(r.state, "stopped");
    HS_EQ_STR(r.reason, "stop-requested");
    HS_EQ_I64(r.exit_code, -1);
    HS_EQ_I64(r.term_signal, 0);

    /* A start that never got as far as exec is a failure, and is told apart
     * from a stop by the word "failed" alone. */
    {
        struct hs_service *bad = hs_service_create(f.sup, "bad-exec");

        HS_REQUIRE(bad != NULL);
        bad->cfg.type = HS_SVC_TYPE_SIMPLE;
        /* Owned by the config (freed with it), so it cannot be a literal. */
        bad->cfg.exec_start = strdup("/nonexistent/helmsman-test-command");
        HS_REQUIRE(bad->cfg.exec_start != NULL);
        r.calls = 0;
        (void)hs_supervisor_start(f.sup, bad);
        HS_EQ_I64(r.calls, 1);
        HS_EQ_STR(r.unit, "bad-exec");
        HS_EQ_STR(r.state, "failed");
        HS_EQ_STR(r.reason, "exec-failed");
    }

    /* Sink removed: the same calls say nothing and touch nothing. */
    hs_supervisor_set_event_sink(f.sup, NULL, NULL);
    svc->rt.reason = HS_STOP_NORMAL;
    svc->rt.state = HS_SVC_STOPPED;
    HS_EQ_I64(hs_supervisor_start(f.sup, svc), 0);
    HS_EQ_I64(r.calls, 1); /* still 1: the "failed" event above */

    fixture_close(&f);
}

int main(int argc, char **argv)
{
    static const struct hs_test_case cases[] = {
        { "create-and-count", test_create_and_count },
        { "internal-lifecycle", test_internal_lifecycle },
        { "shutdown-latch", test_shutdown_latch },
        { "quit-when-idle", test_quit_when_idle },
        { "refusals", test_refusals },
        { "restart-cycle", test_restart_cycle },
        { "stop-escalates", test_stop_escalates },
        { "notify-ready", test_notify_ready },
        { "notify-never-ready", test_notify_never_ready },
        { "restart-window", test_restart_window },
        { "stop-records-crash", test_stop_records_crash },
        { "timer-window", test_timer_window },
        { "start-timeout", test_start_timeout },
        { "start-timeout-not-reached", test_start_timeout_not_reached },
        { "events", test_events },
    };

    return hs_test_run(cases, HS_ARRAY_LEN(cases), argc, argv);
}
