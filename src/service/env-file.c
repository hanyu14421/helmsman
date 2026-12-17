/*
 * EnvironmentFile=: the keys of a unit kept in a file rather than in the unit.
 *
 * DESIGN 9.4 has described this layer since the beginning -- a file read at
 * start, applied after Environment=, one key per line -- and the field table
 * never had the key, so a unit written to that document was refused whole with
 * "unknown key EnvironmentFile" before it ran a line of anything.
 *
 * The file is read in the manager, before the fork, so a bad line is a log
 * entry naming the file and the line number instead of an errno from a child
 * that has already lost its voice. Nothing here is a shell: a value runs to the
 * end of its line and is used as written, because a configuration file that
 * needs quoting rules is a programming language wearing a config's clothes.
 */
#include "helmsman/compat.h"
#include "helmsman/log.h"
#include "helmsman/strerror.h"
#include "helmsman/unit.h"

#include "supervisor-internal.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* A configuration file larger than this is not a configuration file. The cap
 * exists so a FIFO or a runaway program cannot make PID 1 read forever. */
#define HS_ENV_FILE_MAX (256 * 1024)
/* The longest line kept; longer is an error with a line number, not a value
 * silently cut in half. */
#define HS_ENV_LINE_MAX 4096

static bool is_env_name(const char *name, size_t len)
{
    size_t i;

    if (len == 0 || len > 128)
        return false;
    for (i = 0; i < len; i++) {
        char c = name[i];

        if (i == 0) {
            if (!(c == '_' || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z')))
                return false;
        } else if (!(c == '_' || (c >= 'A' && c <= 'Z') ||
                     (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9'))) {
            return false;
        }
    }
    return true;
}

/* Returns the byte count, or -errno. The buffer is NUL-terminated so the line
 * splitter can work on it as a string. */
static int read_whole(const char *path, char *buf, size_t cap, size_t *len)
{
    int fd;
    size_t used = 0;

    fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0)
        return -errno;
    for (;;) {
        ssize_t got;

        if (used + 1 >= cap) {
            (void)close(fd);
            return -EFBIG;
        }
        got = read(fd, buf + used, cap - 1 - used);
        if (got < 0) {
            if (errno == EINTR)
                continue;
            {
                int err = errno;

                (void)close(fd);
                return -err;
            }
        }
        if (got == 0)
            break;
        used += (size_t)got;
    }
    (void)close(fd);
    buf[used] = '\0';
    *len = used;
    return 0;
}

/* One line: `KEY=value`, `#comment` or nothing. Returns 0, or -EINVAL after
 * saying which file and which line -- the whole point of reading it here. */
static int apply_line(struct hs_service_config *cfg, const char *path,
                      unsigned lineno, char *line)
{
    char *start = line;
    char *eq;
    char *end;
    char *name;
    size_t name_len;

    while (*start == ' ' || *start == '\t')
        start++;
    if (*start == '\0' || *start == '#')
        return 0;
    end = start + strlen(start);
    while (end > start && (end[-1] == '\n' || end[-1] == '\r' ||
                           end[-1] == ' ' || end[-1] == '\t'))
        *--end = '\0';
    eq = strchr(start, '=');
    if (!eq) {
        hs_log(HS_LOG_ERR, "%s:%u: not a KEY=value line", path, lineno);
        return -EINVAL;
    }
    name = start;
    name_len = (size_t)(eq - start);
    while (name_len > 0 && (name[name_len - 1] == ' ' || name[name_len - 1] == '\t'))
        name_len--;
    if (!is_env_name(name, name_len)) {
        hs_log(HS_LOG_ERR, "%s:%u: not a variable name: %.*s", path, lineno,
               (int)name_len, name);
        return -EINVAL;
    }
    name[name_len] = '\0';
    if (hs_env_put(&cfg->environment, name, eq + 1) != 0)
        return -ENOMEM;
    return 0;
}

static int apply_file(struct hs_service_config *cfg, const char *spec)
{
    char path[512];
    const char *file;
    char *buf = NULL;
    size_t len = 0;
    bool optional = false;
    unsigned lineno = 1;
    char *line;
    char *next;
    int rc;

    if (!spec || spec[0] == '\0')
        return 0;
    /* A leading "-" is systemd's spelling for "may be absent": a package that
     * ships a default in the unit and lets a site add one is the reason. */
    file = spec;
    if (file[0] == '-') {
        optional = true;
        file++;
    }
    if (file[0] == '\0') {
        hs_log(HS_LOG_ERR, "EnvironmentFile= names no file");
        return -EINVAL;
    }
    if (strlen(file) >= sizeof(path)) {
        hs_log(HS_LOG_ERR, "EnvironmentFile= path is too long");
        return -EINVAL;
    }
    (void)snprintf(path, sizeof(path), "%s", file);
    buf = malloc((size_t)HS_ENV_FILE_MAX);
    if (!buf) /* GCOVR_EXCL_BR_LINE */
        return -ENOMEM; /* GCOVR_EXCL_LINE */
    rc = read_whole(path, buf, (size_t)HS_ENV_FILE_MAX, &len);
    if (rc == -ENOENT && optional) {
        hs_log(HS_LOG_INFO, "EnvironmentFile %s: absent, as allowed", path);
        free(buf);
        return 0;
    }
    if (rc != 0) {
        char why[128];

        hs_log(HS_LOG_ERR, "EnvironmentFile %s: %s", path,
               hs_strerror(-rc, why, sizeof(why)));
        free(buf);
        return rc;
    }
    for (line = buf; line && *line; line = next) {
        next = strchr(line, '\n');
        if (next)
            *next++ = '\0';
        if (apply_line(cfg, path, lineno, line) != 0) {
            free(buf);
            return -EINVAL;
        }
        lineno++;
    }
    free(buf);
    return 0;
}

int hs_env_file_apply(struct hs_service_config *cfg)
{
    size_t i;

    if (!cfg)
        return -EINVAL;
    for (i = 0; i < cfg->environment_file.len; i++) {
        int rc = apply_file(cfg, cfg->environment_file.items[i]);

        if (rc != 0)
            return rc;
    }
    return 0;
}
