/*
 * The two repeating-one-shot questions a timer answers at runtime: where the
 * wake-up lands (AccuracySec=/RandomizedDelaySec=) and which trigger a single
 * fire spends. Both are checked on the armed deadline rather than by waiting
 * for a sixty-second timer, except where the wait is a second long.
 */
#include "helmsman/clock.h"
#include "helmsman/loop.h"
#include "helmsman/service.h"
#include "helmsman/supervise.h"
#include "helmsman/unit.h"

#include "supervisor-internal.h"

#include "framework/hs_test.h"

#include <stdint.h>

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

static void quit_later(struct hs_loop *loop, void *user)
{
    (void)user;
    hs_loop_quit(loop);
}

static void for_msec(struct hs_loop *loop, uint64_t ms)
{
    hs_loop_clear_quit(loop);
    (void)hs_loop_timer_add(loop, hs_clock_monotonic_msec() + ms, quit_later,
                            NULL, NULL);
    (void)hs_loop_run(loop);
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
 * OnBootSec= and OnActiveSec= are two one-shot triggers, and one firing used
 * to spend both. The symptom is a pair like 10s/30s where the thirty-second
 * run never happens, so the check is the flag that is still false after the
 * first fire, not only the one that turned true.
 */
static void test_timer_one_shots(void)
{
    struct fixture f;
    struct hs_service *svc;

    HS_REQUIRE(fixture_open(&f));
    svc = hs_service_create(f.sup, "pair.timer");
    HS_REQUIRE(svc != NULL);
    svc->cfg.kind = HS_UNIT_TIMER;
    svc->cfg.on_boot_ms = 1000;
    svc->cfg.on_active_ms = 3000;

    HS_EQ_I64(hs_supervisor_start(f.sup, svc), 0);
    HS_CHECK(!svc->timer_boot_done);
    HS_CHECK(!svc->timer_active_done);
    /* The earlier deadline is the first one armed. */
    HS_EQ_U64(svc->timer_due_ms, f.sup->boot_ms + 1000);

    for_msec(f.loop, 1300);

    /* One fire, one trigger spent. OnActiveSec= keeps its own deadline, and
     * the timer is armed for it: there is no pair.service here, and a timer
     * with nowhere to start must still keep time. */
    HS_CHECK(svc->timer_boot_done);
    HS_CHECK(!svc->timer_active_done);
    HS_EQ_U64(svc->timer_due_ms, svc->active_since_ms + 3000);

    /* Once both are spent there is nothing left to wait for. */
    for_msec(f.loop, 2000);
    HS_CHECK(svc->timer_active_done);
    HS_EQ_U64(svc->timer_due_ms, 0);

    HS_EQ_I64(hs_supervisor_stop(f.sup, svc), 0);
    hs_supervisor_shutdown_force(f.sup);
    for_msec(f.loop, 100);
    fixture_close(&f);
}

/*
 * OnUnitInactiveSec= counts from the end of the service's last generation.
 * Two things have to be true and are easy to get wrong: a service that has
 * never stopped counts from boot, so a lone OnUnitInactiveSec= still fires,
 * and a recorded stop is the reference point from then on.
 */
static void test_timer_unit_inactive(void)
{
    struct fixture f;
    struct hs_service *svc;
    struct hs_service *target;

    HS_REQUIRE(fixture_open(&f));
    target = hs_service_create(f.sup, "watched.service");
    HS_REQUIRE(target != NULL);
    target->cfg.kind = HS_UNIT_SERVICE;
    /* Internal: it has no process, so no generation can end here; the field is
     * written by hand to stand for a service that did run. */
    target->cfg.type = HS_SVC_TYPE_INTERNAL;

    svc = hs_service_create(f.sup, "watched.timer");
    HS_REQUIRE(svc != NULL);
    svc->cfg.kind = HS_UNIT_TIMER;
    svc->cfg.on_unit_inactive_ms = 5000;

    HS_EQ_I64(hs_supervisor_start(f.sup, svc), 0);
    HS_CHECK(svc->timer_due_ms > 0);
    HS_EQ_U64(svc->timer_due_ms, f.sup->boot_ms + 5000);

    /* A stop 500 ms ago means the next fire is 4.5 s away, not 5 s from now. */
    target->stopped_ms = hs_clock_monotonic_msec() - 500;
    hs_timer_arm(svc);
    HS_EQ_U64(svc->timer_due_ms, target->stopped_ms + 5000);
    HS_CHECK(svc->timer_due_ms > hs_clock_monotonic_msec());

    /* While the service is up -- or coming up, or going down -- there is
     * nothing to count from: the stale reference point is in the past, so
     * arming it would fire into a service that never stopped. The timer is
     * disarmed instead, and hs_timer_notify() arms it when the stop happens. */
    {
        static const enum hs_svc_state up[] = {
            HS_SVC_STARTING, HS_SVC_STARTED, HS_SVC_STOPPING,
        };
        size_t i;

        for (i = 0; i < HS_ARRAY_LEN(up); i++) {
            target->rt.state = up[i];
            hs_timer_arm(svc);
            HS_EQ_U64(svc->timer_due_ms, 0);
            HS_CHECK(svc->timer == NULL);
        }
        target->rt.state = HS_SVC_STOPPED;
    }
    hs_timer_arm(svc);
    HS_EQ_U64(svc->timer_due_ms, target->stopped_ms + 5000);

    HS_EQ_I64(hs_supervisor_stop(f.sup, svc), 0);
    hs_supervisor_shutdown_force(f.sup);
    for_msec(f.loop, 100);
    fixture_close(&f);
}

int main(int argc, char **argv)
{
    static const struct hs_test_case cases[] = {
        { "timer-window", test_timer_window },
        { "timer-one-shots", test_timer_one_shots },
        { "timer-unit-inactive", test_timer_unit_inactive },
    };

    return hs_test_run(cases, HS_ARRAY_LEN(cases), argc, argv);
}
