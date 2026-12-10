/*
 * Stress: the loop must survive thousands of interleaved add/cancel operations
 * without losing a node, double-freeing one, or leaking.
 *
 * The timer keeps two intrusive lists (armed order and ownership order) and a
 * source keeps one plus a reap list. Unlinking the wrong list is the classic
 * bug here; ASan/LSan turn it into a failure instead of a mystery later.
 *
 * Driven by the virtual clock: no real sleeping, so 5000 timers cost nothing.
 */
#include "helmsman/compat.h"
#include "helmsman/loop.h"

#include "framework/hs_test.h"
#include "framework/vclock.h"

#include <stdlib.h>
#include <unistd.h>

#define TIMER_COUNT 5000
#define FD_CHURN 2000

static void count_fire(struct hs_loop *loop, void *user)
{
    int *fired = user;

    (void)loop;
    (*fired)++;
}

static void quit_now(struct hs_loop *loop, void *user)
{
    (void)user;
    hs_loop_quit(loop);
}

static void test_timer_churn(void)
{
    struct hs_loop *loop = hs_loop_new();
    struct hs_loop_timer **timers;
    struct hs_loop_timer *stop = NULL;
    uint64_t now;
    int fired = 0;
    int expected = 0;
    int i;

    HS_REQUIRE(loop != NULL);
    timers = calloc(TIMER_COUNT, sizeof(*timers));
    HS_REQUIRE(timers != NULL);
    hs_vclock_reset(1000);
    now = hs_vclock_now();

    for (i = 0; i < TIMER_COUNT; i++) {
        HS_CHECK(hs_loop_timer_add(loop, now + (uint64_t)(i % 40) + 5,
                                   count_fire, &fired, &timers[i]) == 0);
        /* Cancel one in three immediately: both lists must stay consistent. */
        if (i % 3 == 0) {
            hs_loop_timer_del(timers[i]);
            timers[i] = NULL;
        } else {
            expected++;
        }
    }
    HS_EQ_I64(hs_loop_timer_count(loop), expected);

    /* A stop timer far in the future keeps the run bounded. */
    HS_REQUIRE(hs_loop_timer_add(loop, now + 1000, quit_now, NULL, &stop) == 0);

    /* The batch limit caps firings per iteration, so pump until drained; that
     * cap is what keeps a rearm-storm from starving descriptor dispatch. */
    for (i = 0; i < 200 && fired < expected; i++) {
        hs_vclock_advance(50);
        HS_REQUIRE(hs_loop_run_once(loop) == 0);
    }
    HS_EQ_I64(fired, expected);
    /* The stop timer may have fired too, depending on how many pumps it took. */
    HS_CHECK(hs_loop_timer_count(loop) <= 1);

    hs_loop_timer_del(stop);
    hs_loop_destroy(loop);
    free(timers);
}

static void read_and_maybe_quit(struct hs_loop *loop, int fd, uint32_t events,
                                void *user)
{
    char byte;

    (void)events;
    (void)user;
    if (read(fd, &byte, 1) != 1)
        hs_loop_quit(loop);
}

static void test_fd_churn(void)
{
    struct hs_loop *loop = hs_loop_new();
    int fds[2] = { -1, -1 };
    int i;

    HS_REQUIRE(loop != NULL);
    if (pipe(fds) != 0) {
        HS_CHECK_MSG(false, "pipe() failed");
        hs_loop_destroy(loop);
        return;
    }

    for (i = 0; i < FD_CHURN; i++) {
        struct hs_loop_source *src = NULL;

        HS_CHECK(hs_loop_add_fd(loop, fds[0], HS_EV_IN, read_and_maybe_quit,
                                NULL, &src) == 0);
        HS_REQUIRE(src != NULL);
        hs_loop_del_fd(src);
    }
    HS_EQ_I64(hs_loop_source_count(loop), 0);

    /* Re-adding the same descriptor after all that deleting must still work. */
    {
        struct hs_loop_source *src = NULL;

        HS_CHECK(hs_loop_add_fd(loop, fds[0], HS_EV_IN, read_and_maybe_quit,
                                NULL, &src) == 0);
        HS_EQ_I64(hs_loop_source_count(loop), 1);
        hs_loop_del_fd(src);
    }

    (void)close(fds[0]);
    (void)close(fds[1]);
    hs_loop_destroy(loop);
}

/* Deferred work queued while deferred work runs: must drain, not recurse. */
static void defer_spawn(struct hs_loop *loop, void *user)
{
    int *depth = user;

    (*depth)++;
    HS_CHECK(hs_loop_defer(loop, defer_spawn, depth, NULL) == 0);
}

static void test_defer_chain(void)
{
    struct hs_loop *loop = hs_loop_new();
    int depth = 0;

    HS_REQUIRE(loop != NULL);
    HS_CHECK(hs_loop_defer(loop, defer_spawn, &depth, NULL) == 0);

    /* Each iteration runs the defers queued by the previous one. */
    for (int i = 0; i < 100 && hs_loop_timer_count(loop) == 0; i++) {
        HS_REQUIRE(hs_loop_run_once(loop) == 0);
        if (i > 5)
            hs_loop_quit(loop);
    }
    HS_CHECK(depth >= 5);

    hs_loop_destroy(loop);
}

int main(int argc, char **argv)
{
    static const struct hs_test_case cases[] = {
        { "timer_churn_5000", test_timer_churn },
        { "fd_churn_2000", test_fd_churn },
        { "defer_chain_bounded", test_defer_chain },
    };

    return hs_test_run(cases, HS_ARRAY_LEN(cases), argc, argv);
}
