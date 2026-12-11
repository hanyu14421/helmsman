/*
 * The last syscall: the machine goes down, or the process stops pretending it
 * can. Nothing here calls reboot(2) for real -- a test that powers off the
 * machine it runs on is not a test.
 *
 * What is pinned: sync once on a real machine and not in a container; the
 * verb decides the syscall; EPERM is retried and then either becomes a clean
 * container exit or a freeze; any other error is not retried, because a
 * second attempt would get the same answer.
 */
#include "helmsman/final.h"

#include "framework/hs_test.h"

#include <errno.h>
#include <signal.h>
#include <string.h>

#include <sys/reboot.h>

struct fake {
    unsigned syncs;
    unsigned reboots;
    unsigned freezes;
    int reply;        /* what reboot() returns, -errno */
    bool then_ok;     /* the second attempt succeeds */
    enum hs_final_action last_action;
    int last_err;
};

static void fake_sync(void *user)
{
    struct fake *f = user;

    f->syncs++;
}

static int fake_reboot(enum hs_final_action action, void *user)
{
    struct fake *f = user;

    f->reboots++;
    f->last_action = action;
    if (f->then_ok && f->reboots > 1)
        return 0;
    return f->reply;
}

static void fake_freeze(int err, void *user)
{
    struct fake *f = user;

    f->freezes++;
    f->last_err = err;
}

static const struct hs_final_ops ops = {
    fake_sync, fake_reboot, fake_freeze,
};

static void test_parse(void)
{
    enum hs_final_action a = HS_FINAL_NONE;

    HS_CHECK(hs_final_parse("poweroff", &a));
    HS_EQ_I64(a, HS_FINAL_POWEROFF);
    HS_CHECK(hs_final_parse("reboot", &a));
    HS_EQ_I64(a, HS_FINAL_REBOOT);
    HS_CHECK(hs_final_parse("halt", &a));
    HS_EQ_I64(a, HS_FINAL_HALT);
    HS_CHECK(!hs_final_parse("shutdown", &a));
    HS_CHECK(!hs_final_parse("", &a));
    HS_CHECK(!hs_final_parse(NULL, &a));
    HS_CHECK(!hs_final_parse("poweroff", NULL));
    HS_EQ_STR(hs_final_verb(HS_FINAL_REBOOT), "reboot");
    HS_EQ_STR(hs_final_verb(HS_FINAL_NONE), "none");
    HS_EQ_STR(hs_final_verb((enum hs_final_action)99), "?");
    HS_EQ_STR(hs_final_gerund(HS_FINAL_HALT), "Halting system.");
    HS_EQ_STR(hs_final_infinitive(HS_FINAL_POWEROFF), "power off");
}

/* The numbering is systemd's, and the two ladders differ only in whether the
 * services get a say: this is a table, so it is tested as one. */
static void test_signal_table(void)
{
    enum hs_final_action a = HS_FINAL_NONE;
    bool force = true;

    HS_CHECK(hs_final_from_signal(SIGRTMIN + HS_RT_OFFSET_HALT, &a, &force));
    HS_EQ_I64(a, HS_FINAL_HALT);
    HS_CHECK(!force);
    HS_CHECK(hs_final_from_signal(SIGRTMIN + HS_RT_OFFSET_POWEROFF, &a, &force));
    HS_EQ_I64(a, HS_FINAL_POWEROFF);
    HS_CHECK(hs_final_from_signal(SIGRTMIN + HS_RT_OFFSET_REBOOT, &a, &force));
    HS_EQ_I64(a, HS_FINAL_REBOOT);

    HS_CHECK(hs_final_from_signal(SIGRTMIN + HS_RT_OFFSET_NOW_HALT, &a, &force));
    HS_EQ_I64(a, HS_FINAL_HALT);
    HS_CHECK(force);
    HS_CHECK(hs_final_from_signal(SIGRTMIN + HS_RT_OFFSET_NOW_POWEROFF, &a,
                                  &force));
    HS_EQ_I64(a, HS_FINAL_POWEROFF);
    HS_CHECK(force);
    HS_CHECK(hs_final_from_signal(SIGRTMIN + HS_RT_OFFSET_NOW_REBOOT, &a,
                                  &force));
    HS_EQ_I64(a, HS_FINAL_REBOOT);

    /* Not ours: the default target signal, and the ordinary ones. */
    HS_CHECK(!hs_final_from_signal(SIGRTMIN + 0, &a, &force));
    HS_CHECK(!hs_final_from_signal(SIGRTMIN + 29, &a, &force));
    HS_CHECK(!hs_final_from_signal(SIGTERM, &a, &force));
    HS_CHECK(!hs_final_from_signal(SIGINT, &a, &force));
    HS_CHECK(!hs_final_from_signal(SIGRTMIN + 14, NULL, &force));
    HS_CHECK(!hs_final_from_signal(SIGRTMIN + 14, &a, NULL));
}

/* The verb decides the syscall, and nothing else does. */
static void test_reboot_commands(void)
{
    /* The RB_* values are unsigned and one of them has the top bit set;
     * reboot(2) takes an int, so the bit pattern is the thing to compare. */
    HS_EQ_I64(hs_final_reboot_cmd(HS_FINAL_POWEROFF), (int)RB_POWER_OFF);
    HS_EQ_I64(hs_final_reboot_cmd(HS_FINAL_REBOOT), (int)RB_AUTOBOOT);
    HS_EQ_I64(hs_final_reboot_cmd(HS_FINAL_HALT), (int)RB_HALT_SYSTEM);
    /* "no power state" still means the machine ends up off: there is nothing
     * else to do with a stopped, read-only machine. */
    HS_EQ_I64(hs_final_reboot_cmd(HS_FINAL_NONE), (int)RB_POWER_OFF);
}

/* The verb is decided once. Everything else about a shutdown can be argued
 * about afterwards; which syscall to make cannot, because it has been made. */
static void test_latch(void)
{
    struct hs_final_request req = { HS_FINAL_NONE, NULL };

    HS_EQ_I64(hs_final_latch(&req, HS_FINAL_POWEROFF, "the control socket"),
              HS_FINAL_TAKEN);
    HS_EQ_I64(req.action, HS_FINAL_POWEROFF);
    HS_EQ_STR(req.by, "the control socket");
    /* The same request twice is not a conflict. */
    HS_EQ_I64(hs_final_latch(&req, HS_FINAL_POWEROFF, "SIGTERM"), HS_FINAL_SAME);
    HS_EQ_STR(req.by, "the control socket");
    /* A different verb while the machine is already going: lost, and the
     * machine's mind does not change under it. */
    HS_EQ_I64(hs_final_latch(&req, HS_FINAL_REBOOT, "ctrl-alt-del"),
              HS_FINAL_IGNORED);
    HS_EQ_I64(req.action, HS_FINAL_POWEROFF);
    HS_EQ_STR(req.by, "the control socket");

    /* "No power state" is not a request and never takes the latch. */
    {
        struct hs_final_request empty = { HS_FINAL_NONE, NULL };

        HS_EQ_I64(hs_final_latch(&empty, HS_FINAL_NONE, "shutdown"),
                  HS_FINAL_IGNORED);
        HS_EQ_I64(empty.action, HS_FINAL_NONE);
        HS_CHECK(empty.by == NULL);
    }
    /* Bad arguments do not claim anything. */
    HS_EQ_I64(hs_final_latch(NULL, HS_FINAL_REBOOT, "x"), HS_FINAL_IGNORED);
    {
        struct hs_final_request r = { HS_FINAL_NONE, NULL };

        HS_EQ_I64(hs_final_latch(&r, HS_FINAL_NONE, NULL), HS_FINAL_IGNORED);
        HS_EQ_I64(hs_final_latch(&r, (enum hs_final_action)99, "x"),
                  HS_FINAL_IGNORED);
        HS_EQ_I64(r.action, HS_FINAL_NONE);
    }
}

/* "Just stop the services": no syscall, no sync, no drama. */
static void test_none_is_not_a_power_state(void)
{
    struct fake f;
    struct hs_final_report rep;

    (void)memset(&f, 0, sizeof(f));
    HS_EQ_I64(hs_final_run(HS_FINAL_NONE, &ops, &f, false, &rep), 0);
    HS_EQ_U64(f.syncs, 0);
    HS_EQ_U64(f.reboots, 0);
    HS_EQ_U64(rep.attempts, 0);
}

static void test_poweroff_syncs_then_calls(void)
{
    struct fake f;
    struct hs_final_report rep;

    (void)memset(&f, 0, sizeof(f));
    HS_EQ_I64(hs_final_run(HS_FINAL_POWEROFF, &ops, &f, false, &rep), 0);
    HS_EQ_U64(f.syncs, 1);
    HS_EQ_U64(f.reboots, 1);
    HS_EQ_I64(f.last_action, HS_FINAL_POWEROFF);
    HS_EQ_U64(rep.last_errno, 0);
}

static void test_reboot_and_halt_keep_their_verb(void)
{
    struct fake f;
    struct hs_final_report rep;

    (void)memset(&f, 0, sizeof(f));
    HS_EQ_I64(hs_final_run(HS_FINAL_REBOOT, &ops, &f, false, &rep), 0);
    HS_EQ_I64(f.last_action, HS_FINAL_REBOOT);
    (void)memset(&f, 0, sizeof(f));
    HS_EQ_I64(hs_final_run(HS_FINAL_HALT, &ops, &f, false, &rep), 0);
    HS_EQ_I64(f.last_action, HS_FINAL_HALT);
}

/* A container's writes belong to the host's kernel, and the host will sync
 * them; this process is about to exit, not halt a disk. */
static void test_container_skips_sync(void)
{
    struct fake f;
    struct hs_final_report rep;

    (void)memset(&f, 0, sizeof(f));
    HS_EQ_I64(hs_final_run(HS_FINAL_POWEROFF, &ops, &f, true, &rep), 0);
    HS_EQ_U64(f.syncs, 0);
    HS_EQ_U64(f.reboots, 1);
}

/* EPERM can change: a capability may arrive, a module may be missing the first
 * time. Try a few times, then stop asking. */
static void test_eperm_is_retried(void)
{
    struct fake f;
    struct hs_final_report rep;

    (void)memset(&f, 0, sizeof(f));
    f.reply = -EPERM;
    f.then_ok = true;
    HS_EQ_I64(hs_final_run(HS_FINAL_REBOOT, &ops, &f, false, &rep), 0);
    HS_EQ_U64(f.reboots, 2);
    HS_EQ_U64(f.freezes, 0);
    HS_EQ_U64(rep.attempts, 2);
    HS_EQ_U64(rep.last_errno, 0);
}

/* In a container without CAP_SYS_BOOT the way to end the machine is to exit:
 * that is what ends a container, and it is a clean stop. */
static void test_container_exits_when_refused(void)
{
    struct fake f;
    struct hs_final_report rep;

    (void)memset(&f, 0, sizeof(f));
    f.reply = -EPERM;
    HS_EQ_I64(hs_final_run(HS_FINAL_POWEROFF, &ops, &f, true, &rep), 0);
    HS_EQ_U64(f.freezes, 0);
    HS_CHECK(rep.exited);
    HS_EQ_I64(rep.last_errno, -EPERM);
    HS_EQ_U64(rep.attempts, HS_FINAL_ATTEMPTS);
}

/* On a real machine there is nowhere to go: PID 1 cannot return, so it
 * freezes with the reason already on the console. */
static void test_host_freezes_when_refused(void)
{
    struct fake f;
    struct hs_final_report rep;

    (void)memset(&f, 0, sizeof(f));
    f.reply = -EPERM;
    HS_EQ_I64(hs_final_run(HS_FINAL_POWEROFF, &ops, &f, false, &rep), -EPERM);
    HS_EQ_U64(f.freezes, 1);
    HS_EQ_I64(f.last_err, -EPERM);
    HS_CHECK(rep.froze);
    HS_CHECK(!rep.exited);
}

/* Not a permission problem: another attempt would get the same answer. */
static void test_other_errors_are_not_retried(void)
{
    struct fake f;
    struct hs_final_report rep;

    (void)memset(&f, 0, sizeof(f));
    f.reply = -ENODEV;
    HS_EQ_I64(hs_final_run(HS_FINAL_HALT, &ops, &f, false, &rep), -ENODEV);
    HS_EQ_U64(f.reboots, 1);
    HS_EQ_U64(rep.attempts, 1);
    HS_EQ_U64(f.freezes, 1);
}

static void test_bad_args(void)
{
    struct fake f;
    struct hs_final_ops broken = { fake_sync, NULL, fake_freeze };

    (void)memset(&f, 0, sizeof(f));
    HS_EQ_I64(hs_final_run(HS_FINAL_POWEROFF, NULL, &f, false, NULL), -EINVAL);
    HS_EQ_I64(hs_final_run(HS_FINAL_POWEROFF, &broken, &f, false, NULL),
              -EINVAL);
    HS_EQ_I64(hs_final_run((enum hs_final_action)42, &ops, &f, false, NULL),
              -EINVAL);
    HS_EQ_U64(f.reboots, 0);
}

static const struct hs_test_case cases[] = {
    { "parse", test_parse },
    { "signal_table", test_signal_table },
    { "reboot_commands", test_reboot_commands },
    { "latch", test_latch },
    { "none_is_not_a_power_state", test_none_is_not_a_power_state },
    { "poweroff_syncs_then_calls", test_poweroff_syncs_then_calls },
    { "reboot_and_halt_keep_their_verb", test_reboot_and_halt_keep_their_verb },
    { "container_skips_sync", test_container_skips_sync },
    { "eperm_is_retried", test_eperm_is_retried },
    { "container_exits_when_refused", test_container_exits_when_refused },
    { "host_freezes_when_refused", test_host_freezes_when_refused },
    { "other_errors_are_not_retried", test_other_errors_are_not_retried },
    { "bad_args", test_bad_args },
};

int main(int argc, char **argv)
{
    return hs_test_run(cases, HS_ARRAY_LEN(cases), argc, argv);
}
