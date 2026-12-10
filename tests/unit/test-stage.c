/* The stage machine: ordering, skipping, failing, and resuming. The mounts
 * themselves are exercised by tests/integration/early-boot.sh. */
#include "helmsman/boot.h"

#include "framework/hs_test.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static char root[256];
static char trace[64][16];
static size_t ntrace;

static char *rooted(const char *rel, char *buf, size_t cap)
{
    (void)snprintf(buf, cap, "%s%s", root, rel);
    return buf;
}

static void note(const char *what)
{
    if (ntrace < sizeof(trace) / sizeof(trace[0]))
        (void)snprintf(trace[ntrace++], sizeof(trace[0]), "%s", what);
}

static bool traced(const char *what)
{
    size_t i;

    for (i = 0; i < ntrace; i++) {
        if (strcmp(trace[i], what) == 0)
            return true;
    }
    return false;
}

static void fresh(void)
{
    char tmpl[] = "/tmp/hsstageXXXXXX";
    char *p = mkdtemp(tmpl);

    HS_REQUIRE(p != NULL);
    (void)snprintf(root, sizeof(root), "%s", p);
    ntrace = 0;
}

static void cleanup(void)
{
    char cmd[512];

    (void)snprintf(cmd, sizeof(cmd), "rm -rf %s", root);
    if (system(cmd) != 0)
        return;
}

static char *slurp(const char *rel)
{
    char path[512];
    char buf[1024];
    int fd;
    ssize_t got;

    fd = open(rooted(rel, path, sizeof(path)), O_RDONLY);
    if (fd < 0)
        return NULL;
    got = read(fd, buf, sizeof(buf) - 1);
    (void)close(fd);
    if (got < 0)
        return NULL;
    buf[got] = '\0';
    return strdup(buf);
}

/* -- stages used by the cases below --------------------------------------- */

static int p_yes(struct hs_boot *b) { (void)b; note("pre1"); return 0; }
static int p_none(struct hs_boot *b) { (void)b; note("pre1"); return 1; }
static int e_yes(struct hs_boot *b) { (void)b; note("exec1"); return 0; }
static int v_yes(struct hs_boot *b) { (void)b; note("verify1"); return 0; }

static int e_fail(struct hs_boot *b) { (void)b; note("exec1"); return -EIO; }
static int v_fail(struct hs_boot *b) { (void)b; note("verify1"); return -EINVAL; }

static int p2(struct hs_boot *b) { (void)b; note("pre2"); return 0; }
static int e2(struct hs_boot *b) { (void)b; note("exec2"); return 0; }

static void test_runs_in_order(void)
{
    struct hs_boot b = { .root = root };
    char *progress;
    static const struct hs_stage stages[] = {
        { "S0", "one", false, p_yes, e_yes, v_yes },
        { "S1", "two", false, p2, e2, NULL },
    };

    fresh();
    HS_EQ_ERR(hs_boot_run(&b, stages, 2), 0);
    HS_EQ_U64(ntrace, 5);
    HS_EQ_STR(trace[0], "pre1");
    HS_EQ_STR(trace[1], "exec1");
    HS_EQ_STR(trace[2], "verify1");
    HS_EQ_STR(trace[3], "pre2");
    HS_EQ_STR(trace[4], "exec2");

    progress = slurp("/run/helmsman/boot-stage");
    HS_CHECK(progress != NULL);
    HS_EQ_STR(progress, "S0\nS1\n");
    free(progress);
    cleanup();
}

static void test_precheck_skips(void)
{
    struct hs_boot b = { .root = root };
    static const struct hs_stage stages[] = {
        { "S0", "skip", false, p_none, e_yes, v_yes },
    };

    fresh();
    HS_EQ_ERR(hs_boot_run(&b, stages, 1), 0);
    /* pre ran, nothing else did. */
    HS_EQ_U64(ntrace, 1);
    HS_CHECK(!traced("exec1"));
    cleanup();
}

static void test_container_skips(void)
{
    struct hs_boot b = { .root = root, .in_container = true };
    static const struct hs_stage stages[] = {
        { "S5", "host-only", true, p_yes, e_yes, v_yes },
        { "S0", "always", false, p_yes, e_yes, v_yes },
    };

    fresh();
    HS_EQ_ERR(hs_boot_run(&b, stages, 2), 0);
    /* The first stage did not even precheck. */
    HS_EQ_U64(ntrace, 3);
    HS_EQ_STR(trace[0], "pre1");
    cleanup();
}

static void test_exec_failure_stops_and_records(void)
{
    struct hs_boot b = { .root = root };
    char *failure;
    static const struct hs_stage stages[] = {
        { "S1", "proc", false, p_yes, e_fail, v_yes },
        { "S2", "sys", false, p2, e2, NULL },
    };

    fresh();
    HS_EQ_ERR(hs_boot_run(&b, stages, 2), 1);
    HS_EQ_STR(b.failure.stage, "S1");
    HS_EQ_I64(b.failure.error, EIO);
    /* The stage after the failure never started. */
    HS_CHECK(!traced("pre2"));

    failure = slurp("/run/helmsman/boot-failure.log");
    HS_CHECK(failure == NULL); /* recorded only when asked */
    HS_EQ_ERR(hs_boot_record_failure(&b), 0);
    failure = slurp("/run/helmsman/boot-failure.log");
    HS_CHECK(failure != NULL);
    HS_CHECK(strstr(failure, "S1") != NULL);
    HS_CHECK(strstr(failure, "errno 5") != NULL);
    free(failure);

    /* A failed stage is not recorded as done. */
    failure = slurp("/run/helmsman/boot-stage");
    HS_CHECK(failure == NULL || strstr(failure, "S1") == NULL);
    free(failure);
    cleanup();
}

static void test_verify_failure(void)
{
    struct hs_boot b = { .root = root };
    static const struct hs_stage stages[] = {
        { "S2", "sys", false, p_yes, e_yes, v_fail },
    };

    fresh();
    HS_EQ_ERR(hs_boot_run(&b, stages, 1), 1);
    HS_EQ_STR(b.failure.stage, "S2");
    HS_EQ_I64(b.failure.error, EINVAL);
    cleanup();
}

static void test_resume_skips_done(void)
{
    struct hs_boot b = { .root = root };
    static const struct hs_stage stages[] = {
        { "S0", "one", false, p_yes, e_yes, v_yes },
        { "S1", "two", false, p2, e2, NULL },
    };

    fresh();
    HS_EQ_ERR(hs_boot_run(&b, stages, 1), 0);
    HS_EQ_U64(ntrace, 3);
    /* Second run of the same table: S0 is already on the list. */
    ntrace = 0;
    HS_EQ_ERR(hs_boot_run(&b, stages, 2), 0);
    HS_EQ_U64(ntrace, 2);
    HS_EQ_STR(trace[0], "pre2");
    cleanup();
}

static void test_ids_compare_whole_lines(void)
{
    struct hs_boot b = { .root = root };
    static const struct hs_stage first[] = {
        { "S5", "fstab", false, p_yes, e_yes, v_yes },
    };
    static const struct hs_stage second[] = {
        { "S5.1", "fsck", false, p_yes, e_yes, v_yes },
    };

    fresh();
    HS_EQ_ERR(hs_boot_run(&b, first, 1), 0);
    ntrace = 0;
    /* "S5" on the list must not make "S5.1" look done. */
    HS_EQ_ERR(hs_boot_run(&b, second, 1), 0);
    HS_EQ_U64(ntrace, 3);
    cleanup();
}

int main(int argc, char **argv)
{
    static const struct hs_test_case cases[] = {
        { "runs-in-order", test_runs_in_order },
        { "precheck-skips", test_precheck_skips },
        { "container-skips", test_container_skips },
        { "exec-failure", test_exec_failure_stops_and_records },
        { "verify-failure", test_verify_failure },
        { "resume", test_resume_skips_done },
        { "whole-line-ids", test_ids_compare_whole_lines },
    };

    return hs_test_run(cases, HS_ARRAY_LEN(cases), argc, argv);
}
