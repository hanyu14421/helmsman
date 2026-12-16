/*
 * When to listen for a connection again.
 *
 * socket.c owns the mechanism -- bind, accept, close. This owns the decision
 * that follows a service going down: put the watch back now, wait, or stop
 * asking. They are separate because the decision is a policy with state
 * (backoff, a give-up point) and the mechanism is a descriptor.
 */
#include "helmsman/compat.h"
#include "helmsman/clock.h"
#include "helmsman/log.h"
#include "helmsman/loop.h"
#include "helmsman/service.h"
#include "helmsman/supervise.h"

#include "supervisor-internal.h"

/* Backoff for a target that cannot even become a process.
 *
 * A socket activation that fails in exec is not a service that died: nothing
 * consumed the connection, so the listener is still readable and a level
 * triggered watch fires the moment it is armed. Arming it straight away is
 * therefore a fork/exec loop at the speed of the loop -- hundreds a second --
 * which is what one unit file naming a binary that is not installed used to
 * cost the whole manager.
 *
 * The delay doubles from HS_ACT_FIRST_MS to HS_ACT_MAX_MS, and after
 * HS_ACT_MAX_TRIES the socket stops activating at all and says so once. A stop
 * with any other reason puts the counters back: one successful exec is proof
 * that this socket is not the thing that is broken.
 */
#define HS_ACT_FIRST_MS 100u
#define HS_ACT_MAX_MS 5000u
#define HS_ACT_MAX_TRIES 6u

static void arm_all(struct hs_service *sock)
{
    size_t i;

    for (i = 0; i < sock->nlisten; i++)
        hs_listen_arm(sock, &sock->listen[i]);
}

static void on_act_timer(struct hs_loop *loop, void *user)
{
    struct hs_service *sock = user;

    (void)loop;
    sock->act_timer = NULL;
    if (sock->sup->shutting_down)
        return;
    arm_all(sock);
}

/* Two names for one fact: the exec never ran, or something before the exec
 * refused. Whatever the word, no process was reached, so nothing drained the
 * connection -- the listener is still readable and arming it now is the same
 * fork loop. A unit naming a program that is not installed and a unit asking
 * for a RuntimeDirectory= that cannot be made are the same bug seen twice. */
static bool cannot_become_a_process(const struct hs_service *svc)
{
    return svc->rt.reason == HS_STOP_EXECFAILED ||
           svc->rt.reason == HS_STOP_STARTFAILED;
}

void hs_socket_rearm(struct hs_service *svc)
{
    struct hs_supervisor *sup = svc->sup;
    bool failed = cannot_become_a_process(svc);
    size_t n;

    for (n = 0; n < sup->count; n++) {
        struct hs_service *sock = sup->services[n];

        if (!hs_socket_serves(sock, svc->name) || sock->nlisten == 0)
            continue;
        if (!failed) {
            sock->act_failures = 0;
            sock->act_backoff_ms = 0;
            arm_all(sock);
            continue;
        }
        sock->act_failures++;
        if (sock->act_failures > HS_ACT_MAX_TRIES) {
            /* Said once, at the moment of giving up: a line per attempt
             * would be the same storm in the log. */
            if (sock->act_failures == HS_ACT_MAX_TRIES + 1)
                hs_log(HS_LOG_ERR,
                       "socket %s: %s cannot be started, giving up on "
                       "activating it",
                       sock->name, svc->name);
            continue;
        }
        sock->act_backoff_ms = sock->act_backoff_ms == 0
                                   ? HS_ACT_FIRST_MS
                                   : sock->act_backoff_ms * 2;
        if (sock->act_backoff_ms > HS_ACT_MAX_MS)
            sock->act_backoff_ms = HS_ACT_MAX_MS;
        if (sock->act_timer) {
            hs_loop_timer_del(sock->act_timer);
            sock->act_timer = NULL;
        }
        if (hs_loop_timer_add(sup->loop,
                              hs_clock_monotonic_msec() + sock->act_backoff_ms,
                              on_act_timer, sock, &sock->act_timer) != 0)
            sock->act_timer = NULL;
    }
}

