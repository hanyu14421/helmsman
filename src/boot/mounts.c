/*
 * The root filesystem across early boot: read-only while it is being checked
 * (S5), writable again afterwards (S5.2), and cgroup2 on the way (S5.3).
 *
 * All three are machine-level operations: with --root= pointed at a tree they
 * are skipped, because a tree is not a machine and remounting somebody's
 * parent directory is not what a test wants.
 */
#include "helmsman/boot.h"
#include "helmsman/file.h"
#include "helmsman/log.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/vfs.h>
#include <unistd.h>

#include "internal.h"

/* statfs reports the mount flags in the same bit positions as the MS_*
 * flags, which is why the mask can be spelled with MS_* and compared with
 * MS_RDONLY. The POSIX ST_* names for most of these do not exist under
 * -D_POSIX_C_SOURCE, and the two that do (ST_WRITE, ST_APPEND) do not mean
 * what an MS_* of the same value means, so the mask is explicit. */
#define CARRY_FLAGS                                                          \
    (MS_RDONLY | MS_NOSUID | MS_NODEV | MS_NOEXEC | MS_SYNCHRONOUS |         \
     MS_MANDLOCK | MS_NOATIME | MS_NODIRATIME | MS_RELATIME)

static unsigned long carry_flags(unsigned long f_flag)
{
    return f_flag & CARRY_FLAGS;
}

bool hs_boot_is_machine(const struct hs_boot *b)
{
    return !b->root || b->root[0] == '\0' || strcmp(b->root, "/") == 0;
}

int hs_boot_root_flags(const char *path, unsigned long *out, bool *read_only)
{
    struct statfs fs;

    if (statfs(path, &fs) != 0)
        return -errno;
    *out = carry_flags((unsigned long)fs.f_flags);
    *read_only = (fs.f_flags & (long)MS_RDONLY) != 0;
    return 0;
}

/* ---- S5: root read-only -------------------------------------------------- */

static int s5_pre(struct hs_boot *b)
{
    unsigned long flags = 0;
    bool ro = false;
    int rc;

    if (!hs_boot_is_machine(b)) {
        hs_log(HS_LOG_INFO, "boot S5: --root=%s, the root stays as it is",
               b->root);
        return 1;
    }
    rc = hs_boot_root_flags("/", &flags, &ro);
    if (rc < 0)
        return rc;
    return ro ? 1 : 0;
}

/* One remount of "/", with the flags it already has plus or minus MS_RDONLY.
 * Every other carried flag stays, so nosuid/nodev on / are not silently
 * dropped by a remount that was only meant to flip one bit. */
static int remount_root(bool read_only)
{
    unsigned long flags = 0;
    bool ro = false;

    if (hs_boot_root_flags("/", &flags, &ro) < 0)
        return -errno;
    if (read_only)
        flags |= MS_RDONLY;
    else
        flags &= ~MS_RDONLY;
    if (mount(NULL, "/", NULL, MS_REMOUNT | flags, NULL) != 0)
        return -errno;
    hs_log(HS_LOG_INFO, "boot: root is %s", read_only ? "read-only"
                                                      : "writable");
    return 0;
}

static int s5_exec(struct hs_boot *b)
{
    (void)b;
    return remount_root(true);
}

static int s5_verify(struct hs_boot *b)
{
    unsigned long flags = 0;
    bool ro = false;

    (void)b;
    if (hs_boot_root_flags("/", &flags, &ro) < 0)
        return -errno;
    if (!ro) {
        /* The remount returned 0 and the flag is not there: a different bug
         * than the remount failing, so give it its own error. */
        hs_log(HS_LOG_ERR, "boot S5: the remount reported success but / is "
                           "still writable");
        return -EROFS;
    }
    return 0;
}

const struct hs_stage hs_stage_s5 = { "S5", "root-ro", true, false, s5_pre,
                                      s5_exec, s5_verify };

/* ---- S5.2: root writable again ------------------------------------------- */

static int s52_pre(struct hs_boot *b)
{
    unsigned long flags = 0;
    bool ro = false;
    int rc;

    if (!hs_boot_is_machine(b))
        return 1;
    rc = hs_boot_root_flags("/", &flags, &ro);
    if (rc < 0)
        return rc;
    return ro ? 0 : 1;
}

static int s52_exec(struct hs_boot *b)
{
    (void)b;
    return remount_root(false);
}

static int s52_verify(struct hs_boot *b)
{
    unsigned long flags = 0;
    bool ro = false;

    (void)b;
    if (hs_boot_root_flags("/", &flags, &ro) < 0)
        return -errno;
    if (ro) {
        hs_log(HS_LOG_ERR, "boot S5.2: / is still read-only");
        return -EROFS;
    }
    return 0;
}

const struct hs_stage hs_stage_s5_2 = { "S5.2", "root-rw", true, false,
                                        s52_pre, s52_exec, s52_verify };

/* ---- S5.3: cgroup2 ------------------------------------------------------- */

#define CGROUP2_SUPER_MAGIC 0x63677270UL
#define CGROUPS_DIR "/sys/fs/cgroup"

static int cgroup2_here(void)
{
    struct statfs fs;

    if (statfs(CGROUPS_DIR, &fs) != 0)
        return -1;
    return (unsigned long)fs.f_type == CGROUP2_SUPER_MAGIC;
}

static int s53_pre(struct hs_boot *b)
{
    if (!hs_boot_is_machine(b))
        return 1;
    /* Inside a container the runtime owns the hierarchy; mounting another one
     * is at best useless and at worst hides the controllers we were given. */
    if (b->in_container) {
        hs_log(HS_LOG_INFO, "boot S5.3: cgroups belong to the container "
                            "runtime");
        return 1;
    }
    if (cgroup2_here() == 1)
        return 1;
    return 0;
}

/* One line into a cgroup file. O_WRONLY is what these files take: a read-write
 * open of cgroup.subtree_control is an error on every kernel. */
static int write_text(const char *path, const char *text, size_t len)
{
    int fd;
    int rc;

    fd = open(path, O_WRONLY | O_CLOEXEC);
    if (fd < 0)
        return -errno;
    rc = hs_write_all(fd, text, len);
    if (close(fd) != 0 && rc == 0)
        rc = -errno;
    return rc;
}

/*
 * A controller reaches a child cgroup only if its parent enabled it in
 * cgroup.subtree_control, so the scope S5.4 creates would otherwise hold
 * nothing but cgroup.* files and KillMode=control-group would be the only thing
 * it was good for.
 *
 * The list comes from cgroup.controllers and not from a fixed set: a kernel
 * without CONFIG_IO_CGROUP has no io controller, and asking for it is an error
 * about a file that does not exist rather than a no-op. Reading one file to
 * write the other is the whole trick -- chimera's cgroups.sh carries the same
 * lesson, having been written when +cpu was assumed present. Root is the one
 * cgroup allowed to hold processes and have a subtree at the same time, which
 * is why this can be done here, before anything is moved.
 */
static int s53_enable_controllers(struct hs_boot *b)
{
    char cpath[BOOT_PATH_MAX];
    char spath[BOOT_PATH_MAX];
    char wanted[256];
    char one[32];
    char *text;
    const char *p;
    size_t len = 0;
    size_t used = 0;
    int rc;

    if (hs_boot_path(b, cpath, sizeof(cpath),
                     CGROUPS_DIR "/cgroup.controllers") != 0 ||
        hs_boot_path(b, spath, sizeof(spath),
                     CGROUPS_DIR "/cgroup.subtree_control") != 0)
        return -ENAMETOOLONG;
    text = hs_file_read(cpath, 1024, &len);
    if (!text)
        return -errno;
    p = text;
    while (*p) {
        const char *start;
        size_t n;

        if (*p == ' ' || *p == '\n' || *p == '\t') {
            p++;
            continue;
        }
        start = p;
        while (*p && *p != ' ' && *p != '\n' && *p != '\t')
            p++;
        n = (size_t)(p - start);
        if (used + n + 3 > sizeof(wanted))
            break;
        if (used > 0)
            wanted[used++] = ' ';
        wanted[used++] = '+';
        memcpy(wanted + used, start, n);
        used += n;
    }
    free(text);
    if (used == 0) {
        /* No controller is built in. Nothing to delegate, and saying so is
         * better than an empty line that reads like a failure. */
        hs_log(HS_LOG_WARN, "boot S5.3: no cgroup controllers to delegate");
        return 0;
    }
    wanted[used] = '\0';
    rc = write_text(spath, wanted, used);
    if (rc != 0) {
        /* One controller the kernel will not enable for this subtree (cpuset
         * on a root that has no cpus assigned yet is the usual one) must not
         * cost us the others: retry them one at a time and keep what works. */
        size_t off = 1;

        hs_log_errno(HS_LOG_WARN, -rc,
                     "boot S5.3: cannot enable every controller at once");
        used = 0;
        while (off < strlen(wanted)) {
            size_t n = 0;

            while (wanted[off + n] && wanted[off + n] != ' ')
                n++;
            (void)snprintf(one, sizeof(one), "+%.*s", (int)n, wanted + off);
            rc = write_text(spath, one, strlen(one));
            if (rc != 0)
                hs_log_errno(HS_LOG_WARN, -rc,
                             "boot S5.3: controller %s refused", one);
            else {
                if (used > 0)
                    wanted[used++] = ' ';
                memcpy(wanted + used, one, strlen(one));
                used += strlen(one);
            }
            off += n + 1;
        }
        wanted[used] = '\0';
    }
    hs_log(HS_LOG_INFO, "boot S5.3: subtree control: %s", wanted);
    return 0;
}

static int s53_exec(struct hs_boot *b)
{
    char path[BOOT_PATH_MAX];

    (void)b;
    if (hs_boot_path(b, path, sizeof(path), CGROUPS_DIR) != 0)
        return -ENAMETOOLONG;
    (void)mkdir("/sys/fs", 0755);
    (void)mkdir(path, 0755);
    /* nsdelegate is what systemd asks for, so a delegated subtree keeps its
     * own controllers. Kernels before 4.15 do not know the option and answer
     * EINVAL; a cgroup2 without delegation is still far better than no cgroup
     * at all, so that one errno falls back to a plain mount. */
    if (mount("cgroup2", path, "cgroup2", 0, "nsdelegate") != 0) {
        if (errno != EINVAL || mount("cgroup2", path, "cgroup2", 0, NULL) != 0)
            return -errno;
    }
    hs_log(HS_LOG_INFO, "boot S5.3: cgroup2 mounted on %s", path);
    /* Not fatal: a cgroup2 with no controllers still gives the scope its
     * populated counter, and every other stage has already done its work. */
    (void)s53_enable_controllers(b);
    return 0;
}

static int s53_verify(struct hs_boot *b)
{
    char path[BOOT_PATH_MAX];
    char *text;
    size_t len = 0;

    if (hs_boot_path(b, path, sizeof(path), CGROUPS_DIR
                                                 "/cgroup.controllers") != 0)
        return -ENAMETOOLONG;
    text = hs_file_read(path, 4096, &len);
    if (!text)
        return -errno;
    free(text);
    if (cgroup2_here() != 1) {
        hs_log(HS_LOG_ERR, "boot S5.3: %s is not cgroup2", CGROUPS_DIR);
        return -EINVAL;
    }
    return 0;
}

const struct hs_stage hs_stage_s5_3 = { "S5.3", "cgroup", true, false, s53_pre,
                                        s53_exec, s53_verify };
