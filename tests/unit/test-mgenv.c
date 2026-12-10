/*
 * The manager environment: what a control client sets is what the next child
 * inherits, an existing name is replaced rather than duplicated, and the
 * limits are refusals instead of silent truncation.
 *
 * No processes: hs_supervisor_setenv() and hs_supervisor_signal() are pure
 * bookkeeping until a child exists, and the "does the child actually see it"
 * half lives in tests/integration/control.sh where a real exec can answer.
 */
#include "helmsman/compat.h"
#include "helmsman/loop.h"
#include "helmsman/service.h"
#include "helmsman/supervise.h"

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

static void test_set_and_replace(void)
{
    struct fixture f;
    char big[HS_ENV_VALUE_MAX + 8];
    size_t i;

    if (!fixture_open(&f))
        return;
    HS_EQ_I64(hs_supervisor_env_count(f.sup), 0);
    HS_CHECK(hs_supervisor_env_at(f.sup, 0) == NULL);

    HS_EQ_ERR(hs_supervisor_setenv(f.sup, "HELMSMAN_DIR=/run/helmsman"), 0);
    HS_EQ_I64(hs_supervisor_env_count(f.sup), 1);
    HS_EQ_STR(hs_supervisor_env_at(f.sup, 0), "HELMSMAN_DIR=/run/helmsman");

    /* Same name, new value: one entry, last writer wins, like setenv(3). */
    HS_EQ_ERR(hs_supervisor_setenv(f.sup, "HELMSMAN_DIR=/tmp"), 0);
    HS_EQ_I64(hs_supervisor_env_count(f.sup), 1);
    HS_EQ_STR(hs_supervisor_env_at(f.sup, 0), "HELMSMAN_DIR=/tmp");

    /* An empty value is a value, not a deletion. */
    HS_EQ_ERR(hs_supervisor_setenv(f.sup, "HELMSMAN_EMPTY="), 0);
    HS_EQ_I64(hs_supervisor_env_count(f.sup), 2);
    HS_EQ_STR(hs_supervisor_env_at(f.sup, 1), "HELMSMAN_EMPTY=");

    /* Names that are not environment names, and values that do not fit. */
    HS_EQ_ERR(hs_supervisor_setenv(f.sup, "1BAD=x"), EINVAL);
    HS_EQ_ERR(hs_supervisor_setenv(f.sup, "WITH-DASH=x"), EINVAL);
    HS_EQ_ERR(hs_supervisor_setenv(f.sup, "NOEQUALS"), EINVAL);
    HS_EQ_ERR(hs_supervisor_setenv(f.sup, "=x"), EINVAL);
    HS_EQ_ERR(hs_supervisor_setenv(f.sup, NULL), EINVAL);

    (void)memset(big, 'v', sizeof(big) - 1);
    big[sizeof(big) - 1] = '\0';
    HS_EQ_ERR(hs_supervisor_setenv(f.sup, "LONG="), 0);
    {
        char assign[HS_ENV_VALUE_MAX + 32];

        (void)snprintf(assign, sizeof(assign), "LONG=%s", big);
        HS_EQ_ERR(hs_supervisor_setenv(f.sup, assign), ENOSPC);
    }
    /* The refused assignment left the old value alone. */
    HS_EQ_STR(hs_supervisor_env_at(f.sup, hs_supervisor_env_count(f.sup) - 1),
              "LONG=");

    fixture_close(&f);

    /* A fresh table: HS_ENV_MAX distinct names fit, the next one does not, and
     * replacing an existing name still works when the table is full. */
    if (!fixture_open(&f))
        return;
    for (i = 0; i < HS_ENV_MAX; i++) {
        char assign[32];

        (void)snprintf(assign, sizeof(assign), "V%zu=1", i);
        HS_EQ_ERR(hs_supervisor_setenv(f.sup, assign), 0);
    }
    HS_EQ_I64(hs_supervisor_env_count(f.sup), HS_ENV_MAX);
    HS_EQ_ERR(hs_supervisor_setenv(f.sup, "OVERFLOW=1"), ENOSPC);
    HS_EQ_ERR(hs_supervisor_setenv(f.sup, "V0=2"), 0);
    HS_EQ_STR(hs_supervisor_env_at(f.sup, 0), "V0=2");

    fixture_close(&f);
}

static void test_unset(void)
{
    struct fixture f;

    if (!fixture_open(&f))
        return;
    HS_EQ_ERR(hs_supervisor_setenv(f.sup, "A=1"), 0);
    HS_EQ_ERR(hs_supervisor_setenv(f.sup, "B=2"), 0);
    HS_EQ_ERR(hs_supervisor_setenv(f.sup, "C=3"), 0);

    /* Removing from the middle keeps the rest reachable: no holes. */
    HS_EQ_ERR(hs_supervisor_unsetenv(f.sup, "B"), 0);
    HS_EQ_I64(hs_supervisor_env_count(f.sup), 2);
    HS_EQ_STR(hs_supervisor_env_at(f.sup, 0), "A=1");
    HS_EQ_STR(hs_supervisor_env_at(f.sup, 1), "C=3");
    HS_CHECK(hs_supervisor_env_at(f.sup, 2) == NULL);

    HS_EQ_ERR(hs_supervisor_unsetenv(f.sup, "B"), ENOENT);
    HS_EQ_ERR(hs_supervisor_unsetenv(f.sup, "BAD-NAME"), EINVAL);
    HS_EQ_ERR(hs_supervisor_unsetenv(f.sup, NULL), EINVAL);

    /* "A" does not match "AB=1": the '=' is part of the comparison. */
    HS_EQ_ERR(hs_supervisor_setenv(f.sup, "AB=1"), 0);
    /* "AC" is absent; a prefix that only shares letters must not match. */
    HS_EQ_ERR(hs_supervisor_unsetenv(f.sup, "AC"), ENOENT);
    HS_EQ_ERR(hs_supervisor_unsetenv(f.sup, "AB"), 0);

    fixture_close(&f);
}

static void test_signal_refusals(void)
{
    struct fixture f;
    struct hs_service *svc;

    if (!fixture_open(&f))
        return;
    svc = hs_service_create(f.sup, "sleeper");
    HS_CHECK(svc != NULL);
    if (!svc) {
        fixture_close(&f);
        return;
    }
    /* Nothing has been spawned: an honest "no such process" beats a signal to
     * whatever pid the number happens to name now. */
    HS_EQ_ERR(hs_supervisor_signal(f.sup, svc, 15), ESRCH);
    HS_EQ_ERR(hs_supervisor_signal(f.sup, svc, 0), EINVAL);
    HS_EQ_ERR(hs_supervisor_signal(f.sup, NULL, 15), EINVAL);
    HS_EQ_ERR(hs_supervisor_signal(NULL, svc, 15), EINVAL);

    fixture_close(&f);
}

int main(int argc, char **argv)
{
    static const struct hs_test_case cases[] = {
        { "set-and-replace", test_set_and_replace },
        { "unset", test_unset },
        { "signal-refusals", test_signal_refusals },
    };

    return hs_test_run(cases, HS_ARRAY_LEN(cases), argc, argv);
}
