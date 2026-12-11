/*
 * What the boot chain left behind, and what counts as ours at all.
 *
 * Split out of test-scope-cgroup.c: those cases ask about the shutdown pass,
 * these ask about the two answers it relies on -- who was already running when
 * the scope was created, and which processes on this machine are ours to end.
 */
#include "helmsman/leftover.h"
#include "helmsman/scope.h"

#include "framework/hs_test.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <sys/stat.h>
#include <unistd.h>

static void drop_tree(const char *dir)
{
    char cmd[500];

    (void)snprintf(cmd, sizeof(cmd), "rm -rf '%s'", dir);
    if (system(cmd) != 0)
        HS_CHECK(!"could not remove the fixture");
}

/*
 * What the boot chain left behind, and only that.
 *
 * At S5.4 the only processes that exist are the ones the boot chain started:
 * children of PID 1. They inherited the root cgroup, so the scope does not
 * list them; adopting them there is what makes "the subtree" mean "the
 * machine". The filter is "has PID 1 as an ancestor", not ppid == 1: moving a
 * process into a cgroup does not move the children it already has, so a helper
 * with a worker of its own would leave that worker outside forever. Kernel
 * threads have parent 2 and a zombie is already gone, so neither is reached.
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
    drop_tree(root);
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
    drop_tree(root);
}

static const struct hs_test_case cases[] = {
    { "boot_children", test_boot_children },
    { "pid_namespace", test_pid_namespace },
};

int main(int argc, char **argv)
{
    return hs_test_run(cases, HS_ARRAY_LEN(cases), argc, argv);
}
