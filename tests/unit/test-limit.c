/*
 * LimitNOFILE=: the one spelling the key accepts, and the warning it earns
 * when the number is one only a privileged manager could set.
 */
#include "helmsman/rlimit.h"
#include "helmsman/unit.h"

#include "unit/value.h"

#include "framework/hs_test.h"

#include <errno.h>
#include <stdint.h>
#include <string.h>
#include <sys/resource.h>

static void parse_values(void)
{
    int64_t v = 0;

    HS_CHECK(hs_value_limit("64", &v));
    HS_EQ_I64(v, 64);
    HS_CHECK(hs_value_limit("65536", &v));
    HS_EQ_I64(v, 65536);
    HS_CHECK(hs_value_limit("infinity", &v));
    HS_EQ_I64(v, HS_LIMIT_INFINITY);
    /* "max" is the same word the kernel headers use, and costs nothing. */
    HS_CHECK(hs_value_limit("max", &v));
    HS_EQ_I64(v, HS_LIMIT_INFINITY);
    HS_CHECK(hs_value_limit("+64", &v));
    HS_EQ_I64(v, 64);
    /* Zero is a value, not "unset": LimitCORE=0 is how a unit says "no core
     * file", which is the most ordinary use of the whole family. */
    HS_CHECK(hs_value_limit("0", &v));
    HS_EQ_I64(v, 0);
}

static void reject_values(void)
{
    int64_t v = 0;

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
    HS_EQ_I64(cfg.limit_nofile, 4096);
    hs_service_config_free(&cfg);

    /* The default is "leave the manager's alone", which -1 spells: zero is
     * a limit a unit may really ask for. */
    hs_service_config_init(&cfg);
    HS_EQ_I64(cfg.limit_nofile, HS_LIMIT_UNSET);
    HS_EQ_I64(cfg.limit_core, HS_LIMIT_UNSET);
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
    HS_EQ_I64(cfg.limit_nofile, 4000000000);
    HS_CHECK(diags.warnings >= 1);
    hs_service_config_free(&cfg);
}

/* Every key in the table is a key in the field table, of the right kind: the
 * two lists are updated together or the feature is half there. */
static void table_is_in_the_field_table(void)
{
    size_t i;

    for (i = 0; i < hs_rlimit_slot_count; i++) {
        const struct hs_rlimit_slot *slot = &hs_rlimit_slots[i];
        size_t j;
        bool found = false;

        for (j = 0; j < hs_service_field_count; j++) {
            const struct hs_field *f = &hs_service_fields[j];

            if (strcmp(f->section, "Service") == 0 &&
                strcmp(f->name, slot->key) == 0) {
                found = f->kind == HS_FIELD_LIMIT;
                break;
            }
        }
        HS_CHECK_MSG(found, "%s", slot->key);
    }
    HS_EQ_U64(hs_rlimit_slot_count, 6);
}

/* The whole family loads into its own field, and a zero stays a zero. */
static void loads_the_whole_family(void)
{
    const char *text =
        "[Service]\n"
        "Type=internal\n"
        "LimitNOFILE=1024\n"
        "LimitNPROC=64\n"
        "LimitCORE=0\n"
        "LimitAS=infinity\n"
        "LimitMEMLOCK=65536\n"
        "LimitSTACK=8388608\n";
    struct hs_service_config cfg;
    struct hs_diag_list diags;

    hs_service_config_init(&cfg);
    HS_EQ_I64(hs_unit_load(text, strlen(text), &cfg, &diags), 0);
    HS_EQ_I64(cfg.limit_nofile, 1024);
    HS_EQ_I64(cfg.limit_nproc, 64);
    HS_EQ_I64(cfg.limit_core, 0);
    HS_EQ_I64(cfg.limit_as, HS_LIMIT_INFINITY);
    HS_EQ_I64(cfg.limit_memlock, 65536);
    HS_EQ_I64(cfg.limit_stack, 8388608);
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
        { "table-is-in-the-field-table", table_is_in_the_field_table },
        { "loads-the-whole-family", loads_the_whole_family },
    };

    return hs_test_run(cases, HS_ARRAY_LEN(cases), argc, argv);
}
