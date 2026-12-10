/* enable / disable / mask / unmask against a temporary tree.
 *
 * Every assertion is about files a human could inspect: a link exists, it
 * points at ../foo.service, it is gone. Nothing here starts a service, which
 * is the point of keeping install separate from the supervisor. */
#include "helmsman/install.h"
#include "helmsman/str.h"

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
static struct hs_unit_dirs dirs;

static void write_file(const char *path, const char *text)
{
    FILE *f = fopen(path, "w");

    HS_REQUIRE(f != NULL);
    (void)fputs(text, f);
    (void)fclose(f);
}

static void fresh(void)
{
    char tmpl[] = "/tmp/hsinstXXXXXX";
    char *p = mkdtemp(tmpl);
    char cmd[512];

    HS_REQUIRE(p != NULL);
    (void)snprintf(root, sizeof(root), "%s", p);
    (void)snprintf(etc, sizeof(etc), "%s/etc", root);
    (void)snprintf(lib, sizeof(lib), "%s/lib", root);
    HS_REQUIRE(mkdir(etc, 0755) == 0);
    HS_REQUIRE(mkdir(lib, 0755) == 0);
    dirs.etc = etc;
    dirs.lib = lib;
    (void)snprintf(cmd, sizeof(cmd), "%s/a.service", lib);
    write_file(cmd,
               "[Unit]\nDescription=a\n[Service]\nType=internal\n"
               "[Install]\nWantedBy=local-fs\n");
    (void)snprintf(cmd, sizeof(cmd), "%s/plain.service", lib);
    write_file(cmd, "[Service]\nType=internal\n");
    (void)snprintf(cmd, sizeof(cmd), "%s/local.service", etc);
    write_file(cmd,
               "[Service]\nType=internal\n[Install]\nWantedBy=local-fs\n");
}

static void cleanup(void)
{
    char cmd[512];

    (void)snprintf(cmd, sizeof(cmd), "rm -rf %s", root);
    (void)system(cmd);
}

static bool exists(const char *path)
{
    struct stat st;

    return lstat(path, &st) == 0;
}

/* A name without the suffix is accepted; one with a slash is not. */
static void test_names(void)
{
    char buf[64];

    HS_CHECK(hs_unit_name_normalize("foo", buf, sizeof(buf)));
    HS_CHECK(strcmp(buf, "foo.service") == 0);
    HS_CHECK(hs_unit_name_normalize("foo.service", buf, sizeof(buf)));
    HS_CHECK(strcmp(buf, "foo.service") == 0);
    HS_CHECK(!hs_unit_name_normalize("a/b", buf, sizeof(buf)));
    HS_CHECK(!hs_unit_name_normalize("", buf, sizeof(buf)));
    HS_CHECK(!hs_unit_name_normalize("foo", buf, 4));
}

static void test_resolve(void)
{
    char path[512];

    HS_EQ_I64(hs_unit_resolve(&dirs, "a", path, sizeof(path)), 0);
    HS_CHECK(strstr(path, "/lib/a.service") != NULL);
    /* /etc wins when both exist. */
    (void)snprintf(path, sizeof(path), "%s/a.service", etc);
    write_file(path, "[Service]\nType=internal\n");
    HS_EQ_I64(hs_unit_resolve(&dirs, "a", path, sizeof(path)), 0);
    HS_CHECK(strstr(path, etc) == path);
    HS_EQ_I64(hs_unit_resolve(&dirs, "missing", path, sizeof(path)), -ENOENT);
    HS_EQ_I64(hs_unit_resolve(&dirs, "bad/name", path, sizeof(path)), -EINVAL);
}

static void test_enable_disable(void)
{
    char link[512];
    char target[64];
    char msg[192] = "";
    struct hs_strvec wanted = { NULL, 0 };
    ssize_t n;

    HS_EQ_I64(hs_strvec_push_dup(&wanted, "local-fs"), 0);
    HS_EQ_I64(hs_unit_enable(&dirs, "a", &wanted, msg, sizeof(msg)), 0);
    (void)snprintf(link, sizeof(link), "%s/local-fs.wants/a.service", etc);
    HS_CHECK(strstr(msg, "1 new link") != NULL);
    n = readlink(link, target, sizeof(target) - 1);
    HS_CHECK(n > 0);
    target[n > 0 ? n : 0] = '\0';
    /* A vendor unit is pointed at by absolute path: the link lives in /etc,
     * the file does not. */
    HS_CHECK(strncmp(target, lib, strlen(lib)) == 0);

    /* Enabling twice is a no-op, not an error and not a duplicate. */
    HS_EQ_I64(hs_unit_enable(&dirs, "a", &wanted, msg, sizeof(msg)), 0);
    HS_CHECK(strstr(msg, "0 new links") != NULL);

    /* A unit in /etc gets the relative form so the tree stays portable. */
    hs_strvec_clear(&wanted);
    HS_EQ_I64(hs_strvec_push_dup(&wanted, "local-fs"), 0);
    HS_EQ_I64(hs_unit_enable(&dirs, "local", &wanted, msg, sizeof(msg)), 0);
    (void)snprintf(link, sizeof(link), "%s/local-fs.wants/local.service", etc);
    n = readlink(link, target, sizeof(target) - 1);
    if (n > 0)
        target[n] = '\0';
    HS_CHECK(n == 16 && strcmp(target, "../local.service") == 0);

    HS_EQ_I64(hs_unit_disable(&dirs, "a", msg, sizeof(msg)), 0);
    HS_CHECK(strstr(msg, "1 link removed") != NULL);
    (void)snprintf(link, sizeof(link), "%s/local-fs.wants/a.service", etc);
    HS_CHECK(!exists(link));
    /* The relative link of the /etc unit names the unit that is *there*, not
     * the shadowed vendor file. */
    (void)snprintf(link, sizeof(link), "%s/local-fs.wants/local.service", etc);
    HS_CHECK(exists(link));
    hs_strvec_clear(&wanted);
}

static void test_disable_removes_both(void)
{
    char msg[192];
    char link[512];

    (void)snprintf(link, sizeof(link), "%s/local-fs.wants",
                   etc);
    (void)mkdir(link, 0755);
    (void)snprintf(link, sizeof(link), "%s/local-fs.wants/a.service", etc);
    HS_REQUIRE(symlink("../a.service", link) == 0);
    HS_EQ_I64(hs_unit_disable(&dirs, "a", msg, sizeof(msg)), 0);
    HS_CHECK(strstr(msg, "1 link removed") != NULL);
    HS_CHECK(!exists(link));
    /* Nothing left to remove is a statement, not a failure. */
    HS_EQ_I64(hs_unit_disable(&dirs, "a", msg, sizeof(msg)), 0);
    HS_CHECK(strstr(msg, "not enabled") != NULL);
}

static void test_enable_refusals(void)
{
    char msg[192];
    struct hs_strvec none = { NULL, 0 };
    struct hs_strvec bad = { NULL, 0 };

    HS_EQ_I64(hs_unit_enable(&dirs, "missing", &none, msg, sizeof(msg)),
              -ENOENT);
    HS_EQ_I64(hs_unit_enable(&dirs, "plain", &none, msg, sizeof(msg)), -EINVAL);
    HS_CHECK(strstr(msg, "no [Install] WantedBy") != NULL);
    HS_EQ_I64(hs_strvec_push_dup(&bad, "a/b"), 0);
    HS_EQ_I64(hs_unit_enable(&dirs, "plain", &bad, msg, sizeof(msg)), -EINVAL);
    HS_CHECK(strstr(msg, "bad unit") != NULL);
    hs_strvec_clear(&bad);
}

static void test_mask_unmask(void)
{
    char path[512];
    char msg[192];

    (void)snprintf(path, sizeof(path), "%s/a.service", etc);
    HS_EQ_I64(hs_unit_mask(&dirs, "a", msg, sizeof(msg)), 0);
    HS_CHECK(hs_unit_masked_path(path));
    HS_EQ_I64(hs_unit_mask(&dirs, "a", msg, sizeof(msg)), 0);
    HS_CHECK(strstr(msg, "already masked") != NULL);

    /* A masked unit cannot be enabled: the link would say "start this" about
     * something the operator switched off on purpose. */
    {
        struct hs_strvec wanted = { NULL, 0 };

        HS_EQ_I64(hs_strvec_push_dup(&wanted, "local-fs"), 0);
        HS_EQ_I64(hs_unit_enable(&dirs, "a", &wanted, msg, sizeof(msg)),
                  -EINVAL);
        HS_CHECK(strstr(msg, "masked") != NULL);
        hs_strvec_clear(&wanted);
    }

    HS_EQ_I64(hs_unit_unmask(&dirs, "a", msg, sizeof(msg)), 0);
    HS_CHECK(!exists(path));
    HS_EQ_I64(hs_unit_unmask(&dirs, "a", msg, sizeof(msg)), 0);
    HS_CHECK(strstr(msg, "not masked") != NULL);
}

static void test_mask_refuses_real_file(void)
{
    char path[512];
    char msg[192];

    (void)snprintf(path, sizeof(path), "%s/local.service", etc);
    HS_EQ_I64(hs_unit_mask(&dirs, "local", msg, sizeof(msg)), -EEXIST);
    HS_CHECK(strstr(msg, "real file") != NULL);
    HS_CHECK(exists(path)); /* and it is still there */
}

static void test_scan_and_state(void)
{
    struct hs_strvec names = { NULL, 0 };
    char state[32];

    /* A masked unit is still a name the scanner reports; the loader is what
     * decides to skip it. */
    HS_EQ_I64(hs_unit_scan(&dirs, &names), 0);
    HS_EQ_I64((long)names.len, 3);
    HS_CHECK(strcmp(names.items[0], "a.service") == 0);
    HS_CHECK(strcmp(names.items[1], "local.service") == 0);
    HS_CHECK(strcmp(names.items[2], "plain.service") == 0);

    hs_unit_install_state(&dirs, "a", state, sizeof(state));
    HS_CHECK(strcmp(state, "disabled") == 0);
    {
        struct hs_strvec wanted = { NULL, 0 };

        HS_EQ_I64(hs_strvec_push_dup(&wanted, "local-fs"), 0);
        HS_EQ_I64(hs_unit_enable(&dirs, "a", &wanted, state, sizeof(state)), 0);
        hs_strvec_clear(&wanted);
    }
    hs_unit_install_state(&dirs, "a", state, sizeof(state));
    HS_CHECK(strcmp(state, "enabled") == 0);
    HS_EQ_I64(hs_unit_mask(&dirs, "a", state, sizeof(state)), 0);
    hs_unit_install_state(&dirs, "a", state, sizeof(state));
    HS_CHECK(strcmp(state, "masked") == 0);
    hs_strvec_clear(&names);
}

static void test_wants_links(void)
{
    char dir[400];
    char link[512];
    struct hs_strvec got = { NULL, 0 };

    (void)snprintf(dir, sizeof(dir), "%s/local-fs.wants", etc);
    HS_REQUIRE(mkdir(dir, 0755) == 0);
    (void)snprintf(link, sizeof(link), "%s/a.service", dir);
    HS_REQUIRE(symlink("../../lib/a.service", link) == 0);
    HS_EQ_I64(hs_unit_wants_links(&dirs, "local-fs", &got), 0);
    HS_EQ_I64((long)got.len, 1);
    HS_CHECK(strcmp(got.items[0], "a.service") == 0);
    hs_strvec_clear(&got);
    HS_EQ_I64(hs_unit_wants_links(&dirs, "nowhere", &got), 0);
    HS_EQ_I64((long)got.len, 0);
}

/* Every verb refuses a name it cannot turn into a file name, with the same
 * words: "not a unit name". A typo must not create a file with a slash in it. */
static void test_bad_names(void)
{
    char msg[192];
    struct hs_strvec wanted = { NULL, 0 };
    struct hs_strvec got = { NULL, 0 };
    struct hs_unit_dirs d;

    hs_unit_dirs_default(&d);
    HS_CHECK(strcmp(d.etc, HS_UNIT_DIR_ETC) == 0);
    HS_CHECK(strcmp(d.lib, HS_UNIT_DIR_LIB) == 0);
    HS_EQ_I64(hs_unit_enable(&dirs, "a/b", &wanted, msg, sizeof(msg)), -EINVAL);
    HS_CHECK(strstr(msg, "not a unit name") != NULL);
    HS_EQ_I64(hs_unit_disable(&dirs, "a/b", msg, sizeof(msg)), -EINVAL);
    HS_EQ_I64(hs_unit_mask(&dirs, "a/b", msg, sizeof(msg)), -EINVAL);
    HS_EQ_I64(hs_unit_unmask(&dirs, "a/b", msg, sizeof(msg)), -EINVAL);
    HS_EQ_I64(hs_unit_wants_links(&dirs, "a/b", &got), -EINVAL);
    HS_EQ_I64(hs_unit_enable(&dirs, "a/b", &wanted, msg, sizeof(msg)), -EINVAL);
    hs_unit_install_state(&dirs, "a/b", msg, sizeof(msg));
    HS_CHECK(strcmp(msg, "unknown") == 0);
}

int main(void)
{
    static const struct {
        const char *name;
        void (*fn)(void);
    } cases[] = {
        { "names", test_names },
        { "resolve", test_resolve },
        { "enable-disable", test_enable_disable },
        { "disable-removes", test_disable_removes_both },
        { "enable-refusals", test_enable_refusals },
        { "mask-unmask", test_mask_unmask },
        { "mask-real-file", test_mask_refuses_real_file },
        { "scan-and-state", test_scan_and_state },
        { "wants-links", test_wants_links },
        { "bad-names", test_bad_names },
    };
    size_t i;

    for (i = 0; i < HS_ARRAY_LEN(cases); i++) {
        fresh();
        cases[i].fn();
        cleanup();
    }
    (void)printf("%zu cases passed\n", HS_ARRAY_LEN(cases));
    return 0;
}
