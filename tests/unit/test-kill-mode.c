/*
 * KillMode=: the choice of target, exercised against real children.
 *
 * A forked child that pauses is a process with an identity, a process group
 * and a signal state of its own -- the three things the choice is about. The
 * shell cannot fake any of them, and the integration test covers the part
 * only the manager can do (spawning through the unit file).
 */
#include "helmsman/kill-mode.h"
#include "helmsman/supervise.h"
#include "helmsman/unit.h"

#include "framework/hs_test.h"

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

/* A child waiting for a signal that would end it unless the mode says
 * otherwise. With own_group it leads a group of its own, the way a service
 * with a group-reaching KillMode does; without, it stays in the test runner's
 * group, which is the shape a failed setpgid() leaves behind. */
static pid_t spawn_child(bool own_group, bool ignore_term)
{
    int sync[2];
    pid_t pid;
    char byte = 0;

    if (pipe(sync) != 0)
        return -1;
    pid = fork();
    if (pid == 0) {
        (void)close(sync[0]);
        if (own_group)
            (void)setpgid(0, 0);
        if (ignore_term)
            (void)signal(SIGTERM, SIG_IGN);
        /* Say "ready" only once the disposition is in place: a test that
         * signals before this line would prove nothing about the handler. */
        /* glibc marks write() warn_unused_result (Ubuntu's -Werror sees it),
         * so the byte is checked rather than discarded. */
        if (write(sync[1], &byte, 1) != 1)
            _exit(1);
        (void)close(sync[1]);
        for (;;)
            (void)pause();
    }
    (void)close(sync[1]);
    if (pid > 0) {
        if (own_group)
            (void)setpgid(pid, pid);
        /* Same rule as the write above: the parent must not proceed before
         * the child's signal disposition is in place. */
        if (read(sync[0], &byte, 1) != 1) {
            (void)close(sync[0]);
            (void)kill(pid, SIGKILL);
            (void)waitpid(pid, NULL, 0);
            return -1;
        }
    }
    (void)close(sync[0]);
    return pid;
}

/* Wait up to a second for the child to be gone; returns true if it is. */
static bool gone(pid_t pid, int *status_out)
{
    int i;

    for (i = 0; i < 50; i++) {
        int status = 0;
        pid_t got = waitpid(pid, &status, WNOHANG);

        if (got == pid) {
            if (status_out)
                *status_out = status;
            return true;
        }
        {
            struct timespec nap = { 0, 20000000 };

            (void)nanosleep(&nap, NULL);
        }
    }
    return false;
}

static bool still_there(pid_t pid)
{
    return kill(pid, 0) == 0;
}

static struct hs_service service_with(enum hs_kill_mode mode, pid_t pid)
{
    struct hs_service svc;

    (void)memset(&svc, 0, sizeof(svc));
    svc.cfg.kill_mode = mode;
    svc.pid = pid;
    return svc;
}

static void defaults_to_process(void)
{
    struct hs_service_config cfg;

    hs_service_config_init(&cfg);
    HS_EQ_I64(cfg.kill_mode, HS_KILL_PROCESS);
    hs_service_config_free(&cfg);
}

static void parses_every_mode(void)
{
    static const struct {
        const char *text;
        enum hs_kill_mode want;
    } cases[] = {
        { "process", HS_KILL_PROCESS },
        { "control-group", HS_KILL_CONTROL_GROUP },
        { "mixed", HS_KILL_MIXED },
        { "none", HS_KILL_NONE },
    };
    size_t i;

    for (i = 0; i < HS_ARRAY_LEN(cases); i++) {
        char text[128];
        struct hs_service_config cfg;
        struct hs_diag_list diags;

        (void)snprintf(text, sizeof(text),
                       "[Service]\nType=internal\nKillMode=%s\n", cases[i].text);
        hs_service_config_init(&cfg);
        HS_EQ_I64(hs_unit_load(text, strlen(text), &cfg, &diags), 0);
        HS_EQ_I64(cfg.kill_mode, cases[i].want);
        hs_service_config_free(&cfg);
    }
}

static void rejects_an_unknown_mode(void)
{
    const char *text = "[Service]\nType=internal\nKillMode=cgroup\n";
    struct hs_service_config cfg;
    struct hs_diag_list diags;

    hs_service_config_init(&cfg);
    HS_EQ_I64(hs_unit_load(text, strlen(text), &cfg, &diags), -EINVAL);
    HS_CHECK(diags.errors >= 1);
    hs_service_config_free(&cfg);
}

static void process_reaches_one(void)
{
    struct hs_service svc;
    pid_t pid = spawn_child(true, false);

    HS_REQUIRE(pid > 0);
    svc = service_with(HS_KILL_PROCESS, pid);
    HS_EQ_I64(hs_service_send_stop_signal(&svc, SIGTERM, false), 0);
    HS_CHECK(gone(pid, NULL));
}

static void group_mode_reaches_the_group(void)
{
    struct hs_service svc;
    pid_t pid = spawn_child(true, false);

    HS_REQUIRE(pid > 0);
    svc = service_with(HS_KILL_CONTROL_GROUP, pid);
    HS_EQ_I64(hs_service_send_stop_signal(&svc, SIGTERM, false), 0);
    HS_CHECK(gone(pid, NULL));
}

/* The first step of mixed is still "one process": a group signal here would
 * mean mixed and control-group differ only on paper. The child ignores TERM
 * so surviving it is the observable. */
static void mixed_is_gentle_first(void)
{
    struct hs_service svc;
    pid_t pid = spawn_child(true, true);
    int status = 0;

    HS_REQUIRE(pid > 0);
    svc = service_with(HS_KILL_MIXED, pid);
    HS_EQ_I64(hs_service_send_stop_signal(&svc, SIGTERM, false), 0);
    HS_CHECK(!gone(pid, &status));
    HS_EQ_I64(hs_service_send_stop_signal(&svc, SIGKILL, true), 0);
    HS_CHECK(gone(pid, &status));
    HS_CHECK(WIFSIGNALED(status));
    HS_EQ_I64(WTERMSIG(status), SIGKILL);
}

/* none sends nothing at the first step and the group at the deadline. pausing
 * through both is what proves the first half. */
static void none_waits_for_the_deadline(void)
{
    struct hs_service svc;
    pid_t pid = spawn_child(true, true);
    int status = 0;

    HS_REQUIRE(pid > 0);
    svc = service_with(HS_KILL_NONE, pid);
    HS_EQ_I64(hs_service_send_stop_signal(&svc, SIGTERM, false), 0);
    HS_CHECK(still_there(pid));
    HS_EQ_I64(hs_service_send_stop_signal(&svc, SIGKILL, true), 0);
    HS_CHECK(gone(pid, &status));
}

/* The honest warning: none without a shutdown command is a stop that always
 * spends the whole budget. */
static void none_without_exec_stop_warns(void)
{
    const char *text = "[Service]\nType=internal\nKillMode=none\n";
    struct hs_service_config cfg;
    struct hs_diag_list diags;

    hs_service_config_init(&cfg);
    HS_EQ_I64(hs_unit_load_kind(text, strlen(text), &cfg, HS_UNIT_SERVICE,
                                &diags),
              0);
    HS_CHECK(diags.warnings >= 1);
    hs_service_config_free(&cfg);
}

/* A service whose setpgid() failed is still in the manager's group, so there is
 * no group -pid to signal and the fallback is the only thing between "stop"
 * and a process nobody can reach. Taking the branch through one() would report
 * success and leave the child alive. */
static void group_mode_falls_back_to_the_process(void)
{
    struct hs_service svc;
    pid_t pid = spawn_child(false, false);

    HS_REQUIRE(pid > 0);
    svc = service_with(HS_KILL_CONTROL_GROUP, pid);
    HS_EQ_I64(hs_service_send_stop_signal(&svc, SIGTERM, false), 0);
    HS_CHECK(gone(pid, NULL));
}

static void nothing_to_signal(void)
{
    struct hs_service svc = service_with(HS_KILL_CONTROL_GROUP, -1);

    HS_EQ_I64(hs_service_send_stop_signal(&svc, SIGTERM, false), 0);
    svc.pid = 0;
    HS_EQ_I64(hs_service_send_stop_signal(&svc, SIGTERM, false), 0);
}

int main(int argc, char **argv)
{
    const struct hs_test_case cases[] = {
        { "defaults-to-process", defaults_to_process },
        { "parses-every-mode", parses_every_mode },
        { "rejects-an-unknown-mode", rejects_an_unknown_mode },
        { "process-reaches-one", process_reaches_one },
        { "group-mode-reaches-the-group", group_mode_reaches_the_group },
        { "mixed-is-gentle-first", mixed_is_gentle_first },
        { "none-waits-for-the-deadline", none_waits_for_the_deadline },
        { "none-without-exec-stop-warns", none_without_exec_stop_warns },
        { "group-mode-falls-back", group_mode_falls_back_to_the_process },
        { "nothing-to-signal", nothing_to_signal },
    };

    return hs_test_run(cases, HS_ARRAY_LEN(cases), argc, argv);
}
