/* Container detection against a fake root: each probe, in the order the
 * contract fixes (DESIGN 12.1). */
#include "helmsman/boot.h"

#include "framework/hs_test.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <sys/stat.h>

static char root[256];

static void make(const char *rel, const char *content, size_t len)
{
    char path[512];
    int fd;

    (void)snprintf(path, sizeof(path), "%s%s", root, rel);
    fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    HS_REQUIRE(fd >= 0);
    if (len > 0)
        HS_REQUIRE(write(fd, content, len) == (ssize_t)len);
    (void)close(fd);
}

static void make_text(const char *rel, const char *text)
{
    make(rel, text, strlen(text));
}

static void make_dir(const char *rel)
{
    char path[512];

    (void)snprintf(path, sizeof(path), "%s%s", root, rel);
    HS_REQUIRE(mkdir(path, 0755) == 0);
}

static void fresh(void)
{
    char tmpl[] = "/tmp/hsvirtXXXXXX";
    char *p = mkdtemp(tmpl);

    HS_REQUIRE(p != NULL);
    (void)snprintf(root, sizeof(root), "%s", p);
    /* The probes that matter are all below directories we must create. */
    make_dir("/run");
    make_dir("/run/host");
    make_dir("/run/helmsman");
    make_dir("/proc");
    make_dir("/proc/1");
    make_dir("/etc");
}

static void cleanup(void)
{
    char cmd[512];

    (void)snprintf(cmd, sizeof(cmd), "rm -rf %s", root);
    if (system(cmd) != 0)
        return;
}

static void detect(struct hs_virt_info *out, bool pid1, const char *env)
{
    struct hs_virt_probe probe = {
        .root = root,
        .am_pid1 = pid1,
        .container_env = env,
    };

    hs_virt_detect(&probe, out);
}

static void test_bare_metal(void)
{
    struct hs_virt_info v;

    fresh();
    detect(&v, false, NULL);
    HS_EQ_I64(v.kind, HS_VIRT_NONE);
    HS_CHECK(!v.in_chroot);
    HS_CHECK(!v.in_initrd);
    cleanup();
}

static void test_host_manager_file(void)
{
    struct hs_virt_info v;

    fresh();
    make_text("/run/host/container-manager", "docker\n");
    detect(&v, false, NULL);
    HS_EQ_I64(v.kind, HS_VIRT_DOCKER);
    cleanup();
}

static void test_pid1_env_is_authoritative(void)
{
    struct hs_virt_info v;

    fresh();
    /* An empty container= as pid 1 means "no container", and it outranks the
     * dot files below it. */
    make_text("/.dockerenv", "");
    detect(&v, true, "");
    HS_EQ_I64(v.kind, HS_VIRT_NONE);

    detect(&v, true, "podman");
    HS_EQ_I64(v.kind, HS_VIRT_PODMAN);

    /* Outside pid 1 the same variable is not trusted. */
    detect(&v, false, "podman");
    HS_EQ_I64(v.kind, HS_VIRT_DOCKER);
    cleanup();
}

static void test_own_marker_file(void)
{
    struct hs_virt_info v;

    fresh();
    make_text("/run/helmsman/container", "lxc");
    detect(&v, false, NULL);
    HS_EQ_I64(v.kind, HS_VIRT_LXC);
    cleanup();
}

static void test_pid1_environ(void)
{
    struct hs_virt_info v;

    fresh();
    /* NUL-separated, like the real file. */
    make("/proc/1/environ", "PATH=/bin\0container=systemd-nspawn\0HOME=/root\0",
         45);
    detect(&v, false, NULL);
    HS_EQ_I64(v.kind, HS_VIRT_SYSTEMD_NSPAWN);
    cleanup();
}

static void test_dot_files_order(void)
{
    struct hs_virt_info v;

    fresh();
    make_text("/.dockerenv", "");
    detect(&v, false, NULL);
    HS_EQ_I64(v.kind, HS_VIRT_DOCKER);

    make_text("/run/.containerenv", "");
    detect(&v, false, NULL);
    HS_EQ_I64(v.kind, HS_VIRT_PODMAN);
    cleanup();
}

static void test_pid_namespace(void)
{
    struct hs_virt_info v;
    char self[512];
    char init[512];

    fresh();
    make_dir("/proc/self");
    make_dir("/proc/self/ns");
    make_dir("/proc/1/ns");
    make_text("/proc/self/ns/pid", "pid:[4026531836]");
    (void)snprintf(self, sizeof(self), "%s/proc/self/ns/pid", root);
    (void)snprintf(init, sizeof(init), "%s/proc/1/ns/pid", root);
    /* Same namespace is the same inode, so this has to be a link, not a copy. */
    HS_REQUIRE(link(self, init) == 0);
    detect(&v, false, NULL);
    HS_EQ_I64(v.kind, HS_VIRT_NONE);

    /* A private namespace shows up as a different inode. A directory in its
     * place guarantees that without relying on inode reuse. */
    HS_REQUIRE(unlink(init) == 0);
    make_dir("/proc/1/ns/pid");
    detect(&v, false, NULL);
    HS_EQ_I64(v.kind, HS_VIRT_OTHER);
    cleanup();
}

static void test_chroot_and_initrd(void)
{
    struct hs_virt_info v;

    fresh();
    make_text("/etc/initrd-release", "");
    detect(&v, false, NULL);
    HS_CHECK(v.in_initrd);
    HS_CHECK(!v.in_chroot);

    /* /proc/1/root pointing at a different inode is a chroot. */
    make_text("/proc/1/root", "");
    detect(&v, false, NULL);
    HS_CHECK(v.in_chroot);
    cleanup();
}

static void test_bare_metal_manager_rule(void)
{
    struct hs_virt_info v;

    fresh();
    detect(&v, true, NULL);
    HS_CHECK(hs_virt_is_bare_metal_manager(&v));

    make_text("/run/.containerenv", "");
    detect(&v, true, NULL);
    HS_CHECK(!hs_virt_is_bare_metal_manager(&v));
    cleanup();
}

/* The rule that keeps a development run from mounting over the machine it
 * runs on. Only four answers matter, and a test tree always wins. */
static void test_may_mount_root(void)
{
    /* A test tree is never the machine, whoever we are. */
    HS_CHECK(hs_virt_may_mount_root(false, false, false, true));
    HS_CHECK(hs_virt_may_mount_root(true, false, false, true));

    /* PID 1 is the machine's manager: it may. */
    HS_CHECK(hs_virt_may_mount_root(true, false, false, false));

    /* A container fills its own root: it may. */
    HS_CHECK(hs_virt_may_mount_root(false, true, false, false));

    /* A private mount namespace contains the damage: it may. */
    HS_CHECK(hs_virt_may_mount_root(false, false, true, false));

    /* A plain process on the host: it may not. */
    HS_CHECK(!hs_virt_may_mount_root(false, false, false, false));
}

int main(int argc, char **argv)
{
    static const struct hs_test_case cases[] = {
        { "bare-metal", test_bare_metal },
        { "host-manager-file", test_host_manager_file },
        { "pid1-env-authoritative", test_pid1_env_is_authoritative },
        { "own-marker", test_own_marker_file },
        { "pid1-environ", test_pid1_environ },
        { "dot-file-order", test_dot_files_order },
        { "pid-namespace", test_pid_namespace },
        { "chroot-initrd", test_chroot_and_initrd },
        { "bare-metal-manager", test_bare_metal_manager_rule },
        { "may-mount-root", test_may_mount_root },
    };

    return hs_test_run(cases, HS_ARRAY_LEN(cases), argc, argv);
}
