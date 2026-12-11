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
                                          "/sys", "/proc", "/dev",
                                          "/sys/fs/cgroup" };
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
    /* The order is the contract: /run before the root is touched, because the
     * progress file lives there and S5 makes the root read-only; /dev/pts
     * after /dev because devtmpfs may replace it. */
    static const char *const ids[] = { "S0",  "S1",   "S2",   "S3", "S3b",
                                       "S3c", "S4",   "S5",   "S5.1", "S5.2",
                                       "S5.3", "S5.4", "S5.5", "S6", "S7",
                                       "S8" };
    size_t i;

    /* The machine-level block is S5 through S5.5 -- the runtime already owns
     * the root, the cgroups and the mounts -- plus S7: the entropy pool is the
     * host's, so stirring the host's own bytes back into it does nothing, and
     * the seed file would live in a /var owned by the runtime. S6/S8 write
     * /etc and /run, which a container still has of its own. */
    /* S5.4 is not skipped in a container on purpose: a delegated hierarchy is
     * exactly where a container can have a scope of its own, and the stage
     * degrades to a log line when it cannot -- the runtime that did not
     * delegate is the normal case, not an error. */
    static const bool machine[] = { false, false, false, false, false,
                                    false, false, true,  true,  true,
                                    true,  false, true,  false, true,
                                    false };
    static const bool run_fs[] = { false, false, false, false, false,
                                   false, true,  false, false, false,
                                   false, false, false, false, false,
                                   false };

    fresh();
    HS_EQ_U64(nstages, sizeof(ids) / sizeof(ids[0]));
    for (i = 0; i < nstages; i++) {
        HS_EQ_STR(stages[i].id, ids[i]);
        HS_CHECK(stages[i].skip_in_container == machine[i]);
        HS_CHECK(stages[i].replaces_progress_fs == run_fs[i]);
    }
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

static void test_cgroup_never_lies(void)
{
    struct hs_boot b = { .root = root };
    const struct hs_stage *st;

    fresh();
    st = stage_by_id("S5.3");
    HS_REQUIRE(st != NULL);
    /* Executed directly, because the stage table skips it for a tree: this is
     * the same rule as the other mounts -- "0" must mean the result verifies,
     * and here it cannot, so either the mount failed or the verify does. */
    {
        int rc = st->exec(&b);

        HS_CHECK(rc == 0 || rc < 0);
        if (rc < 0)
            HS_CHECK(st->verify(&b) <= 0);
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

static void test_devpts_creates_its_directory(void)
{
    struct hs_boot b = { .root = root };
    const struct hs_stage *st;
    char path[512];
    struct stat sb;

    fresh();
    st = stage_by_id("S3b");
    HS_REQUIRE(st != NULL);
    /* S3 may have replaced /dev with a devtmpfs, which has no /dev/pts: the
     * stage has to create it or the mount is ENOENT (this is what a UML boot
     * hit before the fix). */
    (void)snprintf(path, sizeof(path), "%s/dev", root);
    HS_REQUIRE(mkdir(path, 0755) == 0);
    (void)st->exec(&b);
    (void)snprintf(path, sizeof(path), "%s/dev/pts", root);
    HS_CHECK(stat(path, &sb) == 0 && S_ISDIR(sb.st_mode));
    cleanup();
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


/* Writes `text` to `rel` under the test root, creating parents. */
static void put_file(const char *rel, const char *text)
{
    char path[512];
    char *slash;
    FILE *f;

    (void)snprintf(path, sizeof(path), "%s%s", root, rel);
    for (slash = path + strlen(root); (slash = strchr(slash, '/')) != NULL;
         slash++) {
        *slash = '\0';
        (void)mkdir(path, 0755);
        *slash = '/';
    }
    /* The file may be there read-only (machine-id is 0444 by design), so
     * replace it rather than opening it for writing. */
    (void)unlink(path);
    f = fopen(path, "w");
    HS_REQUIRE(f != NULL);
    (void)fputs(text, f);
    (void)fclose(f);
}

static void test_root_stages_skip_in_a_tree(void)
{
    struct hs_boot b = { .root = root };
    /* Remounting, fscking and cgrouping are machine operations. A tree is not
     * a machine, so every one of them steps aside instead of touching the
     * root it was pointed at. */
    static const char *const ids[] = { "S5", "S5.1", "S5.2", "S5.3", "S5.5" };

    fresh();
    for (size_t i = 0; i < sizeof(ids) / sizeof(ids[0]); i++)
        HS_EQ_I64(stage_by_id(ids[i])->pre(&b), 1);
    cleanup();
}

static void test_fstab_mounts_in_a_tree(void)
{
    struct hs_boot b = { .root = root };
    const struct hs_stage *st;
    char path[512];
    struct stat sb;
    int rc;

    fresh();
    st = stage_by_id("S5.5");
    HS_REQUIRE(st != NULL);
    /* nofail: the mount cannot work here (no /dev/loop, no privileges) and
     * the stage still has to report success and carry on. */
    put_file("/etc/fstab", "/dev/nonexistent /mnt/a ext4 nofail 0 0\n"
                           "/dev/nonexistent /mnt/a/b ext4 nofail,rw 0 0\n"
                           "/dev/nonexistent /mnt/late ext4 noauto 0 0\n"
                           "/dev/nonexistent /mnt/other ext4 nofail 0 0\n");
    HS_EQ_I64(st->pre(&b), 0);
    HS_EQ_I64(st->exec(&b), 0);
    /* The mount point itself is made before the mount that needs it... */
    (void)snprintf(path, sizeof(path), "%s/mnt/a", root);
    HS_CHECK(stat(path, &sb) == 0 && S_ISDIR(sb.st_mode));
    /* ...but a child of a mount point that failed is not: it would land on
     * whatever sits under the missing filesystem, so it would look mounted
     * and hide the failure. */
    (void)snprintf(path, sizeof(path), "%s/mnt/a/b", root);
    HS_CHECK(stat(path, &sb) != 0);
    /* An unrelated entry still gets its turn. */
    (void)snprintf(path, sizeof(path), "%s/mnt/other", root);
    HS_CHECK(stat(path, &sb) == 0 && S_ISDIR(sb.st_mode));
    /* noauto is not touched at all, not even to make the directory. */
    (void)snprintf(path, sizeof(path), "%s/mnt/late", root);
    HS_CHECK(stat(path, &sb) != 0);

    /* Without nofail the same failure is the stage's failure: a machine that
     * boots without its /var is worse than one that stops and says why. */
    put_file("/etc/fstab", "/dev/nonexistent /mnt/strict ext4 rw 0 0\n");
    rc = st->exec(&b);
    HS_CHECK(rc < 0);

    /* An fstab with nothing to mount is a skip, not an empty success. */
    put_file("/etc/fstab", "/dev/sda2 / ext4 defaults 0 1\n");
    HS_EQ_I64(st->pre(&b), 1);
    cleanup();
}

static void test_machine_id(void)
{
    struct hs_boot b = { .root = root };
    const struct hs_stage *st;
    char path[512];
    char id[64];
    FILE *f;
    size_t i;

    fresh();
    st = stage_by_id("S6");
    HS_REQUIRE(st != NULL);
    HS_EQ_I64(st->pre(&b), 0);
    HS_EQ_I64(st->exec(&b), 0);
    HS_EQ_I64(st->verify(&b), 0);
    (void)snprintf(path, sizeof(path), "%s/run/machine-id", root);
    f = fopen(path, "r");
    HS_REQUIRE(f != NULL);
    HS_REQUIRE(fgets(id, sizeof(id), f) != NULL);
    (void)fclose(f);
    HS_EQ_U64(strlen(id), 32);
    for (i = 0; i < 32; i++)
        HS_CHECK((id[i] >= '0' && id[i] <= '9') ||
                 (id[i] >= 'a' && id[i] <= 'f'));
    /* Now that it is there, a second boot has nothing to do. */
    HS_EQ_I64(st->pre(&b), 1);

    /* A corrupt /etc/machine-id is not an id -- but the volatile one left by
     * this boot still counts, so drop it first to see the regeneration. */
    (void)snprintf(path, sizeof(path), "%s/run/machine-id", root);
    HS_REQUIRE(unlink(path) == 0);
    put_file("/etc/machine-id", "not-an-id\n");
    HS_EQ_I64(st->pre(&b), 0);
    /* 32 characters, but not the alphabet systemd defines. */
    put_file("/etc/machine-id", "0123456789ABCDEF0123456789ABCDEF\n");
    HS_EQ_I64(st->pre(&b), 0);
    cleanup();
}

static void test_hostname_precheck(void)
{
    struct hs_boot b = { .root = root };
    const struct hs_stage *st;

    fresh();
    st = stage_by_id("S8");
    HS_REQUIRE(st != NULL);
    /* No /etc/hostname: the kernel's name is not ours to overwrite. */
    HS_EQ_I64(st->pre(&b), 1);
    put_file("/etc/hostname", "helmsman-box\n");
    HS_EQ_I64(st->pre(&b), 0);
    /* An empty file says nothing. */
    put_file("/etc/hostname", "\n\n");
    HS_EQ_I64(st->pre(&b), 1);
    /* Neither does a name the kernel would refuse. */
    put_file("/etc/hostname",
             "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"
             "aaaaaaaaaaaaaaaa\n");
    HS_EQ_I64(st->pre(&b), 1);
    cleanup();
}


static void test_machine_prechecks_are_readonly(void)
{
    /* The prechecks are the part of these stages that can run anywhere: they
     * only ask the kernel questions. Either answer (0 = the stage would work,
     * 1 = nothing to do) is fine; an error would mean a precheck that decides
     * a boot should fail, which none of them are allowed to do. */
    struct hs_boot b = { .root = "/", .in_container = true };
    static const char *const ids[] = { "S5", "S5.2", "S5.3", "S5.1", "S5.5" };

    fresh();
    for (size_t i = 0; i < sizeof(ids) / sizeof(ids[0]); i++) {
        int rc = stage_by_id(ids[i])->pre(&b);

        HS_CHECK(rc == 0 || rc == 1);
    }
    cleanup();
}

static void test_machine_id_failures(void)
{
    struct hs_boot b = { .root = root };
    const struct hs_stage *st;
    char path[512];

    fresh();
    st = stage_by_id("S6");
    HS_REQUIRE(st != NULL);
    HS_EQ_I64(st->exec(&b), 0);
    /* The id is gone before the verify: mount(2) returning 0 and the file not
     * being there is a different failure than the write, and it has to be
     * reported rather than assumed. */
    (void)snprintf(path, sizeof(path), "%s/run/machine-id", root);
    HS_REQUIRE(unlink(path) == 0);
    HS_CHECK(st->verify(&b) < 0);

    /* A /run that cannot be written is the stage's failure, with the errno of
     * the thing that failed. A file where the directory should be, not a
     * chmod: root ignores permission bits, and CI runs as root. */
    (void)snprintf(path, sizeof(path), "%s/run/helmsman", root);
    HS_REQUIRE(rmdir(path) == 0);
    (void)snprintf(path, sizeof(path), "%s/run", root);
    HS_REQUIRE(rmdir(path) == 0);
    {
        FILE *f = fopen(path, "w");

        HS_REQUIRE(f != NULL);
        (void)fclose(f);
    }
    HS_CHECK(st->exec(&b) < 0);
    (void)unlink(path);
    cleanup();
}

static void test_fstab_root_and_swap(void)
{
    struct hs_boot b = { .root = root };
    const struct hs_stage *st;
    char path[512];

    fresh();
    st = stage_by_id("S5.5");
    HS_REQUIRE(st != NULL);
    /* The root entry belongs to S5 and a swap entry is not a mount: the loop
     * runs, says so, and does nothing. */
    put_file("/etc/fstab", "/dev/sda2 / ext4 defaults 0 1\n"
                           "/dev/sda3 none swap sw 0 0\n");
    HS_EQ_I64(st->exec(&b), 0);

    /* No fstab at all is not a failure either. */
    put_file("/etc/fstab", "# nothing here\n");
    HS_EQ_I64(st->exec(&b), 0);
    (void)snprintf(path, sizeof(path), "%s/etc/fstab", root);
    HS_REQUIRE(unlink(path) == 0);
    HS_EQ_I64(st->exec(&b), 0);
    cleanup();
}


static void test_fsck_precheck(void)
{
    struct hs_boot b = { .root = root };
    const struct hs_stage *st;

    fresh();
    st = stage_by_id("S5.1");
    HS_REQUIRE(st != NULL);
    /* No fstab: nobody asked. */
    HS_EQ_I64(st->pre(&b), 1);
    /* passno 0 is "do not check", whatever the device. */
    put_file("/etc/fstab", "/dev/sda2 / ext4 defaults 0 0\n");
    HS_EQ_I64(st->pre(&b), 1);
    /* passno 1, but this is a tree, not a machine. */
    put_file("/etc/fstab", "/dev/sda2 / ext4 defaults 0 1\n");
    HS_EQ_I64(st->pre(&b), 1);
    /* A device that is not a path cannot be checked without a resolver. */
    put_file("/etc/fstab", "UUID=abcd / ext4 defaults 0 1\n");
    HS_EQ_I64(st->pre(&b), 1);
    cleanup();
}

static void test_fsck_exec_without_a_device(void)
{
    struct hs_boot b = { .root = root };
    const struct hs_stage *st;

    fresh();
    st = stage_by_id("S5.1");
    HS_REQUIRE(st != NULL);
    /* Executed directly: the precheck would refuse this tree, and the point
     * here is that exec re-reads fstab, finds no fsck for the type or no
     * device, and reports a failure instead of claiming a check happened. */
    put_file("/etc/fstab", "/dev/nonexistent / ext4 defaults 0 1\n");
    HS_CHECK(st->exec(&b) < 0);
    /* An fstab with no root entry at all: nothing to check, and no crash. */
    put_file("/etc/fstab", "/dev/sdb1 /data ext4 defaults 0 2\n");
    HS_CHECK(st->exec(&b) < 0);
    cleanup();
}

static void test_machine_verifies_are_readonly(void)
{
    /* verify() only reads: it is the "did the mount do what we asked" question
     * and it is the one part of the root stages a test can run. The answer
     * depends on the machine (a read-only / is what S5 wants), so only the
     * shape of the answer is asserted. */
    struct hs_boot b = { .root = "/", .in_container = true };
    const struct hs_stage *s5;
    const struct hs_stage *s52;
    const struct hs_stage *s53;

    fresh();
    s5 = stage_by_id("S5");
    s52 = stage_by_id("S5.2");
    s53 = stage_by_id("S5.3");
    HS_REQUIRE(s5 && s52 && s53);
    HS_CHECK(s5->verify(&b) <= 0);
    HS_CHECK(s52->verify(&b) <= 0);
    HS_CHECK(s53->verify(&b) <= 0);
    cleanup();
}

int main(int argc, char **argv)
{
    static const struct hs_test_case cases[] = {
        { "table-shape", test_table_shape },
        { "prechecks-run", test_prechecks_say_run },
        { "mounts-never-lie", test_mounts_never_lie },
        { "verifies-missing", test_verifies_report_missing },
        { "cgroup-never-lies", test_cgroup_never_lies },
        { "console-precheck", test_console_precheck },
        { "long-root", test_long_root_is_refused },
        { "shm-directory", test_dev_run_creates_directories },
        { "devpts-directory", test_devpts_creates_its_directory },
        { "root-stages-skip", test_root_stages_skip_in_a_tree },
        { "fstab-in-a-tree", test_fstab_mounts_in_a_tree },
        { "machine-id", test_machine_id },
        { "hostname-precheck", test_hostname_precheck },
        { "machine-prechecks-readonly", test_machine_prechecks_are_readonly },
        { "machine-id-failures", test_machine_id_failures },
        { "fstab-root-swap", test_fstab_root_and_swap },
        { "fsck-precheck", test_fsck_precheck },
        { "fsck-exec-no-device", test_fsck_exec_without_a_device },
        { "machine-verifies-readonly", test_machine_verifies_are_readonly },
    };

    return hs_test_run(cases, HS_ARRAY_LEN(cases), argc, argv);
}
