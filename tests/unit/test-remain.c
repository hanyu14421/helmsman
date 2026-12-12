/*
 * RemainAfterExit=: a one-shot that stays up.
 *
 * The unit is a record, not a process: once the work is done and it succeeded,
 * "started" means "this has been done". Anything else -- a failure, a signal,
 * no RemainAfterExit= at all -- is still the ordinary one-shot ending, and the
 * state has to say so.
 */
#include "helmsman/install.h"
#include "helmsman/unit.h"

#include "framework/hs_test.h"

static void test_default_is_off(void)
{
    struct hs_service_config cfg;
    struct hs_diag_list diags;

    static const char text[] = "[Service]\nType=oneshot\nExecStart=/bin/true\n";

    hs_diag_init(&diags);
    hs_service_config_init(&cfg);
    HS_CHECK(hs_unit_load_kind(text, strlen(text), &cfg, HS_UNIT_SERVICE,
                               &diags) == 0);
    HS_CHECK(!cfg.remain_after_exit);
    HS_EQ_U64(diags.errors, 0);
    hs_service_config_free(&cfg);
}

static void test_oneshot_accepts_it(void)
{
    struct hs_service_config cfg;
    struct hs_diag_list diags;
    static const char text[] = "[Service]\nType=oneshot\nExecStart=/bin/true\n"
                               "RemainAfterExit=yes\n";

    hs_diag_init(&diags);
    hs_service_config_init(&cfg);
    HS_CHECK(hs_unit_load_kind(text, strlen(text), &cfg, HS_UNIT_SERVICE,
                               &diags) == 0);
    HS_CHECK(cfg.remain_after_exit);
    HS_EQ_U64(diags.errors, 0);
    HS_EQ_U64(diags.warnings, 0);
    hs_service_config_free(&cfg);
}

static void test_other_types_get_a_warning(void)
{
    struct hs_service_config cfg;
    struct hs_diag_list diags;
    static const char text[] = "[Service]\nType=simple\nExecStart=/bin/sleep 1\n"
                               "RemainAfterExit=yes\n";

    hs_diag_init(&diags);
    hs_service_config_init(&cfg);
    HS_CHECK(hs_unit_load_kind(text, strlen(text), &cfg, HS_UNIT_SERVICE,
                               &diags) == 0);
    /* Not an error: the unit still works, it just cannot hold that state. */
    HS_EQ_U64(diags.errors, 0);
    HS_CHECK(diags.warnings > 0);
    hs_service_config_free(&cfg);
}

static const struct hs_test_case cases[] = {
    {"default-off", test_default_is_off},
    {"oneshot-yes", test_oneshot_accepts_it},
    {"simple-warns", test_other_types_get_a_warning},
};

int main(int argc, char **argv)
{
    return hs_test_run(cases, HS_ARRAY_LEN(cases), argc, argv);
}
