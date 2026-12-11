/*
 * Generations: what happens across the boundary between one run of a service
 * and the next.
 *
 * A restart policy, a stop that takes its time, and a start asked for in the
 * middle of it are three answers to the same question -- does this unit come
 * back, and when -- and they collide in one place, after_stop(), where the
 * state machine has just decided the old generation is over. These cases pin
 * the arbitration: the request from outside beats the delay, two requests make
 * one successor, and the flag that carries a parked start is read exactly once
 * (a stale one keeps hs_supervisor_settled() false and a --once run hangs).
 *
 * Dependency propagation has its own file; this one uses the smallest possible
 * graph, because what is under test is the timing.
 */
#include "helmsman/compat.h"
#include "helmsman/clock.h"
#include "helmsman/loop.h"
#include "helmsman/service.h"
#include "helmsman/str.h"
#include "helmsman/supervise.h"
#include "helmsman/unit.h"

#include "framework/hs_test.h"

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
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

static void quit_now(struct hs_loop *loop, void *user)
{
    (void)user;
    hs_loop_quit(loop);
}

/* Run the loop for a bounded time: the services under test are internal and
 * stay started, so "idle" would never be reached. */
static void run_briefly(struct fixture *f)
{
    if (hs_loop_timer_add(f->loop, hs_clock_monotonic_msec() + 150, quit_now,
                          NULL, NULL) != 0)
        return;
    (void)hs_loop_run(f->loop);
    hs_loop_clear_quit(f->loop);
}

/* Same, but for as long as the test needs: an ExecStop= that sleeps 200 ms is
 * not over in 150. */
static void run_ms(struct fixture *f, unsigned ms)
{
    if (hs_loop_timer_add(f->loop, hs_clock_monotonic_msec() + ms, quit_now,
                          NULL, NULL) != 0)
        return;
    (void)hs_loop_run(f->loop);
    hs_loop_clear_quit(f->loop);
}

static struct hs_service *add(struct fixture *f, const char *name,
                              enum hs_service_type type)
{
    struct hs_service *svc = hs_service_create(f->sup, name);

    HS_CHECK(svc != NULL);
    if (!svc)
        return NULL;
    svc->cfg.type = type;
    svc->cfg.auto_start = true;
    return svc;
}

static struct hs_service *add_failing(struct fixture *f, const char *name)
{
    struct hs_service *svc = add(f, name, HS_SVC_TYPE_SIMPLE);

    svc->cfg.exec_start = hs_strdup("/bin/sh -c 'sleep 0.05; exit 3'");
    svc->cfg.restart = HS_RESTART_NO;
    if (!svc->cfg.exec_start)
        HS_CHECK(!"out of memory");
    return svc;
}

/* Count the lines in a file, 0 when it is not there. */
static long count_lines(const char *path)
{
    FILE *f = fopen(path, "r");
    long n = 0;
    int c;

    if (!f)
        return 0;
    while ((c = fgetc(f)) != EOF)
        n += c == '\n';
    (void)fclose(f);
    return n;
}
static void binds(struct hs_service *svc, const char *name)
{
    HS_REQUIRE(hs_strvec_push_dup(&svc->cfg.binds_to, name) == 0);
}

/* A target that is coming back is not a target that went away: the restart
 * window must not tear the dependents down and leave them down. */
static void test_restart_pending_does_not_propagate(void)
{
    struct fixture f;
    struct hs_service *a;
    struct hs_service *base;

    HS_REQUIRE(fixture_open(&f));
    base = add_failing(&f, "base.service");
    base->cfg.restart = HS_RESTART_ALWAYS;
    base->cfg.restart_delay_ms = 60;
    a = add(&f, "top.service", HS_SVC_TYPE_INTERNAL);
    binds(a, "base");
    HS_EQ_ERR(hs_supervisor_link_deps(f.sup), 0);
    HS_EQ_ERR(hs_supervisor_start_with_deps(f.sup, a), 0);
    HS_EQ_I64(a->rt.state, HS_SVC_STARTED);

    run_briefly(&f); /* the target dies and its restart timer is armed */
    HS_EQ_I64(a->rt.state, HS_SVC_STARTED);
    fixture_close(&f);
}

/* A start asked for while the old generation is still stopping is neither a
 * reason to interrupt the stop nor a request that is allowed to get lost: it
 * is parked, and it runs the moment the stop is over. The stop keeps its
 * hands on the process it was given -- two generations in one stop is the bug
 * this rule exists to prevent. */
static void test_start_while_stopping_queues(void)
{
    struct fixture f;
    struct hs_service *svc;
    pid_t first;

    HS_REQUIRE(fixture_open(&f));
    svc = add(&f, "slow.service", HS_SVC_TYPE_SIMPLE);
    svc->cfg.exec_start = hs_strdup("/bin/sh -c 'sleep 30'");
    svc->cfg.exec_stop = hs_strdup("/bin/sh -c 'sleep 0.2'");
    svc->cfg.restart = HS_RESTART_NO;
    svc->cfg.stop_timeout_ms = 5000;
    if (!svc->cfg.exec_start || !svc->cfg.exec_stop) {
        HS_CHECK(!"out of memory");
        fixture_close(&f);
        return;
    }
    HS_EQ_ERR(hs_supervisor_start(f.sup, svc), 0);
    run_briefly(&f);
    HS_EQ_I64(svc->rt.state, HS_SVC_STARTED);
    first = svc->pid;
    HS_CHECK(first > 0);

    /* The stop command runs for 200 ms: the state is STOPPING throughout. */
    HS_EQ_ERR(hs_supervisor_stop(f.sup, svc), 0);
    HS_EQ_I64(svc->rt.state, HS_SVC_STOPPING);
    HS_EQ_ERR(hs_supervisor_start(f.sup, svc), EBUSY);
    HS_CHECK(svc->start_pending);
    /* Still stopping: the request did not cut the stop short. */
    HS_EQ_I64(svc->rt.state, HS_SVC_STOPPING);
    HS_EQ_I64((int)svc->pid, (int)first);

    run_ms(&f, 500); /* the stop command finishes, the parked start runs */
    HS_EQ_I64(svc->rt.state, HS_SVC_STARTED);
    HS_CHECK(!svc->start_pending);
    HS_CHECK(svc->pid > 0);
    HS_CHECK(svc->pid != first);

    /* Leave nothing behind. */
    (void)hs_supervisor_stop(f.sup, svc);
    run_ms(&f, 500);
    fixture_close(&f);
}

/* Starting again and again while one stop is still running is one request,
 * not three. The stop keeps its generation; exactly one successor appears; and
 * the flag that carries the request is gone once it has been read, because a
 * stale start_pending keeps hs_supervisor_settled() false forever and a --once
 * run then never exits. */
static void test_start_twice_while_stopping_starts_once(void)
{
    struct fixture f;
    struct hs_service *svc;
    char dir[] = "/tmp/hs-deps-twice-XXXXXX";
    char log[256];
    char cmd[512];
    char path[300];

    HS_REQUIRE(mkdtemp(dir) != NULL);
    (void)snprintf(log, sizeof(log), "%s/spawns", dir);
    HS_REQUIRE(fixture_open(&f));
    svc = add(&f, "twice.service", HS_SVC_TYPE_SIMPLE);
    (void)snprintf(path, sizeof(path), "%s/spawns", dir);
    (void)snprintf(cmd, sizeof(cmd),
                   "/bin/sh -c 'echo x >> %s; exec sleep 30'", path);
    svc->cfg.exec_start = hs_strdup(cmd);
    svc->cfg.exec_stop = hs_strdup("/bin/sh -c 'sleep 0.2'");
    svc->cfg.restart = HS_RESTART_NO;
    svc->cfg.stop_timeout_ms = 5000;
    if (!svc->cfg.exec_start || !svc->cfg.exec_stop) {
        HS_CHECK(!"out of memory");
        fixture_close(&f);
        return;
    }
    HS_EQ_ERR(hs_supervisor_start(f.sup, svc), 0);
    run_briefly(&f);
    HS_CHECK(svc->pid > 0);

    HS_EQ_ERR(hs_supervisor_stop(f.sup, svc), 0);
    HS_EQ_I64(svc->rt.state, HS_SVC_STOPPING);
    HS_EQ_ERR(hs_supervisor_start(f.sup, svc), EBUSY);
    HS_EQ_ERR(hs_supervisor_start(f.sup, svc), EBUSY);
    HS_EQ_ERR(hs_supervisor_start(f.sup, svc), EBUSY);
    HS_CHECK(svc->start_pending);

    run_ms(&f, 600);
    HS_EQ_I64(svc->rt.state, HS_SVC_STARTED);
    HS_CHECK(!svc->start_pending);
    HS_EQ_I64(count_lines(log), 2); /* the first generation and one successor */

    /* And once it is finally stopped, the supervisor is settled: no parked
     * request, no timer, no process. */
    HS_EQ_ERR(hs_supervisor_stop(f.sup, svc), 0);
    run_ms(&f, 600);
    HS_EQ_I64(svc->rt.state, HS_SVC_STOPPED);
    HS_CHECK(!svc->start_pending);
    HS_CHECK(hs_supervisor_settled(f.sup));
    fixture_close(&f);
    (void)unlink(log);
    (void)rmdir(dir);
}

/* A start that arrives while the restart timer is armed is a start now: the
 * caller is waiting, and the delay exists to keep a crash loop from spinning,
 * not to make a person wait. */
static void test_start_cancels_armed_restart(void)
{
    struct fixture f;
    struct hs_service *svc;

    HS_REQUIRE(fixture_open(&f));
    svc = add(&f, "armed.service", HS_SVC_TYPE_SIMPLE);
    svc->cfg.exec_start = hs_strdup("/bin/sh -c 'exec sleep 30'");
    svc->cfg.restart = HS_RESTART_ALWAYS;
    svc->cfg.restart_delay_ms = 5000;
    if (!svc->cfg.exec_start) {
        HS_CHECK(!"out of memory");
        fixture_close(&f);
        return;
    }
    HS_EQ_ERR(hs_supervisor_start(f.sup, svc), 0);
    run_briefly(&f);
    HS_REQUIRE(svc->pid > 0);
    (void)kill(svc->pid, SIGKILL);
    run_briefly(&f); /* reaped: stopped, restart armed five seconds out */
    HS_EQ_I64(svc->rt.state, HS_SVC_STOPPED);
    HS_CHECK(svc->restart_timer != NULL);
    HS_CHECK(!hs_supervisor_settled(f.sup));

    HS_EQ_ERR(hs_supervisor_start(f.sup, svc), 0);
    HS_CHECK(svc->restart_timer == NULL);
    HS_EQ_I64(svc->rt.state, HS_SVC_STARTED);

    (void)hs_supervisor_stop(f.sup, svc);
    run_ms(&f, 400);
    HS_CHECK(hs_supervisor_settled(f.sup));
    fixture_close(&f);
}

/* The same request, on a unit whose restart policy also wants it back: the
 * delay must not apply, and the two reasons must not produce two starts. */
static void test_pending_start_beats_restart_delay(void)
{
    struct fixture f;
    struct hs_service *svc;
    char dir[] = "/tmp/hs-deps-pending-XXXXXX";
    char cmd[512];
    char path[300];

    HS_REQUIRE(mkdtemp(dir) != NULL);
    (void)snprintf(path, sizeof(path), "%s/spawns", dir);
    HS_REQUIRE(fixture_open(&f));
    svc = add(&f, "policy.service", HS_SVC_TYPE_SIMPLE);
    (void)snprintf(cmd, sizeof(cmd),
                   "/bin/sh -c 'echo x >> %s; exec sleep 30'", path);
    svc->cfg.exec_start = hs_strdup(cmd);
    svc->cfg.exec_stop = hs_strdup("/bin/sh -c 'sleep 0.2'");
    svc->cfg.restart = HS_RESTART_ALWAYS;
    svc->cfg.restart_delay_ms = 5000;
    svc->cfg.stop_timeout_ms = 5000;
    if (!svc->cfg.exec_start || !svc->cfg.exec_stop) {
        HS_CHECK(!"out of memory");
        fixture_close(&f);
        return;
    }
    HS_EQ_ERR(hs_supervisor_start(f.sup, svc), 0);
    run_briefly(&f);
    HS_EQ_ERR(hs_supervisor_stop(f.sup, svc), 0);
    HS_EQ_ERR(hs_supervisor_start(f.sup, svc), EBUSY);

    run_ms(&f, 600); /* 400 ms is less than RestartSec: the start was not delayed */
    HS_EQ_I64(svc->rt.state, HS_SVC_STARTED);
    HS_CHECK(!svc->start_pending);
    HS_CHECK(svc->restart_timer == NULL);
    HS_EQ_I64(count_lines(path), 2);
    /* A manual start is not a restart attempt. */
    HS_EQ_I64((int)svc->rt.restarts, 0);

    (void)hs_supervisor_stop(f.sup, svc);
    run_ms(&f, 600);
    fixture_close(&f);
    (void)unlink(path);
    (void)rmdir(dir);
}


int main(int argc, char **argv)
{
    static const struct hs_test_case cases[] = {
        { "restart_pending_does_not_propagate",
          test_restart_pending_does_not_propagate },
        { "start_while_stopping_queues", test_start_while_stopping_queues },
        { "start_twice_while_stopping_starts_once",
          test_start_twice_while_stopping_starts_once },
        { "start_cancels_armed_restart", test_start_cancels_armed_restart },
        { "pending_start_beats_restart_delay",
          test_pending_start_beats_restart_delay },
    };

    return hs_test_run(cases, HS_ARRAY_LEN(cases), argc, argv);
}
