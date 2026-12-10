/*
 * Single-threaded event loop. epoll for descriptors, a sorted list for
 * timers, a FIFO for deferred work.
 *
 * Ownership rules, chosen so that a mistake leaks rather than crashes:
 *   - `hs_loop_add_fd`, `hs_loop_timer_add` and `hs_loop_defer` return handles
 *     owned by the loop; they stay valid until explicitly deleted (or until
 *     the loop is destroyed).
 *   - A timer fires once. After it fires the handle is still valid but unarmed;
 *     test hs_timer_is_armed() and rearm or delete it.
 *   - A deferred callback may not be cancelled from inside itself.
 *   - Destroying the loop frees every handle; drop your pointers with it.
 */
#ifndef HELMSMAN_LOOP_H
#define HELMSMAN_LOOP_H

#include "helmsman/compat.h"

/* Ready events, numerically equal to their EPOLL* counterparts. */
#define HS_EV_IN  0x001u
#define HS_EV_OUT 0x004u
#define HS_EV_ERR 0x008u
#define HS_EV_HUP 0x010u

struct hs_loop;
struct hs_loop_source;
struct hs_loop_timer;
struct hs_loop_defer;

typedef void (*hs_loop_fd_handler)(struct hs_loop *loop, int fd,
                                   uint32_t events, void *user);
typedef void (*hs_loop_timer_handler)(struct hs_loop *loop, void *user);
typedef void (*hs_loop_defer_handler)(struct hs_loop *loop, void *user);

/* Returns NULL and sets errno on failure. */
struct hs_loop *hs_loop_new(void);
void hs_loop_destroy(struct hs_loop *loop);

/*
 * Watch `fd` for `events`. The descriptor stays owned by the caller and is
 * never closed by the loop. Returns 0 or a negative errno.
 */
int hs_loop_add_fd(struct hs_loop *loop, int fd, uint32_t events,
                   hs_loop_fd_handler handler, void *user,
                   struct hs_loop_source **out);
int hs_loop_set_fd_events(struct hs_loop_source *src, uint32_t events);
void hs_loop_del_fd(struct hs_loop_source *src);

/*
 * One-shot timer at an absolute monotonic deadline in milliseconds
 * (hs_clock_monotonic_msec() + delay).
 */
int hs_loop_timer_add(struct hs_loop *loop, uint64_t deadline_msec,
                      hs_loop_timer_handler handler, void *user,
                      struct hs_loop_timer **out);
int hs_loop_timer_rearm(struct hs_loop_timer *timer, uint64_t deadline_msec);
void hs_loop_timer_del(struct hs_loop_timer *timer);
bool hs_loop_timer_is_armed(const struct hs_loop_timer *timer);

/* Run `handler` once at the end of the current loop iteration. */
int hs_loop_defer(struct hs_loop *loop, hs_loop_defer_handler handler,
                  void *user, struct hs_loop_defer **out);
void hs_loop_defer_cancel(struct hs_loop_defer *defer);

/*
 * Run until hs_loop_quit() is called. Returns 0 on a clean quit, or a negative
 * errno if the underlying epoll_wait failed.
 */
int hs_loop_run(struct hs_loop *loop);
void hs_loop_quit(struct hs_loop *loop);

/*
 * hs_loop_run() honours a quit that was requested before it started, because
 * that is a real shutdown (a start that failed synchronously). To run a loop
 * that was quit earlier a second time, clear the flag first.
 */
void hs_loop_clear_quit(struct hs_loop *loop);

/*
 * One iteration: wait for readiness or the earliest timer, dispatch, run due
 * timers, run deferred work. Exposed so tests can drive the loop step by step
 * against a virtual clock, and so a future status/debug path can pump the
 * loop without owning it.
 */
int hs_loop_run_once(struct hs_loop *loop);

/* Statistics, mainly for tests and the status line. */
uint64_t hs_loop_iterations(const struct hs_loop *loop);
size_t hs_loop_source_count(const struct hs_loop *loop);
size_t hs_loop_timer_count(const struct hs_loop *loop);

#endif /* HELMSMAN_LOOP_H */
