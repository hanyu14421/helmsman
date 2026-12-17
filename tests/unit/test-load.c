/*
 * Loader: every field kind, every diagnostic, and the defaults that a
 * half-written unit ends up with.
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

static void test_defaults(void)
{
    struct hs_service_config cfg;

    hs_service_config_init(&cfg);
    HS_EQ_I64(cfg.type, HS_SVC_TYPE_SIMPLE);
    HS_EQ_I64(cfg.restart, HS_RESTART_NO);
    HS_EQ_I64(cfg.log_type, HS_LOG_NONE);
    HS_EQ_U64(cfg.restart_delay_ms, 200);
    HS_EQ_U64(cfg.stop_timeout_ms, 10000);
    /* TimeoutStartSec= is tri-state: nobody wrote it, so the budget is the
     * default -- which is not the same value as a written 0. */
    HS_EQ_U64(cfg.start_timeout_ms, HS_START_TIMEOUT_UNSET);
    HS_EQ_I64(cfg.restart_limit, -1);
    HS_CHECK(cfg.auto_start);
    HS_CHECK(!cfg.run_as_console);
    HS_EQ_PTR(cfg.exec_start, NULL);
    hs_service_config_free(&cfg);
}

static void test_exec_type(void)
{
    struct hs_service_config cfg;
    struct hs_diag_list diags;

    hs_service_config_init(&cfg);
    HS_EQ_I64(load(&cfg, &diags,
                   "[Service]\nReady=exec\nRun=/bin/true\n"),
              0);
    HS_EQ_I64(cfg.type, HS_SVC_TYPE_EXEC);
    HS_EQ_U64(diags.count, 0);
    hs_service_config_free(&cfg);
}

static void test_internal_unit(void)
{
    struct hs_service_config cfg;
    struct hs_diag_list diags;

    hs_service_config_init(&cfg);
    HS_EQ_I64(load(&cfg, &diags,
                   "[Unit]\nDescription=early setup\n"
                   "[Service]\nReady=none\n"),
              0);
    HS_EQ_STR(cfg.description, "early setup");
    HS_EQ_I64(cfg.type, HS_SVC_TYPE_INTERNAL);
    HS_EQ_U64(diags.count, 0);
    hs_service_config_free(&cfg);
}

static void test_full_service(void)
{
    struct hs_service_config cfg;
    struct hs_diag_list diags;

    hs_service_config_init(&cfg);
    HS_EQ_I64(load(&cfg, &diags,
                   "[Unit]\n"
                   "Order=after local-fs\n"
                   "Order=before network\n"
                   "Gate=local-fs\n"
                   "Ask=logger\n"
                   "[Service]\n"
                   "Ready=spawn\n"
                   "Run=/usr/sbin/sshd -D\n"
                   "RunStopPost=/bin/rm -f /run/sshd.pid\n"
                   "WorkingDirectory=/run\n"
                   "Environment=HOME=/root\n"
                   "Environment=PATH=/bin\n"
                   "RunBefore=/bin/mkdir -p /run/sshd\n"
                   "RunBefore=/bin/sh -c 'chmod 0755 /run/sshd'\n"
                   /* Not "%i": a specifier is a warning now (dialect.c), and
                    * this case is about every field kind parsing cleanly. */
                   "RunAfter=/bin/sh -c 'echo sshd started'\n"
                   "Restart=on-failure\n"
                   "RestartSec=250ms\n"
                   "RestartLimit=3\n"
                   "TimeoutStopSec=2s\n"
                   "StandardOutput=append:/var/log/sshd.log\n"
                   "AtBoot=no\n"),
              0);
    HS_EQ_U64(diags.count, 0);
    HS_EQ_STR(cfg.exec_start, "/usr/sbin/sshd -D");
    HS_EQ_STR(cfg.working_directory, "/run");
    HS_EQ_I64(cfg.restart, HS_RESTART_ON_FAILURE);
    HS_EQ_U64(cfg.restart_delay_ms, 250);
    HS_EQ_I64(cfg.restart_limit, 3);
    HS_EQ_U64(cfg.stop_timeout_ms, 2000);
    HS_EQ_I64(cfg.log_type, HS_LOG_FILE);
    HS_EQ_STR(cfg.log_file, "/var/log/sshd.log");
    HS_CHECK(!cfg.auto_start);
    HS_EQ_U64(cfg.after.len, 1);
    HS_EQ_STR(cfg.after.items[0], "local-fs");
    HS_EQ_STR(cfg.before.items[0], "network");
    HS_EQ_STR(cfg.requires.items[0], "local-fs");
    HS_EQ_STR(cfg.wants.items[0], "logger");
    HS_EQ_U64(cfg.environment.len, 2);
    HS_EQ_STR(cfg.environment.items[1], "PATH=/bin");
    HS_EQ_U64(cfg.exec_start_pre.len, 2);
    HS_EQ_STR(cfg.exec_start_pre.items[0], "/bin/mkdir -p /run/sshd");
    HS_EQ_STR(cfg.exec_start_pre.items[1], "/bin/sh -c 'chmod 0755 /run/sshd'");
    HS_EQ_U64(cfg.exec_start_post.len, 1);
    HS_EQ_STR(cfg.exec_start_post.items[0], "/bin/sh -c 'echo sshd started'");
    HS_EQ_U64(cfg.exec_stop_post.len, 1);
    HS_EQ_STR(cfg.exec_stop_post.items[0], "/bin/rm -f /run/sshd.pid");
    hs_service_config_free(&cfg);
}

static void test_durations(void)
{
    struct {
        const char *value;
        uint64_t expect;
    } good[] = {
        { "0s", 0 }, { "200ms", 200 }, { "1s", 1000 },
        { "1min 30s", 90000 }, { "2h", 7200000 }, { "1d", 86400000 },
        { " 5s ", 5000 }, { "5", 5000 },  /* no unit is seconds */
    };
    size_t i;

    for (i = 0; i < HS_ARRAY_LEN(good); i++) {
        char text[128];
        struct hs_service_config cfg;
        struct hs_diag_list diags;

        (void)snprintf(text, sizeof(text),
                       "[Service]\nReady=none\nTimeoutStopSec=%s\n",
                       good[i].value);
        hs_service_config_init(&cfg);
        HS_EQ_I64(load(&cfg, &diags, text), 0);
        HS_EQ_U64(cfg.stop_timeout_ms, good[i].expect);
        hs_service_config_free(&cfg);
    }
}

static void test_bad_values(void)
{
    static const char *const bad[] = {
        "TimeoutStopSec=5m",      /* bare m is not minutes */
        "TimeoutStopSec=-1s",
        "TimeoutStopSec=x",
        "TimeoutStopSec=1week",
        "TimeoutStopSec=99999999999999999999999999s",
        "AtBoot=maybe",
        "RestartLimit=99999999999",
        "RestartLimit=1.5",
        "Restart=sometimes",
        "Ready=daemon",
    };
    size_t i;

    for (i = 0; i < HS_ARRAY_LEN(bad); i++) {
        char text[192];
        struct hs_service_config cfg;
        struct hs_diag_list diags;

        (void)snprintf(text, sizeof(text),
                       "[Service]\nReady=none\n%s\n", bad[i]);
        hs_service_config_init(&cfg);
        HS_EQ_I64(load(&cfg, &diags, text), -EINVAL);
        HS_CHECK_MSG(diags.errors >= 1, "case %zu should be an error", i);
        hs_service_config_free(&cfg);
    }
}

static void test_unknown_key_suggests(void)
{
    struct hs_service_config cfg;
    struct hs_diag_list diags;
    size_t i;
    bool found = false;

    hs_service_config_init(&cfg);
    HS_EQ_I64(load(&cfg, &diags,
                   "[Service]\nReady=none\nRunn=/bin/true\n"),
              -EINVAL);
    for (i = 0; i < diags.count; i++) {
        if (strstr(diags.items[i].message, "Runn") != NULL) {
            found = true;
            HS_EQ_STR(diags.items[i].hint, "Run");
            HS_EQ_U64(diags.items[i].lineno, 3);
        }
    }
    HS_CHECK_MSG(found, "no diagnostic for the unknown key");
    hs_service_config_free(&cfg);
}

static void test_duplicate_scalar_warns_last_wins(void)
{
    struct hs_service_config cfg;
    struct hs_diag_list diags;

    hs_service_config_init(&cfg);
    HS_EQ_I64(load(&cfg, &diags,
                   "[Service]\nReady=none\nTimeoutStopSec=1s\n"
                   "TimeoutStopSec=3s\n"),
              0);
    HS_EQ_U64(diags.warnings, 1);
    HS_EQ_U64(cfg.stop_timeout_ms, 3000);
    hs_service_config_free(&cfg);
}

static void test_required_exec(void)
{
    struct hs_service_config cfg;
    struct hs_diag_list diags;

    hs_service_config_init(&cfg);
    HS_EQ_I64(load(&cfg, &diags, "[Service]\nReady=spawn\n"), -EINVAL);
    HS_CHECK(diags.errors >= 1);
    hs_service_config_free(&cfg);

    hs_service_config_init(&cfg);
    HS_EQ_I64(load(&cfg, &diags,
                   "[Service]\nReady=spawn\nRun=uptime\n"),
              -EINVAL);
    hs_service_config_free(&cfg);

    hs_service_config_init(&cfg);
    HS_EQ_I64(load(&cfg, &diags,
                   "[Service]\nReady=none\nRun=/bin/true\n"),
              0);
    HS_EQ_U64(diags.warnings, 1); /* internal ignores Run */
    hs_service_config_free(&cfg);
}

/* Preparation commands are kept as written: the list is what the supervisor
 * walks, and a loader that re-joined or re-split them here would be a second
 * implementation of the same parsing. */
static void test_exec_start_pre_accumulates(void)
{
    struct hs_service_config cfg;
    struct hs_diag_list diags;

    hs_service_config_init(&cfg);
    HS_EQ_I64(load(&cfg, &diags,
                   "[Service]\nReady=exit\n"
                   "RunBefore=/bin/a\n"
                   "RunBefore=/bin/b --flag\n"
                   "Run=/bin/c\n"),
              0);
    HS_EQ_U64(cfg.exec_start_pre.len, 2);
    HS_EQ_STR(cfg.exec_start_pre.items[1], "/bin/b --flag");
    hs_service_config_free(&cfg);

    /* An empty value clears the list, like every other list key. */
    hs_service_config_init(&cfg);
    HS_EQ_I64(load(&cfg, &diags,
                   "[Service]\nReady=exit\n"
                   "RunBefore=/bin/a\n"
                   "RunBefore=\n"
                   "Run=/bin/c\n"),
              0);
    HS_EQ_U64(cfg.exec_start_pre.len, 0);
    hs_service_config_free(&cfg);
}

/* A unit with no process of its own cannot run a preparation command, and a
 * loader that accepts it silently leaves the author believing it will. */
static void test_exec_start_pre_never_runs(void)
{
    struct hs_service_config cfg;
    struct hs_diag_list diags;

    hs_service_config_init(&cfg);
    HS_EQ_I64(load(&cfg, &diags,
                   "[Service]\nReady=none\nRunBefore=/bin/a\n"),
              0);
    HS_EQ_U64(diags.warnings, 1);
    HS_EQ_STR(diags.items[0].message,
              "this unit runs no process of its own: "
              "RunBefore= will never run");
    hs_service_config_free(&cfg);
}

static void test_exec_start_post_never_runs(void)
{
    struct hs_service_config cfg;
    struct hs_diag_list diags;

    hs_service_config_init(&cfg);
    HS_EQ_I64(load(&cfg, &diags,
                   "[Service]\nReady=none\nRunAfter=/bin/a\n"),
              0);
    HS_EQ_U64(diags.warnings, 1);
    HS_EQ_STR(diags.items[0].message,
              "this unit runs no process of its own: "
              "RunAfter= will never run");
    hs_service_config_free(&cfg);
}

static void test_environment_needs_equals(void)
{
    struct hs_service_config cfg;
    struct hs_diag_list diags;

    hs_service_config_init(&cfg);
    HS_EQ_I64(load(&cfg, &diags,
                   "[Service]\nReady=none\nEnvironment=HOME\n"),
              -EINVAL);
    HS_EQ_STR(diags.items[0].hint, "write it as KEY=value");
    hs_service_config_free(&cfg);
}

static void test_environment_names_are_checked(void)
{
    struct hs_service_config cfg;
    struct hs_diag_list diags;
    char many[4096];
    size_t n = 0;
    size_t i;

    /* The same rules a control client's setenv gets: a name that would not
     * survive execve() is refused here, not at start. */
    hs_service_config_init(&cfg);
    HS_EQ_I64(load(&cfg, &diags,
                   "[Service]\nReady=none\nEnvironment==x\n"),
              -EINVAL);
    hs_service_config_free(&cfg);

    hs_service_config_init(&cfg);
    HS_EQ_I64(load(&cfg, &diags,
                   "[Service]\nReady=none\nEnvironment=A B=1\n"),
              -EINVAL);
    hs_service_config_free(&cfg);

    hs_service_config_init(&cfg);
    HS_EQ_I64(load(&cfg, &diags,
                   "[Service]\nReady=none\nEnvironment=1ABC=1\n"),
              -EINVAL);
    hs_service_config_free(&cfg);

    /* A value may be empty; an empty value is not an empty assignment. */
    hs_service_config_init(&cfg);
    HS_EQ_I64(load(&cfg, &diags,
                   "[Service]\nReady=none\nEnvironment=EMPTY=\n"),
              0);
    hs_service_config_free(&cfg);

    /* One entry over the table limit. */
    n = (size_t)snprintf(many, sizeof(many), "[Service]\nReady=none\n");
    for (i = 0; i <= (size_t)HS_ENV_MAX; i++)
        n += (size_t)snprintf(many + n, sizeof(many) - n, "Environment=K%zu=1\n", i);
    hs_service_config_init(&cfg);
    HS_EQ_I64(load(&cfg, &diags, many), -EINVAL);
    hs_service_config_free(&cfg);
}

static void test_empty_value_resets(void)
{
    struct hs_service_config cfg;
    struct hs_diag_list diags;

    /* "Key=" unsets a scalar ... */
    hs_service_config_init(&cfg);
    HS_EQ_I64(load(&cfg, &diags,
                   "[Service]\nReady=none\n"
                   "WorkingDirectory=/run\n"
                   "WorkingDirectory=\n"),
              0);
    HS_CHECK(cfg.working_directory == NULL);
    hs_service_config_free(&cfg);

    /* ... and empties a list, including one built by several lines. */
    hs_service_config_init(&cfg);
    HS_EQ_I64(load(&cfg, &diags,
                   "[Unit]\n"
                   "Gate=a\n"
                   "Gate=b\n"
                   "Gate=\n"
                   "[Service]\nReady=none\n"
                   "Environment=A=1\n"
                   "Environment=B=2\n"
                   "Environment=\n"),
              0);
    HS_EQ_U64(cfg.environment.len, 0);
    HS_EQ_U64(cfg.requires.len, 0);
    hs_service_config_free(&cfg);
}

static void test_stdout_values(void)
{
    struct hs_service_config cfg;
    struct hs_diag_list diags;

    /* file: truncates. */
    hs_service_config_init(&cfg);
    HS_EQ_I64(load(&cfg, &diags,
                   "[Service]\nReady=none\n"
                   "StandardOutput=file:/var/log/a.log\n"),
              0);
    HS_EQ_I64(cfg.log_type, HS_LOG_FILE_TRUNC);
    HS_EQ_STR(cfg.log_file, "/var/log/a.log");
    hs_service_config_free(&cfg);

    /* A relative path is refused: the child's cwd is not ours to guess. */
    hs_service_config_init(&cfg);
    HS_EQ_I64(load(&cfg, &diags,
                   "[Service]\nReady=none\nStandardOutput=file:rel.log\n"),
              -EINVAL);
    HS_CHECK(diags.errors > 0);
    hs_service_config_free(&cfg);

    /* No path, and no second key to supply one. */
    hs_service_config_init(&cfg);
    HS_EQ_I64(load(&cfg, &diags,
                   "[Service]\nReady=none\nStandardOutput=file\n"),
              -EINVAL);
    HS_EQ_STR(diags.items[0].hint,
              "expected one of: none, console, pipe, file:PATH, append:PATH");
    hs_service_config_free(&cfg);

    /* pipe: captured by the manager, read back with `catlog`. */
    hs_service_config_init(&cfg);
    HS_EQ_I64(load(&cfg, &diags, "[Service]\nReady=none\n"
                                 "StandardOutput=pipe\n"), 0);
    HS_EQ_I64(cfg.log_type, HS_LOG_PIPE);
    HS_CHECK(cfg.log_file == NULL);
    hs_service_config_free(&cfg);

    /* The last statement wins, and the old path must not leak. */
    hs_service_config_init(&cfg);
    HS_EQ_I64(load(&cfg, &diags,
                   "[Service]\nReady=none\n"
                   "StandardOutput=file:/var/log/a.log\n"
                   "StandardOutput=console\n"),
              0);
    HS_EQ_I64(cfg.log_type, HS_LOG_CONSOLE);
    HS_CHECK(cfg.log_file == NULL);
    hs_service_config_free(&cfg);
}

static void test_exec_quoting(void)
{
    struct hs_service_config cfg;
    struct hs_diag_list diags;

    /* Quotes group, and the loader keeps the split so the child does not have
     * to re-derive it from a string. */
    hs_service_config_init(&cfg);
    HS_EQ_I64(load(&cfg, &diags,
                   "[Service]\nReady=spawn\n"
                   "Run=/bin/echo \"two words\" plain\n"),
              0);
    HS_EQ_U64(cfg.cmd.argc, 3);
    HS_EQ_STR(cfg.cmd.argv[1], "two words");
    HS_EQ_STR(cfg.cmd.argv[2], "plain");
    hs_service_config_free(&cfg);

    /* An unterminated quote is a typo with a visible symptom, not something to
     * guess at: say so at load time, not at the first start. */
    hs_service_config_init(&cfg);
    HS_EQ_I64(load(&cfg, &diags,
                   "[Service]\nReady=spawn\nRun=/bin/echo \"open\n"),
              -EINVAL);
    HS_CHECK(diags.errors >= 1);
    hs_service_config_free(&cfg);
}

/* RunStop= is the same command line as Run=, split the same way, with
 * the same refusal for a relative path. Two keys, one set of rules. */
static void test_exec_stop(void)
{
    struct hs_service_config cfg;
    struct hs_diag_list diags;

    hs_service_config_init(&cfg);
    HS_EQ_I64(load(&cfg, &diags,
                   "[Service]\nReady=spawn\nRun=/bin/sleep 30\n"
                   "RunStop=/bin/sh -c \"echo 'a b'\"\n"),
              0);
    HS_EQ_U64(cfg.cmd_stop.argc, 3);
    HS_EQ_STR(cfg.cmd_stop.argv[1], "-c");
    HS_EQ_STR(cfg.cmd_stop.argv[2], "echo 'a b'");
    hs_service_config_free(&cfg);

    /* No RunStop= at all: cmd_stop is empty, not half-built. */
    hs_service_config_init(&cfg);
    HS_EQ_I64(load(&cfg, &diags,
                   "[Service]\nReady=spawn\nRun=/bin/sleep 30\n"),
              0);
    HS_EQ_U64(cfg.cmd_stop.argc, 0);
    HS_EQ_PTR(cfg.cmd_stop.buf, NULL);
    hs_service_config_free(&cfg);

    hs_service_config_init(&cfg);
    HS_EQ_I64(load(&cfg, &diags,
                   "[Service]\nReady=spawn\nRun=/bin/sleep 30\n"
                   "RunStop=stop-now\n"),
              -EINVAL);
    HS_CHECK(diags.errors >= 1);
    hs_service_config_free(&cfg);

    /* An unterminated quote in RunStop is refused at load time, not at the
     * first stop -- which might be the only stop the machine ever does. */
    hs_service_config_init(&cfg);
    HS_EQ_I64(load(&cfg, &diags,
                   "[Service]\nReady=spawn\nRun=/bin/sleep 30\n"
                   "RunStop=/bin/echo \"open\n"),
              -EINVAL);
    hs_service_config_free(&cfg);

    /* internal has no process, so RunStop can never run: a warning, not a
     * refusal, and the unit still loads. */
    hs_service_config_init(&cfg);
    HS_EQ_I64(load(&cfg, &diags,
                   "[Service]\nReady=none\nRunStop=/bin/true\n"),
              0);
    HS_CHECK(diags.warnings >= 1);
    hs_service_config_free(&cfg);
}

static void test_hints_point_at_the_fix(void)
{
    struct hs_service_config cfg;
    struct hs_diag_list diags;
    size_t i;
    bool saw_section_hint = false;
    bool saw_choices_hint = false;

    /* A section with the wrong case silently drops its keys; the hint has to
     * name the section that was meant. */
    hs_service_config_init(&cfg);
    (void)load(&cfg, &diags, "[service]\nReady=none\n");
    for (i = 0; i < diags.count; i++) {
        if (strstr(diags.items[i].hint, "did you mean [Service]") != NULL)
            saw_section_hint = true;
    }
    HS_CHECK(saw_section_hint);
    hs_service_config_free(&cfg);

    /* An enum value that is not in the table gets the table. */
    hs_service_config_init(&cfg);
    (void)load(&cfg, &diags,
               "[Service]\nReady=bogus\nRun=/bin/true\n");
    for (i = 0; i < diags.count; i++) {
        if (strstr(diags.items[i].hint, "spawn, exec, notify, exit, pid, none") !=
            NULL)
            saw_choices_hint = true;
    }
    HS_CHECK(saw_choices_hint);
    hs_service_config_free(&cfg);
}

static void test_dependency_keys(void)
{
    struct hs_service_config cfg;
    struct hs_diag_list diags;

    /* One spelling only: the systemd keys. */
    hs_service_config_init(&cfg);
    HS_EQ_I64(load(&cfg, &diags,
                   "[Unit]\nGate=a\nAsk=b\nReach=c\n"
                   "Order=after d\nOrder=before e\n"
                   "[Service]\nReady=none\n"),
              0);
    HS_EQ_U64(cfg.requires.len, 1);
    HS_EQ_U64(cfg.wants.len, 1);
    HS_EQ_U64(cfg.depends_ms.len, 1);
    HS_EQ_U64(cfg.after.len, 1);
    HS_EQ_U64(cfg.before.len, 1);
    hs_service_config_free(&cfg);

    /* A second spelling is not accepted: one syntax, no synonyms. The error
     * names the key it thinks was meant. */
    hs_service_config_init(&cfg);
    HS_EQ_I64(load(&cfg, &diags,
                   "[Unit]\ndepends-on=a\n[Service]\nReady=none\n"),
              -EINVAL);
    HS_EQ_U64(cfg.requires.len, 0);
    HS_CHECK(diags.errors > 0);
    hs_service_config_free(&cfg);
}

static void test_dependency_names_are_checked(void)
{
    struct hs_service_config cfg;
    struct hs_diag_list diags;

    hs_service_config_init(&cfg);
    HS_EQ_I64(load(&cfg, &diags,
                   "[Unit]\nGate=/usr/bin/foo\n[Service]\nReady=none\n"),
              -EINVAL);
    HS_CHECK(diags.errors > 0);
    hs_service_config_free(&cfg);

    hs_service_config_init(&cfg);
    HS_EQ_I64(load(&cfg, &diags,
                   "[Unit]\nAsk=.hidden\n[Service]\nReady=none\n"),
              -EINVAL);
    hs_service_config_free(&cfg);

    hs_service_config_init(&cfg);
    HS_EQ_I64(load(&cfg, &diags,
                   "[Unit]\nGate=@flag\n[Service]\nReady=none\n"),
              -EINVAL);
    hs_service_config_free(&cfg);
}

static void test_syntax_error_reports_line(void)
{
    struct hs_service_config cfg;
    struct hs_diag_list diags;

    hs_service_config_init(&cfg);
    HS_EQ_I64(load(&cfg, &diags, "[Service]\nReady=none\ngarbage\n"),
              -EINVAL);
    HS_EQ_U64(diags.items[0].lineno, 3);
    HS_CHECK(strstr(diags.items[0].message, "syntax error") != NULL);
    hs_service_config_free(&cfg);
}

/*
 * The diagnostic cap bounds memory and must not bound the verdict: 40 bad keys
 * followed by a relative Run is still a rejected unit, and the loader
 * must not hand back a config it already complained about.
 */
static void test_diag_cap_does_not_change_verdict(void)
{
    char text[4096];
    struct hs_service_config cfg;
    struct hs_diag_list diags;
    size_t off = 0;
    int i;

    off += (size_t)snprintf(text + off, sizeof(text) - off, "[Service]\n");
    for (i = 0; i < 40; i++)
        off += (size_t)snprintf(text + off, sizeof(text) - off,
                                "NoSuchKey%d=x\n", i);
    (void)snprintf(text + off, sizeof(text) - off, "Run=uptime\n");

    hs_service_config_init(&cfg);
    HS_EQ_I64(load(&cfg, &diags, text), -EINVAL);
    HS_EQ_U64(diags.count, HS_DIAG_MAX);
    HS_CHECK_MSG(diags.errors > HS_DIAG_MAX, "errors=%zu", diags.errors);
    hs_service_config_free(&cfg);
}

int main(int argc, char **argv)
{
    static const struct hs_test_case cases[] = {
        { "defaults", test_defaults },
        { "exec type", test_exec_type },
        { "internal", test_internal_unit },
        { "full-service", test_full_service },
        { "durations", test_durations },
        { "bad-values", test_bad_values },
        { "unknown-key-suggests", test_unknown_key_suggests },
        { "duplicate-scalar", test_duplicate_scalar_warns_last_wins },
        { "required-exec", test_required_exec },
        { "exec-start-pre", test_exec_start_pre_accumulates },
        { "exec-start-pre-never-runs", test_exec_start_pre_never_runs },
        { "exec-start-post-never-runs", test_exec_start_post_never_runs },
        { "environment", test_environment_needs_equals },
        { "environment-names", test_environment_names_are_checked },
        { "empty-value", test_empty_value_resets },
        { "stdout-values", test_stdout_values },
        { "syntax-error-line", test_syntax_error_reports_line },
        { "diag-cap", test_diag_cap_does_not_change_verdict },
        { "exec-quoting", test_exec_quoting },
        { "exec-stop", test_exec_stop },
        { "hints", test_hints_point_at_the_fix },
        { "dependency-keys", test_dependency_keys },
        { "dependency-names", test_dependency_names_are_checked },
    };

    return hs_test_run(cases, HS_ARRAY_LEN(cases), argc, argv);
}
