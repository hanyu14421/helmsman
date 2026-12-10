/*
 * Timers: ordering, batching, cancellation, rearming from the handler.
 * Driven by the virtual clock, so the whole file runs in microseconds.
 */
#include "helmsman/compat.h"
#include "helmsman/clock.h"
#include "helmsman/loop.h"

#include "framework/hs_test.h"
#include "framework/vclock.h"

#include <errno.h>

struct probe {
    int ids[128];
    int count;
};

struct item {
    struct probe *probe;
    int id;
};

static void record(struct hs_loop *loop, void *user)
{
    struct item *item = user;

    if (item->probe->count < (int)HS_ARRAY_LEN(item->probe->ids))
        item->probe->ids[item->probe->count++] = item->id;
    (void)loop;
}

/* Advance the virtual clock and run exactly one iteration. */
static void pump(struct hs_loop *loop, uint64_t advance_ms)
{
    hs_vclock_advance(advance_ms);
    HS_REQUIRE(hs_loop_run_once(loop) == 0);
}

static void test_order_follows_deadline(void)
{
    struct hs_loop *loop;
    struct probe probe = { .count = 0 };
    struct item late = { &probe, 1 };
    struct item early = { &probe, 2 };
    struct item middle = { &probe, 3 };

    hs_vclock_reset(1000);
    loop = hs_loop_new();
    HS_REQUIRE(loop != NULL);

    /* Inserted out of order on purpose. */
    HS_EQ_ERR(hs_loop_timer_add(loop, 1030, record, &late, NULL), 0);
    HS_EQ_ERR(hs_loop_timer_add(loop, 1010, record, &early, NULL), 0);
    HS_EQ_ERR(hs_loop_timer_add(loop, 1020, record, &middle, NULL), 0);
    HS_EQ_U64(hs_loop_timer_count(loop), 3);

    pump(loop, 40);

    HS_EQ_I64(probe.count, 3);
    HS_EQ_I64(probe.ids[0], 2);
    HS_EQ_I64(probe.ids[1], 3);
    HS_EQ_I64(probe.ids[2], 1);
    HS_EQ_U64(hs_loop_timer_count(loop), 0);
    hs_loop_destroy(loop);
}

static void test_equal_deadlines_keep_insertion_order(void)
{
    struct hs_loop *loop;
    struct probe probe = { .count = 0 };
    struct item a = { &probe, 10 };
    struct item b = { &probe, 20 };
    struct item c = { &probe, 30 };

    hs_vclock_reset(1000);
    loop = hs_loop_new();
    HS_REQUIRE(loop != NULL);

    HS_EQ_ERR(hs_loop_timer_add(loop, 1001, record, &a, NULL), 0);
    HS_EQ_ERR(hs_loop_timer_add(loop, 1001, record, &b, NULL), 0);
    HS_EQ_ERR(hs_loop_timer_add(loop, 1001, record, &c, NULL), 0);

    pump(loop, 2);

    HS_EQ_I64(probe.count, 3);
    HS_EQ_I64(probe.ids[0], 10);
    HS_EQ_I64(probe.ids[1], 20);
    HS_EQ_I64(probe.ids[2], 30);
    hs_loop_destroy(loop);
}

static void test_nothing_fires_early(void)
{
    struct hs_loop *loop;
    struct probe probe = { .count = 0 };
    struct item item = { &probe, 1 };

    hs_vclock_reset(1000);
    loop = hs_loop_new();
    HS_REQUIRE(loop != NULL);

    HS_EQ_ERR(hs_loop_timer_add(loop, 5000, record, &item, NULL), 0);
    pump(loop, 3999);
    HS_EQ_I64(probe.count, 0);
    HS_EQ_U64(hs_loop_timer_count(loop), 1);

    pump(loop, 1);
    HS_EQ_I64(probe.count, 1);
    hs_loop_destroy(loop);
}

static void test_cancel_before_fire(void)
{
    struct hs_loop *loop;
    struct probe probe = { .count = 0 };
    struct item target = { &probe, 1 };
    struct item sentinel = { &probe, 2 };
    struct hs_loop_timer *timer = NULL;

    hs_vclock_reset(1000);
    loop = hs_loop_new();
    HS_REQUIRE(loop != NULL);

    HS_EQ_ERR(hs_loop_timer_add(loop, 1010, record, &target, &timer), 0);
    HS_REQUIRE(timer != NULL);
    HS_CHECK(hs_loop_timer_is_armed(timer));

    hs_loop_timer_del(timer);
    HS_EQ_U64(hs_loop_timer_count(loop), 0);

    /* A sentinel keeps the single iteration bounded. */
    HS_EQ_ERR(hs_loop_timer_add(loop, 1010, record, &sentinel, NULL), 0);
    pump(loop, 20);

    HS_EQ_I64(probe.count, 1);
    HS_EQ_I64(probe.ids[0], 2);
    hs_loop_destroy(loop);
}

static void test_handle_stays_valid_after_firing(void)
{
    struct hs_loop *loop;
    struct probe probe = { .count = 0 };
    struct item item = { &probe, 1 };
    struct hs_loop_timer *timer = NULL;

    hs_vclock_reset(1000);
    loop = hs_loop_new();
    HS_REQUIRE(loop != NULL);

    HS_EQ_ERR(hs_loop_timer_add(loop, 1001, record, &item, &timer), 0);
    pump(loop, 2);

    HS_EQ_I64(probe.count, 1);
    HS_CHECK(!hs_loop_timer_is_armed(timer));
    /* Rearming a fired timer is legal: same handle, new deadline. */
    HS_EQ_ERR(hs_loop_timer_rearm(timer, 1010), 0);
    HS_CHECK(hs_loop_timer_is_armed(timer));
    pump(loop, 20);
    HS_EQ_I64(probe.count, 2);
    hs_loop_timer_del(timer);
    hs_loop_destroy(loop);
}

struct repeat {
    struct hs_loop *loop;
    struct hs_loop_timer *timer;
    int fired;
    int limit;
};

static void repeat_cb(struct hs_loop *loop, void *user)
{
    struct repeat *rep = user;

    (void)loop;
    rep->fired++;
    if (rep->fired >= rep->limit) {
        hs_loop_timer_del(rep->timer);
        rep->timer = NULL;
        return;
    }
    HS_EQ_ERR(hs_loop_timer_rearm(rep->timer, hs_clock_monotonic_msec() + 100), 0);
}

static void test_rearm_from_handler(void)
{
    struct hs_loop *loop;
    struct repeat rep = { .timer = NULL, .fired = 0, .limit = 4 };

    hs_vclock_reset(1000);
    loop = hs_loop_new();
    HS_REQUIRE(loop != NULL);
    rep.loop = loop;

    HS_EQ_ERR(hs_loop_timer_add(loop, 1001, repeat_cb, &rep, &rep.timer), 0);

    pump(loop, 2);
    HS_EQ_I64(rep.fired, 1);
    pump(loop, 101);
    HS_EQ_I64(rep.fired, 2);
    pump(loop, 101);
    HS_EQ_I64(rep.fired, 3);
    pump(loop, 101);
    HS_EQ_I64(rep.fired, 4);
    HS_CHECK(rep.timer == NULL);

    hs_loop_destroy(loop);
}

/* More expired timers than the per-iteration batch: the rest must wait for the
 * next iteration instead of starving descriptors. */
static void test_batch_limit_defers_the_rest(void)
{
    struct hs_loop *loop;
    struct probe probe = { .count = 0 };
    struct item items[100];
    size_t i;

    hs_vclock_reset(1000);
    loop = hs_loop_new();
    HS_REQUIRE(loop != NULL);

    for (i = 0; i < HS_ARRAY_LEN(items); i++) {
        items[i].probe = &probe;
        items[i].id = (int)i;
        HS_EQ_ERR(hs_loop_timer_add(loop, 1001, record, &items[i], NULL), 0);
    }
    HS_EQ_U64(hs_loop_timer_count(loop), 100);

    pump(loop, 2);
    HS_EQ_I64(probe.count, 64);
    HS_EQ_U64(hs_loop_timer_count(loop), 36);

    pump(loop, 0);
    HS_EQ_I64(probe.count, 100);
    HS_EQ_U64(hs_loop_timer_count(loop), 0);
    hs_loop_destroy(loop);
}

static void test_invalid_arguments(void)
{
    struct hs_loop *loop = hs_loop_new();

    HS_REQUIRE(loop != NULL);
    HS_EQ_ERR(hs_loop_timer_add(loop, 0, NULL, NULL, NULL), EINVAL);
    HS_EQ_ERR(hs_loop_timer_rearm(NULL, 0), EINVAL);

    hs_loop_timer_del(NULL);
    HS_CHECK(!hs_loop_timer_is_armed(NULL));
    hs_loop_destroy(loop);
}

int main(int argc, char **argv)
{
    static const struct hs_test_case cases[] = {
        { "order_follows_deadline", test_order_follows_deadline },
        { "equal_deadlines_keep_insertion_order", test_equal_deadlines_keep_insertion_order },
        { "nothing_fires_early", test_nothing_fires_early },
        { "cancel_before_fire", test_cancel_before_fire },
        { "handle_stays_valid_after_firing", test_handle_stays_valid_after_firing },
        { "rearm_from_handler", test_rearm_from_handler },
        { "batch_limit_defers_the_rest", test_batch_limit_defers_the_rest },
        { "invalid_arguments", test_invalid_arguments },
    };

    return hs_test_run(cases, HS_ARRAY_LEN(cases), argc, argv);
}
