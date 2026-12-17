/*
 * See include/helmsman/install.h for the model. This file only does file
 * system work: no supervisor, no event loop, so every rule here is testable
 * against a temporary directory.
 */
#include "helmsman/compat.h"
#include "helmsman/install.h"
#include "helmsman/str.h"

#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <sys/stat.h>
#include <sys/types.h>

static bool has_suffix(const char *s, const char *suffix)
{
    size_t n = strlen(s);
    size_t m = strlen(suffix);

    return n >= m && strcmp(s + n - m, suffix) == 0;
}

/* systemd's install world is built on targets; this one is not. A name ending
 * in `.target` is still a legal pointer -- it is just a pointer to nothing. */
static bool name_is_target(const char *name)
{
    return has_suffix(name, ".target");
}

/* out = "a/b"; -ENAMETOOLONG rather than a silently truncated path. */
static int join2(char *out, size_t cap, const char *a, const char *b)
{
    int n = snprintf(out, cap, "%s/%s", a, b);

    if (n < 0 || (size_t)n >= cap)
        return -ENAMETOOLONG;
    return 0;
}

void hs_unit_dirs_default(struct hs_unit_dirs *dirs)
{
    dirs->etc = HS_UNIT_DIR_ETC;
    dirs->lib = HS_UNIT_DIR_LIB;
}

bool hs_unit_name_normalize(const char *name, char *buf, size_t cap)
{
    size_t len;

    if (!name || name[0] == '\0' || strchr(name, '/') != NULL)
        return false;
    len = strlen(name);
    /* A name that already carries a suffix is a unit name; only a bare name
     * gets ".service" appended. */
    if (has_suffix(name, HS_UNIT_SUFFIX) ||
        has_suffix(name, HS_UNIT_SUFFIX_SOCKET) ||
        has_suffix(name, HS_UNIT_SUFFIX_TIMER) ||
        has_suffix(name, HS_UNIT_SUFFIX_MOUNT) ||
        has_suffix(name, HS_UNIT_SUFFIX_SWAP)) {
        if (len >= cap)
            return false;
        (void)snprintf(buf, cap, "%s", name);
        return true;
    }
    if (len + strlen(HS_UNIT_SUFFIX) >= cap)
        return false;
    (void)snprintf(buf, cap, "%s%s", name, HS_UNIT_SUFFIX);
    return true;
}

int hs_unit_resolve(const struct hs_unit_dirs *dirs, const char *name,
                    char *path, size_t cap)
{
    char unit[HS_UNIT_NAME_MAX];

    if (!hs_unit_name_normalize(name, unit, sizeof(unit)))
        return -EINVAL;
    if (join2(path, cap, dirs->etc, unit) != 0)
        return -ENAMETOOLONG;
    if (access(path, F_OK) == 0)
        return 0;
    if (join2(path, cap, dirs->lib, unit) != 0)
        return -ENAMETOOLONG;
    if (access(path, F_OK) == 0)
        return 0;
    return -ENOENT;
}

bool hs_unit_masked_path(const char *path)
{
    char target[64];
    ssize_t n = readlink(path, target, sizeof(target) - 1);

    if (n <= 0)
        return false;
    target[n] = '\0';
    return strcmp(target, HS_MASK_TARGET) == 0;
}

static bool vec_has(const struct hs_strvec *v, const char *name)
{
    size_t i;

    for (i = 0; i < v->len; i++) {
        if (strcmp(v->items[i], name) == 0)
            return true;
    }
    return false;
}

static int cmp_names(const void *a, const void *b)
{
    const char *const *sa = a;
    const char *const *sb = b;

    return strcmp(*sa, *sb);
}

static void vec_sort(struct hs_strvec *v)
{
    if (v->len > 1)
        qsort(v->items, v->len, sizeof(v->items[0]), cmp_names);
}

/*
 * Collect entries of `dir` whose name ends in `suffix`. When `dirs_only` is
 * set, a suffix match must also be a directory. A missing directory is not an
 * error: the first install creates it, and a machine with no /usr/lib units is
 * normal. Names already in `out` are skipped, which is how /etc shadows
 * /usr/lib without a second pass.
 */
static int collect(struct hs_strvec *out, const char *dir, const char *suffix,
                   bool dirs_only)
{
    DIR *d;
    struct dirent *e;
    int rc = 0;

    d = opendir(dir);
    if (!d) {
        /* A directory that is not there is a machine that has nothing to load
         * from it -- normal, and the usual case on a fresh root. Anything else
         * is a scan that did not happen: EACCES on /etc/helmsman would otherwise
         * be indistinguishable from an empty one, and the machine would come up
         * with no units and no complaint. */
        return errno == ENOENT || errno == ENOTDIR ? 0 : -errno;
    }
    for (;;) {
        char full[512];
        struct stat st;

        /* Cleared every time: readdir is how the end of the stream is told from
         * an error, and a stat() that failed below has already set errno. */
        errno = 0;
        e = readdir(d);
        if (!e)
            break;
        if (e->d_name[0] == '.')
            continue;
        if (!has_suffix(e->d_name, suffix))
            continue;
        if (vec_has(out, e->d_name))
            continue;
        if (join2(full, sizeof(full), dir, e->d_name) != 0)
            continue;
        if (stat(full, &st) != 0) {
            /* Gone between readdir and stat is a race with `disable`; the
             * entry is simply not there any more. Any other failure means this
             * name could not be classified, and guessing is what this function
             * must not do: a unit that is skipped here is a unit that will not
             * start, for a reason nobody will be told. */
            if (errno == ENOENT)
                continue;
            if (rc == 0)
                rc = -errno;
            continue;
        }
        /* A directory called "foo.service" is not a unit and not an enable
         * link; only the suffix is a hint, the type is the answer. */
        if (S_ISDIR(st.st_mode) != dirs_only)
            continue;
        if (hs_strvec_push_dup(out, e->d_name) != 0) {
            rc = -ENOMEM;
            break;
        }
    }
    if (rc == 0 && errno != 0)
        rc = -errno; /* readdir says why it stopped */
    (void)closedir(d);
    return rc;
}

int hs_unit_scan(const struct hs_unit_dirs *dirs, struct hs_strvec *out)
{
    static const char *const suffixes[] = {
        HS_UNIT_SUFFIX, HS_UNIT_SUFFIX_SOCKET, HS_UNIT_SUFFIX_TIMER,
        HS_UNIT_SUFFIX_MOUNT, HS_UNIT_SUFFIX_SWAP,
    };
    int rc = 0;
    size_t i;

    if (!dirs || !out)
        return -EINVAL;
    /* Every kind, both directories: a socket unit is a unit (a scan that does
     * not see it cannot honour an enable link), a timer starts a service nobody
     * enables, and a mount unit is the one kind whose name comes from outside
     * the file. One loop over the suffixes, so a new kind is one line and not
     * six -- the table this replaced had /etc and /usr/lib typed out by hand
     * for each of them. */
    for (i = 0; i < HS_ARRAY_LEN(suffixes) && rc == 0; i++) {
        int r = collect(out, dirs->etc, suffixes[i], false);

        if (r < 0) {
            rc = r;
            break;
        }
        r = collect(out, dirs->lib, suffixes[i], false);
        if (r < 0)
            rc = r;
    }
    vec_sort(out);
    return rc;
}

int hs_unit_wants_links(const struct hs_unit_dirs *dirs, const char *name,
                        struct hs_strvec *out)
{
    char unit[HS_UNIT_NAME_MAX];
    char dir[HS_UNIT_NAME_MAX + sizeof(HS_WANTS_SUFFIX)];
    char path[512];
    int n;
    int rc;

    if (!dirs || !out)
        return -EINVAL;
    /* The name is used verbatim, exactly as `enable` spelled the directory:
     * WantedBy=local-fs.service creates local-fs.service.wants, and no code
     * path appends a suffix the installer would not have appended. */
    if (name[0] == '\0' || strchr(name, '/') != NULL ||
        strlen(name) >= sizeof(unit))
        return -EINVAL;
    (void)snprintf(unit, sizeof(unit), "%s", name);
    n = snprintf(dir, sizeof(dir), "%s%s", unit, HS_WANTS_SUFFIX);
    if (n < 0 || (size_t)n >= sizeof(dir))
        return -ENAMETOOLONG;
    /* /etc first, so an identical vendor link does not appear twice. */
    rc = join2(path, sizeof(path), dirs->etc, dir) == 0
             ? collect(out, path, HS_UNIT_SUFFIX, false) : 0;
    if (rc >= 0 && join2(path, sizeof(path), dirs->lib, dir) == 0) {
        int r = collect(out, path, HS_UNIT_SUFFIX, false);

        if (r < 0)
            rc = r;
    }
    vec_sort(out);
    return rc < 0 ? rc : 0;
}

static int ensure_dir(const char *path)
{
    if (mkdir(path, 0755) == 0)
        return 0;
    if (errno == EEXIST)
        return 0;
    return -errno;
}

/* Creates `link` -> `target`, replacing a link that points somewhere else.
 * Returns 1 when a new link was made, 0 when it was already right. */
static int place_link(const char *link, const char *target, char *msg,
                      size_t cap)
{
    struct stat st;
    char old[512];
    ssize_t n;

    if (lstat(link, &st) == 0) {
        if (!S_ISLNK(st.st_mode)) {
            (void)snprintf(msg, cap, "%s exists and is not a link", link);
            return -EEXIST;
        }
        n = readlink(link, old, sizeof(old) - 1);
        if (n > 0) {
            old[n] = '\0';
            if (strcmp(old, target) == 0)
                return 0;
        }
        if (unlink(link) != 0) {
            (void)snprintf(msg, cap, "cannot replace %s: %s", link,
                           strerror(errno));
            return -errno;
        }
    } else if (errno != ENOENT) {
        (void)snprintf(msg, cap, "cannot look at %s: %s", link,
                       strerror(errno));
        return -errno;
    }
    if (symlink(target, link) != 0) {
        (void)snprintf(msg, cap, "cannot create %s: %s", link, strerror(errno));
        return -errno;
    }
    return 1;
}

int hs_unit_enable(const struct hs_unit_dirs *dirs, const char *name,
                   const struct hs_strvec *wanted_by, char *msg, size_t cap)
{
    char unit[HS_UNIT_NAME_MAX];
    char real[512];
    size_t made = 0;
    size_t i;
    int rc;

    if (!hs_unit_name_normalize(name, unit, sizeof(unit))) {
        (void)snprintf(msg, cap, "not a unit name");
        return -EINVAL;
    }
    rc = hs_unit_resolve(dirs, unit, real, sizeof(real));
    if (rc != 0) {
        (void)snprintf(msg, cap, "%s: no such unit", unit);
        return rc;
    }
    if (hs_unit_masked_path(real)) {
        (void)snprintf(msg, cap, "%s is masked; unmask it first", unit);
        return -EINVAL;
    }
    if (!wanted_by || wanted_by->len == 0) {
        (void)snprintf(msg, cap, "%s has no [Install] WantedBy=", unit);
        return -EINVAL;
    }

    rc = ensure_dir(dirs->etc);
    if (rc != 0) {
        (void)snprintf(msg, cap, "cannot create %s: %s", dirs->etc,
                       strerror(-rc));
        return rc;
    }

    for (i = 0; i < wanted_by->len; i++) {
        const char *w = wanted_by->items[i];
        char dir[512];
        char link[512];
        char target[512];
        int n;
        int placed;

        if (w[0] == '\0' || strchr(w, '/') != NULL) {
            (void)snprintf(msg, cap, "WantedBy= names a bad unit: \"%s\"", w);
            return -EINVAL;
        }
        /* No targets here. A real systemd unit almost always says
         * `WantedBy=multi-user.target`, and the link it asks for would be
         * created and then read by nobody: targets are not units this manager
         * has, and boot is decided by AtBoot= alone. Refusing here keeps the
         * tree honest -- an enable that prints "1 new link" and changes nothing
         * is worse than an enable that says why it will not. */
        if (name_is_target(w)) {
            (void)snprintf(msg, cap,
                           "%s: there are no targets: a unit in the directory "
                           "starts at boot on its own (AtBoot=), so there is "
                           "nothing to link this one into", w);
            return -EINVAL;
        }
        n = snprintf(dir, sizeof(dir), "%s/%s%s", dirs->etc, w,
                     HS_WANTS_SUFFIX);
        if (n < 0 || (size_t)n >= sizeof(dir)) {
            (void)snprintf(msg, cap, "path too long");
            return -ENAMETOOLONG;
        }
        rc = ensure_dir(dir);
        if (rc != 0) {
            (void)snprintf(msg, cap, "cannot create %s: %s", dir, strerror(-rc));
            return rc;
        }
        if (join2(link, sizeof(link), dir, unit) != 0) {
            (void)snprintf(msg, cap, "path too long");
            return -ENAMETOOLONG;
        }
        /* A unit in /etc gets a relative link, so the tree stays correct when
         * it is copied. A vendor unit is pointed at by absolute path, the same
         * way systemd does it: the link is written in /etc and the file is
         * not ours to move. */
        if (strncmp(real, dirs->etc, strlen(dirs->etc)) == 0)
            (void)snprintf(target, sizeof(target), "../%s", unit);
        else
            (void)snprintf(target, sizeof(target), "%s", real);

        placed = place_link(link, target, msg, cap);
        if (placed < 0)
            return placed;
        made += (size_t)placed;
    }
    (void)snprintf(msg, cap, "%s enabled (%zu new link%s)", unit, made,
                   made == 1 ? "" : "s");
    return 0;
}

int hs_unit_disable(const struct hs_unit_dirs *dirs, const char *name,
                    char *msg, size_t cap)
{
    char unit[HS_UNIT_NAME_MAX];
    struct hs_strvec dirs_found = { NULL, 0 };
    size_t removed = 0;
    size_t i;

    if (!hs_unit_name_normalize(name, unit, sizeof(unit))) {
        (void)snprintf(msg, cap, "not a unit name");
        return -EINVAL;
    }
    collect(&dirs_found, dirs->etc, HS_WANTS_SUFFIX, true);
    for (i = 0; i < dirs_found.len; i++) {
        char dir[512];
        char link[512];

        if (join2(dir, sizeof(dir), dirs->etc, dirs_found.items[i]) != 0)
            continue;
        if (join2(link, sizeof(link), dir, unit) != 0)
            continue;
        if (unlink(link) == 0)
            removed++;
    }
    hs_strvec_clear(&dirs_found);
    if (removed == 0)
        (void)snprintf(msg, cap, "%s is not enabled", unit);
    else
        (void)snprintf(msg, cap, "%s disabled (%zu link%s removed)", unit,
                       removed, removed == 1 ? "" : "s");
    return 0;
}

int hs_unit_mask(const struct hs_unit_dirs *dirs, const char *name,
                 char *msg, size_t cap)
{
    char unit[HS_UNIT_NAME_MAX];
    char path[512];
    struct stat st;
    int rc;

    if (!hs_unit_name_normalize(name, unit, sizeof(unit))) {
        (void)snprintf(msg, cap, "not a unit name");
        return -EINVAL;
    }
    rc = ensure_dir(dirs->etc);
    if (rc != 0) {
        (void)snprintf(msg, cap, "cannot create %s: %s", dirs->etc,
                       strerror(-rc));
        return rc;
    }
    rc = join2(path, sizeof(path), dirs->etc, unit);
    if (rc != 0) {
        (void)snprintf(msg, cap, "path too long");
        return rc;
    }
    if (lstat(path, &st) == 0) {
        if (S_ISLNK(st.st_mode)) {
            if (hs_unit_masked_path(path)) {
                (void)snprintf(msg, cap, "%s is already masked", unit);
                return 0;
            }
            if (unlink(path) != 0) {
                (void)snprintf(msg, cap, "cannot replace %s: %s", path,
                               strerror(errno));
                return -errno;
            }
        } else {
            /* Refusing beats destroying: a real file in /etc may be the only
             * copy of this unit on the machine. */
            (void)snprintf(msg, cap,
                           "%s is a real file in %s, not a link; move it first",
                           unit, dirs->etc);
            return -EEXIST;
        }
    }
    if (symlink(HS_MASK_TARGET, path) != 0) {
        (void)snprintf(msg, cap, "cannot create %s: %s", path, strerror(errno));
        return -errno;
    }
    (void)snprintf(msg, cap, "%s masked", unit);
    return 0;
}

int hs_unit_unmask(const struct hs_unit_dirs *dirs, const char *name,
                   char *msg, size_t cap)
{
    char unit[HS_UNIT_NAME_MAX];
    char path[512];
    int rc;

    if (!hs_unit_name_normalize(name, unit, sizeof(unit))) {
        (void)snprintf(msg, cap, "not a unit name");
        return -EINVAL;
    }
    rc = join2(path, sizeof(path), dirs->etc, unit);
    if (rc != 0) {
        (void)snprintf(msg, cap, "path too long");
        return rc;
    }
    if (!hs_unit_masked_path(path)) {
        (void)snprintf(msg, cap, "%s is not masked", unit);
        return 0;
    }
    if (unlink(path) != 0) {
        (void)snprintf(msg, cap, "cannot remove %s: %s", path, strerror(errno));
        return -errno;
    }
    (void)snprintf(msg, cap, "%s unmasked", unit);
    return 0;
}

void hs_unit_install_state(const struct hs_unit_dirs *dirs, const char *name,
                           char *buf, size_t cap)
{
    char unit[HS_UNIT_NAME_MAX];
    char path[512];
    struct hs_strvec dirs_found = { NULL, 0 };
    size_t i;

    if (!hs_unit_name_normalize(name, unit, sizeof(unit))) {
        (void)snprintf(buf, cap, "unknown");
        return;
    }
    if (join2(path, sizeof(path), dirs->etc, unit) == 0 &&
        hs_unit_masked_path(path)) {
        (void)snprintf(buf, cap, "masked");
        return;
    }
    if (hs_unit_resolve(dirs, unit, path, sizeof(path)) != 0) {
        (void)snprintf(buf, cap, "unknown");
        return;
    }
    /* Enabled means "some .wants/ directory holds a link to this unit"; the
     * owner does not matter, which is why the whole set is scanned rather than
     * the unit's own WantedBy=. */
    collect(&dirs_found, dirs->etc, HS_WANTS_SUFFIX, true);
    collect(&dirs_found, dirs->lib, HS_WANTS_SUFFIX, true);
    for (i = 0; i < dirs_found.len; i++) {
        char dir[512];
        char link[512];

        if (join2(dir, sizeof(dir), dirs->etc, dirs_found.items[i]) != 0)
            continue;
        if (join2(link, sizeof(link), dir, unit) != 0)
            continue;
        if (access(link, F_OK) == 0) {
            (void)snprintf(buf, cap, "enabled");
            hs_strvec_clear(&dirs_found);
            return;
        }
    }
    hs_strvec_clear(&dirs_found);
    (void)snprintf(buf, cap, "disabled");
}
