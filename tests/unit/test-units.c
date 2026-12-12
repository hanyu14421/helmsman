/*
 * Loading a directory: mask is respected, one broken unit does not stop the
 * rest, and enable links turn into Wants= edges.
 *
 * The tree is built in /tmp, so this runs anywhere -- including a CI cell with
 * no /etc/helmsman at all, which is the normal state of a test container.
 */
#include "helmsman/compat.h"
#include "helmsman/install.h"
#include "helmsman/loop.h"
#include "helmsman/service.h"
#include "helmsman/supervise.h"
#include "helmsman/unit.h"

#include "framework/hs_test.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <sys/stat.h>

static char root[256];
static char etc[300];
static char lib[300];

static void write_file(const char *path, const char *text)
{
    FILE *f = fopen(path, "w");

    HS_REQUIRE(f != NULL);
    (void)fputs(text, f);
    (void)fclose(f);
}

static void fresh(void)
{
    char tmpl[] = "/tmp/hsdirsXXXXXX";
    char *p = mkdtemp(tmpl);
    char path[512];

    HS_REQUIRE(p != NULL);
    (void)snprintf(root, sizeof(root), "%s", p);
    (void)snprintf(etc, sizeof(etc), "%s/etc", root);
    (void)snprintf(lib, sizeof(lib), "%s/lib", root);
    HS_REQUIRE(mkdir(etc, 0755) == 0);
    HS_REQUIRE(mkdir(lib, 0755) == 0);

    (void)snprintf(path, sizeof(path), "%s/base.service", lib);
    write_file(path, "[Service]\nType=internal\n");
    (void)snprintf(path, sizeof(path), "%s/child.service", lib);
    write_file(path,
               "[Service]\nType=oneshot\nAutoStart=false\n"
               "ExecStart=/bin/true\n");
    (void)snprintf(path, sizeof(path), "%s/broken.service", lib);
    write_file(path, "[Service]\nType=sideways\n");
    (void)snprintf(path, sizeof(path), "%s/off.service", etc);
    HS_REQUIRE(symlink(HS_MASK_TARGET, path) == 0);
    /* base wants child, and also a unit that is not there at all. */
    (void)snprintf(path, sizeof(path), "%s/base.service.wants", etc);
    HS_REQUIRE(mkdir(path, 0755) == 0);
    (void)snprintf(path, sizeof(path), "%s/base.service.wants/child.service",
                   etc);
    HS_REQUIRE(symlink("../../lib/child.service", path) == 0);
    (void)snprintf(path, sizeof(path), "%s/base.service.wants/ghost.service",
                   etc);
    HS_REQUIRE(symlink("../../lib/ghost.service", path) == 0);
}

static void cleanup(void)
{
    char cmd[512];

    (void)snprintf(cmd, sizeof(cmd), "rm -rf %s", root);
    /* glibc marks system() warn_unused_result, and (void) is not enough to
     * satisfy it. A failed cleanup is a leftover directory, not a test failure,
     * so the return value is used as a note and never as an assertion. */
    if (system(cmd) != 0)
        (void)fprintf(stderr, "cleanup: %s did not run cleanly\n", cmd);
}

static void test_load_dirs(void)
{
    struct hs_unit_dirs dirs = { etc, lib };
    struct hs_loop *loop = hs_loop_new();
    struct hs_supervisor *sup = NULL;
    struct hs_service *base;
    struct hs_service *child;
    char summary[128] = "";

    HS_REQUIRE(loop != NULL);
    HS_REQUIRE(hs_supervisor_new(loop, &sup) == 0);
    HS_EQ_I64(hs_supervisor_load_dirs(sup, &dirs, summary, sizeof(summary)), 0);

    /* base and child load; broken is rejected; off is masked. The numbers in
     * the summary are the only place a caller learns all three at once. */
    HS_CHECK(strstr(summary, "2 loaded") != NULL);
    HS_CHECK(strstr(summary, "1 masked") != NULL);
    HS_CHECK(strstr(summary, "1 rejected") != NULL);
    HS_EQ_I64((long)hs_supervisor_service_count(sup), 2);
    HS_EQ_PTR(hs_supervisor_find(sup, "off.service"), NULL);
    HS_EQ_PTR(hs_supervisor_find(sup, "broken.service"), NULL);

    /* The enable link is a Wants= edge now, and the dangling one was skipped
     * instead of creating a unit nothing can start. */
    base = hs_supervisor_find(sup, "base.service");
    child = hs_supervisor_find(sup, "child.service");
    HS_REQUIRE(base != NULL);
    HS_REQUIRE(child != NULL);
    HS_EQ_I64((long)base->nwant, 1);
    HS_CHECK(base->want[0] == child);

    /* Running it starts the wanted unit: that is the whole point of enable. */
    HS_EQ_I64(hs_supervisor_start_with_deps(sup, base), 0);
    HS_EQ_I64(child->rt.state, HS_SVC_STARTING);

    hs_supervisor_free(sup);
    hs_loop_destroy(loop);
}

/* A second directory pass must not duplicate edges or units: the scanner
 * deduplicates, and the loader refuses a name it already has. */
static void test_load_dirs_twice(void)
{
    struct hs_unit_dirs dirs = { etc, lib };
    struct hs_loop *loop = hs_loop_new();
    struct hs_supervisor *sup = NULL;
    char summary[128];

    HS_REQUIRE(loop != NULL);
    HS_REQUIRE(hs_supervisor_new(loop, &sup) == 0);
    HS_EQ_I64(hs_supervisor_load_dirs(sup, &dirs, summary, sizeof(summary)), 0);
    HS_EQ_I64(hs_supervisor_load_dirs(sup, &dirs, summary, sizeof(summary)), 0);
    /* Already-loaded names are skipped, not counted as rejects. */
    HS_CHECK(strstr(summary, "0 loaded") != NULL);
    HS_CHECK(strstr(summary, "1 masked") != NULL);
    HS_EQ_I64((long)hs_supervisor_service_count(sup), 2);
    hs_supervisor_free(sup);
    hs_loop_destroy(loop);
}

static void test_scan_missing_dirs(void)
{
    struct hs_unit_dirs dirs = { "/nonexistent/helmsman", "/nonexistent/lib" };
    struct hs_strvec names = { NULL, 0 };
    char summary[128] = "";

    /* No directories is an empty set, not an error: a fresh machine has no
     * /usr/lib/helmsman until something is installed there. */
    HS_EQ_I64(hs_unit_scan(&dirs, &names), 0);
    HS_EQ_I64((long)names.len, 0);

    {
        struct hs_loop *loop = hs_loop_new();
        struct hs_supervisor *sup = NULL;

        HS_REQUIRE(loop != NULL);
        HS_REQUIRE(hs_supervisor_new(loop, &sup) == 0);
        HS_EQ_I64(hs_supervisor_load_dirs(sup, &dirs, summary,
                                          sizeof(summary)), 0);
        HS_CHECK(strstr(summary, "0 loaded") != NULL);
        hs_supervisor_free(sup);
        hs_loop_destroy(loop);
    }
}

int main(void)
{
    static const struct {
        const char *name;
        void (*fn)(void);
    } cases[] = {
        { "load-dirs", test_load_dirs },
        { "load-dirs-twice", test_load_dirs_twice },
        { "missing-dirs", test_scan_missing_dirs },
    };
    size_t i;

    for (i = 0; i < HS_ARRAY_LEN(cases); i++) {
        fresh();
        cases[i].fn();
        cleanup();
    }
    if (hs_test_failures() > 0) {
        (void)fprintf(stderr, "%d checks failed\n", hs_test_failures());
        return 1;
    }
    (void)printf("%zu cases passed\n", HS_ARRAY_LEN(cases));
    return 0;
}
