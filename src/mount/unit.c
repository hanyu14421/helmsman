/*
 * A .mount unit as the manager sees it: prepare, call, finish around each of
 * start and stop, and a reason for whatever happened.
 *
 * The three pieces of each call are split so the kernel part can run in a
 * child: prepare() decides in the manager, call() only touches the filesystem
 * and the kernel, finish() reads the answer back where the state lives
 * (DESIGN 10.0.3, helmsman/helper.h). The synchronous wrappers at the bottom
 * keep the straight-line shape for callers that hold no loop -- the reload
 * path and the tests.
 */
#include "helmsman/mount.h"

#include "helmsman/compat.h"
#include "helmsman/log.h"
#include "helmsman/service.h"
#include "helmsman/supervise.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

/* The parent directory is opened read-only: a mount point is created inside a
 * directory that must be traversable, and opening it write-for-anything is a
 * permission the mount does not need. */
#define HS_MOUNT_PARENT_FLAGS (O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC)

/* swapon(2) and swapoff(2) are not POSIX, and the header that declares them
 * asks for _DEFAULT_SOURCE, which this tree does not take (DESIGN 3.2). Same
 * treatment as syscall(2) in src/boot/leftover-proc.c. */
extern int swapon(const char *path, int flags);
extern int swapoff(const char *path);

/* Is `what` an area the kernel currently has swapped on? /proc/swaps answers
 * it, and it is the only answer that counts: our own bookkeeping would say
 * "we asked for it", which is a different statement. */
static bool is_mounted_swap(const char *what)
{
    FILE *f = fopen("/proc/swaps", "r");
    char line[512];

    if (!f)
        return false;
    /* The first line is the header, not an area. */
    if (!fgets(line, sizeof(line), f)) {
        (void)fclose(f);
        return false;
    }
    while (fgets(line, sizeof(line), f)) {
        char *end = strpbrk(line, " \t");

        if (!end)
            continue;
        *end = '\0';
        if (strcmp(line, what) == 0) {
            (void)fclose(f);
            return true;
        }
    }
    (void)fclose(f);
    return false;
}

const char *hs_mount_reason_name(enum hs_mount_reason r)
{
    switch (r) {
    case HS_MOUNT_OK:
        return "ok";
    case HS_MOUNT_ALREADY:
        return "already";
    case HS_MOUNT_DRIFT:
        return "drift";
    case HS_MOUNT_BADOPT:
        return "badopt";
    case HS_MOUNT_ENOENT:
        return "enoent";
    case HS_MOUNT_EBUSY:
        return "ebusy";
    case HS_MOUNT_EPERM:
        return "eperm";
    case HS_MOUNT_EBADTYPE:
        return "badtype";
    case HS_MOUNT_ENOTSUP:
        return "enotsup";
    case HS_MOUNT_SYMLINK:
        return "symlink";
    case HS_MOUNT_NOTMOUNTED:
        return "notmounted";
    case HS_MOUNT_DETACHED:
        return "detached";
    case HS_MOUNT_EIO:
        return "eio";
    case HS_MOUNT_NOSPAWN:
        return "nospawn";
    }
    return "eio";
}

/* Only the errno values that mean something different to a reader get their
 * own name; everything else is one kind of failure, because a longer list of
 * numbers would not tell anyone what to change. */
static enum hs_mount_reason reason_of(int err)
{
    if (err == ENOENT || err == ENOTDIR)
        return HS_MOUNT_ENOENT;
    if (err == EBUSY)
        return HS_MOUNT_EBUSY;
    if (err == EACCES || err == EPERM)
        return HS_MOUNT_EPERM;
    if (err == ENODEV || err == EINVAL)
        return HS_MOUNT_EBADTYPE;
    if (err == ENOTSUP || err == EOPNOTSUPP || err == ENOSYS)
        return HS_MOUNT_ENOTSUP;
    return HS_MOUNT_EIO;
}

static void sleep_ms(unsigned ms)
{
    struct timespec ts;

    ts.tv_sec = (time_t)(ms / 1000);
    ts.tv_nsec = (long)(ms % 1000) * 1000000L;
    while (nanosleep(&ts, &ts) != 0 && errno == EINTR)
        ;
}

/*
 * Create the last component of `where`, and nothing above it.
 *
 * `mkdir -p` is deliberately absent: a Where= with a missing parent is a
 * configuration error, and creating the whole tree turns that error into a
 * successful mount two levels below where the author meant. The kind of object
 * follows the bind source: overmounting a file needs a file, and faro's
 * unconditional mkdir_p meant `bind /run/x/resolv.conf` could never work.
 */
static int make_point(const char *where, mode_t mode, bool dir)
{
    char parent[HS_MOUNT_WHERE_MAX];
    const char *base;
    const char *slash;
    size_t len;
    int dfd;
    int rc = 0;

    slash = strrchr(where, '/');
    /* "/" is not a mount point a unit may own: every mount would collide. */
    if (!slash || slash == where)
        return -EINVAL;
    len = (size_t)(slash - where);
    if (len >= sizeof(parent))
        return -ENAMETOOLONG;
    (void)memcpy(parent, where, len);
    parent[len] = '\0';
    base = slash + 1;
    if (base[0] == '\0')
        return -EINVAL;

    dfd = open(parent, HS_MOUNT_PARENT_FLAGS);
    if (dfd < 0)
        return -errno;
    if (dir) {
        if (mkdirat(dfd, base, mode) != 0 && errno != EEXIST)
            rc = -errno;
    } else {
        int fd = openat(dfd, base, O_WRONLY | O_CREAT | O_NOFOLLOW | O_CLOEXEC,
                        mode);

        if (fd < 0)
            rc = -errno;
        else
            (void)close(fd);
    }
    (void)close(dfd);
    return rc;
}

/* A bind source of a file is mounted over a file; everything else -- a
 * directory, a device, a filesystem name -- is mounted over a directory. */
static bool point_should_be_dir(const char *what)
{
    struct stat st;

    if (stat(what, &st) == 0)
        return S_ISDIR(st.st_mode);
    return true;
}

static bool is_swap(const struct hs_service_config *cfg)
{
    return cfg->mount_type && strcmp(cfg->mount_type, "swap") == 0;
}

/*
 * Ask the machine, twice, and only then believe it.
 *
 * mount(2) returning 0 says the kernel accepted the call. That is not the same
 * as "the thing is mounted where the unit says": fuse is the classic case
 * (mounted and withdrawn before the manager looked), and the answer costs one
 * statx and one mountinfo scan. systemd answers it with a MOUNT_MOUNTING_DONE
 * state and a SIGCHLD when it execs mount(8); we have no child to wait for, so
 * the re-ask is the whole of that half.
 */
static int verify_after_mount(struct hs_service *svc)
{
    struct hs_mount_info mi;
    const struct hs_service_config *cfg = &svc->cfg;
    int mounted = hs_mount_point(cfg->mount_where);

    if (mounted != 1) {
        hs_log(HS_LOG_ERR,
               "mount unit %s: mount(2) succeeded but %s is not a mount "
               "point", svc->name, cfg->mount_where);
        svc->mount_reason = HS_MOUNT_EIO;
        return -EIO;
    }
    if (hs_mount_info(cfg->mount_where, &mi) != 1)
        return 0;
    /* A bind answers with the filesystem underneath, not with the path that
     * was bound, so comparing there would report a drift that is the normal
     * shape of every bind. */
    if (cfg->mount_options && strstr(cfg->mount_options, "bind"))
        return 0;
    if (cfg->mount_what && strcmp(mi.what, cfg->mount_what) != 0) {
        hs_log(HS_LOG_WARN,
               "mount unit %s: mounted %s, the unit says %s", svc->name,
               mi.what, cfg->mount_what);
        svc->mount_reason = HS_MOUNT_DRIFT;
    }
    return 0;
}

/* The half of a start that must happen in the manager: reading options (a
 * refused one is the unit's own answer, not the kernel's), and asking whether
 * the thing is already there. Neither can hang -- mountinfo and statx are
 * reads of a table, not waits on a filesystem.
 *
 * 1 = there is nothing to call (already mounted, or already the same swap):
 * the reason says which. 0 = call mount(2)/swapon(2). -errno = refused here. */
int hs_mount_unit_prepare(struct hs_service *svc)
{
    const struct hs_service_config *cfg;
    char data[HS_MOUNT_DATA_MAX];
    bool unknown = false;

    if (!svc)
        return -EINVAL;
    cfg = &svc->cfg;
    svc->mount_reason = HS_MOUNT_OK;

    if (is_swap(cfg)) {
        if (is_mounted_swap(cfg->mount_what)) {
            svc->mount_reason = HS_MOUNT_ALREADY;
            return 1;
        }
        return 0;
    }

    (void)hs_mount_flags(cfg->mount_options, data, sizeof(data), &unknown);
    /* An option we do not know is a mount wider than the unit asked for:
     * dropping `nosymfollow` silently is the one thing worse than refusing. */
    if (unknown && !cfg->mount_sloppy) {
        svc->mount_reason = HS_MOUNT_BADOPT;
        hs_log(HS_LOG_ERR,
               "mount unit %s: Options= names something mount(2) does not "
               "know; SloppyOptions= would keep it", svc->name);
        return -EINVAL;
    }

    /* Already there: adopt it. Starting something that is already up is not an
     * error, and the alternative -- mounting a second layer -- is the mistake
     * that is hardest to notice afterwards. */
    if (hs_mount_point(cfg->mount_where) == 1) {
        struct hs_mount_info mi;

        svc->mount_reason = HS_MOUNT_ALREADY;
        if (hs_mount_info(cfg->mount_where, &mi) == 1) {
            bool same_type = !cfg->mount_type || !cfg->mount_type[0] ||
                             strcmp(mi.fstype, cfg->mount_type) == 0;
            bool same_what = !cfg->mount_what ||
                             strcmp(mi.what, cfg->mount_what) == 0;

            if (!same_type || !same_what) {
                svc->mount_reason = HS_MOUNT_DRIFT;
                hs_log(HS_LOG_WARN,
                       "mount unit %s: %s is mounted as %s (%s), the unit "
                       "says %s (%s); not remounting", svc->name,
                       cfg->mount_where, mi.what, mi.fstype,
                       cfg->mount_what ? cfg->mount_what : "-",
                       cfg->mount_type && cfg->mount_type[0] ? cfg->mount_type
                                                             : "-");
            }
        }
        return 1;
    }
    return 0;
}

/* The part that may not return: everything the kernel does on our behalf, and
 * the mkdir in the mount point's parent, which lives on the same filesystem
 * and hangs with it. Safe to run in a child (see helmsman/helper.h): it reads
 * the unit's configuration and calls the kernel, and touches no manager state.
 *
 * 0 or -errno, and nothing else: the reason is derived in the manager, where
 * the log line is written with one pid. */
int hs_mount_unit_call(const struct hs_service_config *cfg)
{
    char data[HS_MOUNT_DATA_MAX];
    unsigned long flags;
    bool unknown = false;
    uint64_t waited = 0;
    int rc;

    if (!cfg)
        return -EINVAL;
    if (is_swap(cfg))
        return swapon(cfg->mount_what, 0) == 0 ? 0 : -errno;

    flags = hs_mount_flags(cfg->mount_options, data, sizeof(data), &unknown);
    rc = make_point(cfg->mount_where, cfg->mount_directory_mode,
                    point_should_be_dir(cfg->mount_what));
    if (rc != 0)
        return rc;

    for (;;) {
        rc = mount(cfg->mount_what, cfg->mount_where,
                   cfg->mount_type && cfg->mount_type[0] ? cfg->mount_type
                                                         : NULL,
                   flags, data[0] ? data : NULL);
        if (rc == 0)
            break;
        /* Only a device that has not appeared yet is worth waiting for; a
         * refused permission or an unknown filesystem will say the same thing
         * a hundred milliseconds later. */
        if (errno != ENOENT || cfg->mount_device_wait_ms == 0 ||
            waited >= cfg->mount_device_wait_ms)
            return -errno;
        sleep_ms(100);
        waited += 100;
    }
    return 0;
}

/* The answer, read in the manager: the reason, the log line, and the check
 * that mount(2) returning 0 is not the same as the filesystem being there. */
int hs_mount_unit_finish(struct hs_service *svc, int rc)
{
    if (rc != 0) {
        svc->mount_reason = reason_of(-rc);
        hs_log_errno(HS_LOG_ERR, -rc, "mount unit %s: %s", svc->name,
                     svc->cfg.mount_where);
        return rc;
    }
    if (is_swap(&svc->cfg))
        return 0;
    return verify_after_mount(svc);
}

/* The same three parts, run back to back: what a reload-less call path uses,
 * and what every test of this file exercises. */
int hs_mount_unit_start(struct hs_service *svc)
{
    int rc = hs_mount_unit_prepare(svc);

    if (rc > 0)
        return 0;
    if (rc < 0)
        return rc;
    return hs_mount_unit_finish(svc, hs_mount_unit_call(&svc->cfg));
}

int hs_mount_unit_reload(struct hs_service *svc)
{
    const struct hs_service_config *cfg;
    struct hs_mount_info mi;
    char data[HS_MOUNT_DATA_MAX];
    unsigned long flags;
    bool unknown = false;
    int rc;

    if (!svc)
        return -EINVAL;
    cfg = &svc->cfg;
    svc->mount_reason = HS_MOUNT_OK;

    if (is_swap(cfg)) {
        /* A swap area has no mount table entry to re-read, and swapon(2) takes
         * no options: nothing about it can be changed by reloading. */
        return -EOPNOTSUPP;
    }
    if (hs_mount_point(cfg->mount_where) != 1) {
        svc->mount_reason = HS_MOUNT_NOTMOUNTED;
        return -ENOENT;
    }
    /* A remount keeps the superblock, so it cannot turn one filesystem into
     * another; a unit whose Type= changed needs a stop and a start. Reported
     * rather than refused: the unit is as mounted as it was, and reload is not
     * where a type change was ever going to happen. */
    if (hs_mount_info(cfg->mount_where, &mi) == 1 && cfg->mount_type &&
        cfg->mount_type[0] && strcmp(mi.fstype, cfg->mount_type) != 0) {
        svc->mount_reason = HS_MOUNT_DRIFT;
        hs_log(HS_LOG_WARN,
               "mount unit %s: reload cannot turn %s into %s; stop and start "
               "it", svc->name, mi.fstype, cfg->mount_type);
        return 0;
    }
    flags = hs_mount_flags(cfg->mount_options, data, sizeof(data), &unknown);
    if (unknown && !cfg->mount_sloppy) {
        svc->mount_reason = HS_MOUNT_BADOPT;
        hs_log(HS_LOG_ERR,
               "mount unit %s: Options= names something mount(2) does not "
               "know; SloppyOptions= would keep it", svc->name);
        return -EINVAL;
    }
    rc = mount(NULL, cfg->mount_where, NULL, MS_REMOUNT | flags,
               data[0] ? data : NULL);
    if (rc != 0) {
        svc->mount_reason = reason_of(errno);
        hs_log_errno(HS_LOG_ERR, errno, "mount unit %s: remount %s",
                     svc->name, cfg->mount_where);
        return -errno;
    }
    hs_log(HS_LOG_NOTICE, "mount unit %s: remounted %s", svc->name,
           cfg->mount_where);
    return 0;
}

/* The manager's half of a stop: notice that there is nothing to unmount, and
 * refuse to call umount2(2) about a path that is not mounted -- EINVAL is not
 * news. 1 = done, 0 = call, -errno = could not tell. */
int hs_mount_unit_prepare_stop(struct hs_service *svc)
{
    const struct hs_service_config *cfg;
    int mounted;

    if (!svc)
        return -EINVAL;
    cfg = &svc->cfg;
    svc->mount_reason = HS_MOUNT_OK;

    if (is_swap(cfg)) {
        if (!is_mounted_swap(cfg->mount_what)) {
            svc->mount_reason = HS_MOUNT_NOTMOUNTED;
            return 1;
        }
        return 0;
    }

    mounted = hs_mount_point(cfg->mount_where);
    if (mounted == 0) {
        svc->mount_reason = HS_MOUNT_NOTMOUNTED;
        return 1;
    }
    if (mounted < 0) {
        svc->mount_reason = reason_of(-mounted);
        return mounted;
    }
    return 0;
}

/* The part that may not return: umount2(2), and the lazy second try. 0 =
 * unmounted, 1 = detached, -errno = refused. */
int hs_mount_unit_call_stop(const struct hs_service_config *cfg, bool detach_ok)
{
    int flags = 0;

    if (!cfg)
        return -EINVAL;
    if (is_swap(cfg))
        return swapoff(cfg->mount_what) == 0 ? 0 : -errno;

    if (cfg->mount_force_unmount)
        flags |= MNT_FORCE;
    if (umount2(cfg->mount_where, flags) == 0)
        return 0;
    if (errno == EBUSY && (cfg->mount_lazy_unmount || detach_ok)) {
        /* Asked for in advance -- by the unit, or by the shutdown that cannot
         * wait -- so it is not a failure: detach and let the users keep their
         * handles until they close them. */
        if (umount2(cfg->mount_where, flags | MNT_DETACH) == 0)
            return 1;
    }
    return -errno;
}

int hs_mount_unit_finish_stop(struct hs_service *svc, int rc)
{
    if (rc == 1) {
        svc->mount_reason = HS_MOUNT_DETACHED;
        hs_log(HS_LOG_NOTICE, "mount unit %s: %s was busy, detached", svc->name,
               svc->cfg.mount_where);
        return 0;
    }
    if (rc < 0) {
        svc->mount_reason = reason_of(-rc);
        /* Who is holding it is not answerable here: each process's mountinfo is
         * not a reliable reverse index, and a guessed pid is worse than EBUSY. */
        hs_log_errno(HS_LOG_ERR, -rc, "mount unit %s: %s", svc->name,
                     svc->cfg.mount_where);
    }
    return rc;
}

int hs_mount_unit_stop(struct hs_service *svc, bool detach_ok)
{
    int rc = hs_mount_unit_prepare_stop(svc);

    if (rc > 0)
        return 0;
    if (rc < 0)
        return rc;
    return hs_mount_unit_finish_stop(
        svc, hs_mount_unit_call_stop(&svc->cfg, detach_ok));
}
