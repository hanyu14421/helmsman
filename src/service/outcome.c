/*
 * What came of a start.
 *
 * A start a person asked for ends in a job's answer line; a start the machine
 * began has nobody to answer, and until this file existed its outcome was only
 * readable by inferring it from the state words that followed. Both are the
 * same question -- did it come up, and if not, why -- so both are answered by
 * one function, and the two lines differ only in who they name as the cause.
 *
 * The mark is set where the decision is made, not where the start is issued:
 * the restart policy parks a unit for 200ms and starts it from a timer, and a
 * mark set at the start would have to be remembered across that gap by the
 * timer's owner instead of by the unit it belongs to.
 */
#include "helmsman/compat.h"

#include "helmsman/clock.h"
#include "helmsman/log.h"
#include "helmsman/mount.h"
#include "helmsman/service.h"
#include "helmsman/strerror.h"
#include "helmsman/supervise.h"

#include <errno.h>
#include <stdio.h>

#include "supervisor-internal.h"

/* The record's word fields are wider than any word the two producers write;
 * if one ever outgrew them, every copy would be cut in silence. */
hs_static_assert(HS_OUTCOME_WORD_MAX > HS_OUTCOME_WORD_LONGEST,
                 "a verb or cause word must fit beside its NUL");

const char *hs_activation_word(enum hs_activation act)
{
    switch (act) {
    case HS_ACT_NONE:
        return "none";
    case HS_ACT_BOOT:
        return "boot";
    case HS_ACT_GATE:
        return "gate";
    case HS_ACT_ASK:
        return "ask";
    case HS_ACT_TRIGGER:
        return "trigger";
    case HS_ACT_SOCKET:
        return "socket";
    case HS_ACT_TIMER:
        return "timer";
    case HS_ACT_RESTART:
        return "restart";
    }
    return "?";
}

void hs_service_activate_mark(struct hs_service *svc, enum hs_activation act)
{
    if (!svc || act == HS_ACT_NONE || svc->act != HS_ACT_NONE)
        return;
    svc->act = act;
    svc->act_ms = hs_clock_monotonic_msec();
}

bool hs_service_outcome(const struct hs_service *svc, char *why, size_t cap)
{
    const char *word;

    /* A stop that arrived before the unit came up is not a failure of the
     * unit, and it is not `ok` either: the start was ended, by a request, and
     * saying "failed" would blame the unit for obeying. Checked first because
     * the state it leaves behind (stopped, not failed) matches "never began". */
    if (svc->rt.state == HS_SVC_STOPPED && svc->stop_requested &&
        !hs_state_is_failed(&svc->rt)) {
        (void)snprintf(why, cap, "the start was cancelled by a stop");
        return false;
    }
    /* "A requirement did not come up" and "this unit did not come up" are
     * different facts, and only the first is the dependencies' fault. */
    if (svc->rt.reason == HS_STOP_DEPFAILED) {
        (void)snprintf(why, cap, "dependency failed");
        return false;
    }
    if (hs_state_is_failed(&svc->rt)) {
        /* The unit's own word, the one `status` prints: mount(2)'s errno for a
         * .mount, the stop reason for a process. One word for one fact. */
        word = svc->cfg.kind == HS_UNIT_MOUNT
                   ? hs_mount_reason_name(svc->mount_reason)
                   : hs_stop_reason_name(svc->rt.reason);
        (void)snprintf(why, cap, "%s", word);
        return false;
    }
    (void)snprintf(why, cap, "ok");
    return true;
}

/*
 * Say how a manager-initiated start ended, once.
 *
 * `rc` is the return value of the start call when the caller has one: a start
 * that was refused on the spot (a mask, a supervisor on its way down) never
 * moves the state machine, so there is no transition to hang the line on and
 * the reason is the errno. Zero means "read it off the state".
 *
 * A start that is still on its way says nothing and keeps its mark: parked on
 * a Gate=, queued behind a stop, waiting for a mount's child.
 */
void hs_service_activation_report(struct hs_service *svc, int rc)
{
    /* The record's own width: one word for the field's size, so a why that
     * fits the answer cannot be truncated on the way into the ring. */
    char why[HS_OUTCOME_WHY_MAX];
    struct hs_outcome o;
    bool ok;

    if (!svc || svc->act == HS_ACT_NONE)
        return;
    /* A shutdown ends starts for a reason that is not the unit's: the line
     * would read as a failure of every unit still coming up. */
    if (svc->sup && svc->sup->shutting_down) {
        svc->act = HS_ACT_NONE;
        return;
    }
    if (svc->rt.state == HS_SVC_STARTED) {
        ok = true;
        (void)snprintf(why, sizeof(why), "ok");
    } else if (svc->rt.state == HS_SVC_STOPPED) {
        /* "Stopped" is two different facts: a request that never began, and a
         * one-shot that ran and is already gone. A request still on its way
         * leaves one of the three marks `hs_service_wait()` reads -- parked
         * behind a stop, a Gate=, a conflict -- and says nothing until one of
         * them clears. With no mark left, the start happened: this is the
         * oneshot path, where the state went starting -> stopped without ever
         * reading `started`, and answering it "failed" because the unit is not
         * up would be reading a clean exit as a failure. */
        if (svc->park.used || svc->waiting_deps || svc->waiting_conflicts)
            return;
        if (rc < 0 && rc != -EAGAIN && rc != -EBUSY && rc != -EINPROGRESS) {
            (void)hs_strerror(-rc, why, sizeof(why));
            ok = false;
        } else {
            ok = hs_service_outcome(svc, why, sizeof(why));
        }
    } else {
        return; /* starting or stopping: still on its way */
    }
    o.kind = HS_OUTCOME_ACTIVATION;
    o.job = 0;
    o.verb[0] = '\0';
    (void)snprintf(o.unit, sizeof(o.unit), "%s", svc->name);
    (void)snprintf(o.cause, sizeof(o.cause), "%s",
                   hs_activation_word(svc->act));
    o.ok = ok;
    (void)snprintf(o.why, sizeof(o.why), "%s", why);
    o.age_ms = (unsigned long)(hs_clock_monotonic_msec() - svc->act_ms);
    hs_supervisor_say_outcome(svc->sup, &o);
    svc->act = HS_ACT_NONE;
}

/*
 * The one door an ending goes through: the log line and the ring entry are
 * written here, from the same record, so `list-done` cannot say something the
 * log did not say.
 */
void hs_supervisor_say_outcome(struct hs_supervisor *sup,
                               const struct hs_outcome *o)
{
    if (!o)
        return;
    /* Said first, filed second: the line is the record, and a manager whose
     * ring is not there (a control plane opened without a supervisor) must
     * still say what happened rather than lose it in silence. */
    if (o->kind == HS_OUTCOME_JOB) {
        if (o->ok)
            hs_log(HS_LOG_NOTICE, "job %lu %s %s result=ok age=%lums", o->job,
                   o->verb, o->unit, o->age_ms);
        else
            hs_log(HS_LOG_NOTICE,
                   "job %lu %s %s result=failed reason=\"%s\" age=%lums",
                   o->job, o->verb, o->unit, o->why, o->age_ms);
    } else {
        if (o->ok)
            hs_log(HS_LOG_NOTICE, "activation %s cause=%s result=ok age=%lums",
                   o->unit, o->cause, o->age_ms);
        else
            hs_log(HS_LOG_NOTICE,
                   "activation %s cause=%s result=failed reason=\"%s\" "
                   "age=%lums",
                   o->unit, o->cause, o->why, o->age_ms);
    }
    if (!sup)
        return;
    /* The ring: a window, oldest overwritten first. Copying the record rather
     * than its text keeps the fields the reader will print. */
    sup->done[sup->done_head] = *o;
    sup->done_head = (sup->done_head + 1) % HS_OUTCOME_KEEP;
    if (sup->done_count < HS_OUTCOME_KEEP)
        sup->done_count++;
}

size_t hs_supervisor_recent_outcomes(const struct hs_supervisor *sup,
                                     struct hs_outcome *out, size_t want)
{
    size_t i;
    size_t n;

    if (!sup || !out || want == 0)
        return 0;
    if (want > HS_OUTCOME_KEEP)
        want = HS_OUTCOME_KEEP;
    if (want > sup->done_count)
        want = sup->done_count;
    /* Oldest first: the write head points one past the newest entry, so the
     * newest kept entry is behind it and the oldest is `want` steps back. */
    for (i = 0; i < want; i++) {
        size_t slot = (sup->done_head + HS_OUTCOME_KEEP - want + i) %
                      HS_OUTCOME_KEEP;

        out[i] = sup->done[slot];
    }
    n = want;
    return n;
}

int hs_supervisor_activate(struct hs_supervisor *sup, struct hs_service *svc,
                           enum hs_activation act)
{
    int rc;

    if (!sup || !svc)
        return -EINVAL;
    hs_service_activate_mark(svc, act);
    rc = hs_supervisor_start_with_deps(sup, svc);
    /* A start that ended inside the call reported itself through the state
     * sink; one that was refused before touching the unit has to be said
     * here, or its mark would sit on the unit until the next start. */
    hs_service_activation_report(svc, rc);
    return rc;
}
