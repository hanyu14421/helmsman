/*
 * Spawning, and the ways it reports a failure it can actually prove.
 *
 * The point of the error pipe is these cases: a fork that succeeded but an exec
 * that failed must come back as a negative errno, with the child reaped -- not
 * as a pid that is already dead. Every case here checks the return value and
 * then that nothing was left behind.
 */
#include "helmsman/compat.h"
#include "helmsman/proc.h"
#include "helmsman/str.h"
#include "helmsman/unit.h"

#include "framework/hs_test.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include <sys/wait.h>

/* Nothing may be left for us to reap: a leftover is a pid in the table that we
 * would later match to the wrong service. */
static bool no_zombies(void)
{
    return waitpid(-1, NULL, WNOHANG) <= 0;
}

static int spawn(struct hs_service_config *cfg, pid_t *pid)
{
    return hs_proc_spawn(cfg, "test", NULL, pid);
}

static void test_spawn_ok(void)
{
    struct hs_service_config cfg;
    pid_t pid = -1;
    int status = -1;

    hs_service_config_init(&cfg);
    cfg.exec_start = hs_strdup("/bin/true");
    HS_REQUIRE(cfg.exec_start != NULL);
    /* No loader ran, so cfg->cmd is empty: the parent splits it here rather
     * than exec with an empty argv. */
    HS_EQ_PTR(cfg.cmd.buf, NULL);
    HS_EQ_I64(spawn(&cfg, &pid), 0);
    HS_CHECK(pid > 0);
    HS_EQ_I64(waitpid(pid, &status, 0), (long)pid);
    HS_CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    hs_service_config_free(&cfg);
}

static void test_exec_failure(void)
{
    struct hs_service_config cfg;
    pid_t pid = -1;

    hs_service_config_init(&cfg);
    cfg.exec_start = hs_strdup("/nonexistent/program");
    HS_REQUIRE(cfg.exec_start != NULL);
    HS_EQ_I64(spawn(&cfg, &pid), -ENOENT);
    HS_EQ_I64(pid, -1); /* untouched: there is no child to report */
    HS_CHECK(no_zombies());
    hs_service_config_free(&cfg);
}

static void test_bad_working_directory(void)
{
    struct hs_service_config cfg;
    pid_t pid = -1;

    hs_service_config_init(&cfg);
    cfg.exec_start = hs_strdup("/bin/true");
    cfg.working_directory = hs_strdup("/nonexistent/dir");
    HS_REQUIRE(cfg.exec_start != NULL && cfg.working_directory != NULL);
    HS_EQ_I64(spawn(&cfg, &pid), -ENOENT);
    HS_CHECK(no_zombies());
    hs_service_config_free(&cfg);
}

/* A log path that cannot be opened must not turn into a failed start: the
 * program runs, its output goes wherever the inherited descriptors point. */
static void test_unwritable_log_path(void)
{
    struct hs_service_config cfg;
    pid_t pid = -1;
    int status = -1;

    hs_service_config_init(&cfg);
    cfg.exec_start = hs_strdup("/bin/true");
    cfg.log_type = HS_LOG_FILE;
    cfg.log_file = hs_strdup("/nonexistent/dir/log");
    HS_REQUIRE(cfg.exec_start != NULL && cfg.log_file != NULL);
    HS_EQ_I64(spawn(&cfg, &pid), 0);
    HS_EQ_I64(waitpid(pid, &status, 0), (long)pid);
    hs_service_config_free(&cfg);
}

static void test_arguments(void)
{
    struct hs_service_config cfg;
    pid_t pid = -1;

    hs_service_config_init(&cfg);
    HS_EQ_I64(hs_proc_spawn(NULL, "x", NULL, &pid), -EINVAL);
    HS_EQ_I64(hs_proc_spawn(&cfg, "x", NULL, NULL), -EINVAL);

    /* An empty command line is refused by the splitter, not handed to execv. */
    cfg.exec_start = hs_strdup("");
    HS_REQUIRE(cfg.exec_start != NULL);
    HS_EQ_I64(spawn(&cfg, &pid), -EINVAL);
    hs_service_config_free(&cfg);
}

static void test_stop_command(void)
{
    struct hs_service_config cfg;
    pid_t pid = -1;
    int status = -1;

    hs_service_config_init(&cfg);
    cfg.exec_start = hs_strdup("/bin/sleep 30");
    HS_REQUIRE(cfg.exec_start != NULL);
    /* No ExecStop=: the caller gets an errno, not a spawn of the wrong line. */
    HS_EQ_I64(hs_proc_spawn_stop(&cfg, "test", NULL, &pid), -EINVAL);

    cfg.exec_stop = hs_strdup("/bin/true");
    HS_REQUIRE(cfg.exec_stop != NULL);
    HS_EQ_I64(hs_proc_spawn_stop(&cfg, "test", NULL, &pid), 0);
    HS_EQ_I64(waitpid(pid, &status, 0), (long)pid);
    HS_CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    hs_service_config_free(&cfg);
}

int main(int argc, char **argv)
{
    static const struct hs_test_case cases[] = {
        { "spawn-ok", test_spawn_ok },
        { "exec-failure", test_exec_failure },
        { "bad-working-dir", test_bad_working_directory },
        { "unwritable-log", test_unwritable_log_path },
        { "arguments", test_arguments },
        { "stop-command", test_stop_command },
    };

    return hs_test_run(cases, HS_ARRAY_LEN(cases), argc, argv);
}
