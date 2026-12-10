/*
 * Deferred work: ordering within an iteration, defer-during-defer, and the
 * two cancellation cases (queued, and a sibling already being drained).
 */
#include "helmsman/compat.h"
#include "helmsman/loop.h"

#include "framework/hs_test.h"
#include "framework/vclock.h"

#include <errno.h>
#include <unistd.h>

struct trace {
    char events[32];
    int count;
};

static void mark(struct trace *tr, char tag)
{
    if (tr->count < (int)HS_ARRAY_LEN(tr->events))
        tr->events[tr->count++] = tag;
}

/* ---- a defer runs after the descriptor callbacks of the same iteration --- */

struct mixed {
    struct trace *trace;
    struct hs_loop_source *self;
};

static void deferred_after_read(struct hs_loop *loop, void *user)
{
    struct mixed *mx = user;

    mark(mx->trace, 'd');
    hs_loop_quit(loop);
}

static void on_readable(struct hs_loop *loop, int fd, uint32_t events, void *user)
{
    struct mixed *mx = user;
    char byte;

    (void)events;
    if (read(fd, &byte, 1) == 1)
        mark(mx->trace, 'r');
    HS_EQ_ERR(hs_loop_defer(loop, deferred_after_read, mx, NULL), 0);
}

static void test_defer_runs_after_fd_callbacks(void)
{
    struct hs_loop *loop = hs_loop_new();
    struct trace trace = { .count = 0 };
    struct mixed mx = { .trace = &trace, .self = NULL };
    int fds[2] = { -1, -1 };

    HS_REQUIRE(loop != NULL);
    if (pipe(fds) != 0)
        HS_SKIP("pipe() unavailable");

    HS_EQ_ERR(hs_loop_add_fd(loop, fds[0], HS_EV_IN, on_readable, &mx, &mx.self), 0);
    HS_EQ_I64(write(fds[1], "z", 1), 1);
    HS_EQ_ERR(hs_loop_run(loop), 0);

    HS_EQ_I64(trace.count, 2);
    HS_EQ_I64(trace.events[0], 'r');
    HS_EQ_I64(trace.events[1], 'd');

    (void)close(fds[0]);
    (void)close(fds[1]);
    hs_loop_destroy(loop);
}

/* ---- a defer scheduled while draining belongs to the next iteration ------ */

struct chain {
    struct trace *trace;
    int depth;
};

static void chain_b(struct hs_loop *loop, void *user)
{
    struct chain *c = user;

    mark(c->trace, 'B');
    hs_loop_quit(loop);
}

static void chain_a(struct hs_loop *loop, void *user)
{
    struct chain *c = user;

    mark(c->trace, 'A');
    HS_EQ_ERR(hs_loop_defer(loop, chain_b, c, NULL), 0);
}

static void tick(struct hs_loop *loop, void *user)
{
    (void)loop;
    (void)user;
}

static void test_defer_during_defer_waits_an_iteration(void)
{
    struct hs_loop *loop = hs_loop_new();
    struct trace trace = { .count = 0 };
    struct chain c = { .trace = &trace, .depth = 0 };

    hs_vclock_reset(1000);
    HS_REQUIRE(loop != NULL);

    HS_EQ_ERR(hs_loop_defer(loop, chain_a, &c, NULL), 0);
    /* A timer keeps the first iteration bounded. */
    HS_EQ_ERR(hs_loop_timer_add(loop, 1001, tick, NULL, NULL), 0);

    hs_vclock_advance(2);
    HS_EQ_ERR(hs_loop_run_once(loop), 0);
    HS_EQ_I64(trace.count, 1);
    HS_EQ_I64(trace.events[0], 'A');

    HS_EQ_ERR(hs_loop_run_once(loop), 0);
    HS_EQ_I64(trace.count, 2);
    HS_EQ_I64(trace.events[1], 'B');

    hs_loop_destroy(loop);
}

/* ---- cancel a queued defer ------------------------------------------------- */

struct cancel_case {
    struct hs_loop_defer *victim;
    bool ran;
};

static void victim_cb(struct hs_loop *loop, void *user)
{
    struct cancel_case *cc = user;

    cc->ran = true;
    hs_loop_quit(loop);
}

static void test_cancel_queued_defer(void)
{
    struct hs_loop *loop = hs_loop_new();
    struct cancel_case cc = { .victim = NULL, .ran = false };

    hs_vclock_reset(1000);
    HS_REQUIRE(loop != NULL);

    HS_EQ_ERR(hs_loop_defer(loop, victim_cb, &cc, &cc.victim), 0);
    HS_REQUIRE(cc.victim != NULL);
    hs_loop_defer_cancel(cc.victim);

    /* Nothing left to run: give the iteration a bound anyway. */
    HS_EQ_ERR(hs_loop_timer_add(loop, 1001, tick, NULL, NULL), 0);
    hs_vclock_advance(2);
    HS_EQ_ERR(hs_loop_run_once(loop), 0);
    HS_CHECK(!cc.ran);

    hs_loop_destroy(loop);
}

/* ---- cancel a sibling that is already in the detached batch -------------- */

struct siblings {
    struct hs_loop_defer *second;
    struct trace *trace;
};

static void sibling_two(struct hs_loop *loop, void *user)
{
    struct siblings *sib = user;

    mark(sib->trace, '2');
    hs_loop_quit(loop);
}

static void sibling_one(struct hs_loop *loop, void *user)
{
    struct siblings *sib = user;

    mark(sib->trace, '1');
    /* The batch is already detached; cancelling must not free under the
     * drain loop's feet. */
    hs_loop_defer_cancel(sib->second);
}

static void test_cancel_sibling_in_detached_batch(void)
{
    struct hs_loop *loop = hs_loop_new();
    struct trace trace = { .count = 0 };
    struct siblings sib = { .second = NULL, .trace = &trace };

    hs_vclock_reset(1000);
    HS_REQUIRE(loop != NULL);

    HS_EQ_ERR(hs_loop_defer(loop, sibling_one, &sib, NULL), 0);
    HS_EQ_ERR(hs_loop_defer(loop, sibling_two, &sib, &sib.second), 0);
    HS_REQUIRE(sib.second != NULL);

    HS_EQ_ERR(hs_loop_timer_add(loop, 1001, tick, NULL, NULL), 0);
    hs_vclock_advance(2);
    HS_EQ_ERR(hs_loop_run_once(loop), 0);

    HS_EQ_I64(trace.count, 1);
    HS_EQ_I64(trace.events[0], '1');
    hs_loop_destroy(loop);
}

static void test_invalid_arguments(void)
{
    struct hs_loop *loop = hs_loop_new();

    HS_REQUIRE(loop != NULL);
    HS_EQ_ERR(hs_loop_defer(loop, NULL, NULL, NULL), EINVAL);
    HS_EQ_ERR(hs_loop_defer(NULL, tick, NULL, NULL), EINVAL);
    hs_loop_defer_cancel(NULL);
    hs_loop_destroy(loop);
}

int main(int argc, char **argv)
{
    static const struct hs_test_case cases[] = {
        { "defer_runs_after_fd_callbacks", test_defer_runs_after_fd_callbacks },
        { "defer_during_defer_waits_an_iteration", test_defer_during_defer_waits_an_iteration },
        { "cancel_queued_defer", test_cancel_queued_defer },
        { "cancel_sibling_in_detached_batch", test_cancel_sibling_in_detached_batch },
        { "invalid_arguments", test_invalid_arguments },
    };

    return hs_test_run(cases, HS_ARRAY_LEN(cases), argc, argv);
}
