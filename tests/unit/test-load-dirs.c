/*
 * The four directory keys at the loader's end: the words are kept
 * as written (the supervisor splits and resolves them), the modes default to
 * 0755, and a name that is absolute or walks up is refused where the author
 * can still see the line number.
 */
#include "helmsman/compat.h"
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

static void test_keys(void)
{
    static const char text[] =
        "[Service]\nType=simple\nExecStart=/bin/true\n"
        "RuntimeDirectory=app cache/app\nStateDirectory=app\n"
        "CacheDirectory=cache/app\nLogsDirectory=log/app\n";
    struct hs_service_config cfg;
    struct hs_diag_list diags;

    hs_diag_init(&diags);
    hs_service_config_init(&cfg);
    HS_EQ_U64(cfg.runtime_directory_mode, 0755);
    HS_EQ_U64(cfg.state_directory_mode, 0755);
    HS_EQ_U64(cfg.cache_directory_mode, 0755);
    HS_EQ_U64(cfg.logs_directory_mode, 0755);
    HS_EQ_I64(load(&cfg, &diags, text), 0);
    HS_EQ_U64(cfg.runtime_directory.len, 1);
    HS_EQ_STR(cfg.runtime_directory.items[0], "app cache/app");
    HS_EQ_U64(cfg.state_directory.len, 1);
    HS_EQ_STR(cfg.state_directory.items[0], "app");
    HS_EQ_U64(cfg.cache_directory.len, 1);
    HS_EQ_STR(cfg.cache_directory.items[0], "cache/app");
    HS_EQ_U64(cfg.logs_directory.len, 1);
    HS_EQ_STR(cfg.logs_directory.items[0], "log/app");
    hs_service_config_free(&cfg);
}

static void test_modes(void)
{
    struct hs_service_config cfg;
    struct hs_diag_list diags;

    hs_diag_init(&diags);
    hs_service_config_init(&cfg);
    HS_EQ_I64(load(&cfg, &diags,
                   "[Service]\nType=simple\nExecStart=/bin/true\n"
                   "RuntimeDirectoryMode=0750\nStateDirectoryMode=0700\n"
                   "CacheDirectoryMode=0700\nLogsDirectoryMode=0750\n"),
              0);
    HS_EQ_U64(cfg.runtime_directory_mode, 0750);
    HS_EQ_U64(cfg.state_directory_mode, 0700);
    HS_EQ_U64(cfg.cache_directory_mode, 0700);
    HS_EQ_U64(cfg.logs_directory_mode, 0750);
    hs_service_config_free(&cfg);
}

static void test_names(void)
{
    static const char *const bad[] = {
        "RuntimeDirectory=/run/app",
        "RuntimeDirectory=../app",
        "RuntimeDirectory=app/../other",
        "RuntimeDirectory=app//sub",
        "StateDirectory=/var/lib/app",
        "StateDirectory=..",
        "CacheDirectory=/var/cache/app",
        "CacheDirectory=app/..",
        "LogsDirectory=../log",
        "LogsDirectory=a:b",
    };
    size_t i;

    for (i = 0; i < HS_ARRAY_LEN(bad); i++) {
        char text[192];
        struct hs_service_config cfg;
        struct hs_diag_list diags;

        (void)snprintf(text, sizeof(text),
                       "[Service]\nType=simple\nExecStart=/bin/true\n%s\n",
                       bad[i]);
        hs_diag_init(&diags);
        hs_service_config_init(&cfg);
        HS_EQ_I64(load(&cfg, &diags, text), -EINVAL);
        HS_CHECK_MSG(diags.errors >= 1, "case %zu should be an error", i);
        hs_service_config_free(&cfg);
    }
}

int main(int argc, char **argv)
{
    static const struct hs_test_case cases[] = {
        {"keys", test_keys},
        {"modes", test_modes},
        {"names", test_names},
    };

    return hs_test_run(cases, HS_ARRAY_LEN(cases), argc, argv);
}
