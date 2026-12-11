/*
 * Stages S0..S4: the filesystems a service manager cannot work without.
 *
 * Each stage asks the kernel what is already true before mounting anything,
 * so running twice is free and running inside a container (where the runtime
 * has done this already) turns into a skip rather than an error.
 *
 * mount(2), not the new mount API: fsopen/fsmount need 5.2+, double the code,
 * and report errors in ways that do not map onto errno. Replacing this file is
 * the whole job if that ever changes.
 */
#include "helmsman/boot.h"

#include "internal.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/vfs.h>

/* From <linux/magic.h>. Spelled out because the header is not present in
 * every musl toolchain and these numbers are ABI, not policy. */
#define TMPFS_MAGIC 0x01021994
#define PROC_SUPER_MAGIC 0x9fa0
#define SYSFS_MAGIC 0x62656572
#define DEVPTS_SUPER_MAGIC 0x1cd1


static int pjoin(char *out, size_t cap, const struct hs_boot *b, const char *p)
{
    int n;

    if (!b->root || b->root[0] == '\0' || strcmp(b->root, "/") == 0)
        n = snprintf(out, cap, "%s", p);
    else
        n = snprintf(out, cap, "%s%s", b->root, p);
    if (n < 0 || (size_t)n >= cap)
        return -ENAMETOOLONG;
    return 0;
}

/* 1 when `path` is mounted with the given filesystem type. */
static bool mounted_as(const struct hs_boot *b, const char *path, long magic)
{
    char full[BOOT_PATH_MAX];
    struct statfs sf;

    if (pjoin(full, sizeof(full), b, path) != 0)
        return false;
    if (statfs(full, &sf) != 0)
        return false;
    return (long)sf.f_type == magic;
}

static bool opens(const struct hs_boot *b, const char *path, int flags)
{
    char full[BOOT_PATH_MAX];
    int fd;

    if (pjoin(full, sizeof(full), b, path) != 0)
        return false;
    fd = open(full, flags | O_CLOEXEC);
    if (fd < 0)
        return false;
    (void)close(fd);
    return true;
}

static int mount_at(const struct hs_boot *b, const char *src, const char *target,
                    const char *type, unsigned long flags, const char *data)
{
    char full[BOOT_PATH_MAX];
    int rc;

    if (pjoin(full, sizeof(full), b, target) != 0)
        return -ENAMETOOLONG;
    rc = mount(src, full, type, flags, data);
    return rc == 0 ? 0 : -errno;
}

/* ---- S0: console --------------------------------------------------------- */

/* 1 = our stdout already is the console, 0 = run the dup2, 2 = there is no
 * console yet. Returning "skip" for a missing console is what used to make S0
 * permanently done on a system where S3 brings the console in later. */
static int s0_pre(struct hs_boot *b)
{
    char full[BOOT_PATH_MAX];
    struct stat cons;
    struct stat out;

    if (!opens(b, "/dev/console", O_RDWR))
        return 2;
    if (pjoin(full, sizeof(full), b, "/dev/console") != 0)
        return 0;
    if (stat(full, &cons) != 0 || fstat(STDOUT_FILENO, &out) != 0)
        return 0;
    return (cons.st_dev == out.st_dev && cons.st_ino == out.st_ino) ? 1 : 0;
}

static int s0_exec(struct hs_boot *b)
{
    char full[BOOT_PATH_MAX];
    int fd;
    int high;

    if (pjoin(full, sizeof(full), b, "/dev/console") != 0)
        return -ENAMETOOLONG;
    fd = open(full, O_RDWR | O_CLOEXEC);
    if (fd < 0)
        return -errno;
    /* Move the descriptor out of 0..2 first, so the close below is
     * unconditional and no path leaves a descriptor behind. */
    high = fcntl(fd, F_DUPFD, STDERR_FILENO + 1);
    if (high < 0) {
        int err = errno;

        (void)close(fd);
        return -err;
    }
    (void)close(fd);
    fd = high;

    /* gcc-13's analyzer reports "leak of descriptor dup2(fd, 1)": the whole
     * point of these three calls is to leave 0/1/2 open for the rest of the
     * process, which is exactly what it flags. */
#if defined(__GNUC__) && __GNUC__ >= 12
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wanalyzer-fd-leak"
#endif
    if (dup2(fd, STDOUT_FILENO) < 0 || dup2(fd, STDERR_FILENO) < 0 ||
        dup2(fd, STDIN_FILENO) < 0) {
        int err = errno;

        (void)close(fd);
        return -err;
    }
#if defined(__GNUC__) && __GNUC__ >= 12
#pragma GCC diagnostic pop
#endif
    (void)close(fd);
    return 0;
}

/* Same file as /dev/console, by identity rather than by isatty(): a serial
 * console is a tty, a test tree's console is a plain file, and both are the
 * console as far as "where does our output go" is concerned. */
static int s0_verify(struct hs_boot *b)
{
    char full[BOOT_PATH_MAX];
    struct stat cons;
    struct stat out;

    if (pjoin(full, sizeof(full), b, "/dev/console") != 0)
        return -ENAMETOOLONG;
    if (stat(full, &cons) != 0)
        return -ENOENT;
    if (fstat(STDOUT_FILENO, &out) != 0)
        return -EBADF;
    return (cons.st_dev == out.st_dev && cons.st_ino == out.st_ino) ? 0 : -ENOTTY;
}

/* ---- S1: /proc ----------------------------------------------------------- */

static int s1_pre(struct hs_boot *b)
{
    return mounted_as(b, "/proc", PROC_SUPER_MAGIC) ? 1 : 0;
}

static int s1_exec(struct hs_boot *b)
{
    return mount_at(b, "proc", "/proc", "proc", 0, NULL);
}

static int s1_verify(struct hs_boot *b)
{
    return opens(b, "/proc/self/stat", O_RDONLY) ? 0 : -ENOENT;
}

/* ---- S2: /sys ------------------------------------------------------------ */

static int s2_pre(struct hs_boot *b)
{
    return mounted_as(b, "/sys", SYSFS_MAGIC) ? 1 : 0;
}

static int s2_exec(struct hs_boot *b)
{
    return mount_at(b, "sysfs", "/sys", "sysfs", 0, NULL);
}

static int s2_verify(struct hs_boot *b)
{
    char full[BOOT_PATH_MAX];
    struct stat st;

    if (pjoin(full, sizeof(full), b, "/sys/kernel") != 0)
        return -ENAMETOOLONG;
    return (stat(full, &st) == 0 && S_ISDIR(st.st_mode)) ? 0 : -ENOENT;
}

/* ---- S3: /dev ------------------------------------------------------------ */

static int s3_pre(struct hs_boot *b)
{
    return opens(b, "/dev/null", O_RDWR) ? 1 : 0;
}

static int s3_exec(struct hs_boot *b)
{
    return mount_at(b, "devtmpfs", "/dev", "devtmpfs", 0, "mode=0755");
}

static int s3_verify(struct hs_boot *b)
{
    return opens(b, "/dev/null", O_RDWR) ? 0 : -ENOENT;
}

/* ---- S3b: /dev/pts ------------------------------------------------------- */

static int s3b_pre(struct hs_boot *b)
{
    return mounted_as(b, "/dev/pts", DEVPTS_SUPER_MAGIC) ? 1 : 0;
}

static int s3b_exec(struct hs_boot *b)
{
    char dir[BOOT_PATH_MAX];

    /* /dev/pts has to be created here, not assumed: S3 may have mounted a
     * fresh devtmpfs over /dev, which has no /dev/pts in it, and the same is
     * true on a real boot where the initramfs mounted devtmpfs and the root
     * filesystem's /dev/pts is now hidden underneath. A UML boot found this:
     * mount() answered ENOENT and the stage failed on a root that looked
     * perfectly normal from the outside. */
    if (pjoin(dir, sizeof(dir), b, "/dev/pts") != 0)
        return -ENAMETOOLONG;
    if (mkdir(dir, 0755) != 0 && errno != EEXIST)
        return -errno;
    return mount_at(b, "devpts", "/dev/pts", "devpts", 0, "mode=0620,gid=5");
}

static int s3b_verify(struct hs_boot *b)
{
    return opens(b, "/dev/pts/ptmx", O_RDWR) ? 0 : -ENOENT;
}

/* ---- S3c: /dev/shm ------------------------------------------------------- */

static int s3c_pre(struct hs_boot *b)
{
    return mounted_as(b, "/dev/shm", TMPFS_MAGIC) ? 1 : 0;
}

static int s3c_exec(struct hs_boot *b)
{
    char dir[BOOT_PATH_MAX];

    if (pjoin(dir, sizeof(dir), b, "/dev/shm") != 0)
        return -ENAMETOOLONG;
    if (mkdir(dir, 01777) != 0 && errno != EEXIST)
        return -errno;
    return mount_at(b, "tmpfs", "/dev/shm", "tmpfs", 0, "mode=1777");
}

static int s3c_verify(struct hs_boot *b)
{
    char full[BOOT_PATH_MAX];
    struct stat st;

    if (pjoin(full, sizeof(full), b, "/dev/shm") != 0)
        return -ENAMETOOLONG;
    return (stat(full, &st) == 0 && S_ISDIR(st.st_mode)) ? 0 : -ENOENT;
}

/* ---- S4: /run ------------------------------------------------------------ */

static bool is_dir(const struct hs_boot *b, const char *path)
{
    char full[BOOT_PATH_MAX];
    struct stat st;

    if (pjoin(full, sizeof(full), b, path) != 0)
        return false;
    return stat(full, &st) == 0 && S_ISDIR(st.st_mode);
}

/* Skip only when the mount is already ours AND the directories are there: a
 * tmpfs /run missing /run/lock needs the directories filled in, not the mount
 * repeated -- repeating it would hide whatever /run already holds, which on a
 * re-exec includes the progress file itself. */
static int s4_pre(struct hs_boot *b)
{
    if (!mounted_as(b, "/run", TMPFS_MAGIC))
        return 0;
    return (is_dir(b, "/run/lock") && is_dir(b, "/run/helmsman")) ? 1 : 0;
}

static int s4_exec(struct hs_boot *b)
{
    char dir[BOOT_PATH_MAX];
    int rc;

    if (pjoin(dir, sizeof(dir), b, "/run") != 0)
        return -ENAMETOOLONG;
    if (mkdir(dir, 0755) != 0 && errno != EEXIST)
        return -errno;
    /* Mount only when /run is not a tmpfs yet. The old code mounted whenever
     * /run/lock was missing, which turned "fill in a directory" into "cover
     * the whole tree" -- and the first thing covered was our own record. */
    rc = mounted_as(b, "/run", TMPFS_MAGIC)
             ? 0
             : mount_at(b, "tmpfs", "/run", "tmpfs", 0, "mode=0755");
    if (rc < 0)
        return rc;
    if (pjoin(dir, sizeof(dir), b, "/run/lock") != 0)
        return -ENAMETOOLONG;
    if (mkdir(dir, 01777) != 0 && errno != EEXIST)
        return -errno;
    (void)chmod(dir, 01777); /* mkdir honours umask */
    if (pjoin(dir, sizeof(dir), b, "/run/helmsman") != 0)
        return -ENAMETOOLONG;
    if (mkdir(dir, 0755) != 0 && errno != EEXIST)
        return -errno;
    return 0;
}

static int s4_verify(struct hs_boot *b)
{
    char full[BOOT_PATH_MAX];
    struct stat st;

    if (pjoin(full, sizeof(full), b, "/run/lock") != 0)
        return -ENAMETOOLONG;
    if (stat(full, &st) != 0 || !S_ISDIR(st.st_mode))
        return -ENOENT;
    if (pjoin(full, sizeof(full), b, "/run/helmsman") != 0)
        return -ENAMETOOLONG;
    if (stat(full, &st) != 0 || !S_ISDIR(st.st_mode))
        return -ENOENT;
    return 0;
}

/*
 * S0 has no skip_in_container: a container still needs its console. The mounts
 * do not need the flag either -- inside a container they are already done, and
 * the prechecks below notice that without being told.
 */
/* Pointers, not copies: the stages from the other boot files are objects with
 * their own storage, and a struct initializer has to be constant. The table
 * the caller gets is copied once, out of these. */
static const struct hs_stage *const stage_list[] = {
    &(const struct hs_stage){ "S0", "console", false, false, s0_pre, s0_exec,
                              s0_verify },
    &(const struct hs_stage){ "S1", "proc", false, false, s1_pre, s1_exec,
                              s1_verify },
    &(const struct hs_stage){ "S2", "sys", false, false, s2_pre, s2_exec,
                              s2_verify },
    &(const struct hs_stage){ "S3", "dev", false, false, s3_pre, s3_exec,
                              s3_verify },
    &(const struct hs_stage){ "S3b", "devpts", false, false, s3b_pre, s3b_exec,
                              s3b_verify },
    &(const struct hs_stage){ "S3c", "shm", false, false, s3c_pre, s3c_exec,
                              s3c_verify },
    /* S4 replaces the filesystem the progress file lives on. */
    &(const struct hs_stage){ "S4", "run", false, true, s4_pre, s4_exec,
                              s4_verify },
    /* From here on the root is the subject: read-only for the check, writable
     * again after it, then everything fstab asks for in one pass. */
    &hs_stage_s5, &hs_stage_s5_1, &hs_stage_s5_2, &hs_stage_s5_3,
    &hs_stage_s5_4, &hs_stage_s5_5, &hs_stage_s6, &hs_stage_s7, &hs_stage_s8,
};

const struct hs_stage *hs_boot_stages(size_t *n)
{
    static struct hs_stage table[HS_ARRAY_LEN(stage_list)];
    static bool filled;
    size_t i;

    if (!filled) {
        for (i = 0; i < HS_ARRAY_LEN(stage_list); i++)
            table[i] = *stage_list[i];
        filled = true;
    }
    if (n)
        *n = HS_ARRAY_LEN(stage_list);
    return table;
}
