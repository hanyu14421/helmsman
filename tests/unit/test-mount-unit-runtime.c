/*
 * A .mount unit's start and stop, asked of a kernel that answers.
 *
 * The unit is the same struct the supervisor hands over, with nothing else
 * filled in: that is enough, and it is the point -- start and stop depend on
 * cfg and on the machine, not on a supervisor being around.
 *
 * Every mount is private to a namespace this test creates, so nothing leaks
 * onto the machine running it. A machine that forbids mounting skips rather
 * than stubs, because a stub would answer "is it mounted?" from its own
 * bookkeeping and the whole subject here is that the answer comes from the
 * kernel.
 */
#include "framework/hs_test.h"

#include "helmsman/mount.h"
#include "helmsman/service.h"
#include "helmsman/supervise.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/statvfs.h>

/* unshare() and CLONE_NEWNS sit behind _GNU_SOURCE, which this tree does not
 * take; the same treatment as pidfd in src/boot/leftover-proc.c. */
extern long syscall(long number, ...);
#ifndef SYS_unshare
#define SYS_unshare 272
#endif
#define HS_CLONE_NEWNS 0x00020000
#define HS_CLONE_NEWUSER 0x10000000

static char root[256];
static char why[256];
static int state; /* 0 = not tried, 1 = ready, -1 = this machine cannot. */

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
    return mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) == 0;
}

static int setup(void)
{
    char tmpl[] = "/tmp/hs-mount-unit-XXXXXX";

    if (state != 0)
        return state > 0;
    state = -1;
    if (!enter_private_ns()) {
        (void)snprintf(why, sizeof(why),
                       "cannot get a private mount namespace: %s",
                       strerror(errno));
        return 0;
    }
    if (!mkdtemp(tmpl)) {
        (void)snprintf(why, sizeof(why), "mkdtemp: %s", strerror(errno));
        return 0;
    }
    (void)snprintf(root, sizeof(root), "%s", tmpl);
    state = 1;
    return 1;
}

#define NEED_NS()                                                            \
    do {                                                                     \
        if (!setup())                                                        \
            HS_SKIP(why);                                                    \
    } while (0)

static void path(char *out, size_t cap, const char *leaf)
{
    (void)snprintf(out, cap, "%s/%s", root, leaf);
}

static void make_dir(const char *p)
{
    HS_CHECK_MSG(mkdir(p, 0755) == 0, "%s", p);
}

static void make_file(const char *p)
{
    int fd = open(p, O_CREAT | O_WRONLY | O_CLOEXEC, 0644);

    HS_CHECK_MSG(fd >= 0, "%s", p);
    if (fd >= 0)
        close(fd);
}

/* The config points into the parsed unit file, so it keeps char * rather than
 * const char *; a test says the same thing with arrays it owns. */
static char none[] = "none";
static char tmpfs[] = "tmpfs";
static char ramfs[] = "ramfs";
static char bind_opt[] = "bind";
static char bad_opt[] = "nosuchoption";
static char ro[] = "ro";
static char rw[] = "rw";

/* One unit, nothing else: name, kind and the [Mount] keys. */
static void unit(struct hs_service *svc, char *where, char *what, char *type)
{
    memset(svc, 0, sizeof(*svc));
    svc->pid = -1;
    svc->stop_pid = -1;
    svc->conn_fd = -1;
    (void)snprintf(svc->name, sizeof(svc->name), "t.mount");
    svc->cfg.kind = HS_UNIT_MOUNT;
    svc->cfg.mount_where = where;
    svc->cfg.mount_what = what;
    svc->cfg.mount_type = type;
    svc->cfg.mount_directory_mode = 0755;
}

static void test_start_stop_tmpfs(void)
{
    struct hs_service svc;
    char at[320];

    NEED_NS();
    path(at, sizeof(at), "mnt");
    make_dir(at);
    unit(&svc, at, none, tmpfs);

    HS_EQ_I64(hs_mount_unit_start(&svc), 0);
    HS_EQ_I64(hs_mount_point(at), 1);
    HS_EQ_I64((int)svc.mount_reason, (int)HS_MOUNT_OK);

    /* Starting again adopts: the mount is already what the unit asks for, and
     * a second layer would be the mistake hardest to notice later. */
    HS_EQ_I64(hs_mount_unit_start(&svc), 0);
    HS_EQ_I64((int)svc.mount_reason, (int)HS_MOUNT_ALREADY);

    HS_EQ_I64(hs_mount_unit_stop(&svc, false), 0);
    HS_EQ_I64(hs_mount_point(at), 0);

    /* Stopping what is not mounted is the answer we wanted, not an error. */
    HS_EQ_I64(hs_mount_unit_stop(&svc, false), 0);
    HS_EQ_I64((int)svc.mount_reason, (int)HS_MOUNT_NOTMOUNTED);
}

static void test_start_makes_point(void)
{
    struct hs_service svc;
    char dir[320];
    char at[360];

    NEED_NS();
    /* Only the last component is made: the parent has to exist, because
     * creating a tree would be guessing where the tree ends. */
    path(dir, sizeof(dir), "a");
    make_dir(dir);
    (void)snprintf(at, sizeof(at), "%s/b", dir);
    unit(&svc, at, none, tmpfs);

    HS_EQ_I64(hs_mount_unit_start(&svc), 0);
    HS_EQ_I64(hs_mount_point(at), 1);
    HS_EQ_I64(hs_mount_unit_stop(&svc, false), 0);
}

static void test_start_missing_parent(void)
{
    struct hs_service svc;
    char at[320];

    NEED_NS();
    path(at, sizeof(at), "nope/deeper");
    unit(&svc, at, none, tmpfs);

    /* ENOENT, and the reason says so: nothing was mounted anywhere. */
    HS_CHECK(hs_mount_unit_start(&svc) != 0);
    HS_EQ_I64((int)svc.mount_reason, (int)HS_MOUNT_ENOENT);
    /* Not mounted, and the path does not exist: -ENOENT, not 0. */
    HS_CHECK(hs_mount_point(at) != 1);
}

static void test_start_bind_file(void)
{
    struct hs_service svc;
    char src[320];
    char at[320];

    NEED_NS();
    path(src, sizeof(src), "source");
    path(at, sizeof(at), "target");
    make_file(src);
    unit(&svc, at, src, NULL);
    svc.cfg.mount_options = bind_opt;

    /* A bind of a file is mounted over a file, so the point is made as a file
     * rather than a directory. */
    HS_EQ_I64(hs_mount_unit_start(&svc), 0);
    HS_EQ_I64(hs_mount_point(at), 1);
    /* The bind's mountinfo entry names the filesystem underneath, not the
     * bound path, and that is not a drift. */
    HS_EQ_I64((int)svc.mount_reason, (int)HS_MOUNT_OK);
    HS_EQ_I64(hs_mount_unit_stop(&svc, false), 0);
}

static void test_start_bad_option(void)
{
    struct hs_service svc;
    char at[320];

    NEED_NS();
    path(at, sizeof(at), "bad");
    make_dir(at);
    unit(&svc, at, none, tmpfs);
    svc.cfg.mount_options = bad_opt;

    /* Dropping an option silently would mount something wider than the unit
     * asked for, so the unknown one is refused before mount(2). */
    HS_EQ_I64(hs_mount_unit_start(&svc), -EINVAL);
    HS_EQ_I64((int)svc.mount_reason, (int)HS_MOUNT_BADOPT);
    HS_EQ_I64(hs_mount_point(at), 0);

    /* SloppyOptions= means "do not refuse it here". The word is still carried
     * to the filesystem, because "discard" and a typo look exactly alike and
     * mount(2) is the only one that can tell them apart; tmpfs then refuses it,
     * and the reason is the mount's EINVAL-class answer rather than BADOPT,
     * which is ours. */
    svc.cfg.mount_sloppy = true;
    HS_CHECK(hs_mount_unit_start(&svc) != 0);
    HS_CHECK_MSG(svc.mount_reason != HS_MOUNT_BADOPT, "refused as a typo");
    HS_EQ_I64(hs_mount_point(at), 0);
}

static void test_start_adopts_and_drifts(void)
{
    struct hs_service svc;
    char at[320];

    NEED_NS();
    path(at, sizeof(at), "adopt");
    make_dir(at);
    HS_CHECK_MSG(mount("none", at, "tmpfs", 0, NULL) == 0, "%s",
                 strerror(errno));

    unit(&svc, at, none, tmpfs);
    HS_EQ_I64(hs_mount_unit_start(&svc), 0);
    HS_EQ_I64((int)svc.mount_reason, (int)HS_MOUNT_ALREADY);

    /* Same place, different type: it starts, because something is mounted
     * where the unit asked, but the reason records that it is not what was
     * asked for and nothing is remounted over it. */
    unit(&svc, at, none, ramfs);
    HS_EQ_I64(hs_mount_unit_start(&svc), 0);
    HS_EQ_I64((int)svc.mount_reason, (int)HS_MOUNT_DRIFT);

    HS_EQ_I64(hs_mount_unit_stop(&svc, false), 0);
    HS_EQ_I64(hs_mount_point(at), 0);
}

static void test_stop_plain_dir(void)
{
    struct hs_service svc;
    char at[320];

    NEED_NS();
    path(at, sizeof(at), "plain");
    make_dir(at);
    unit(&svc, at, none, tmpfs);

    HS_EQ_I64(hs_mount_unit_stop(&svc, false), 0);
    HS_EQ_I64((int)svc.mount_reason, (int)HS_MOUNT_NOTMOUNTED);
}

static void test_reload_remounts(void)
{
    struct hs_service svc;
    struct statvfs fs;
    char at[320];

    NEED_NS();
    path(at, sizeof(at), "reload");
    make_dir(at);
    unit(&svc, at, none, tmpfs);
    HS_EQ_I64(hs_mount_unit_start(&svc), 0);
    HS_CHECK(statvfs(at, &fs) == 0);
    HS_CHECK((fs.f_flag & ST_RDONLY) == 0);

    /* Reload is the remount: the superblock stays and its options change,
     * which is exactly what a reloaded unit file can ask for. */
    svc.cfg.mount_options = ro;
    HS_EQ_I64(hs_mount_unit_reload(&svc), 0);
    HS_CHECK(statvfs(at, &fs) == 0);
    HS_CHECK_MSG((fs.f_flag & ST_RDONLY) != 0, "still writable after ro");

    svc.cfg.mount_options = rw;
    HS_EQ_I64(hs_mount_unit_reload(&svc), 0);
    HS_CHECK(statvfs(at, &fs) == 0);
    HS_CHECK_MSG((fs.f_flag & ST_RDONLY) == 0, "still read-only after rw");

    HS_EQ_I64(hs_mount_unit_stop(&svc, false), 0);
}

static void test_reload_needs_a_mount(void)
{
    struct hs_service svc;
    char at[320];

    NEED_NS();
    path(at, sizeof(at), "unmounted");
    make_dir(at);
    unit(&svc, at, none, tmpfs);

    /* Nothing is mounted there: a remount would be a mount with extra steps,
     * and starting is the start's business. */
    HS_EQ_I64(hs_mount_unit_reload(&svc), -ENOENT);
    HS_EQ_I64((int)svc.mount_reason, (int)HS_MOUNT_NOTMOUNTED);
}

static void test_reload_cannot_change_type(void)
{
    struct hs_service svc;
    char at[320];

    NEED_NS();
    path(at, sizeof(at), "retype");
    make_dir(at);
    unit(&svc, at, none, tmpfs);
    HS_EQ_I64(hs_mount_unit_start(&svc), 0);

    /* A remount keeps the superblock, so a changed Type= is not something a
     * reload can honour. It is reported, not refused: the unit is as mounted
     * as it was, and a type change needs a stop and a start. */
    svc.cfg.mount_type = ramfs;
    HS_EQ_I64(hs_mount_unit_reload(&svc), 0);
    HS_EQ_I64((int)svc.mount_reason, (int)HS_MOUNT_DRIFT);
    HS_EQ_I64(hs_mount_point(at), 1);

    svc.cfg.mount_type = tmpfs;
    HS_EQ_I64(hs_mount_unit_stop(&svc, false), 0);
}

static void test_stop_detaches_when_shutdown(void)
{
    struct hs_service svc;
    char at[320];
    char held[360];
    int fd;

    NEED_NS();
    path(at, sizeof(at), "busy");
    make_dir(at);
    unit(&svc, at, none, tmpfs);
    HS_EQ_I64(hs_mount_unit_start(&svc), 0);
    (void)snprintf(held, sizeof(held), "%s/held", at);
    fd = open(held, O_CREAT | O_WRONLY | O_CLOEXEC, 0644);
    HS_CHECK_MSG(fd >= 0, "%s", held);

    /* A file held open inside it is what EBUSY is made of. Outside shutdown
     * the key decides, and it says no. */
    HS_EQ_I64(hs_mount_unit_stop(&svc, false), -EBUSY);
    HS_EQ_I64((int)svc.mount_reason, (int)HS_MOUNT_EBUSY);

    /* During shutdown the unit is not allowed to keep the machine up: the
     * detach is the fallback DESIGN 11.4 gives every mount. */
    HS_EQ_I64(hs_mount_unit_stop(&svc, true), 0);
    HS_EQ_I64((int)svc.mount_reason, (int)HS_MOUNT_DETACHED);
    if (fd >= 0)
        (void)close(fd);
}

static void test_swap_needs_a_device(void)
{
    /* swap needs a block device or a swap file with the right signature, and a
     * namespace of this test's own has neither. Left as a skip rather than a
     * stub: swapon(2) answering for real is the only interesting assertion. */
    HS_SKIP("swap needs a block device; covered by hand, see docs/TESTING.md");
}

static void test_reason_names(void)
{
    /* Every reason has a name, and no two reasons share one: `status` prints
     * these, and "failed" with two spellings is a bug report waiting. */
    enum hs_mount_reason r;
    const char *seen[32];
    int n = 0;

    for (r = HS_MOUNT_OK; r <= HS_MOUNT_NOSPAWN; r++) {
        const char *name = hs_mount_reason_name(r);
        int i;

        HS_CHECK_MSG(name != NULL, "reason %d", (int)r);
        HS_CHECK_MSG(name[0] != '\0', "reason %d is blank", (int)r);
        for (i = 0; i < n; i++)
            HS_CHECK_MSG(strcmp(seen[i], name) != 0, "%s twice", name);
        if (n < (int)(sizeof(seen) / sizeof(seen[0])))
            seen[n++] = name;
    }
}

static const struct hs_test_case cases[] = {
    {"start-stop-tmpfs", test_start_stop_tmpfs},
    {"start-makes-point", test_start_makes_point},
    {"start-missing-parent", test_start_missing_parent},
    {"start-bind-file", test_start_bind_file},
    {"start-bad-option", test_start_bad_option},
    {"start-adopts-and-drifts", test_start_adopts_and_drifts},
    {"stop-plain-dir", test_stop_plain_dir},
    {"reload-remounts", test_reload_remounts},
    {"reload-needs-a-mount", test_reload_needs_a_mount},
    {"reload-cannot-change-type", test_reload_cannot_change_type},
    {"stop-detaches-when-shutdown", test_stop_detaches_when_shutdown},
    {"swap-needs-a-device", test_swap_needs_a_device},
    {"reason-names", test_reason_names},
};

int main(int argc, char **argv)
{
    return hs_test_run(cases, HS_ARRAY_LEN(cases), argc, argv);
}
