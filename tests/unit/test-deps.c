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
        { "link_twice_is_idempotent", test_link_twice_is_idempotent },
    };

    return hs_test_run(cases, HS_ARRAY_LEN(cases), argc, argv);
}
