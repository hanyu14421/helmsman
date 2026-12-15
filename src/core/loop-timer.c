/*
 * Timers: one sorted intrusive list, no timerfd. epoll_wait() is given the
 * distance to the earliest deadline, so the kernel does the sleeping and a
 * single syscall serves both descriptors and timeouts.
 *
 * A sorted list is O(n) per insert. Unit counts are in the tens, and a
 * heap would make "rearm by a handler" harder to reason about.
 */
#include "helmsman/compat.h"
#include "helmsman/clock.h"
#include "helmsman/loop.h"

#include "alloc.h"
#include "loop-internal.h"

#include <errno.h>
#include <limits.h>
#include <stdlib.h>

static void timer_link(struct hs_loop *loop, struct hs_loop_timer *timer)
{
    struct hs_loop_timer *prev = NULL;
    struct hs_loop_timer *cur = loop->timer_head;

    while (cur && cur->deadline <= timer->deadline) {
        prev = cur;
        cur = cur->next;
    }
    timer->prev = prev;
    timer->next = cur;
    if (prev)
        prev->next = timer;
    else
        loop->timer_head = timer;
    if (cur)
        cur->prev = timer;
    timer->armed = true;
    loop->timer_count++;
}

static void timer_unlink(struct hs_loop *loop, struct hs_loop_timer *timer)
{
    if (!timer->armed)
        return;
    if (timer->prev)
        timer->prev->next = timer->next;
    else
        loop->timer_head = timer->next;
    if (timer->next)
        timer->next->prev = timer->prev;
    timer->prev = NULL;
    timer->next = NULL;
    timer->armed = false;
    if (loop->timer_count > 0)
        loop->timer_count--;
}

int hs_loop_timer_add(struct hs_loop *loop, uint64_t deadline_msec,
                      hs_loop_timer_handler handler, void *user,
                      struct hs_loop_timer **out)
{
    struct hs_loop_timer *timer;

    if (!loop || !handler)
        return -EINVAL;

    timer = hs_alloc(sizeof(*timer));
    if (!timer)
        return -ENOMEM;

    timer->loop = loop;
    timer->handler = handler;
    timer->user = user;
    timer->deadline = deadline_msec;

    timer->all_next = loop->timer_all;
    if (loop->timer_all)
        loop->timer_all->all_prev = timer;
    loop->timer_all = timer;

    timer_link(loop, timer);

    if (out)
        *out = timer;
    return 0;
}

int hs_loop_timer_rearm(struct hs_loop_timer *timer, uint64_t deadline_msec)
{
    if (!timer || !timer->loop)
        return -EINVAL;

    timer_unlink(timer->loop, timer);
    timer->deadline = deadline_msec;
    timer_link(timer->loop, timer);
    return 0;
}

static void timer_unlink_all(struct hs_loop *loop, struct hs_loop_timer *timer)
{
    if (timer->all_prev)
        timer->all_prev->all_next = timer->all_next;
    else
        loop->timer_all = timer->all_next;
    if (timer->all_next)
        timer->all_next->all_prev = timer->all_prev;
    timer->all_prev = NULL;
    timer->all_next = NULL;
}

void hs_loop_timer_del(struct hs_loop_timer *timer)
{
    if (!timer)
        return;
    if (timer->loop) {
        timer_unlink(timer->loop, timer);
        timer_unlink_all(timer->loop, timer);
    }
    free(timer);
}

bool hs_loop_timer_is_armed(const struct hs_loop_timer *timer)
{
    return timer ? timer->armed : false;
}

int hs_timer_next_timeout(const struct hs_loop *loop)
{
    const struct hs_loop_timer *head;
    uint64_t now;
    uint64_t delta;

    if (!loop || !loop->timer_head)
        return -1;

    head = loop->timer_head;
    now = hs_clock_monotonic_msec();
    if (head->deadline <= now)
        return 0;

    delta = head->deadline - now;
    if (delta > (uint64_t)INT_MAX)
        return INT_MAX;
    return (int)delta;
}

/*
 * Runs the timers that are due now, up to a batch, and returns how many ran.
 *
 * A full batch is not a delay. What is left has a deadline in the past, so the
 * next hs_timer_next_timeout() answers 0 and the event loop returns here
 * immediately: the batch is a yield that lets the descriptors be served, not a
 * sleep. Nothing is lost and no timer waits for the next clock tick.
 */
unsigned hs_timer_run_expired(struct hs_loop *loop)
{
    unsigned fired = 0;
    uint64_t now = hs_clock_monotonic_msec();

    while (fired < HS_LOOP_MAX_TIMER_BATCH) {
        struct hs_loop_timer *timer = loop->timer_head;
        hs_loop_timer_handler handler;
        void *user;

        if (!timer || timer->deadline > now)
            break;

        /* Detach first: the handler may delete or rearm this timer, and a
         * rearm to "now" must not spin inside this loop. */
        timer_unlink(loop, timer);
        handler = timer->handler;
        user = timer->user;
        handler(loop, user);

        fired++;
        now = hs_clock_monotonic_msec();
    }
    return fired;
}

void hs_timer_drop_all(struct hs_loop *loop)
{
    while (loop->timer_all) {
        struct hs_loop_timer *timer = loop->timer_all;

        loop->timer_all = timer->all_next;
        free(timer);
    }
    loop->timer_head = NULL;
    loop->timer_count = 0;
}
