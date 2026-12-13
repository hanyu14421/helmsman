/*
 * UMask=: the one place a unit can say what its own files are created under,
 * and the reason "not named" has to be a value of its own -- 0000 is a mask
 * somebody may want.
 */
#include "helmsman/unit.h"

#include "framework/hs_test.h"

#include <string.h>

static void default_is_unset(void)
{
    struct hs_service_config cfg;

    hs_service_config_init(&cfg);
    HS_EQ_U64(cfg.umask_mode, HS_UMASK_UNSET);
    /* If this ever collides with a mask the parser can produce, the key would
     * silently mean "not named" for that one value. */
    HS_CHECK(HS_UMASK_UNSET > 07777u);
    hs_service_config_free(&cfg);
}

static void loads_an_octal_mask(void)
{
    const char *text =
        "[Service]\n"
        "Type=internal\n"
        "UMask=0077\n";
    struct hs_service_config cfg;
    struct hs_diag_list diags;

    hs_service_config_init(&cfg);
    HS_EQ_I64(hs_unit_load(text, strlen(text), &cfg, &diags), 0);
    HS_EQ_U64(cfg.umask_mode, 0077);
    hs_service_config_free(&cfg);
}

static void loads_zero(void)
{
    const char *text = "[Service]\nType=internal\nUMask=0000\n";
    struct hs_service_config cfg;
    struct hs_diag_list diags;

    hs_service_config_init(&cfg);
    HS_EQ_I64(hs_unit_load(text, strlen(text), &cfg, &diags), 0);
    /* Zero is a mask: "give the program exactly the modes it asks for". */
    HS_EQ_U64(cfg.umask_mode, 0);
    hs_service_config_free(&cfg);
}

static void rejects_a_non_octal_digit(void)
{
    const char *text = "[Service]\nType=internal\nUMask=0899\n";
    struct hs_service_config cfg;
    struct hs_diag_list diags;

    hs_service_config_init(&cfg);
    HS_CHECK(hs_unit_load(text, strlen(text), &cfg, &diags) != 0);
    hs_service_config_free(&cfg);
}

int main(int argc, char **argv)
{
    const struct hs_test_case cases[] = {
        { "default-is-unset", default_is_unset },
        { "loads-an-octal-mask", loads_an_octal_mask },
        { "loads-zero", loads_zero },
        { "rejects-a-non-octal-digit", rejects_a_non_octal_digit },
    };

    return hs_test_run(cases, HS_ARRAY_LEN(cases), argc, argv);
}
