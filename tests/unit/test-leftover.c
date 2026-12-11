/*
 * Leftover processes at the end of a boot: SIGTERM, a bounded grace period,
 * SIGKILL, and a report that says who is still there.
 *
 * The process table is faked, because a test that signals the machine it runs
 * on is a test nobody can run twice. The real half of the module is therefore
 * checked one operation at a time: the /proc listing, the liveness question and
 * the wait. `hs_leftover_end_rest()` itself is never called from a developer
 * machine -- it ends every process the machine has, which is exactly its job as
 * pid 1 and exactly what a test runner must not do.
 */
#include "helmsman/leftover.h"

#include "framework/hs_test.h"

#include <errno.h>
#include <signal.h>
#include <stdlib.h>

#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define FAKE_MAX 8

struct fake_proc {
    pid_t pid;
    bool term_kills;
    bool kill_kills;
    bool alive;
    bool refuse; /* EPERM: not ours to end */
    int terms;
    int kills;
};

struct fake_table {
    struct fake_proc procs[FAKE_MAX];
    size_t n;
    unsigned waited_ms;
    unsigned waits;
    unsigned reaps;
    /* Set when the table plays a cgroup: the reap is the kernel having ended
     * the subtree and the children having been collected, so the fixture is
     * emptied at that point. */
    const char *scope_dir;
};

static int fake_list(pid_t **pids, size_t *n, void *user)
{
    struct fake_table *t = user;
    pid_t *v = calloc(t->n ? t->n : 1, sizeof(*v));
    size_t i;

    if (!v)
        return -ENOMEM;
    for (i = 0; i < t->n; i++)
        v[i] = t->procs[i].pid;
    *pids = v;
    *n = t->n;
    return 0;
}

static struct fake_proc *fake_find(struct fake_table *t, pid_t pid)
{
    size_t i;

    for (i = 0; i < t->n; i++) {
        if (t->procs[i].pid == pid)
            return &t->procs[i];
    }
    return NULL;
}

static int fake_send(pid_t pid, int sig, void *user)
{
    struct fake_table *t = user;
    struct fake_proc *p = fake_find(t, pid);

    if (!p || !p->alive)
        return -ESRCH;
    if (sig == SIGTERM) {
        p->terms++; /* attempts, not deliveries: a refusal is an attempt */
        if (p->refuse)
            return -EPERM;
        if (p->term_kills)
            p->alive = false;
        return 0;
    }
    if (sig == SIGKILL) {
        p->kills++;
        if (p->refuse)
            return -EPERM;
        if (p->kill_kills)
            p->alive = false;
        return 0;
    }
    return -EINVAL;
}

static bool fake_alive(pid_t pid, void *user)
{
    struct fake_table *t = user;
    struct fake_proc *p = fake_find(t, pid);

    return p && p->alive;
}

static void fake_wait(unsigned ms, void *user)
{
    struct fake_table *t = user;

    t->waited_ms += ms;
    t->waits++;
}

static void fake_reap(void *user)
{
    struct fake_table *t = user;

    t->reaps++;
    if (!t->scope_dir)
        return;
    {
        char path[400];
        FILE *f;

        (void)snprintf(path, sizeof(path), "%s/cgroup.procs", t->scope_dir);
        f = fopen(path, "w");
        if (f)
            (void)fclose(f);
        (void)snprintf(path, sizeof(path), "%s/cgroup.events", t->scope_dir);
        f = fopen(path, "w");
        if (f) {
            (void)fputs("populated 0\nfrozen 0\n", f);
            (void)fclose(f);
        }
    }
}

static const struct hs_leftover_ops fake_ops = {
    fake_list, fake_send, fake_alive, fake_wait, fake_reap,
};

static void put(struct fake_table *t, pid_t pid, bool term_kills,
                bool kill_kills)
{
    struct fake_proc *p;

    HS_REQUIRE(t->n < FAKE_MAX);
    p = &t->procs[t->n++];
    (void)memset(p, 0, sizeof(*p));
    p->pid = pid;
    p->term_kills = term_kills;
    p->kill_kills = kill_kills;
    p->alive = true;
}

/* The ordinary case: everything leaves when asked, and nothing is killed. */
static void test_all_term(void)
{
    struct fake_table t;
    struct hs_leftover_report rep;

    (void)memset(&t, 0, sizeof(t));
    put(&t, 101, true, true);
    put(&t, 102, true, true);
    HS_EQ_I64(hs_leftover_end(&fake_ops, &t, 3000, 2000, &rep), 0);
    HS_EQ_U64(rep.found, 2);
    HS_EQ_U64(rep.termed, 2);
    HS_EQ_U64(rep.killed, 0);
    HS_EQ_U64(rep.survived, 0);
    HS_EQ_I64(fake_find(&t, 101)->kills, 0);
    /* One grace period, spent waiting, not a fixed sleep per process. */
    HS_CHECK(t.waited_ms <= 3000);
    HS_CHECK(t.waits > 0);
}

/* One process ignores SIGTERM: it gets SIGKILL, and only it does. */
static void test_escalation(void)
{
    struct fake_table t;
    struct hs_leftover_report rep;

    (void)memset(&t, 0, sizeof(t));
    put(&t, 201, true, true);
    put(&t, 202, false, true);
    HS_EQ_I64(hs_leftover_end(&fake_ops, &t, 500, 500, &rep), 0);
    HS_EQ_U64(rep.found, 2);
    HS_EQ_U64(rep.termed, 2);
    HS_EQ_U64(rep.killed, 1);
    HS_EQ_U64(rep.survived, 0);
    HS_EQ_I64(fake_find(&t, 202)->kills, 1);
    HS_EQ_I64(fake_find(&t, 201)->kills, 0);
    /* The grace period is real: SIGKILL is not sent before it runs out. */
    HS_CHECK(t.waited_ms >= 500);
}

/* The grace period is a budget, not a step count: a 250 ms grace walked in
 * 100 ms steps ends after three waits, the last one short, not after three
 * hundred-millisecond ones. */
static void test_grace_is_a_budget(void)
{
    struct fake_table t;
    struct hs_leftover_report rep;

    (void)memset(&t, 0, sizeof(t));
    put(&t, 401, false, true);
    HS_EQ_I64(hs_leftover_end(&fake_ops, &t, 250, 50, &rep), 0);
    HS_EQ_U64(rep.killed, 1);
    /* 250 of grace plus one 50 ms wait for the kill to be noticed. */
    HS_EQ_U64(t.waited_ms, 300);
    HS_EQ_U64(t.waits, 4);
}

/* A refused signal is not a departure. EPERM means the process is still
 * there and not ours to end: dropping it would let the escalation skip it and
 * the report claim the machine has nothing left running. */
static void test_refused_is_not_gone(void)
{
    struct fake_table t;
    struct hs_leftover_report rep;
    struct fake_proc *p;

    (void)memset(&t, 0, sizeof(t));
    put(&t, 501, true, true);
    put(&t, 502, false, false);
    p = fake_find(&t, 502);
    p->refuse = true;
    HS_EQ_I64(hs_leftover_end(&fake_ops, &t, 100, 100, &rep), 0);
    HS_EQ_U64(rep.found, 2);
    HS_EQ_U64(rep.termed, 1);
    HS_EQ_U64(rep.refused, 1);
    HS_EQ_U64(rep.killed, 0);
    /* Still running, and said so. */
    HS_EQ_U64(rep.survived, 1);
    HS_CHECK(p->alive);
    /* Both signals were attempted: it was not written off after the first. */
    HS_EQ_I64(p->terms, 1);
    HS_EQ_I64(p->kills, 1);
}

/* A process that survives SIGKILL too is reported, not looped on forever. */
static void test_survives_kill(void)
{
    struct fake_table t;
    struct hs_leftover_report rep;

    (void)memset(&t, 0, sizeof(t));
    put(&t, 301, false, false);
    HS_EQ_I64(hs_leftover_end(&fake_ops, &t, 200, 200, &rep), 0);
    HS_EQ_U64(rep.found, 1);
    HS_EQ_U64(rep.killed, 1);
    HS_EQ_U64(rep.survived, 1);
    HS_CHECK(t.waited_ms <= 400);
}

/* Nothing to do is not an error, and it does not wait. */
static void test_nothing_running(void)
{
    struct fake_table t;
    struct hs_leftover_report rep;

    (void)memset(&t, 0, sizeof(t));
    HS_EQ_I64(hs_leftover_end(&fake_ops, &t, 3000, 2000, &rep), 0);
    HS_EQ_U64(rep.found, 0);
    HS_EQ_U64(rep.termed, 0);
    HS_EQ_U64(rep.survived, 0);
    HS_EQ_U64(t.waited_ms, 0);
}

/* A process that left between being listed and being asked is not counted as
 * one we ended, and it does not make the pass wait. */
static void test_gone_before_term(void)
{
    struct fake_table t;
    struct hs_leftover_report rep;

    (void)memset(&t, 0, sizeof(t));
    put(&t, 401, true, true);
    fake_find(&t, 401)->alive = false;
    HS_EQ_I64(hs_leftover_end(&fake_ops, &t, 3000, 2000, &rep), 0);
    HS_EQ_U64(rep.found, 1);
    HS_EQ_U64(rep.termed, 0);
    HS_EQ_U64(rep.survived, 0);
    HS_EQ_I64(fake_find(&t, 401)->terms, 0);
}

/* ---- the same pass, with a cgroup as the list ---------------------------- */

static void scope_file(const char *dir, const char *name, const char *text)
{
    char path[400];
    FILE *f;

    (void)snprintf(path, sizeof(path), "%s/%s", dir, name);
    f = fopen(path, "w");
    if (!f) {
        HS_CHECK(!"could not write the fixture");
        return;
    }
    (void)fputs(text, f);
    (void)fclose(f);
}

static void drop_scope(const char *dir)
{
    char cmd[500];

    (void)snprintf(cmd, sizeof(cmd), "rm -rf '%s'", dir);
    if (system(cmd) != 0)
        HS_CHECK(!"could not remove the fixture");
}

/* Both lists are asked, and the union is the answer: the scope is what this
 * boot started, /proc is what is running (a container runtime moves its
 * containers out of our cgroup, and they are still ours to end). */
static void test_scope_list(void)
{
    char dir[] = "/tmp/hs-scope-left-XXXXXX";
    struct hs_scope sc;
    struct fake_table t;
    struct hs_leftover_report rep;

    (void)memset(&t, 0, sizeof(t));
    put(&t, 101, true, true);
    put(&t, 102, true, true);
    put(&t, 103, true, true);
    HS_REQUIRE(mkdtemp(dir) != NULL);
    scope_file(dir, "cgroup.procs", "1\n101\n102\n");
    HS_REQUIRE(hs_scope_open(&sc, dir) == 1);

    HS_EQ_I64(hs_leftover_scope_end(&sc, &fake_ops, &t, 300, 300, &rep), 0);
    HS_CHECK(rep.by_cgroup);
    HS_CHECK(!rep.cg_killed);
    HS_EQ_U64(rep.found, 3); /* 101 and 102 in both lists, 103 only in /proc */
    HS_EQ_U64(rep.termed, 3);
    HS_EQ_I64(fake_find(&t, 103)->terms, 1);
    /* Nothing is signalled twice because it appeared in both lists. */
    HS_EQ_I64(fake_find(&t, 101)->terms, 1);
    drop_scope(dir);
}

/* The escalation ends with cgroup.kill as a mop-up, and the kernel's own
 * "populated 0" overrules a pid that still answers kill(pid, 0) -- which is the
 * point of asking the kernel instead of guessing. The scope sits in a parent
 * directory because leaving it means writing to the parent's cgroup.procs --
 * which a real cgroup always has and a fixture therefore has to create. */
static void test_scope_kill(void)
{
    char root[] = "/tmp/hs-scope-kill-XXXXXX";
    char dir[400];
    char path[500];
    struct hs_scope sc;
    struct fake_table t;
    struct hs_leftover_report rep;
    char buf[16] = "";
    FILE *f;

    (void)memset(&t, 0, sizeof(t));
    put(&t, 201, false, false); /* ignores SIGTERM, and the poll never sees it go */
    HS_REQUIRE(mkdtemp(root) != NULL);
    (void)snprintf(dir, sizeof(dir), "%s/scope", root);
    HS_REQUIRE(mkdir(dir, 0755) == 0);
    t.scope_dir = dir;
    scope_file(root, "cgroup.procs", "1\n");
    scope_file(dir, "cgroup.procs", "201\n");
    scope_file(dir, "cgroup.events", "populated 1\nfrozen 0\n");
    scope_file(dir, "cgroup.kill", "0\n");
    HS_REQUIRE(hs_scope_open(&sc, dir) == 1);
    HS_CHECK(sc.have_kill);

    HS_EQ_I64(hs_leftover_scope_end(&sc, &fake_ops, &t, 100, 200, &rep), 0);
    HS_CHECK(rep.by_cgroup);
    HS_CHECK(rep.cg_killed); /* the subtree was ended by the kernel */
    HS_EQ_U64(rep.found, 1);
    HS_EQ_U64(rep.termed, 1);
    /* Per-pid polling still says alive; the kernel says the cgroup is empty,
     * and the kernel is the one that knows. */
    HS_EQ_U64(rep.survived, 0);
    HS_EQ_I64(fake_find(&t, 201)->kills, 1);
    HS_CHECK(t.reaps > 0);
    (void)snprintf(path, sizeof(path), "%s/cgroup.kill", dir);
    f = fopen(path, "r");
    HS_REQUIRE(f != NULL);
    {
        size_t got = fread(buf, 1, sizeof(buf) - 1, f);

        buf[got] = '\0';
    }
    (void)fclose(f);
    HS_EQ_STR(buf, "1\n");
    /* Leaving the scope put this process in the parent, outside the kill. */
    (void)snprintf(path, sizeof(path), "%s/cgroup.procs", root);
    f = fopen(path, "r");
    HS_REQUIRE(f != NULL);
    {
        char self[128];
        size_t got = fread(self, 1, sizeof(self) - 1, f);
        char me[32];

        self[got] = '\0';
        (void)snprintf(me, sizeof(me), "%ld", (long)getpid());
        HS_CHECK(strstr(self, me) != NULL);
    }
    (void)fclose(f);
    drop_scope(root);
}

/* No cgroup.kill (kernel older than 5.14): the old escalation, one signal per
 * pid, and the report says the subtree was not ended in one write. */
static void test_scope_kill_missing(void)
{
    char dir[] = "/tmp/hs-scope-left-XXXXXX";
    struct hs_scope sc;
    struct fake_table t;
    struct hs_leftover_report rep;

    (void)memset(&t, 0, sizeof(t));
    put(&t, 301, false, true);
    HS_REQUIRE(mkdtemp(dir) != NULL);
    scope_file(dir, "cgroup.procs", "301\n");
    scope_file(dir, "cgroup.events", "populated 1\n");
    HS_REQUIRE(hs_scope_open(&sc, dir) == 1);
    HS_CHECK(!sc.have_kill);

    HS_EQ_I64(hs_leftover_scope_end(&sc, &fake_ops, &t, 100, 100, &rep), 0);
    HS_CHECK(rep.by_cgroup);
    HS_CHECK(!rep.cg_killed);
    HS_EQ_U64(rep.killed, 1);
    HS_EQ_I64(fake_find(&t, 301)->kills, 1);
    HS_EQ_U64(rep.survived, 0);
    drop_scope(dir);
}

/* A scope that is not there is not an empty machine: the /proc ladder runs and
 * the report says so. This is the container path, exercised as a unit. */
static void test_scope_absent(void)
{
    struct hs_scope sc;
    struct fake_table t;
    struct hs_leftover_report rep;

    (void)memset(&t, 0, sizeof(t));
    put(&t, 401, true, true);
    HS_EQ_I64(hs_scope_open(&sc, "/nonexistent/hs-scope"), 0);
    HS_EQ_I64(hs_leftover_scope_end(&sc, &fake_ops, &t, 100, 100, &rep), 0);
    HS_CHECK(!rep.by_cgroup);
    HS_EQ_U64(rep.found, 1);
    HS_EQ_U64(rep.termed, 1);
    /* NULL is the same ladder, which is what hs_leftover_end() passes. */
    HS_EQ_I64(hs_leftover_scope_end(NULL, &fake_ops, &t, 100, 100, &rep), 0);
    HS_CHECK(!rep.by_cgroup);
}

static int list_fails(pid_t **pids, size_t *n, void *user)
{
    (void)pids;
    (void)n;
    (void)user;
    return -EACCES;
}

/* A /proc that cannot be read is an error the caller logs; it is not "no
 * processes", which would be a lie the log would repeat. */
static void test_list_error(void)
{
    struct hs_leftover_ops ops = fake_ops;
    struct hs_leftover_report rep;

    (void)memset(&rep, 0, sizeof(rep));
    ops.list = list_fails;
    HS_EQ_I64(hs_leftover_end(&ops, NULL, 100, 100, &rep), -EACCES);
}

static void test_bad_args(void)
{
    struct hs_leftover_report rep;

    HS_EQ_I64(hs_leftover_end(NULL, NULL, 0, 0, &rep), -EINVAL);
}

/* ---- the real /proc judgement, on processes this test owns ---------------- */

/*
 * These three are the reason hs_leftover_kind() exists: kill(pid, 0) says yes
 * for a zombie and for a kernel thread, and neither is a process to end. The
 * test forks its own children, so it signals nothing it did not create.
 */
static void test_kind_real(void)
{
    pid_t child = fork();
    pid_t zombie;
    int status = 0;

    HS_REQUIRE(child >= 0);
    if (child == 0) {
        pause();
        _exit(0);
    }
    HS_EQ_I64(hs_leftover_kind(child), HS_PROC_ALIVE);
    /* Signalling it is the other half of the pair. */
    HS_EQ_I64(hs_leftover_signal(child, SIGTERM), 0);
    HS_EQ_I64((int)waitpid(child, &status, 0), (int)child);

    /* Not reaped yet -- still a child, and by then a zombie. */
    zombie = fork();
    HS_REQUIRE(zombie >= 0);
    if (zombie == 0)
        _exit(0);
    {
        struct timespec ts = { 0, 20 * 1000 * 1000 };

        (void)nanosleep(&ts, NULL);
    }
    HS_EQ_I64(hs_leftover_kind(zombie), HS_PROC_ZOMBIE);
    HS_EQ_I64((int)waitpid(zombie, &status, 0), (int)zombie);
    /* Reaped: gone, and asking again is not an error. */
    HS_EQ_I64(hs_leftover_kind(zombie), HS_PROC_GONE);
    HS_EQ_I64(hs_leftover_signal(zombie, SIGTERM), -ESRCH);
    HS_EQ_I64(hs_leftover_kind(0), HS_PROC_GONE);
    HS_EQ_I64(hs_leftover_kind(-1), HS_PROC_GONE);
}

/*
 * hs_leftover_end_rest() is deliberately not called here. It ends every process
 * it can see except init and itself, which in a test run means the test
 * harness, the compiler and the shell -- the first version of this file did
 * call it and the run died of SIGTERM, which is the module working as designed
 * on the wrong machine.
 */

/* ---- the real operations, one at a time --------------------------------- */

static void test_list_rest(void)
{
    pid_t child = fork();
    pid_t *pids = NULL;
    size_t n = 0;
    size_t i;
    bool saw_child = false;
    bool saw_self = false;
    bool saw_init = false;
    int status = 0;

    HS_REQUIRE(child >= 0);
    if (child == 0) {
        pause();
        _exit(0);
    }
    HS_EQ_I64(hs_leftover_list_rest(&pids, &n), 0);
    HS_CHECK(n > 0);
    HS_CHECK(pids != NULL);
    for (i = 0; i < n; i++) {
        if (pids[i] == child)
            saw_child = true;
        if (pids[i] == getpid())
            saw_self = true;
        if (pids[i] == 1)
            saw_init = true;
    }
    /* A live child is in it; the process doing the listing and pid 1 are not. */
    HS_CHECK(saw_child);
    HS_CHECK(!saw_self);
    HS_CHECK(!saw_init);
    free(pids);

    /* Asking twice is not a problem, and a bad pointer is refused. */
    pids = NULL;
    n = 0;
    HS_EQ_I64(hs_leftover_list_rest(&pids, &n), 0);
    free(pids);
    HS_EQ_I64(hs_leftover_list_rest(NULL, &n), -EINVAL);

    HS_EQ_I64(hs_leftover_signal(child, SIGTERM), 0);
    HS_EQ_I64((int)waitpid(child, &status, 0), (int)child);
}

/* One entry in the temp directory. symlink() is warn_unused_result on newer
 * glibc, and a directory the test failed to build is not a directory worth
 * scanning, so a failure here is a failed check rather than a silent skip. */
static void entry(const char *dir, const char *name)
{
    char path[256];

    (void)snprintf(path, sizeof(path), "%s/%s", dir, name);
    if (symlink("/nonexistent", path) != 0)
        HS_CHECK(!"could not create a directory entry");
}

/* The /proc scan with the directory pointed at a temp one: the filter is the
 * part worth pinning, and every name in it can be chosen. */
static void test_list_dir_filters(void)
{
    char dir[] = "/tmp/hs-leftover-XXXXXX";
    char path[256];
    char name[64];
    pid_t child = fork();
    pid_t *pids = NULL;
    size_t n = 0;
    int status = 0;

    HS_REQUIRE(child >= 0);
    if (child == 0) {
        pause();
        _exit(0);
    }
    HS_REQUIRE(mkdtemp(dir) != NULL);
    /* A live child, in a directory under our control. */
    (void)snprintf(name, sizeof(name), "%ld", (long)child);
    entry(dir, name);
    /* Plus everything the scan must skip: init, ourselves, a non-numeric
     * name, a name with a tail, and a pid that cannot exist. */
    entry(dir, "1");
    (void)snprintf(name, sizeof(name), "%ld", (long)getpid());
    entry(dir, name);
    entry(dir, "self");
    (void)snprintf(name, sizeof(name), "%ldx", (long)child);
    entry(dir, name);
    (void)snprintf(name, sizeof(name), "%ld", (long)child + 1000000);
    entry(dir, name);

    HS_EQ_I64(hs_leftover_list_dir(dir, &pids, &n), 0);
    HS_EQ_U64(n, 1);
    HS_CHECK(pids != NULL && pids[0] == child);
    free(pids);

    /* A directory that is not there, and a file instead of one. */
    pids = NULL;
    n = 0;
    HS_EQ_I64(hs_leftover_list_dir("/nonexistent/hs-leftover", &pids, &n),
              -ENOENT);
    (void)snprintf(path, sizeof(path), "%s/plain", dir);
    {
        FILE *f = fopen(path, "w");

        HS_REQUIRE(f != NULL);
        (void)fclose(f);
    }
    HS_EQ_I64(hs_leftover_list_dir(path, &pids, &n), -ENOTDIR);
    HS_EQ_I64(hs_leftover_list_dir(NULL, &pids, &n), -EINVAL);

    /* Clean up: the entries, then the directory. */
    {
        char cmd[300];

        (void)snprintf(cmd, sizeof(cmd), "rm -rf %s", dir);
        if (system(cmd) != 0)
            HS_CHECK(!"could not remove the temp directory");
    }
    HS_EQ_I64(hs_leftover_signal(child, SIGTERM), 0);
    HS_EQ_I64((int)waitpid(child, &status, 0), (int)child);
}

static void test_alive_rest(void)
{
    pid_t child = fork();
    int status = 0;

    HS_REQUIRE(child >= 0);
    if (child == 0) {
        pause();
        _exit(0);
    }
    HS_CHECK(hs_leftover_alive_rest(child));
    /* Ourselves, obviously; and a pid that cannot exist. */
    HS_CHECK(hs_leftover_alive_rest(getpid()));
    HS_CHECK(!hs_leftover_alive_rest((pid_t)-1));

    HS_EQ_I64(hs_leftover_signal(child, SIGTERM), 0);
    HS_EQ_I64((int)waitpid(child, &status, 0), (int)child);
    /* Reaped by us: not alive any more. */
    HS_CHECK(!hs_leftover_alive_rest(child));
}

static void test_wait_ms_real(void)
{
    struct timespec a;
    struct timespec b;
    long ms;

    HS_EQ_I64(clock_gettime(CLOCK_MONOTONIC, &a), 0);
    hs_leftover_wait_ms(30);
    HS_EQ_I64(clock_gettime(CLOCK_MONOTONIC, &b), 0);
    ms = (long)(b.tv_sec - a.tv_sec) * 1000L + (long)(b.tv_nsec - a.tv_nsec) / 1000000L;
    /* It is a sleep, not a spin: the whole request, and not much more. */
    HS_CHECK(ms >= 25);
    HS_CHECK(ms < 2000);
    /* Zero is legal and returns. */
    hs_leftover_wait_ms(0);
}

static const struct hs_test_case cases[] = {
    { "all_term", test_all_term },
    { "escalation", test_escalation },
    { "grace_is_a_budget", test_grace_is_a_budget },
    { "survives_kill", test_survives_kill },
    { "nothing_running", test_nothing_running },
    { "gone_before_term", test_gone_before_term },
    { "list_error", test_list_error },
    { "scope_list", test_scope_list },
    { "scope_kill", test_scope_kill },
    { "scope_kill_missing", test_scope_kill_missing },
    { "scope_absent", test_scope_absent },
    { "bad_args", test_bad_args },
    { "kind_real", test_kind_real },
    { "refused_is_not_gone", test_refused_is_not_gone },
    { "list_rest", test_list_rest },
    { "list_dir_filters", test_list_dir_filters },
    { "alive_rest", test_alive_rest },
    { "wait_ms_real", test_wait_ms_real },
};

int main(int argc, char **argv)
{
    return hs_test_run(cases, HS_ARRAY_LEN(cases), argc, argv);
}
