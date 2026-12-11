/*
 * S6 machine-id and S8 hostname: the two identities the rest of the boot
 * needs and neither of which costs a mount.
 *
 * machine-id: /etc/machine-id is the one that survives; when it is missing or
 * empty a fresh 32 hex digits go to /run/machine-id (and to /etc/machine-id
 * when that is writable), because journald and friends accept the volatile one
 * and a machine without an id is worse than a machine whose id changes.
 *
 * hostname: only when /etc/hostname says something. The kernel's default from
 * the initramfs is not ours to overwrite.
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

/* sethostname is Linux-only and, on glibc, hidden behind _DEFAULT_SOURCE,
 * which this project does not take (meson.build keeps the feature level at
 * POSIX). The symbol is in the ABI either way, so the prototype is written
 * here rather than widening the feature level for one call. */
extern int sethostname(const char *name, size_t len);

#define MACHINE_ID_LEN 32
#define MACHINE_ID_TMP "/run/helmsman"

static bool is_hex_id(const char *s)
{
    size_t i;

    if (!s || strlen(s) != MACHINE_ID_LEN)
        return false;
    for (i = 0; i < MACHINE_ID_LEN; i++) {
        char c = s[i];

        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f')))
            return false;
    }
    return true;
}

/* The id we already have: the persistent one, or the volatile one left by an
 * earlier pass of this very stage (a re-exec after a crash). */
static bool id_in(const struct hs_boot *b, const char *rel)
{
    char path[BOOT_PATH_MAX];
    char *text;
    size_t len = 0;
    bool ok;

    if (hs_boot_path(b, path, sizeof(path), rel) != 0)
        return false;
    text = hs_file_read(path, 128, &len);
    if (!text)
        return false;
    ok = is_hex_id(text);
    free(text);
    return ok;
}

static bool have_machine_id(const struct hs_boot *b)
{
    return id_in(b, "/etc/machine-id") || id_in(b, "/run/machine-id");
}

static int write_id(const char *path, const char *id, mode_t mode)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, mode);
    size_t want = MACHINE_ID_LEN + 1;
    ssize_t wrote;

    if (fd < 0)
        return -errno;
    wrote = write(fd, id, want);
    (void)close(fd);
    return wrote == (ssize_t)want ? 0 : -EIO;
}

static int s6_pre(struct hs_boot *b)
{
    if (have_machine_id(b))
        return 1;
    return 0;
}

static int s6_exec(struct hs_boot *b)
{
    static const char hex[] = "0123456789abcdef";
    unsigned char raw[MACHINE_ID_LEN / 2];
    char id[MACHINE_ID_LEN + 2];
    char path[BOOT_PATH_MAX];
    char dir[BOOT_PATH_MAX];
    size_t got = 0;
    size_t i;
    int fd;
    int rc;

    fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return -errno;
    while (got < sizeof(raw)) {
        ssize_t n = read(fd, raw + got, sizeof(raw) - got);

        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0) {
            (void)close(fd);
            return -(n < 0 ? errno : EIO);
        }
        got += (size_t)n;
    }
    (void)close(fd);
    for (i = 0; i < sizeof(raw); i++) {
        id[i * 2] = hex[raw[i] >> 4];
        id[i * 2 + 1] = hex[raw[i] & 0x0f];
    }
    id[MACHINE_ID_LEN] = '\0';

    if (hs_boot_path(b, dir, sizeof(dir), MACHINE_ID_TMP) != 0)
        return -ENAMETOOLONG;
    if (hs_boot_mkdir_p(dir) < 0)
        return -errno; /* the errno of the mkdir that failed, not a guess */
    if (hs_boot_path(b, path, sizeof(path), "/run/machine-id") != 0)
        return -ENAMETOOLONG;
    rc = write_id(path, id, 0444);
    if (rc < 0) {
        hs_log(HS_LOG_ERR, "boot S6: cannot write %s: %s", path,
               strerror(-rc));
        return rc;
    }
    if (hs_boot_path(b, dir, sizeof(dir), "/etc") != 0)
        return -ENAMETOOLONG;
    (void)hs_boot_mkdir_p(dir);
    if (hs_boot_path(b, path, sizeof(path), "/etc/machine-id") != 0)
        return -ENAMETOOLONG;
    rc = write_id(path, id, 0444);
    if (rc < 0) {
        hs_log(HS_LOG_WARN, "boot S6: %s stays as it is (%s); the volatile id "
                            "in /run/machine-id is what this boot uses",
               path, strerror(-rc));
    }
    hs_log(HS_LOG_INFO, "boot S6: machine-id %s", id);
    return 0;
}

static int s6_verify(struct hs_boot *b)
{
    char path[BOOT_PATH_MAX];
    char *text;
    size_t len = 0;

    if (hs_boot_path(b, path, sizeof(path), "/run/machine-id") != 0)
        return -ENAMETOOLONG;
    text = hs_file_read(path, 128, &len);
    if (!text)
        return -errno;
    if (!is_hex_id(text)) {
        hs_log(HS_LOG_ERR, "boot S6: %s did not come out as an id", path);
        free(text);
        return -EINVAL;
    }
    free(text);
    return 0;
}

const struct hs_stage hs_stage_s6 = { "S6", "machine-id", false, false, s6_pre,
                                      s6_exec, s6_verify };

/* ---- S8: hostname -------------------------------------------------------- */

/* The name in /etc/hostname, trimmed, or NULL. */
static char *read_hostname(const struct hs_boot *b)
{
    char path[BOOT_PATH_MAX];
    char *text;
    size_t len = 0;

    if (hs_boot_path(b, path, sizeof(path), "/etc/hostname") != 0)
        return NULL;
    text = hs_file_read(path, 256, &len);
    if (!text)
        return NULL;
    while (len > 0 && (text[len - 1] == '\n' || text[len - 1] == '\r' ||
                       text[len - 1] == ' ' || text[len - 1] == '\t'))
        text[--len] = '\0';
    if (len == 0 || len > 64) {
        free(text);
        return NULL;
    }
    return text;
}

static int s8_pre(struct hs_boot *b)
{
    char *name = read_hostname(b);

    if (!name) {
        hs_log(HS_LOG_INFO, "boot S8: no /etc/hostname");
        return 1;
    }
    free(name);
    return 0;
}

static int s8_exec(struct hs_boot *b)
{
    char *name = read_hostname(b);
    int rc;

    if (!name)
        return -ENOENT;
    rc = sethostname(name, strlen(name));
    if (rc != 0) {
        rc = -errno;
        hs_log(HS_LOG_ERR, "boot S8: cannot set the hostname to %s: %s", name,
               strerror(-rc));
        free(name);
        return rc;
    }
    hs_log(HS_LOG_INFO, "boot S8: hostname %s", name);
    free(name);
    return 0;
}

static int s8_verify(struct hs_boot *b)
{
    char want[65];
    char got[256];
    char *name = read_hostname(b);

    if (!name)
        return -ENOENT;
    (void)snprintf(want, sizeof(want), "%s", name);
    free(name);
    got[0] = '\0';
    if (gethostname(got, sizeof(got)) != 0)
        return -errno;
    got[sizeof(got) - 1] = '\0';
    if (strcmp(got, want) != 0) {
        hs_log(HS_LOG_ERR, "boot S8: the kernel says the hostname is \"%s\", "
                           "not \"%s\"", got, want);
        return -EINVAL;
    }
    return 0;
}

const struct hs_stage hs_stage_s8 = { "S8", "hostname", false, false, s8_pre,
                                      s8_exec, s8_verify };
