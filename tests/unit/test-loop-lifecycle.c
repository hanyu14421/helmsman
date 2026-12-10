/*
 * Loop lifecycle, re-entry protection, iteration accounting, and allocation
 * failure. hs_fault_install() takes over the allocation seam, so the -ENOMEM
 * paths are executed rather than assumed.
 */
#include "helmsman/compat.h"
#include "helmsman/loop.h"

#include "framework/fault.h"
#include "framework/hs_test.h"
#include "framework/vclock.h"

#include <errno.h>

static void tick(struct hs_loop *loop, void *user)
{
    (void)loop;
    (void)user;
}

static void quit_soon(struct hs_loop *loop, void *user)
{
    int *hits = user;

    (*hits)++;
    hs_loop_quit(loop);
}

static void test_create_and_destroy(void)
{
    struct hs_loop *loop = hs_loop_new();

    HS_REQUIRE(loop != NULL);
    HS_EQ_U64(hs_loop_iterations(loop), 0);
    HS_EQ_U64(hs_loop_source_count(loop), 0);
    HS_EQ_U64(hs_loop_timer_count(loop), 0);
    hs_loop_destroy(loop);
    hs_loop_destroy(NULL);
}

static void test_null_loop_is_rejected(void)
{
    HS_EQ_ERR(hs_loop_run(NULL), EINVAL);
    HS_EQ_ERR(hs_loop_run_once(NULL), EINVAL);
    HS_EQ_U64(hs_loop_iterations(NULL), 0);
    HS_EQ_U64(hs_loop_source_count(NULL), 0);
    HS_EQ_U64(hs_loop_timer_count(NULL), 0);
    hs_loop_quit(NULL);
}

/* Re-entering the loop from a callback would corrupt the dispatch state; it
 * must be refused, not deadlock. */
struct nested {
    int rc;
    int hits;
};

static void reenter(struct hs_loop *loop, void *user)
{
    struct nested *n = user;

    n->hits++;
    n->rc = hs_loop_run(loop); /* outer run is in progress */
    hs_loop_quit(loop);
}

static void test_nested_run_is_refused(void)
{
    struct hs_loop *loop = hs_loop_new();
    struct nested nested = { .rc = 0, .hits = 0 };
    struct hs_loop_timer *timer = NULL;

    hs_vclock_reset(1000);
    HS_REQUIRE(loop != NULL);

    HS_EQ_ERR(hs_loop_timer_add(loop, 1001, reenter, &nested, &timer), 0);
    hs_vclock_advance(2);
    HS_EQ_ERR(hs_loop_run(loop), 0);

    HS_EQ_I64(nested.hits, 1);
    HS_EQ_ERR(nested.rc, EBUSY);
    hs_loop_destroy(loop);
}

/* Quit is per-run, not sticky: a second run works. */
static void test_run_again_after_quit(void)
{
    struct hs_loop *loop = hs_loop_new();
    int first = 0;
    int second = 0;

    hs_vclock_reset(1000);
    HS_REQUIRE(loop != NULL);

    HS_EQ_ERR(hs_loop_timer_add(loop, 1001, quit_soon, &first, NULL), 0);
    hs_vclock_advance(2);
    HS_EQ_ERR(hs_loop_run(loop), 0);
    HS_EQ_I64(first, 1);

    hs_loop_clear_quit(loop);
    HS_EQ_ERR(hs_loop_timer_add(loop, hs_vclock_now() + 1, quit_soon, &second, NULL), 0);
    hs_vclock_advance(2);
    HS_EQ_ERR(hs_loop_run(loop), 0);
    HS_EQ_I64(second, 1);
    HS_EQ_U64(hs_loop_iterations(loop), 2);

    hs_loop_destroy(loop);
}

static void test_iterations_count(void)
{
    struct hs_loop *loop = hs_loop_new();

    hs_vclock_reset(1000);
    HS_REQUIRE(loop != NULL);

    HS_EQ_ERR(hs_loop_timer_add(loop, 1001, tick, NULL, NULL), 0);
    hs_vclock_advance(2);
    HS_EQ_ERR(hs_loop_run_once(loop), 0);
    HS_EQ_U64(hs_loop_iterations(loop), 1);

    HS_EQ_ERR(hs_loop_timer_add(loop, hs_vclock_now() + 1, tick, NULL, NULL), 0);
    hs_vclock_advance(2);
    HS_EQ_ERR(hs_loop_run_once(loop), 0);
    HS_EQ_U64(hs_loop_iterations(loop), 2);

    hs_loop_destroy(loop);
}

/* ---- allocation failure -------------------------------------------------- */

static void test_loop_new_survives_calloc_failure(void)
{
    struct hs_loop *loop;

    hs_fault_fail_calloc_on(1);
    loop = hs_loop_new();
    hs_fault_disarm();
    HS_CHECK(loop == NULL);

    /* And the failure is recoverable, not a poisoned state. */
    loop = hs_loop_new();
    HS_REQUIRE(loop != NULL);
    hs_loop_destroy(loop);
}

static void test_timer_add_survives_calloc_failure(void)
{
    struct hs_loop *loop = hs_loop_new();

    HS_REQUIRE(loop != NULL);
    hs_fault_fail_calloc_on(1);
    HS_EQ_ERR(hs_loop_timer_add(loop, 1, tick, NULL, NULL), ENOMEM);
    hs_fault_disarm();

    HS_EQ_U64(hs_loop_timer_count(loop), 0);
    /* Loop still usable afterwards. */
    HS_EQ_ERR(hs_loop_timer_add(loop, 1, tick, NULL, NULL), 0);
    HS_EQ_U64(hs_loop_timer_count(loop), 1);

    hs_loop_destroy(loop);
}

static void test_defer_survives_calloc_failure(void)
{
    struct hs_loop *loop = hs_loop_new();

    HS_REQUIRE(loop != NULL);
    hs_fault_fail_calloc_on(1);
    HS_EQ_ERR(hs_loop_defer(loop, tick, NULL, NULL), ENOMEM);
    hs_fault_disarm();

    HS_EQ_ERR(hs_loop_defer(loop, tick, NULL, NULL), 0);
    hs_loop_destroy(loop);
}

int main(int argc, char **argv)
{
    static const struct hs_test_case cases[] = {
        { "create_and_destroy", test_create_and_destroy },
        { "null_loop_is_rejected", test_null_loop_is_rejected },
        { "nested_run_is_refused", test_nested_run_is_refused },
        { "run_again_after_quit", test_run_again_after_quit },
        { "iterations_count", test_iterations_count },
        { "loop_new_survives_calloc_failure", test_loop_new_survives_calloc_failure },
        { "timer_add_survives_calloc_failure", test_timer_add_survives_calloc_failure },
        { "defer_survives_calloc_failure", test_defer_survives_calloc_failure },
    };

    hs_fault_install();
    return hs_test_run(cases, HS_ARRAY_LEN(cases), argc, argv);
}
