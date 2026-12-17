/*
 * WatchdogSec=: the window, the firing, and what outlives the firing.
 *
 * Two properties are worth a unit test and cannot be seen from the outside:
 * a fired timer is still an allocated object on the loop's list until someone
 * deletes it, and the arm that fails has to say so. The first is why the
 * handle is kept across a firing -- dropping it leaked one timer per expiry,
 * and a service that wedges and restarts leaks one per restart.
 */
#include "helmsman/clock.h"
#include "helmsman/loop.h"
#include "helmsman/service.h"
#include "helmsman/supervise.h"

#include "supervisor-internal.h"

#include "framework/fault.h"
#include "framework/hs_test.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>

/* A service with nothing but the fields the watchdog touches: no process, no
 * stop budget, a loop to hold the timer. */
struct fixture {
    struct hs_loop *loop;
    struct hs_supervisor sup;
    struct hs_service svc;
};

static void fixture_make(struct fixture *f, uint64_t watchdog_ms,
                         enum hs_svc_state state)
{
    /* The real service comes from the supervisor's array and is zeroed; a
     * stack fixture starts as whatever the frame held, which is how a garbage
     * timer handle reached arm_at() the first time this ran. */
    memset(f, 0, sizeof(*f));
    f->loop = hs_loop_new();
    HS_REQUIRE(f->loop != NULL);
    f->sup.loop = f->loop;
    f->svc.sup = &f->sup;
    f->svc.cfg.watchdog_ms = watchdog_ms;
    f->svc.rt.state = state;
    (void)snprintf(f->svc.name, sizeof(f->svc.name), "watched.service");
}

/* Clearing releases the timer, so the count has to be read before the loop
 * itself goes: these two steps stay separate for that reason. */
static void fixture_clear(struct fixture *f)
{
    hs_service_watchdog_clear(&f->svc);
}

/* An expiry that is not a timeout -- the clock was conservative, or the timer
 * woke early -- rearms the same timer. Whatever it does, it does not drop the
 * handle: the timer stays allocated and on the loop's list. */
static void early_expiry_rearms(void)
{
    struct fixture f;

    fixture_make(&f, 1000, HS_SVC_STARTED);
    f.svc.watchdog_last_ms = hs_clock_monotonic_msec();
    HS_EQ_I64(hs_service_watchdog_arm(&f.svc), 0);
    HS_REQUIRE(f.svc.watchdog != NULL);
    HS_EQ_U64(hs_loop_timer_count(f.loop), 1);

    hs_service_watchdog_expire(f.loop, &f.svc);
    HS_REQUIRE(f.svc.watchdog != NULL);
    HS_CHECK(hs_loop_timer_is_armed(f.svc.watchdog));
    HS_EQ_U64(hs_loop_timer_count(f.loop), 1);

    /* And the handle that survived is the one that releases the object. */
    fixture_clear(&f);
    HS_EQ_U64(hs_loop_timer_count(f.loop), 0);
    hs_loop_destroy(f.loop);
}

/* The firing itself: the window is over, the service is moved to STOPPING with
 * the watchdog recorded, and the timer is still there to be freed -- one
 * object, not a second one leaked by the next arm. */
static void expiry_keeps_the_handle_for_clearing(void)
{
    struct fixture f;

    fixture_make(&f, 1, HS_SVC_STARTED);
    HS_EQ_I64(hs_service_watchdog_arm(&f.svc), 0);
    HS_REQUIRE(f.svc.watchdog != NULL);
    HS_EQ_U64(hs_loop_timer_count(f.loop), 1);
    /* Arming opens the window at "now"; the expiry under test is one where the
     * window is already gone, so the start is moved back instead. */
    f.svc.watchdog_last_ms = hs_clock_monotonic_msec() - 1000;
    hs_service_watchdog_expire(f.loop, &f.svc);
    HS_EQ_I64((long long)f.svc.rt.state, HS_SVC_STOPPING);
    HS_EQ_I64(f.svc.rt.stop_cause, HS_STOP_CAUSE_WATCHDOG);
    /* The point of the fix: the handle is still known, so cleanup can free it
     * instead of leaving an orphan on the loop's list. */
    HS_REQUIRE(f.svc.watchdog != NULL);

    /* Arming again after a firing reuses the fired object rather than adding a
     * second one. */
    f.svc.rt.state = HS_SVC_STARTED;
    f.svc.watchdog_last_ms = hs_clock_monotonic_msec();
    HS_EQ_I64(hs_service_watchdog_arm(&f.svc), 0);
    HS_EQ_U64(hs_loop_timer_count(f.loop), 1);

    fixture_clear(&f);
    HS_EQ_U64(hs_loop_timer_count(f.loop), 0);
    hs_loop_destroy(f.loop);
}

/* A watchdog that cannot be armed is reported, and reported as a failure of
 * this call: a configured watchdog that silently does not exist is a service
 * nobody watches. */
static void arm_failure_is_reported(void)
{
    struct fixture f;

    fixture_make(&f, 1000, HS_SVC_STARTED);
    hs_fault_fail_calloc_on(1);
    HS_EQ_I64(hs_service_watchdog_arm(&f.svc), -1);
    hs_fault_disarm();
    HS_CHECK(f.svc.watchdog == NULL);
    HS_EQ_U64(hs_loop_timer_count(f.loop), 0);

    /* The window was never opened, so clearing a service that has no handle is
     * a no-op and not a second failure. */
    hs_service_watchdog_clear(&f.svc);
    HS_CHECK(f.svc.watchdog == NULL);
    hs_loop_destroy(f.loop);
}

/* WatchdogSec=0 is "no watchdog", not "a watchdog with no interval": arm and
 * ping both do nothing and no timer exists. */
static void zero_interval_does_nothing(void)
{
    struct fixture f;

    fixture_make(&f, 0, HS_SVC_STARTED);
    HS_EQ_I64(hs_service_watchdog_arm(&f.svc), 0);
    hs_service_watchdog_ping(&f.svc);
    HS_CHECK(f.svc.watchdog == NULL);
    HS_EQ_U64(hs_loop_timer_count(f.loop), 0);
    hs_loop_destroy(f.loop);
}

int main(int argc, char **argv)
{
    const struct hs_test_case cases[] = {
        { "early-expiry-rearms", early_expiry_rearms },
        { "expiry-keeps-the-handle", expiry_keeps_the_handle_for_clearing },
        { "arm-failure-is-reported", arm_failure_is_reported },
        { "zero-interval", zero_interval_does_nothing },
    };

    hs_fault_install();
    return hs_test_run(cases, HS_ARRAY_LEN(cases), argc, argv);
}
