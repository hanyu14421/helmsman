/*
 * S7 random seed: the only entropy that survives a power cut.
 *
 * /dev/urandom starts every boot from whatever the kernel gathered during
 * this boot. Saving a cupful of it at shutdown and stirring it back in at boot
 * is what makes the first key generated on a freshly imaged machine (where
 * disk timings are identical to a thousand other machines) not the same key as
 * everyone else's.
 *
 * Both directions are here because one alone is pointless: a seed written at
 * shutdown that nothing reads is a file, and a seed read at boot from a file
 * nothing writes is empty. The file is 512 bytes, root-only, and is not
 * deleted after use -- the next shutdown overwrites it.
 *
 * Every failure in this stage is a warning. A machine without a good seed is
 * a machine with less entropy, not a machine that fails to boot.
 */
#include "helmsman/boot.h"
#include "helmsman/file.h"
#include "helmsman/log.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <sys/stat.h>
#include <unistd.h>

#include "internal.h"

#define SEED_LEN 512
#define SEED_DIR "/var/lib/helmsman"
#define SEED_FILE "/var/lib/helmsman/random-seed"

/* Reads exactly `len` bytes from `path`; returns the count, or -errno. It is a
 * loop because /dev/urandom can return short at the start of a boot. */
static ssize_t read_full(int fd, void *buf, size_t len)
{
    size_t got = 0;

    while (got < len) {
        ssize_t n = read(fd, (char *)buf + got, len - got);

        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0)
            return -errno;
        if (n == 0)
            return (ssize_t)got;
        got += (size_t)n;
    }
    return (ssize_t)got;
}

/* 1 when the seed file is there and is exactly one seed long. */
static bool seed_present(const struct hs_boot *b)
{
    char path[BOOT_PATH_MAX];
    struct stat st;

    if (hs_boot_path(b, path, sizeof(path), SEED_FILE) != 0)
        return false;
    return stat(path, &st) == 0 && S_ISREG(st.st_mode) &&
           st.st_size == SEED_LEN;
}

static int s7_pre(struct hs_boot *b)
{
    if (!seed_present(b)) {
        hs_log(HS_LOG_INFO, "boot S7: no %s, the kernel starts from scratch",
               SEED_FILE);
        return 1;
    }
    return 0;
}

static int s7_exec(struct hs_boot *b)
{
    char seed_path[BOOT_PATH_MAX];
    char rnd_path[BOOT_PATH_MAX];
    unsigned char seed[SEED_LEN];
    int fd;
    int out;
    int rc;
    ssize_t got;

    if (hs_boot_path(b, seed_path, sizeof(seed_path), SEED_FILE) != 0)
        return -ENAMETOOLONG;
    /* Under --root the fake tree may carry its own urandom; on a real boot
     * this is the kernel's. */
    if (hs_boot_path(b, rnd_path, sizeof(rnd_path), "/dev/urandom") != 0)
        return -ENAMETOOLONG;

    fd = open(seed_path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        /* The precheck said there is a seed, so this is a race with something
         * else removing it. Less entropy, not a failed boot. */
        hs_log(HS_LOG_WARN, "boot S7: cannot open %s: %s", seed_path,
               strerror(errno));
        return 0;
    }
    got = read_full(fd, seed, sizeof(seed));
    (void)close(fd);
    if (got != SEED_LEN) {
        hs_log(HS_LOG_WARN, "boot S7: %s is not a seed (%zd bytes)", seed_path,
               got);
        return 0; /* the file is wrong; a boot is not the time to argue */
    }

    out = open(rnd_path, O_WRONLY | O_CLOEXEC);
    if (out < 0) {
        hs_log(HS_LOG_WARN, "boot S7: cannot open %s: %s", rnd_path,
               strerror(errno));
        return 0;
    }
    rc = hs_write_all(out, seed, sizeof(seed));
    (void)close(out);
    if (rc < 0) {
        hs_log(HS_LOG_WARN, "boot S7: cannot stir the seed in: %s",
               strerror(-rc));
        return 0;
    }
    hs_log(HS_LOG_INFO, "boot S7: %d bytes of seed from the last boot", SEED_LEN);
    return 0;
}

/*
 * No verify: there is no way to read back what was written into the pool, and
 * a stage that cannot check its own work must not pretend to.
 *
 * skip_in_container: the pool being stirred belongs to the host kernel, so
 * mixing 512 bytes of the host's own entropy back into it is a no-op, and the
 * file would sit in a /var that the runtime owns -- an image layer or a bind
 * mount somebody else keeps. Entropy we do not own, written where we do not
 * belong. systemd skips its random seed in containers for the same reason.
 */
const struct hs_stage hs_stage_s7 = { "S7", "random-seed", true, false, s7_pre,
                                      s7_exec, NULL };

/* ---- the shutdown half --------------------------------------------------- */

/*
 * Reads a fresh 512 bytes from /dev/urandom and puts them where the next boot
 * will look, atomically: tmp file, fsync, rename. A half-written seed from a
 * power cut would be worse than no seed, because the next boot would stir four
 * hundred bytes of zeros into the pool and call it entropy.
 *
 * Returns 0, or -errno. `root` is the boot root prefix ("" for real).
 */
static int sync_dir(const char *dir)
{
    int dfd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    int rc = 0;

    if (dfd < 0)
        return -errno;
    if (fsync(dfd) != 0)
        rc = -errno;
    (void)close(dfd);
    return rc;
}

int hs_boot_seed_save(const char *root)
{
    struct hs_boot b = { .root = root ? root : "" };
    unsigned char seed[SEED_LEN];
    char dir[BOOT_PATH_MAX];
    char path[BOOT_PATH_MAX];
    char tmp[BOOT_PATH_MAX];
    int fd;
    int rc;

    if (hs_boot_path(&b, dir, sizeof(dir), SEED_DIR) != 0 ||
        hs_boot_path(&b, path, sizeof(path), SEED_FILE) != 0 ||
        hs_boot_path(&b, tmp, sizeof(tmp), SEED_FILE ".tmp") != 0)
        return -ENAMETOOLONG;

    rc = hs_boot_mkdir_p(dir);
    if (rc < 0)
        return rc;

    fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return -errno;
    rc = (int)read_full(fd, seed, sizeof(seed));
    (void)close(fd);
    if (rc != SEED_LEN)
        return rc < 0 ? rc : -EIO;

    fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0)
        return -errno;
    rc = hs_write_all(fd, seed, sizeof(seed));
    if (rc == 0 && fsync(fd) != 0)
        rc = -errno;
    (void)close(fd);
    if (rc < 0) {
        (void)unlink(tmp);
        return rc;
    }
    if (rename(tmp, path) != 0) {
        rc = -errno;
        (void)unlink(tmp);
        return rc;
    }
    /* rename() publishes the name; the directory holding that name is a
     * separate piece of state and needs its own fsync. Without it a power
     * loss can leave the old seed (or no seed) with the new bytes on disk
     * unreferenced -- an fsync of the file alone does not cover the name. */
    return sync_dir(dir);
}
