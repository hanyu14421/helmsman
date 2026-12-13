/*
 * LimitNOFILE=: the one spelling the key accepts, and the warning it earns
 * when the number is one only a privileged manager could set.
 */
#include "helmsman/unit.h"

#include "unit/value.h"

#include "framework/hs_test.h"

#include <errno.h>
#include <stdint.h>
#include <string.h>
#include <sys/resource.h>

static void parse_values(void)
{
    uint64_t v = 0;

    HS_CHECK(hs_value_limit("64", &v));
    HS_EQ_U64(v, 64);
    HS_CHECK(hs_value_limit("65536", &v));
    HS_EQ_U64(v, 65536);
    HS_CHECK(hs_value_limit("infinity", &v));
    HS_EQ_U64(v, UINT64_MAX);
    /* "max" is the same word the kernel headers use, and costs nothing. */
    HS_CHECK(hs_value_limit("max", &v));
    HS_EQ_U64(v, UINT64_MAX);
    HS_CHECK(hs_value_limit("+64", &v));
    HS_EQ_U64(v, 64);
}

static void reject_values(void)
{
    uint64_t v = 0;

    /* Zero leaves a process with nothing to write its log to. */
    HS_CHECK(!hs_value_limit("0", &v));
    HS_CHECK(!hs_value_limit("", &v));
    HS_CHECK(!hs_value_limit("-1", &v));
    HS_CHECK(!hs_value_limit("64k", &v));
    HS_CHECK(!hs_value_limit("99999999999999999999999999", &v));
}

static void loads_from_a_file(void)
{
    const char *text = "[Service]\nType=internal\nLimitNOFILE=4096\n";
    struct hs_service_config cfg;
    struct hs_diag_list diags;

    hs_service_config_init(&cfg);
    HS_EQ_I64(hs_unit_load(text, strlen(text), &cfg, &diags), 0);
    HS_EQ_U64(cfg.limit_nofile, 4096);
    hs_service_config_free(&cfg);

    /* The default is "leave the manager's alone", which zero spells. */
    hs_service_config_init(&cfg);
    HS_EQ_U64(cfg.limit_nofile, 0);
    hs_service_config_free(&cfg);
}

static void rejects_a_bad_value(void)
{
    const char *text = "[Service]\nType=internal\nLimitNOFILE=lots\n";
    struct hs_service_config cfg;
    struct hs_diag_list diags;

    hs_service_config_init(&cfg);
    HS_EQ_I64(hs_unit_load(text, strlen(text), &cfg, &diags), -EINVAL);
    HS_CHECK(diags.errors >= 1);
    hs_service_config_free(&cfg);
}

/* A number no unprivileged start can reach: warned about, not rejected --
 * under a lucky hard limit the very same file is fine. */
static void warns_past_the_hard_limit(void)
{
    const char *text =
        "[Service]\nType=internal\nLimitNOFILE=4000000000\n";
    struct hs_service_config cfg;
    struct hs_diag_list diags;
    struct rlimit rl;

    if (getrlimit(RLIMIT_NOFILE, &rl) != 0 || rl.rlim_max == RLIM_INFINITY)
        HS_SKIP("the hard limit is infinite here");

    hs_service_config_init(&cfg);
    HS_EQ_I64(hs_unit_load_kind(text, strlen(text), &cfg, HS_UNIT_SERVICE,
                                &diags),
              0);
    HS_EQ_U64(cfg.limit_nofile, 4000000000u);
    HS_CHECK(diags.warnings >= 1);
    hs_service_config_free(&cfg);
}

int main(int argc, char **argv)
{
    const struct hs_test_case cases[] = {
        { "parse-values", parse_values },
        { "reject-values", reject_values },
        { "loads-from-a-file", loads_from_a_file },
        { "rejects-a-bad-value", rejects_a_bad_value },
        { "warns-past-the-hard-limit", warns_past_the_hard_limit },
    };

    return hs_test_run(cases, HS_ARRAY_LEN(cases), argc, argv);
}
