/*
 * "Is this path a mount root?" and "what is mounted there?" -- the two
 * questions of mount.h, answered without allocating anything and without
 * believing any single source more than it deserves.
 *
 * statx answers the first one from the kernel's own attribute, which is the
 * only way to get bind mounts right. mountinfo answers the second one, because
 * the options in force are written there and nowhere else.
 */
#include "helmsman/compat.h"
#include "helmsman/mount.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/vfs.h>

/* syscall(2) is only declared with _DEFAULT_SOURCE, which this project does not
 * take: same treatment as in src/boot/leftover-proc.c. statx() reached glibc in
 * 2.28 and musl in 1.2.3, so the raw call is also the portable spelling. */
extern long syscall(long number, ...);

/* glibc puts statx() and its struct behind _GNU_SOURCE, which this project does
 * not take, so the kernel's ABI is written down here. It is an ABI: the layout
 * below is include/uapi/linux/stat.h and does not change -- fields are only ever
 * appended in the spare space -- which is exactly why an assert on the size is
 * the right check. */
struct hs_statx_time {
    int64_t sec;
    uint32_t nsec;
    int32_t reserved;
};

struct hs_statx {
    uint32_t mask;
    uint32_t blksize;
    uint64_t attributes;
    uint32_t nlink;
    uint32_t uid;
    uint32_t gid;
    uint16_t mode;
    uint16_t spare0;
    uint64_t ino;
    uint64_t size;
    uint64_t blocks;
    uint64_t attributes_mask;
    struct hs_statx_time atime;
    struct hs_statx_time btime;
    struct hs_statx_time ctime;
    struct hs_statx_time mtime;
    uint32_t rdev_major;
    uint32_t rdev_minor;
    uint32_t dev_major;
    uint32_t dev_minor;
    uint64_t mnt_id;
    uint32_t dio_mem_align;
    uint32_t dio_offset_align;
    uint64_t spare3[12];
};

hs_static_assert(sizeof(struct hs_statx) == 256, "statx is a 256-byte ABI");

/* The request bits, the flag bits, and the one attribute this file is about. */
#define HS_STATX_TYPE 0x00000001u
#define HS_STATX_INO 0x00000100u
#define HS_STATX_ATTRIBUTES 0x00000004u
#define HS_AT_NO_AUTOMOUNT 0x00000800
#define HS_AT_STATX_DONT_SYNC 0x00004000
#define HS_STATX_ATTR_MOUNT_ROOT 0x00002000u

#if defined(SYS_statx)
#define HS_HAVE_STATX 1
#endif

/* A kernel that does not report the attribute is not the same as a path that
 * is not a mount point. -ENOSYS is how that difference survives the trip. */
static int statx_mount_root(const char *path)
{
#ifdef HS_HAVE_STATX
    struct hs_statx sx;

    if (syscall(SYS_statx, AT_FDCWD, path,
                HS_AT_NO_AUTOMOUNT | HS_AT_STATX_DONT_SYNC |
                    AT_SYMLINK_NOFOLLOW,
                HS_STATX_TYPE | HS_STATX_INO | HS_STATX_ATTRIBUTES, &sx) < 0)
        return -errno;
    if (sx.attributes & HS_STATX_ATTR_MOUNT_ROOT)
        return 1;
    return 0;
#else
    (void)path;
    return -ENOSYS;
#endif
}

/* A chroot has no mount point for its own "/", so the attribute is absent even
 * though the path is as much a root as anything on that machine. The same
 * question about "/" is the answer: same inode, same device. */
static int same_as_root(const char *path)
{
#ifdef HS_HAVE_STATX
    struct hs_statx a;
    struct hs_statx b;

    if (syscall(SYS_statx, AT_FDCWD, path, AT_SYMLINK_NOFOLLOW,
                HS_STATX_TYPE | HS_STATX_INO, &a) < 0)
        return -errno;
    if (syscall(SYS_statx, AT_FDCWD, "/", 0, HS_STATX_TYPE | HS_STATX_INO,
                &b) < 0)
        return -errno;
    return a.ino == b.ino && a.dev_major == b.dev_major &&
                   a.dev_minor == b.dev_minor
               ? 1
               : 0;
#else
    (void)path;
    return -ENOSYS;
#endif
}

int hs_mount_point(const char *path)
{
    int rc;

    if (!path || !*path)
        return -EINVAL;
    /* "/" is a mount point by definition, and the attribute would say so on
     * every kernel that has it: the shortcut is for the old ones. */
    if (strcmp(path, "/") == 0)
        return 1;
    rc = statx_mount_root(path);
    if (rc < 0)
        return rc;
    if (rc == 1)
        return 1;
    return same_as_root(path);
}

int hs_mount_point_fallback(const char *path)
{
    char parent[HS_MOUNT_WHERE_MAX + 1];
    struct stat a;
    struct stat b;
    char *slash;

    if (!path || !*path)
        return -EINVAL;
    if (strcmp(path, "/") == 0)
        return 1;
    if (strlen(path) >= sizeof(parent))
        return -ENAMETOOLONG;
    if (stat(path, &a) != 0)
        return -errno;
    (void)snprintf(parent, sizeof(parent), "%s", path);
    slash = strrchr(parent, '/');
    if (!slash)
        return -EINVAL;
    if (slash == parent)
        parent[1] = '\0';
    else
        *slash = '\0';
    if (stat(parent, &b) != 0)
        return -errno;
    return a.st_dev != b.st_dev ? 1 : 0;
}

/* mountinfo writes a space as \040, a tab as \011, a newline as \012 and a
 * backslash as \134. A path with a literal \040 in it therefore has no
 * unambiguous spelling, which is why the unit layer refuses to own such a
 * path at all rather than letting the two readings drift apart. */
static void unescape(char *dst, size_t cap, const char *src, size_t len)
{
    size_t i = 0;
    size_t o = 0;

    while (i < len && o + 1 < cap) {
        if (src[i] == '\\' && i + 3 < len && src[i + 1] >= '0' &&
            src[i + 1] <= '7' && src[i + 2] >= '0' && src[i + 2] <= '7' &&
            src[i + 3] >= '0' && src[i + 3] <= '7') {
            dst[o++] = (char)(((src[i + 1] - '0') << 6) |
                              ((src[i + 2] - '0') << 3) | (src[i + 3] - '0'));
            i += 4;
            continue;
        }
        dst[o++] = src[i++];
    }
    dst[o] = '\0';
}

/* Splits one mountinfo line in place. Fields before " - " describe the mount,
 * the three after it are fstype, source and superblock options. */
static int parse_line(char *line, struct hs_mount_info *out)
{
    char *field[32];
    size_t n = 0;
    char *p = line;
    size_t i;

    while (*p) {
        while (*p == ' ')
            p++;
        if (!*p || *p == '\n')
            break;
        if (n == sizeof(field) / sizeof(field[0]))
            return -EOVERFLOW;
        field[n++] = p;
        while (*p && *p != ' ' && *p != '\n')
            p++;
        if (*p)
            *p++ = '\0';
    }
    if (n < 6)
        return -EINVAL;
    out->what[0] = '\0';
    out->fstype[0] = '\0';
    out->options[0] = '\0';
    unescape(out->where, sizeof(out->where), field[4], strlen(field[4]));
    unescape(out->options, sizeof(out->options), field[5], strlen(field[5]));
    /* The separator is a field of its own; everything after it is optional in
     * the sense that a truncated record still describes a real mount. */
    for (i = 6; i < n; i++) {
        if (strcmp(field[i], "-") != 0)
            continue;
        if (i + 1 < n)
            unescape(out->fstype, sizeof(out->fstype), field[i + 1],
                     strlen(field[i + 1]));
        if (i + 2 < n)
            unescape(out->what, sizeof(out->what), field[i + 2],
                     strlen(field[i + 2]));
        break;
    }
    return 0;
}

int hs_mount_info(const char *path, struct hs_mount_info *out)
{
    char line[4096];
    FILE *f;
    int rc = 0;

    if (!path || !out)
        return -EINVAL;
    f = fopen("/proc/self/mountinfo", "re");
    if (!f)
        return -errno;
    while (fgets(line, sizeof(line), f)) {
        struct hs_mount_info one;
        size_t len = strlen(line);

        /* A record longer than the buffer is not a record we can read: saying
         * "not mounted" then would be the silent short list this code base
         * keeps refusing to produce. */
        if (len == sizeof(line) - 1 && line[len - 1] != '\n') {
            rc = -EOVERFLOW;
            break;
        }
        if (parse_line(line, &one) != 0)
            continue;
        if (strcmp(one.where, path) != 0)
            continue;
        *out = one;
        rc = 1;
        break;
    }
    if (rc == 0 && ferror(f))
        rc = -EIO;
    fclose(f);
    return rc;
}

int hs_mount_where_ok(const char *path)
{
    struct stat st;

    if (!path || path[0] != '/')
        return -EINVAL;
    if (strlen(path) >= HS_MOUNT_WHERE_MAX)
        return -ENAMETOOLONG;
    /* Simplified, or nothing: letting ".", ".." and "//" through would give
     * one mount point several names, and the unit name is derived from this
     * string. */
    if (strcmp(path, "/") != 0) {
        size_t len = strlen(path);

        if (path[len - 1] == '/')
            return -EINVAL;
        if (strstr(path, "//") || strstr(path, "/./") || strstr(path, "/../"))
            return -EINVAL;
    }
    if (lstat(path, &st) != 0)
        return errno == ENOENT ? 0 : -errno;
    if (S_ISLNK(st.st_mode))
        return -ELOOP;
    if (!S_ISDIR(st.st_mode) && !S_ISREG(st.st_mode))
        return -EINVAL;
    return 0;
}
