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
        { "S0", "one", false, false, p_yes, e_yes, v_yes },
        { "S1", "two", false, false, p2, e2, NULL },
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
        { "S0", "skip", false, false, p_none, e_yes, v_yes },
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
        { "S5", "host-only", true, false, p_yes, e_yes, v_yes },
        { "S0", "always", false, false, p_yes, e_yes, v_yes },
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
        { "S1", "proc", false, false, p_yes, e_fail, v_yes },
        { "S2", "sys", false, false, p2, e2, NULL },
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
        { "S2", "sys", false, false, p_yes, e_yes, v_fail },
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
        { "S0", "one", false, false, p_yes, e_yes, v_yes },
        { "S1", "two", false, false, p2, e2, NULL },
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
        { "S5", "fstab", false, false, p_yes, e_yes, v_yes },
    };
    static const struct hs_stage second[] = {
        { "S5.1", "fsck", false, false, p_yes, e_yes, v_yes },
    };

    fresh();
    HS_EQ_ERR(hs_boot_run(&b, first, 1), 0);
    ntrace = 0;
    /* "S5" on the list must not make "S5.1" look done. */
    HS_EQ_ERR(hs_boot_run(&b, second, 1), 0);
    HS_EQ_U64(ntrace, 3);
    cleanup();
}

/* -- deferral ------------------------------------------------------------- */

/* A stage whose precondition cannot hold yet is not "done": it is retried at
 * the end, when the stage that made it possible has run. S0 needs S3's
 * devtmpfs, which is exactly this shape. */
static int p_later_first_time(struct hs_boot *b)
{
    (void)b;
    note("pre1");
    return traced("exec3") ? 0 : 2;
}

static int e_early(struct hs_boot *b) { (void)b; note("exec3"); return 0; }

static void test_deferred_stage_is_retried(void)
{
    struct hs_boot b = { .root = root };
    char *progress;
    static const struct hs_stage stages[] = {
        { "S0", "console", false, false, p_later_first_time, e_yes, v_yes },
        { "S3", "dev", false, false, p_yes, e_early, NULL },
    };

    fresh();
    HS_EQ_ERR(hs_boot_run(&b, stages, 2), 0);
    /* S0 pre (defer) -> S3 pre/exec -> S0 pre again, exec, verify. */
    HS_EQ_U64(ntrace, 6);
    HS_EQ_STR(trace[0], "pre1"); /* S0, deferred */
    HS_EQ_STR(trace[1], "pre1"); /* S3 */
    HS_EQ_STR(trace[2], "exec3");
    HS_EQ_STR(trace[3], "pre1"); /* S0 again */
    HS_EQ_STR(trace[4], "exec1");
    HS_EQ_STR(trace[5], "verify1");

    progress = slurp("/run/helmsman/boot-stage");
    HS_CHECK(progress != NULL);
    /* Recorded after the success, and in the order they were completed. */
    HS_EQ_STR(progress, "S3\nS0\n");
    free(progress);
    cleanup();
}

/* Still impossible on the second pass: logged, and deliberately absent from
 * the progress file so the next boot tries again. */
static int p_never(struct hs_boot *b) { (void)b; note("pre1"); return 2; }

static void test_deferred_forever_is_not_recorded(void)
{
    struct hs_boot b = { .root = root };
    static const struct hs_stage stages[] = {
        { "S0", "console", false, false, p_never, e_yes, v_yes },
    };

    fresh();
    HS_EQ_ERR(hs_boot_run(&b, stages, 1), 0);
    HS_EQ_U64(ntrace, 2); /* prechecked twice, never executed */
    HS_CHECK(!traced("exec1"));
    HS_CHECK(slurp("/run/helmsman/boot-stage") == NULL);
    cleanup();
}

/* -- progress across the /run mount --------------------------------------- */

/* S4 mounts tmpfs over /run, which hides the file the record lives in. The
 * exec below does the hiding the same way: it empties the directory. */
static int e_replaces_run(struct hs_boot *b)
{
    char cmd[1200];
    char dir[512];

    note("exec1");
    (void)snprintf(dir, sizeof(dir), "%s/run", b->root);
    (void)snprintf(cmd, sizeof(cmd), "rm -rf %s/run; mkdir -p %s/run", dir, dir);
    if (system(cmd) != 0)
        return -EIO;
    return 0;
}

static void test_progress_survives_the_run_mount(void)
{
    struct hs_boot b = { .root = root };
    char *progress;
    static const struct hs_stage stages[] = {
        { "S1", "proc", false, false, p_yes, e_early, NULL },
        { "S4", "run", false, true, p_yes, e_replaces_run, NULL },
    };

    fresh();
    HS_EQ_ERR(hs_boot_run(&b, stages, 2), 0);
    progress = slurp("/run/helmsman/boot-stage");
    HS_CHECK(progress != NULL);
    /* S1 was written before the mount, S4 after it: both have to be there, or
     * the next boot repeats S1. */
    HS_EQ_STR(progress, "S1\nS4\n");
    free(progress);
    cleanup();
}

/* The record is not restored when the stage fails: the mount did not happen,
 * so the old file is still the truth, and the stage must not be recorded. */
static void test_failed_mount_leaves_progress_alone(void)
{
    struct hs_boot b = { .root = root };
    char *progress;
    static const struct hs_stage stages[] = {
        { "S1", "proc", false, false, p_yes, e_early, NULL },
        { "S4", "run", false, true, p_yes, e_fail, NULL },
    };

    fresh();
    HS_EQ_ERR(hs_boot_run(&b, stages, 2), 1);
    progress = slurp("/run/helmsman/boot-stage");
    HS_CHECK(progress != NULL);
    HS_EQ_STR(progress, "S1\n");
    free(progress);
    cleanup();
}

/* Eleven stages that all defer on the first pass: the retry list has to be the
 * size of the table, not a fixed guess. Eight was the guess, and the ninth
 * stage was dropped with only a log line. */
static size_t pre_calls;

static int p_first_pass(struct hs_boot *b)
{
    (void)b;
    pre_calls++;
    if (pre_calls <= 11) {
        note("defer");
        return 2;
    }
    return 0;
}

static int e_any(struct hs_boot *b) { (void)b; note("exec"); return 0; }

static void test_deferred_list_follows_the_table(void)
{
    struct hs_boot b = { .root = root };
    char *progress;
    static const struct hs_stage stages[] = {
        { "A1", "one", false, false, p_first_pass, e_any, NULL },
        { "A2", "two", false, false, p_first_pass, e_any, NULL },
        { "A3", "three", false, false, p_first_pass, e_any, NULL },
        { "A4", "four", false, false, p_first_pass, e_any, NULL },
        { "A5", "five", false, false, p_first_pass, e_any, NULL },
        { "A6", "six", false, false, p_first_pass, e_any, NULL },
        { "A7", "seven", false, false, p_first_pass, e_any, NULL },
        { "A8", "eight", false, false, p_first_pass, e_any, NULL },
        { "A9", "nine", false, false, p_first_pass, e_any, NULL },
        { "A10", "ten", false, false, p_first_pass, e_any, NULL },
        { "A11", "eleven", false, false, p_first_pass, e_any, NULL },
    };

    fresh();
    pre_calls = 0;
    HS_EQ_ERR(hs_boot_run(&b, stages, HS_ARRAY_LEN(stages)), 0);
    /* Eleven defers, then eleven execs: nothing was dropped on the way. */
    HS_EQ_U64(ntrace, HS_ARRAY_LEN(stages) * 2);
    progress = slurp("/run/helmsman/boot-stage");
    HS_CHECK(progress != NULL);
    /* Every stage is recorded, in the order the second pass completed them. */
    HS_EQ_STR(progress, "A1\nA2\nA3\nA4\nA5\nA6\nA7\nA8\nA9\nA10\nA11\n");
    free(progress);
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
        { "deferred-retried", test_deferred_stage_is_retried },
        { "deferred-forever", test_deferred_forever_is_not_recorded },
        { "deferred-list-follows-the-table", test_deferred_list_follows_the_table },
        { "progress-across-run", test_progress_survives_the_run_mount },
        { "failed-mount-keeps-progress", test_failed_mount_leaves_progress_alone },
    };

    return hs_test_run(cases, HS_ARRAY_LEN(cases), argc, argv);
}
