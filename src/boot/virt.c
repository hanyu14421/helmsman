/*
 * "What am I running inside?" -- the question that decides whether a mount is
 * a no-op, whether reboot(2) exists, and whether we are the machine's manager
 * at all.
 *
 * The check order is copied from systemd's detect-virt because each earlier
 * answer is more authoritative than the ones below it, and because the cheap
 * ones must not be trusted first: /.dockerenv exists in images that are only
 * *built* with docker, and a stale marker file anywhere would flip a whole
 * boot path.
 *
 * Every probe reads through a root prefix so tests can build a fake tree.
 */
#include "helmsman/boot.h"
#include "helmsman/file.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* Longest path this file builds; longer than any probe path in DESIGN 12.1. */
#define VIRT_PATH_MAX 256

/* PROC_PID_INIT_INO, include/linux/proc_ns.h: the inode the kernel gives the
 * initial pid namespace. Stable across versions because it is allocated first
 * from a fixed range, and the only number here that is worth writing down --
 * every other namespace gets whatever comes next. */
#define HS_PID_INIT_INO 0xEFFFFFFCUL

static int join(char *out, size_t cap, const char *root, const char *path)
{
    int n;

    if (!root || root[0] == '\0' || strcmp(root, "/") == 0)
        n = snprintf(out, cap, "%s", path);
    else
        n = snprintf(out, cap, "%s%s", root, path);
    if (n < 0 || (size_t)n >= cap) {
        errno = ENAMETOOLONG;
        return -1;
    }
    return 0;
}

static bool exists(const char *root, const char *path)
{
    char full[VIRT_PATH_MAX];
    struct stat st;

    if (join(full, sizeof(full), root, path) != 0)
        return false;
    return stat(full, &st) == 0;
}

/* Reads a small text file and trims whitespace. NULL when unreadable. */
static char *read_trimmed(const char *root, const char *path, size_t max)
{
    char full[VIRT_PATH_MAX];
    char *buf;
    size_t len = 0;
    size_t end;

    if (join(full, sizeof(full), root, path) != 0)
        return NULL;
    buf = hs_file_read(full, max, &len);
    if (!buf)
        return NULL;
    end = strlen(buf);
    while (end > 0 && (buf[end - 1] == '\n' || buf[end - 1] == '\r' ||
                       buf[end - 1] == ' ' || buf[end - 1] == '\t'))
        buf[--end] = '\0';
    return buf;
}

/* systemd's names, plus the spellings other projects use in the same files.
 * Unknown names are still containers: the caller only needs to know "not
 * bare metal", and inventing a per-name reaction for a runtime we have never
 * tested would be worse than treating them all alike. */
static enum hs_virt from_name(const char *name)
{
    if (!name || name[0] == '\0')
        return HS_VIRT_NONE;
    if (strcmp(name, "docker") == 0 || strcmp(name, "Docker") == 0)
        return HS_VIRT_DOCKER;
    if (strcmp(name, "podman") == 0 || strcmp(name, "Podman") == 0)
        return HS_VIRT_PODMAN;
    if (strcmp(name, "lxc") == 0 || strcmp(name, "LXC") == 0)
        return HS_VIRT_LXC;
    if (strcmp(name, "systemd-nspawn") == 0)
        return HS_VIRT_SYSTEMD_NSPAWN;
    return HS_VIRT_OTHER;
}

void hs_virt_detect(const struct hs_virt_probe *probe, struct hs_virt_info *out)
{
    char *text;
    char environ[4096];
    size_t len = 0;

    if (!out)
        return;
    memset(out, 0, sizeof(*out));
    if (!probe)
        return;
    out->am_pid1 = probe->am_pid1;

    /* 1. The host manager telling us, through a file meant for exactly this. */
    text = read_trimmed(probe->root, "/run/host/container-manager", 128);
    if (text) {
        out->kind = from_name(text);
        free(text);
        goto container_decided;
    }

    /* 2. As pid 1, our own environment is authoritative: an empty `container`
     * means "no container", deliberately, and must not fall through. */
    if (probe->am_pid1 && probe->container_env) {
        out->kind = from_name(probe->container_env);
        goto container_decided;
    }

    /* 3. Our own marker, which the stage machine writes when it detects a
     * container before pid 1 starts using the rest of this. */
    text = read_trimmed(probe->root, "/run/helmsman/container", 128);
    if (text) {
        out->kind = from_name(text);
        free(text);
        goto container_decided;
    }

    /* 4. PID 1's environment, which needs CAP_SYS_PTRACE. Unreadable simply
     * means no evidence. */
    {
        char path[VIRT_PATH_MAX];
        char *buf;
        size_t n = 0;

        if (join(path, sizeof(path), probe->root, "/proc/1/environ") == 0 &&
            (buf = hs_file_read(path, sizeof(environ) - 1, &n)) != NULL) {
            const char *hit;

            memcpy(environ, buf, n);
            environ[n] = '\0';
            len = n;
            free(buf);
            hit = NULL;
            for (size_t i = 0; i < len;) {
                size_t start = i;

                while (i < len && environ[i] != '\0')
                    i++;
                if (strncmp(environ + start, "container=", 10) == 0)
                    hit = environ + start + 10;
                i++;
            }
            if (hit && hit[0] != '\0') {
                out->kind = from_name(hit);
                goto container_decided;
            }
        }
    }

    /* 5. Runtime-specific dot files, last because they lie the most. */
    if (exists(probe->root, "/run/.containerenv")) {
        out->kind = HS_VIRT_PODMAN;
        goto container_decided;
    }
    if (exists(probe->root, "/.dockerenv")) {
        out->kind = HS_VIRT_DOCKER;
        goto container_decided;
    }

    /* 6. A pid namespace of our own: our ns/pid inode is not the initial one.
     *
     * The initial inode is a kernel constant (PROC_PID_INIT_INO), and this is
     * the only form of the question that survives both cases we actually meet:
     *
     *   - we ARE pid 1. A container's init is, and comparing our own ns/pid
     *     with /proc/1/ns/pid then compares a thing with itself, which always
     *     says "same" -- so the runtime that sets no marker got called bare
     *     metal, and the shutdown path would have unmounted its host's mounts.
     *   - /proc/1/ns/pid cannot be read. hidepid, or a /proc from another
     *     namespace, makes it EACCES; /proc/self/ns/pid is always readable by
     *     definition.
     *
     * Comparing with the constant also catches runtimes that leave no marker
     * at all. */
    {
        char self[VIRT_PATH_MAX];
        struct stat a;
        unsigned long init_ino = probe->pidns_init_ino != 0
                                     ? probe->pidns_init_ino
                                     : HS_PID_INIT_INO;

        if (join(self, sizeof(self), probe->root, "/proc/self/ns/pid") == 0 &&
            stat(self, &a) == 0 && (unsigned long)a.st_ino != init_ino) {
            out->kind = HS_VIRT_OTHER;
            goto container_decided;
        }
    }

    out->kind = HS_VIRT_NONE;

container_decided:
    /* chroot: /proc/1/root is a different inode than /.  Unreadable means we
     * cannot tell, which counts as "no". */
    {
        char proc_root[VIRT_PATH_MAX];
        char real_root[VIRT_PATH_MAX];
        struct stat a;
        struct stat b;

        if (join(proc_root, sizeof(proc_root), probe->root, "/proc/1/root") == 0 &&
            join(real_root, sizeof(real_root), probe->root, "/") == 0 &&
            stat(proc_root, &a) == 0 && stat(real_root, &b) == 0 &&
            a.st_ino != b.st_ino)
            out->in_chroot = true;
    }
    out->in_initrd = exists(probe->root, "/etc/initrd-release");
}

const char *hs_virt_name(enum hs_virt kind)
{
    switch (kind) {
    case HS_VIRT_NONE:
        return "none";
    case HS_VIRT_DOCKER:
        return "docker";
    case HS_VIRT_PODMAN:
        return "podman";
    case HS_VIRT_LXC:
        return "lxc";
    case HS_VIRT_SYSTEMD_NSPAWN:
        return "systemd-nspawn";
    case HS_VIRT_OTHER:
        return "container-other";
    }
    return "unknown";
}

bool hs_virt_is_bare_metal_manager(const struct hs_virt_info *info)
{
    return info && info->am_pid1 && info->kind == HS_VIRT_NONE;
}

bool hs_virt_mount_ns_private(void)
{
    struct stat mine;
    struct stat pid1;

    if (stat("/proc/self/ns/mnt", &mine) != 0)
        return false;
    if (stat("/proc/1/ns/mnt", &pid1) != 0)
        return false;
    return mine.st_ino != pid1.st_ino;
}

bool hs_virt_may_mount_root(bool am_pid1, bool in_container, bool ns_private,
                            bool have_root_prefix)
{
    if (have_root_prefix)
        return true; /* the mounts land in a test tree, not on a machine */
    if (am_pid1)
        return true;
    if (in_container)
        return true; /* the container's root is ours to fill */
    return ns_private;
}
