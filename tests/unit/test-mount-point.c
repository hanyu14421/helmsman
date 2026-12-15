/*
 * The mount point question, asked of a kernel that answers it.
 *
 * Every mount here is private to a namespace this test creates, so nothing
 * leaks onto the machine running it and nothing on that machine can be
 * disturbed. That is also why the test skips rather than stubs: a fake mount
 * would answer "is it mounted?" out of its own bookkeeping, and the whole point
 * is that the answer comes from the kernel.
 */
#include "framework/hs_test.h"

#include "helmsman/mount.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <sys/mount.h>
#include <sys/syscall.h>
#include <sys/stat.h>
#include <sys/vfs.h>

/* glibc hides unshare() and CLONE_NEWNS behind _GNU_SOURCE, which this project
 * does not take, so the call goes through syscall() the way pidfd does in
 * src/boot/leftover-proc.c. The flag is a stable ABI number. */
extern long syscall(long number, ...);
#ifndef SYS_unshare
#define SYS_unshare 272
#endif
#define HS_CLONE_NEWNS 0x00020000
#define HS_CLONE_NEWUSER 0x10000000

static char root[256];
static char why[256];

/* 0 = not tried, 1 = ready, -1 = this machine cannot run these tests. */
static int state;

/* Root in a namespace of our own is what makes the mounts below private. Two
 * ways to get there, tried in that order because the second is a workaround:
 * for root, a mount namespace; for everyone else, a user namespace first,
 * which hands us CAP_SYS_ADMIN over what is inside it. The second is how the
 * test runs on a developer's box and in a container that forbids CLONE_NEWNS
 * but allows CLONE_NEWUSER -- without it there is nothing to run. */
static bool put(const char *path, const char *text)
{
    int fd = open(path, O_WRONLY | O_CLOEXEC);
    bool ok;

    if (fd < 0)
        return false;
    ok = write(fd, text, strlen(text)) == (ssize_t)strlen(text);
    close(fd);
    return ok;
}

static bool enter_userns(void)
{
    /* Read before the unshare: inside the new namespace we are already nobody
     * until the map exists, so asking afterwards maps the wrong number and the
     * kernel refuses it. */
    unsigned uid = (unsigned)geteuid();
    unsigned gid = (unsigned)getegid();
    char map[64];

    if (syscall(SYS_unshare, HS_CLONE_NEWUSER) != 0)
        return false;
    /* Nothing is mapped by default, so we would be nobody with full
     * capabilities. Map ourselves to 0 and the namespace looks like a machine
     * whose only user is root. setgroups has to be given up first, or the gid
     * map is refused. */
    (void)put("/proc/self/setgroups", "deny");
    (void)snprintf(map, sizeof(map), "0 %u 1", uid);
    if (!put("/proc/self/uid_map", map))
        return false;
    (void)snprintf(map, sizeof(map), "0 %u 1", gid);
    if (!put("/proc/self/gid_map", map))
        return false;
    return geteuid() == 0;
}

static bool enter_private_ns(void)
{
    if (syscall(SYS_unshare, HS_CLONE_NEWNS) != 0) {
        if (!enter_userns())
            return false;
        if (syscall(SYS_unshare, HS_CLONE_NEWNS) != 0)
            return false;
    }
    /* Without this the new namespace would still write through to the parent's
     * mount table; making it private is what keeps the test harmless. */
    return mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) == 0;
}

static int setup(void)
{
    char tmpl[] = "/tmp/hs-mount-point-XXXXXX";

    if (state != 0)
        return state > 0;
    state = -1;
    /* Mounting is the subject here, so a machine that forbids it cannot test
     * it: skipping says so, and a stub would report its own bookkeeping back
     * as if it were the kernel's answer. */
    if (!enter_private_ns()) {
        (void)snprintf(why, sizeof(why),
                       "cannot get a private mount namespace: %s",
                       strerror(errno));
        return 0;
    }
    if (!mkdtemp(tmpl)) {
        (void)snprintf(why, sizeof(why), "mkdtemp: %s", strerror(errno));
        return 0;
    }
    (void)snprintf(root, sizeof(root), "%s", tmpl);
    state = 1;
    return 1;
}

#define NEED_NS()                                                            \
    do {                                                                     \
        if (!setup())                                                        \
            HS_SKIP(why);                                              \
    } while (0)

static void path(char *out, size_t cap, const char *leaf)
{
    (void)snprintf(out, cap, "%s/%s", root, leaf);
}

static void make_dir(const char *p)
{
    HS_CHECK_MSG(mkdir(p, 0755) == 0, "%s", p);
}

static void make_file(const char *p)
{
    int fd = open(p, O_CREAT | O_WRONLY | O_CLOEXEC, 0644);

    HS_CHECK_MSG(fd >= 0, "%s", p);
    if (fd >= 0)
        close(fd);
}

static void test_tmpfs(void)
{
    struct statfs here;
    struct statfs under;
    char sub[320];

    NEED_NS();
    /* Before anything is mounted, root is a plain directory on /tmp. */
    HS_EQ_I64(hs_mount_point(root), 0);

    HS_CHECK_MSG(mount("none", root, "tmpfs", 0, "mode=0755") == 0, "%s",
                 strerror(errno));
    HS_EQ_I64(hs_mount_point(root), 1);

    /* A directory inside the mount shares its type and device with the mount
     * point itself and is still not one: the assertion the device number rule
     * cannot make, and the reason that rule is only a fallback. */
    path(sub, sizeof(sub), "sub");
    make_dir(sub);
    HS_CHECK(statfs(root, &here) == 0);
    HS_CHECK(statfs(sub, &under) == 0);
    HS_EQ_U64((unsigned long long)here.f_type,
              (unsigned long long)under.f_type);
    HS_EQ_I64(hs_mount_point(sub), 0);
    /* "/" is a mount point even in a namespace where it is nobody's root. */
    HS_EQ_I64(hs_mount_point("/"), 1);

    HS_CHECK_MSG(umount2(root, 0) == 0, "%s", strerror(errno));
    HS_EQ_I64(hs_mount_point(root), 0);
}

static void test_bind(void)
{
    char dir[320];
    char dst[320];
    char file[320];
    char dstfile[320];
    struct statfs a;
    struct statfs b;

    NEED_NS();
    path(dir, sizeof(dir), "bsrc");
    path(dst, sizeof(dst), "bdst");
    path(file, sizeof(file), "fsrc");
    path(dstfile, sizeof(dstfile), "fdst");
    make_dir(dir);
    make_dir(dst);
    make_file(file);
    make_file(dstfile);

    /* A bind mount inherits the device number and filesystem type of what it
     * binds, so both cheap rules say "not mounted". */
    HS_CHECK_MSG(mount(dir, dst, NULL, MS_BIND, NULL) == 0, "%s",
                 strerror(errno));
    HS_EQ_I64(hs_mount_point(dst), 1);
    HS_CHECK(statfs(dir, &a) == 0);
    HS_CHECK(statfs(dst, &b) == 0);
    HS_EQ_U64((unsigned long long)a.f_type, (unsigned long long)b.f_type);

    /* And onto a file, where the old rule's parent comparison says nothing at
     * all. */
    HS_CHECK_MSG(mount(file, dstfile, NULL, MS_BIND, NULL) == 0, "%s",
                 strerror(errno));
    HS_EQ_I64(hs_mount_point(dstfile), 1);

    HS_CHECK_MSG(umount2(dstfile, 0) == 0, "%s", strerror(errno));
    HS_EQ_I64(hs_mount_point(dstfile), 0);
    HS_CHECK_MSG(umount2(dst, 0) == 0, "%s", strerror(errno));
    HS_EQ_I64(hs_mount_point(dst), 0);
}

static void test_what_is_mounted(void)
{
    struct hs_mount_info info;
    char at[320];
    char under[320];

    NEED_NS();
    path(at, sizeof(at), "info");
    path(under, sizeof(under), "info/inside");
    make_dir(at);
    HS_CHECK_MSG(mount("none", at, "tmpfs", 0, "mode=0755") == 0, "%s",
                 strerror(errno));
    make_dir(under);

    memset(&info, 0xff, sizeof(info));
    HS_EQ_I64(hs_mount_info(at, &info), 1);
    HS_EQ_STR(info.where, at);
    HS_EQ_STR(info.fstype, "tmpfs");
    HS_CHECK(info.what[0] != '\0');
    /* A directory inside a mount is not itself a mount, and a prefix match
     * would wrongly report one. */
    HS_EQ_I64(hs_mount_info(under, &info), 0);
    HS_EQ_I64(hs_mount_info("/nonexistent-for-helmsman-tests", &info), 0);

    HS_CHECK_MSG(umount2(at, 0) == 0, "%s", strerror(errno));
    /* Once it is gone the record is gone too: the answer describes the present
     * state of the machine, not a history of it. */
    HS_EQ_I64(hs_mount_info(at, &info), 0);
}

static void test_where_ok(void)
{
    char sub[320];
    char link[320];

    NEED_NS();
    path(sub, sizeof(sub), "wsub");
    path(link, sizeof(link), "wlink");
    make_dir(sub);

    HS_EQ_I64(hs_mount_where_ok("/"), 0);
    HS_EQ_I64(hs_mount_where_ok(root), 0);
    HS_EQ_I64(hs_mount_where_ok(sub), 0);
    /* Not there yet is fine: the unit creates it. */
    HS_EQ_I64(hs_mount_where_ok("/nonexistent-for-helmsman-tests/x"), 0);

    /* One mount point, one name: anything that would give it a second spelling
     * is refused rather than normalised, because the unit name is derived from
     * the string the administrator wrote. */
    HS_EQ_ERR(hs_mount_where_ok("tmp/x"), EINVAL);
    HS_EQ_ERR(hs_mount_where_ok("/tmp//x"), EINVAL);
    HS_EQ_ERR(hs_mount_where_ok("/tmp/./x"), EINVAL);
    HS_EQ_ERR(hs_mount_where_ok("/tmp/../x"), EINVAL);
    HS_EQ_ERR(hs_mount_where_ok("/tmp/x/"), EINVAL);
    HS_EQ_ERR(hs_mount_where_ok(""), EINVAL);

    /* A symlink cannot be owned: mountinfo reports the target's name, so the
     * unit could never find its own mount again. */
    HS_CHECK_MSG(mount("none", root, "tmpfs", 0, "mode=0755") == 0, "%s",
                 strerror(errno));
    HS_CHECK_MSG(symlink(root, link) == 0, "%s", strerror(errno));
    HS_EQ_ERR(hs_mount_where_ok(link), ELOOP);

    /* And the identity question is asked about the link itself, never through
     * it -- which is exactly why a link is not a mount point while its target
     * is one. */
    HS_EQ_I64(hs_mount_point(root), 1);
    HS_EQ_I64(hs_mount_point(link), 0);
    HS_CHECK_MSG(umount2(root, 0) == 0, "%s", strerror(errno));
}

static void test_fallback(void)
{
    char sub[320];

    NEED_NS();
    /* The old rule and the new one agree on a plain mount and a plain
     * directory; they differ on the bind mount above, which is why the
     * fallback is for kernels that cannot answer at all, and warns there. */
    HS_CHECK_MSG(mount("none", root, "tmpfs", 0, "mode=0755") == 0, "%s",
                 strerror(errno));
    path(sub, sizeof(sub), "fsub");
    make_dir(sub);
    HS_EQ_I64(hs_mount_point_fallback(root), 1);
    HS_EQ_I64(hs_mount_point_fallback(sub), 0);
    HS_EQ_I64(hs_mount_point_fallback("/"), 1);
    HS_CHECK_MSG(umount2(root, 0) == 0, "%s", strerror(errno));
}

int main(int argc, char **argv)
{
    static const struct hs_test_case cases[] = {
        { "tmpfs", test_tmpfs },
        { "bind", test_bind },
        { "what-is-mounted", test_what_is_mounted },
        { "where-ok", test_where_ok },
        { "fallback", test_fallback },
    };

    return hs_test_run(cases, HS_ARRAY_LEN(cases), argc, argv);
}
