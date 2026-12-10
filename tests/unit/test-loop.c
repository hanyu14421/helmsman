#include "helmsman/compat.h"
#include "helmsman/clock.h"
#include "helmsman/loop.h"

#include "../test.h"

#include <errno.h>
#include <unistd.h>

/* ---- timers fire in deadline order, not insertion order ---------------- */

struct probe {
    int ids[8];
    int count;
};

struct timer_item {
    struct probe *probe;
    int id;
};

/* ---- timers fire in deadline order, not insertion order ---------------- */
static void quit_timer(struct hs_loop *loop, void *user)
{
    (void)user;
    hs_loop_quit(loop);
}

static void record_timer_maybe_quit(struct hs_loop *loop, void *user)
{
    struct timer_item *item = user;

    if (item->probe->count < (int)HS_ARRAY_LEN(item->probe->ids))
        item->probe->ids[item->probe->count++] = item->id;
    if (item->probe->count == 3)
        hs_loop_quit(loop);
}

static void test_timer_order_full(void)
{
    struct hs_loop *loop = hs_loop_new();
    struct probe probe = { .count = 0 };
    struct timer_item items[3] = {
        { &probe, 1 }, { &probe, 2 }, { &probe, 3 },
    };
    uint64_t now = hs_clock_monotonic_msec();

    CHECK(loop != NULL);
    if (!loop)
        return;

    CHECK(hs_loop_timer_add(loop, now + 40, record_timer_maybe_quit, &items[0], NULL) == 0);
    CHECK(hs_loop_timer_add(loop, now + 10, record_timer_maybe_quit, &items[1], NULL) == 0);
    CHECK(hs_loop_timer_add(loop, now + 25, record_timer_maybe_quit, &items[2], NULL) == 0);

    CHECK(hs_loop_run(loop) == 0);
    CHECK(probe.count == 3);
    CHECK(probe.ids[0] == 2);
    CHECK(probe.ids[1] == 3);
    CHECK(probe.ids[2] == 1);
    CHECK(hs_loop_timer_count(loop) == 0);
    hs_loop_destroy(loop);
}

/* ---- cancel before firing ---------------------------------------------- */

static void must_not_fire(struct hs_loop *loop, void *user)
{
    int *fired = user;

    (*fired)++;
    hs_loop_quit(loop);
}

static void test_timer_cancel(void)
{
    struct hs_loop *loop = hs_loop_new();
    struct hs_loop_timer *timer = NULL;
    struct hs_loop_timer *quit = NULL;
    uint64_t now = hs_clock_monotonic_msec();
    int fired = 0;

    CHECK(loop != NULL);
    if (!loop)
        return;

    CHECK(hs_loop_timer_add(loop, now + 5, must_not_fire, &fired, &timer) == 0);
    CHECK(timer != NULL);
    CHECK(hs_loop_timer_is_armed(timer));
    hs_loop_timer_del(timer);
    CHECK(hs_loop_timer_count(loop) == 0);

    CHECK(hs_loop_timer_add(loop, now + 20, quit_timer, NULL, &quit) == 0);
    CHECK(hs_loop_run(loop) == 0);
    CHECK(fired == 0);
    hs_loop_timer_del(quit);
    hs_loop_destroy(loop);
}

/* ---- a timer that rearms itself ---------------------------------------- */

struct repeat {
    int fired;
    int limit;
    struct hs_loop_timer *timer;
};

static void repeat_cb(struct hs_loop *loop, void *user)
{
    struct repeat *rep = user;

    rep->fired++;
    if (rep->fired >= rep->limit) {
        hs_loop_timer_del(rep->timer);
        rep->timer = NULL;
        hs_loop_quit(loop);
        return;
    }
    CHECK(hs_loop_timer_rearm(rep->timer,
                              hs_clock_monotonic_msec() + 2) == 0);
}

static void test_timer_repeat(void)
{
    struct hs_loop *loop = hs_loop_new();
    struct repeat rep = { .fired = 0, .limit = 4, .timer = NULL };

    CHECK(loop != NULL);
    if (!loop)
        return;

    CHECK(hs_loop_timer_add(loop, hs_clock_monotonic_msec() + 1, repeat_cb, &rep,
                            &rep.timer) == 0);
    CHECK(hs_loop_run(loop) == 0);
    CHECK(rep.fired == 4);
    CHECK(rep.timer == NULL);
    hs_loop_destroy(loop);
}

/* Closing a pair that may be half-open: -1 entries are skipped. Keeps the
 * -fanalyzer fd-leak check quiet and the failure paths honest. */
static void close_pair(int pair[2])
{
    if (pair[0] >= 0)
        (void)close(pair[0]);
    if (pair[1] >= 0)
        (void)close(pair[1]);
    pair[0] = -1;
    pair[1] = -1;
}

/* ---- descriptor sources, deferred work, self deletion ------------------- */

struct pipe_state {
    int read_fd;
    int write_fd;
    bool read_done;
    bool defer_after_read;
    struct hs_loop_source *self;
    int iterations_at_defer;
};

static void defer_check(struct hs_loop *loop, void *user)
{
    struct pipe_state *st = user;

    st->defer_after_read = st->read_done;
    st->iterations_at_defer = (int)hs_loop_iterations(loop);
    hs_loop_quit(loop);
}

static void on_pipe_readable(struct hs_loop *loop, int fd, uint32_t events,
                             void *user)
{
    struct pipe_state *st = user;
    char byte;

    CHECK(events & HS_EV_IN);
    CHECK(read(fd, &byte, 1) == 1);
    st->read_done = true;

    /* Deleting the source from inside its own callback is the classic
     * use-after-free in epoll loops; the loop must survive it. */
    hs_loop_del_fd(st->self);
    st->self = NULL;

    CHECK(hs_loop_defer(loop, defer_check, st, NULL) == 0);
}

static void test_fd_and_defer(void)
{
    struct hs_loop *loop = hs_loop_new();
    struct pipe_state st;
    int fds[2] = { -1, -1 };

    CHECK(loop != NULL);
    if (!loop)
        return;
    if (pipe(fds) != 0) {
        CHECK_MSG(false, "pipe() failed");
        close_pair(fds);
        hs_loop_destroy(loop);
        return;
    }

    st.read_fd = fds[0];
    st.write_fd = fds[1];
    st.read_done = false;
    st.defer_after_read = false;
    st.self = NULL;
    st.iterations_at_defer = 0;

    CHECK(hs_loop_add_fd(loop, fds[0], HS_EV_IN, on_pipe_readable, &st,
                         &st.self) == 0);
    CHECK(hs_loop_source_count(loop) == 1);
    CHECK(write(fds[1], "x", 1) == 1);

    CHECK(hs_loop_run(loop) == 0);
    CHECK(st.read_done);
    CHECK(st.defer_after_read);
    CHECK(st.iterations_at_defer >= 0);
    CHECK(hs_loop_source_count(loop) == 0);

    close_pair(fds);
    hs_loop_destroy(loop);
}

/* ---- deleting somebody else's source during dispatch ------------------- */

struct two_pipes {
    struct hs_loop_source *other;
    int survivor_hits;
    bool other_ran;
};

static void other_cb(struct hs_loop *loop, int fd, uint32_t events, void *user)
{
    struct two_pipes *tp = user;

    (void)loop;
    (void)fd;
    (void)events;
    tp->other_ran = true;
}

static void survivor_cb(struct hs_loop *loop, int fd, uint32_t events, void *user)
{
    struct two_pipes *tp = user;
    char byte;

    (void)events;
    CHECK(read(fd, &byte, 1) == 1);
    tp->survivor_hits++;
    if (tp->other) {
        hs_loop_del_fd(tp->other);
        tp->other = NULL;
    }
    hs_loop_quit(loop);
}

static void test_delete_other_source(void)
{
    struct hs_loop *loop = hs_loop_new();
    struct two_pipes tp = { .other = NULL, .survivor_hits = 0, .other_ran = false };
    int a[2] = { -1, -1 };
    int b[2] = { -1, -1 };

    CHECK(loop != NULL);
    if (!loop)
        return;
    if (pipe(a) != 0 || pipe(b) != 0) {
        CHECK_MSG(false, "pipe() failed");
        close_pair(a);
        close_pair(b);
        hs_loop_destroy(loop);
        return;
    }

    CHECK(hs_loop_add_fd(loop, a[0], HS_EV_IN, survivor_cb, &tp, NULL) == 0);
    CHECK(hs_loop_add_fd(loop, b[0], HS_EV_IN, other_cb, &tp, &tp.other) == 0);
    CHECK(write(a[1], "a", 1) == 1);

    CHECK(hs_loop_run(loop) == 0);
    CHECK(tp.survivor_hits == 1);
    CHECK(tp.other == NULL);
    CHECK(hs_loop_source_count(loop) == 1);

    close_pair(a);
    close_pair(b);
    hs_loop_destroy(loop);
}

/* ---- argument validation ----------------------------------------------- */

static void test_invalid_arguments(void)
{
    struct hs_loop *loop = hs_loop_new();

    CHECK(loop != NULL);
    if (!loop)
        return;

    CHECK(hs_loop_add_fd(loop, -1, HS_EV_IN, on_pipe_readable, NULL, NULL) == -EINVAL);
    CHECK(hs_loop_add_fd(loop, 0, HS_EV_IN, NULL, NULL, NULL) == -EINVAL);
    CHECK(hs_loop_timer_add(loop, 0, NULL, NULL, NULL) == -EINVAL);
    CHECK(hs_loop_defer(loop, NULL, NULL, NULL) == -EINVAL);
    CHECK(hs_loop_run(NULL) == -EINVAL);
    hs_loop_destroy(loop);
}

int main(void)
{
    test_timer_order_full();
    test_timer_cancel();
    test_timer_repeat();
    test_fd_and_defer();
    test_delete_other_source();
    test_invalid_arguments();
    TEST_REPORT("test-loop");
}
