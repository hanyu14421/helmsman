/*
 * One intent table, one step (DESIGN 9.1.3).
 *
 * Every voice that wants something from a unit -- a client, the boot, a gate,
 * Ask=, a connection, a timer, the restart policy, a cancel -- says *where the
 * unit should end up*, not what to do next. This file holds that statement and
 * the single place that turns it into an action.
 *
 * What it is not: a second state machine. The four states and their edges stay
 * in `state.c`, and `hs_state_apply()` keeps its monopoly on writing them
 * (DESIGN 9.1.2). A service word is an input here, never a verdict.
 *
 * The two counters are the whole of "is this request still waiting":
 *
 *   intent_gen   bumped whenever the intent actually changes -- two clients
 *                asking for the same thing share one generation
 *   begun_gen    bumped when the four-state machine accepts HS_EV_START, i.e.
 *                when the machine really starts doing it
 *
 * so `begun_gen < job->gen` is "not attempted yet", one comparison, at one
 * flip point. Deriving it from the park instead ("the unit is still stopping,
 * so nobody tried") was a guess one refactor away from printing `running` about
 * a start that never happened.
 */
#include <errno.h>

#include "helmsman/compat.h"
#include "helmsman/log.h"
#include "helmsman/service.h"
#include "helmsman/supervise.h"

/*
 * Record a target. Idempotent by design: asking for what is already the target
 * is not a new generation, or two clients behind one stop would each get their
 * own number and stop being recognisable as one request.
 */
void hs_coord_record(struct hs_service *svc, enum hs_intent target)
{
    if (!svc || svc->intent == target)
        return;
    /* `NONE` is "nobody has said", so the first statement about a unit is a
     * change like any other -- a client's start on a freshly loaded unit must
     * not look like the second generation of something. */
    svc->intent = target;
    svc->intent_gen++;
}

void hs_coord_want(struct hs_supervisor *sup, struct hs_service *svc,
                   enum hs_intent target)
{
    if (!sup || !svc)
        return;
    hs_coord_record(svc, target);
}

/*
 * The one decision: read the target and what the unit is, pick the next single
 * action, and let the existing executor do it. Returns what the executor said,
 * because the caller's answer is still the executor's answer -- this function
 * decides *which* action, not how it goes.
 */
int hs_coord_step(struct hs_supervisor *sup, struct hs_service *svc)
{
    if (!sup || !svc)
        return -EINVAL;
    switch (svc->intent) {
    case HS_INTENT_UP:
        /* Covers "stopped, so start it", "stopping, so park behind the stop"
         * and "already up, nothing to do" -- those three are the executor's
         * own branches, and they all mean the same target. */
        return hs_supervisor_start_with_deps(sup, svc);
    case HS_INTENT_DOWN:
        return hs_supervisor_stop(sup, svc);
    case HS_INTENT_NONE:
        break;
    }
    return 0;
}

/*
 * The unit ran and ended well, and nothing asked it to stay: the target has
 * been reached, so it goes back to DOWN rather than staying UP forever.
 *
 * This is the one place a declarative model gets wrong by itself: "wanted up"
 * against "currently stopped" looks like a difference to close, so a one-shot
 * that succeeded gets restarted for the rest of the machine's life. Intent is
 * not a fact about the world to be conserved -- it is a wish, and a wish that
 * came true is spent.
 */
void hs_coord_spend(struct hs_service *svc)
{
    if (!svc)
        return;
    if (svc->intent == HS_INTENT_UP)
        hs_coord_record(svc, HS_INTENT_DOWN);
}
