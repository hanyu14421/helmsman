/*
 * The dependency gate: what has to be true before a unit may start.
 *
 * Split out of deps.c, which builds the edges; this file is the only reader of
 * them. One rule, stated once: a start is either satisfied now, refused for a
 * reason that will not change (a failed or impossible requirement), or parked
 * with waiting_deps until hs_deps_notify() runs the gate again. There is no
 * queue of jobs and no ordering pass -- the state machine is the queue.
 */
#include "helmsman/compat.h"
#include "helmsman/log.h"
#include "helmsman/service.h"
#include "helmsman/supervise.h"

#include "supervisor-internal.h"

#include <errno.h>
#include <stdio.h>

static void mark_failed(struct hs_supervisor *sup, struct hs_service *svc)
{
    if (svc->rt.state == HS_SVC_STOPPED &&
        hs_state_apply(&svc->rt, HS_EV_DEP_FAILED, NULL) == 0)
    {
        hs_log(HS_LOG_WARN, "service %s: not started, a requirement failed",
               svc->name);
        hs_service_announce(svc, true);
        /* It never ran, but its own stop edges still point at running
         * services: a part of something that failed to come up is a part of
         * nothing. */
        hs_supervisor_fail_dependents(sup, svc);
    }
}

/*
 * A dependency is satisfied when it is started -- or, for a oneshot, when it
 * has finished cleanly. An oneshot that completed is done, not pending: it
 * must not be run a second time just because somebody depends on it, and it
 * must not block the dependent forever.
 */
static bool dep_satisfied(const struct hs_service *dep)
{
    if (dep->rt.state == HS_SVC_STARTED)
        return true;
    if (dep->cfg.type != HS_SVC_TYPE_ONESHOT)
        return false;
    return dep->rt.state == HS_SVC_STOPPED && !hs_state_is_failed(&dep->rt) &&
           dep->rt.reason == HS_STOP_NORMAL;
}

/* 0 when `dep` is up, -HS_EDEPFAILED when it is gone for good, and *waiting is
 * set when it is on its way. */
static int wait_for(struct hs_supervisor *sup, struct hs_service *dep,
                    bool *waiting)
{
    if (dep_satisfied(dep))
        return 0;
    if (hs_state_is_failed(&dep->rt))
        return -HS_EDEPFAILED;
    if (dep->rt.state == HS_SVC_STOPPED) {
        /* A requirement is started the way anybody starts a service, gate and
         * all: its own Gate= must hold before it runs, or this service
         * would come up on top of something that never had its own ground.
         * -EAGAIN means the requirement is itself parked on a dependency: it
         * is on its way, and hs_deps_notify() will wake both. */
        int rc = hs_supervisor_activate(sup, dep, HS_ACT_GATE);

        if (rc == -HS_EDEPFAILED || rc == -ESHUTDOWN)
            return -HS_EDEPFAILED;
        /* -EBUSY: it is stopping and will be started again by the queued
         * request; -EAGAIN: its own gate parked it. Either way we keep
         * waiting. */
        /* The start can also end in the same call: exec fails on the spot, and
         * the requirement is already at rest with a failure. Waiting for a
         * notification that has nobody to send it -- this gate is the caller
         * that would have asked -- would park the dependent forever on a
         * requirement that will never move again. */
        if (hs_state_is_failed(&dep->rt))
            return -HS_EDEPFAILED;
    }
    if (!dep_satisfied(dep))
        *waiting = true;
    return 0;
}

/*
 * Ordering, not requesting: Order=after /Order=before  say "not before", and the only thing
 * they can wait for is a start that is already happening. A unit that nobody
 * asked to start is not a reason to wait -- systemd draws the line the same way,
 * and it is what keeps `Order=after db.service` from turning into an implicit
 * Gate= that a debug session cannot see. A unit on its way (starting, or
 * parked on its own gate) is the case that matters: two units asked for in the
 * same breath come up in the order the files asked for.
 */
static bool ordering_hold(const struct hs_service *dep)
{
    if (dep->rt.state == HS_SVC_STARTED)
        return false;
    if (dep->rt.state == HS_SVC_STARTING)
        return true;
    if (dep->rt.state != HS_SVC_STOPPED)
        return false;
    return dep->waiting_deps || dep->park.used || dep->order_pending;
}

static int gate_body(struct hs_supervisor *sup, struct hs_service *svc)
{
    bool waiting = false;
    size_t i;

    svc->waiting_deps = false;
    if (svc->dep_missing || svc->deps_incomplete)
        return -HS_EDEPFAILED;
    for (i = 0; i < svc->nreq; i++) {
        int rc = wait_for(sup, svc->req[i], &waiting);

        if (rc < 0)
            return rc;
    }
    for (i = 0; i < svc->nmil; i++) {
        int rc = wait_for(sup, svc->mil[i], &waiting);

        if (rc < 0)
            return rc;
    }
    /* Ordering: whichever of these is on its way must land first. A wait here
     * is the same park as a dependency wait, and hs_deps_notify() re-runs this
     * gate when anything changes. */
    for (i = 0; i < svc->nord; i++) {
        if (ordering_hold(svc->ord[i]))
            waiting = true;
    }
    /* Ask= is attempted, never awaited: fire and forget. But "attempted"
     * means attempted the way anybody attempts it -- through the gate -- or a
     * wanted unit whose own Gate= cannot be met comes up anyway, in a
     * state that says running about a service that has no ground under it.
     * The return value is still ignored: not waiting is the whole of what
     * Ask= means. */
    for (i = 0; i < svc->nwant; i++) {
        struct hs_service *w = svc->want[i];

        if (w->rt.state == HS_SVC_STOPPED && !hs_state_is_failed(&w->rt))
            (void)hs_supervisor_activate(sup, w, HS_ACT_ASK);
    }
    if (waiting) {
        svc->waiting_deps = true;
        return -EAGAIN;
    }
    return 0;
}

int hs_deps_gate(struct hs_supervisor *sup, struct hs_service *svc)
{
    int rc;

    if (!sup || !svc)
        return -EINVAL;
    /* Deciding this unit's gate again while it is being decided is not a
     * second question, it is the same one: answer it where it is already
     * being answered. Refusing instead of re-entering is what keeps a ring of
     * Ask= from being an unbounded recursion. */
    if (svc->gating)
        return -EAGAIN;
    svc->gating = true;
    rc = gate_body(sup, svc);
    svc->gating = false;
    return rc;
}

void hs_deps_notify(struct hs_supervisor *sup)
{
    size_t round;

    if (!sup || sup->notifying || sup->shutting_down)
        return;
    sup->notifying = true;
    /* Each round can unblock the next layer; the graph is acyclic, so the
     * number of layers is bounded by the number of services. */
    for (round = 0; round <= sup->count; round++) {
        bool changed = false;
        size_t i;

        for (i = 0; i < sup->count; i++) {
            struct hs_service *svc = sup->services[i];
            int rc;

            if (!svc->waiting_deps)
                continue;
            rc = hs_deps_gate(sup, svc);
            if (rc == 0) {
                (void)hs_supervisor_start(sup, svc);
                changed = true;
            } else if (rc == -HS_EDEPFAILED) {
                mark_failed(sup, svc);
                changed = true;
            } else {
                changed = true; /* still waiting, but a layer moved */
            }
        }
        if (!changed)
            break;
    }
    sup->notifying = false;
}

enum hs_wait hs_service_wait(const struct hs_service *svc)
{
    if (!svc)
        return HS_WAIT_NONE;
    if (svc->park.used)
        return HS_WAIT_STOP;
    if (svc->waiting_conflicts)
        return HS_WAIT_CONFLICT;
    if (svc->waiting_deps)
        return HS_WAIT_DEPS;
    return HS_WAIT_NONE;
}

const char *hs_service_wait_word(enum hs_wait wait)
{
    switch (wait) {
    case HS_WAIT_STOP:
        /* Not "busy": the start will happen on its own, and the fix is to wait
         * for the generation in front of it -- or to wonder why a stop is
         * taking that long. */
        return "waiting for a stop to finish";
    case HS_WAIT_CONFLICT:
        return "waiting for conflicts";
    case HS_WAIT_DEPS:
        return "waiting for dependencies";
    case HS_WAIT_NONE:
        break;
    }
    return "not waiting";
}

int hs_supervisor_start_with_deps(struct hs_supervisor *sup,
                                  struct hs_service *svc)
{
    /* State the target before doing anything about it: every door to a start
     * ends here, so this is where "the manager means it up" becomes true and
     * where the generation a request belongs to is minted (DESIGN 9.1.3). */
    hs_coord_record(svc, HS_INTENT_UP);

    int rc;

    if (!sup || !svc)
        return -EINVAL;
    if (svc->rt.state == HS_SVC_STARTED)
        return 0;
    if (svc->rt.state == HS_SVC_STOPPING) {
        /* Will be re-evaluated when the stop completes. */
        (void)hs_service_park(svc);
        return -EBUSY;
    }
    /* Conflicts= is read before the gates: "these two are never both up" is a
     * fact about the machine, not a condition this unit has to satisfy. If the
     * other side is up it is stopped here; either way this start waits, because
     * a unit in `stopping` still has a process and the promise covers that
     * window too. hs_conflicts_wake() retries through this function. */
    if (hs_conflicts_hold(sup, svc)) {
        svc->waiting_conflicts = true;
        return -EAGAIN;
    }
    rc = hs_deps_gate(sup, svc);
    if (rc < 0) {
        if (rc == -HS_EDEPFAILED)
            mark_failed(sup, svc);
        return rc;
    }
    return hs_supervisor_start(sup, svc);
}

/*
 * The stop edges are rdep, and rdep is built from Bound= and Follow= only
 * (hs_supervisor_link_deps). Gate= is a start gate -- the dependent keeps
 * running when the requirement is stopped, and it keeps running when the
 * requirement fails: systemd says the same, and Bound= exists for the other
 * wish. So there is exactly one rule here and one edge set: whatever is on the
 * other end of a stop edge goes down when this service does, and it makes no
 * difference whether it was asked to stop or died.
 */
