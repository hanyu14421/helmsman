/*
 * Cloning a template's configuration for one instance.
 *
 * The clone has to be invisible: same numbers, same strings, same argv -- and
 * nothing shared with the original, because the template outlives every
 * instance made from it and may be reloaded while they run.
 */
#include "helmsman/unit.h"

#include "framework/hs_test.h"

#include <stdlib.h>
#include <string.h>

static void load_kind(const char *text, enum hs_unit_kind kind,
                      struct hs_service_config *cfg)
{
    struct hs_diag_list diags;
    int rc;

    hs_diag_init(&diags);
    hs_service_config_init(cfg);
    rc = hs_unit_load_kind(text, strlen(text), cfg, kind, &diags);
    if (rc != 0 || diags.errors > 0)
        HS_CHECK(!"the fixture does not load");
}

static void load(const char *text, struct hs_service_config *cfg)
{
    load_kind(text, HS_UNIT_SERVICE, cfg);
}

static void command_line_survives(void)
{
    struct hs_service_config src;
    struct hs_service_config dst;

    /* A quoted script: the argument that contains spaces and quotes is the
     * one a shared-buffer clone gets wrong. */
    load("[Service]\nType=simple\n"
         "ExecStart=/bin/sh -c 'echo hi; exit 3'\n"
         "ExecStop=/bin/sh -c 'echo bye'\n", &src);
    HS_EQ_U64(src.cmd.argc, 3);
    HS_EQ_I64(hs_service_config_clone(&dst, &src), 0);
    HS_EQ_U64(dst.cmd.argc, src.cmd.argc);
    HS_CHECK(dst.cmd.argv[0] && strcmp(dst.cmd.argv[0], "/bin/sh") == 0);
    HS_CHECK(dst.cmd.argv[1] && strcmp(dst.cmd.argv[1], "-c") == 0);
    HS_CHECK(dst.cmd.argv[2] &&
             strcmp(dst.cmd.argv[2], "echo hi; exit 3") == 0);
    HS_CHECK(dst.cmd.argv[3] == NULL);
    HS_EQ_U64(dst.cmd_stop.argc, src.cmd_stop.argc);
    HS_CHECK(dst.cmd_stop.argv[2] &&
             strcmp(dst.cmd_stop.argv[2], "echo bye") == 0);
    hs_service_config_free(&dst);
    hs_service_config_free(&src);
}

static void nothing_is_shared(void)
{
    struct hs_service_config src;
    struct hs_service_config dst;

    load("[Unit]\nDescription=hello\n"
         "[Service]\nType=simple\n"
         "ExecStart=/bin/sleep 5\n"
         "Environment=A=1\n"
         "ExecStartPre=/bin/true\n", &src);
    HS_EQ_I64(hs_service_config_clone(&dst, &src), 0);
    HS_CHECK(dst.description != src.description);
    HS_CHECK(dst.exec_start != src.exec_start);
    HS_CHECK(dst.cmd.buf != src.cmd.buf);
    HS_CHECK(dst.environment.items[0] != src.environment.items[0]);
    HS_CHECK(strcmp(dst.environment.items[0], "A=1") == 0);
    HS_CHECK(dst.exec_start_pre.items[0] != src.exec_start_pre.items[0]);
    /* Editing the copy must not move the original. */
    dst.exec_start[0] = 'X';
    HS_CHECK(src.exec_start[0] == '/');
    hs_service_config_free(&dst);
    hs_service_config_free(&src);
}

static void defaults_and_flags_come_along(void)
{
    struct hs_service_config src;
    struct hs_service_config dst;

    load_kind("[Socket]\nListenStream=/tmp/x\nAccept=yes\nMaxConnections=3\n",
              HS_UNIT_SOCKET, &src);
    HS_EQ_I64(hs_service_config_clone(&dst, &src), 0);
    HS_CHECK(dst.accept_connections);
    HS_EQ_I64(dst.max_connections, 3);
    HS_EQ_I64(dst.kind, HS_UNIT_SOCKET);
    HS_EQ_U64(dst.stop_timeout_ms, src.stop_timeout_ms);
    hs_service_config_free(&dst);
    hs_service_config_free(&src);
}

int main(int argc, char **argv)
{
    static const struct hs_test_case cases[] = {
        { "command-line", command_line_survives },
        { "nothing-shared", nothing_is_shared },
        { "flags-and-defaults", defaults_and_flags_come_along },
    };

    return hs_test_run(cases, HS_ARRAY_LEN(cases), argc, argv);
}
