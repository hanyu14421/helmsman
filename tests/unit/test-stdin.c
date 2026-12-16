/*
 * StandardInput=: the three spellings, and what the child really reads.
 *
 * The parse is a table question; the behavior is not. Each case here spawns a
 * real `/bin/sh -c 'read line'` and asks the exit status, because read's
 * answer is the only proof that fd 0 is the descriptor the key promised:
 * silence on EOF, success on a line. A test that only checked the enum would
 * have passed while every service still inherited the manager's descriptor.
 */
#include "helmsman/compat.h"
#include "helmsman/proc.h"
#include "helmsman/str.h"
#include "helmsman/unit.h"

#include "framework/hs_test.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <sys/wait.h>

/* `read line` exits 1 at EOF and 0 when it got a line. */
#define READS_ONE_LINE "/bin/sh -c 'read line'"

static void parse_values(void)
{
    struct hs_service_config cfg;
    struct hs_diag_list diags;
    const char *text = "[Service]\nType=internal\n";

    /* Not named: null. The manager's descriptor is never inherited by
     * accident, because the accidentally-inheriting default is the bug this
     * key was added for. */
    hs_service_config_init(&cfg);
    HS_EQ_I64(hs_unit_load(text, strlen(text), &cfg, &diags), 0);
    HS_EQ_I64(cfg.stdin_type, HS_STDIN_NULL);
    HS_CHECK(cfg.stdin_file == NULL);

    /* A file: the path lands beside the enum. */
    HS_EQ_I64(hs_unit_load("[Service]\nType=internal\n"
                           "StandardInput=file:/etc/answers\n",
                           strlen("[Service]\nType=internal\n"
                                  "StandardInput=file:/etc/answers\n"),
                           &cfg, &diags),
              0);
    HS_EQ_I64(cfg.stdin_type, HS_STDIN_FILE);
    HS_EQ_STR(cfg.stdin_file, "/etc/answers");

    /* The last statement wins and the old path does not leak: null after a
     * file must clear the path, not keep it for a later clone to copy. */
    HS_EQ_I64(hs_unit_load("[Service]\nType=internal\n"
                           "StandardInput=file:/etc/answers\n"
                           "StandardInput=null\n",
                           strlen("[Service]\nType=internal\n"
                                  "StandardInput=file:/etc/answers\n"
                                  "StandardInput=null\n"),
                           &cfg, &diags),
              0);
    HS_EQ_I64(cfg.stdin_type, HS_STDIN_NULL);
    HS_CHECK(cfg.stdin_file == NULL);
    hs_service_config_free(&cfg);

    hs_service_config_init(&cfg);
    HS_EQ_I64(hs_unit_load("[Service]\nType=internal\n"
                           "StandardInput=inherit\n",
                           strlen("[Service]\nType=internal\n"
                                  "StandardInput=inherit\n"),
                           &cfg, &diags),
              0);
    HS_EQ_I64(cfg.stdin_type, HS_STDIN_INHERIT);
    HS_CHECK(cfg.stdin_file == NULL);
    hs_service_config_free(&cfg);
}

static void parse_rejects(void)
{
    struct hs_service_config cfg;
    struct hs_diag_list diags;

    /* A relative path is refused for the same reason StandardOutput= refuses
     * one: the child's cwd is not ours to guess. */
    hs_service_config_init(&cfg);
    HS_EQ_I64(hs_unit_load("[Service]\nType=internal\n"
                           "StandardInput=file:rel\n",
                           strlen("[Service]\nType=internal\n"
                                  "StandardInput=file:rel\n"),
                           &cfg, &diags),
              -EINVAL);
    HS_CHECK(diags.errors > 0);
    hs_service_config_free(&cfg);

    /* tty is RunAsConsole='s job, and the hint says so instead of leaving the
     * reader to wonder whether the key is spelled wrong. */
    hs_service_config_init(&cfg);
    HS_EQ_I64(hs_unit_load("[Service]\nType=internal\nStandardInput=tty\n",
                           strlen("[Service]\nType=internal\n"
                                  "StandardInput=tty\n"),
                           &cfg, &diags),
              -EINVAL);
    HS_EQ_STR(diags.items[0].hint, "expected one of: null, inherit, file:PATH");
    hs_service_config_free(&cfg);
}

/* Run one child with the given input configuration and return its exit
 * status, or a negative errno from the spawn itself. */
static long run(const struct hs_service_config *cfg)
{
    pid_t pid = -1;
    int status = -1;
    int rc = hs_proc_spawn(cfg, "stdin-test", NULL, &pid);

    if (rc != 0)
        return rc;
    if (waitpid(pid, &status, 0) != pid)
        return -1;
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

/* A service with no StandardInput= reads EOF: read() fails, so `read` exits
 * 1. If the descriptor were the manager's, this would block and the test
 * would time out -- which is the failure mode, and a loud one. */
static void default_is_null(void)
{
    struct hs_service_config cfg;

    hs_service_config_init(&cfg);
    cfg.exec_start = hs_strdup(READS_ONE_LINE);
    HS_REQUIRE(cfg.exec_start != NULL);
    HS_EQ_I64(run(&cfg), 1);
    hs_service_config_free(&cfg);
}

/* file: hands over a line, and read succeeds. */
static void file_is_the_input(void)
{
    char tmpl[] = "/tmp/hs-stdin-XXXXXX";
    char path[520];
    struct hs_service_config cfg;
    int fd;
    ssize_t n;

    HS_REQUIRE(mkstemp(tmpl) >= 0);
    fd = open(tmpl, O_WRONLY | O_TRUNC);
    HS_REQUIRE(fd >= 0);
    n = write(fd, "hello\n", 6);
    HS_CHECK(n == 6);
    (void)close(fd);
    (void)snprintf(path, sizeof(path), "%s", tmpl);

    hs_service_config_init(&cfg);
    cfg.exec_start = hs_strdup(READS_ONE_LINE);
    cfg.stdin_type = HS_STDIN_FILE;
    cfg.stdin_file = hs_strdup(path);
    HS_REQUIRE(cfg.exec_start != NULL && cfg.stdin_file != NULL);
    HS_EQ_I64(run(&cfg), 0);
    hs_service_config_free(&cfg);

    (void)unlink(path);
}

/* A file that cannot be opened fails the start. This is the one place the
 * input rule differs from the output rule: output falling back to the
 * inherited descriptor still has somewhere to go, input falling back to it
 * reads the manager's own stdin -- the thing the key exists to prevent. */
static void missing_file_fails_the_start(void)
{
    struct hs_service_config cfg;

    hs_service_config_init(&cfg);
    cfg.exec_start = hs_strdup(READS_ONE_LINE);
    cfg.stdin_type = HS_STDIN_FILE;
    cfg.stdin_file = hs_strdup("/nonexistent/dir/input");
    HS_REQUIRE(cfg.exec_start != NULL && cfg.stdin_file != NULL);
    HS_EQ_I64(run(&cfg), -ENOENT);
    hs_service_config_free(&cfg);
}

/* inherit: the descriptor the manager had. Proven by putting a pipe with one
 * line on fd 0 for the duration of the spawn, and putting the manager's own
 * descriptor back afterwards whatever happened. */
static void inherit_passes_the_descriptor(void)
{
    struct hs_service_config cfg;
    int saved = dup(STDIN_FILENO);
    int pipefd[2];
    ssize_t n;

    HS_REQUIRE(saved >= 0);
    HS_REQUIRE(pipe(pipefd) == 0);
    n = write(pipefd[1], "line\n", 5);
    HS_CHECK(n == 5);
    (void)close(pipefd[1]);
    HS_REQUIRE(dup2(pipefd[0], STDIN_FILENO) == STDIN_FILENO);
    (void)close(pipefd[0]);

    hs_service_config_init(&cfg);
    cfg.exec_start = hs_strdup(READS_ONE_LINE);
    cfg.stdin_type = HS_STDIN_INHERIT;
    HS_REQUIRE(cfg.exec_start != NULL);
    HS_EQ_I64(run(&cfg), 0);
    /* null would have seen EOF here: the same script, the same line, only
     * the key different. */
    cfg.stdin_type = HS_STDIN_NULL;
    HS_EQ_I64(run(&cfg), 1);
    hs_service_config_free(&cfg);

    HS_REQUIRE(dup2(saved, STDIN_FILENO) == STDIN_FILENO);
    (void)close(saved);
}

int main(int argc, char **argv)
{
    static const struct hs_test_case cases[] = {
        { "parse-values", parse_values },
        { "parse-rejects", parse_rejects },
        { "default-is-null", default_is_null },
        { "file-is-the-input", file_is_the_input },
        { "missing-file-fails-the-start", missing_file_fails_the_start },
        { "inherit-passes-the-descriptor", inherit_passes_the_descriptor },
    };

    return hs_test_run(cases, sizeof(cases) / sizeof(cases[0]), argc, argv);
}
