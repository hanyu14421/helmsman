/*
 * Commands that are not answered yet.
 *
 * A .mount start or stop hands its mount(2)/umount2(2) to a helper child
 * (DESIGN 10.0.3): the manager keeps turning, the client keeps waiting, and the
 * reply is written when the unit settles. This file is the table of those
 * waits -- separate from commands.c because "what a command means" and "who is
 * still owed an answer" are two responsibilities, and the second one has a
 * lifetime: a connection can go away while its command keeps running.
 *
 * This file is also where the job's own account of itself will live. Two
 * authorities, neither overruling the other (DESIGN 9.1.2): the four-state
 * machine says what the service is, this table says how far the operation
 * got, and a service word is an *input* here -- never the verdict. So the
 * rules to keep in mind before editing below:
 *
 *   - a job never writes svc->rt.state; the command's own action does that;
 *   - a service word never finishes a job by itself; the verb's completion
 *     condition does, and that judgement belongs in this file;
 *   - a finished job leaves the table for good: the number is spent, and the
 *     ending lives on only in the outcome ring.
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
#include <stdlib.h>
#include <string.h>

#include "internal.h"

struct hs_job *hs_ctl_job_open(struct hs_control *ctl, struct conn *c,
                               unsigned long id, const char *unit,
                               enum hs_job_want want)
{
    size_t i;

    for (i = 0; i < HS_CTL_MAX_JOBS; i++) {
        if (ctl->jobs[i].used)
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
        ctl->jobs[i].id = ++ctl->next_job;
        ctl->jobs[i].used = true;
        ctl->jobs[i].listener = c;
        ctl->jobs[i].proto_id = id;
        ctl->jobs[i].held_ms = hs_clock_monotonic_msec();
        ctl->jobs[i].want = want;
        ctl->jobs[i].verb = want;
        ctl->jobs[i].gen = 0;
        ctl->jobs[i].handed = false;
        ctl->jobs[i].cancelled = false;
        (void)snprintf(ctl->jobs[i].unit, sizeof(ctl->jobs[i].unit), "%s",
                       unit);
        return &ctl->jobs[i];
    }
    return NULL;
}


/*
 * Queued, read rather than stored (DESIGN 9.1.3): a start is still waiting
 * exactly while the manager has not accepted a start for its generation or a
 * later one. `gen` is the generation the request joined, so two clients behind
 * the same stop both read `queued` and both stop reading it in the same
 * instant -- which is what "one request" has to mean if `list-jobs` is to be
 * believed.
 */
bool hs_ctl_job_queued(struct hs_control *ctl, const struct hs_job *j)
{
    const struct hs_service *svc;

    if (!ctl || !j || j->gen == 0 || j->want != HS_JOB_START)
        return false;
    svc = hs_supervisor_find(ctl->sup, j->unit);
    if (!svc)
        return false;
    return svc->begun_gen < j->gen;
}

/* The verb a row says. `want` is not it: a restart turns into a start when its
 * unmount hands over, and the request is still a restart. */
static const char *job_verb(enum hs_job_want want)
{
    switch (want) {
    case HS_JOB_STOP:
        return "stop";
    case HS_JOB_START:
        return "start";
    case HS_JOB_RESTART:
        return "restart";
    }
    return "?";
}

/*
 * `list-jobs`: the jobs this manager still owes, one DATA line each. A job has
 * a number, a verb, a unit, a phase and an age, and it stops existing when the
 * operation it names ends -- which is not necessarily when its client stops
 * listening. `unattended` says exactly that: the job goes on, and its outcome
 * will be in the log rather than in somebody's terminal.
 *
 * There is still no job state machine: `phase` is read from the unit, so there
 * is nothing here that can disagree with it.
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
        const struct hs_job *j = NULL;
        const struct hs_service *svc;
        unsigned long age;
        int n;

        for (i = 0; i < HS_CTL_MAX_JOBS; i++)
            if (ctl->jobs[i].used && ctl->jobs[i].id > last &&
                (!j || ctl->jobs[i].id < j->id))
                j = &ctl->jobs[i];
        if (!j)
            return rows;
        last = j->id;
        age = (unsigned long)(now - j->held_ms);
        svc = hs_supervisor_find(ctl->sup, j->unit);
        /* Queued is the comparison and nothing else (DESIGN 9.1.3): a second
         * gate here ("and the park is in use") would let the row disagree with
         * the rule, and the rule is what `cancel` and the answer both use. */
        if (hs_ctl_job_queued(ctl, j)) {
            enum hs_wait wait = svc ? hs_service_wait(svc) : HS_WAIT_NONE;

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
                         "why=\"%s\" age=%lums%s\n",
                         j->id, job_verb(j->verb), j->unit,
                         svc ? svc->park.id : 0UL,
                         hs_service_wait_word(wait), age,
                         j->listener ? "" : " unattended");
        } else {
            n = snprintf(line, sizeof(line),
                         "JOB id=%lu verb=%s unit=%s phase=running "
                         "age=%lums%s\n",
                         j->id, job_verb(j->verb), j->unit, age,
                         j->listener ? "" : " unattended");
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

/*
 * The whole `list-done` answer: the optional count, the rows, the word.
 *
 * Refusing a count here rather than in the dispatcher keeps "what a count may
 * be" beside the ring that decides how many exist: 16 is the ring's size and
 * the only number the two places could disagree about.
 */
void hs_ctl_list_done(struct hs_control *ctl, struct conn *c,
                      const struct hs_ctl_request *req, char *reply,
                      size_t cap)
{
    size_t want = HS_OUTCOME_KEEP;
    size_t rows;
    int n;

    if (req->arg[0] != '\0') {
        char *end = NULL;
        unsigned long count;

        errno = 0;
        count = strtoul(req->arg, &end, 10);
        if (errno != 0 || end == req->arg || (end && *end != '\0') ||
            count == 0 || count > HS_OUTCOME_KEEP) {
            /* The bound is the ring's own size, spelled from the constant: a
             * hand-typed 16 here would be a second place to change it. */
            char why[64];

            (void)snprintf(why, sizeof(why),
                           "list-done takes a count from 1 to %d",
                           (int)HS_OUTCOME_KEEP);
            n = hs_ctl_reply_failed(reply, cap, req->id, why);
            if (n > 0)
                (void)hs_ctl_conn_send(ctl, c, reply, (size_t)n);
            return;
        }
        want = (size_t)count;
    }
    rows = hs_ctl_send_done(ctl, c, req->id, want, reply, cap);
    if (rows == (size_t)-1)
        return; /* the connection is gone, nothing left to answer */
    n = hs_ctl_reply_done(reply, cap, req->id,
                          rows == 0 ? "no outcomes" : "outcomes listed");
    if (n > 0)
        (void)hs_ctl_conn_send(ctl, c, reply, (size_t)n);
}

/*
 * `list-done`: what ended, one line each, oldest first.
 *
 * The rows are the log's own sentences in the shape `list-jobs` uses -- `JOB
 * id=17 verb=start unit=data.service result=ok age=120ms`, and `ACTIVATION
 * unit=data.service cause=gate result=...` for a start the machine began. One
 * record is filed by `hs_supervisor_say_outcome()` and printed here, so the
 * view cannot claim an ending the log never had. The count is a window onto
 * the ring, not a filter: there is no history before the ring's 16.
 */
size_t hs_ctl_send_done(struct hs_control *ctl, struct conn *c, unsigned long id,
                        size_t want, char *reply, size_t cap)
{
    struct hs_outcome done[HS_OUTCOME_KEEP];
    char line[HS_CTL_LINE_MAX];
    char esc[HS_CTL_LINE_MAX * 2];
    size_t rows = 0;
    size_t n_done;
    size_t i;

    n_done = hs_supervisor_recent_outcomes(ctl->sup, done, want);
    for (i = 0; i < n_done; i++) {
        const struct hs_outcome *o = &done[i];
        int n;

        if (o->kind == HS_OUTCOME_JOB) {
            if (o->ok)
                n = snprintf(line, sizeof(line),
                             "JOB id=%lu verb=%s unit=%s result=ok age=%lums\n",
                             o->job, o->verb, o->unit, o->age_ms);
            else
                n = snprintf(line, sizeof(line),
                             "JOB id=%lu verb=%s unit=%s result=failed "
                             "reason=\"%s\" age=%lums\n",
                             o->job, o->verb, o->unit, o->why, o->age_ms);
        } else {
            if (o->ok)
                n = snprintf(line, sizeof(line),
                             "ACTIVATION unit=%s cause=%s result=ok "
                             "age=%lums\n",
                             o->unit, o->cause, o->age_ms);
            else
                n = snprintf(line, sizeof(line),
                             "ACTIVATION unit=%s cause=%s result=failed "
                             "reason=\"%s\" age=%lums\n",
                             o->unit, o->cause, o->why, o->age_ms);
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
    return rows;
}

/* Answer a job, say in the log what became of it, then forget it.
 *
 * The answer and the record are two different things. The record is written
 * whether or not anybody is still listening: a client that closed its socket
 * did not cancel anything (DESIGN 10.0.3), and a job that outlived its listener
 * has to say how it ended -- otherwise the only trace of an operation nobody
 * watched is the unit's own state, which is the implicit answer this layer
 * exists to remove. The slot is freed before the send, so a send that drops the
 * client cannot find a job pointing at a dead conn. */
void hs_ctl_job_end(struct hs_control *ctl, struct hs_job *j, bool ok,
                    const char *text)
{
    char reply[HS_CTL_LINE_MAX];
    struct conn *listener = j->listener;
    unsigned long proto = j->proto_id;
    struct hs_outcome o;
    int n;

    j->used = false;
    j->listener = NULL;
    /* The record, then the answer: the log line and the ring entry are the
     * same sentence, written by the one function that knows how to say it. */
    o.kind = HS_OUTCOME_JOB;
    o.job = j->id;
    (void)snprintf(o.verb, sizeof(o.verb), "%s", job_verb(j->verb));
    (void)snprintf(o.unit, sizeof(o.unit), "%s", j->unit);
    o.cause[0] = '\0';
    o.ok = ok;
    (void)snprintf(o.why, sizeof(o.why), "%s", text ? text : "");
    o.age_ms = (unsigned long)(hs_clock_monotonic_msec() - j->held_ms);
    hs_supervisor_say_outcome(ctl->sup, &o);
    if (!listener)
        return;
    n = ok ? hs_ctl_reply_done(reply, sizeof(reply), proto, text)
           : hs_ctl_reply_failed(reply, sizeof(reply), proto, text);
    if (n > 0)
        (void)hs_ctl_conn_send(ctl, listener, reply, (size_t)n);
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
    /* Everything from here is what came of the start, and it is not the
     * control plane's word to choose: the same start said out loud by an
     * activation line gets the same sentence from the same function. */
    if (!hs_service_outcome(svc, why, whycap))
        return false;
    if (rc < 0 && rc != -EBUSY) {
        (void)hs_strerror(-rc, why, whycap);
        return false;
    }
    return true;
}

void hs_ctl_detach_jobs(struct hs_control *ctl, const struct conn *c)
{
    size_t i;

    for (i = 0; i < HS_CTL_MAX_JOBS; i++) {
        struct hs_job *j = &ctl->jobs[i];

        if (!j->used || j->listener != c)
            continue;
        /* Nobody is left to read the answer. The job keeps running: a closed
         * connection is not a cancellation, only a stop request is (DESIGN
         * 10.0.3). Its answer is dropped when it comes, its outcome line is
         * not -- which is the whole difference between a job and a reply. */
        j->listener = NULL;
        hs_log(HS_LOG_INFO, "job %lu %s %s: the client left, the job goes on",
               j->id, job_verb(j->verb), j->unit);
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
    for (i = 0; i < HS_CTL_MAX_JOBS; i++) {
        struct hs_job *j = &ctl->jobs[i];
        char why[HS_CTL_LINE_MAX];
        bool ok;

        if (!j->used || !j->handed || j->want != HS_JOB_START ||
            strcmp(j->unit, svc->name) != 0)
            continue;
        if (j->cancelled) {
            hs_ctl_job_end(ctl, j, false, "the request was cancelled");
            continue;
        }
        if (svc->park.used || svc->rt.state == HS_SVC_STARTING ||
            svc->rt.state == HS_SVC_STOPPING)
            continue;
        /* Asked to start, and the unit went down instead: `hs_ctl_start_ok()`
         * answers with the unit's own word, which is not `ok` -- the attempt
         * the stop ended is not a start, and a mount that was refused was not
         * mounted. */
        ok = hs_ctl_start_ok(svc, 0, why, sizeof(why));
        hs_ctl_job_end(ctl, j, ok, why);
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
     * (HS_JOB_RESTART, -EINPROGRESS from the unmount's child handing over
     * to the mount's) stays in its slot, but the cursor has passed it, so this
     * round cannot pick it up again and call itself in a loop.
     */
    for (i = 0; i < HS_CTL_MAX_JOBS; i++) {
        struct hs_job *j = &ctl->jobs[i];
        char why[HS_CTL_LINE_MAX];

        /* `handed` only: a job the command still holds is answered by the
         * command, even when the operation finished inside the call. */
        if (!j->used || !j->handed || strcmp(j->unit, svc->name) != 0)
            continue;
        if (j->cancelled) {
            /* The stop half settled, and the start half is the half that was
             * cancelled: without this the settle sink would run it anyway, and
             * a cancelled `restart` would be exactly the restart it asked not
             * to be. */
            hs_ctl_job_end(ctl, j, false, "the request was cancelled");
            continue;
        }
        if (j->want == HS_JOB_RESTART) {
            int rc;

            /* The unmount settled; the start is the second half of the same
             * request, and it waits the same way. */
            j->want = HS_JOB_START;
            rc = hs_ctl_do_start(ctl, svc->name, why, sizeof(why));
            if (rc == -EINPROGRESS)
                continue;
            hs_ctl_job_end(ctl, j, rc == 0, rc == 0 ? "ok" : why);
            continue;
        }
        if (j->want == HS_JOB_START) {
            bool ok = hs_ctl_start_ok(svc, 0, why, sizeof(why));

            hs_ctl_job_end(ctl, j, ok, ok ? "ok" : why);
            continue;
        }
        hs_ctl_job_end(ctl, j, true, "ok");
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
    struct hs_job *j = NULL;
    struct hs_service *svc;
    size_t i;
    size_t k;

    for (i = 0; i < HS_CTL_MAX_JOBS; i++)
        if (ctl->jobs[i].used && ctl->jobs[i].id == job)
            j = &ctl->jobs[i];
    if (!j) {
        (void)snprintf(why, cap, "no such job");
        return -ENOENT;
    }
    if (j->verb == HS_JOB_STOP) {
        (void)snprintf(why, cap, "a stop is not cancelled, it is answered");
        return -EPERM;
    }
    svc = hs_supervisor_find(ctl->sup, j->unit);
    if (!svc) {
        (void)snprintf(why, cap, "no such unit");
        return -ENOENT;
    }
    if (j->want == HS_JOB_START && hs_ctl_job_queued(ctl, j)) {
        char unit[HS_SERVICE_NAME_MAX];

        (void)snprintf(unit, sizeof(unit), "%s", j->unit);
        (void)hs_supervisor_stop(svc->sup, svc);
        for (k = 0; k < HS_CTL_MAX_JOBS; k++) {
            struct hs_job *o = &ctl->jobs[k];

            if (!o->used || o->want != HS_JOB_START ||
                !hs_ctl_job_queued(ctl, o) || strcmp(o->unit, unit) != 0)
                continue;
            hs_ctl_job_end(ctl, o, false, "the request was cancelled");
        }
        return 0;
    }
    j->cancelled = true;
    (void)hs_supervisor_stop(svc->sup, svc);
    return 0;
}
