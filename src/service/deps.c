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
            if (svc->ncon < HS_DEPS_MAX && !has_service(svc->con, svc->ncon, other))
                svc->con[svc->ncon++] = other;
            if (other->ncon < HS_DEPS_MAX &&
                !has_service(other->con, other->ncon, svc))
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
        if (*ndst < HS_DEPS_MAX && !has_service(dst, *ndst, dep))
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
            hs_log(HS_LOG_ERR,
                   "service %s: more than %d dependents, ignoring %s",
                   dep->name, HS_DEPS_MAX, svc->name);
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
    for (k = 0; k < svc->nreq + svc->nmil; k++) {
        struct hs_service *dep = k < svc->nreq ? svc->req[k]
                                               : svc->mil[k - svc->nreq];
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
    if (names[0] && !sup->cycle_reported) {
        hs_log(HS_LOG_ERR, "dependency cycle: %s", names);
        sup->cycle_reported = true;
    } else if (!names[0]) {
        sup->cycle_reported = false;
    }
    free(color);
    free(names);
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

        svc->nreq = svc->nmil = svc->nwant = svc->nrdep = 0;
        svc->ncon = 0;
        /* Edges are being recomputed from scratch: an old "missing" verdict
         * and the failure it caused are conclusions, not facts. */
        svc->dep_missing = false;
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
         * all: its own Requires= must hold before it runs, or this service
         * would come up on top of something that never had its own ground.
         * -EAGAIN means the requirement is itself parked on a dependency: it
         * is on its way, and hs_deps_notify() will wake both. */
        int rc = hs_supervisor_start_with_deps(sup, dep);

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

static int gate_body(struct hs_supervisor *sup, struct hs_service *svc)
{
    bool waiting = false;
    size_t i;

    svc->waiting_deps = false;
    if (svc->dep_missing)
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
    /* Wants= is attempted, never awaited: fire and forget. But "attempted"
     * means attempted the way anybody attempts it -- through the gate -- or a
     * wanted unit whose own Requires= cannot be met comes up anyway, in a
     * state that says running about a service that has no ground under it.
     * The return value is still ignored: not waiting is the whole of what
     * Wants= means. */
    for (i = 0; i < svc->nwant; i++) {
        struct hs_service *w = svc->want[i];

        if (w->rt.state == HS_SVC_STOPPED && !hs_state_is_failed(&w->rt))
            (void)hs_supervisor_start_with_deps(sup, w);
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
     * Wants= from being an unbounded recursion. */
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

/* Conflicts= is read before the gates: "these two are never both up" is a fact
 * about the machine, not a condition this unit has to satisfy. Whatever else
 * the start would say, the other side has to be going down first, and a stop
 * that is already in flight needs nothing more.
 *
 * The conflicting unit ends like any other stop, so whatever depended on it
 * follows it down -- the same cascade a request would produce. */
static void stop_conflicts(struct hs_supervisor *sup, struct hs_service *svc)
{
    size_t i;

    for (i = 0; i < svc->ncon; i++) {
        struct hs_service *c = svc->con[i];

        if (c->rt.state != HS_SVC_STARTED && c->rt.state != HS_SVC_STARTING)
            continue;
        hs_log(HS_LOG_NOTICE, "service %s: conflicts with %s, stopping it",
               svc->name, c->name);
        (void)hs_supervisor_stop(sup, c);
    }
}

int hs_supervisor_start_with_deps(struct hs_supervisor *sup,
                                  struct hs_service *svc)
{
    int rc;

    if (!sup || !svc)
        return -EINVAL;
    if (svc->rt.state == HS_SVC_STARTED)
        return 0;
    if (svc->rt.state == HS_SVC_STOPPING) {
        /* Will be re-evaluated when the stop completes. */
        svc->start_pending = true;
        return -EBUSY;
    }
    stop_conflicts(sup, svc);
    rc = hs_deps_gate(sup, svc);
    if (rc < 0) {
        if (rc == -HS_EDEPFAILED)
            mark_failed(sup, svc);
        return rc;
    }
    return hs_supervisor_start(sup, svc);
}

/*
 * The stop edges are rdep, and rdep is built from BindsTo= and PartOf= only
 * (hs_supervisor_link_deps). Requires= is a start gate -- the dependent keeps
 * running when the requirement is stopped, and it keeps running when the
 * requirement fails: systemd says the same, and BindsTo= exists for the other
 * wish. So there is exactly one rule here and one edge set: whatever is on the
 * other end of a stop edge goes down when this service does, and it makes no
 * difference whether it was asked to stop or died.
 */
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
