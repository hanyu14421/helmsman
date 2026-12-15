/*
 * The file an AF_UNIX address names, handled by identity rather than by name.
 *
 * A listening socket is a file in a directory this manager does not own, and
 * between "look at it" and "remove it" the name can be replaced. Every step
 * here therefore opens the parent directory once and acts relative to that
 * descriptor: a path is never resolved twice, so a directory swapped underneath
 * cannot redirect a removal somewhere else. What one step cannot make atomic is
 * the gap between fstatat() and unlinkat() inside it; the identity check before
 * the unlink keeps that gap to the smallest the kernel allows.
 *
 * The rules, the same ones systemd settled on:
 *  - a regular file, a directory or another user's socket where the address
 *    wants to live is a collision: report it, never delete it;
 *  - a socket of ours left by a previous run is a leftover: remove it;
 *  - removal afterwards only removes the inode this run created.
 */
#include "supervisor-internal.h"

#include "helmsman/log.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define HS_SOCK_DIR_MAX 1024

/* Split "/run/x.sock" into "/run" and "x.sock", "/x" into "/" and "x", and a
 * bare name into "." and the name. */
static int split(const char *path, char *dir, size_t cap, const char **base)
{
    const char *slash = strrchr(path, '/');
    size_t len;

    if (!slash) {
        if (snprintf(dir, cap, ".") >= (int)cap)
            return -ENAMETOOLONG;
        *base = path;
        return 0;
    }
    len = slash == path ? 1 : (size_t)(slash - path);
    if (len + 1 > cap)
        return -ENAMETOOLONG;
    memcpy(dir, path, len);
    dir[len] = '\0';
    *base = slash + 1;
    return **base ? 0 : -EINVAL;
}

static int open_parent(const char *path, const char **base)
{
    char dir[HS_SOCK_DIR_MAX];
    int fd;
    int rc;

    rc = split(path, dir, sizeof(dir), base);
    if (rc != 0)
        return rc;
    fd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    return fd >= 0 ? fd : -errno;
}

/* Before bind: make the name free, or refuse to take it. */
int hs_socket_file_clear(const char *path)
{
    return hs_socket_file_clear_owned(path, geteuid());
}

int hs_socket_file_clear_owned(const char *path, uid_t owner)
{
    const char *base = NULL;
    struct stat st;
    int dirfd;
    int rc = 0;

    dirfd = open_parent(path, &base);
    if (dirfd < 0) {
        /* No parent means bind() will fail on its own; the caller reports that
         * failure with the address in it, which is more useful than -ENOENT
         * from here. */
        return dirfd == -ENOENT || dirfd == -ENOTDIR ? 0 : dirfd;
    }
    if (fstatat(dirfd, base, &st, AT_SYMLINK_NOFOLLOW) != 0) {
        rc = errno == ENOENT ? 0 : -errno;
    } else if (!S_ISSOCK(st.st_mode) ||
               (st.st_uid != geteuid() && st.st_uid != owner)) {
        /* A regular file, a symlink, a directory, or a socket of someone
         * else: deleting it to get our way would destroy a file this manager
         * never made. `owner` is the third party who may legitimately hold
         * one of these: the identity a notify socket was handed to, so that
         * the second start of a User= unit finds its own leftover rather
         * than a stranger. */
        rc = -EEXIST;
    } else if (unlinkat(dirfd, base, 0) != 0) {
        rc = -errno;
    }
    (void)close(dirfd);
    return rc;
}

/* After bind: what the name now refers to. */
int hs_socket_file_identify(const char *path, dev_t *dev, ino_t *ino)
{
    const char *base = NULL;
    struct stat st;
    int dirfd;
    int rc = 0;

    dirfd = open_parent(path, &base);
    if (dirfd < 0)
        return dirfd;
    if (fstatat(dirfd, base, &st, AT_SYMLINK_NOFOLLOW) != 0)
        rc = -errno;
    else if (!S_ISSOCK(st.st_mode))
        rc = -ENOTSOCK;
    else {
        *dev = st.st_dev;
        *ino = st.st_ino;
    }
    (void)close(dirfd);
    return rc;
}

/* Later: remove the name only while it still refers to what this run created.
 * A replacement -- a client that recreated the socket, another program's file
 * -- is not this unit's to delete. */
void hs_socket_file_remove(const char *path, dev_t dev, ino_t ino)
{
    const char *base = NULL;
    struct stat st;
    int dirfd;

    if (dev == 0 && ino == 0)
        return;
    dirfd = open_parent(path, &base);
    if (dirfd < 0)
        return;
    if (fstatat(dirfd, base, &st, AT_SYMLINK_NOFOLLOW) == 0 &&
        S_ISSOCK(st.st_mode) && st.st_dev == dev && st.st_ino == ino)
        (void)unlinkat(dirfd, base, 0);
    (void)close(dirfd);
}

/* The same file, reported the way an operator reads it: only the difference
 * matters, so an unchanged file is silent. */
void hs_socket_file_warn_foreign(const char *path)
{
    struct stat st;
    const char *base = NULL;
    int dirfd = open_parent(path, &base);

    if (dirfd < 0)
        return;
    if (fstatat(dirfd, base, &st, AT_SYMLINK_NOFOLLOW) == 0)
        hs_log(HS_LOG_WARN,
               "socket: %s exists and is not a socket this manager may "
               "replace (mode %03o, uid %u)",
               path, (unsigned)(st.st_mode & 07777), (unsigned)st.st_uid);
    (void)close(dirfd);
}
