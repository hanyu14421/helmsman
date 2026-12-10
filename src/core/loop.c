#include "helmsman/compat.h"
#include "helmsman/loop.h"
#include "helmsman/clock.h"

#include "alloc.h"
#include "loop-internal.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>

#include <sys/epoll.h>
#include <unistd.h>

#define HS_LOOP_MAX_EVENTS 64

struct hs_loop *hs_loop_new(void)
{
    struct hs_loop *loop = hs_alloc(sizeof(*loop));

    if (!loop)
        return NULL;
    loop->epoll_fd = epoll_create1(EPOLL_CLOEXEC);
    if (loop->epoll_fd < 0) {
        int err = errno;

        free(loop);
        errno = err;
        return NULL;
    }
    return loop;
}

void hs_loop_destroy(struct hs_loop *loop)
{
    if (!loop)
        return;

    hs_timer_drop_all(loop);

    while (loop->sources) {
        struct hs_loop_source *src = loop->sources;

        loop->sources = src->next;
        if (src->registered)
            (void)epoll_ctl(loop->epoll_fd, EPOLL_CTL_DEL, src->fd, NULL);
        free(src);
    }
    while (loop->reap) {
        struct hs_loop_source *src = loop->reap;

        loop->reap = src->next;
        free(src);
    }
    while (loop->defer_head) {
        struct hs_loop_defer *defer = loop->defer_head;

        loop->defer_head = defer->next;
        free(defer);
    }

    if (loop->epoll_fd >= 0)
        (void)close(loop->epoll_fd);
    free(loop);
}

/* ---- descriptors ------------------------------------------------------ */

int hs_loop_add_fd(struct hs_loop *loop, int fd, uint32_t events,
                   hs_loop_fd_handler handler, void *user,
                   struct hs_loop_source **out)
{
    struct hs_loop_source *src;
    struct epoll_event ev;

    if (!loop || fd < 0 || !handler)
        return -EINVAL;

    src = hs_alloc(sizeof(*src));
    if (!src)
        return -ENOMEM;

    memset(&ev, 0, sizeof(ev));
    ev.events = events;
    ev.data.ptr = src;

    if (epoll_ctl(loop->epoll_fd, EPOLL_CTL_ADD, fd, &ev) < 0) {
        int err = errno;

        free(src);
        return -err;
    }

    src->loop = loop;
    src->fd = fd;
    src->events = events;
    src->handler = handler;
    src->user = user;
    src->registered = true;
    src->next = loop->sources;
    loop->sources = src;
    loop->source_count++;

    if (out)
        *out = src;
    return 0;
}

int hs_loop_set_fd_events(struct hs_loop_source *src, uint32_t events)
{
    struct epoll_event ev;

    if (!src || !src->registered || src->dead)
        return -EINVAL;

    memset(&ev, 0, sizeof(ev));
    ev.events = events;
    ev.data.ptr = src;

    if (epoll_ctl(src->loop->epoll_fd, EPOLL_CTL_MOD, src->fd, &ev) < 0)
        return -errno;
    src->events = events;
    return 0;
}

void hs_loop_del_fd(struct hs_loop_source *src)
{
    struct hs_loop *loop;
    struct hs_loop_source **slot;

    if (!src || src->dead)
        return;

    loop = src->loop;
    if (src->registered) {
        (void)epoll_ctl(loop->epoll_fd, EPOLL_CTL_DEL, src->fd, NULL);
        src->registered = false;
    }
    src->dead = true;

    /* Unlink now, free after the current dispatch batch finishes. */
    for (slot = &loop->sources; *slot; slot = &(*slot)->next) {
        if (*slot == src) {
            *slot = src->next;
            break;
        }
    }
    if (loop->source_count > 0)
        loop->source_count--;

    src->next = loop->reap;
    loop->reap = src;
}

static void reap_dead_sources(struct hs_loop *loop)
{
    struct hs_loop_source *src = loop->reap;

    loop->reap = NULL;
    while (src) {
        struct hs_loop_source *next = src->next;

        free(src);
        src = next;
    }
}

/* ---- deferred work ---------------------------------------------------- */

int hs_loop_defer(struct hs_loop *loop, hs_loop_defer_handler handler,
                  void *user, struct hs_loop_defer **out)
{
    struct hs_loop_defer *defer;

    if (!loop || !handler)
        return -EINVAL;

    defer = hs_alloc(sizeof(*defer));
    if (!defer)
        return -ENOMEM;

    defer->loop = loop;
    defer->handler = handler;
    defer->user = user;
    defer->queued = true;

    if (loop->defer_tail)
        loop->defer_tail->next = defer;
    else
        loop->defer_head = defer;
    loop->defer_tail = defer;

    if (out)
        *out = defer;
    return 0;
}

void hs_loop_defer_cancel(struct hs_loop_defer *defer)
{
    struct hs_loop *loop;
    struct hs_loop_defer **slot;

    if (!defer || !defer->queued)
        return;

    loop = defer->loop;
    for (slot = &loop->defer_head; *slot; slot = &(*slot)->next) {
        if (*slot == defer) {
            *slot = defer->next;
            if (loop->defer_tail == defer)
                loop->defer_tail = defer->next;
            /* Still in the queue: nobody is iterating it, so free now. */
            defer->queued = false;
            free(defer);
            return;
        }
    }

    /* Not in the queue: the batch has been detached and is being drained.
     * Mark it and let the drain free it, otherwise a callback that cancels
     * a sibling would free a node the drain still walks. */
    defer->cancelled = true;
}

static void run_deferred(struct hs_loop *loop)
{
    struct hs_loop_defer *defer = loop->defer_head;

    loop->defer_head = NULL;
    loop->defer_tail = NULL;

    while (defer) {
        struct hs_loop_defer *next = defer->next;

        defer->next = NULL;
        defer->queued = false;
        if (!defer->cancelled)
            defer->handler(loop, defer->user);
        free(defer);
        defer = next;
    }
}

/* ---- main loop -------------------------------------------------------- */

static void dispatch(struct hs_loop *loop, struct epoll_event *events, int count)
{
    int i;

    for (i = 0; i < count; i++) {
        struct hs_loop_source *src = events[i].data.ptr;

        /* Deleted by an earlier callback in this same batch. */
        if (src->dead)
            continue;
        src->handler(loop, src->fd, events[i].events, src->user);
    }
}

int hs_loop_run_once(struct hs_loop *loop)
{
    struct epoll_event events[HS_LOOP_MAX_EVENTS];
    int timeout;
    int n;

    if (!loop)
        return -EINVAL;

    timeout = hs_timer_next_timeout(loop);
    /* Pending deferred work is due this iteration: never block for it. */
    if (loop->defer_head)
        timeout = 0;
    n = epoll_wait(loop->epoll_fd, events, HS_LOOP_MAX_EVENTS, timeout);
    if (n < 0) {
        if (errno != EINTR)
            return -errno;
        n = 0;
    }

    if (n > 0)
        dispatch(loop, events, n);
    reap_dead_sources(loop);

    (void)hs_timer_run_expired(loop);
    run_deferred(loop);

    loop->iterations++;
    return 0;
}

int hs_loop_run(struct hs_loop *loop)
{
    int rc;

    if (!loop)
        return -EINVAL;
    if (loop->running)
        return -EBUSY;

    loop->running = true;
    /* A quit requested before run() (a start that failed synchronously, for
     * instance) is honoured, not discarded: the caller asked to stop. */

    while (!loop->quit) {
        rc = hs_loop_run_once(loop);
        if (rc < 0) {
            loop->running = false;
            return rc;
        }
    }

    loop->running = false;
    return 0;
}

void hs_loop_quit(struct hs_loop *loop)
{
    if (loop)
        loop->quit = true;
}

void hs_loop_clear_quit(struct hs_loop *loop)
{
    if (loop)
        loop->quit = false;
}

uint64_t hs_loop_iterations(const struct hs_loop *loop)
{
    return loop ? loop->iterations : 0;
}

size_t hs_loop_source_count(const struct hs_loop *loop)
{
    return loop ? loop->source_count : 0;
}

size_t hs_loop_timer_count(const struct hs_loop *loop)
{
    return loop ? loop->timer_count : 0;
}
