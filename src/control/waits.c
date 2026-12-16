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

static struct hs_ctl_wait *wait_for(struct hs_control *ctl, const char *unit)
{
    size_t i;

    for (i = 0; i < HS_CTL_MAX_CONNS; i++) {
        if (ctl->waits[i].used && strcmp(ctl->waits[i].unit, unit) == 0)
            return &ctl->waits[i];
    }
    return NULL;
}

struct hs_ctl_wait *hs_ctl_wait_hold(struct hs_control *ctl, struct conn *c,
                                    unsigned long id, const char *unit,
                                    enum hs_ctl_wait_want want)
{
    size_t i;

    for (i = 0; i < HS_CTL_MAX_CONNS; i++) {
        if (ctl->waits[i].used)
            continue;
        ctl->waits[i].used = true;
        ctl->waits[i].c = c;
        ctl->waits[i].id = id;
        ctl->waits[i].want = want;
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

void hs_ctl_on_settled(struct hs_supervisor *sup, struct hs_service *svc,
                       void *user)
{
    struct hs_control *ctl = user;
    struct hs_ctl_wait *w;
    char why[HS_CTL_LINE_MAX];

    (void)sup;
    w = wait_for(ctl, svc->name);
    if (!w)
        return;
    if (w->want == HS_CTL_WAIT_RESTART) {
        int rc;

        /* The unmount settled; the start is the second half of the same
         * request, and it waits the same way. */
        w->want = HS_CTL_WAIT_START;
        rc = hs_ctl_do_start(ctl, svc->name, why, sizeof(why));
        if (rc == -EINPROGRESS)
            return;
        wait_answer(ctl, w, rc == 0, rc == 0 ? "ok" : why);
        return;
    }
    if (w->want == HS_CTL_WAIT_START) {
        bool ok = hs_ctl_start_ok(svc, 0, why, sizeof(why));

        wait_answer(ctl, w, ok, ok ? "ok" : why);
        return;
    }
    wait_answer(ctl, w, true, "ok");
}

