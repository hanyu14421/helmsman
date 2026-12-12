/*
 * The scope: a cgroup directory read as a list of processes, and written to as
 * one act.
 *
 * Every case here runs against a directory the test makes, because the parsing
 * and the arithmetic are the part with judgement in them, and a real cgroup on
 * a developer machine belongs to that machine. The kernel's own files
 * (cgroup.procs, cgroup.events, cgroup.kill) are text in and text out, so a
 * temp directory is a faithful stand-in for all of it.
 */
#include "helmsman/boot.h"
#include "helmsman/scope.h"

#include "framework/hs_test.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <sys/stat.h>

static void write_file(const char *path, const char *text)
{
    FILE *f = fopen(path, "w");

    if (!f) {
        HS_CHECK(!"could not write a fixture");
        return;
    }
    (void)fputs(text, f);
    (void)fclose(f);
}

static void join(char *buf, size_t cap, const char *dir, const char *name)
{
    (void)snprintf(buf, cap, "%s/%s", dir, name);
}

/* A directory with a cgroup.procs in it; `kill` and `events` are optional. */
static bool make_scope(char *dir, size_t cap, const char *procs,
                       const char *events, bool with_kill)
{
    char path[512];

    (void)snprintf(dir, cap, "/tmp/hs-scope-XXXXXX");
    if (!mkdtemp(dir))
        return false;
    if (procs) {
        join(path, sizeof(path), dir, "cgroup.procs");
        write_file(path, procs);
    }
    if (events) {
        join(path, sizeof(path), dir, "cgroup.events");
        write_file(path, events);
    }
    if (with_kill) {
        join(path, sizeof(path), dir, "cgroup.kill");
        write_file(path, "0\n");
    }
    return true;
}

static void drop_scope(const char *dir)
{
    char cmd[600];

    (void)snprintf(cmd, sizeof(cmd), "rm -rf '%s'", dir);
    if (system(cmd) != 0)
        HS_CHECK(!"could not remove the fixture");
}

static void test_open(void)
{
    struct hs_scope sc;
    char dir[256];

    /* Nothing there: the answer a container without delegation gives, and it is
     * not an error -- it is "no scope". */
    HS_EQ_I64(hs_scope_open(&sc, "/nonexistent/hs-scope"), 0);

    HS_REQUIRE(make_scope(dir, sizeof(dir), "1\n", NULL, false));
    HS_EQ_I64(hs_scope_open(&sc, dir), 1);
    /* The kernel knows cgroup.kill from 5.14; without the file the escalation
     * has to be the old one. */
    HS_CHECK(!sc.have_kill);
    drop_scope(dir);

    HS_REQUIRE(make_scope(dir, sizeof(dir), "1\n", NULL, true));
    HS_EQ_I64(hs_scope_open(&sc, dir), 1);
    HS_CHECK(sc.have_kill);
    drop_scope(dir);

    HS_EQ_I64(hs_scope_open(NULL, "/tmp"), -EINVAL);
    HS_EQ_I64(hs_scope_open(&sc, NULL), -EINVAL);
}

static void test_pids(void)
{
    struct hs_scope sc;
    char dir[256];
    pid_t *pids = NULL;
    size_t n = 0;
    char text[128];
    /* Nothing here may be a pid this process actually is: on a machine where
     * the test runs as that pid, the line meant to survive is the line that
     * gets dropped, and a correct parser looks broken. Arch and its container
     * made that mistake twice (4242, then 1000): derive from getpid() instead
     * of picking a literal that only looks unlikely. */
    long self = (long)getpid();
    long other = self + 7;

    /* init and this process are not leftovers; a line that is not a number is
     * not a pid. Everything else is taken at face value. */
    (void)snprintf(text, sizeof(text), "1\n%ld\n%ld\n\nself\n-7\n4243x\n",
                   other, (long)getpid());
    HS_REQUIRE(make_scope(dir, sizeof(dir), text, NULL, false));
    HS_REQUIRE(hs_scope_open(&sc, dir) == 1);
    HS_EQ_I64(hs_scope_pids(&sc, &pids, &n), 0);
    HS_EQ_U64(n, 1);
    HS_CHECK(pids && pids[0] == other);
    free(pids);

    /* More pids than the first allocation, to walk the growth path. */
    {
        char many[900] = "";
        size_t i;

        long base = self + 1000;

        for (i = 0; i < 100; i++) {
            char line[16];

            (void)snprintf(line, sizeof(line), "%ld\n", base + (long)i);
            (void)strncat(many, line, sizeof(many) - strlen(many) - 1);
        }
        drop_scope(dir);
        HS_REQUIRE(make_scope(dir, sizeof(dir), many, NULL, false));
        HS_REQUIRE(hs_scope_open(&sc, dir) == 1);
        pids = NULL;
        n = 0;
        HS_EQ_I64(hs_scope_pids(&sc, &pids, &n), 0);
        HS_EQ_U64(n, 100);
        HS_CHECK(pids && pids[0] == base && pids[99] == base + 99);
        free(pids);
    }
    drop_scope(dir);

    /* No file is an error, not an empty list: "nobody is left" and "I could not
     * look" are different answers, and the shutdown acts on the difference. */
    HS_REQUIRE(make_scope(dir, sizeof(dir), NULL, NULL, false));
    HS_REQUIRE(hs_scope_open(&sc, dir) == 0);
    HS_EQ_I64(hs_scope_pids(&sc, &pids, &n), -ENOENT);
    drop_scope(dir);
    HS_EQ_I64(hs_scope_pids(NULL, &pids, &n), -EINVAL);
}

static void test_events(void)
{
    static const char *const empty[] = { "populated 0\nfrozen 0\n",
                                        "frozen 0\npopulated 0",
                                        "populated 0" };
    static const char *const full[] = { "populated 1\nfrozen 0\n",
                                       "frozen 1\npopulated 1\n",
                                       "populated\n",
                                       "not populated 0\n",
                                       "" };
    struct hs_scope sc;
    char dir[256];
    size_t i;

    for (i = 0; i < HS_ARRAY_LEN(empty); i++) {
        HS_CHECK(hs_scope_events_empty(empty[i]));
        HS_REQUIRE(make_scope(dir, sizeof(dir), "1\n", empty[i], false));
        HS_REQUIRE(hs_scope_open(&sc, dir) == 1);
        HS_CHECK(hs_scope_empty(&sc));
        drop_scope(dir);
    }
    for (i = 0; i < HS_ARRAY_LEN(full); i++) {
        HS_CHECK(!hs_scope_events_empty(full[i]));
        HS_REQUIRE(make_scope(dir, sizeof(dir), "1\n", full[i], false));
        HS_REQUIRE(hs_scope_open(&sc, dir) == 1);
        HS_CHECK(!hs_scope_empty(&sc));
        drop_scope(dir);
    }
    /* No file at all is "not empty": the caller must not read "could not ask"
     * as "nothing left". */
    HS_REQUIRE(make_scope(dir, sizeof(dir), "1\n", NULL, false));
    HS_REQUIRE(hs_scope_open(&sc, dir) == 1);
    HS_CHECK(!hs_scope_empty(&sc));
    drop_scope(dir);
    HS_CHECK(!hs_scope_events_empty(NULL));
    HS_CHECK(!hs_scope_empty(NULL));
}

static void test_leave_and_kill(void)
{
    struct hs_scope sc;
    char root[256];
    char dir[320];
    char path[400];
    char *text;
    size_t len = 0;
    char me[32];

    /* The scope is a child of a directory that plays the parent cgroup; leaving
     * means this process appearing in the parent's cgroup.procs. */
    (void)snprintf(root, sizeof(root), "/tmp/hs-scope-XXXXXX");
    HS_REQUIRE(mkdtemp(root) != NULL);
    (void)snprintf(dir, sizeof(dir), "%s/scope", root);
    HS_REQUIRE(mkdir(dir, 0755) == 0);
    /* A real cgroup always has these; the fixture has to as well, because the
     * kernel files are written to and never created. */
    join(path, sizeof(path), root, "cgroup.procs");
    write_file(path, "1\n");
    join(path, sizeof(path), dir, "cgroup.procs");
    write_file(path, "1\n");
    join(path, sizeof(path), dir, "cgroup.kill");
    write_file(path, "0\n");
    HS_REQUIRE(hs_scope_open(&sc, dir) == 1);

    HS_EQ_I64(hs_scope_leave(&sc), 0);
    join(path, sizeof(path), root, "cgroup.procs");
    text = NULL;
    {
        FILE *f = fopen(path, "r");

        HS_REQUIRE(f != NULL);
        {
            char buf[128];
            size_t got = fread(buf, 1, sizeof(buf) - 1, f);

            buf[got] = '\0';
            (void)snprintf(me, sizeof(me), "%ld", (long)getpid());
            HS_CHECK(strstr(buf, me) != NULL);
        }
        (void)fclose(f);
    }
    (void)text;
    (void)len;

    HS_EQ_I64(hs_scope_kill(&sc), 0);
    join(path, sizeof(path), dir, "cgroup.kill");
    {
        FILE *f = fopen(path, "r");

        HS_REQUIRE(f != NULL);
        {
            char buf[16];
            size_t got = fread(buf, 1, sizeof(buf) - 1, f);

            buf[got] = '\0';
            HS_EQ_STR(buf, "1\n");
        }
        (void)fclose(f);
    }
    drop_scope(root);

    /* An old kernel has no cgroup.kill: the call says so instead of pretending
     * to have ended anything. */
    HS_REQUIRE(make_scope(dir, sizeof(dir), "1\n", NULL, false));
    HS_REQUIRE(hs_scope_open(&sc, dir) == 1);
    HS_EQ_I64(hs_scope_kill(&sc), -EOPNOTSUPP);
    drop_scope(dir);

    /* Leaving from a directory that has no parent to leave to is refused
     * rather than guessed at. */
    HS_EQ_I64(hs_scope_leave(NULL), -EINVAL);
}

static void test_create(void)
{
    struct hs_scope sc;
    char root[256];
    char dir[320];
    char path[400];
    char me[32];

    (void)snprintf(root, sizeof(root), "/tmp/hs-scope-XXXXXX");
    HS_REQUIRE(mkdtemp(root) != NULL);
    (void)snprintf(dir, sizeof(dir), "%s/fresh", root);
    /* The kernel makes cgroup.procs when the directory appears; mkdir is faked
     * here, so the fixture makes it. */
    HS_REQUIRE(mkdir(dir, 0755) == 0);
    join(path, sizeof(path), dir, "cgroup.procs");
    write_file(path, "");
    HS_EQ_I64(hs_scope_create(&sc, dir), 0);
    /* Creating it is joining it: the point is that this process is in there
     * before anything is forked. */
    join(path, sizeof(path), dir, "cgroup.procs");
    {
        FILE *f = fopen(path, "r");

        HS_REQUIRE(f != NULL);
        {
            char buf[128];
            size_t got = fread(buf, 1, sizeof(buf) - 1, f);

            buf[got] = '\0';
            (void)snprintf(me, sizeof(me), "%ld", (long)getpid());
            HS_CHECK(strstr(buf, me) != NULL);
        }
        (void)fclose(f);
    }
    /* A second call finds its own directory and is happy with it. */
    HS_EQ_I64(hs_scope_create(&sc, dir), 0);
    drop_scope(root);
    HS_EQ_I64(hs_scope_create(NULL, "/tmp"), -EINVAL);
}

/* The stage, called directly: a real boot reaches it only as PID 1, where the
 * only thing worth checking is that it never fails a boot. The test tree is
 * enough to prove the paths it builds and the degradation it promises. */
static void test_stage(void)
{
    const struct hs_stage *stages;
    const struct hs_stage *s54 = NULL;
    struct hs_boot b = { NULL, false, { "", 0, "" } };
    char dir[] = "/tmp/hs-scope-stage-XXXXXX";
    char path[400];
    size_t n = 0;
    size_t i;

    stages = hs_boot_stages(&n);
    for (i = 0; i < n; i++) {
        if (strcmp(stages[i].id, "S5.4") == 0)
            s54 = &stages[i];
    }
    HS_REQUIRE(s54 != NULL);
    HS_EQ_STR(s54->name, "scope");
    /* A test tree is not the machine: the stage skips itself rather than
     * putting this process into some directory under /tmp for real. */
    b.root = "/tmp";
    HS_EQ_I64(s54->pre(&b), 1);

    /* Called anyway, it builds its directory under the root and joins it;
     * verify then finds us there. */
    HS_REQUIRE(mkdtemp(dir) != NULL);
    b.root = dir;
    (void)snprintf(path, sizeof(path), "%s/sys", dir);
    HS_REQUIRE(mkdir(path, 0755) == 0);
    (void)snprintf(path, sizeof(path), "%s/sys/fs", dir);
    HS_REQUIRE(mkdir(path, 0755) == 0);
    (void)snprintf(path, sizeof(path), "%s/sys/fs/cgroup", dir);
    HS_REQUIRE(mkdir(path, 0755) == 0);
    /* The kernel creates these when a cgroup directory appears; the fixture
     * has to, and a missing one is exactly the degradation being tested. */
    (void)snprintf(path, sizeof(path), "%s/sys/fs/cgroup/helmsman.scope", dir);
    HS_REQUIRE(mkdir(path, 0755) == 0);
    (void)snprintf(path, sizeof(path),
                   "%s/sys/fs/cgroup/helmsman.scope/cgroup.procs", dir);
    write_file(path, "");
    /* Read-only: the stage must log and return 0, never fail the boot. */
    HS_EQ_I64(s54->exec(&b), 0);
    HS_EQ_I64(s54->verify(&b), 0);

    /* Without the directory hierarchy the error is reported, not fatal. */
    b.root = "/nonexistent/hs-stage";
    HS_EQ_I64(s54->exec(&b), 0);
    drop_scope(dir);
}

/* The refusals: every one of them is a case where the kernel file is not the
 * shape we expect, and none of them may be mistaken for "the scope is empty"
 * (which would let a shutdown leave processes behind) or for success. */
static void test_edges(void)
{
    char root[] = "/tmp/hs-scope-edge-XXXXXX";
    char dir[400];
    char path[500];
    char file[400];
    struct hs_scope sc;
    pid_t *pids = NULL;
    size_t n = 0;
    char long_dir[HS_SCOPE_PATH_MAX];

    /* create under a parent that does not exist: the mkdir is what fails, and
     * the errno is passed through instead of being turned into "no scope". */
    HS_EQ_I64(hs_scope_create(&sc, "/nonexistent/hs-scope/scope"), -ENOENT);
    HS_REQUIRE(mkdtemp(root) != NULL);
    /* The parent cgroup always has a cgroup.procs; leaving is a write there. */
    join(path, sizeof(path), root, "cgroup.procs");
    write_file(path, "1\n");
    (void)snprintf(dir, sizeof(dir), "%s/scope", root);
    HS_REQUIRE(mkdir(dir, 0755) == 0);
    /* create on top of a regular file: the directory cannot be opened, and
     * "there is no cgroup.procs under it" must not read as a live scope. */
    (void)snprintf(file, sizeof(file), "%s/not-a-dir", root);
    write_file(file, "x\n");
    HS_EQ_I64(hs_scope_create(&sc, file), -ENOENT);

    /* leave() has nowhere to go when the directory is at the top: "/scope"
     * would leave "", and "scope" has no parent at all. */
    (void)memset(&sc, 0, sizeof(sc));
    (void)snprintf(sc.dir, sizeof(sc.dir), "/scope");
    HS_EQ_I64(hs_scope_leave(&sc), -EINVAL);
    (void)snprintf(sc.dir, sizeof(sc.dir), "scope");
    HS_EQ_I64(hs_scope_leave(&sc), -EINVAL);
    /* A trailing slash run is trimmed before the parent is taken: "<root>//"
     * leaves "<root>", not "". */
    (void)snprintf(sc.dir, sizeof(sc.dir), "%s//", root);
    HS_EQ_I64(hs_scope_leave(&sc), 0);

    (void)memset(long_dir, 'a', sizeof(long_dir) - 1);
    long_dir[sizeof(long_dir) - 1] = '\0';
    /* join against a directory whose path overflows the buffer. */
    (void)memset(&sc, 0, sizeof(sc));
    (void)snprintf(sc.dir, sizeof(sc.dir), "%s", long_dir);
    HS_EQ_I64(hs_scope_join(&sc), -ENAMETOOLONG);
    HS_CHECK(!hs_scope_empty(&sc));

    /* events: only "populated 0" (with a newline or at the end) is empty. */
    HS_CHECK(!hs_scope_events_empty(NULL));
    HS_CHECK(!hs_scope_events_empty(""));
    HS_CHECK(!hs_scope_events_empty("populated 1\n"));
    HS_CHECK(!hs_scope_events_empty("populated 00\n"));
    HS_CHECK(!hs_scope_events_empty("populated"));
    HS_CHECK(!hs_scope_events_empty("populated 0x\n"));
    HS_CHECK(hs_scope_events_empty("frozen 0\npopulated 0"));
    HS_CHECK(hs_scope_events_empty("populated 0\n"));

    /* An events file that is not there, or not readable, is "not empty":
     * the scope is only empty when the kernel says so. */
    join(path, sizeof(path), dir, "cgroup.procs");
    write_file(path, "1\n");
    HS_REQUIRE(hs_scope_open(&sc, dir) == 1);
    HS_CHECK(!hs_scope_empty(&sc));
    join(path, sizeof(path), dir, "cgroup.events");
    write_file(path, "populated 0\n");
    HS_REQUIRE(chmod(path, 0000) == 0);
    /* Root reads it anyway, so this half only means something to the rest of
     * us. The shape test below is the one that holds inside a CI container. */
    if (geteuid() != 0)
        HS_CHECK(!hs_scope_empty(&sc));
    HS_REQUIRE(unlink(path) == 0);
    HS_REQUIRE(mkdir(path, 0755) == 0);
    /* cgroup.events that is not a file at all: unreadable for root too, and
     * "we could not read it" must never read as "the extent is empty". */
    HS_CHECK(!hs_scope_empty(&sc));
    HS_REQUIRE(rmdir(path) == 0);
    write_file(path, "populated 0\n");
    HS_CHECK(hs_scope_empty(&sc));

    /* And a readable list is a list, not an error. */
    HS_EQ_I64(hs_scope_pids(&sc, &pids, &n), 0);
    HS_EQ_U64(n, 0); /* "1" is pid 1, which is never ours to end */
    free(pids);
    drop_scope(root);
}

static void test_bad_paths(void)
{
    struct hs_scope sc;
    char long_dir[HS_SCOPE_PATH_MAX];
    pid_t *pids = NULL;
    size_t n = 0;

    (void)memset(long_dir, 'a', sizeof(long_dir) - 1);
    long_dir[sizeof(long_dir) - 1] = '\0';
    HS_EQ_I64(hs_scope_open(&sc, long_dir), -ENAMETOOLONG);
    HS_EQ_I64(hs_scope_pids(&sc, &pids, &n), -ENAMETOOLONG);
    HS_CHECK(!hs_scope_empty(NULL));
}

static const struct hs_test_case cases[] = {
    { "open", test_open },
    { "pids", test_pids },
    { "events", test_events },
    { "leave_and_kill", test_leave_and_kill },
    { "create", test_create },
    { "stage", test_stage },
    { "edges", test_edges },
    { "bad_paths", test_bad_paths },
};

int main(int argc, char **argv)
{
    return hs_test_run(cases, HS_ARRAY_LEN(cases), argc, argv);
}
