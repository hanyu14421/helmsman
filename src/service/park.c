/*
 * The park: one start that a stop owes.
 *
 * `start_pending` was a boolean that meant "somebody asked for a start while
 * this unit was going down". The boolean was true, but it was not sayable: two
 * clients could be waiting on it, a log line could not point at it, and
 * `list-jobs` had to guess that two rows describing a queued start were about
 * the same thing. The park is the same fact with a name and a number.
 *
 * It lives on the unit, not on the request, for the same reason: one stop buys
 * one start. That is also why taking it away is one operation, whoever asks.
 */
#include "helmsman/clock.h"
#include "helmsman/log.h"
#include "helmsman/supervise.h"

#include "supervisor-internal.h"

unsigned long hs_service_park(struct hs_service *svc)
{
    if (!svc)
        return 0;
    /* The second caller joins the park that is already standing; the number
     * has to stay the same or `list-jobs` would show two rows for one intent
     * and two numbers for one thing. */
    if (svc->park.used)
        return svc->park.id;
    svc->park.used = true;
    svc->park.since_ms = hs_clock_monotonic_msec();
    /* The number wraps, and that is deliberate: a park number is a *label*
     * -- printed in a row and in a log line, never handed to a client and
     * never used to address anything. Job numbers are handles: `cancel` takes
     * one, so they are spent and never reused. The rule is "a number somebody
     * can point with is never reused"; a label may come round again, and
     * refusing to park because 2^64 stops have happened would turn a cosmetic
     * bound into a start that cannot be queued at all. */
    if (svc->sup) {
        if (svc->sup->next_park == 0)
            svc->sup->next_park = 1;
        svc->park.id = svc->sup->next_park;
        svc->sup->next_park++;
    }
    hs_log(HS_LOG_DEBUG, "park %lu: %s holds a start for after its stop",
           svc->park.id, svc->name);
    return svc->park.id;
}

bool hs_service_unpark(struct hs_service *svc)
{
    if (!svc || !svc->park.used)
        return false;
    svc->park.used = false;
    hs_log(HS_LOG_DEBUG, "park %lu: %s has nothing left to start",
           svc->park.id, svc->name);
    return true;
}
