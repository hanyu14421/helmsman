/*
 * Dependency scheduling: hard requirements gate a start, a failed requirement
 * is a recorded reason rather than a silent skip, oneshots count as done once
 * they have finished, Wants= never blocks, and stopping a service takes its
 * hard dependents with it.
 *
 * Process-free where it can be (internal services), with two real oneshots
 * because "finished" and "failed" cannot be faked.
 */
#include "helmsman/compat.h"
#include "helmsman/clock.h"
#include "helmsman/loop.h"
#include "helmsman/service.h"
#include "helmsman/str.h"
#include "helmsman/supervise.h"
#include "helmsman/unit.h"

#include "framework/hs_test.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>

struct fixture {
    struct hs_loop *loop;
    struct hs_supervisor *sup;
};

static bool fixture_open(struct fixture *f)
{
    f->loop = hs_loop_new();
    if (!f->loop)
        return false;
    if (hs_supervisor_new(f->loop, &f->sup) != 0) {
        hs_loop_destroy(f->loop);
        return false;
    }
    return true;
}

static void fixture_close(struct fixture *f)
{
    hs_supervisor_free(f->sup);
    hs_loop_destroy(f->loop);
}

/*
 * Run the loop until `pred` holds, or until a generous bound. A fixed slice
 * used to be enough on an idle machine and was not enough under `meson test`
 * running eight of these at once: the child had not been reaped yet when the
 * slice ran out, which read as "the failure did not propagate". Waiting for
 * the condition is both faster when it is already true and independent of how
 * busy the machine is.
 */
/* A service that has left STARTED: a oneshot that finished, or a process that
 * died. Both are the same event to the scheduler. */
static bool left_started(void *p)
{
    struct hs_service *svc = p;

    return svc->rt.state != HS_SVC_STARTED;
}

/* The parked start finally ran. Waiting on the dependent rather than on the
 * oneshot: a oneshot's state is STOPPED both before it runs and after it is
 * done, so "left STARTED" is already true when it has not started yet -- and
 * then the wait returns immediately and the assertions below read a scene that
 * has not been set. */
static bool dep_started(void *p)
{
    return ((struct hs_service *)p)->rt.state == HS_SVC_STARTED;
}

static bool went_depfailed(void *p)
{
    struct hs_service *svc = p;

    return svc->rt.state == HS_SVC_STOPPED && svc->rt.reason == HS_STOP_DEPFAILED;
}

struct wait_ctx {
    bool (*pred)(void *);
    void *arg;
    uint64_t deadline;
    struct hs_loop_timer *timer;
};

static void wait_tick(struct hs_loop *loop, void *user)
{
    struct wait_ctx *w = user;
    uint64_t now = hs_clock_monotonic_msec();

    if (w->pred(w->arg) || now >= w->deadline) {
        hs_loop_quit(loop);
        return;
    }
    if (hs_loop_timer_rearm(w->timer, now + 5) != 0)
        hs_loop_quit(loop);
}

static void run_until(struct fixture *f, bool (*pred)(void *), void *arg)
{
    struct wait_ctx w = {
        .pred = pred,
        .arg = arg,
        /* Long enough that eight parallel tests forking real processes cannot
         * make a correct manager look stuck; the predicate still returns the
         * moment it is true, so a passing run does not pay for it. */
        .deadline = hs_clock_monotonic_msec() + 5000,
        .timer = NULL,
    };

    if (hs_loop_timer_add(f->loop, hs_clock_monotonic_msec() + 5, wait_tick, &w,
                          &w.timer) != 0)
        return;
    (void)hs_loop_run(f->loop);
    hs_loop_clear_quit(f->loop);
    hs_loop_timer_del(w.timer);
}

static struct hs_service *add(struct fixture *f, const char *name,
                              enum hs_service_type type)
{
    struct hs_service *svc = hs_service_create(f->sup, name);

    HS_CHECK(svc != NULL);
    if (!svc)
        return NULL;
    svc->cfg.type = type;
    svc->cfg.auto_start = true;
    return svc;
}

static void add_oneshot(struct fixture *f, const char *name, const char *cmd)
{
    struct hs_service *svc = add(f, name, HS_SVC_TYPE_ONESHOT);

    svc->cfg.exec_start = hs_strdup(cmd);
    HS_REQUIRE(svc->cfg.exec_start != NULL);
    svc->cfg.restart = HS_RESTART_NO;
}

static void needs(struct hs_service *svc, const char *name, bool hard)
{
    struct hs_strvec *vec = hard ? &svc->cfg.requires : &svc->cfg.wants;

    HS_REQUIRE(hs_strvec_push_dup(vec, name) == 0);
}

static void binds(struct hs_service *svc, const char *name)
{
    HS_REQUIRE(hs_strvec_push_dup(&svc->cfg.binds_to, name) == 0);
}

static void mounts_for(struct hs_service *svc, const char *path)
{
    HS_REQUIRE(hs_strvec_push_dup(&svc->cfg.requires_mounts_for, path) == 0);
}

static void part_of(struct hs_service *svc, const char *name)
{
    HS_REQUIRE(hs_strvec_push_dup(&svc->cfg.part_of, name) == 0);
}

static void test_hard_chain_starts_in_order(void)
{
    struct fixture f;
    struct hs_service *a;
    struct hs_service *b;

    HS_REQUIRE(fixture_open(&f));
    b = add(&f, "base.service", HS_SVC_TYPE_INTERNAL);
    a = add(&f, "top.service", HS_SVC_TYPE_INTERNAL);
    needs(a, "base", true);
    HS_EQ_ERR(hs_supervisor_link_deps(f.sup), 0);
    HS_EQ_U64(a->nreq, 1);
    HS_EQ_PTR(a->req[0], b);
    /* Requires= is a start gate, not a stop edge. */
    HS_EQ_U64(b->nrdep, 0);

    /* Starting the top of the chain pulls in what it requires, without the
     * caller naming it. */
    HS_EQ_ERR(hs_supervisor_start_with_deps(f.sup, a), 0);
    HS_EQ_I64(b->rt.state, HS_SVC_STARTED);
    HS_EQ_I64(a->rt.state, HS_SVC_STARTED);
    fixture_close(&f);
}

static void test_missing_requirement(void)
{
    struct fixture f;
    struct hs_service *a;

    HS_REQUIRE(fixture_open(&f));
    a = add(&f, "top.service", HS_SVC_TYPE_INTERNAL);
    needs(a, "ghost", true);
    /* Not a start, not a silent skip: the unit is marked and reported. */
    HS_EQ_ERR(hs_supervisor_link_deps(f.sup), ENOENT);
    HS_CHECK(hs_supervisor_start_with_deps(f.sup, a) < 0);
    HS_EQ_I64(a->rt.state, HS_SVC_STOPPED);
    HS_EQ_I64(a->rt.reason, HS_STOP_DEPFAILED);
    fixture_close(&f);

    /* A missing Wants= is only a warning. */
    HS_REQUIRE(fixture_open(&f));
    a = add(&f, "lonely.service", HS_SVC_TYPE_INTERNAL);
    needs(a, "ghost", false);
    HS_EQ_ERR(hs_supervisor_link_deps(f.sup), 0);
    HS_EQ_ERR(hs_supervisor_start_with_deps(f.sup, a), 0);
    HS_EQ_I64(a->rt.state, HS_SVC_STARTED);
    fixture_close(&f);
}

static void test_failed_requirement_blocks(void)
{
    struct fixture f;
    struct hs_service *a;
    struct hs_service *bad;

    HS_REQUIRE(fixture_open(&f));
    bad = add(&f, "bad.service", HS_SVC_TYPE_INTERNAL);
    a = add(&f, "top.service", HS_SVC_TYPE_INTERNAL);
    needs(a, "bad.service", true);
    HS_EQ_ERR(hs_supervisor_link_deps(f.sup), 0);
    /* Make the requirement fail the way a dead process would. */
    HS_EQ_ERR(hs_state_apply(&bad->rt, HS_EV_START, NULL), 0);
    HS_EQ_ERR(hs_state_apply(&bad->rt, HS_EV_START_FAILED, NULL), 0);
    HS_CHECK(hs_state_is_failed(&bad->rt));

    HS_EQ_I64(hs_supervisor_start_with_deps(f.sup, a), -2000);
    HS_EQ_I64(a->rt.state, HS_SVC_STOPPED);
    HS_EQ_I64(a->rt.reason, HS_STOP_DEPFAILED);
    fixture_close(&f);
}

static void test_oneshot_requirement_runs_once(void)
{
    struct fixture f;
    struct hs_service *a;
    struct hs_service *done;

    HS_REQUIRE(fixture_open(&f));
    add_oneshot(&f, "probe.service", "/bin/true");
    done = hs_supervisor_service_at(f.sup, 0);
    a = add(&f, "after.service", HS_SVC_TYPE_INTERNAL);
    needs(a, "probe", true);
    HS_EQ_ERR(hs_supervisor_link_deps(f.sup), 0);

    /* The oneshot has not finished yet, so the dependent is parked, not
     * failed and not started. */
    HS_EQ_ERR(hs_supervisor_start_with_deps(f.sup, a), EAGAIN);
    HS_CHECK(a->waiting_deps);
    HS_EQ_I64(a->rt.state, HS_SVC_STOPPED);

    run_until(&f, dep_started, a);
    /* Once it completed, the parked start went through. */
    HS_EQ_I64(done->rt.state, HS_SVC_STOPPED);
    HS_EQ_I64(done->rt.reason, HS_STOP_NORMAL);
    HS_EQ_I64(a->rt.state, HS_SVC_STARTED);
    fixture_close(&f);
}

static void test_failed_oneshot_dependency(void)
{
    struct fixture f;
    struct hs_service *a;

    HS_REQUIRE(fixture_open(&f));
    add_oneshot(&f, "fails.service", "/bin/false");
    a = add(&f, "after.service", HS_SVC_TYPE_INTERNAL);
    needs(a, "fails", true);
    HS_EQ_ERR(hs_supervisor_link_deps(f.sup), 0);
    HS_EQ_ERR(hs_supervisor_start_with_deps(f.sup, a), EAGAIN);
    run_until(&f, went_depfailed, a);
    HS_EQ_I64(a->rt.state, HS_SVC_STOPPED);
    HS_EQ_I64(a->rt.reason, HS_STOP_DEPFAILED);
    fixture_close(&f);
}

static void test_wants_failure_is_ignored(void)
{
    struct fixture f;
    struct hs_service *a;
    struct hs_service *want;

    HS_REQUIRE(fixture_open(&f));
    add_oneshot(&f, "fails.service", "/bin/false");
    want = hs_supervisor_service_at(f.sup, 0);
    a = add(&f, "top.service", HS_SVC_TYPE_INTERNAL);
    needs(a, "fails", false);
    HS_EQ_ERR(hs_supervisor_link_deps(f.sup), 0);
    HS_EQ_ERR(hs_supervisor_start_with_deps(f.sup, a), 0);
    HS_EQ_I64(a->rt.state, HS_SVC_STARTED);
    run_until(&f, left_started, want);
    /* The want failed; the service that wanted it did not. */
    HS_EQ_I64(a->rt.state, HS_SVC_STARTED);
    fixture_close(&f);
}

static void test_binds_to_takes_dependents(void)
{
    struct fixture f;
    struct hs_service *a;
    struct hs_service *b;

    HS_REQUIRE(fixture_open(&f));
    b = add(&f, "base.service", HS_SVC_TYPE_INTERNAL);
    a = add(&f, "top.service", HS_SVC_TYPE_INTERNAL);
    binds(a, "base");
    HS_EQ_ERR(hs_supervisor_link_deps(f.sup), 0);
    HS_EQ_U64(a->nreq, 1);
    HS_EQ_PTR(a->req[0], b);
    HS_EQ_U64(b->nrdep, 1);
    HS_EQ_PTR(b->rdep[0], a);
    HS_EQ_ERR(hs_supervisor_start_with_deps(f.sup, a), 0);
    HS_EQ_I64(a->rt.state, HS_SVC_STARTED);

    /* BindsTo= is the one that drags you down. */
    HS_EQ_ERR(hs_supervisor_stop(f.sup, b), 0);
    HS_EQ_I64(b->rt.state, HS_SVC_STOPPED);
    HS_EQ_I64(a->rt.state, HS_SVC_STOPPED);
    HS_EQ_I64(a->rt.reason, HS_STOP_TERMREQUEST);
    fixture_close(&f);
}

static void test_requires_survives_dependency_stop(void)
{
    struct fixture f;
    struct hs_service *a;
    struct hs_service *b;

    HS_REQUIRE(fixture_open(&f));
    b = add(&f, "base.service", HS_SVC_TYPE_INTERNAL);
    a = add(&f, "top.service", HS_SVC_TYPE_INTERNAL);
    needs(a, "base", true);
    HS_EQ_ERR(hs_supervisor_link_deps(f.sup), 0);
    HS_EQ_ERR(hs_supervisor_start_with_deps(f.sup, a), 0);
    HS_EQ_I64(a->rt.state, HS_SVC_STARTED);

    /* What systemd does with Requires=, and what the name promises: the
     * dependency going away is not a reason to stop the dependent. Anyone who
     * wants the older behaviour writes BindsTo=. */
    HS_EQ_ERR(hs_supervisor_stop(f.sup, b), 0);
    HS_EQ_I64(b->rt.state, HS_SVC_STOPPED);
    HS_EQ_I64(a->rt.state, HS_SVC_STARTED);
    fixture_close(&f);
}

static void test_part_of_only_stops(void)
{
    struct fixture f;
    struct hs_service *a;
    struct hs_service *b;

    HS_REQUIRE(fixture_open(&f));
    b = add(&f, "base.service", HS_SVC_TYPE_INTERNAL);
    a = add(&f, "top.service", HS_SVC_TYPE_INTERNAL);
    part_of(a, "base");
    HS_EQ_ERR(hs_supervisor_link_deps(f.sup), 0);
    /* No gate: PartOf= does not pull anything in. */
    HS_EQ_U64(a->nreq, 0);
    HS_EQ_U64(b->nrdep, 1);
    HS_EQ_ERR(hs_supervisor_stop(f.sup, b), 0);
    HS_EQ_I64(a->rt.state, HS_SVC_STOPPED);
    fixture_close(&f);
}

/* A real process that starts, then dies on its own with a nonzero status: the
 * only way to get "was running, is now failed" without faking the exit. */
static struct hs_service *add_failing(struct fixture *f, const char *name)
{
    struct hs_service *svc = add(f, name, HS_SVC_TYPE_SIMPLE);

    svc->cfg.exec_start = hs_strdup("/bin/sh -c 'sleep 0.05; exit 3'");
    svc->cfg.restart = HS_RESTART_NO;
    if (!svc->cfg.exec_start)
        HS_CHECK(!"out of memory");
    return svc;
}

/*
 * The four rules, written down, on the same transition -- the target going
 * down for good. Which key made the edge decides, and nothing else does:
 *
 *   Requires=   start gate only: the dependent keeps running
 *   BindsTo=    stop edge: the dependent goes down
 *   PartOf=     stop edge: the dependent goes down
 *
 * and an explicit stop and a crash are the same thing to a stop edge.
 */
static void test_requires_failure_keeps_dependent(void)
{
    struct fixture f;
    struct hs_service *a;
    struct hs_service *base;

    HS_REQUIRE(fixture_open(&f));
    base = add_failing(&f, "base.service");
    a = add(&f, "top.service", HS_SVC_TYPE_INTERNAL);
    needs(a, "base", true);
    HS_EQ_ERR(hs_supervisor_link_deps(f.sup), 0);
    HS_EQ_ERR(hs_supervisor_start_with_deps(f.sup, a), 0);
    HS_EQ_I64(a->rt.state, HS_SVC_STARTED);
    HS_EQ_I64(base->rt.state, HS_SVC_STARTED);

    run_until(&f, left_started, base);
    /* The requirement died; Requires= never promised otherwise. This used to
     * stop the dependent, because the failure path walked the start edges. */
    HS_EQ_I64(base->rt.state, HS_SVC_STOPPED);
    HS_CHECK(hs_state_is_failed(&base->rt));
    HS_EQ_I64(a->rt.state, HS_SVC_STARTED);
    fixture_close(&f);
}

static void test_binds_to_failure_takes_dependent(void)
{
    struct fixture f;
    struct hs_service *a;
    struct hs_service *base;

    HS_REQUIRE(fixture_open(&f));
    base = add_failing(&f, "base.service");
    a = add(&f, "top.service", HS_SVC_TYPE_INTERNAL);
    binds(a, "base");
    HS_EQ_ERR(hs_supervisor_link_deps(f.sup), 0);
    HS_EQ_ERR(hs_supervisor_start_with_deps(f.sup, a), 0);
    HS_EQ_I64(a->rt.state, HS_SVC_STARTED);

    run_until(&f, left_started, base);
    HS_CHECK(hs_state_is_failed(&base->rt));
    HS_EQ_I64(a->rt.state, HS_SVC_STOPPED);
    fixture_close(&f);
}

static void test_part_of_failure_takes_dependent(void)
{
    struct fixture f;
    struct hs_service *a;
    struct hs_service *base;

    HS_REQUIRE(fixture_open(&f));
    base = add_failing(&f, "base.service");
    a = add(&f, "top.service", HS_SVC_TYPE_INTERNAL);
    part_of(a, "base");
    HS_EQ_ERR(hs_supervisor_link_deps(f.sup), 0);
    /* PartOf= pulls nothing in, so the part starts on its own. */
    HS_EQ_ERR(hs_supervisor_start_with_deps(f.sup, a), 0);
    HS_EQ_ERR(hs_supervisor_start(f.sup, base), 0);
    HS_EQ_I64(a->rt.state, HS_SVC_STARTED);

    run_until(&f, left_started, base);
    /* The whole went down without being asked to, and the part followed --
     * the same edge that follows an explicit stop. */
    HS_CHECK(hs_state_is_failed(&base->rt));
    HS_EQ_I64(a->rt.state, HS_SVC_STOPPED);
    fixture_close(&f);
}







static void test_link_twice_is_idempotent(void)
{
    struct fixture f;
    struct hs_service *a;

    HS_REQUIRE(fixture_open(&f));
    (void)add(&f, "base.service", HS_SVC_TYPE_INTERNAL);
    a = add(&f, "top.service", HS_SVC_TYPE_INTERNAL);
    needs(a, "base", true);
    HS_EQ_ERR(hs_supervisor_link_deps(f.sup), 0);
    HS_EQ_ERR(hs_supervisor_link_deps(f.sup), 0);
    HS_EQ_U64(a->nreq, 1);
    fixture_close(&f);
}

/* RequiresMountsFor= is a path, and a path is not a unit: it resolves to the
 * unit that mounts it, or to the one that mounts its parent -- opening
 * /srv/data walks through /srv. Two paths under the same parent reach the same
 * unit and fold; a path nobody mounts adds nothing rather than failing the
 * unit, and a relative path cannot name a mount point at all. */
static void test_requires_mounts_for(void)
{
    struct fixture f;
    struct hs_service *a;
    struct hs_service *data;
    struct hs_service *srv;

    HS_REQUIRE(fixture_open(&f));
    srv = add(&f, "srv.mount", HS_SVC_TYPE_INTERNAL);
    data = add(&f, "srv-data.mount", HS_SVC_TYPE_INTERNAL);
    /* The path with a space in it is the same fact written twice: the name is
     * the escaped one, so the lookup has to go through the escape too. */
    (void)add(&f, "mnt-my%20data.mount", HS_SVC_TYPE_INTERNAL);
    a = add(&f, "app.service", HS_SVC_TYPE_INTERNAL);
    HS_REQUIRE(a != NULL && srv != NULL && data != NULL);
    srv->cfg.kind = HS_UNIT_MOUNT;
    data->cfg.kind = HS_UNIT_MOUNT;
    /* Three levels up from nothing: srv-data-main.mount is not loaded, but
     * the two ancestors above it are, so walking up is what finds them. */
    mounts_for(a, "/srv/data/main");
    mounts_for(a, "/srv");          /* srv.mount again: folds */
    mounts_for(a, "/mnt/my data");  /* escaped name, not the literal one */
    mounts_for(a, "/nowhere/deep"); /* no unit: ignored, not a failure */
    mounts_for(a, "relative/dir");  /* not absolute: ignored, not a failure */

    HS_EQ_ERR(hs_supervisor_link_deps(f.sup), 0);
    HS_EQ_U64(a->nreq, 3);
    HS_EQ_PTR(a->req[0], data);
    HS_EQ_PTR(a->req[1], srv);
    HS_CHECK(a->dep_missing == false);
    /* The requirement is the mount, not the service's own name. */
    HS_EQ_U64(data->nrdep, 0);
    fixture_close(&f);
}

/* A name typed with or without the suffix finds the same service: the command
 * line and the unit file disagree about it all the time. */
static void test_find(void)
{
    struct fixture f;

    HS_REQUIRE(fixture_open(&f));
    (void)add(&f, "web.service", HS_SVC_TYPE_INTERNAL);
    HS_EQ_PTR(hs_supervisor_find(NULL, "web"), NULL);
    HS_EQ_PTR(hs_supervisor_find(f.sup, NULL), NULL);
    HS_EQ_PTR(hs_supervisor_find(f.sup, ""), NULL);
    HS_CHECK(hs_supervisor_find(f.sup, "web") != NULL);
    HS_CHECK(hs_supervisor_find(f.sup, "web.service") != NULL);
    HS_EQ_PTR(hs_supervisor_find(f.sup, "web2"), NULL);
    fixture_close(&f);
}

/* Duplicate edges fold, a self-reference is ignored with a warning, and a name
 * that is not loaded is reported instead of looking satisfied. */
static void test_link_edges(void)
{
    struct fixture f;
    struct hs_service *a;
    struct hs_service *b;

    HS_REQUIRE(fixture_open(&f));
    a = add(&f, "a", HS_SVC_TYPE_INTERNAL);
    b = add(&f, "b", HS_SVC_TYPE_INTERNAL);
    HS_REQUIRE(a != NULL && b != NULL);

    binds(a, "b");
    binds(a, "b");
    part_of(a, "b");
    needs(a, "b", false);
    needs(a, "a", false);

    HS_EQ_ERR(hs_supervisor_link_deps(f.sup), 0);
    /* Forward edges are kept as written: a name said twice is checked twice,
     * which costs a pointer and never a wrong answer. */
    HS_EQ_U64(a->nreq, 2);
    HS_EQ_U64(a->nwant, 1); /* "a" is itself, so it is dropped */
    /* Reverse (stop) edges are deduplicated, so a service is told once that it
     * has a dependent -- from BindsTo= or from PartOf=, not both. */
    HS_EQ_U64(b->nrdep, 1);
    HS_EQ_PTR(a->want[0], b);
    HS_CHECK(a->dep_missing == false);

    HS_REQUIRE(hs_strvec_push_dup(&b->cfg.binds_to, "ghost") == 0);
    HS_EQ_ERR(hs_supervisor_link_deps(f.sup), ENOENT);
    HS_CHECK(b->dep_missing);
    fixture_close(&f);
}

/* More dependencies than a unit can hold: Wants= drops the excess, a hard
 * requirement refuses the start instead of pretending it was honoured. */
static void test_too_many_deps(void)
{
    struct fixture f;
    struct hs_service *a;
    int i;

    HS_REQUIRE(fixture_open(&f));
    (void)add(&f, "b", HS_SVC_TYPE_INTERNAL);
    a = add(&f, "a", HS_SVC_TYPE_INTERNAL);
    HS_REQUIRE(a != NULL);
    for (i = 0; i <= HS_DEPS_MAX; i++)
        needs(a, "b", false);
    HS_EQ_ERR(hs_supervisor_link_deps(f.sup), 0);
    HS_EQ_U64(a->nwant, HS_DEPS_MAX);
    hs_strvec_clear(&a->cfg.wants);

    for (i = 0; i <= HS_DEPS_MAX; i++)
        binds(a, "b");
    HS_EQ_ERR(hs_supervisor_link_deps(f.sup), ENOSPC);
    HS_CHECK(a->dep_missing);
    fixture_close(&f);
}

/* The stop helpers are safe to call with nothing to do; a caller that has just
 * unloaded a unit must not have to check first. */
static void test_stop_dependents_guards(void)
{
    struct fixture f;
    struct hs_service *a;

    hs_supervisor_stop_dependents(NULL, NULL);
    HS_REQUIRE(fixture_open(&f));
    a = add(&f, "a", HS_SVC_TYPE_INTERNAL);
    HS_REQUIRE(a != NULL);
    hs_supervisor_stop_dependents(NULL, a);
    hs_supervisor_stop_dependents(f.sup, NULL);
    fixture_close(&f);
}

int main(int argc, char **argv)
{
    static const struct hs_test_case cases[] = {
        { "hard_chain_starts_in_order", test_hard_chain_starts_in_order },
        { "missing_requirement", test_missing_requirement },
        { "failed_requirement_blocks", test_failed_requirement_blocks },
        { "oneshot_requirement_runs_once", test_oneshot_requirement_runs_once },
        { "failed_oneshot_dependency", test_failed_oneshot_dependency },
        { "wants_failure_is_ignored", test_wants_failure_is_ignored },
        { "binds_to_takes_dependents", test_binds_to_takes_dependents },
        { "requires_survives_stop", test_requires_survives_dependency_stop },
        { "part_of_only_stops", test_part_of_only_stops },
        { "requires_failure_keeps_dependent", test_requires_failure_keeps_dependent },
        { "binds_to_failure_takes_dependent", test_binds_to_failure_takes_dependent },
        { "part_of_failure_takes_dependent", test_part_of_failure_takes_dependent },
        { "link_twice_is_idempotent", test_link_twice_is_idempotent },
        { "find", test_find },
        { "requires_mounts_for", test_requires_mounts_for },
        { "link_edges", test_link_edges },
        { "too_many_deps", test_too_many_deps },
        { "stop_dependents_guards", test_stop_dependents_guards },
    };

    return hs_test_run(cases, HS_ARRAY_LEN(cases), argc, argv);
}
