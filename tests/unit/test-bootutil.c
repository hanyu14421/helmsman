/*
 * The boot helpers in src/boot/internal.c, called directly: joining a path
 * under --root=, mkdir -p, and running a child with a deadline. They are
 * internal to the boot stages, but they are where a wrong path or a hung fsck
 * would go unnoticed, so they are tested on their own.
 */
#include "boot/internal.h"

#include "framework/hs_test.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <sys/stat.h>

static void test_path_join(void)
{
    struct hs_boot b = { .root = "/tree" };
    struct hs_boot plain = { .root = NULL };
    struct hs_boot slash = { .root = "/" };
    char buf[64];
    char tiny[4];

    HS_EQ_I64(hs_boot_path(&b, buf, sizeof(buf), "/etc/fstab"), 0);
    HS_EQ_STR(buf, "/tree/etc/fstab");
    /* One slash, not two: "//etc" is a different string in every log. */
    HS_EQ_I64(hs_boot_path(&b, buf, sizeof(buf), "etc/fstab"), 0);
    HS_EQ_STR(buf, "/tree/etc/fstab");

    HS_EQ_I64(hs_boot_path(&plain, buf, sizeof(buf), "/proc"), 0);
    HS_EQ_STR(buf, "/proc");
    HS_EQ_I64(hs_boot_path(&slash, buf, sizeof(buf), "/proc"), 0);
    HS_EQ_STR(buf, "/proc");
    HS_EQ_I64(hs_boot_path(NULL, buf, sizeof(buf), "/proc"), 0);
    HS_EQ_STR(buf, "/proc");

    /* A path that does not fit is an error, never a truncated path that
     * points somewhere else. */
    HS_EQ_I64(hs_boot_path(&b, tiny, sizeof(tiny), "/etc/fstab"),
              -ENAMETOOLONG);
}

static void test_mkdir_p(void)
{
    char tmpl[] = "/tmp/hsbootXXXXXX";
    char *dir = mkdtemp(tmpl);
    char path[256];
    char cmd[300];
    struct stat sb;

    HS_REQUIRE(dir != NULL);
    (void)snprintf(path, sizeof(path), "%s/a/b/c", dir);
    HS_EQ_I64(hs_boot_mkdir_p(path), 0);
    HS_CHECK(stat(path, &sb) == 0 && S_ISDIR(sb.st_mode));
    HS_CHECK(hs_boot_is_dir(path));
    HS_CHECK(hs_boot_is_dir(dir) == true);
    HS_CHECK(!hs_boot_is_dir("/definitely/not/here"));
    /* Already there is success, not EEXIST. */
    HS_EQ_I64(hs_boot_mkdir_p(path), 0);

    HS_EQ_I64(hs_boot_mkdir_p(NULL), -EINVAL);
    HS_EQ_I64(hs_boot_mkdir_p(""), -EINVAL);

    (void)snprintf(cmd, sizeof(cmd), "rm -rf %s", dir);
    if (system(cmd) != 0)
        return;
}

static void test_child_exit_status(void)
{
    /* Mutable arrays: execvp takes char * and -Wwrite-strings makes a literal
     * const, so the cast back would be -Wcast-qual. */
    char a0[] = "true";
    char b0[] = "sh", b1[] = "-c", b2[] = "exit 3";
    char c0[] = "/nonexistent/binary";
    char d0[] = "sh", d1[] = "-c", d2[] = "kill -TERM $$";
    char e0[] = "sleep", e1[] = "5";
    char *ok[] = { a0, NULL };
    char *three[] = { b0, b1, b2, NULL };
    char *missing[] = { c0, NULL };
    char *signalled[] = { d0, d1, d2, NULL };
    char *slow[] = { e0, e1, NULL };

    HS_EQ_I64(hs_boot_run_child(NULL, 1000), -EINVAL);
    HS_EQ_I64(hs_boot_run_child(ok, 10000), 0);
    HS_EQ_I64(hs_boot_run_child(three, 10000), 3);
    /* exec failed: 127 is what a shell reports and what fsck would look like
     * if the tool vanished between the precheck and the run. */
    HS_EQ_I64(hs_boot_run_child(missing, 10000), 127);
    /* Killed by a signal is not an exit status. */
    HS_EQ_I64(hs_boot_run_child(signalled, 10000), -EINTR);
    /* A child that does not finish is killed, and the stage gets ETOIMEDOUT
     * rather than blocking the boot forever. */
    HS_EQ_I64(hs_boot_run_child(slow, 100), -ETIMEDOUT);
}

int main(int argc, char **argv)
{
    static const struct hs_test_case cases[] = {
        { "path-join", test_path_join },
        { "mkdir-p", test_mkdir_p },
        { "child-status", test_child_exit_status },
    };

    return hs_test_run(cases, HS_ARRAY_LEN(cases), argc, argv);
}
