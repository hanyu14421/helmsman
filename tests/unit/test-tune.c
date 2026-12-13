/*
 * Nice= and OOMScoreAdjust=: the clamping arithmetic, and the one property
 * the rest of the code depends on -- that "unset" cannot be spelled in a unit
 * file, so a zero nice stays distinguishable from "the unit said nothing".
 */
#include "helmsman/tune.h"
#include "helmsman/unit.h"

#include "framework/hs_test.h"

#include <string.h>

static void clamps_nice(void)
{
    HS_EQ_I64(hs_tune_nice(0), 0);
    HS_EQ_I64(hs_tune_nice(7), 7);
    HS_EQ_I64(hs_tune_nice(-20), -20);
    HS_EQ_I64(hs_tune_nice(19), 19);
    /* The kernel has no other values; 99 means "as low as possible". */
    HS_EQ_I64(hs_tune_nice(99), 19);
    HS_EQ_I64(hs_tune_nice(-99), -20);
    HS_EQ_I64(hs_tune_nice(HS_TUNE_UNSET), 19);
}

static void clamps_oom(void)
{
    HS_EQ_I64(hs_tune_oom(0), 0);
    /* Negative oom scores are the interesting direction: they buy the process
     * out of the kernel's choice of victim. */
    HS_EQ_I64(hs_tune_oom(-1000), -1000);
    HS_EQ_I64(hs_tune_oom(1000), 1000);
    HS_EQ_I64(hs_tune_oom(4000), 1000);
    HS_EQ_I64(hs_tune_oom(-4000), -1000);
}

static void unset_is_unreachable(void)
{
    /* value parsing stops at a million, and the sentinel is one past it; if
     * this ever stops holding, "Nice=1000001" would silently mean "unset". */
    HS_CHECK(HS_TUNE_UNSET > 1000000L);
    HS_CHECK(HS_TUNE_UNSET > HS_NICE_MAX);
    HS_CHECK(HS_TUNE_UNSET > HS_OOM_MAX);
}

static void defaults_are_unset(void)
{
    struct hs_service_config cfg;

    hs_service_config_init(&cfg);
    /* Zero is a legal nice and a legal oom score, so "not named" has to be a
     * third value or the key could never say "the kernel default". */
    HS_EQ_I64(cfg.nice, HS_TUNE_UNSET);
    HS_EQ_I64(cfg.oom_score_adj, HS_TUNE_UNSET);
    hs_service_config_free(&cfg);
}

static void apply_is_harmless_without_keys(void)
{
    struct hs_service_config cfg;

    hs_service_config_init(&cfg);
    /* No key named: the child must not touch the process at all. */
    HS_EQ_I64(hs_tune_apply(&cfg), 0);
    HS_EQ_I64(hs_tune_apply(NULL), 0);
    hs_service_config_free(&cfg);
}

/* A unit file can name both keys, and both land in their own field. */
static void loads_both_keys(void)
{
    const char *text =
        "[Service]\n"
        "Type=internal\n"
        "Nice=7\n"
        "OOMScoreAdjust=-500\n";
    struct hs_service_config cfg;
    struct hs_diag_list diags;

    hs_service_config_init(&cfg);
    HS_EQ_I64(hs_unit_load(text, strlen(text), &cfg, &diags), 0);
    HS_EQ_I64(cfg.nice, 7);
    HS_EQ_I64(cfg.oom_score_adj, -500);
    hs_service_config_free(&cfg);
}

/* A value the parser cannot hold is an error at load time, not a clamp: only
 * the kernel's narrower range is clamped. */
static void rejects_a_value_off_the_scale(void)
{
    const char *text = "[Service]\nType=internal\nNice=99999999\n";
    struct hs_service_config cfg;
    struct hs_diag_list diags;

    hs_service_config_init(&cfg);
    HS_CHECK(hs_unit_load(text, strlen(text), &cfg, &diags) != 0);
    hs_service_config_free(&cfg);
}

int main(int argc, char **argv)
{
    const struct hs_test_case cases[] = {
        { "clamps-nice", clamps_nice },
        { "clamps-oom", clamps_oom },
        { "unset-is-unreachable", unset_is_unreachable },
        { "defaults-are-unset", defaults_are_unset },
        { "apply-is-harmless-without-keys", apply_is_harmless_without_keys },
        { "loads-both-keys", loads_both_keys },
        { "rejects-a-value-off-the-scale", rejects_a_value_off_the_scale },
    };

    return hs_test_run(cases, HS_ARRAY_LEN(cases), argc, argv);
}
