/* .timer units: the name mapping, the kind rules and the trigger checks.
 *
 * The end-to-end path (a deadline starts the service, repeatedly) is an
 * integration test; what is here is everything that can be wrong without a
 * manager: a suffix that maps to the wrong unit, a trigger in the wrong kind
 * of file, a timer with nothing to fire on.
 */
#include "helmsman/install.h"
#include "helmsman/supervise.h"
#include "helmsman/unit.h"

#include "supervisor-internal.h"

#include "framework/hs_test.h"

#include <errno.h>
#include <stdint.h>
#include <string.h>

static void names(void)
{
    char buf[64];

    hs_timer_service_name("backup.timer", buf, sizeof(buf));
    HS_REQUIRE(strcmp(buf, "backup.service") == 0);
    hs_timer_service_name("backup", buf, sizeof(buf));
    HS_REQUIRE(strcmp(buf, "backup.service") == 0);

    hs_timer_unit_name("backup.service", buf, sizeof(buf));
    HS_REQUIRE(strcmp(buf, "backup.timer") == 0);
    hs_timer_unit_name("backup", buf, sizeof(buf));
    HS_REQUIRE(strcmp(buf, "backup.timer") == 0);

    /* Round trip: a name that already carries the wrong suffix is not
     * rewritten into a longer one. */
    hs_timer_unit_name("backup.timer", buf, sizeof(buf));
    HS_REQUIRE(strcmp(buf, "backup.timer.timer") != 0);
}

static void kinds(void)
{
    HS_REQUIRE(hs_unit_kind_of_name("backup.timer") == HS_UNIT_TIMER);
    HS_REQUIRE(hs_unit_kind_of_name("backup.service") == HS_UNIT_SERVICE);
    HS_REQUIRE(hs_unit_kind_of_name("backup.socket") == HS_UNIT_SOCKET);
    HS_REQUIRE(hs_unit_kind_of_name("timer") == HS_UNIT_SERVICE);
}

static int load(const char *text, struct hs_service_config *cfg,
                struct hs_diag_list *diags, enum hs_unit_kind kind)
{
    int rc;

    hs_service_config_init(cfg);
    hs_diag_init(diags);
    rc = hs_unit_load_kind(text, strlen(text), cfg, kind, diags);
    if (rc == 0)
        hs_unit_check_kind(cfg, diags);
    return (rc == 0 && diags->errors > 0) ? -EINVAL : rc;
}

static void accepts(void)
{
    struct hs_service_config cfg;
    struct hs_diag_list diags;
    static const char *const ok[] = {
        "[Timer]\nOnActiveSec=1\n",
        "[Timer]\nOnBootSec=5\nOnUnitActiveSec=1min\n",
        "[Timer]\nOnCalendar=daily\n",
        "[Timer]\nOnCalendar=Mon..Fri 09:00\nOnCalendar=Sat 10:00\n",
    };
    size_t i;

    for (i = 0; i < HS_ARRAY_LEN(ok); i++) {
        HS_REQUIRE(load(ok[i], &cfg, &diags, HS_UNIT_TIMER) == 0);
        HS_REQUIRE(diags.errors == 0);
        hs_service_config_free(&cfg);
    }
    /* Triggers arrive as written: a bare number is seconds. */
    HS_REQUIRE(load("[Timer]\nOnBootSec=5\n", &cfg, &diags, HS_UNIT_TIMER) ==
               0);
    HS_EQ_U64(cfg.on_boot_ms, 5000);
    HS_EQ_U64(cfg.on_active_ms, UINT64_MAX);
    hs_service_config_free(&cfg);

    /* Persistent= is a plain boolean and off unless written: a timer that
     * catches up by default would run a daily job on every single boot. */
    HS_REQUIRE(load("[Timer]\nOnCalendar=daily\nPersistent=yes\n", &cfg,
                    &diags, HS_UNIT_TIMER) == 0);
    HS_REQUIRE(cfg.persistent);
    hs_service_config_free(&cfg);
    HS_REQUIRE(load("[Timer]\nOnCalendar=daily\n", &cfg, &diags,
                    HS_UNIT_TIMER) == 0);
    HS_REQUIRE(!cfg.persistent);
    hs_service_config_free(&cfg);

    /* Unit= names what to start; absent, the service of the same name. */
    HS_REQUIRE(load("[Timer]\nOnCalendar=daily\nUnit=backup-job.service\n",
                    &cfg, &diags, HS_UNIT_TIMER) == 0);
    HS_REQUIRE(cfg.unit != NULL && strcmp(cfg.unit, "backup-job.service") == 0);
    hs_service_config_free(&cfg);
    HS_REQUIRE(load("[Timer]\nOnCalendar=daily\n", &cfg, &diags,
                    HS_UNIT_TIMER) == 0);
    HS_REQUIRE(cfg.unit == NULL);
    hs_service_config_free(&cfg);
}

static void rejects(void)
{
    static const char *const bad[] = {
        "[Timer]\nOnActiveSec=nonsense\n",
        "[Timer]\nOnCalendar=Mon..Funday 00:00\n",
        "[Timer]\nDescription=no triggers\n",     /* nothing to fire on */
        "[Timer]\nOnActiveSec=1\n[Service]\nExecStart=/bin/true\n",
        "[Timer]\nOnActiveSec=1\n[Socket]\nListenStream=/tmp/x.sock\n",
        "[Timer]\nOnCalendar=daily\nPersistent=maybe\n",
        "[Timer]\nOnCalendar=daily\nUnit=other.timer\n",
        "[Timer]\nOnCalendar=daily\nUnit=../outside.service\n",
        "[Timer]\nOnCalendar=daily\nUnit=other.socket\n",
    };
    size_t i;

    for (i = 0; i < HS_ARRAY_LEN(bad); i++) {
        struct hs_service_config cfg;
        struct hs_diag_list diags;
        int rc = load(bad[i], &cfg, &diags, HS_UNIT_TIMER);

        if (rc == 0)
            HS_CHECK_MSG(false, "case %zu should be rejected", i);
        HS_CHECK(diags.errors >= 1);
        hs_service_config_free(&cfg);
    }

    /* The triggers are timer-only: a service that carries one is a mistake. */
    {
        struct hs_service_config cfg;
        struct hs_diag_list diags;

        HS_REQUIRE(load("[Service]\nType=internal\nOnCalendar=daily\n", &cfg,
                        &diags, HS_UNIT_SERVICE) != 0);
        hs_service_config_free(&cfg);
    }
}

int main(int argc, char **argv)
{
    const struct hs_test_case cases[] = {
        { "names", names },
        { "kinds", kinds },
        { "accepts", accepts },
        { "rejects", rejects },
    };

    return hs_test_run(cases, HS_ARRAY_LEN(cases), argc, argv);
}
