/*
 * The section set: which names exist, what a misspelt one costs, and where
 * annotations go.
 *
 * This lives apart from test-load.c because a section is not a field: it is
 * the unit's claim about what it is, and getting the name wrong loses every
 * key underneath it at once.
 */
#include "helmsman/compat.h"
#include "helmsman/env.h"
#include "helmsman/unit.h"

#include "framework/hs_test.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>

static int load(struct hs_service_config *cfg, struct hs_diag_list *diags,
                const char *text)
{
    return hs_unit_load(text, strlen(text), cfg, diags);
}

static void test_extension_section_is_ignored(void)
{
    struct hs_service_config cfg;
    struct hs_diag_list diags;

    /* [X-...] is the declared place for annotations: silence, not a warning
     * somebody has to learn to ignore. */
    hs_service_config_init(&cfg);
    HS_EQ_I64(load(&cfg, &diags,
                   "[Service]\nType=internal\n[X-Trace]\nA=1\nB=2\n"),
              0);
    HS_EQ_U64(diags.warnings, 0);
    HS_EQ_U64(diags.errors, 0);
    hs_service_config_free(&cfg);
}

static void test_unknown_section_is_an_error(void)
{
    struct hs_service_config cfg;
    struct hs_diag_list diags;
    size_t i;
    bool found = false;

    /* A misspelt section loses every key under it -- After=, Requires=,
     * Restart= -- while the unit still starts. `helmsman-check` printing "ok"
     * for that file is the one outcome worth refusing. */
    hs_service_config_init(&cfg);
    HS_EQ_I64(load(&cfg, &diags,
                   "[Unit]\nAfter=dbus\n[Services]\nType=simple\n"
                   "[Service]\nExecStart=/bin/true\n"),
              -EINVAL);
    HS_CHECK(diags.errors >= 1);
    for (i = 0; i < diags.count; i++) {
        if (strstr(diags.items[i].message, "unknown section") != NULL) {
            found = true;
            HS_CHECK(diags.items[i].severity == HS_DIAG_ERROR);
            HS_EQ_U64(diags.items[i].lineno, 3);
        }
    }
    HS_CHECK_MSG(found, "no diagnostic for the unknown section");
    hs_service_config_free(&cfg);
}

static void test_typo_gets_the_right_hint(void)
{
    struct hs_service_config cfg;
    struct hs_diag_list diags;
    size_t i;
    bool found = false;

    /* Suggestions are derived from the same list of sections the loader
     * accepts, so a section cannot be missing from the hint table -- the two
     * lists drifting apart is a defect this file exists to prevent. */
    hs_service_config_init(&cfg);
    HS_CHECK(load(&cfg, &diags,
                  "[service]\nType=internal\n[Service]\n"
                  "Type=internal\n") == -EINVAL);
    for (i = 0; i < diags.count; i++) {
        if (strstr(diags.items[i].message, "unknown section") != NULL) {
            found = true;
            HS_CHECK(strstr(diags.items[i].hint, "[Service]") != NULL);
        }
    }
    HS_CHECK_MSG(found, "no diagnostic for [service]");
    hs_service_config_free(&cfg);
}


/* A name is a name in every key that takes one. Conflicts=, OnFailure= and
 * OnSuccess= were lists of strings to the loader, and Chain-to= a scalar, so a
 * path in any of them was accepted and then failed at lookup time, where the
 * line number is gone. */
static void test_names_are_checked(void)
{
    struct hs_service_config cfg;
    struct hs_diag_list diags;

    hs_service_config_init(&cfg);
    HS_EQ_I64(load(&cfg, &diags,
                   "[Unit]\nConflicts=../../etc/passwd\n[Service]\n"
                   "Type=internal\n"),
              -EINVAL);
    HS_CHECK(diags.errors >= 1);
    hs_service_config_free(&cfg);

    hs_service_config_init(&cfg);
    HS_EQ_I64(load(&cfg, &diags,
                   "[Unit]\nOnFailure=..%2Fx.service\n[Service]\n"
                   "Type=internal\n"),
              -EINVAL);
    hs_service_config_free(&cfg);

    hs_service_config_init(&cfg);
    HS_EQ_I64(load(&cfg, &diags,
                   "[Unit]\nChain-to=/bin/sh\n[Service]\nType=internal\n"),
              -EINVAL);
    HS_CHECK(diags.errors >= 1);
    hs_service_config_free(&cfg);

    /* And the legal spelling of the same keys is still accepted. */
    hs_service_config_init(&cfg);
    HS_EQ_I64(load(&cfg, &diags,
                   "[Unit]\nConflicts=b.service\nOnFailure=c.service\n"
                   "OnSuccess=d.service\nChain-to=e.service\n"
                   "[Service]\nType=internal\n"),
              0);
    HS_EQ_U64(diags.errors, 0);
    hs_service_config_free(&cfg);
}

int main(int argc, char **argv)
{
    static const struct hs_test_case cases[] = {
        { "extension-section-ignored", test_extension_section_is_ignored },
        { "unknown-section-is-an-error", test_unknown_section_is_an_error },
        { "typo-hint", test_typo_gets_the_right_hint },
        { "names-are-checked", test_names_are_checked },
    };

    return hs_test_run(cases, HS_ARRAY_LEN(cases), argc, argv);
}
