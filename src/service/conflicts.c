/*
 * Conflicts=: two units that may never be up together.
 *
 * The key is not a dependency: it decides nothing about whether a unit may
 * start, and the unit that is asked for always gets its way. What it does
 * decide is the other side -- and "never both up" is a promise about a window,
 * not about a state. A unit in `stopping` still has a process; a start that
 * merely sends the stop and then proceeds has both of them running for as long
 * as the stop takes, which for a service that drains slowly is seconds.
 *
 * So the start is held: the conflicting side is stopped if it is up, and the
 * start waits either way. The wait is re-asked after every stop of the other
 * side, and every re-ask goes through hs_supervisor_start_with_deps(), so a
 * second conflict -- a third unit, a dependency that is not up yet -- is
 * answered by the same gate rather than by a second copy of this rule.
 */
#include "helmsman/compat.h"
#include "helmsman/log.h"
#include "helmsman/service.h"
#include "helmsman/supervise.h"

#include "supervisor-internal.h"

/* Returns true when this start has to wait: either a conflicting unit is up
 * (it is stopped here, and its end is what we wait for) or it is already on
 * its way down. A stop already in flight is not asked twice -- that would
 * restart its budget -- but it is still a process, so it is still a wait. */
bool hs_conflicts_hold(struct hs_supervisor *sup, struct hs_service *svc)
{
    size_t i;
    bool held = false;

    for (i = 0; i < svc->ncon; i++) {
        struct hs_service *c = svc->con[i];

        if (c->rt.state == HS_SVC_STOPPING) {
            held = true;
            continue;
        }
        if (c->rt.state != HS_SVC_STARTED && c->rt.state != HS_SVC_STARTING)
            continue;
        hs_log(HS_LOG_NOTICE, "service %s: conflicts with %s, stopping it",
               svc->name, c->name);
        (void)hs_supervisor_stop(sup, c);
        held = true;
    }
    return held;
}

/* The other half: a unit has finished stopping, so everything that was held
 * back by a conflict with it may try again. The flag is cleared before the
 * attempt, because the attempt may set it again -- against a different unit,
 * or against this one after a restart.
 *
 * Called once per stop, from the tail of hs_service_after_stop(), after the
 * state is final and before anything can bring this unit back. */
void hs_conflicts_wake(struct hs_supervisor *sup, struct hs_service *svc)
{
    size_t i;

    if (sup->shutting_down)
        return;
    for (i = 0; i < svc->ncon; i++) {
        struct hs_service *c = svc->con[i];

        if (!c->waiting_conflicts)
            continue;
        c->waiting_conflicts = false;
        (void)hs_supervisor_start_with_deps(sup, c);
    }
}
