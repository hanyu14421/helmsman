/* Internals shared between loop.c and loop-timer.c. Not a public header. */
#ifndef HELMSMAN_LOOP_INTERNAL_H
#define HELMSMAN_LOOP_INTERNAL_H

#include "helmsman/compat.h"
#include "helmsman/loop.h"

struct hs_loop_source {
    struct hs_loop *loop;
    int fd;
    uint32_t events;
    hs_loop_fd_handler handler;
    void *user;
    bool registered;
    bool dead;
    struct hs_loop_source *next;
};

struct hs_loop_timer {
    struct hs_loop *loop;
    uint64_t deadline;
    hs_loop_timer_handler handler;
    void *user;
    bool armed;
    /* Armed order: sorted by deadline, earliest first. */
    struct hs_loop_timer *prev;
    struct hs_loop_timer *next;
    /* Ownership order: every live timer, so a fired-but-not-deleted handle is
     * still reachable for cleanup. Without this, one-shot timers leak. */
    struct hs_loop_timer *all_prev;
    struct hs_loop_timer *all_next;
};

struct hs_loop_defer {
    struct hs_loop *loop;
    hs_loop_defer_handler handler;
    void *user;
    bool queued;
    bool cancelled;
    struct hs_loop_defer *next;
};

struct hs_loop {
    int epoll_fd;
    bool quit;
    bool running;
    uint64_t iterations;

    struct hs_loop_source *sources;
    struct hs_loop_source *reap;   /* deleted this iteration, freed after dispatch */
    size_t source_count;

    struct hs_loop_timer *timer_head;   /* sorted by deadline, earliest first */
    struct hs_loop_timer *timer_all;    /* every live timer handle */
    size_t timer_count;

    struct hs_loop_defer *defer_head;
    struct hs_loop_defer *defer_tail;
};

/* Per iteration cap: a handler that rearms itself to "now" must not starve
 * descriptor dispatch. Leftover expired timers are picked up next iteration,
 * whose epoll timeout is 0. */
#define HS_LOOP_MAX_TIMER_BATCH 64

/* loop-timer.c */
int hs_timer_next_timeout(const struct hs_loop *loop);
unsigned hs_timer_run_expired(struct hs_loop *loop);
void hs_timer_drop_all(struct hs_loop *loop);

#endif /* HELMSMAN_LOOP_INTERNAL_H */
