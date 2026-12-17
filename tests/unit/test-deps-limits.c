/*
 * The edges of the dependency layer: the ceilings it enforces, the arguments
 * it refuses, and the paths it skips instead of guessing.
 *
 * Kept apart from test-deps.c because those cases are about what a dependency
 * means, and these are about what happens where one cannot be recorded. The
 * difference matters when one goes red: nothing here should be able to move a
 * service's state on its own.
 */
#include "helmsman/compat.h"
#include "helmsman/loop.h"
#include "helmsman/service.h"
#include "helmsman/str.h"
#include "helmsman/supervise.h"
#include "helmsman/unit.h"

#include "supervisor-internal.h"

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

static void binds(struct hs_service *svc, const char *name)
{
    HS_REQUIRE(hs_strvec_push_dup(&svc->cfg.binds_to, name) == 0);
}

static void needs_ms(struct hs_service *svc, const char *name)
{
    HS_REQUIRE(hs_strvec_push_dup(&svc->cfg.depends_ms, name) == 0);
}

static void mounts_for(struct hs_service *svc, const char *path)
{
    HS_REQUIRE(hs_strvec_push_dup(&svc->cfg.requires_mounts_for, path) == 0);
}

/* Seventeen units cannot all be stopped by one, because the table holds
 * sixteen. The seventeen are not "sixteen plus a stray": the one whose edge
 * could not be recorded is refused a start, because a Bound= its target has
 * no record of is a promise nothing will keep. The sixteen that fit still stop
 * with their target. */
static void test_too_many_dependents(void)
{
    struct fixture f;
    struct hs_service *base;
    struct hs_service *parts[HS_DEPS_MAX + 1];
    size_t i;

    HS_REQUIRE(fixture_open(&f));
    base = add(&f, "base.service", HS_SVC_TYPE_INTERNAL);
    HS_REQUIRE(base != NULL);
    for (i = 0; i <= HS_DEPS_MAX; i++) {
        char name[32];

        (void)snprintf(name, sizeof(name), "part%zu.service", i);
        parts[i] = add(&f, name, HS_SVC_TYPE_INTERNAL);
        HS_REQUIRE(parts[i] != NULL);
        binds(parts[i], "base");
    }
    /* The edge that does not fit is an error, not a warning: after it, a stop
     * of `base` would leave a unit running that says it is bound to it. */
    HS_EQ_ERR(hs_supervisor_link_deps(f.sup), ENOSPC);
    HS_EQ_U64(base->nrdep, HS_DEPS_MAX);

    for (i = 0; i < HS_DEPS_MAX; i++)
        HS_EQ_ERR(hs_supervisor_start_with_deps(f.sup, parts[i]), 0);
    /* Fail-closed: the unrecorded dependent never comes up at all. */
    HS_CHECK(parts[HS_DEPS_MAX]->deps_incomplete);
    HS_EQ_ERR(hs_supervisor_start_with_deps(f.sup, parts[HS_DEPS_MAX]),
              HS_EDEPFAILED);
    HS_EQ_I64(parts[HS_DEPS_MAX]->rt.state, HS_SVC_STOPPED);
    HS_EQ_ERR(hs_supervisor_start_with_deps(f.sup, base), 0);
    for (i = 0; i < HS_DEPS_MAX; i++)
        HS_EQ_I64(parts[i]->rt.state, HS_SVC_STARTED);

    hs_supervisor_stop_dependents(f.sup, base);
    hs_supervisor_stop(f.sup, base);
    for (i = 0; i < HS_DEPS_MAX; i++)
        HS_CHECK_MSG(parts[i]->rt.state != HS_SVC_STARTED,
                     "a recorded dependent kept running");
    fixture_close(&f);
}

/* Nothing here may act on a half-built pair: the supervisor comes from the
 * caller and the unit from the command, and either can be missing. */
static void test_null_guards(void)
{
    struct fixture f;
    struct hs_service *a;

    HS_REQUIRE(fixture_open(&f));
    a = add(&f, "a.service", HS_SVC_TYPE_INTERNAL);
    HS_REQUIRE(a != NULL);
    HS_EQ_ERR(hs_supervisor_link_deps(NULL), EINVAL);
    HS_EQ_ERR(hs_deps_gate(NULL, a), EINVAL);
    HS_EQ_ERR(hs_deps_gate(f.sup, NULL), EINVAL);
    HS_EQ_ERR(hs_supervisor_start_with_deps(NULL, a), EINVAL);
    HS_EQ_ERR(hs_supervisor_start_with_deps(f.sup, NULL), EINVAL);
    hs_supervisor_stop_dependents(NULL, a);
    hs_supervisor_stop_dependents(f.sup, NULL);
    hs_supervisor_fail_dependents(NULL, a);
    hs_supervisor_fail_dependents(f.sup, NULL);
    hs_deps_notify(NULL);
    /* None of that touched the unit. */
    HS_EQ_I64(a->rt.state, HS_SVC_STOPPED);
    fixture_close(&f);
}

/* A milestone that failed for good is the same verdict as a requirement that
 * failed: the dependent never starts, and says why. It is the one place where
 * Reach= is stricter than "wait and forget". */
static void test_milestone_failure_blocks(void)
{
    struct fixture f;
    struct hs_service *app;
    struct hs_service *mil;

    HS_REQUIRE(fixture_open(&f));
    mil = add(&f, "mil.service", HS_SVC_TYPE_SIMPLE);
    HS_REQUIRE(mil != NULL);
    /* An executable that is not there: the milestone fails at once, before the
     * dependent's gate has anything to be satisfied by. A milestone that comes
     * up and dies a moment later is the other case, and it must not block. */
    mil->cfg.exec_start = hs_strdup("/nonexistent/helmsman-milestone");
    HS_REQUIRE(mil->cfg.exec_start != NULL);
    mil->cfg.restart = HS_RESTART_NO;
    app = add(&f, "app.service", HS_SVC_TYPE_INTERNAL);
    HS_REQUIRE(app != NULL);
    needs_ms(app, "mil");
    HS_EQ_ERR(hs_supervisor_link_deps(f.sup), 0);

    /* The refusal comes back from the start call itself: the milestone was
     * dead before the gate could park on it. */
    HS_EQ_ERR(hs_supervisor_start_with_deps(f.sup, app), HS_EDEPFAILED);
    HS_EQ_I64(app->rt.state, HS_SVC_STOPPED);
    HS_EQ_I64(app->rt.reason, HS_STOP_DEPFAILED);
    HS_CHECK(app->waiting_deps == false);
    HS_CHECK(hs_state_is_failed(&mil->rt));
    HS_EQ_I64(app->rt.state, HS_SVC_STOPPED);
    HS_EQ_I64(app->rt.reason, HS_STOP_DEPFAILED);
    fixture_close(&f);
}

/* Paths the key cannot turn into a name are skipped, and a unit that has no
 * room left for one more is refused: a requirement that was declared and then
 * quietly dropped is worse than one that was never read. */
static void test_requires_mounts_for_limits(void)
{
    struct fixture f;
    struct hs_service *a;
    char path[700];
    size_t i;

    HS_REQUIRE(fixture_open(&f));
    a = add(&f, "app.service", HS_SVC_TYPE_INTERNAL);
    HS_REQUIRE(a != NULL);
    /* Longer than the buffer a path is copied into. */
    memset(path, 'a', sizeof(path) - 1);
    path[0] = '/';
    path[sizeof(path) - 1] = '\0';
    mounts_for(a, path);
    /* Copied fine, still cannot become a name: HS_UNIT_NAME_MAX is 128. */
    memset(path, 'b', 200);
    path[0] = '/';
    path[200] = '\0';
    mounts_for(a, path);
    HS_EQ_ERR(hs_supervisor_link_deps(f.sup), 0);
    HS_EQ_U64(a->nreq, 0);
    HS_CHECK(a->dep_missing == false);

    /* Sixteen taken, and a seventeenth asking: the ceiling is shared with
     * Gate= because it is the same array, and hitting it is an error. */
    for (i = 0; i < HS_DEPS_MAX; i++) {
        char name[32];

        (void)snprintf(name, sizeof(name), "dep%zu", i);
        (void)add(&f, name, HS_SVC_TYPE_INTERNAL);
        HS_REQUIRE(hs_strvec_push_dup(&a->cfg.requires, name) == 0);
    }
    (void)add(&f, "agg.mount", HS_SVC_TYPE_INTERNAL);
    mounts_for(a, "/agg");
    HS_EQ_ERR(hs_supervisor_link_deps(f.sup), ENOSPC);
    HS_EQ_U64(a->nreq, HS_DEPS_MAX);
    HS_CHECK(a->dep_missing);
    fixture_close(&f);
}


/* A conflict is a statement about a pair, so it is recorded twice or not at
 * all. The regression this pins: when only one side had room, `start A` saw no
 * conflict and `start B` refused -- the same two units, two answers, decided by
 * which one was asked first. */
static void test_conflicts_are_symmetric(void)
{
    struct fixture f;
    struct hs_service *a;
    struct hs_service *b;
    size_t i;

    HS_REQUIRE(fixture_open(&f));
    a = add(&f, "a.service", HS_SVC_TYPE_INTERNAL);
    b = add(&f, "b.service", HS_SVC_TYPE_INTERNAL);
    HS_REQUIRE(a != NULL);
    HS_REQUIRE(b != NULL);
    /* Fill a's conflict list to the ceiling with units that really exist. */
    for (i = 0; i < HS_DEPS_MAX; i++) {
        char name[32];
        struct hs_service *other;

        (void)snprintf(name, sizeof(name), "c%zu.service", i);
        other = add(&f, name, HS_SVC_TYPE_INTERNAL);
        HS_REQUIRE(other != NULL);
        HS_REQUIRE(hs_strvec_push_dup(&a->cfg.conflicts, name) == 0);
    }
    /* One more pair, and neither side has room for the other. */
    b->cfg.auto_start = false;
    HS_REQUIRE(hs_strvec_push_dup(&b->cfg.conflicts, "a") == 0);

    (void)hs_supervisor_link_deps(f.sup);
    HS_CHECK(a->deps_incomplete);
    HS_CHECK(b->deps_incomplete);
    /* Neither direction may be recorded. */
    for (i = 0; i < a->ncon; i++)
        HS_CHECK(a->con[i] != b);
    HS_EQ_U64(b->ncon, 0);
    /* And both refuse, whichever is asked first. */
    HS_EQ_ERR(hs_supervisor_start_with_deps(f.sup, a), HS_EDEPFAILED);
    HS_EQ_ERR(hs_supervisor_start_with_deps(f.sup, b), HS_EDEPFAILED);
    fixture_close(&f);
}

/* OnFailure= past the ceiling used to be dropped with no trace at all. It is an
 * error now, and the unit that cannot keep its own word does not start. */
static void test_trigger_overflow_refuses(void)
{
    struct fixture f;
    struct hs_service *t;
    size_t i;

    HS_REQUIRE(fixture_open(&f));
    t = add(&f, "t.service", HS_SVC_TYPE_INTERNAL);
    HS_REQUIRE(t != NULL);
    for (i = 0; i <= HS_DEPS_MAX; i++) {
        char name[32];

        (void)snprintf(name, sizeof(name), "handler%zu.service", i);
        HS_REQUIRE(add(&f, name, HS_SVC_TYPE_INTERNAL) != NULL);
        HS_REQUIRE(hs_strvec_push_dup(&t->cfg.on_failure, name) == 0);
    }
    (void)hs_supervisor_link_deps(f.sup);
    HS_EQ_U64(t->nofail, HS_DEPS_MAX);
    HS_CHECK(t->deps_incomplete);
    HS_EQ_ERR(hs_supervisor_start_with_deps(f.sup, t), HS_EDEPFAILED);
    fixture_close(&f);
}

/* Order=after  is a "not yet", and the only thing it can wait for is a start that is
 * already happening. Two units asked for in one breath come up in file order;
 * a unit nobody asked for does not hold anybody back. */
static void test_ordering_holds_only_in_flight(void)
{
    struct fixture f;
    struct hs_service *app;
    struct hs_service *db;

    /* Nobody asked for db: Order=after  alone does not start it, and app runs. */
    HS_REQUIRE(fixture_open(&f));
    app = add(&f, "app.service", HS_SVC_TYPE_INTERNAL);
    db = add(&f, "db.service", HS_SVC_TYPE_INTERNAL);
    HS_REQUIRE(app != NULL);
    HS_REQUIRE(db != NULL);
    app->cfg.auto_start = false;
    db->cfg.auto_start = false;
    HS_REQUIRE(hs_strvec_push_dup(&app->cfg.after, "db") == 0);
    HS_EQ_ERR(hs_supervisor_link_deps(f.sup), 0);
    HS_EQ_U64(app->nord, 1);
    HS_EQ_ERR(hs_supervisor_start_with_deps(f.sup, app), 0);
    HS_EQ_I64(app->rt.state, HS_SVC_STARTED);
    HS_EQ_I64(db->rt.state, HS_SVC_STOPPED);
    fixture_close(&f);

    /* Both requested: db on its way means app waits, and the change that lands
     * db wakes app without anybody polling. */
    HS_REQUIRE(fixture_open(&f));
    app = add(&f, "app.service", HS_SVC_TYPE_INTERNAL);
    db = add(&f, "db.service", HS_SVC_TYPE_INTERNAL);
    HS_REQUIRE(app != NULL);
    HS_REQUIRE(db != NULL);
    app->cfg.auto_start = false;
    db->cfg.auto_start = false;
    HS_REQUIRE(hs_strvec_push_dup(&app->cfg.after, "db") == 0);
    HS_EQ_ERR(hs_supervisor_link_deps(f.sup), 0);
    db->order_pending = true;
    HS_EQ_ERR(hs_supervisor_start_with_deps(f.sup, app), EAGAIN);
    HS_CHECK(app->waiting_deps);
    HS_EQ_I64(app->rt.state, HS_SVC_STOPPED);
    HS_EQ_ERR(hs_supervisor_start_with_deps(f.sup, db), 0);
    /* INTERNAL: it reaches started with no process at all. */
    HS_EQ_I64(db->rt.state, HS_SVC_STARTED);
    db->order_pending = false;
    hs_deps_notify(f.sup);
    HS_EQ_I64(app->rt.state, HS_SVC_STARTED);
    fixture_close(&f);
}

/* A ring of Order=after  waits for itself: refused at link time with the same verdict
 * as a ring of Gate=, instead of hanging in the gate. */
static void test_ordering_cycle_refused(void)
{
    struct fixture f;
    struct hs_service *a;
    struct hs_service *b;

    HS_REQUIRE(fixture_open(&f));
    a = add(&f, "a.service", HS_SVC_TYPE_INTERNAL);
    b = add(&f, "b.service", HS_SVC_TYPE_INTERNAL);
    HS_REQUIRE(a != NULL);
    HS_REQUIRE(b != NULL);
    HS_REQUIRE(hs_strvec_push_dup(&a->cfg.after, "b") == 0);
    HS_REQUIRE(hs_strvec_push_dup(&b->cfg.after, "a") == 0);
    HS_EQ_ERR(hs_supervisor_link_deps(f.sup), 0);
    HS_CHECK(a->dep_missing);
    HS_CHECK(b->dep_missing);
    HS_EQ_ERR(hs_supervisor_start_with_deps(f.sup, a), HS_EDEPFAILED);
    fixture_close(&f);
}

int main(int argc, char **argv)
{
    static const struct hs_test_case cases[] = {
        { "too_many_dependents", test_too_many_dependents },
        { "null_guards", test_null_guards },
        { "milestone_failure_blocks", test_milestone_failure_blocks },
        { "requires_mounts_for_limits", test_requires_mounts_for_limits },
        { "conflicts_are_symmetric", test_conflicts_are_symmetric },
        { "trigger_overflow_refuses", test_trigger_overflow_refuses },
        { "ordering_holds_only_in_flight", test_ordering_holds_only_in_flight },
        { "ordering_cycle_refused", test_ordering_cycle_refused },
    };

    return hs_test_run(cases, HS_ARRAY_LEN(cases), argc, argv);
}
