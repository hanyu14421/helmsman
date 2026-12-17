/*
 * SuccessExitStatus= and RestartPreventExitStatus=: the parse, the two
 * questions asked of the sets, and the one place the answer reaches the
 * restart decision.
 */
#include "helmsman/service.h"
#include "helmsman/status-set.h"
#include "helmsman/unit.h"

#include "framework/hs_test.h"

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>

/* The wait status the kernel would report: the encoding is POSIX-defined for
 * these two macros, and every libc we build against agrees with it. */
static int exited(int code)
{
    return (code & 0xff) << 8;
}

static int signalled(int sig)
{
    return sig & 0x7f;
}

static void parse_sets(void)
{
    struct hs_status_set set;
    char err[96];

    memset(&set, 0, sizeof(set));
    err[0] = '\0';
    HS_EQ_I64(hs_status_set_parse(&set, "3 SIGSEGV TERM RTMIN+3", err,
                                  sizeof(err)),
              0);
    HS_CHECK(hs_status_set_has_code(&set, 3));
    HS_CHECK(!hs_status_set_has_code(&set, 4));
    HS_CHECK(hs_status_set_has_code(&set, 0) == false);
    HS_CHECK(hs_status_set_has_signal(&set, SIGSEGV));
    HS_CHECK(hs_status_set_has_signal(&set, SIGTERM));
    HS_CHECK(hs_status_set_has_signal(&set, SIGRTMIN + 3));
    HS_CHECK(!hs_status_set_has_signal(&set, SIGINT));

    /* Hex, because a status written that way in a file is still a status. */
    HS_EQ_I64(hs_status_set_parse(&set, "0x10", err, sizeof(err)), 0);
    HS_CHECK(hs_status_set_has_code(&set, 16));
    HS_CHECK(!hs_status_set_has_code(&set, 3));

    /* Leading zeroes are decimal, not octal: `010` is ten and `08` is eight.
     * Reading them as octal made `08` a parse error and `010` a different
     * status than the log line it was compared against. */
    HS_EQ_I64(hs_status_set_parse(&set, "010 08", err, sizeof(err)), 0);
    HS_CHECK(hs_status_set_has_code(&set, 10));
    HS_CHECK(hs_status_set_has_code(&set, 8));
    HS_CHECK(!hs_status_set_has_code(&set, 1));

    /* An empty value is an empty set, not a parse error. */
    HS_EQ_I64(hs_status_set_parse(&set, " ", err, sizeof(err)), 0);
    HS_CHECK(!hs_status_set_has_code(&set, 16));
    HS_CHECK(!hs_status_set_has_signal(&set, SIGTERM));
}

static void parse_rejects(void)
{
    struct hs_status_set set;
    char err[96];

    memset(&set, 0, sizeof(set));

    err[0] = '\0';
    HS_EQ_I64(hs_status_set_parse(&set, "SIGFOO", err, sizeof(err)), -EINVAL);
    HS_CHECK(err[0] != '\0');

    err[0] = '\0';
    HS_EQ_I64(hs_status_set_parse(&set, "256", err, sizeof(err)), -EINVAL);

    err[0] = '\0';
    HS_EQ_I64(hs_status_set_parse(&set, "RTMIN+99", err, sizeof(err)),
              -EINVAL);

    /* A caller that only wants the verdict may pass no buffer. */
    HS_EQ_I64(hs_status_set_parse(&set, "nope", NULL, 0), -EINVAL);

    /* A rejected value leaves the set as it was: half a list is worse than
     * the old one. */
    err[0] = '\0';
    HS_EQ_I64(hs_status_set_parse(&set, "7", err, sizeof(err)), 0);
    HS_EQ_I64(hs_status_set_parse(&set, "7 nope", err, sizeof(err)), -EINVAL);
    HS_CHECK(hs_status_set_has_code(&set, 7));
}

static void clean_and_declared(void)
{
    struct hs_service_config cfg;
    char err[96];

    hs_service_config_init(&cfg);
    HS_CHECK(hs_unit_status_is_clean(&cfg, exited(0)));
    HS_CHECK(!hs_unit_status_is_clean(&cfg, exited(3)));
    HS_CHECK(hs_unit_status_is_clean(&cfg, signalled(SIGTERM)));
    HS_CHECK(!hs_unit_status_is_clean(&cfg, signalled(SIGSEGV)));
    /* The default is clean without being declared: only a named status may be
     * rewritten, because SIGTERM already means something else to the state
     * machine. */
    HS_CHECK(!hs_unit_status_is_declared_clean(&cfg, exited(0)));
    HS_CHECK(!hs_unit_status_is_declared_clean(&cfg, signalled(SIGTERM)));

    err[0] = '\0';
    HS_EQ_I64(hs_status_set_parse(&cfg.success_status, "3 SIGSEGV", err,
                                  sizeof(err)),
              0);
    HS_CHECK(hs_unit_status_is_clean(&cfg, exited(3)));
    HS_CHECK(hs_unit_status_is_declared_clean(&cfg, exited(3)));
    HS_CHECK(hs_unit_status_is_clean(&cfg, signalled(SIGSEGV)));
    HS_CHECK(hs_unit_status_is_declared_clean(&cfg, signalled(SIGSEGV)));
    HS_CHECK(!hs_unit_status_is_clean(&cfg, exited(5)));
    HS_CHECK(!hs_unit_status_is_clean(&cfg, signalled(SIGKILL)));
}

static void prevents_restart(void)
{
    struct hs_service_config cfg;
    char err[96];

    hs_service_config_init(&cfg);
    HS_CHECK(!hs_unit_status_prevents_restart(&cfg, exited(0)));
    err[0] = '\0';
    HS_EQ_I64(hs_status_set_parse(&cfg.restart_prevent_status, "3 SIGHUP", err,
                                  sizeof(err)),
              0);
    HS_CHECK(hs_unit_status_prevents_restart(&cfg, exited(3)));
    HS_CHECK(!hs_unit_status_prevents_restart(&cfg, exited(4)));
    HS_CHECK(hs_unit_status_prevents_restart(&cfg, signalled(SIGHUP)));
    HS_CHECK(!hs_unit_status_prevents_restart(&cfg, signalled(SIGTERM)));
}

/* RestartForceExitStatus=: the same parser, the opposite instruction. It is
 * asked of the raw status, so a status the unit also calls clean still reads
 * as one to come back from. */
static void forces_restart(void)
{
    struct hs_service_config cfg;
    char err[96];

    hs_service_config_init(&cfg);
    HS_CHECK(!hs_unit_status_forces_restart(&cfg, exited(0)));
    err[0] = '\0';
    HS_EQ_I64(hs_status_set_parse(&cfg.restart_force_status, "0 SIGUSR1", err,
                                  sizeof(err)),
              0);
    /* Zero is the case the key exists for: a service that says "trouble"
     * with the only status that normally means "done". */
    HS_CHECK(hs_unit_status_forces_restart(&cfg, exited(0)));
    HS_CHECK(hs_unit_status_forces_restart(&cfg, signalled(SIGUSR1)));
    HS_CHECK(!hs_unit_status_forces_restart(&cfg, exited(1)));
    HS_CHECK(!hs_unit_status_forces_restart(&cfg, signalled(SIGUSR2)));
    hs_service_config_free(&cfg);
}

/* The loader reaches the same two sets through the field table: a value lands
 * in the config, and a bad member rejects the whole key with a diagnostic. */
static void loads_from_a_file(void)
{
    const char *text = "[Service]\nReady=none\n"
                       "SuccessExitStatus=3 SIGSEGV\n"
                       "RestartPreventExitStatus=42\n"
                       "RestartForceExitStatus=7 SIGUSR1\n";
    const char *bad = "[Service]\nReady=none\n"
                      "SuccessExitStatus=3 SIGBOGUS\n";
    struct hs_service_config cfg;
    struct hs_diag_list diags;

    hs_service_config_init(&cfg);
    HS_EQ_I64(hs_unit_load(text, strlen(text), &cfg, &diags), 0);
    HS_CHECK(hs_status_set_has_code(&cfg.success_status, 3));
    HS_CHECK(hs_status_set_has_signal(&cfg.success_status, SIGSEGV));
    HS_CHECK(hs_status_set_has_code(&cfg.restart_prevent_status, 42));
    HS_CHECK(hs_status_set_has_code(&cfg.restart_force_status, 7));
    HS_CHECK(hs_status_set_has_signal(&cfg.restart_force_status, SIGUSR1));
    hs_service_config_free(&cfg);

    hs_service_config_init(&cfg);
    HS_EQ_I64(hs_unit_load(bad, strlen(bad), &cfg, &diags), -EINVAL);
    HS_CHECK(diags.errors >= 1);
    hs_service_config_free(&cfg);
}

/* KillSignal=: the same signal-name parser, one signal, and a default that
 * keeps every unit file written before the key behaving as it did. */
static void kill_signal(void)
{
    struct hs_service_config cfg;
    struct hs_diag_list diags;
    const char *text = "[Service]\nReady=none\nKillSignal=SIGQUIT\n";

    hs_service_config_init(&cfg);
    HS_EQ_I64(cfg.kill_signal, SIGTERM);

    HS_EQ_I64(hs_unit_load(text, strlen(text), &cfg, &diags), 0);
    HS_EQ_I64(cfg.kill_signal, SIGQUIT);
    hs_service_config_free(&cfg);

    /* The bare name and the number are the same signal. */
    {
        const char *bare = "[Service]\nReady=none\nKillSignal=QUIT\n";

        hs_service_config_init(&cfg);
        HS_EQ_I64(hs_unit_load(bare, strlen(bare), &cfg, &diags), 0);
        HS_EQ_I64(cfg.kill_signal, SIGQUIT);
        hs_service_config_free(&cfg);
    }

    /* A name that is not a signal is an error, not silence: a stop that
     * signals nothing is a stop that waits for the timeout. */
    {
        const char *bad = "[Service]\nReady=none\nKillSignal=SIGBOGUS\n";

        hs_service_config_init(&cfg);
        HS_EQ_I64(hs_unit_load(bad, strlen(bad), &cfg, &diags), -EINVAL);
        HS_CHECK(diags.errors >= 1);
        hs_service_config_free(&cfg);
    }

    /* Legal, and warned about: a signal the process cannot answer. */
    {
        const char *hard = "[Service]\nReady=none\nKillSignal=SIGKILL\n";

        hs_service_config_init(&cfg);
        /* load_kind, because the warning belongs to the kind rules. */
        HS_EQ_I64(hs_unit_load_kind(hard, strlen(hard), &cfg,
                                    HS_UNIT_SERVICE, &diags),
                  0);
        HS_EQ_I64(cfg.kill_signal, SIGKILL);
        HS_CHECK(diags.warnings >= 1);
        hs_service_config_free(&cfg);
    }

    /* Names for the log. */
    HS_EQ_STR(hs_signal_name(SIGTERM), "SIGTERM");
    HS_EQ_STR(hs_signal_name(SIGKILL), "SIGKILL");
    HS_CHECK(strstr(hs_signal_name(SIGRTMIN + 3), "signal") != NULL ||
             strstr(hs_signal_name(SIGRTMIN + 3), "RT") != NULL);
}

/* The flag the supervisor sets is what the policy reads: Restart=always must
 * still stop at an end the unit named as final, and the flag must not survive
 * the next start. */
static void restart_policy_honours_the_set(void)
{
    struct hs_service_config cfg;
    struct hs_svc_runtime rt;

    hs_service_config_init(&cfg);
    cfg.restart = HS_RESTART_ALWAYS;
    hs_svc_runtime_init(&rt);

    rt.state = HS_SVC_STOPPED;
    rt.reason = HS_STOP_SIGNALED;
    rt.last.prevented = true;
    HS_EQ_I64(hs_state_restart_decision(&rt, &cfg), HS_RESTART_NONE);

    rt.last.prevented = false;
    HS_EQ_I64(hs_state_restart_decision(&rt, &cfg), HS_RESTART_NOW);

    /* A start clears it, so the next generation is judged on its own end. */
    rt.last.prevented = true;
    HS_EQ_I64(hs_state_apply(&rt, HS_EV_START, NULL), 0);
    HS_CHECK(!rt.last.prevented);
}

/* The force flag's three edges: it turns a clean end into a restart under
 * on-failure, it does not overrule Restart=no, and prevention wins when both
 * sets name the same status. */
static void restart_forced_decision(void)
{
    struct hs_service_config cfg;
    struct hs_svc_runtime rt;

    hs_service_config_init(&cfg);
    cfg.restart = HS_RESTART_ON_FAILURE;
    hs_svc_runtime_init(&rt);

    rt.state = HS_SVC_STOPPED;
    rt.reason = HS_STOP_NORMAL;
    /* Clean, and not named: on-failure leaves it stopped. */
    HS_EQ_I64(hs_state_restart_decision(&rt, &cfg), HS_RESTART_NONE);

    rt.last.forced = true;
    HS_EQ_I64(hs_state_restart_decision(&rt, &cfg), HS_RESTART_NOW);

    /* `Restart=no` is the unit's last word: a forced status does not turn a
     * file that says "never" into one that restarts. */
    cfg.restart = HS_RESTART_NO;
    HS_EQ_I64(hs_state_restart_decision(&rt, &cfg), HS_RESTART_NONE);

    /* Named by both sets: the prevent set wins, so a contradictory file
     * stops rather than restarting. */
    cfg.restart = HS_RESTART_ON_FAILURE;
    rt.last.prevented = true;
    HS_EQ_I64(hs_state_restart_decision(&rt, &cfg), HS_RESTART_NONE);

    /* The give-up limit still applies: a forced status that recurs on every
     * run is a crash loop, whatever the unit called it. */
    rt.last.prevented = false;
    cfg.restart_limit = 3;
    rt.restarts = 3;
    HS_EQ_I64(hs_state_restart_decision(&rt, &cfg), HS_RESTART_GIVE_UP);

    /* And the flag does not survive the next start. */
    rt.restarts = 0;
    cfg.restart_limit = -1;
    HS_EQ_I64(hs_state_apply(&rt, HS_EV_START, NULL), 0);
    HS_CHECK(!rt.last.forced);
    hs_service_config_free(&cfg);
}

/* A start that never produced a process is still a start that failed, and
 * `Restart=` is what retries it: the three ways a unit can fail before its main
 * process exists (a preparation step, exec(2), the start budget) are failure
 * reasons like any other, so on-failure retries them and `no` does not. This is
 * the whole of "retry": there is no separate retry key, because a retry of a
 * start and a restart of a service are the same question -- "should this be
 * attempted again" -- asked one generation earlier. */
static void retries_a_start_that_never_ran(void)
{
    static const enum hs_stop_reason never_ran[] = {
        HS_STOP_EXECFAILED,  /* RunBefore=, exec(2), the fork itself */
        HS_STOP_STARTFAILED, /* the start budget ran out */
        HS_STOP_TIMEDOUT,    /* ... and the child was killed for it */
    };
    struct hs_service_config cfg;
    struct hs_svc_runtime rt;
    size_t i;

    hs_service_config_init(&cfg);
    cfg.restart = HS_RESTART_ON_FAILURE;
    hs_svc_runtime_init(&rt);
    rt.state = HS_SVC_STOPPED;

    for (i = 0; i < HS_ARRAY_LEN(never_ran); i++) {
        rt.reason = never_ran[i];
        rt.restarts = 0;
        HS_EQ_I64(hs_state_restart_decision(&rt, &cfg), HS_RESTART_NOW);
    }

    /* `no` means one attempt, however it ended. */
    cfg.restart = HS_RESTART_NO;
    for (i = 0; i < HS_ARRAY_LEN(never_ran); i++) {
        rt.reason = never_ran[i];
        HS_EQ_I64(hs_state_restart_decision(&rt, &cfg), HS_RESTART_NONE);
    }

    /* And the bound is the same counter the crash loop uses: a preparation
     * that fails the same way every time gives up instead of spinning. */
    cfg.restart = HS_RESTART_ON_FAILURE;
    cfg.restart_limit = 2;
    rt.reason = HS_STOP_EXECFAILED;
    rt.restarts = 2;
    HS_EQ_I64(hs_state_restart_decision(&rt, &cfg), HS_RESTART_GIVE_UP);
    hs_service_config_free(&cfg);
}

int main(int argc, char **argv)
{
    const struct hs_test_case cases[] = {
        { "parse-sets", parse_sets },
        { "parse-rejects", parse_rejects },
        { "clean-and-declared", clean_and_declared },
        { "prevents-restart", prevents_restart },
        { "forces-restart", forces_restart },
        { "loads-from-a-file", loads_from_a_file },
        { "kill-signal", kill_signal },
        { "restart-policy-honours-the-set", restart_policy_honours_the_set },
        { "restart-forced-decision", restart_forced_decision },
        { "retries-a-start-that-never-ran", retries_a_start_that_never_ran },
    };

    return hs_test_run(cases, HS_ARRAY_LEN(cases), argc, argv);
}
