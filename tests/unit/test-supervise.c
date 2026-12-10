/*
 * Supervisor bookkeeping without real children: creation limits, idle
 * tracking, internal services (which never fork), and the shutdown latch.
 * Real processes are the integration test's job.
 */
#include "helmsman/compat.h"
#include "helmsman/loop.h"
#include "helmsman/service.h"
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

static void test_create_and_count(void)
{
    struct fixture f;
    struct hs_service *svc;
    int i;

    HS_REQUIRE(fixture_open(&f));
    HS_CHECK(hs_supervisor_idle(f.sup));

    svc = hs_service_create(f.sup, "alpha");
    HS_REQUIRE(svc != NULL);
    HS_EQ_STR(svc->name, "alpha");
    HS_EQ_I64(svc->pid, -1);
    HS_EQ_I64(svc->rt.state, HS_SVC_STOPPED);
    /* A created-but-never-started service is in STOPPED: the supervisor is
     * still idle. "Registered" is not "running". */
    HS_CHECK(hs_supervisor_idle(f.sup));

    for (i = 1; i < HS_SUPERVISOR_MAX_SERVICES; i++) {
        char name[32];

        (void)snprintf(name, sizeof(name), "svc%d", i);
        HS_REQUIRE(hs_service_create(f.sup, name) != NULL);
    }
    errno = 0;
    HS_EQ_PTR(hs_service_create(f.sup, "one-too-many"), NULL);
    HS_EQ_I64(errno, ENOSPC);

    errno = 0;
    HS_EQ_PTR(hs_service_create(f.sup,
                                "a-name-that-is-definitely-longer-than-sixty-"
                                "four-bytes-and-must-be-refused"), NULL);
    HS_EQ_I64(errno, EINVAL);

    fixture_close(&f);
}

static void test_internal_lifecycle(void)
{
    struct fixture f;
    struct hs_service *svc;

    HS_REQUIRE(fixture_open(&f));
    svc = hs_service_create(f.sup, "setup");
    HS_REQUIRE(svc != NULL);
    svc->cfg.type = HS_SVC_TYPE_INTERNAL;

    HS_EQ_I64(hs_supervisor_start(f.sup, svc), 0);
    HS_EQ_I64(svc->rt.state, HS_SVC_STARTED);
    HS_EQ_I64(svc->pid, -1);
    HS_CHECK(!hs_supervisor_idle(f.sup));

    /* Starting twice is a no-op, not an error. */
    HS_EQ_I64(hs_supervisor_start(f.sup, svc), 0);
    HS_EQ_I64(svc->rt.state, HS_SVC_STARTED);

    HS_EQ_I64(hs_supervisor_stop(f.sup, svc), 0);
    HS_EQ_I64(svc->rt.state, HS_SVC_STOPPED);
    HS_EQ_I64(svc->rt.reason, HS_STOP_TERMREQUEST);
    HS_CHECK(hs_supervisor_idle(f.sup));

    /* Stopping what is already stopped is fine. */
    HS_EQ_I64(hs_supervisor_stop(f.sup, svc), 0);

    fixture_close(&f);
}

static void test_shutdown_latch(void)
{
    struct fixture f;
    struct hs_service *svc;

    HS_REQUIRE(fixture_open(&f));
    svc = hs_service_create(f.sup, "later");
    HS_REQUIRE(svc != NULL);
    svc->cfg.type = HS_SVC_TYPE_INTERNAL;
    HS_EQ_I64(hs_supervisor_start(f.sup, svc), 0);

    hs_supervisor_shutdown(f.sup);
    HS_EQ_I64(svc->rt.state, HS_SVC_STOPPED);
    HS_EQ_I64(hs_supervisor_start(f.sup, svc), -ESHUTDOWN);
    HS_CHECK(hs_supervisor_idle(f.sup));

    fixture_close(&f);
}

static void test_quit_when_idle(void)
{
    struct fixture f;
    struct hs_service *svc;

    HS_REQUIRE(fixture_open(&f));
    /* Nothing running: turning the flag on quits immediately. */
    hs_supervisor_set_quit_when_idle(f.sup, true);

    svc = hs_service_create(f.sup, "keeper");
    HS_REQUIRE(svc != NULL);
    svc->cfg.type = HS_SVC_TYPE_INTERNAL;
    HS_EQ_I64(hs_supervisor_start(f.sup, svc), 0);
    HS_EQ_I64(hs_supervisor_stop(f.sup, svc), 0);

    fixture_close(&f);
}

int main(int argc, char **argv)
{
    static const struct hs_test_case cases[] = {
        { "create-and-count", test_create_and_count },
        { "internal-lifecycle", test_internal_lifecycle },
        { "shutdown-latch", test_shutdown_latch },
        { "quit-when-idle", test_quit_when_idle },
    };

    return hs_test_run(cases, HS_ARRAY_LEN(cases), argc, argv);
}
