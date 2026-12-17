/*
 * Dependencies: resolve names to services, gate starts on them, and stop
 * dependents before what they depend on.
 *
 * Semantics are dinit's, spelled with systemd's keys:
 *   Requires=    start it first; if it fails, we do not start at all
 *   Depends-ms=  it must reach started once; later failure does not matter
 *   Wants=       try it; failure is logged and ignored
 *
 * A dependency that has not reached its target state does not block the loop:
 * the dependent is parked with waiting_deps and every state change calls
 * hs_deps_notify(), which re-runs the gate. That is the whole scheduler --
 * no job objects, no queues of transitions.
 */
#include "helmsman/compat.h"
#include "helmsman/install.h"
#include "helmsman/log.h"
#include "helmsman/service.h"
#include "helmsman/supervise.h"

#include "supervisor-internal.h"

#include "core/alloc.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define HS_SERVICE_SUFFIX ".service"

/* "sshd" and "sshd.service" name the same unit: the file name keeps the
 * suffix, but nobody wants to type it in Requires=. */
bool hs_unit_name_eq(const char *a, const char *b)
{
    size_t la = strlen(a);
    size_t lb = strlen(b);
    const size_t sl = sizeof(HS_SERVICE_SUFFIX) - 1;

    if (la > sl && strcmp(a + la - sl, HS_SERVICE_SUFFIX) == 0)
        la -= sl;
    if (lb > sl && strcmp(b + lb - sl, HS_SERVICE_SUFFIX) == 0)
        lb -= sl;
    return la == lb && strncmp(a, b, la) == 0;
}

struct hs_service *hs_service_find_by_name(
    const struct hs_supervisor *sup, const char *name)
{
    size_t i;

    for (i = 0; i < sup->count; i++) {
        if (hs_unit_name_eq(sup->services[i]->name, name))
            return sup->services[i];
    }
    return NULL;
}

struct hs_service *hs_supervisor_find(struct hs_supervisor *sup,
                                      const char *name)
{
    if (!sup || !name || name[0] == '\0')
        return NULL;
    return hs_service_find_by_name(sup, name);
}

static int link_list(struct hs_supervisor *sup, struct hs_service *svc,
                     const struct hs_strvec *names, struct hs_service **dst,
                     size_t *ndst, bool required)
{
    size_t i;
    int rc = 0;

    for (i = 0; i < names->len; i++) {
        const char *name = names->items[i];
        struct hs_service *dep = hs_service_find_by_name(sup, name);

        if (!dep || dep == svc) {
            if (required) {
                hs_log(HS_LOG_ERR, "service %s: requires %s, which %s", svc->name,
                       name, dep ? "is itself" : "is not defined");
                svc->dep_missing = true;
                rc = -ENOENT;
            } else {
                hs_log(HS_LOG_WARN, "service %s: wants %s, which %s", svc->name,
                       name, dep ? "is itself" : "is not defined");
            }
            continue;
        }
        if (*ndst >= HS_DEPS_MAX) {
            hs_log(HS_LOG_ERR, "service %s: more than %d dependencies on %s",
                   svc->name, HS_DEPS_MAX, name);
            if (required) {
                svc->dep_missing = true;
                rc = -ENOSPC;
            } else {
                /* Wants= is the one list whose meaning is "try": a unit that
                 * was started anyway has honoured the word. It is still an
                 * error to log -- dropping a name in silence is how a limit
                 * becomes a behaviour nobody can see. */
                hs_log(HS_LOG_ERR,
                       "service %s: Wants= is full, %s was not recorded; the "
                       "unit will start without trying it",
                       svc->name, name);
            }
            continue;
        }
        dst[(*ndst)++] = dep;
    }
    return rc;
}

static bool has_service(struct hs_service **list, size_t n,
                        struct hs_service *svc)
{
    size_t i;

    for (i = 0; i < n; i++) {
        if (list[i] == svc)
            return true;
    }
    return false;
}

/* Conflicts=: "these two may not both be up" is not a direction, so the edge
 * goes into both lists and one declaration covers starting either of them.
 * Written once per pair -- a unit may not conflict with itself, and that is
 * refused at load time, so this cannot double a unit into its own list. */
static void link_conflicts(struct hs_supervisor *sup)
{
    size_t i, k;

    for (i = 0; i < sup->count; i++) {
        struct hs_service *svc = sup->services[i];

        for (k = 0; k < svc->cfg.conflicts.len; k++) {
            const char *name = svc->cfg.conflicts.items[k];
            struct hs_service *other = hs_service_find_by_name(sup, name);

            if (!other || other == svc) {
                /* Same reasoning as link_triggers: a name missing at this
                 * link may be the unit that is loading next. The unit itself
                 * is the one that reports a conflict that cannot be resolved:
                 * /run/helmsman never sees it, so nothing is silently wrong. */
                hs_log(HS_LOG_DEBUG, "service %s: conflicts with %s, which %s",
                       svc->name, name, other ? "is itself" : "is not loaded yet");
                continue;
            }
            if (has_service(svc->con, svc->ncon, other) &&
                has_service(other->con, other->ncon, svc))
                continue;
            /* Both sides or neither. Checking the ceiling per side let a pair
             * be recorded in one direction and dropped in the other, and then
             * which unit refused to start depended on which one was asked
             * first: `start A` saw no conflict and `start B` did. A conflict is
             * symmetric by definition, so an edge that fits on one side only is
             * not an edge -- neither promise can be kept. */
            if (svc->ncon >= HS_DEPS_MAX || other->ncon >= HS_DEPS_MAX) {
                hs_log(HS_LOG_ERR,
                       "service %s: cannot record the conflict with %s: %s is "
                       "full; neither unit will start",
                       svc->name, other->name,
                       svc->ncon >= HS_DEPS_MAX ? svc->name : other->name);
                svc->deps_incomplete = true;
                other->deps_incomplete = true;
                continue;
            }
            svc->con[svc->ncon++] = other;
            other->con[other->ncon++] = svc;
        }
    }
}

/* OnFailure= / OnSuccess=: a trigger, resolved one way. The unit named may not
 * exist yet (it can be loaded later, before this one ends), so a miss is a
 * warning now and a re-link at load time picks it up. */
static void link_triggers(struct hs_supervisor *sup, struct hs_service *svc,
                          const struct hs_strvec *names,
                          struct hs_service **dst, size_t *ndst,
                          const char *key)
{
    size_t i;

    *ndst = 0;
    for (i = 0; i < names->len; i++) {
        const char *name = names->items[i];
        struct hs_service *dep = hs_service_find_by_name(sup, name);

        if (!dep || dep == svc) {
            /* Not a warning: deps are re-linked after every load, so a name
             * that is missing now may simply not be loaded yet. What is
             * actionable is the unit that fires with an empty list, and that
             * says so where it fires. */
            hs_log(HS_LOG_DEBUG, "service %s: %s names %s, which %s", svc->name,
                   key, name, dep ? "is itself" : "is not defined yet");
            continue;
        }
        if (has_service(dst, *ndst, dep))
            continue;
        if (*ndst >= HS_DEPS_MAX) {
            /* Was: dropped with no trace at all. A unit that says "on failure
             * run these" and then does not is worse than one that refuses. */
            hs_log(HS_LOG_ERR,
                   "service %s: %s cannot hold %s: more than %d triggers; the "
                   "unit will not start", svc->name, key, name, HS_DEPS_MAX);
            svc->deps_incomplete = true;
            continue;
        }
        dst[(*ndst)++] = dep;
    }
}


/* RequiresMountsFor= names paths, and a path is not a unit: what the unit
 * needs is whoever mounts that path, or any of its parents, because opening
 * /srv/data walks through /srv. The name for a path is exactly what a mount
 * unit's own name would be (hs_unit_mount_name: the escaped Where=), so the
 * resolution is the one Requires= already does once the translation is made.
 *
 * A path with no unit behind it is skipped, not refused: systemd ignores it
 * too, and a tree whose fstab does not mount half the paths a unit mentions
 * would otherwise refuse to load the unit at all. A relative path is a
 * warning for the same reason it is a warning in systemd -- it cannot name a
 * mount point, so there is nothing to resolve. */
static int link_mounts_for(struct hs_supervisor *sup, struct hs_service *svc)
{
    const struct hs_strvec *paths = &svc->cfg.requires_mounts_for;
    size_t i;
    int rc = 0;

    for (i = 0; i < paths->len; i++) {
        char dir[512];
        const char *path = paths->items[i];

        if (path[0] != '/') {
            hs_log(HS_LOG_WARN,
                   "service %s: RequiresMountsFor= wants an absolute path, "
                   "ignoring %s",
                   svc->name, path);
            continue;
        }
        if (strlen(path) >= sizeof(dir)) {
            hs_log(HS_LOG_WARN,
                   "service %s: RequiresMountsFor= path too long, ignoring %s",
                   svc->name, path);
            continue;
        }
        (void)snprintf(dir, sizeof(dir), "%s", path);
        for (;;) {
            char esc[HS_UNIT_NAME_MAX];
            char name[HS_UNIT_NAME_MAX + 8];
            struct hs_service *dep;

            /* "/" has no name of its own: the root is mounted by definition
             * and there is no unit to depend on. */
            if (strcmp(dir, "/") == 0 || dir[1] == '\0')
                break;
            if (!hs_unit_name_escape(dir, esc, sizeof(esc))) {
                hs_log(HS_LOG_WARN,
                       "service %s: RequiresMountsFor= path does not fit a "
                       "unit name, ignoring %s",
                       svc->name, dir);
                break;
            }
            (void)snprintf(name, sizeof(name), "%s.mount", esc);
            dep = hs_service_find_by_name(sup, name);
            if (dep && dep != svc &&
                !has_service(svc->req, svc->nreq, dep)) {
                if (svc->nreq >= HS_DEPS_MAX) {
                    hs_log(HS_LOG_ERR,
                           "service %s: more than %d dependencies on %s",
                           svc->name, HS_DEPS_MAX, name);
                    svc->dep_missing = true;
                    rc = -ENOSPC;
                    break;
                }
                svc->req[svc->nreq++] = dep;
            }
            /* Up one level: stop at the first component. */
            {
                char *slash = strrchr(dir, '/');

                if (!slash || slash == dir)
                    dir[1] = '\0'; /* "/srv" -> "/", the loop ends above */
                else
                    *slash = '\0';
            }
        }
    }
    return rc;
}

/* One ordering edge: `waiter` may not start before `first` has. Deduped,
 * because a unit may say it twice (After=a and, from a, Before=this). */
static void add_order(struct hs_service *waiter, struct hs_service *first)
{
    size_t i;

    if (!waiter || !first || waiter == first)
        return;
    for (i = 0; i < waiter->nord; i++)
        if (waiter->ord[i] == first)
            return;
    /* No room is not a truncation to report: the edge is a "not yet", and a
     * full table already means this unit refused to start (link_list and
     * add_reverse both fail closed on their own ceilings). */
    if (waiter->nord >= HS_DEPS_MAX)
        return;
    waiter->ord[waiter->nord++] = first;
}

/* After= and Before= are the same statement seen from two sides: "A comes
 * after B" is "B comes before A". Storing it as one directed list on the waiter
 * means the gate has one shape to read and the cycle walk one kind of edge. */
static void link_order(struct hs_supervisor *sup, struct hs_service *svc)
{
    size_t i;

    for (i = 0; i < svc->cfg.after.len; i++) {
        struct hs_service *dep = hs_service_find_by_name(sup, svc->cfg.after.items[i]);

        if (!dep) {
            hs_log(HS_LOG_DEBUG, "service %s: After= names %s, which is not "
                                 "loaded yet", svc->name, svc->cfg.after.items[i]);
            continue;
        }
        add_order(svc, dep);
    }
    /* My Before= is somebody else's After=: the waiter is that unit. */
    for (i = 0; i < svc->cfg.before.len; i++) {
        struct hs_service *dep = hs_service_find_by_name(sup, svc->cfg.before.items[i]);

        if (!dep) {
            hs_log(HS_LOG_DEBUG, "service %s: Before= names %s, which is not "
                                 "loaded yet", svc->name, svc->cfg.before.items[i]);
            continue;
        }
        add_order(dep, svc);
    }
}

/* Record "when that unit stops, this one stops too". PartOf= names are not
 * gates, so a missing target is a warning, not a start blocker. */
static int add_reverse(struct hs_supervisor *sup, struct hs_service *svc,
                       const struct hs_strvec *names)
{
    size_t i;
    int rc = 0;

    for (i = 0; i < names->len; i++) {
        struct hs_service *dep = hs_service_find_by_name(sup, names->items[i]);

        if (!dep || dep == svc) {
            hs_log(HS_LOG_WARN, "service %s: %s names %s, which %s", svc->name,
                   names == &svc->cfg.binds_to ? "BindsTo" : "PartOf",
                   names->items[i], dep ? "is itself" : "is not defined");
            continue;
        }
        if (has_service(dep->rdep, dep->nrdep, svc))
            continue;
        if (dep->nrdep >= HS_DEPS_MAX) {
            /* The target cannot remember that this unit goes down with it, so
             * this unit must not come up: it would be the one left running
             * under a BindsTo= its target has no record of. */
            hs_log(HS_LOG_ERR,
                   "service %s: %s cannot record one more dependent (%d full); "
                   "%s will not start", dep->name, dep->name, HS_DEPS_MAX,
                   svc->name);
            svc->deps_incomplete = true;
            rc = -ENOSPC;
            continue;
        }
        dep->rdep[dep->nrdep++] = svc;
    }
    return rc;
}

/*
 * A cycle in the start gates is not a slow start, it is a start that can never
 * happen: with the gate recursing into a requirement's own gate, it is also an
 * endless one. Walk the hard and milestone edges once, and mark every service
 * on a loop as having a dependency that cannot be met -- nothing on the loop
 * then even tries, and everything above it fails for the honest reason.
 */
enum { CYCLE_WHITE = 0, CYCLE_GRAY, CYCLE_BLACK };

static bool cycle_visit(struct hs_supervisor *sup, size_t v,
                        unsigned char *color, char *names, size_t cap)
{
    struct hs_service *svc = sup->services[v];
    size_t k;

    color[v] = CYCLE_GRAY;
    /* Ordering edges are part of the walk: a ring of After= is a start that
     * waits for itself, which is exactly as unstartable as a ring of Requires=
     * -- and it would be found by a hang rather than by a message. */
    for (k = 0; k < svc->nreq + svc->nmil + svc->nord; k++) {
        struct hs_service *dep;
        size_t j = k;

        if (j < svc->nreq) {
            dep = svc->req[j];
        } else if ((j -= svc->nreq) < svc->nmil) {
            dep = svc->mil[j];
        } else {
            dep = svc->ord[j - svc->nmil];
        }
        size_t d;

        for (d = 0; d < sup->count && sup->services[d] != dep; d++)
            ;
        if (d >= sup->count)
            continue;
        if (color[d] == CYCLE_GRAY) {
            size_t n = strlen(names);

            svc->dep_missing = true;
            dep->dep_missing = true;
            (void)snprintf(names + n, cap - n, "%s%s -> %s", n ? ", " : "",
                           svc->name, dep->name);
            continue;
        }
        if (color[d] == CYCLE_WHITE && cycle_visit(sup, d, color, names, cap))
            svc->dep_missing = true;
    }
    color[v] = CYCLE_BLACK;
    return svc->dep_missing;
}

static void refuse_cycles(struct hs_supervisor *sup)
{
    unsigned char *color;
    char *names;
    size_t i;

    if (sup->count == 0)
        return;
    color = hs_alloc(sup->count);
    names = hs_alloc(512);
    if (!color || !names) {
        free(color);
        free(names);
        return;
    }
    memset(color, CYCLE_WHITE, sup->count);
    names[0] = '\0';
    for (i = 0; i < sup->count; i++) {
        if (color[i] == CYCLE_WHITE)
            (void)cycle_visit(sup, i, color, names, 512);
    }
    (void)snprintf(sup->cycle_names, sizeof(sup->cycle_names), "%s", names);
    if (names[0] && !sup->cycle_reported) {
        hs_log(HS_LOG_ERR, "dependency cycle: %s", names);
        sup->cycle_reported = true;
    } else if (!names[0]) {
        sup->cycle_reported = false;
    }
    free(color);
    free(names);
}

const char *hs_supervisor_cycle(const struct hs_supervisor *sup)
{
    return sup ? sup->cycle_names : "";
}

int hs_supervisor_link_deps(struct hs_supervisor *sup)
{
    size_t i;
    int rc = 0;

    if (!sup)
        return -EINVAL;
    for (i = 0; i < sup->count; i++) {
        struct hs_service *svc = sup->services[i];
        int r;

        svc->nreq = svc->nmil = svc->nwant = svc->nord = svc->nrdep = 0;
        svc->ncon = 0;
        /* Edges are being recomputed from scratch: an old "missing" verdict
         * and the failure it caused are conclusions, not facts. */
        svc->dep_missing = false;
        svc->deps_incomplete = false;
        hs_svc_clear_derived_failure(&svc->rt);
        r = link_list(sup, svc, &svc->cfg.requires, svc->req, &svc->nreq, true);
        if (rc == 0 && r < 0)
            rc = r;
        /* BindsTo= is a Requires= that also drags you down: same gate, and an
         * edge in the stop table below. Appending to req is deliberate -- the
         * gate cares that it is started, not which key asked for it. */
        r = link_list(sup, svc, &svc->cfg.binds_to, svc->req, &svc->nreq, true);
        if (rc == 0 && r < 0)
            rc = r;
        /* RequiresMountsFor= appends to req before the other gates are read:
         * the mount is a hard requirement like any other Requires=, and a
         * path that resolves to nothing adds nothing. */
        r = link_mounts_for(sup, svc);
        if (rc == 0 && r < 0)
            rc = r;
        r = link_list(sup, svc, &svc->cfg.depends_ms, svc->mil, &svc->nmil, true);
        if (rc == 0 && r < 0)
            rc = r;
        r = link_list(sup, svc, &svc->cfg.wants, svc->want, &svc->nwant, false);
        link_triggers(sup, svc, &svc->cfg.on_failure, svc->ofail, &svc->nofail,
                      "OnFailure=");
        link_triggers(sup, svc, &svc->cfg.on_success, svc->osucc, &svc->nosucc,
                      "OnSuccess=");
    }
    /* Conflicts= after every name is resolvable one way: it writes into both
     * units' lists, so it cannot run inside the per-unit loop above. */
    link_conflicts(sup);
    for (i = 0; i < sup->count; i++)
        link_order(sup, sup->services[i]);
    hs_supervisor_resolve_chains(sup);
    /* Reverse stop edges come from BindsTo= and PartOf= only. Requires= is a
     * start gate: the dependent keeps running if the dependency is stopped,
     * which is what systemd does and what a reader of Requires= expects. A
     * Depends-ms= is satisfied once, and a Wants= is not binding at all. */
    for (i = 0; i < sup->count; i++) {
        struct hs_service *svc = sup->services[i];

        if (add_reverse(sup, svc, &svc->cfg.binds_to) < 0)
            rc = rc == 0 ? -ENOSPC : rc;
        if (add_reverse(sup, svc, &svc->cfg.part_of) < 0)
            rc = rc == 0 ? -ENOSPC : rc;
    }
    sup->deps_linked = true;
    refuse_cycles(sup);
    return rc;
}

static void stop_dependents(struct hs_supervisor *sup, struct hs_service *svc,
                            unsigned depth, bool failed)
{
    size_t i;

    if (depth > sup->count)
        return; /* a cycle we should have refused at load time; do not hang */
    for (i = 0; i < svc->nrdep; i++) {
        struct hs_service *dep = svc->rdep[i];

        if (dep == svc || dep->rt.state == HS_SVC_STOPPED)
            continue;
        if (failed)
            hs_log(HS_LOG_WARN, "service %s: stopping, %s failed", dep->name,
                   svc->name);
        else
            hs_log(HS_LOG_NOTICE, "service %s: stopping, %s is going down",
                   dep->name, svc->name);
        (void)hs_supervisor_stop(sup, dep);
        stop_dependents(sup, dep, depth + 1, failed);
    }
}

void hs_supervisor_stop_dependents(struct hs_supervisor *sup,
                                   struct hs_service *svc)
{
    if (!sup || !svc)
        return;
    stop_dependents(sup, svc, 0, false);
}

/* The failure half: same edges, same order, different wording in the log. */
void hs_supervisor_fail_dependents(struct hs_supervisor *sup,
                                   struct hs_service *svc)
{
    if (!sup || !svc)
        return;
    stop_dependents(sup, svc, 0, true);
}
