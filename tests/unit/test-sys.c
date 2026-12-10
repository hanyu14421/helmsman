/* The S0..S4 stage table, driven against a root where every mount target is
 * missing. That is the one configuration a test can create without namespaces:
 * every exec fails with a real errno, every verify reports what is not there.
 * The successful-mount path is covered by the integration job that has user
 * namespaces; here the point is that each stage fails instead of lying. */
#include "helmsman/boot.h"

#include "framework/hs_test.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <sys/mount.h>
#include <sys/stat.h>

static char root[256];
static const struct hs_stage *stages;
static size_t nstages;

static void fresh(void)
{
    char tmpl[] = "/tmp/hssysXXXXXX";
    char *p = mkdtemp(tmpl);

    HS_REQUIRE(p != NULL);
    (void)snprintf(root, sizeof(root), "%s", p);
    stages = hs_boot_stages(&nstages);
}

/* Some CI systems run these tests with enough privilege that the mounts
 * actually succeed. Detach whatever got mounted, or rm -rf fails on a busy
 * mount point and buries the real result. */
static void cleanup(void)
{
    static const char *const points[] = { "/run", "/dev/shm", "/dev/pts",
                                          "/sys", "/proc", "/dev" };
    char path[512];
    char cmd[512];
    size_t i;

    for (i = 0; i < sizeof(points) / sizeof(points[0]); i++) {
        (void)snprintf(path, sizeof(path), "%s%s", root, points[i]);
        (void)umount2(path, MNT_DETACH);
    }
    (void)snprintf(cmd, sizeof(cmd), "rm -rf %s", root);
    if (system(cmd) != 0)
        return;
}

static const struct hs_stage *stage_by_id(const char *id)
{
    size_t i;

    for (i = 0; i < nstages; i++) {
        if (strcmp(stages[i].id, id) == 0)
            return &stages[i];
    }
    return NULL;
}

static void test_table_shape(void)
{
    /* The order is the contract: /run last, because the progress file lives
     * there, /dev/pts after /dev because devtmpfs may replace it. */
    static const char *const ids[] = { "S0", "S1", "S2", "S3", "S3b", "S3c",
                                       "S4" };
    size_t i;

    fresh();
    HS_EQ_U64(nstages, sizeof(ids) / sizeof(ids[0]));
    for (i = 0; i < nstages; i++)
        HS_EQ_STR(stages[i].id, ids[i]);
    cleanup();
}

static void test_prechecks_say_run(void)
{
    struct hs_boot b = { .root = root };
    static const char *const ids[] = { "S1", "S2", "S3", "S3b", "S3c", "S4" };
    size_t i;

    fresh();
    /* Nothing is mounted in a fresh tree, so no stage may claim it can skip. */
    for (i = 0; i < sizeof(ids) / sizeof(ids[0]); i++) {
        const struct hs_stage *st = stage_by_id(ids[i]);

        HS_CHECK(st != NULL);
        HS_EQ_I64(st->pre(&b), 0);
    }
    cleanup();
}

static void test_mounts_never_lie(void)
{
    struct hs_boot b = { .root = root };
    static const char *const ids[] = { "S1", "S2", "S3", "S3b", "S3c", "S4" };
    size_t i;

    fresh();
    for (i = 0; i < sizeof(ids) / sizeof(ids[0]); i++) {
        const struct hs_stage *st = stage_by_id(ids[i]);
        int rc = st->exec(&b);

        /* Whether the mount went through depends on the privileges the test
         * job happens to have. Both outcomes are fine; the rule that is not
         * negotiable is that "0" means the result now verifies. */
        if (rc == 0)
            HS_EQ_I64(st->verify(&b), 0);
        else
            HS_CHECK(rc < 0);
    }
    cleanup();
}

static void test_verifies_report_missing(void)
{
    struct hs_boot b = { .root = root };
    static const char *const ids[] = { "S1", "S2", "S3", "S3b", "S3c", "S4" };
    size_t i;

    fresh();
    for (i = 0; i < sizeof(ids) / sizeof(ids[0]); i++) {
        const struct hs_stage *st = stage_by_id(ids[i]);

        HS_CHECK(st->verify(&b) < 0);
    }
    cleanup();
}

static void test_console_precheck(void)
{
    struct hs_boot b = { .root = root };
    const struct hs_stage *st = stage_by_id("S0");
    char path[512];
    int fd;

    fresh();
    /* No console under this root yet: not "skip" -- defer, so a later stage
     * that brings /dev in (S3's devtmpfs) gets a chance to make it possible. */
    HS_EQ_I64(st->pre(&b), 2);

    (void)snprintf(path, sizeof(path), "%s/dev", root);
    HS_REQUIRE(mkdir(path, 0755) == 0);
    (void)snprintf(path, sizeof(path), "%s/dev/console", root);
    fd = open(path, O_WRONLY | O_CREAT, 0644);
    HS_REQUIRE(fd >= 0);
    (void)close(fd);
    /* A plain file opens fine and is not our stdout, so: run the dup2. It is
     * not our business to require a tty before trying. */
    HS_EQ_I64(st->pre(&b), 0);
    cleanup();
}

static void test_long_root_is_refused(void)
{
    struct hs_boot b;
    char huge[600];
    const struct hs_stage *st = stage_by_id("S1");

    memset(huge, 'a', sizeof(huge) - 1);
    huge[0] = '/';
    huge[sizeof(huge) - 1] = '\0';
    b.root = huge;
    /* A path that cannot be built is an errno, not a truncated path that
     * mounts somewhere else. */
    HS_EQ_I64(st->exec(&b), -ENAMETOOLONG);
}

static void test_dev_run_creates_directories(void)
{
    struct hs_boot b = { .root = root };
    const struct hs_stage *st = stage_by_id("S3c");
    char path[512];
    struct stat sb;

    fresh();
    /* /dev exists but the mount does not: s3c has to try, fail, and leave the
     * directory behind rather than reporting success. */
    (void)snprintf(path, sizeof(path), "%s/dev", root);
    HS_REQUIRE(mkdir(path, 0755) == 0);
    /* Mounted or not, the directory has to exist afterwards: the next stage
     * (and anything that writes there) assumes it. */
    (void)st->exec(&b);
    (void)snprintf(path, sizeof(path), "%s/dev/shm", root);
    HS_CHECK(stat(path, &sb) == 0 && S_ISDIR(sb.st_mode));
    cleanup();
}

int main(int argc, char **argv)
{
    static const struct hs_test_case cases[] = {
        { "table-shape", test_table_shape },
        { "prechecks-run", test_prechecks_say_run },
        { "mounts-never-lie", test_mounts_never_lie },
        { "verifies-missing", test_verifies_report_missing },
        { "console-precheck", test_console_precheck },
        { "long-root", test_long_root_is_refused },
        { "shm-directory", test_dev_run_creates_directories },
    };

    return hs_test_run(cases, HS_ARRAY_LEN(cases), argc, argv);
}
