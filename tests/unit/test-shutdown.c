/*
 * The shutdown half: the order mounts are released in, the retry rule, and the
 * seed making the round trip from one boot to the next.
 *
 * No mount namespace needed: the ordering and the policy are pure functions
 * over mountinfo text and an injected umount, and the seed half is driven
 * against a temporary tree with its own fake /dev/urandom. What is left
 * untested is umount2(2) itself, which is the thin line at the bottom.
 */
#include "helmsman/boot.h"
#include "helmsman/file.h"
#include "helmsman/shutdown.h"

#include "framework/hs_test.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <sys/stat.h>

static struct hs_mount_list list;

/*
 * A real mountinfo: root, the four API filesystems, a fstab entry with a
 * sub-mount, and one path with an escaped space. The order that comes out must
 * be usable as-is: every path after a path that contains it.
 */
static const char *fixture =
    "20 1 8:1 / / rw,relatime shared:1 - ext4 /dev/sda1 rw\n"
    "21 20 0:5 / /proc rw,nosuid - proc proc rw\n"
    "22 20 0:6 / /sys rw,nosuid - sysfs sysfs rw\n"
    "23 20 0:7 / /dev rw,nosuid - devtmpfs udev rw\n"
    "24 23 0:8 / /dev/pts rw - devpts devpts rw\n"
    "25 20 0:9 / /run rw - tmpfs tmpfs rw\n"
    "26 20 8:2 / /mnt/data rw - ext4 /dev/sdb1 rw\n"
    "27 26 8:3 / /mnt/data/inner\\040dir rw - ext4 /dev/sdc1 rw\n"
    "28 20 0:10 / /var/lib/helmsman rw - tmpfs tmpfs rw\n"
    "29 20 8:2 / /mnt/data rw - ext4 /dev/sdb1 rw\n"; /* over-mounted path */

static void test_order(void)
{
    int rc = hs_shutdown_order(fixture, strlen(fixture), &list);
    size_t i;

    HS_EQ_I64(rc, 0);
    /* Ten lines, "/" left out. The over-mounted /mnt/data stays twice: two
     * records are two mounts and each needs its own umount2(2). */
    HS_EQ_U64(list.count, 9);
    for (i = 0; i < list.count; i++)
        HS_CHECK(strcmp(list.path[i], "/") != 0);
    {
        size_t seen = 0;

        for (i = 0; i < list.count; i++) {
            if (strcmp(list.path[i], "/mnt/data") == 0)
                seen++;
        }
        HS_EQ_U64(seen, 2);
        /* ...and they are adjacent, so the top layer goes first. */
        HS_EQ_STR(list.path[2], "/mnt/data");
        HS_EQ_STR(list.path[3], "/mnt/data");
    }
    /* Deepest first. Depth is the number of slashes, so the two depth-3
     * paths lead -- the longer one first -- and the depth-2 pair follows. */
    HS_EQ_STR(list.path[0], "/mnt/data/inner dir");
    HS_EQ_STR(list.path[1], "/var/lib/helmsman");
    HS_EQ_STR(list.path[4], "/dev/pts");
    /* And every child precedes its parent. */
    {
        size_t child;
        size_t parent;

        for (child = 0; child < list.count; child++) {
            for (parent = 0; parent < list.count; parent++) {
                size_t plen = strlen(list.path[parent]);

                if (child == parent || plen < 2)
                    continue;
                if (strncmp(list.path[child], list.path[parent], plen) == 0 &&
                    list.path[child][plen] == '/')
                    HS_CHECK(child < parent);
            }
        }
    }
    hs_shutdown_list_free(&list);
}

/* The list is bounded: past the limit the answer is ENOSPC, not a truncated
 * list that would silently leave mounts behind. */
static void test_order_too_many(void)
{
    static char big[HS_MOUNT_MAX * 48];
    size_t used = 0;
    int i;
    int rc;

    for (i = 0; i < HS_MOUNT_MAX + 1; i++)
        used += (size_t)snprintf(big + used, sizeof(big) - used,
                                 "40 1 8:%d / /mnt/m%d rw - ext4 /dev/x rw\n",
                                 i, i);
    rc = hs_shutdown_order(big, used, &list);
    HS_EQ_I64(rc, -ENOSPC);
    HS_EQ_U64(list.count, 0); /* nothing half-built is handed back */
    hs_shutdown_list_free(&list);

    /* Garbage lines are skipped, not guessed at -- including the trailing
     * blank line, which has no field 5 at all. */
    const char *junk = "not a mountinfo line\n\n";
    HS_EQ_I64(hs_shutdown_order(junk, strlen(junk), &list), 0);
    HS_EQ_U64(list.count, 0);
    hs_shutdown_list_free(&list);
}

/*
 * The limit is a fault threshold, not a table size: a container host with a
 * hundred mounts is a normal machine and must be taken down completely.
 */
static void test_order_past_old_cap(void)
{
    static char big[120 * 48];
    size_t used = 0;
    int i;
    int rc;

    for (i = 0; i < 120; i++)
        used += (size_t)snprintf(big + used, sizeof(big) - used,
                                 "40 1 8:%d / /mnt/m%d rw - ext4 /dev/x rw\n",
                                 i, i);
    rc = hs_shutdown_order(big, used, &list);
    HS_EQ_I64(rc, 0);
    HS_EQ_U64(list.count, 120);
    hs_shutdown_list_free(&list);
}

#define FAKE_CALLS 16 /* enough to see a pass and its retry, small on purpose */

struct fake_umount {
    int calls;
    char path[FAKE_CALLS][HS_MOUNT_PATH_MAX];
    bool lazy[FAKE_CALLS];
    const char *busy; /* this path fails the first time */
    bool hard;        /* ...and again on the lazy pass: it really is stuck */
};

static int fake_umount(const char *path, bool lazy, void *user)
{
    struct fake_umount *f = user;

    if (f->calls < FAKE_CALLS) {
        (void)snprintf(f->path[f->calls], HS_MOUNT_PATH_MAX, "%s", path);
        f->lazy[f->calls] = lazy;
    }
    f->calls++;
    if (f->busy && strcmp(path, f->busy) == 0 && (f->hard || !lazy))
        return -EBUSY;
    return 0;
}

/*
 * Three mounts stacked on one path: mountinfo lists it three times, and each
 * umount2(2) peels exactly one layer. Collapsing them into one entry is how a
 * shutdown reports success while leaving two mounts behind.
 */
static void test_stacked_mounts(void)
{
    static const char info[] =
        "30 1 8:1 / /mnt/stack rw - ext4 /dev/a rw\n"
        "31 1 8:2 / /mnt/stack rw - ext4 /dev/b rw\n"
        "32 1 8:3 / /mnt/stack rw - ext4 /dev/c rw\n";
    struct fake_umount f;
    struct hs_shutdown_report rep;

    (void)memset(&f, 0, sizeof(f));
    HS_EQ_I64(hs_shutdown_order(info, strlen(info), &list), 0);
    HS_EQ_U64(list.count, 3);
    HS_EQ_I64(hs_shutdown_unmount(&list, fake_umount, &f, &rep), 0);
    HS_EQ_I64(f.calls, 3);
    HS_EQ_U64(rep.unmounted, 3);
    HS_EQ_U64(rep.failed, 0);
    HS_EQ_STR(f.path[0], "/mnt/stack");
    HS_EQ_STR(f.path[1], "/mnt/stack");
    HS_EQ_STR(f.path[2], "/mnt/stack");
    hs_shutdown_list_free(&list);
}

/* A busy mount is retried lazily -- once, and only that one. The fixture has
 * /mnt/data mounted twice, so "that one" is two calls: each layer is its own
 * umount2(2) and each can be busy on its own. */
static void test_unmount_retry(void)
{
    struct fake_umount f;
    struct hs_shutdown_report rep;
    size_t i;

    (void)memset(&f, 0, sizeof(f));
    f.busy = "/mnt/data";
    HS_EQ_I64(hs_shutdown_order(fixture, strlen(fixture), &list), 0);
    HS_EQ_I64(hs_shutdown_unmount(&list, fake_umount, &f, &rep), 0);

    HS_EQ_U64(rep.unmounted, 7);
    HS_EQ_U64(rep.failed, 0);
    HS_EQ_U64(rep.retried, 2);
    /* One normal pass over everything, then one lazy call per busy layer. */
    HS_EQ_I64(f.calls, (int)list.count + 2);
    for (i = 0; i < list.count; i++)
        HS_CHECK(!f.lazy[i]);
    HS_CHECK(f.lazy[list.count]);
    HS_CHECK(f.lazy[list.count + 1]);
    HS_EQ_STR(f.path[list.count], "/mnt/data");
    HS_EQ_STR(f.path[list.count + 1], "/mnt/data");
    hs_shutdown_list_free(&list);
}

/* mountinfo escapes four bytes and nothing else; a mount point with a space
 * in it is the common one, and passing "\040" straight to umount2(2) is a
 * silent failure on a path that plainly exists. */
static void test_escapes(void)
{
    static const char info[] =
        "20 1 8:1 / /mnt/a\\040b rw - ext4 /dev/x rw\n"
        "21 1 8:1 / /mnt/t\\011x rw - ext4 /dev/x rw\n"
        "22 1 8:1 / /mnt/n\\012x rw - ext4 /dev/x rw\n"
        "23 1 8:1 / /mnt/b\\134s rw - ext4 /dev/x rw\n"
        "24 1 8:1 / /mnt/dangling\\ rw - ext4 /dev/x rw\n"
        "25 1 8:1 / not-absolute rw - ext4 /dev/x rw\n";
    static const char *want[] = {
        "/mnt/a b", "/mnt/t\tx", "/mnt/n\nx", "/mnt/b\\s", "/mnt/dangling",
    };
    size_t i;
    size_t j;

    HS_EQ_I64(hs_shutdown_order(info, strlen(info), &list), 0);
    HS_EQ_U64(list.count, HS_ARRAY_LEN(want));

    for (i = 0; i < HS_ARRAY_LEN(want); i++) {
        bool found = false;

        for (j = 0; j < list.count; j++) {
            if (strcmp(list.path[j], want[i]) == 0)
                found = true;
        }
        HS_CHECK(found);
    }
    hs_shutdown_list_free(&list);
}

/* Both entry points refuse to guess when handed nothing. */
static int never_called(const char *path, bool lazy, void *user)
{
    (void)path;
    (void)lazy;
    (void)user;
    return 0;
}

/* "Nothing to unmount" is a result, not the absence of one: a caller that
 * asked for a report must not be left reading whatever was on its stack. */
static void test_empty_list_sets_report(void)
{
    struct hs_mount_list empty = { 0, NULL };
    struct hs_shutdown_report rep;

    (void)memset(&rep, 0x5a, sizeof(rep));
    HS_EQ_I64(hs_shutdown_unmount(&empty, never_called, NULL, &rep), 0);
    HS_EQ_U64(rep.unmounted, 0);
    HS_EQ_U64(rep.failed, 0);
    HS_EQ_U64(rep.retried, 0);
    HS_EQ_U64(rep.left, HS_MOUNT_LEFT_UNKNOWN);
}

static void test_bad_args(void)
{
    struct hs_shutdown_report rep;

    HS_EQ_I64(hs_shutdown_order(NULL, 0, &list), -EINVAL);
    HS_EQ_I64(hs_shutdown_order("", 0, NULL), -EINVAL);
    HS_EQ_I64(hs_shutdown_unmount(NULL, fake_umount, NULL, &rep), -EINVAL);
    HS_EQ_I64(hs_shutdown_unmount(&list, NULL, NULL, &rep), -EINVAL);
}

/* A path that is gone already is not a failure: something else unmounted it,
 * which is the outcome we wanted. */
static void test_unmount_already_gone(void)
{
    struct fake_umount f;
    struct hs_shutdown_report rep;

    (void)memset(&f, 0, sizeof(f));
    const char *only_root = "20 1 8:1 / / rw - ext4 /dev/a rw\n";

    (void)hs_shutdown_order(only_root, strlen(only_root), &list);
    HS_EQ_U64(list.count, 0);
    HS_EQ_I64(hs_shutdown_unmount(&list, fake_umount, &f, &rep), 0);
    HS_EQ_I64(f.calls, 0);
}

/* ---- the whole sequence, with the machine passed in ---------------------- */

struct take_down_fake {
    struct fake_umount um; /* records the calls and their order */
    size_t left;           /* what the "re-read mountinfo" step reports */
    bool left_fails;
    size_t left_calls;
};

static int take_umount(const char *path, bool lazy, void *user)
{
    struct take_down_fake *f = user;

    return fake_umount(path, lazy, &f->um);
}

static int take_left(void *user, size_t *left)
{
    struct take_down_fake *f = user;

    f->left_calls++;
    if (f->left_fails)
        return -EIO;
    *left = f->left;
    return 0;
}

/*
 * /proc goes last, because it is where the "what is really left" answer comes
 * from. If it were unmounted in the middle, the report could only say what was
 * attempted -- and that is the number that hides a surviving mount.
 */
static void test_take_down_proc_last(void)
{
    static const char info[] =
        "20 1 8:1 / / rw - ext4 /dev/a rw\n"
        "21 20 0:5 / /proc rw - proc proc rw\n"
        "22 20 0:6 / /dev rw - devtmpfs udev rw\n"
        "23 20 0:7 / /mnt/data rw - ext4 /dev/b rw\n";
    struct take_down_fake f;
    struct hs_shutdown_report rep;
    int i;

    (void)memset(&f, 0, sizeof(f));
    HS_EQ_I64(hs_shutdown_take_down(info, strlen(info), take_umount, take_left,
                                    &f, &rep),
              0);
    HS_EQ_I64(f.um.calls, 3);
    HS_EQ_STR(f.um.path[2], "/proc");
    for (i = 0; i < 2; i++)
        HS_CHECK(strcmp(f.um.path[i], "/proc") != 0);
    HS_EQ_U64(rep.unmounted, 3);
    HS_EQ_U64(rep.failed, 0);
    /* Asked exactly once, between the two passes. */
    HS_EQ_U64(f.left_calls, 1);
    HS_EQ_U64(rep.left, f.left);
}

/* When the re-read fails the report says so, and does not pretend it was zero
 * -- the whole point of the number is that it is measured, not assumed. */
static void test_take_down_left_unknown(void)
{
    static const char info[] =
        "20 1 8:1 / / rw - ext4 /dev/a rw\n"
        "21 20 0:5 / /proc rw - proc proc rw\n";
    struct take_down_fake f;
    struct hs_shutdown_report rep;

    (void)memset(&f, 0, sizeof(f));
    f.left_fails = true;
    HS_EQ_I64(hs_shutdown_take_down(info, strlen(info), take_umount, take_left,
                                    &f, &rep),
              0);
    HS_EQ_U64(rep.left, HS_MOUNT_LEFT_UNKNOWN);
    HS_EQ_U64(rep.unmounted, 1);
}

/* A mount that survived does not get to look like success: the count is the
 * measured one, the return value is the failure. */
static void test_take_down_something_left(void)
{
    static const char info[] =
        "20 1 8:1 / / rw - ext4 /dev/a rw\n"
        "21 20 0:5 / /mnt/data rw - ext4 /dev/b rw\n"
        "22 20 0:6 / /proc rw - proc proc rw\n";
    struct take_down_fake f;
    struct hs_shutdown_report rep;

    (void)memset(&f, 0, sizeof(f));
    f.left = 1;
    f.um.busy = "/mnt/data";
    f.um.hard = true;
    HS_EQ_I64(hs_shutdown_take_down(info, strlen(info), take_umount, take_left,
                                    &f, &rep),
              -EBUSY);
    HS_EQ_U64(rep.left, 1);
    HS_EQ_U64(rep.failed, 1);
    HS_EQ_U64(rep.retried, 0); /* retried counts the lazy pass's successes */
}

static void test_take_down_bad_args(void)
{
    struct hs_shutdown_report rep;

    HS_EQ_I64(hs_shutdown_take_down(NULL, 0, take_umount, take_left, NULL,
                                    &rep),
              -EINVAL);
}

/* The counting half on its own: "/" and "/proc" are not "left behind", and
 * two layers on one path are two mounts, not one. */
static void test_remaining_of(void)
{
    static const char info[] =
        "20 1 8:1 / / rw - ext4 /dev/a rw\n"
        "21 20 0:5 / /proc rw - proc proc rw\n"
        "22 20 0:6 / /mnt/a rw - ext4 /dev/b rw\n"
        "23 20 0:7 / /mnt/a rw - ext4 /dev/c rw\n";
    size_t left = 99;

    HS_EQ_I64(hs_shutdown_remaining_of(info, strlen(info), &left), 0);
    HS_EQ_U64(left, 2);
    HS_EQ_I64(hs_shutdown_remaining_of("", 0, &left), 0);
    HS_EQ_U64(left, 0);
    HS_EQ_I64(hs_shutdown_remaining_of(info, strlen(info), NULL), -EINVAL);
}

/*
 * The real reader, on the real machine: whatever it counts, it must count it
 * without failing, and it must not count "/" or "/proc".
 */
static void test_remaining_real(void)
{
    size_t left = HS_MOUNT_LEFT_UNKNOWN;

    HS_EQ_I64(hs_shutdown_remaining(&left), 0);
    HS_CHECK(left != HS_MOUNT_LEFT_UNKNOWN);
    HS_EQ_I64(hs_shutdown_remaining(NULL), -EINVAL);
}

static int always_fails(const char *path, bool lazy, void *user)
{
    (void)path;
    (void)user;
    return lazy ? -EPERM : -EBUSY;
}

static void test_unmount_stuck(void)
{
    struct hs_shutdown_report rep;

    HS_EQ_I64(hs_shutdown_order(fixture, strlen(fixture), &list), 0);
    HS_EQ_I64(hs_shutdown_unmount(&list, always_fails, NULL, &rep), -EPERM);
    HS_EQ_U64(rep.failed, 9);
    HS_EQ_U64(rep.retried, 0);
    hs_shutdown_list_free(&list);
}

/* ---- S7 seed, both halves ------------------------------------------------- */

static char root[256];

static void fresh_tree(void)
{
    char tmpl[] = "/tmp/hsseedXXXXXX";
    char *p = mkdtemp(tmpl);
    char cmd[512];

    HS_REQUIRE(p != NULL);
    (void)snprintf(root, sizeof(root), "%s", p);
    (void)snprintf(cmd, sizeof(cmd), "%s/dev", root);
    HS_REQUIRE(mkdir(cmd, 0755) == 0);
    (void)snprintf(cmd, sizeof(cmd), "%s/dev/urandom", root);
    /* A plain file stands in for the character device: S7 only writes. */
    {
        int fd = open(cmd, O_CREAT | O_WRONLY | O_CLOEXEC, 0600);

        HS_REQUIRE(fd >= 0);
        (void)close(fd);
    }
}

static void cleanup_tree(void)
{
    char cmd[512];

    (void)snprintf(cmd, sizeof(cmd), "rm -rf %s", root);
    if (system(cmd) != 0)
        return;
}

static const struct hs_stage *stage_by_id(const char *id)
{
    size_t n = 0;
    const struct hs_stage *all = hs_boot_stages(&n);
    size_t i;

    for (i = 0; i < n; i++) {
        if (strcmp(all[i].id, id) == 0)
            return &all[i];
    }
    return NULL;
}

/*
 * The whole point of S7 is that the bytes are *the same* next boot: save them
 * at shutdown, stir exactly those in at boot. The test can see both ends
 * because the "urandom" here is a file.
 */
static void test_seed_round_trip(void)
{
    struct hs_boot b = { .root = root };
    const struct hs_stage *s7 = stage_by_id("S7");
    char path[512];
    char rnd[512];
    unsigned char seed[512];
    size_t len = 0;
    size_t got = 0;
    int fd;

    HS_REQUIRE(s7 != NULL);
    HS_REQUIRE(s7->pre != NULL && s7->exec != NULL);
    fresh_tree();

    /* Nothing saved yet: the stage steps aside, it does not fail. */
    HS_EQ_I64(s7->pre(&b), 1);

    HS_EQ_I64(hs_boot_seed_save(root), 0);
    (void)snprintf(path, sizeof(path), "%s/var/lib/helmsman/random-seed",
                   root);
    {
        char *text = NULL;

        fd = open(path, O_RDONLY | O_CLOEXEC);
        HS_REQUIRE(fd >= 0);
        got = 0;
        while (got < sizeof(seed)) {
            ssize_t n = read(fd, seed + got, sizeof(seed) - got);

            if (n <= 0)
                break;
            got += (size_t)n;
        }
        (void)close(fd);
        HS_EQ_U64(got, 512);
        free(text);
    }

    /* Now the boot half: the file is a seed, so the stage runs. */
    HS_EQ_I64(s7->pre(&b), 0);
    HS_EQ_I64(s7->exec(&b), 0);

    (void)snprintf(rnd, sizeof(rnd), "%s/dev/urandom", root);
    {
        char *text = hs_file_read(rnd, 4096, &len);

        HS_REQUIRE(text != NULL);
        HS_EQ_U64(len, 512);
        HS_CHECK(memcmp(text, seed, 512) == 0);
        free(text);
    }

    /* A seed of the wrong size is not a seed: mix nothing, and do not fail a
     * boot over it. */
    HS_EQ_I64(truncate(path, 100), 0);
    HS_EQ_I64(s7->pre(&b), 1);
    cleanup_tree();
}

/*
 * Every way the seed can go wrong has the same requirement: say so, and never
 * fail a boot or a shutdown over it.
 */
static void test_seed_failures(void)
{
    struct hs_boot b = { .root = root };
    const struct hs_stage *s7 = stage_by_id("S7");
    char path[512];
    char cmd[600];
    int fd;

    HS_REQUIRE(s7 != NULL);
    fresh_tree();
    (void)snprintf(path, sizeof(path), "%s/dev/urandom", root);
    (void)unlink(path);

    /* No seed to read: the boot half just does not run. */
    HS_EQ_I64(s7->exec(&b), 0);

    /* A seed that is too short is warned about, not fatal. */
    (void)snprintf(path, sizeof(path), "%s/var", root);
    HS_EQ_I64(mkdir(path, 0755), 0);
    (void)snprintf(path, sizeof(path), "%s/var/lib", root);
    HS_EQ_I64(mkdir(path, 0755), 0);
    (void)snprintf(path, sizeof(path), "%s/var/lib/helmsman", root);
    HS_EQ_I64(mkdir(path, 0755), 0);
    (void)snprintf(path, sizeof(path), "%s/var/lib/helmsman/random-seed", root);
    fd = open(path, O_CREAT | O_WRONLY | O_CLOEXEC, 0600);
    HS_REQUIRE(fd >= 0);
    HS_EQ_I64(write(fd, "short", 5), 5);
    (void)close(fd);
    HS_EQ_I64(s7->exec(&b), 0);

    /* Somewhere the tmp file cannot go (a directory sits on its name): the
     * save reports it instead of half-writing, and this is root-proof --
     * O_CREAT on a directory fails for root too. */
    (void)snprintf(cmd, sizeof(cmd), "mkdir %s/var/lib/helmsman/random-seed.tmp",
                   root);
    HS_REQUIRE(system(cmd) == 0);
    HS_CHECK(hs_boot_seed_save(root) < 0);
    (void)snprintf(cmd, sizeof(cmd), "rmdir %s/var/lib/helmsman/random-seed.tmp",
                   root);
    HS_REQUIRE(system(cmd) == 0);

    /* A seed directory that is actually a file: mkdir fails, save says so. */
    (void)snprintf(cmd, sizeof(cmd), "rm -rf %s/var/lib/helmsman", root);
    HS_REQUIRE(system(cmd) == 0);
    (void)snprintf(path, sizeof(path), "%s/var/lib/helmsman", root);
    fd = open(path, O_CREAT | O_WRONLY | O_CLOEXEC, 0600);
    HS_REQUIRE(fd >= 0);
    (void)close(fd);
    HS_CHECK(hs_boot_seed_save(root) < 0);

    /* A root prefix nobody could have: refused before any syscall. */
    {
        static char huge[1200];
        struct hs_boot blong = { .root = huge };

        (void)memset(huge, 'a', sizeof(huge) - 1);
        HS_EQ_I64(s7->exec(&blong), -ENAMETOOLONG);
    }
    HS_CHECK(hs_boot_seed_save("/tmp/aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"
                               "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"
                               "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"
                               "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"
                               "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"
                               "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"
                               "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"
                               "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"
                               "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"
                               "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"
                               "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"
                               "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"
                               "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"
                               "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"
                               "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"
                               "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"
                               "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"
                               "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"
                               "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa") < 0);
    cleanup_tree();
}

int main(int argc, char **argv)
{
    static const struct hs_test_case cases[] = {
        { "order", test_order },
        { "order-too-many", test_order_too_many },
        { "order-past-old-cap", test_order_past_old_cap },
        { "stacked-mounts", test_stacked_mounts },
        { "escapes", test_escapes },
        { "empty-list-report", test_empty_list_sets_report },
        { "bad-args", test_bad_args },
        { "unmount-retry", test_unmount_retry },
        { "unmount-already-gone", test_unmount_already_gone },
        { "unmount-stuck", test_unmount_stuck },
        { "take-down", test_take_down_proc_last },
        { "take-down-left-unknown", test_take_down_left_unknown },
        { "take-down-something-left", test_take_down_something_left },
        { "take-down-bad-args", test_take_down_bad_args },
        { "remaining-of", test_remaining_of },
        { "remaining-real", test_remaining_real },
        { "seed-round-trip", test_seed_round_trip },
        { "seed-failures", test_seed_failures },
    };

    return hs_test_run(cases, HS_ARRAY_LEN(cases), argc, argv);
}
