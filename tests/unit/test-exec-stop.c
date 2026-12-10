/*
 * Stop sequencing with a real child: ExecStop= runs first, the signal comes
 * after it, and a hanging ExecStop= is killed on the service's stop budget.
 *
 * These cases fork, so they use real time; the waits are bounded by the unit's
 * own TimeoutStopSec=, not by sleeps in the test.
 */
#include "helmsman/clock.h"
#include "helmsman/compat.h"
#include "helmsman/loop.h"
#include "helmsman/service.h"
#include "helmsman/supervise.h"
#include "helmsman/unit.h"

#include "framework/hs_test.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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

static struct hs_service *load(struct fixture *f, const char *name,
                               const char *text)
{
    struct hs_diag_list diags;
    char err[192] = "";
    struct hs_service *svc;
    int rc;

    hs_diag_init(&diags);
    rc = hs_supervisor_load_text(f->sup, name, text, strlen(text), &diags, err,
                                 sizeof(err));
    HS_CHECK(rc == 0);
    if (rc != 0)
        return NULL;
    svc = hs_supervisor_find(f->sup, name);
    HS_CHECK(svc != NULL);
    return svc;
}

static void quit_now(struct hs_loop *loop, void *user)
{
    (void)user;
    hs_loop_quit(loop);
}

/* Runs the loop until nothing is left running. The supervisor quits it; the
 * timer is a backstop so a lost wake-up fails the assertion instead of
 * hanging the whole suite. */
static void run_to_idle(struct fixture *f)
{
    if (hs_loop_timer_add(f->loop, hs_clock_monotonic_msec() + 5000, quit_now,
                          NULL, NULL) != 0)
        HS_CHECK(false);
    hs_supervisor_set_quit_when_idle(f->sup, true);
    HS_CHECK(hs_loop_run(f->loop) >= 0);
    HS_CHECK(hs_supervisor_settled(f->sup));
}

static void test_exec_stop_before_signal(void)
{
    struct fixture f;
    struct hs_service *svc;

    HS_REQUIRE(fixture_open(&f));
    svc = load(&f, "slow.service",
               "[Service]\nType=simple\nAutoStart=false\n"
               "ExecStart=/bin/sh -c \"trap 'exit 0' TERM; while :; do "
               "sleep 0.02; done\"\n"
               "ExecStop=/bin/sh -c \"exit 0\"\n");
    HS_EQ_I64(hs_supervisor_start(f.sup, svc), 0);
    HS_EQ_I64(svc->rt.state, HS_SVC_STARTED);

    HS_EQ_I64(hs_supervisor_stop(f.sup, svc), 0);
    /* Two children' worth of stop: the stop command first, the signal only
     * after it is reaped. */
    HS_EQ_I64(svc->rt.state, HS_SVC_STOPPING);
    HS_CHECK(svc->stop_pid > 0);

    run_to_idle(&f);
    HS_EQ_I64(svc->rt.state, HS_SVC_STOPPED);
    HS_EQ_I64(svc->pid, -1);
    HS_EQ_I64(svc->stop_pid, -1);
    fixture_close(&f);
}

/* A stop command that ignores its own budget is killed, and the service is
 * stopped anyway: the shutdown path returns the machine, not the script. */
static void test_exec_stop_is_killed(void)
{
    struct fixture f;
    struct hs_service *svc;

    HS_REQUIRE(fixture_open(&f));
    svc = load(&f, "stuck.service",
               "[Service]\nType=simple\nAutoStart=false\n"
               "ExecStart=/bin/sleep 30\n"
               "ExecStop=/bin/sleep 30\n"
               "TimeoutStopSec=100ms\n");
    HS_EQ_I64(hs_supervisor_start(f.sup, svc), 0);
    HS_EQ_I64(svc->rt.state, HS_SVC_STARTED);
    HS_EQ_I64(hs_supervisor_stop(f.sup, svc), 0);
    HS_CHECK(svc->stop_pid > 0);

    run_to_idle(&f);
    HS_EQ_I64(svc->rt.state, HS_SVC_STOPPED);
    HS_EQ_I64(svc->stop_pid, -1);
    /* SIGKILL after the timeout, so the reason is a signal, not a clean exit. */
    HS_CHECK(hs_state_is_failed(&svc->rt) ||
             svc->rt.reason == HS_STOP_TERMREQUEST);
    fixture_close(&f);
}

/* An ExecStop= that cannot be exec'd must not keep the service alive: the stop
 * falls back to the signal. */
static void test_exec_stop_missing_program(void)
{
    struct fixture f;
    struct hs_service *svc;

    HS_REQUIRE(fixture_open(&f));
    svc = load(&f, "no-stop.service",
               "[Service]\nType=simple\nAutoStart=false\n"
               "ExecStart=/bin/sleep 30\n"
               "ExecStop=/nonexistent/stop-command\n");
    HS_EQ_I64(hs_supervisor_start(f.sup, svc), 0);
    HS_EQ_I64(hs_supervisor_stop(f.sup, svc), 0);
    HS_EQ_I64(svc->stop_pid, -1);
    run_to_idle(&f);
    HS_EQ_I64(svc->rt.state, HS_SVC_STOPPED);
    fixture_close(&f);
}

/* The service can finish before its ExecStop= does: the command outlives the
 * process it was stopping. That must not leave the supervisor waiting for a
 * quit that never comes. */
static void test_exec_stop_outlives_service(void)
{
    struct fixture f;
    struct hs_service *svc;

    HS_REQUIRE(fixture_open(&f));
    svc = load(&f, "short.service",
               "[Service]\nType=simple\nAutoStart=false\n"
               "ExecStart=/bin/sleep 0.05\n"
               "ExecStop=/bin/sh -c \"sleep 0.15\"\n"
               "TimeoutStopSec=2s\n");
    HS_EQ_I64(hs_supervisor_start(f.sup, svc), 0);
    HS_EQ_I64(hs_supervisor_stop(f.sup, svc), 0);
    HS_CHECK(svc->stop_pid > 0);

    run_to_idle(&f);
    HS_EQ_I64(svc->rt.state, HS_SVC_STOPPED);
    HS_EQ_I64(svc->stop_pid, -1);
    HS_EQ_I64(svc->pid, -1);
    fixture_close(&f);
}

int main(void)
{
    static const struct hs_test_case cases[] = {
        { "exec-stop-first", test_exec_stop_before_signal },
        { "exec-stop-killed", test_exec_stop_is_killed },
        { "exec-stop-missing", test_exec_stop_missing_program },
        { "exec-stop-outlives", test_exec_stop_outlives_service },
    };

    return hs_test_run(cases, HS_ARRAY_LEN(cases), 0, NULL);
}
