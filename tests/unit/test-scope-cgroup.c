/*
 * The same shutdown pass, but with a cgroup as the list of processes to end.
 *
 * Split out of test-leftover.c so both files stay inside the 700-line limit;
 * the fixtures are identical, because these cases are the same fakes asked a
 * different question.
 */
#include "helmsman/leftover.h"
#include "helmsman/scope.h"

#include "framework/hs_test.h"

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <sys/stat.h>
#include <unistd.h>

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

static const struct hs_test_case cases[] = {
    { "scope_list", test_scope_list },
    { "scope_kill", test_scope_kill },
    { "scope_kill_missing", test_scope_kill_missing },
    { "scope_absent", test_scope_absent },
};

int main(int argc, char **argv)
{
    return hs_test_run(cases, HS_ARRAY_LEN(cases), argc, argv);
}
