/*
 * RuntimeDirectory= / StateDirectory= / CacheDirectory= / LogsDirectory=: the
 * directories a unit needs to exist before its first process does.
 *
 * Four roots, two rules. Runtime is the manager's own scratch space: made
 * before ExecStartPre= so even the preparation step can use it, and removed
 * when the unit finally stops -- a runtime directory that outlives its service
 * is a stale socket file with a directory around it. State, cache and logs are
 * the service's memory: made the same way, never removed by us, because the
 * whole point is that they are still there next time.
 *
 * The absolute paths become $RUNTIME_DIRECTORY and friends ("a:b" for
 * several), which is how a service learns the name without hard-coding /run.
 *
 * Every operation walks the tree by directory descriptor (openat/mkdirat/
 * fstatat/unlinkat) and never follows a symbolic link. A name in the unit file
 * is a promise about the root the manager was given; a link planted under that
 * root would turn "make me a directory" into "write wherever the link points",
 * and the same for the teardown, which deletes. Checking the name with
 * hs_relpath_ok() is necessary and not sufficient: it says nothing about what
 * is already on disk.
 */
#include "helmsman/compat.h"
#include "helmsman/log.h"
#include "helmsman/service.h"
#include "helmsman/str.h"
#include "helmsman/supervise.h"

#include "supervisor-internal.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>

#define HS_DIRS_PATH_MAX 512

/* The depth a teardown walks. A directory tree deeper than this is not one we
 * made: the name has no ".." and every level was created by us. */
#define HS_DIRS_DEPTH_MAX 32

static void dir_tokens_free(char **v, size_t n)
{
    size_t i;

    for (i = 0; i < n; i++)
        free(v[i]);
    free(v);
}

/* One whitespace-separated token, or the whole string when it has none. */
static int dir_tokens(const char *text, char ***out, size_t *n)
{
    char *copy, *word, *save = NULL;
    char **v = NULL;
    size_t count = 0;

    *out = NULL;
    *n = 0;
    if (!text || text[0] == '\0')
        return 0;
    copy = hs_strdup(text);
    if (!copy)
        return -ENOMEM; /* GCOVR_EXCL_LINE */
    for (word = strtok_r(copy, " \t", &save); word;
         word = strtok_r(NULL, " \t", &save)) {
        char **grown = realloc(v, (count + 1) * sizeof(*grown));

        if (!grown) { /* GCOVR_EXCL_BR_LINE */
            dir_tokens_free(v, count); /* GCOVR_EXCL_LINE */
            free(copy); /* GCOVR_EXCL_LINE */
            return -ENOMEM; /* GCOVR_EXCL_LINE */
        }
        v = grown;
        v[count] = hs_strdup(word);
        if (!v[count]) { /* GCOVR_EXCL_BR_LINE */
            /* The strings already copied are ours: the caller has nothing to
             * free on this path, so freeing only the array would leak them. */
            dir_tokens_free(v, count); /* GCOVR_EXCL_LINE */
            free(copy); /* GCOVR_EXCL_LINE */
            return -ENOMEM; /* GCOVR_EXCL_LINE */
        }
        count++;
    }
    free(copy);
    *out = v;
    *n = count;
    return 0;
}

/* Replace "KEY=..." in the service environment, or append it. Called once per
 * start, so a restart does not pile up copies. The new string is built before
 * the old one is released: if the allocation fails, the array must still hold
 * something the later clear can free. */
static int put_env(struct hs_strvec *vec, const char *key, const char *value)
{
    size_t klen = strlen(key);
    size_t vlen = strlen(value);
    char *entry;

    entry = malloc(klen + vlen + 2);
    if (!entry) /* GCOVR_EXCL_BR_LINE */
        return -ENOMEM; /* GCOVR_EXCL_LINE */
    (void)snprintf(entry, klen + vlen + 2, "%s=%s", key, value);
    {
        size_t i;

        for (i = 0; i < vec->len; i++) {
            if (strncmp(vec->items[i], key, klen) == 0 &&
                vec->items[i][klen] == '=') {
                free(vec->items[i]);
                vec->items[i] = entry;
                return 0;
            }
        }
    }
    if (hs_strvec_push(vec, entry) != 0) { /* GCOVR_EXCL_BR_LINE */
        free(entry); /* GCOVR_EXCL_LINE */
        return -ENOMEM; /* GCOVR_EXCL_LINE */
    }
    return 0;
}

/* The root itself may be a symlink (/var/run on most systems is one): it is
 * the administrator's configuration, followed on purpose. What is below it is
 * not. */
static int open_root(const char *root)
{
    int fd = open(root, O_RDONLY | O_DIRECTORY | O_CLOEXEC);

    if (fd >= 0 || errno != ENOENT)
        return fd;
    if (mkdir(root, 0755) != 0 && errno != EEXIST)
        return -1;
    return open(root, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
}

/* One level: open it, creating it first when it is not there. O_NOFOLLOW is
 * what makes a planted link a refusal instead of a detour; O_DIRECTORY makes a
 * file a refusal instead of a later surprise. */
static int step_level(int *fd, const char *name, mode_t mode)
{
    int next = openat(*fd, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW |
                                      O_CLOEXEC);

    if (next < 0 && errno == ENOENT) {
        if (mkdirat(*fd, name, mode) != 0 && errno != EEXIST)
            return -errno;
        next = openat(*fd, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW |
                                       O_CLOEXEC);
    }
    if (next < 0)
        return -errno;
    (void)close(*fd);
    *fd = next;
    return 0;
}

/* Open one level without creating it. The teardown uses this: a remove that
 * meets a missing parent has nothing to remove, and creating the parent to
 * find that out is how a deleted tree comes back. */
static int step_open(int *fd, const char *name)
{
    int next = openat(*fd, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW |
                                      O_CLOEXEC);

    if (next < 0)
        return -errno;
    (void)close(*fd);
    *fd = next;
    return 0;
}

/* Create every missing level of `rel` under `rootfd`, applying `mode` to the
 * last one only: the parents are plumbing, not the thing the unit asked for. */
static int make_levels(int rootfd, const char *rel, unsigned mode)
{
    char path[HS_DIRS_PATH_MAX];
    char *save = NULL;
    char *word;
    int fd;
    int rc = 0;

    /* Zero is not a mode anyone asks for: it is a caller that never got as
     * far as the defaults, and a 0000 directory is only good for breaking the
     * service that asked for it. */
    if (mode == 0)
        mode = 0755;
    if (strlen(rel) >= sizeof(path))
        return -ENAMETOOLONG;
    (void)snprintf(path, sizeof(path), "%s", rel);
    /* A descriptor of our own: step_level closes the one it leaves, and the
     * caller's root descriptor is used again for the next name. */
    fd = dup(rootfd);
    if (fd < 0)
        return -errno;
    word = strtok_r(path, "/", &save);
    while (word) {
        /* The mode belongs to the last level; the lookahead is how we know
         * which one that is without walking twice. */
        char *next = strtok_r(NULL, "/", &save);

        rc = step_level(&fd, word, next ? 0755 : (mode_t)mode);
        if (rc != 0)
            break;
        word = next;
    }
    (void)close(fd);
    return rc;
}

/* Absolute paths for one key, joined with ':' into $KEY as a side effect.
 * An error leaves earlier directories behind on purpose: they are harmless
 * empty directories, and the start they belonged to has already failed. */
static int prepare_one(struct hs_strvec *names, const char *root,
                       unsigned mode, const char *env_key,
                       struct hs_strvec *env)
{
    char *joined = NULL;
    size_t jlen = 0;
    int rootfd;
    size_t i;

    rootfd = open_root(root);
    if (rootfd < 0) {
        hs_log_errno(HS_LOG_ERR, errno, "cannot open %s", root);
        return -errno;
    }
    for (i = 0; i < names->len; i++) {
        char **words;
        size_t nwords, w;
        int rc = dir_tokens(names->items[i], &words, &nwords);

        if (rc != 0) {
            (void)close(rootfd);
            free(joined);
            return rc;
        }
        for (w = 0; w < nwords; w++) {
            char abs[HS_DIRS_PATH_MAX];
            int n;

            /* The loader checks this too, with a line number; this is the
             * belt for callers that did not go through it. */
            if (!hs_relpath_ok(words[w])) {
                hs_log(HS_LOG_ERR,
                       "directory name '%s' is not relative and clean", words[w]);
                dir_tokens_free(words, nwords);
                (void)close(rootfd);
                free(joined);
                return -EINVAL;
            }
            rc = make_levels(rootfd, words[w], mode);
            if (rc != 0) {
                hs_log_errno(HS_LOG_ERR, -rc, "cannot create %s/%s", root,
                             words[w]);
                dir_tokens_free(words, nwords);
                (void)close(rootfd);
                free(joined);
                return rc;
            }
            n = snprintf(abs, sizeof(abs), "%s/%s", root, words[w]);
            if (n < 0 || (size_t)n >= sizeof(abs)) {
                dir_tokens_free(words, nwords);
                (void)close(rootfd);
                free(joined);
                return -ENAMETOOLONG;
            }
            {
                size_t alen = strlen(abs);
                char *grown = realloc(joined, jlen + (jlen ? 1 : 0) + alen + 1);

                if (!grown) {
                    dir_tokens_free(words, nwords);
                    (void)close(rootfd);
                    free(joined);
                    return -ENOMEM;
                }
                joined = grown;
                if (jlen)
                    joined[jlen++] = ':';
                (void)memcpy(joined + jlen, abs, alen + 1);
                jlen += alen;
            }
        }
        dir_tokens_free(words, nwords);
    }
    (void)close(rootfd);
    if (!joined)
        return 0;
    {
        int rc = put_env(env, env_key, joined);

        free(joined);
        return rc;
    }
}

/* Make the directories this unit asked for. Runs before ExecStartPre=: a
 * preparation step that could not write to $RUNTIME_DIRECTORY would be a
 * different world from the one the service will run in. */
int hs_dirs_prepare(struct hs_supervisor *sup, struct hs_service *svc)
{
    int rc;

    if (!sup || !svc)
        return -EINVAL;
    if (svc->cfg.runtime_directory.len == 0 &&
        svc->cfg.state_directory.len == 0 &&
        svc->cfg.cache_directory.len == 0 &&
        svc->cfg.logs_directory.len == 0)
        return 0;
    /* A unit with no process has nobody to hand a directory to. */
    if (svc->cfg.kind != HS_UNIT_SERVICE || svc->cfg.type == HS_SVC_TYPE_INTERNAL)
        return 0;
    rc = prepare_one(&svc->cfg.runtime_directory, sup->runtime_dir,
                     svc->cfg.runtime_directory_mode, "RUNTIME_DIRECTORY",
                     &svc->cfg.environment);
    if (rc != 0)
        return rc;
    rc = prepare_one(&svc->cfg.state_directory, sup->state_dir,
                     svc->cfg.state_directory_mode, "STATE_DIRECTORY",
                     &svc->cfg.environment);
    if (rc != 0)
        return rc;
    rc = prepare_one(&svc->cfg.cache_directory, sup->cache_dir,
                     svc->cfg.cache_directory_mode, "CACHE_DIRECTORY",
                     &svc->cfg.environment);
    if (rc != 0)
        return rc;
    return prepare_one(&svc->cfg.logs_directory, sup->logs_dir,
                       svc->cfg.logs_directory_mode, "LOGS_DIRECTORY",
                       &svc->cfg.environment);
}

/* Remove one entry from an open directory. A directory is walked through its
 * own descriptor, so an entry that turns into a symlink while we walk is a
 * link we unlink, never a tree behind it that we empty. */
static int remove_tree_at(int parent, const char *name, unsigned depth)
{
    struct stat st;

    if (depth > HS_DIRS_DEPTH_MAX)
        return -ELOOP;
    if (fstatat(parent, name, &st, AT_SYMLINK_NOFOLLOW) != 0)
        return errno == ENOENT ? 0 : -errno;
    if (!S_ISDIR(st.st_mode))
        return unlinkat(parent, name, 0) == 0 || errno == ENOENT ? 0 : -errno;
    {
        int fd = openat(parent, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW |
                                         O_CLOEXEC);
        DIR *dp;
        struct dirent *entry;
        int rc = 0;

        if (fd < 0) {
            if (errno == ENOENT)
                return 0;
            /* Turned into a link (or a file) between the stat and the open:
             * remove the link itself and leave its target alone. */
            if (errno == ELOOP || errno == ENOTDIR)
                return unlinkat(parent, name, 0) == 0 || errno == ENOENT
                           ? 0
                           : -errno;
            return -errno;
        }
        dp = fdopendir(fd);
        if (!dp) {
            int err = errno;

            (void)close(fd);
            return -err;
        }
        while ((entry = readdir(dp)) != NULL) {
            if (strcmp(entry->d_name, ".") == 0 ||
                strcmp(entry->d_name, "..") == 0)
                continue;
            rc = remove_tree_at(dirfd(dp), entry->d_name, depth + 1);
            if (rc != 0)
                break;
        }
        if (closedir(dp) != 0 && rc == 0)
            rc = -errno;
        if (rc != 0)
            return rc;
    }
    {
        int r = unlinkat(parent, name, AT_REMOVEDIR);
        return r == 0 || errno == ENOENT ? 0 : -errno;
    }
}

/* Remove root/rel and everything under it, all by descriptor. Nothing outside
 * the root can be reached: `rel` was checked to be relative and clean, and
 * every step down refuses a link. */
static int remove_path(const char *root, const char *rel)
{
    char path[HS_DIRS_PATH_MAX];
    char *save = NULL;
    char *word;
    char *last = NULL;
    int fd;
    int rc = 0;

    if (strlen(rel) >= sizeof(path))
        return -ENAMETOOLONG;
    (void)snprintf(path, sizeof(path), "%s", rel);
    fd = open(root, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0)
        return errno == ENOENT ? 0 : -errno;
    /* Walk to the parent of the last component, then remove that one entry
     * with its own descriptor. */
    word = strtok_r(path, "/", &save);
    while (word) {
        char *next = strtok_r(NULL, "/", &save);

        if (!next) {
            last = word;
            break;
        }
        rc = step_open(&fd, word);
        if (rc != 0) {
            (void)close(fd);
            /* A level that is gone means there is nothing left to remove. */
            return rc == -ENOENT ? 0 : rc;
        }
        word = next;
    }
    if (!last) {
        (void)close(fd);
        return 0;
    }
    rc = remove_tree_at(fd, last, 0);
    (void)close(fd);
    return rc;
}

/* The runtime directories go when the unit is finally down: not on a restart
 * (the unit never stopped), and not during shutdown (nothing that comes after
 * us will look at them). */
void hs_dirs_teardown(struct hs_service *svc)
{
    size_t i;

    if (!svc || !svc->sup || svc->cfg.runtime_directory.len == 0)
        return;
    for (i = 0; i < svc->cfg.runtime_directory.len; i++) {
        char **words;
        size_t nwords, w;
        int rc = dir_tokens(svc->cfg.runtime_directory.items[i], &words,
                            &nwords);

        if (rc != 0) /* GCOVR_EXCL_BR_LINE */
            continue; /* GCOVR_EXCL_LINE */
        for (w = 0; w < nwords; w++) {
            if (!hs_relpath_ok(words[w]))
                continue;
            rc = remove_path(svc->sup->runtime_dir, words[w]);
            if (rc != 0 && rc != -ENOENT)
                hs_log_errno(HS_LOG_WARN, -rc,
                             "service %s: cannot remove %s/%s", svc->name,
                             svc->sup->runtime_dir, words[w]);
        }
        dir_tokens_free(words, nwords);
    }
}

/* The one place that decides whether the teardown is owed: called after
 * ExecStopPost= is spent, and again when a stop turns out to have no cleanup
 * to wait for. */
void hs_dirs_maybe_teardown(struct hs_service *svc)
{
    if (!svc || !svc->dirs_remove_pending || svc->stop_post_pid > 0)
        return;
    svc->dirs_remove_pending = false;
    hs_dirs_teardown(svc);
}
