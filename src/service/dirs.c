/*
 * RuntimeDirectory= / StateDirectory=: the directories a unit needs to exist
 * before its first process does.
 *
 * Two roots, one rule each. Runtime is the manager's own scratch space: made
 * before ExecStartPre= so even the preparation step can use it, and removed
 * when the unit finally stops -- a runtime directory that outlives its
 * service is a stale socket file with a directory around it. State is the
 * service's memory: made the same way, never removed by us, because the whole
 * point of state is that it is still there next time.
 *
 * The absolute paths become $RUNTIME_DIRECTORY and $STATE_DIRECTORY ("a:b" for
 * several), which is how a service learns the name without hard-coding /run.
 */
#include "helmsman/compat.h"
#include "helmsman/log.h"
#include "helmsman/service.h"
#include "helmsman/str.h"
#include "helmsman/supervise.h"

#include "supervisor-internal.h"

#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>

#define HS_DIRS_PATH_MAX 512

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
            free(v); /* GCOVR_EXCL_LINE */
            free(copy); /* GCOVR_EXCL_LINE */
            return -ENOMEM; /* GCOVR_EXCL_LINE */
        }
        v = grown;
        v[count] = hs_strdup(word);
        if (!v[count]) { /* GCOVR_EXCL_BR_LINE */
            free(v); /* GCOVR_EXCL_LINE */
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

static void dir_tokens_free(char **v, size_t n)
{
    size_t i;

    for (i = 0; i < n; i++)
        free(v[i]);
    free(v);
}

/* mkdir every missing level of `abs`, applying `mode` to the last one only:
 * the parents are plumbing, not the thing the unit asked for. */
static int mkdir_levels(const char *abs, unsigned mode)
{
    char path[HS_DIRS_PATH_MAX];
    size_t len = strlen(abs);
    size_t i;

    /* Zero is not a mode anyone asks for: it is a caller that never got as
     * far as the defaults, and a 0000 directory is only good for breaking the
     * service that asked for it. */
    if (mode == 0)
        mode = 0755;
    if (len >= sizeof(path)) /* GCOVR_EXCL_BR_LINE: abs is bounded by caller */
        return -ENAMETOOLONG; /* GCOVR_EXCL_LINE */
    (void)memcpy(path, abs, len + 1);
    for (i = 1; i <= len; i++) {
        if (path[i] != '/' && path[i] != '\0')
            continue;
        struct stat st;

        path[i] = '\0';
        if (mkdir(path, i == len ? (mode_t)mode : 0755) != 0) {
            /* Already there is fine only if it is a directory: a file with
             * the unit's name is a start that would fail later, less clearly. */
            if (errno != EEXIST)
                return -errno;
            if (stat(path, &st) != 0) /* GCOVR_EXCL_BR_LINE: vanished */
                return -errno; /* GCOVR_EXCL_LINE */
            if (!S_ISDIR(st.st_mode))
                return -ENOTDIR;
        }
        if (i < len)
            path[i] = '/';
        else
            break;
    }
    return 0;
}

/* Replace "KEY=..." in the service environment, or append it. Called once per
 * start, so a restart does not pile up copies. */
static int put_env(struct hs_strvec *vec, const char *key, const char *value)
{
    size_t klen = strlen(key);
    char *entry;
    size_t i;

    for (i = 0; i < vec->len; i++) {
        if (strncmp(vec->items[i], key, klen) == 0 &&
            vec->items[i][klen] == '=') {
            free(vec->items[i]);
            entry = malloc(klen + strlen(value) + 2);
            if (!entry) /* GCOVR_EXCL_BR_LINE */
                return -ENOMEM; /* GCOVR_EXCL_LINE */
            (void)snprintf(entry, klen + strlen(value) + 2, "%s=%s", key,
                           value);
            vec->items[i] = entry;
            return 0;
        }
    }
    entry = malloc(klen + strlen(value) + 2);
    if (!entry) /* GCOVR_EXCL_BR_LINE */
        return -ENOMEM; /* GCOVR_EXCL_LINE */
    (void)snprintf(entry, klen + strlen(value) + 2, "%s=%s", key, value);
    return hs_strvec_push(vec, entry); /* GCOVR_EXCL_BR_LINE */
}

/* Absolute paths for one key, joined with ':' into $KEY as a side effect.
 * An error leaves earlier directories behind on purpose: they are harmless
 * empty directories, and the start they belonged to has already failed. */
static int prepare_one(struct hs_strvec *names, const char *root,
                       unsigned mode, const char *env_key,
                       struct hs_strvec *env)
{
    size_t i;
    char *joined = NULL;
    size_t jlen = 0;

    for (i = 0; i < names->len; i++) {
        char **words;
        size_t nwords, w;
        int rc = dir_tokens(names->items[i], &words, &nwords);

        if (rc != 0)
            return rc;
        for (w = 0; w < nwords; w++) {
            char abs[HS_DIRS_PATH_MAX];
            int n;

            /* The loader checks this too, with a line number; this is the
             * belt for callers that did not go through it. */
            if (!hs_relpath_ok(words[w])) {
                hs_log(HS_LOG_ERR,
                       "directory name '%s' is not relative and clean", words[w]);
                dir_tokens_free(words, nwords);
                free(joined);
                return -EINVAL;
            }
            n = snprintf(abs, sizeof(abs), "%s/%s", root, words[w]);
            if (n < 0 || (size_t)n >= sizeof(abs)) {
                dir_tokens_free(words, nwords);
                free(joined);
                return -ENAMETOOLONG;
            }
            rc = mkdir_levels(abs, mode);
            if (rc != 0) {
                hs_log_errno(HS_LOG_ERR, -rc, "cannot create %s", abs);
                dir_tokens_free(words, nwords);
                free(joined);
                return rc;
            }
            {
                size_t alen = strlen(abs);
                char *grown = realloc(joined, jlen + (jlen ? 1 : 0) + alen + 1);

                if (!grown) {
                    dir_tokens_free(words, nwords);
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

/* Remove one tree. Nothing outside the root can be reached: the name was
 * checked before it was created, and this only ever walks down from it. */
static int rm_tree(const char *path, unsigned depth)
{
    struct stat st;

    if (depth > 32)
        return -ELOOP;
    if (lstat(path, &st) != 0)
        return errno == ENOENT ? 0 : -errno;
    if (!S_ISDIR(st.st_mode))
        return unlink(path) == 0 || errno == ENOENT ? 0 : -errno;
    {
        DIR *dp = opendir(path);
        struct dirent *e;
        int rc = 0;

        if (!dp) /* GCOVR_EXCL_BR_LINE: we own the tree */
            return -errno; /* GCOVR_EXCL_LINE */
        while ((e = readdir(dp)) != NULL) {
            char child[HS_DIRS_PATH_MAX];
            int n;

            if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0)
                continue;
            n = snprintf(child, sizeof(child), "%s/%s", path, e->d_name);
            if (n < 0 || (size_t)n >= sizeof(child)) { /* GCOVR_EXCL_BR_LINE */
                rc = -ENAMETOOLONG; /* GCOVR_EXCL_LINE */
                break; /* GCOVR_EXCL_LINE */
            }
            rc = rm_tree(child, depth + 1);
            if (rc != 0)
                break;
        }
        (void)closedir(dp);
        if (rc != 0)
            return rc;
    }
    return rmdir(path) == 0 || errno == ENOENT ? 0 : -errno;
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
            char abs[HS_DIRS_PATH_MAX];
            int n;

            if (!hs_relpath_ok(words[w]))
                continue;
            n = snprintf(abs, sizeof(abs), "%s/%s", svc->sup->runtime_dir,
                         words[w]);
            if (n < 0 || (size_t)n >= sizeof(abs))
                continue;
            /* Third belt: no name can name the root itself, but the root is
             * where everything else lives and this is the one operation that
             * cannot be undone. */
            if (strcmp(abs, svc->sup->runtime_dir) == 0) /* GCOVR_EXCL_BR_LINE */
                continue; /* GCOVR_EXCL_LINE */
            rc = rm_tree(abs, 0);
            if (rc != 0 && rc != -ENOENT)
                hs_log_errno(HS_LOG_WARN, -rc,
                             "service %s: cannot remove %s", svc->name, abs);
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
