/*
 * Commands that are not answered yet.
 *
 * A .mount start or stop hands its mount(2)/umount2(2) to a helper child
 * (DESIGN 10.0.3): the manager keeps turning, the client keeps waiting, and the
 * reply is written when the unit settles. This file is the table of those
 * waits -- separate from commands.c because "what a command means" and "who is
 * still owed an answer" are two responsibilities, and the second one has a
 * lifetime: a connection can go away while its command keeps running.
 */
#include "helmsman/compat.h"
#include "helmsman/control.h"
#include "helmsman/log.h"
#include "helmsman/service.h"
#include "helmsman/supervise.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>

#include "internal.h"

struct hs_ctl_wait *hs_ctl_wait_hold(struct hs_control *ctl, struct conn *c,
                                    unsigned long id, const char *unit,
                                    enum hs_ctl_wait_want want, bool queued)
{
    size_t i;

    for (i = 0; i < HS_CTL_MAX_CONNS; i++) {
        if (ctl->waits[i].used)
            continue;
        ctl->waits[i].used = true;
        ctl->waits[i].c = c;
        ctl->waits[i].id = id;
        ctl->waits[i].want = want;
        ctl->waits[i].queued = queued;
        (void)snprintf(ctl->waits[i].unit, sizeof(ctl->waits[i].unit), "%s",
                       unit);
        return &ctl->waits[i];
    }
    return NULL;
}

/* Answer a held command, then forget it. The slot is freed before the send, so
 * a send that drops the client cannot find a wait pointing at a dead conn. */
static void wait_answer(struct hs_control *ctl, struct hs_ctl_wait *w, bool ok,
                        const char *text)
{
    char reply[HS_CTL_LINE_MAX];
    struct conn *c = w->c;
    unsigned long id = w->id;
    int n;

    w->used = false;
    w->c = NULL;
    n = ok ? hs_ctl_reply_done(reply, sizeof(reply), id, text)
           : hs_ctl_reply_failed(reply, sizeof(reply), id, text);
    if (n > 0)
        (void)hs_ctl_conn_send(ctl, c, reply, (size_t)n);
}

void hs_ctl_drop_waits(struct hs_control *ctl, const struct conn *c)
{
    size_t i;

    for (i = 0; i < HS_CTL_MAX_CONNS; i++) {
        if (ctl->waits[i].used && ctl->waits[i].c == c) {
            /* Nobody is left to read the answer. The operation keeps running:
             * a closed connection is not a cancellation, only a stop request
             * is (DESIGN 10.0.3). */
            ctl->waits[i].used = false;
            ctl->waits[i].c = NULL;
        }
    }
}

/*
 * The word a start that was queued behind a stop is waiting for.
 *
 * Held from the state sink rather than the settle sink, because the request
 * does not end when one operation ends: the stop ends, the queued start begins,
 * and only then does the answer exist. Two words mean "not yet": `starting`
 * (an attempt is in flight) and `stopping` (the generation in front is still
 * there), plus start_pending itself, which is the request not having begun.
 * Everything else is an answer: `started` is ok, `failed` is the unit's own
 * reason, and a plain `stopped` reached by a stop that arrived after the
 * request is that stop cancelling it -- which is not ok, and must not read as
 * one.
 */
void hs_ctl_on_state_word(struct hs_supervisor *sup, struct hs_service *svc,
                          void *user)
{
    struct hs_control *ctl = user;
    size_t i;

    (void)sup;
    for (i = 0; i < HS_CTL_MAX_CONNS; i++) {
        struct hs_ctl_wait *w = &ctl->waits[i];
        char why[HS_CTL_LINE_MAX];
        bool ok;

        if (!w->used || w->want != HS_CTL_WAIT_START ||
            strcmp(w->unit, svc->name) != 0)
            continue;
        if (svc->start_pending || svc->rt.state == HS_SVC_STARTING ||
            svc->rt.state == HS_SVC_STOPPING)
            continue;
        if (w->queued && svc->rt.state == HS_SVC_STOPPED &&
            svc->stop_requested && !hs_state_is_failed(&svc->rt)) {
            wait_answer(ctl, w, false, "the start was cancelled by a stop");
            continue;
        }
        ok = hs_ctl_start_ok(svc, 0, why, sizeof(why));
        wait_answer(ctl, w, ok, ok ? "ok" : why);
    }
}

void hs_ctl_on_settled(struct hs_supervisor *sup, struct hs_service *svc,
                       void *user)
{
    struct hs_control *ctl = user;
    size_t i;

    (void)sup;
    /*
     * Walk the table; do not ask for "the" waiter.
     *
     * One unit can owe an answer to more than one client. A slow mount with a
     * start waiting is enough: the administrator's stop arrives behind it, the
     * unit settles, and only the first connection gets a reply -- the settle
     * sink fires once per settling, so there is no second chance, and the
     * second client hangs for as long as it is willing to. The state machine is
     * fine; the client is what is stuck, which is why only an end-to-end test
     * sees it.
     *
     * Walking also bounds the restart path: a waiter that turns into a start
     * (HS_CTL_WAIT_RESTART, -EINPROGRESS from the unmount's child handing over
     * to the mount's) stays in its slot, but the cursor has passed it, so this
     * round cannot pick it up again and call itself in a loop.
     */
    for (i = 0; i < HS_CTL_MAX_CONNS; i++) {
        struct hs_ctl_wait *w = &ctl->waits[i];
        char why[HS_CTL_LINE_MAX];

        if (!w->used || strcmp(w->unit, svc->name) != 0)
            continue;
        if (w->want == HS_CTL_WAIT_RESTART) {
            int rc;

            /* The unmount settled; the start is the second half of the same
             * request, and it waits the same way. */
            w->want = HS_CTL_WAIT_START;
            rc = hs_ctl_do_start(ctl, svc->name, why, sizeof(why));
            if (rc == -EINPROGRESS)
                continue;
            wait_answer(ctl, w, rc == 0, rc == 0 ? "ok" : why);
            continue;
        }
        if (w->want == HS_CTL_WAIT_START) {
            bool ok = hs_ctl_start_ok(svc, 0, why, sizeof(why));

            wait_answer(ctl, w, ok, ok ? "ok" : why);
            continue;
        }
        wait_answer(ctl, w, true, "ok");
    }
}
