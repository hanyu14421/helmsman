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
#include "helmsman/clock.h"
#include "helmsman/control.h"
#include "helmsman/log.h"
#include "helmsman/service.h"
#include "helmsman/strerror.h"
#include "helmsman/supervise.h"

#include <errno.h>
#include <limits.h>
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
        /* The number is handed out here, where the request is accepted: a job
         * quoted in a log line has to exist before the line is written, and the
         * hold is the first moment it does. Zero is never handed out, because
         * `id=0` reads like "no job", and a number is never handed out twice:
         * a client may still be holding one to `cancel` with later, and a
         * reused number would cancel somebody else's request. So the space is
         * spent, not wrapped: at 2^64 requests the request is refused. */
        if (ctl->next_job == ULONG_MAX)
            return NULL;
        ctl->waits[i].job = ++ctl->next_job;
        ctl->waits[i].used = true;
        ctl->waits[i].c = c;
        ctl->waits[i].id = id;
        ctl->waits[i].job = ctl->next_job;
        ctl->waits[i].held_ms = hs_clock_monotonic_msec();
        ctl->waits[i].want = want;
        ctl->waits[i].verb = want;
        ctl->waits[i].queued = queued;
        ctl->waits[i].cancelled = false;
        (void)snprintf(ctl->waits[i].unit, sizeof(ctl->waits[i].unit), "%s",
                       unit);
        return &ctl->waits[i];
    }
    return NULL;
}


/* The verb a row says. `want` is not it: a restart turns into a start when its
 * unmount hands over, and the request is still a restart. */
static const char *job_verb(enum hs_ctl_wait_want want)
{
    switch (want) {
    case HS_CTL_WAIT_STOP:
        return "stop";
    case HS_CTL_WAIT_START:
        return "start";
    case HS_CTL_WAIT_RESTART:
        return "restart";
    }
    return "?";
}

/*
 * `list-jobs`: the requests this manager still owes an answer, one DATA line
 * each. A job is a row in the table above -- it has a number, a verb, a unit,
 * a phase and an age, and it stops existing the moment the answer is written.
 * That is the whole of it: there is no job state machine, so there is nothing
 * that can disagree with the unit's state.
 *
 * `phase` is read, not stored. `queued` when the unit has not attempted this
 * start yet (parked behind a stop), `running` once it has -- the same fact
 * `hs_service_wait()` names in the `why=` of the queued case, so the two
 * answers cannot drift apart.
 *
 * Rows are printed by ascending number: slots are recycled, so table order
 * says nothing, and two snapshots have to be comparable.
 */
size_t hs_ctl_send_jobs(struct hs_control *ctl, struct conn *c, unsigned long id,
                        char *reply, size_t cap)
{
    char line[HS_CTL_LINE_MAX];
    char esc[HS_CTL_LINE_MAX * 2];
    uint64_t now = hs_clock_monotonic_msec();
    unsigned long last = 0;
    size_t rows = 0;
    size_t i;

    for (;;) {
        const struct hs_ctl_wait *w = NULL;
        const struct hs_service *svc;
        unsigned long age;
        int n;

        for (i = 0; i < HS_CTL_MAX_CONNS; i++)
            if (ctl->waits[i].used && ctl->waits[i].job > last &&
                (!w || ctl->waits[i].job < w->job))
                w = &ctl->waits[i];
        if (!w)
            return rows;
        last = w->job;
        age = (unsigned long)(now - w->held_ms);
        svc = hs_supervisor_find(ctl->sup, w->unit);
        if (w->queued && svc && svc->park.used) {
            enum hs_wait wait = hs_service_wait(svc);

            /* A queued start is behind a stop by construction; an empty word
             * would mean the table and the unit disagree, and the honest answer
             * then is the stop's word rather than a blank field. */
            if (wait == HS_WAIT_NONE)
                wait = HS_WAIT_STOP;
            /* `park=` is why two such rows can be recognised as one thing:
             * the stop owes one start, the unit is where that is recorded, and
             * the number is the same for every client waiting on it. */
            n = snprintf(line, sizeof(line),
                         "JOB id=%lu verb=%s unit=%s phase=queued park=%lu "
                         "why=\"%s\" age=%lums\n",
                         w->job, job_verb(w->verb), w->unit, svc->park.id,
                         hs_service_wait_word(wait), age);
        } else {
            n = snprintf(line, sizeof(line),
                         "JOB id=%lu verb=%s unit=%s phase=running "
                         "age=%lums\n",
                         w->job, job_verb(w->verb), w->unit, age);
        }
        if (n < 0 || (size_t)n >= sizeof(line))
            return rows; /* one row too long, not the rest of them */
        if (hs_ctl_escape(esc, sizeof(esc), line, (size_t)n) == 0)
            return rows;
        n = hs_ctl_reply_data(reply, cap, id, esc);
        if (n <= 0)
            return rows;
        if (hs_ctl_conn_send(ctl, c, reply, (size_t)n) < 0)
            return (size_t)-1; /* the connection is gone */
        rows++;
    }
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

/* The words a start that did not take deserves, in one place: a .mount start
 * answers long after the request was read, and the held reply must describe the
 * same failure the same way the immediate one would. True when the unit is up. */
bool hs_ctl_start_ok(const struct hs_service *svc, int rc, char *why,
                     size_t whycap)
{
    if (rc == -EAGAIN) {
        /* The three waits have different fixes: a dependency is a unit that
         * has to come up, a conflict is a unit that has to go down, and a stop
         * in front of this start is a stop that has to finish. Saying the
         * first for any of them sends the reader to the wrong file. */
        enum hs_wait wait = hs_service_wait(svc);

        if (wait == HS_WAIT_NONE)
            wait = HS_WAIT_DEPS; /* the gate is the only other park */
        (void)snprintf(why, whycap, "%s", hs_service_wait_word(wait));
        return false;
    }
    /* Queued behind a stop: the request is kept (start_pending) and will run
     * when the stop settles, but this client has not started anything yet, and
     * saying "ok" for it was a promise made on someone else's behalf -- the
     * queued start can still fail on its own gate, and then the answer "ok"
     * was already given. The word says what is happening; the exit status says
     * the request is not done. Holding the reply until the queued start lands
     * is the job layer's second half, not this function's. */
    if (rc == -EBUSY && svc->park.used) {
        (void)snprintf(why, whycap, "%s", hs_service_wait_word(HS_WAIT_STOP));
        return false;
    }
    /* "A requirement did not come up" and "this unit did not come up" are
     * different facts, and only the first is the dependencies' fault. Saying
     * the first in the second's words sends the reader to the wrong file: a
     * mount that mount(2) refused came back as "dependency failed". */
    if (svc->rt.reason == HS_STOP_DEPFAILED) {
        (void)snprintf(why, whycap, "dependency failed");
        return false;
    }
    if (hs_state_is_failed(&svc->rt)) {
        /* The unit's own word, the one `status` prints: mount(2)'s errno for a
         * .mount, the stop reason for a process. One word for one fact. */
        const char *word = svc->cfg.kind == HS_UNIT_MOUNT
                               ? hs_mount_reason_name(svc->mount_reason)
                               : hs_stop_reason_name(svc->rt.reason);

        (void)snprintf(why, whycap, "%s", word);
        return false;
    }
    if (rc < 0 && rc != -EBUSY) {
        (void)hs_strerror(-rc, why, whycap);
        return false;
    }
    return true;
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
        if (w->cancelled) {
            wait_answer(ctl, w, false, "the request was cancelled");
            continue;
        }
        if (svc->park.used || svc->rt.state == HS_SVC_STARTING ||
            svc->rt.state == HS_SVC_STOPPING)
            continue;
        /* Asked to start, and the unit went down instead. `queued` is not the
         * test: an attempt that was already in flight when the stop arrived
         * ends the same way, and answering it `ok` because the unit is not
         * *failed* is the same lie in a different place -- the mount was
         * refused, nothing is mounted, and the client was told it started. The
         * unit's own failure is a different answer and is checked first, by
         * `hs_ctl_start_ok()`. */
        if (svc->rt.state == HS_SVC_STOPPED && svc->stop_requested &&
            !hs_state_is_failed(&svc->rt)) {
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
        if (w->cancelled) {
            /* The stop half settled, and the start half is the half that was
             * cancelled: without this the settle sink would run it anyway, and
             * a cancelled `restart` would be exactly the restart it asked not
             * to be. */
            wait_answer(ctl, w, false, "the request was cancelled");
            continue;
        }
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

/*
 * `cancel <id>`.
 *
 * What is being cancelled is a request, not a unit, and the two kinds of
 * request cancel differently because they are in different places:
 *
 * - A start that has not been attempted yet is not a request's private state.
 *   The whole point of queueing behind a stop is that one stop buys one start,
 *   so `start_pending` belongs to the unit: two clients that both asked for it
 *   are waiting on the same park, and there is no way to take the park away for
 *   one of them and leave it for the other. Cancelling that request cancels the
 *   park, and every waiter on it hears so. Answering one and leaving the other
 *   to wait for a start nobody will run would hang it.
 *
 * - A start that has already been attempted, or a restart already in it, has
 *   nothing to undo, only a stop to ask for; the request is marked instead, so
 *   that the word it finally gets says it was cancelled rather than describing
 *   what the unit happened to do.
 *
 * A stop is refused: undoing a stop is starting again, which is a new request
 * with its own number, not a cancel.
 */
int hs_ctl_cancel_job(struct hs_control *ctl, unsigned long job, char *why,
                      size_t cap)
{
    struct hs_ctl_wait *w = NULL;
    struct hs_service *svc;
    size_t i;
    size_t k;

    for (i = 0; i < HS_CTL_MAX_CONNS; i++)
        if (ctl->waits[i].used && ctl->waits[i].job == job)
            w = &ctl->waits[i];
    if (!w) {
        (void)snprintf(why, cap, "no such job");
        return -ENOENT;
    }
    if (w->verb == HS_CTL_WAIT_STOP) {
        (void)snprintf(why, cap, "a stop is not cancelled, it is answered");
        return -EPERM;
    }
    svc = hs_supervisor_find(ctl->sup, w->unit);
    if (!svc) {
        (void)snprintf(why, cap, "no such unit");
        return -ENOENT;
    }
    if (w->want == HS_CTL_WAIT_START && w->queued && svc->park.used) {
        char unit[HS_SERVICE_NAME_MAX];

        (void)snprintf(unit, sizeof(unit), "%s", w->unit);
        (void)hs_supervisor_stop(svc->sup, svc);
        for (k = 0; k < HS_CTL_MAX_CONNS; k++) {
            struct hs_ctl_wait *o = &ctl->waits[k];

            if (!o->used || o->want != HS_CTL_WAIT_START || !o->queued ||
                strcmp(o->unit, unit) != 0)
                continue;
            wait_answer(ctl, o, false, "the request was cancelled");
        }
        return 0;
    }
    w->cancelled = true;
    (void)hs_supervisor_stop(svc->sup, svc);
    return 0;
}
