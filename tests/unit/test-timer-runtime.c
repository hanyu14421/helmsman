/*
 * The two repeating-one-shot questions a timer answers at runtime: where the
 * wake-up lands (AccuracySec=/RandomizedDelaySec=) and which trigger a single
 * fire spends. Both are checked on the armed deadline rather than by waiting
 * for a sixty-second timer, except where the wait is a second long.
 */
#include "helmsman/clock.h"
#include "helmsman/str.h"
#include "helmsman/loop.h"
#include "helmsman/service.h"
#include "helmsman/supervise.h"
#include "helmsman/unit.h"

#include "supervisor-internal.h"

#include "framework/hs_test.h"

#include <stdint.h>
#include <stdlib.h>
#include <time.h>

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

/* ---------------------------------------------------------------- *
 * OnCalendar= is a wall-clock promise, so the wall clock is the input.
 * The monotonic clock here is real (the loop needs it), but the realtime one
 * is a variable: that is how a jump forward, a step back and a zone change are
 * asserted without waiting a minute for each. GMT keeps localtime() equal to
 * the epoch arithmetic below.
 * ---------------------------------------------------------------- */

static uint64_t fake_now;

static uint64_t fake_realtime(void)
{
    return fake_now;
}

/* 2026-05-01, UTC. */
#define CAL_T0 (1777629630000000ull)      /* 10:00:30 */
#define CAL_T_ONE (1777629660000000ull)   /* 10:01:00 */
#define CAL_T_TWO (1777629720000000ull)   /* 10:02:00 */
#define CAL_T_SEVEN (1777630050000000ull) /* 10:07:30 */

static uint64_t cal_second_end(uint64_t t)
{
    return t / 1000000u * 1000000u + 999999u;
}

static void test_calendar_wall_clock(void)
{
    struct fixture f;
    struct hs_service *svc;
    char *saved = getenv("TZ") ? strdup(getenv("TZ")) : NULL;

    setenv("TZ", "GMT", 1);
    tzset();
    hs_clock_set_realtime_hook(fake_realtime);
    fake_now = CAL_T0;

    HS_REQUIRE(fixture_open(&f));
    svc = hs_service_create(f.sup, "wall.timer");
    HS_REQUIRE(svc != NULL);
    svc->cfg.kind = HS_UNIT_TIMER;
    HS_REQUIRE(hs_strvec_push_dup(&svc->cfg.on_calendar, "*-*-* *:*:00") == 0);

    /* No record and no Persistent=: the search starts now, so the first
     * instant is the next whole minute -- and a supervision tick is armed
     * sooner than that. */
    HS_EQ_I64(hs_supervisor_start(f.sup, svc), 0);
    HS_EQ_U64(svc->cal_last_usec, CAL_T0);
    HS_EQ_U64(svc->cal_fire_usec, CAL_T_ONE);
    HS_CHECK(svc->timer_due_ms <= hs_clock_monotonic_msec() + 1000);

    /* Forward over 10:01:00: one fire, and the mark moves to the end of the
     * second it landed in, so the same instant cannot fire twice. */
    fake_now = CAL_T_TWO;
    hs_timer_arm(svc);
    HS_EQ_U64(svc->cal_fire_usec, CAL_T_TWO);
    for_msec(f.loop, 10);
    HS_EQ_U64(svc->cal_last_usec, cal_second_end(CAL_T_TWO));

    /* Back onto 10:00:30, an instant already served: the mark stays where it
     * is and the next instant is 10:03:00, not now. */
    fake_now = CAL_T0;
    hs_timer_arm(svc);
    HS_EQ_U64(svc->cal_last_usec, cal_second_end(CAL_T_TWO));
    HS_EQ_U64(svc->cal_fire_usec, CAL_T_TWO + 60000000ull);

    /* Forward over five instants: still one fire, and the mark lands past the
     * last of them rather than on the first. */
    fake_now = CAL_T_SEVEN;
    hs_timer_arm(svc);
    HS_EQ_U64(svc->cal_fire_usec, CAL_T_SEVEN);
    for_msec(f.loop, 10);
    HS_EQ_U64(svc->cal_last_usec, cal_second_end(CAL_T_SEVEN));

    /* A new zone is a new set of instants, and the mark is an instant, not a
     * time of day: after the change the search must still find the next whole
     * local minute (10:08:00 UTC under GMT-5:30) and fire now, having missed
     * it. The integration test asserts the movement itself. */
    setenv("TZ", "GMT-5:30", 1);
    tzset();
    fake_now = CAL_T_SEVEN + 40000000ull; /* 10:08:10 */
    hs_timer_arm(svc);
    HS_EQ_U64(svc->cal_fire_usec, fake_now);
    for_msec(f.loop, 10);
    HS_EQ_U64(svc->cal_last_usec, cal_second_end(fake_now));

    hs_clock_set_realtime_hook(NULL);
    HS_EQ_I64(hs_supervisor_stop(f.sup, svc), 0);
    hs_supervisor_shutdown_force(f.sup);
    for_msec(f.loop, 100);
    fixture_close(&f);

    if (saved) {
        setenv("TZ", saved, 1);
        free(saved);
    } else {
        unsetenv("TZ");
    }
    tzset();
}

int main(int argc, char **argv)
{
    static const struct hs_test_case cases[] = {
        { "timer-window", test_timer_window },
        { "timer-one-shots", test_timer_one_shots },
        { "timer-unit-inactive", test_timer_unit_inactive },
        { "timer-calendar-clock", test_calendar_wall_clock },
    };

    return hs_test_run(cases, HS_ARRAY_LEN(cases), argc, argv);
}
