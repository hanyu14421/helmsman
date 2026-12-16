/*
 * Chain-to=: one edge per unit, resolved after every unit is loaded, and the
 * one place a chain cycle is refused -- every edge of it.
 *
 * It lives apart from deps.c because it is a different graph: dependencies
 * decide what may start and in which order, a chain decides what one unit's end
 * hands to the next. They share only the name lookup.
 */
#include "helmsman/compat.h"
#include "helmsman/log.h"
#include "helmsman/service.h"
#include "helmsman/supervise.h"

#include "supervisor-internal.h"

#include <stddef.h>
#include <string.h>

/* Chain-to=: one edge per unit, dinit's key, resolved here because the unit it
 * names may be loaded after this one. A chain is a functional graph -- every
 * unit has at most one -- so a cycle is a walk that comes back onto itself, and
 * it is refused by cutting every edge of the ring.
 *
 * Why refuse rather than guard at run time: a ring would restart a unit every
 * time it ends, forever, and this manager has no start rate limiter. A
 * dependency cycle shows up as an ordering nobody can satisfy; a chain cycle is
 * invisible in the start order, so nothing else would catch it. */
void hs_supervisor_resolve_chains(struct hs_supervisor *sup)
{
    size_t i;
    bool self_bad = false;
    bool cycle_bad = false;

    for (i = 0; i < sup->count; i++) {
        struct hs_service *svc = sup->services[i];
        struct hs_service *t;

        svc->chain = NULL;
        if (!svc->cfg.chain_to)
            continue;
        t = hs_service_find_by_name(sup, svc->cfg.chain_to);
        if (!t) {
            /* Not a warning: units are re-linked after every load, so the name
             * may simply not be here yet. */
            hs_log(HS_LOG_DEBUG, "service %s: Chain-to= names %s, which is not "
                                 "defined yet", svc->name, svc->cfg.chain_to);
            continue;
        }
        if (t == svc) {
            self_bad = true;
            if (!sup->chain_self_reported)
                hs_log(HS_LOG_ERR, "service %s: Chain-to= names itself",
                       svc->name);
            continue;
        }
        svc->chain = t;
    }
    /* Tortoise and hare, per unit. Asking "does the walk from here come back to
     * here" is not enough: x -> y -> z -> y is a ring that never returns to x,
     * and that is exactly the shape a person writes by adding one line to a
     * working pair. */
    for (i = 0; i < sup->count; i++) {
        struct hs_service *a = sup->services[i];
        struct hs_service *b = a;
        struct hs_service *entry;
        struct hs_service *last;
        struct hs_service *p;

        for (;;) {
            if (!b || !b->chain)
                break; /* a clean tail: nothing to stop */
            a = a->chain;
            b = b->chain->chain;
            if (a == b) {
                /* Both are inside a ring now. Walk from the head to find where
                 * the tail meets it -- that node is on the ring, and the edge
                 * that closes onto it is the one a report can name. */
                entry = sup->services[i];
                while (entry != a) {
                    entry = entry->chain;
                    a = a->chain;
                }
                cycle_bad = true;
                for (last = entry; last->chain != entry; last = last->chain)
                    ;
                if (!sup->chain_cycle_reported)
                    hs_log(HS_LOG_ERR,
                           "chain cycle: %s: Chain-to= %s closes it, refused",
                           last->name, entry->name);
                last = entry;
                /* Every edge of the ring goes, not just the closing one: which
                 * edge a single walk cuts depends on where it started, and a
                 * ring that fires one hop on one machine and none on another is
                 * two behaviours wearing one config. */
                do {
                    p = last->chain;
                    last->chain = NULL;
                    last = p;
                } while (last && last != entry);
                break;
            }
        }
    }
    /* One report per bad load: a later clean load may report again. */
    sup->chain_self_reported = self_bad;
    sup->chain_cycle_reported = cycle_bad;
}

