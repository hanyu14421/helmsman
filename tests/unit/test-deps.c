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

static void quit_now(struct hs_loop *loop, void *user)
{
    (void)user;
    hs_loop_quit(loop);
}

/* Run the loop for a bounded time: the services under test are internal and
 * stay started, so "idle" would never be reached. */
static void run_briefly(struct fixture *f)
{
    if (hs_loop_timer_add(f->loop, hs_clock_monotonic_msec() + 150, quit_now,
                          NULL, NULL) != 0)
        return;
    (void)hs_loop_run(f->loop);
    hs_loop_clear_quit(f->loop);
}

/* Same, but for as long as the test needs: an ExecStop= that sleeps 200 ms is
 * not over in 150. */
static void run_ms(struct fixture *f, unsigned ms)
{
    if (hs_loop_timer_add(f->loop, hs_clock_monotonic_msec() + ms, quit_now,
                          NULL, NULL) != 0)
        return;
    (void)hs_loop_run(f->loop);
    hs_loop_clear_quit(f->loop);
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

    run_briefly(&f);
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
    run_briefly(&f);
    HS_EQ_I64(a->rt.state, HS_SVC_STOPPED);
    HS_EQ_I64(a->rt.reason, HS_STOP_DEPFAILED);
    fixture_close(&f);
}

static void test_wants_failure_is_ignored(void)
{
    struct fixture f;
    struct hs_service *a;

    HS_REQUIRE(fixture_open(&f));
    add_oneshot(&f, "fails.service", "/bin/false");
    a = add(&f, "top.service", HS_SVC_TYPE_INTERNAL);
    needs(a, "fails", false);
    HS_EQ_ERR(hs_supervisor_link_deps(f.sup), 0);
    HS_EQ_ERR(hs_supervisor_start_with_deps(f.sup, a), 0);
    HS_EQ_I64(a->rt.state, HS_SVC_STARTED);
    run_briefly(&f);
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

    run_briefly(&f);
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

    run_briefly(&f);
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

    run_briefly(&f);
    /* The whole went down without being asked to, and the part followed --
     * the same edge that follows an explicit stop. */
    HS_CHECK(hs_state_is_failed(&base->rt));
    HS_EQ_I64(a->rt.state, HS_SVC_STOPPED);
    fixture_close(&f);
}

/* A target that is coming back is not a target that went away: the restart
 * window must not tear the dependents down and leave them down. */
static void test_restart_pending_does_not_propagate(void)
{
    struct fixture f;
    struct hs_service *a;
    struct hs_service *base;

    HS_REQUIRE(fixture_open(&f));
    base = add_failing(&f, "base.service");
    base->cfg.restart = HS_RESTART_ALWAYS;
    base->cfg.restart_delay_ms = 60;
    a = add(&f, "top.service", HS_SVC_TYPE_INTERNAL);
    binds(a, "base");
    HS_EQ_ERR(hs_supervisor_link_deps(f.sup), 0);
    HS_EQ_ERR(hs_supervisor_start_with_deps(f.sup, a), 0);
    HS_EQ_I64(a->rt.state, HS_SVC_STARTED);

    run_briefly(&f); /* the target dies and its restart timer is armed */
    HS_EQ_I64(a->rt.state, HS_SVC_STARTED);
    fixture_close(&f);
}

/* A start asked for while the old generation is still stopping is neither a
 * reason to interrupt the stop nor a request that is allowed to get lost: it
 * is parked, and it runs the moment the stop is over. The stop keeps its
 * hands on the process it was given -- two generations in one stop is the bug
 * this rule exists to prevent. */
static void test_start_while_stopping_queues(void)
{
    struct fixture f;
    struct hs_service *svc;
    pid_t first;

    HS_REQUIRE(fixture_open(&f));
    svc = add(&f, "slow.service", HS_SVC_TYPE_SIMPLE);
    svc->cfg.exec_start = hs_strdup("/bin/sh -c 'sleep 30'");
    svc->cfg.exec_stop = hs_strdup("/bin/sh -c 'sleep 0.2'");
    svc->cfg.restart = HS_RESTART_NO;
    svc->cfg.stop_timeout_ms = 5000;
    if (!svc->cfg.exec_start || !svc->cfg.exec_stop) {
        HS_CHECK(!"out of memory");
        fixture_close(&f);
        return;
    }
    HS_EQ_ERR(hs_supervisor_start(f.sup, svc), 0);
    run_briefly(&f);
    HS_EQ_I64(svc->rt.state, HS_SVC_STARTED);
    first = svc->pid;
    HS_CHECK(first > 0);

    /* The stop command runs for 200 ms: the state is STOPPING throughout. */
    HS_EQ_ERR(hs_supervisor_stop(f.sup, svc), 0);
    HS_EQ_I64(svc->rt.state, HS_SVC_STOPPING);
    HS_EQ_ERR(hs_supervisor_start(f.sup, svc), EBUSY);
    HS_CHECK(svc->start_pending);
    /* Still stopping: the request did not cut the stop short. */
    HS_EQ_I64(svc->rt.state, HS_SVC_STOPPING);
    HS_EQ_I64((int)svc->pid, (int)first);

    run_ms(&f, 500); /* the stop command finishes, the parked start runs */
    HS_EQ_I64(svc->rt.state, HS_SVC_STARTED);
    HS_CHECK(!svc->start_pending);
    HS_CHECK(svc->pid > 0);
    HS_CHECK(svc->pid != first);

    /* Leave nothing behind. */
    (void)hs_supervisor_stop(f.sup, svc);
    run_ms(&f, 500);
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
        { "restart_pending_does_not_propagate",
          test_restart_pending_does_not_propagate },
        { "start_while_stopping_queues", test_start_while_stopping_queues },
        { "link_twice_is_idempotent", test_link_twice_is_idempotent },
        { "find", test_find },
        { "link_edges", test_link_edges },
        { "too_many_deps", test_too_many_deps },
        { "stop_dependents_guards", test_stop_dependents_guards },
    };

    return hs_test_run(cases, HS_ARRAY_LEN(cases), argc, argv);
}
