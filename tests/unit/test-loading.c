/*
 * Loading and unloading at run time.
 *
 * The interesting cases are the refusals: a duplicate name, a unit that does
 * not parse, a service that is still running, a service another unit still
 * names. And one case that is the whole point of re-resolving the graph after
 * a load: a dependent that failed because its requirement was missing must
 * come back to life when that requirement is loaded.
 */
#include "helmsman/compat.h"
#include "helmsman/loop.h"
#include "helmsman/service.h"
#include "helmsman/supervise.h"
#include "helmsman/unit.h"

#include "supervisor-internal.h"

#include "framework/hs_test.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>

#define TEXT_INTERNAL "[Service]\nReady=none\n"
#define TEXT_BAD "[Service]\nReady=sideways\n"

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

static int load(struct fixture *f, const char *name, const char *text,
                char *err, size_t cap)
{
    struct hs_diag_list diags;

    hs_diag_init(&diags);
    return hs_supervisor_load_text(f->sup, name, text, strlen(text), &diags,
                                   err, cap);
}

/* TimeoutStartSec= is a property of the STARTING state, so it has three
 * answers and they must stay three: not written is the 90s default, a written
 * 0s is no deadline at all, a number is that number. The loader is where that
 * distinction either survives or is lost. */
static void test_start_budget_tri_state(void)
{
    static const struct {
        const char *line;
        uint64_t expect;
    } cases[] = {
        { "", HS_START_TIMEOUT_UNSET },
        { "TimeoutStartSec=0s\n", 0 },
        { "TimeoutStartSec=45s\n", 45000 },
    };
    size_t i;

    for (i = 0; i < HS_ARRAY_LEN(cases); i++) {
        char text[160];
        struct hs_service_config cfg;
        struct hs_diag_list diags;

        (void)snprintf(text, sizeof(text),
                       "[Service]\nReady=pid\nRun=/bin/true\n%s",
                       cases[i].line);
        hs_service_config_init(&cfg);
        HS_EQ_I64(hs_unit_load(text, strlen(text), &cfg, &diags), 0);
        HS_EQ_U64(cfg.start_timeout_ms, cases[i].expect);
        hs_service_config_free(&cfg);
    }
}

static void test_load_and_unload(void)
{
    struct fixture f;
    char err[192];
    struct hs_service *svc;

    if (!fixture_open(&f))
        return;
    HS_EQ_ERR(load(&f, "base.service", TEXT_INTERNAL, err, sizeof(err)), 0);
    HS_EQ_I64(hs_supervisor_service_count(f.sup), 1);
    svc = hs_supervisor_find(f.sup, "base");
    HS_CHECK(svc != NULL);
    if (svc) {
        /* Loading is a definition, not a request. */
        HS_EQ_I64(svc->rt.state, HS_SVC_STOPPED);
        HS_CHECK(!hs_state_is_failed(&svc->rt));
    }

    /* The same name twice is a refusal, not a silent second copy. */
    HS_EQ_ERR(load(&f, "base.service", TEXT_INTERNAL, err, sizeof(err)),
              EEXIST);
    HS_EQ_STR(err, "already loaded");
    HS_EQ_I64(hs_supervisor_service_count(f.sup), 1);

    /* A client can name the unit without the suffix on unload. */
    HS_EQ_ERR(hs_supervisor_unload(f.sup, "base", err, sizeof(err)), 0);
    HS_EQ_I64(hs_supervisor_service_count(f.sup), 0);
    HS_CHECK(hs_supervisor_find(f.sup, "base") == NULL);

    HS_EQ_ERR(hs_supervisor_unload(f.sup, "base", err, sizeof(err)), ENOENT);
    HS_EQ_STR(err, "no such unit");
    fixture_close(&f);
}

static void test_parse_refusal(void)
{
    struct fixture f;
    char err[192];

    if (!fixture_open(&f))
        return;
    HS_CHECK(load(&f, "bad.service", TEXT_BAD, err, sizeof(err)) < 0);
    /* The reason names the line: a loader that says only "no" is useless. */
    HS_CHECK(strncmp(err, "line 2: unknown value", 21) == 0);
    HS_EQ_I64(hs_supervisor_service_count(f.sup), 0);
    fixture_close(&f);
}

static void test_unload_refusals(void)
{
    struct fixture f;
    char err[192];
    struct hs_service *svc;

    if (!fixture_open(&f))
        return;
    HS_EQ_ERR(load(&f, "a.service", TEXT_INTERNAL, err, sizeof(err)), 0);
    svc = hs_supervisor_find(f.sup, "a");
    HS_CHECK(svc != NULL);
    if (!svc) {
        fixture_close(&f);
        return;
    }

    /* Running services are not unloaded: the child has nowhere to go. */
    HS_EQ_ERR(hs_supervisor_start(f.sup, svc), 0);
    HS_EQ_I64(svc->rt.state, HS_SVC_STARTED);
    HS_EQ_ERR(hs_supervisor_unload(f.sup, "a", err, sizeof(err)), EBUSY);
    HS_EQ_STR(err, "still active");

    HS_EQ_ERR(hs_supervisor_stop(f.sup, svc), 0);
    HS_EQ_I64(svc->rt.state, HS_SVC_STOPPED);

    /* A unit anything still names stays: dropping it would leave an edge
     * pointing at freed memory. */
    HS_EQ_ERR(load(&f, "b.service", "[Unit]\nGate=a\n[Service]\nReady=none\n",
                   err, sizeof(err)), 0);
    HS_EQ_ERR(hs_supervisor_unload(f.sup, "a", err, sizeof(err)), EBUSY);
    HS_EQ_STR(err, "still required by another unit");

    /* Unload the dependent first, then the requirement. */
    HS_EQ_ERR(hs_supervisor_unload(f.sup, "b", err, sizeof(err)), 0);
    HS_EQ_ERR(hs_supervisor_unload(f.sup, "a", err, sizeof(err)), 0);
    HS_EQ_I64(hs_supervisor_service_count(f.sup), 0);
    fixture_close(&f);
}

static void test_missing_requirement_revives(void)
{
    struct fixture f;
    char err[192];
    struct hs_service *b;

    if (!fixture_open(&f))
        return;
    /* B first, while its requirement does not exist. */
    HS_EQ_ERR(load(&f, "b.service",
                   "[Unit]\nGate=a\n[Service]\nReady=none\n", err,
                   sizeof(err)),
              0);
    b = hs_supervisor_find(f.sup, "b");
    HS_CHECK(b != NULL);
    if (!b) {
        fixture_close(&f);
        return;
    }
    HS_CHECK(b->dep_missing);
    HS_CHECK(hs_supervisor_start_with_deps(f.sup, b) < 0);
    HS_CHECK(hs_state_is_failed(&b->rt));
    HS_EQ_I64(b->rt.reason, HS_STOP_DEPFAILED);

    /* Loading the requirement re-resolves the graph and clears the verdict
     * that was only ever a conclusion about a missing file. */
    HS_EQ_ERR(load(&f, "a.service", TEXT_INTERNAL, err, sizeof(err)), 0);
    HS_CHECK(!b->dep_missing);
    HS_CHECK(!hs_state_is_failed(&b->rt));
    HS_EQ_ERR(hs_supervisor_start_with_deps(f.sup, b), 0);
    HS_EQ_I64(b->rt.state, HS_SVC_STARTED);
    HS_EQ_I64(hs_supervisor_find(f.sup, "a")->rt.state, HS_SVC_STARTED);

    fixture_close(&f);
}

/* "Stopped" says the state machine has an answer; it does not say the unit
 * owns nothing. Reloading a config under a child that is still running would
 * have that child reaped against a list it was not started from. */
static void test_quiescent_counts_aux_children(void)
{
    struct fixture f;
    struct hs_service *svc;

    if (!fixture_open(&f)) {
        HS_CHECK(!"fixture");
        return;
    }
    svc = hs_service_create(f.sup, "quiet");
    HS_CHECK(svc != NULL);
    if (svc) {
        svc->cfg.type = HS_SVC_TYPE_INTERNAL;
        HS_CHECK(hs_service_is_quiescent(svc));
        svc->stop_pid = 1111;
        HS_CHECK(!hs_service_is_quiescent(svc));
        svc->stop_pid = -1;
        svc->pre_pid = 2222;
        HS_CHECK(!hs_service_is_quiescent(svc));
        svc->pre_pid = -1;
        svc->start_post_pid = 3333;
        HS_CHECK(!hs_service_is_quiescent(svc));
        svc->start_post_pid = -1;
        svc->stop_post_pid = 4444;
        HS_CHECK(!hs_service_is_quiescent(svc));
        svc->stop_post_pid = -1;
        HS_CHECK(hs_service_is_quiescent(svc));
    }
    fixture_close(&f);
}

/* A template that names a file for its input is warned about at load: an
 * Accept=yes instance is handed the connection as fd 0, so the file is never
 * opened there. Not an error, because a manually started instance does read
 * it -- and a warning is the only severity that can say both. */
static void test_template_stdin_warning(void)
{
    struct fixture f;
    struct hs_diag_list diags;
    const char *tmpl = "[Service]\nReady=spawn\n"
                       "StandardInput=file:/etc/answers\n"
                       "Run=/bin/true\n";
    const char *plain = "[Service]\nReady=none\n"
                        "StandardInput=file:/etc/answers\n";

    if (!fixture_open(&f))
        return;
    hs_diag_init(&diags);
    HS_EQ_I64(hs_supervisor_load_text(f.sup, "foo@.service", tmpl,
                                      strlen(tmpl), &diags, NULL, 0),
              0);
    HS_CHECK(diags.warnings >= 1);

    /* An ordinary service reads that file, and saying anything about it would
     * be noise in every unit that uses the key for its real purpose. */
    hs_diag_init(&diags);
    HS_EQ_I64(hs_supervisor_load_text(f.sup, "bar.service", plain,
                                      strlen(plain), &diags, NULL, 0),
              0);
    HS_EQ_U64(diags.warnings, 0);
    fixture_close(&f);
}


/* A template is a file, and files are edited, masked and removed while the
 * manager runs. Unloading one used to look only in the service table, find
 * nothing and answer "no such unit": the template stayed, every connection
 * kept instantiating a file that no longer existed, and `ctl unload` was a
 * command with no effect on the one kind of unit it was most needed for. */
static void test_template_lifecycle(void)
{
    struct fixture f;
    char err[128];
    const char *tmpl = "[Service]\nReady=spawn\nRun=/bin/true\n";

    if (!fixture_open(&f))
        return;
    HS_EQ_I64(load(&f, "foo@.service", tmpl, err, sizeof(err)), 0);
    HS_CHECK(hs_supervisor_find_template(f.sup, "foo@.service") != NULL);

    /* Re-loading a template replaces the file it was read from: that is what
     * a rewrite on disk does, and it must not be a second template. */
    HS_EQ_I64(load(&f, "foo@.service", tmpl, err, sizeof(err)), 0);
    HS_CHECK(hs_supervisor_find_template(f.sup, "foo@.service") != NULL);

    HS_EQ_I64(hs_supervisor_unload(f.sup, "foo@.service", err, sizeof(err)), 0);
    HS_CHECK(hs_supervisor_find_template(f.sup, "foo@.service") == NULL);
    HS_EQ_I64(hs_supervisor_unload(f.sup, "foo@.service", err, sizeof(err)),
              -ENOENT);

    /* A template is not a service: the table never held it, and `list` has
     * nothing to say about a file that starts no process of its own. */
    HS_EQ_U64(hs_supervisor_service_count(f.sup), 0);
    fixture_close(&f);
}

/* A template's Gate= is the instance's Gate=.
 *
 * Before the link pass in instantiate, an accepted connection ran regardless of
 * what the template named: the instance was started with hs_supervisor_start()
 * and the config's dependency lists were never turned into edges. The gate now
 * holds it exactly like any other unit, so a connection waits for the database
 * the template asked for. */
static void test_instance_inherits_deps(void)
{
    struct fixture f;
    char err[128];
    const char *tmpl = "[Unit]\nGate=db.service\n[Service]\nReady=spawn\n"
                       "Run=/bin/true\n";

    if (!fixture_open(&f))
        return;
    HS_EQ_I64(load(&f, "db.service", TEXT_INTERNAL, err, sizeof(err)), 0);
    HS_EQ_I64(load(&f, "t@.service", tmpl, err, sizeof(err)), 0);

    /* The instance exists, is parked, and its requirement is a real edge. */
    struct hs_service *inst = hs_supervisor_instantiate(f.sup, "t@.service", -1);

    HS_CHECK(inst != NULL);
    if (!inst) {
        fixture_close(&f);
        return;
    }
    HS_CHECK(inst->cfg.auto_start == false);
    HS_CHECK(inst->is_instance);
    HS_EQ_U64(inst->nreq, 1);
    HS_CHECK(inst->rt.state == HS_SVC_STOPPED);

    /* The connection is answered, not dropped: the instance is in the table
     * and its requirement can be started by hand. */
    HS_CHECK(hs_supervisor_find(f.sup, inst->name) == inst);
    fixture_close(&f);
}

/* A unit that names itself is refused where the file name is still known. */
static void test_self_reference_refused(void)
{
    struct fixture f;
    char err[128];
    const char *self_conflict = "[Unit]\nConflicts=self.service\n"
                                "[Service]\nReady=none\n";
    const char *self_after = "[Unit]\nAfter=self2.service\n"
                             "[Service]\nReady=none\n";

    if (!fixture_open(&f))
        return;
    HS_EQ_I64(load(&f, "self.service", self_conflict, err, sizeof(err)),
              -EINVAL);
    HS_CHECK(strstr(err, "Conflicts= names the unit itself: self.service"));
    HS_EQ_I64(load(&f, "self2.service", self_after, err, sizeof(err)),
              -EINVAL);
    /* Nothing was left behind by either refusal. */
    HS_EQ_U64(hs_supervisor_service_count(f.sup), 0);
    fixture_close(&f);
}

/* RestartLimit= below -1 was stored as written and read as "never". */
static void test_restart_limit_floor(void)
{
    struct fixture f;
    char err[128];
    const char *bad = "[Service]\nReady=none\nRestartLimit=-5\n";
    const char *minus_one = "[Service]\nReady=none\nRestartLimit=-1\n";

    if (!fixture_open(&f))
        return;
    HS_EQ_I64(load(&f, "bad.service", bad, err, sizeof(err)), -EINVAL);
    HS_EQ_I64(load(&f, "never.service", minus_one, err, sizeof(err)), 0);
    fixture_close(&f);
}

int main(int argc, char **argv)
{
    static const struct hs_test_case cases[] = {
        { "start-budget-tri-state", test_start_budget_tri_state },
        { "load-and-unload", test_load_and_unload },
        { "parse-refusal", test_parse_refusal },
        { "unload-refusals", test_unload_refusals },
        { "missing-requirement-revives", test_missing_requirement_revives },
        { "quiescent-counts-aux-children",
          test_quiescent_counts_aux_children },
        { "template-stdin-warning", test_template_stdin_warning },
        { "template-lifecycle", test_template_lifecycle },
        { "instance-inherits-deps", test_instance_inherits_deps },
        { "self-reference-refused", test_self_reference_refused },
        { "restart-limit-floor", test_restart_limit_floor },
    };

    return hs_test_run(cases, HS_ARRAY_LEN(cases), argc, argv);
}
