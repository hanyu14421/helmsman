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
#include "helmsman/log.h"
#include "helmsman/service.h"
#include "helmsman/supervise.h"

#include "supervisor-internal.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>

#define HS_SERVICE_SUFFIX ".service"

/* "sshd" and "sshd.service" name the same unit: the file name keeps the
 * suffix, but nobody wants to type it in Requires=. */
static bool unit_name_eq(const char *a, const char *b)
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

static struct hs_service *find_service(const struct hs_supervisor *sup,
                                       const char *name)
{
    size_t i;

    for (i = 0; i < sup->count; i++) {
        if (unit_name_eq(sup->services[i]->name, name))
            return sup->services[i];
    }
    return NULL;
}

struct hs_service *hs_supervisor_find(struct hs_supervisor *sup,
                                      const char *name)
{
    if (!sup || !name || name[0] == '\0')
        return NULL;
    return find_service(sup, name);
}

static int link_list(struct hs_supervisor *sup, struct hs_service *svc,
                     const struct hs_strvec *names, struct hs_service **dst,
                     size_t *ndst, bool required)
{
    size_t i;
    int rc = 0;

    for (i = 0; i < names->len; i++) {
        const char *name = names->items[i];
        struct hs_service *dep = find_service(sup, name);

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

/* Record "when that unit stops, this one stops too". PartOf= names are not
 * gates, so a missing target is a warning, not a start blocker. */
static int add_reverse(struct hs_supervisor *sup, struct hs_service *svc,
                       const struct hs_strvec *names)
{
    size_t i;
    int rc = 0;

    for (i = 0; i < names->len; i++) {
        struct hs_service *dep = find_service(sup, names->items[i]);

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
        r = link_list(sup, svc, &svc->cfg.depends_ms, svc->mil, &svc->nmil, true);
        if (rc == 0 && r < 0)
            rc = r;
        r = link_list(sup, svc, &svc->cfg.wants, svc->want, &svc->nwant, false);
    }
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
        int rc = hs_supervisor_start(sup, dep);

        if (rc == -HS_EDEPFAILED || rc == -ESHUTDOWN)
            return -HS_EDEPFAILED;
        /* -EBUSY: it is stopping and will be started again by the queued
         * request, so we keep waiting. */
    }
    if (!dep_satisfied(dep))
        *waiting = true;
    return 0;
}

int hs_deps_gate(struct hs_supervisor *sup, struct hs_service *svc)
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
    /* Wants= is attempted, never awaited: fire and forget. */
    for (i = 0; i < svc->nwant; i++) {
        struct hs_service *w = svc->want[i];

        if (w->rt.state == HS_SVC_STOPPED && !hs_state_is_failed(&w->rt))
            (void)hs_supervisor_start(sup, w);
    }
    if (waiting) {
        svc->waiting_deps = true;
        return -EAGAIN;
    }
    return 0;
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
