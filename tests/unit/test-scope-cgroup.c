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
    bool in_scope; /* lives in the fixture cgroup, so cgroup.procs lists it */
    bool refuse;   /* EPERM: not ours to end */
    int terms;
    int kills;
};

struct fake_table {
    struct fake_proc procs[FAKE_MAX];
    size_t n;
    unsigned waited_ms;
    unsigned waits;
    unsigned reaps;
    /* Set when the table plays a cgroup: its files then follow the table. */
    const char *scope_dir;
    /* A process that was not there when the list was taken: it appears on the
     * first wait, the way a parent that forks on its way out leaves one. */
    pid_t appears_later;
    bool appeared;
    /* The subtree that does not empty: the kernel keeps reporting processes
     * after the write, which is the one thing a pid list cannot show. */
    bool stay_populated;
};

static void scope_sync(struct fake_table *t);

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
        scope_sync(t);
        return 0;
    }
    if (sig == SIGKILL) {
        p->kills++;
        if (p->refuse)
            return -EPERM;
        if (p->kill_kills)
            p->alive = false;
        scope_sync(t);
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
    /* The fork on the way out: it happens while we are waiting, which is the
     * whole reason it is not in the list we took. */
    if (t->appears_later && !t->appeared && t->n < FAKE_MAX) {
        struct fake_proc *p = &t->procs[t->n++];

        (void)memset(p, 0, sizeof(*p));
        p->pid = t->appears_later;
        p->alive = true;
        p->in_scope = true;
        p->term_kills = true;
        p->kill_kills = true;
        t->appeared = true;
        scope_sync(t);
    }
}

/* The kernel's view, kept in the fixture files: who is in the subtree, and
 * whether the subtree still has anyone in it. A process the kernel ends with a
 * write is marked dead here first, which is the only way a fixture can play
 * the one act it cannot observe. */
static void scope_sync(struct fake_table *t)
{
    char path[400];
    char kill[8] = "";
    FILE *f;
    size_t i;
    bool any = false;

    if (!t->scope_dir)
        return;
    /* A cgroup.kill that has been written ends every member: this is the
     * fixture's kernel, and it is the only way the write can be tested. */
    (void)snprintf(path, sizeof(path), "%s/cgroup.kill", t->scope_dir);
    f = fopen(path, "r");
    if (f) {
        size_t got = fread(kill, 1, sizeof(kill) - 1, f);

        kill[got] = '\0';
        (void)fclose(f);
    }
    if (kill[0] == '1') {
        for (i = 0; i < t->n; i++) {
            if (t->procs[i].in_scope)
                t->procs[i].alive = false;
        }
    }
    (void)snprintf(path, sizeof(path), "%s/cgroup.procs", t->scope_dir);
    f = fopen(path, "w");
    if (f) {
        for (i = 0; i < t->n; i++) {
            if (t->procs[i].in_scope && t->procs[i].alive) {
                (void)fprintf(f, "%ld\n", (long)t->procs[i].pid);
                any = true;
            }
        }
        (void)fclose(f);
    }
    (void)snprintf(path, sizeof(path), "%s/cgroup.events", t->scope_dir);
    f = fopen(path, "w");
    if (f) {
        (void)fputs((any && !t->stay_populated) || t->stay_populated
                        ? "populated 1\nfrozen 0\n"
                        : "populated 0\nfrozen 0\n",
                    f);
        (void)fclose(f);
    }
}

static void fake_reap(void *user)
{
    struct fake_table *t = user;

    t->reaps++;
    scope_sync(t);
}

static const struct hs_leftover_ops fake_ops = {
    fake_list, fake_send, fake_alive, fake_wait, fake_reap,
};

static void put_in_scope(struct fake_table *t, pid_t pid, bool term_kills,
                         bool kill_kills);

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

static void put_in_scope(struct fake_table *t, pid_t pid, bool term_kills,
                         bool kill_kills)
{
    put(t, pid, term_kills, kill_kills);
    t->procs[t->n - 1].in_scope = true;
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

/*
 * The scope is the machine, and that is the point of using it.
 *
 * 101 and 102 are in the subtree: listed, signalled, ended. 103 is running and
 * reachable and stays exactly where it is -- a container runtime moved it out
 * of our cgroup so that ending this boot would not end it, and this pass does
 * not overrule that by reading /proc. It is counted instead, so the log can say
 * the machine went down with processes in it.
 */
static void test_scope_boundary(void)
{
    char root[] = "/tmp/hs-scope-edge-XXXXXX";
    char dir[400];
    struct hs_scope sc;
    struct fake_table t;
    struct hs_leftover_report rep;

    (void)memset(&t, 0, sizeof(t));
    put_in_scope(&t, 101, true, true);
    put_in_scope(&t, 102, true, true);
    put(&t, 103, true, true); /* alive, signallable, and not ours */
    HS_REQUIRE(mkdtemp(root) != NULL);
    (void)snprintf(dir, sizeof(dir), "%s/scope", root);
    HS_REQUIRE(mkdir(dir, 0755) == 0);
    t.scope_dir = dir;
    scope_file(root, "cgroup.procs", "1\n");
    scope_sync(&t);
    HS_REQUIRE(hs_scope_open(&sc, dir) == 1);

    HS_EQ_I64(hs_leftover_scope_end(&sc, &fake_ops, &t, 300, 300, &rep), 0);
    HS_CHECK(rep.by_cgroup);
    HS_CHECK(!rep.cg_killed);
    HS_EQ_U64(rep.found, 2); /* the subtree, not the machine */
    HS_EQ_U64(rep.termed, 2);
    HS_EQ_I64(fake_find(&t, 101)->terms, 1);
    HS_EQ_I64(fake_find(&t, 103)->terms, 0); /* never asked */
    HS_EQ_I64(fake_find(&t, 103)->kills, 0);
    HS_EQ_U64(rep.outside, 1);
    HS_EQ_U64(rep.swept, 0);
    HS_EQ_U64(rep.survived, 0);
    HS_CHECK(!rep.scope_populated);
    drop_scope(root);
}

/*
 * What the boot chain left behind, and only that.
 *
 * At S5.4 the only processes that exist are the ones the boot chain started:
 * children of PID 1. They inherited the root cgroup, so the scope does not
 * list them; adopting them there is what makes "the subtree" mean "the
 * machine". The filter is ppid == 1, which also excludes kernel threads (their
 * parent is 2) without a second read, and skips a zombie that is already gone.
 */
static void test_boot_children(void)
{
    char root[] = "/tmp/hs-adopt-XXXXXX";
    char path[500];
    pid_t *pids = NULL;
    size_t n = 0;
    FILE *f;

    HS_REQUIRE(mkdtemp(root) != NULL);
#define HS_CHILD(name, body)                                                  \
    do {                                                                      \
        (void)snprintf(path, sizeof(path), "%s/%s", root, name);              \
        HS_REQUIRE(mkdir(path, 0755) == 0);                                   \
        (void)snprintf(path, sizeof(path), "%s/%s/stat", root, name);         \
        f = fopen(path, "w");                                                 \
        HS_REQUIRE(f != NULL);                                                \
        (void)fputs(body, f);                                                 \
        (void)fclose(f);                                                      \
    } while (0)

    HS_CHILD("10", "10 (worker) S 1 10 10 0 -1\n");
    HS_CHILD("11", "11 (drained) Z 1 11 11 0 -1\n");
    HS_CHILD("12", "12 (someone) S 7 12 12 0 -1\n");
    /* The descent, not just the children: 20 hangs off 10, and moving 10 into
     * a cgroup does not move it. 21 hangs off 12, which is not ours. */
    HS_CHILD("20", "20 (grandchild) S 10 10 10 0 -1\n");
    HS_CHILD("21", "21 (stranger) S 12 12 12 0 -1\n");
    (void)snprintf(path, sizeof(path), "%s/13", root); /* no stat: unreadable */
    HS_REQUIRE(mkdir(path, 0755) == 0);
    (void)snprintf(path, sizeof(path), "%s/stat", root); /* not a pid */
    f = fopen(path, "w");
    HS_REQUIRE(f != NULL);
    (void)fputs("0 (nothing) S 1 0 0 0 -1\n", f);
    (void)fclose(f);
#undef HS_CHILD

    HS_EQ_I64(hs_leftover_boot_children(root, &pids, &n), 0);
    HS_EQ_U64(n, 2);
    HS_CHECK(n == 2 && pids[0] == 10 && pids[1] == 20);
    free(pids);
    drop_scope(root);
}

/*
 * One process at a time is the rule; the single write is what is left when
 * that does not converge.
 *
 * The escalation ends with cgroup.kill, and the kernel's own "populated 0"
 * overrules a pid that still answers kill(pid, 0) -- which is the point of
 * asking the kernel instead of guessing. The scope sits in a parent directory
 * because leaving it means writing to the parent's cgroup.procs, which a real
 * cgroup always has and a fixture therefore has to create.
 */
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
    /* Ignores SIGTERM and SIGKILL, and the subtree keeps reporting it: the one
     * shape a per-process pass cannot finish. */
    put_in_scope(&t, 201, false, false);
    HS_REQUIRE(mkdtemp(root) != NULL);
    (void)snprintf(dir, sizeof(dir), "%s/scope", root);
    HS_REQUIRE(mkdir(dir, 0755) == 0);
    t.scope_dir = dir;
    scope_file(root, "cgroup.procs", "1\n");
    scope_file(dir, "cgroup.kill", "0\n");
    scope_sync(&t);
    HS_REQUIRE(hs_scope_open(&sc, dir) == 1);
    HS_CHECK(sc.have_kill);

    HS_EQ_I64(hs_leftover_scope_end(&sc, &fake_ops, &t, 100, 200, &rep), 0);
    HS_CHECK(rep.by_cgroup);
    HS_CHECK(rep.cg_killed); /* the per-process pass could not finish it */
    HS_EQ_U64(rep.found, 1);
    HS_EQ_U64(rep.termed, 1);
    HS_EQ_U64(rep.swept, 0); /* it was in the list; nothing new appeared */
    HS_EQ_U64(rep.survived, 0);
    HS_EQ_I64(fake_find(&t, 201)->kills, 1);
    HS_CHECK(t.reaps > 0);
    /* The pass really did try to go one at a time before reaching for the
     * write: it spent its budget polling, it did not write immediately. */
    HS_CHECK(t.waited_ms >= 200);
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

/* No cgroup.kill (kernel older than 5.14): the per-process escalation and the
 * sweep, one signal at a time, and the report says the subtree was not ended in
 * one write -- because it was not available, not because it was not needed. */
static void test_scope_kill_missing(void)
{
    char dir[] = "/tmp/hs-scope-left-XXXXXX";
    struct hs_scope sc;
    struct fake_table t;
    struct hs_leftover_report rep;

    (void)memset(&t, 0, sizeof(t));
    put_in_scope(&t, 301, false, true);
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

/*
 * The case the cgroup is for, and the reason the sweep is per process: a
 * process that forks on its way out.
 *
 * The parent leaves on SIGTERM, so the list we took is empty by the end of the
 * grace period. The child it forked was never in that list; the subtree lists
 * it, so it is found by re-reading, gets its own SIGTERM, and dies. No
 * cgroup.kill write is needed -- and that is the point: the file stays "0",
 * because nothing was ended that could not be named.
 */
static void test_scope_escape(void)
{
    char root[] = "/tmp/hs-scope-escape-XXXXXX";
    char dir[400];
    char path[500];
    struct hs_scope sc;
    struct fake_table t;
    struct hs_leftover_report rep;
    char buf[8] = "";
    FILE *f;

    (void)memset(&t, 0, sizeof(t));
    put_in_scope(&t, 501, true, true); /* leaves on SIGTERM */
    t.appears_later = 502;             /* forked while we were waiting */
    HS_REQUIRE(mkdtemp(root) != NULL);
    (void)snprintf(dir, sizeof(dir), "%s/scope", root);
    HS_REQUIRE(mkdir(dir, 0755) == 0);
    t.scope_dir = dir;
    scope_file(root, "cgroup.procs", "1\n");
    scope_file(dir, "cgroup.kill", "0\n");
    scope_sync(&t);
    HS_REQUIRE(hs_scope_open(&sc, dir) == 1);

    HS_EQ_I64(hs_leftover_scope_end(&sc, &fake_ops, &t, 100, 200, &rep), 0);
    HS_CHECK(rep.by_cgroup);
    HS_EQ_U64(rep.found, 1); /* the child was not in the list */
    HS_EQ_U64(rep.termed, 1);
    HS_EQ_U64(rep.killed, 0); /* the list was empty before the escalation */
    /* …and the child still went, one process at a time. */
    HS_EQ_U64(rep.swept, 1);
    HS_CHECK(t.appeared);
    HS_EQ_I64(fake_find(&t, 502)->terms, 1);
    HS_CHECK(!rep.cg_killed); /* the blunt write was never reached */
    HS_CHECK(!rep.scope_populated);
    HS_EQ_U64(rep.survived, 0);
    (void)snprintf(path, sizeof(path), "%s/cgroup.kill", dir);
    f = fopen(path, "r");
    HS_REQUIRE(f != NULL);
    {
        size_t got = fread(buf, 1, sizeof(buf) - 1, f);

        buf[got] = '\0';
    }
    (void)fclose(f);
    HS_EQ_STR(buf, "0\n");
    drop_scope(root);
}

/* The same machine without cgroup.kill: the child forked on the way out can
 * still be found, because the list comes from cgroup.procs, and it is ended one
 * signal at a time -- the missing file only costs the last resort. */
static void test_scope_escape_without_kill(void)
{
    char root[] = "/tmp/hs-scope-nowrite-XXXXXX";
    char dir[400];
    struct hs_scope sc;
    struct fake_table t;
    struct hs_leftover_report rep;

    (void)memset(&t, 0, sizeof(t));
    put_in_scope(&t, 601, true, true);
    t.appears_later = 602;
    HS_REQUIRE(mkdtemp(root) != NULL);
    (void)snprintf(dir, sizeof(dir), "%s/scope", root);
    HS_REQUIRE(mkdir(dir, 0755) == 0);
    t.scope_dir = dir;
    scope_file(root, "cgroup.procs", "1\n");
    scope_sync(&t);
    HS_REQUIRE(hs_scope_open(&sc, dir) == 1);
    HS_CHECK(!sc.have_kill);

    HS_EQ_I64(hs_leftover_scope_end(&sc, &fake_ops, &t, 100, 200, &rep), 0);
    HS_EQ_U64(rep.swept, 1);
    HS_EQ_I64(fake_find(&t, 602)->terms, 1);
    HS_CHECK(!rep.cg_killed);
    HS_CHECK(!rep.scope_populated);
    HS_EQ_U64(rep.survived, 0);
    drop_scope(root);
}

/* The write happened and the kernel still says the subtree has processes in
 * it: the one fact the pid list cannot carry, and the reason the kernel's
 * count is asked instead of trusting our own. */
static void test_scope_still_populated(void)
{
    char root[] = "/tmp/hs-scope-stay-XXXXXX";
    char dir[400];
    struct hs_scope sc;
    struct fake_table t;
    struct hs_leftover_report rep;

    (void)memset(&t, 0, sizeof(t));
    put_in_scope(&t, 701, true, true);
    HS_REQUIRE(mkdtemp(root) != NULL);
    (void)snprintf(dir, sizeof(dir), "%s/scope", root);
    HS_REQUIRE(mkdir(dir, 0755) == 0);
    t.scope_dir = dir;
    t.stay_populated = true;
    scope_file(root, "cgroup.procs", "1\n");
    scope_file(dir, "cgroup.kill", "0\n");
    scope_sync(&t);
    HS_REQUIRE(hs_scope_open(&sc, dir) == 1);

    HS_EQ_I64(hs_leftover_scope_end(&sc, &fake_ops, &t, 100, 150, &rep), 0);
    HS_CHECK(rep.cg_killed);
    HS_CHECK(rep.scope_populated);
    HS_EQ_U64(rep.survived, 0); /* nothing from the list, and the report says
                                 * so -- scope_populated is the other half */
    /* The budget was spent going one at a time before the write. */
    HS_CHECK(t.waited_ms >= 150);
    drop_scope(root);
}

/*
 * Without a cgroup, ownership has to come from somewhere else, and the kernel
 * already knows: a process in another PID namespace is not ours. A container
 * sharing the host's PID namespace (or handed the host's /proc) shows us those
 * processes, and this is what keeps them out.
 */
static void test_pid_namespace(void)
{
    char root[] = "/tmp/hs-ns-XXXXXX";
    char path[600];
    char self_link[600];
    struct stat ref;
    pid_t pids[4] = { 1, 2, 3, 4 };
    size_t n = 4;
    size_t i;
    FILE *f;

    HS_REQUIRE(mkdtemp(root) != NULL);
    /* One namespace object, two files pointing at it, and one that points
     * somewhere else -- the same inode comparison the real /proc/self/ns/pid
     * gets, without needing a second namespace to exist. */
    (void)snprintf(path, sizeof(path), "%s/ns-a", root);
    f = fopen(path, "w");
    HS_REQUIRE(f != NULL);
    (void)fputs("pid:[4026531836]\n", f);
    (void)fclose(f);
    (void)snprintf(path, sizeof(path), "%s/ns-b", root);
    f = fopen(path, "w");
    HS_REQUIRE(f != NULL);
    (void)fputs("pid:[4026532200]\n", f);
    (void)fclose(f);

    for (i = 0; i < 4; i++) {
        char ns[600];
        char dir[600];
        char link[700];

        (void)snprintf(ns, sizeof(ns), "%s/ns-%s", root,
                       (i == 2 || i == 3) ? "b" : "a");
        (void)snprintf(dir, sizeof(dir), "%s/%ld", root, (long)pids[i]);
        HS_REQUIRE(mkdir(dir, 0755) == 0);
        (void)snprintf(link, sizeof(link), "%s/ns", dir);
        HS_REQUIRE(mkdir(link, 0755) == 0);
        (void)snprintf(link, sizeof(link), "%s/ns/pid", dir);
        HS_REQUIRE(symlink(ns, link) == 0);
    }
    (void)snprintf(self_link, sizeof(self_link), "%s/ns-a", root);
    HS_REQUIRE(stat(self_link, &ref) == 0);

    hs_leftover_keep_owned(root, &ref, pids, &n);
    HS_EQ_U64(n, 2);
    HS_CHECK(n == 2 && pids[0] == 1 && pids[1] == 2);
    drop_scope(root);
}

/*
 * The boundary must not fail open. A cgroup.procs that cannot be read -- a
 * permission problem, a broken directory, anything short of the subtree being
 * gone -- used to fall back to /proc, which turned "I cannot see my subtree"
 * into "kill everything on the machine". It ends nothing instead, and the
 * shutdown carries on to the mounts.
 */
static void test_scope_unreadable(void)
{
    char root[] = "/tmp/hs-scope-brk-XXXXXX";
    char dir[400];
    char path[500];
    struct hs_scope sc;
    struct fake_table t;
    struct hs_leftover_report rep;

    (void)memset(&t, 0, sizeof(t));
    put(&t, 901, true, true);
    put_in_scope(&t, 902, true, true);
    HS_REQUIRE(mkdtemp(root) != NULL);
    (void)snprintf(dir, sizeof(dir), "%s/scope", root);
    HS_REQUIRE(mkdir(dir, 0755) == 0);
    /* A directory where the list should be: read(2) fails, and it fails the
     * same way for root, which a mode bit would not. */
    (void)snprintf(path, sizeof(path), "%s/cgroup.procs", dir);
    HS_REQUIRE(mkdir(path, 0755) == 0);
    scope_file(root, "cgroup.procs", "1\n");
    HS_REQUIRE(hs_scope_open(&sc, dir) == 1);

    HS_CHECK(hs_leftover_scope_end(&sc, &fake_ops, &t, 100, 100, &rep) < 0);
    HS_EQ_I64(fake_find(&t, 901)->terms, 0); /* /proc was not reached for */
    HS_EQ_I64(fake_find(&t, 902)->terms, 0);
    drop_scope(root);
}

/*
 * Being in the subtree and being able to leave it are two questions. A PID 1
 * that cannot leave must not be handed cgroup.kill -- it would end itself --
 * but it keeps the list: the sweep goes on by pid, which never includes this
 * process, and stops when the subtree holds nothing but us.
 */
static void test_scope_cannot_leave(void)
{
    char root[] = "/tmp/hs-scope-in-XXXXXX";
    char dir[400];
    struct hs_scope sc;
    struct fake_table t;
    struct hs_leftover_report rep;

    (void)memset(&t, 0, sizeof(t));
    put_in_scope(&t, 903, false, true); /* needs the escalation */
    HS_REQUIRE(mkdtemp(root) != NULL);
    (void)snprintf(dir, sizeof(dir), "%s/scope", root);
    HS_REQUIRE(mkdir(dir, 0755) == 0);
    t.scope_dir = dir;
    scope_sync(&t); /* leaves no parent cgroup.procs to write: leave fails */
    HS_REQUIRE(hs_scope_open(&sc, dir) == 1);
    /* Only our own pid is in the subtree after 903 is gone, which is what a
     * PID 1 that could not leave sees. */
    scope_file(dir, "cgroup.procs", "903\n");

    HS_EQ_I64(hs_leftover_scope_end(&sc, &fake_ops, &t, 100, 100, &rep), 0);
    HS_CHECK(rep.by_cgroup);
    HS_EQ_I64(fake_find(&t, 903)->terms, 1); /* still ended, by pid */
    HS_EQ_I64(fake_find(&t, 903)->kills, 1);
    HS_CHECK(!rep.cg_killed); /* the subtree-wide write needs us outside */
    HS_EQ_U64(rep.survived, 0);
    drop_scope(root);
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
    /* A scope that was not opened is a scope we cannot read, and that is not
     * the same thing as no scope: the pass refuses rather than widening. */
    HS_CHECK(hs_leftover_scope_end(&sc, &fake_ops, &t, 100, 100, &rep) < 0);
    HS_EQ_I64(fake_find(&t, 401)->terms, 0);
    /* NULL is the ladder, which is what hs_leftover_end() passes. */
    HS_EQ_I64(hs_leftover_scope_end(NULL, &fake_ops, &t, 100, 100, &rep), 0);
    HS_CHECK(!rep.by_cgroup);
}

static const struct hs_test_case cases[] = {
    { "scope_boundary", test_scope_boundary },
    { "boot_children", test_boot_children },
    { "pid_namespace", test_pid_namespace },
    { "scope_kill", test_scope_kill },
    { "scope_kill_missing", test_scope_kill_missing },
    { "scope_escape", test_scope_escape },
    { "scope_escape_without_kill", test_scope_escape_without_kill },
    { "scope_still_populated", test_scope_still_populated },
    { "scope_absent", test_scope_absent },
    { "scope_unreadable", test_scope_unreadable },
    { "scope_cannot_leave", test_scope_cannot_leave },
};

int main(int argc, char **argv)
{
    return hs_test_run(cases, HS_ARRAY_LEN(cases), argc, argv);
}
