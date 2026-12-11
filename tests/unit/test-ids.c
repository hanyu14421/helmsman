/*
 * S6: machine-id. The id is generated once per machine and then reused; the
 * volatile copy in /run exists so a boot that cannot write /etc still has an id
 * services can read. Between the two, "generate" must happen exactly once and
 * "reuse" must never rewrite -- the whole point of a machine id is that it does
 * not change.
 */
#include "helmsman/boot.h"
#include "helmsman/file.h"

#include "framework/hs_test.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static char root[256];

static void fresh(void)
{
    char tmpl[] = "/tmp/hsidsXXXXXX";
    char *p = mkdtemp(tmpl);

    HS_REQUIRE(p != NULL);
    (void)snprintf(root, sizeof(root), "%s", p);
}

static void cleanup(void)
{
    char cmd[512];

    (void)snprintf(cmd, sizeof(cmd), "rm -rf %s", root);
    HS_REQUIRE(system(cmd) == 0);
}

static const struct hs_stage *stage_by_id(const char *id)
{
    size_t n = 0;
    const struct hs_stage *all = hs_boot_stages(&n);
    size_t i;

    for (i = 0; i < n; i++) {
        if (strcmp(all[i].id, id) == 0)
            return &all[i];
    }
    return NULL;
}

static char *read_rooted(const char *rel, size_t *len)
{
    char path[512];

    (void)snprintf(path, sizeof(path), "%s%s", root, rel);
    return hs_file_read(path, 4096, len);
}

static bool looks_like_id(const char *s)
{
    size_t i;

    if (!s || strlen(s) != 32)
        return false;
    for (i = 0; i < 32; i++) {
        if (!((s[i] >= '0' && s[i] <= '9') || (s[i] >= 'a' && s[i] <= 'f')))
            return false;
    }
    return true;
}

static void test_generate(void)
{
    struct hs_boot b = { .root = root };
    const struct hs_stage *s6 = stage_by_id("S6");
    char *volatile_id;
    char *etc_id;
    size_t vlen = 0;
    size_t elen = 0;

    HS_REQUIRE(s6 != NULL);
    HS_REQUIRE(s6->pre != NULL && s6->exec != NULL && s6->verify != NULL);
    fresh();

    /* Nothing on disk: the stage wants to run, and says so. */
    HS_EQ_I64(s6->pre(&b), 0);
    HS_EQ_I64(s6->exec(&b), 0);

    volatile_id = read_rooted("/run/machine-id", &vlen);
    HS_REQUIRE(volatile_id != NULL);
    HS_CHECK(looks_like_id(volatile_id));

    /* Both copies are the same id: services read one or the other. */
    etc_id = read_rooted("/etc/machine-id", &elen);
    HS_REQUIRE(etc_id != NULL);
    HS_EQ_STR(etc_id, volatile_id);

    /* The id is 0444: anyone may read it, nobody may change it by accident. */
    {
        char path[512];
        struct stat st;

        (void)snprintf(path, sizeof(path), "%s/etc/machine-id", root);
        HS_EQ_I64(stat(path, &st), 0);
        HS_EQ_I64((long)(st.st_mode & 0777), 0444);
    }

    /* With the id on disk the stage steps aside instead of generating a new
     * one -- a machine that renames itself every boot is worse than one that
     * never had a name. */
    HS_EQ_I64(s6->pre(&b), 1);
    HS_EQ_I64(s6->verify(&b), 0);

    free(volatile_id);
    free(etc_id);
    cleanup();
}

/* A stray file in the way of the id is not an id: short, or not hex, or both. */
static void test_not_an_id(void)
{
    struct hs_boot b = { .root = root };
    const struct hs_stage *s6 = stage_by_id("S6");
    char path[512];
    int fd;

    HS_REQUIRE(s6 != NULL);
    fresh();
    (void)snprintf(path, sizeof(path), "%s/etc", root);
    HS_REQUIRE(mkdir(path, 0755) == 0);
    (void)snprintf(path, sizeof(path), "%s/etc/machine-id", root);
    fd = open(path, O_CREAT | O_WRONLY | O_CLOEXEC, 0644);
    HS_REQUIRE(fd >= 0);
    HS_EQ_I64(write(fd, "not-a-machine-id\n", 17), 17);
    (void)close(fd);

    /* The junk does not count as an id, so the stage runs and replaces it. */
    HS_EQ_I64(s6->pre(&b), 0);
    HS_EQ_I64(s6->exec(&b), 0);
    {
        char *id = NULL;
        size_t len = 0;

        id = read_rooted("/etc/machine-id", &len);
        HS_REQUIRE(id != NULL);
        HS_CHECK(looks_like_id(id));
        free(id);
    }
    cleanup();
}

int main(int argc, char **argv)
{
    static const struct hs_test_case cases[] = {
        { "generate", test_generate },
        { "not-an-id", test_not_an_id },
    };

    return hs_test_run(cases, HS_ARRAY_LEN(cases), argc, argv);
}
