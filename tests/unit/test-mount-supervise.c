/*
 * A stop that arrives while the mount(2) is still in flight.
 *
 * The supervisor hands the kernel call to a child (DESIGN 10.0.3), so there is
 * a window in which a unit is `starting` -- it has a child, but no answer
 * yet -- and a client asks for it to come down. That stop cannot become a
 * second syscall (the first one is still deciding whether there is anything to
 * take down) and must not be dropped either: the child may already have made
 * the mount, and `stopping` over a mount nobody will remove is the one state
 * that
 * never converges, because the start's answer can no longer move the table.
 *
 * So this file asks the supervisor, not the unit: start and stop through the
 * same entry points a client uses, then run the loop until it goes quiet. The
 * old behaviour -- the stop returned -EINPROGRESS and was forgotten -- leaves
 * the unit in `stopping` with a live mount, and the test reports a watchdog
 * timeout instead of a wrong answer.
 *
 * Every mount lives in a namespace this test creates, so nothing leaks onto the
 * machine running it. A machine that forbids mounting skips rather than stubs.
 */
#include "framework/hs_test.h"

#include "helmsman/clock.h"
#include "helmsman/loop.h"
#include "helmsman/mount.h"
#include "helmsman/service.h"
#include "helmsman/supervise.h"
#include "helmsman/unit.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/syscall.h>

/* unshare() and CLONE_NEWNS sit behind _GNU_SOURCE, which this tree does not
 * take; the same treatment as test-mount-unit-runtime.c. */
extern long syscall(long number, ...);
#ifndef SYS_unshare
#define SYS_unshare 272
#endif
#define HS_CLONE_NEWNS 0x00020000
#define HS_CLONE_NEWUSER 0x10000000

static bool put(const char *path, const char *text)
{
    int fd = open(path, O_WRONLY | O_CLOEXEC);
    bool ok;

    if (fd < 0)
        return false;
    ok = write(fd, text, strlen(text)) == (ssize_t)strlen(text);
    close(fd);
    return ok;
}

static bool enter_userns(void)
{
    unsigned uid = (unsigned)geteuid();
    unsigned gid = (unsigned)getegid();
    char map[64];

    if (syscall(SYS_unshare, HS_CLONE_NEWUSER) != 0)
        return false;
    (void)put("/proc/self/setgroups", "deny");
    (void)snprintf(map, sizeof(map), "0 %u 1", uid);
    if (!put("/proc/self/uid_map", map))
        return false;
    (void)snprintf(map, sizeof(map), "0 %u 1", gid);
    if (!put("/proc/self/gid_map", map))
        return false;
    return geteuid() == 0;
}

static bool enter_private_ns(void)
{
    if (syscall(SYS_unshare, HS_CLONE_NEWNS) != 0) {
        if (!enter_userns())
            return false;
        if (syscall(SYS_unshare, HS_CLONE_NEWNS) != 0)
            return false;
    }
    /* Without this, "private" is only private until the parent mounts
     * something into a directory this namespace shares with it. */
    return mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) == 0;
}

struct fixture {
    struct hs_loop *loop;
    struct hs_supervisor *sup;
    char root[256];
    char at[320];
};

static bool fixture_open(struct fixture *f)
{
    (void)snprintf(f->root, sizeof(f->root), "/tmp/hs-mntsup-%ld",
                   (long)getpid());
    (void)rmdir(f->root);
    if (mkdir(f->root, 0755) != 0)
        return false;
    (void)snprintf(f->at, sizeof(f->at), "%s/mnt", f->root);
    if (mkdir(f->at, 0755) != 0)
        return false;
    f->loop = hs_loop_new();
    if (!f->loop)
        return false;
    if (hs_supervisor_new(f->loop, &f->sup) != 0) {
        hs_loop_destroy(f->loop);
        return false;
    }
    return true;
}

static void fixture_close(struct fixture *f)
{
    hs_supervisor_free(f->sup);
    hs_loop_destroy(f->loop);
    (void)rmdir(f->at);
    (void)rmdir(f->root);
}

/* The config owns these strings and frees them with the unit (the parser hands
 * over strdup'd copies), so a test must copy them too -- pointing at a literal
 * here is a free() of static storage, which glibc reports as an invalid
 * size. */
static char none[] = "none";
static char tmpfs[] = "tmpfs";

static struct hs_service *add_mount(struct fixture *f)
{
    struct hs_service *svc = hs_service_create(f->sup, "t.mount");

    if (!svc)
        return NULL;
    svc->cfg.kind = HS_UNIT_MOUNT;
    svc->cfg.mount_where = strdup(f->at);
    svc->cfg.mount_what = strdup(none);
    svc->cfg.mount_type = strdup(tmpfs);
    svc->cfg.mount_directory_mode = 0755;
    return svc;
}

static void on_watchdog(struct hs_loop *loop, void *user)
{
    bool *timed_out = user;

    *timed_out = true;
    hs_loop_quit(loop);
}

static void test_stop_during_mount(void)
{
    struct fixture f;
    struct hs_service *svc;
    struct hs_loop_timer *wd = NULL;
    bool timed_out = false;

    if (!enter_private_ns())
        HS_SKIP("this machine will not unshare a mount namespace");
    HS_REQUIRE(fixture_open(&f));
    svc = add_mount(&f);
    HS_REQUIRE(svc != NULL);

    /* Both calls join work that is already in flight: the start is waiting on
     * the child, and the stop is waiting on the same child. Neither may answer
     * with a state, because neither knows one yet. */
    HS_EQ_I64(hs_supervisor_start(f.sup, svc), -EINPROGRESS);
    HS_EQ_I64(hs_supervisor_stop(f.sup, svc), -EINPROGRESS);
    HS_EQ_I64((int)svc->rt.state, (int)HS_SVC_STOPPING);

    hs_supervisor_set_quit_when_settled(f.sup, true);
    HS_EQ_I64(hs_loop_timer_add(f.loop, hs_clock_monotonic_msec() + 10000,
                                on_watchdog, &timed_out, &wd), 0);
    HS_EQ_I64(hs_loop_run(f.loop), 0);

    HS_CHECK_MSG(!timed_out, "the loop never settled: the unit is stuck in %s",
                 hs_unit_state_name(svc->cfg.kind, svc->rt.state));
    HS_EQ_I64((int)svc->rt.state, (int)HS_SVC_STOPPED);
    /* The point of the whole exercise: the stop was satisfied, so the kernel
     * must agree that nothing is mounted there any more. */
    HS_EQ_I64(hs_mount_point(f.at), 0);
    /* The mount did happen, and the reason says so rather than hiding it: the
     * start's answer was "ok" even though nobody wanted the result. */
    HS_CHECK(svc->mount_reason == HS_MOUNT_OK ||
             svc->mount_reason == HS_MOUNT_NOTMOUNTED);

    fixture_close(&f);
}

int main(int argc, char **argv)
{
    static const struct hs_test_case cases[] = {
        { "stop-during-mount", test_stop_during_mount },
    };

    return hs_test_run(cases, HS_ARRAY_LEN(cases), argc, argv);
}
