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
    /* Ten lines, "/" left out, the duplicate collapsed. */
    HS_EQ_U64(list.count, 8);
    for (i = 0; i < list.count; i++)
        HS_CHECK(strcmp(list.path[i], "/") != 0);
    /* Deepest first. Depth is the number of slashes, so the two depth-3
     * paths lead -- the longer one first -- and the depth-2 pair follows. */
    HS_EQ_STR(list.path[0], "/mnt/data/inner dir");
    HS_EQ_STR(list.path[1], "/var/lib/helmsman");
    HS_EQ_STR(list.path[2], "/mnt/data");
    HS_EQ_STR(list.path[3], "/dev/pts");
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
}

/* The list is bounded: past the limit the answer is ENOSPC, not a truncated
 * list that would silently leave mounts behind. */
static void test_order_too_many(void)
{
    char big[8192];
    size_t used = 0;
    int i;
    int rc;

    for (i = 0; i < HS_MOUNT_MAX + 1; i++)
        used += (size_t)snprintf(big + used, sizeof(big) - used,
                                 "40 1 8:%d / /mnt/m%d rw - ext4 /dev/x rw\n",
                                 i, i);
    rc = hs_shutdown_order(big, used, &list);
    HS_EQ_I64(rc, -ENOSPC);

    /* Garbage lines are skipped, not guessed at -- including the trailing
     * blank line, which has no field 5 at all. */
    const char *junk = "not a mountinfo line\n\n";
    HS_EQ_I64(hs_shutdown_order(junk, strlen(junk), &list), 0);
    HS_EQ_U64(list.count, 0);
}

struct fake_umount {
    int calls;
    char path[HS_MOUNT_MAX][HS_MOUNT_PATH_MAX];
    bool lazy[HS_MOUNT_MAX];
    const char *busy; /* this path fails the first time */
};

static int fake_umount(const char *path, bool lazy, void *user)
{
    struct fake_umount *f = user;

    if (f->calls < HS_MOUNT_MAX) {
        (void)snprintf(f->path[f->calls], HS_MOUNT_PATH_MAX, "%s", path);
        f->lazy[f->calls] = lazy;
    }
    f->calls++;
    if (f->busy && strcmp(path, f->busy) == 0 && !lazy)
        return -EBUSY;
    return 0;
}

/* A busy mount is retried lazily -- once, and only that one. */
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
    HS_EQ_U64(rep.retried, 1);
    /* One normal pass over everything, then one lazy call for the busy path. */
    HS_EQ_I64(f.calls, (int)list.count + 1);
    for (i = 0; i < list.count; i++)
        HS_CHECK(!f.lazy[i]);
    HS_CHECK(f.lazy[list.count]);
    HS_EQ_STR(f.path[list.count], "/mnt/data");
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
}

/* Both entry points refuse to guess when handed nothing. */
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
    HS_EQ_U64(rep.failed, 8);
    HS_EQ_U64(rep.retried, 0);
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
        { "escapes", test_escapes },
        { "bad-args", test_bad_args },
        { "unmount-retry", test_unmount_retry },
        { "unmount-already-gone", test_unmount_already_gone },
        { "unmount-stuck", test_unmount_stuck },
        { "seed-round-trip", test_seed_round_trip },
        { "seed-failures", test_seed_failures },
    };

    return hs_test_run(cases, HS_ARRAY_LEN(cases), argc, argv);
}
