/*
 * The stage machine: precheck, act, confirm, record.
 *
 * A stage that has already been recorded as complete is skipped, so a re-exec
 * after a crash does not remount /proc or rerun fsck. The progress file is the
 * only state: it is a list of stage ids, append-only, written one line at a
 * time and flushed before the next stage starts. A half-written last line is
 * ignored on read, which makes a crash during the write harmless.
 */
#include "helmsman/boot.h"
#include "helmsman/file.h"
#include "helmsman/log.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define BOOT_DIR "/run/helmsman"
#define PROGRESS_FILE "/run/helmsman/boot-stage"
#define FAILURE_FILE "/run/helmsman/boot-failure.log"
#define PROGRESS_MAX 4096

static int root_path(char *out, size_t cap, const struct hs_boot *b,
                     const char *path)
{
    int n;

    if (!b || !b->root || b->root[0] == '\0' || strcmp(b->root, "/") == 0)
        n = snprintf(out, cap, "%s", path);
    else
        n = snprintf(out, cap, "%s%s", b->root, path);
    if (n < 0 || (size_t)n >= cap) {
        errno = ENAMETOOLONG;
        return -1;
    }
    return 0;
}

/* 1 when `id` is already on the list. Whole-line comparison: "S5" must not
 * match "S5.1". */
static bool progress_has(const char *buf, const char *id)
{
    size_t id_len = strlen(id);
    const char *p = buf;

    while (*p) {
        const char *eol = strchr(p, '\n');
        size_t line_len = eol ? (size_t)(eol - p) : strlen(p);

        if (line_len == id_len && strncmp(p, id, id_len) == 0)
            return true;
        if (!eol)
            break;
        p = eol + 1;
    }
    return false;
}

static void mkdir_root(const struct hs_boot *b, const char *rel)
{
    char path[256];

    if (root_path(path, sizeof(path), b, rel) == 0)
        (void)mkdir(path, 0755);
}

static int progress_append(const struct hs_boot *b, const char *id)
{
    char path[256];
    char line[24];
    int fd;
    int n;
    int rc;
    off_t start;

    if (root_path(path, sizeof(path), b, PROGRESS_FILE) != 0)
        return -1;
    fd = open(path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
    if (fd < 0)
        return -1;
    /* O_APPEND puts us at the end, so the current size is the offset a failed
     * append has to be rolled back to: half a stage line is worse than none,
     * because the next boot reads a stage it cannot match. */
    start = lseek(fd, 0, SEEK_END);
    n = snprintf(line, sizeof(line), "%s\n", id);
    rc = hs_write_all(fd, line, (size_t)n);
    if (rc != 0 && start >= 0) {
        /* If the rollback itself fails, say so: the next boot is about to
         * read a stage nobody completed. */
        if (ftruncate(fd, start) != 0)
            hs_log(HS_LOG_WARN, "boot: cannot roll back %s: %s", PROGRESS_FILE,
                   strerror(errno));
    }
    (void)close(fd);
    return rc == 0 ? 0 : -1;
}

static void set_failure(struct hs_boot *b, const struct hs_stage *st,
                        int error, const char *reason)
{
    (void)snprintf(b->failure.stage, sizeof(b->failure.stage), "%s", st->id);
    b->failure.error = error;
    (void)snprintf(b->failure.reason, sizeof(b->failure.reason), "%s", reason);
}

static int run_stage(struct hs_boot *b, const struct hs_stage *st)
{
    int rc;

    if (st->skip_in_container && b->in_container) {
        hs_log(HS_LOG_INFO, "boot %s %s: skipped in a container", st->id,
               st->name);
        return HS_STAGE_SKIP;
    }
    if (st->pre) {
        rc = st->pre(b);
        if (rc < 0) {
            set_failure(b, st, (rc < -1) ? -rc : -1, "precheck failed");
            return HS_STAGE_FATAL;
        }
        if (rc == 1) {
            hs_log(HS_LOG_INFO, "boot %s %s: nothing to do", st->id, st->name);
            return HS_STAGE_SKIP;
        }
        if (rc == 2)
            return HS_STAGE_DEFER;
    }
    if (st->exec) {
        rc = st->exec(b);
        if (rc < 0) {
            set_failure(b, st, -rc, "the stage itself failed");
            return HS_STAGE_FATAL;
        }
    }
    if (st->verify) {
        rc = st->verify(b);
        if (rc < 0) {
            /* The error code is the point here: mount() returning 0 and the
             * path still not being what we asked for is a different bug than
             * mount() failing, and the log line has to distinguish them. */
            set_failure(b, st, (rc < -1) ? -rc : -1,
                        "the result does not verify");
            return HS_STAGE_FATAL;
        }
    }
    return HS_STAGE_COMPLETE;
}

/* The progress file, read now rather than reused from the caller's buffer: the
 * stages that ran since that read have appended to it. NULL when it is not
 * there, which a first boot is. */
static char *progress_read(const struct hs_boot *b)
{
    char path[256];
    size_t len = 0;

    if (root_path(path, sizeof(path), b, PROGRESS_FILE) != 0)
        return NULL;
    return hs_file_read(path, PROGRESS_MAX, &len);
}

/* Writes the text back after the filesystem under it was replaced, then reads
 * it back: a record that did not survive the mount is worse than none, because
 * the next boot would redo S0..S3 believing it had them. */
static void progress_restore(struct hs_boot *b, const char *text)
{
    char path[256];
    size_t want = strlen(text);
    size_t got = 0;
    char *back;
    int fd;

    if (root_path(path, sizeof(path), b, PROGRESS_FILE) != 0)
        return;
    mkdir_root(b, "/run/helmsman");
    fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) {
        hs_log(HS_LOG_WARN, "boot: cannot rewrite %s after the mount: %s",
               PROGRESS_FILE, strerror(errno));
        return;
    }
    {
        size_t off = 0;

        while (off < want) {
            ssize_t wrote = write(fd, text + off, want - off);

            if (wrote < 0 && errno == EINTR)
                continue;
            if (wrote <= 0)
                break;
            off += (size_t)wrote;
        }
    }
    (void)close(fd);

    back = progress_read(b);
    if (!back) {
        hs_log(HS_LOG_WARN, "boot: %s is gone after the mount", PROGRESS_FILE);
        return;
    }
    got = strlen(back);
    if (got != want || memcmp(back, text, want) != 0)
        hs_log(HS_LOG_WARN, "boot: %s did not survive the mount (%zu of %zu "
                            "bytes)", PROGRESS_FILE, got, want);
    free(back);
}

/* Runs one stage and records it unless it deferred or failed. */
static int run_and_record(struct hs_boot *b, const struct hs_stage *st)
{
    char *stash = NULL;
    int result;

    if (st->replaces_progress_fs)
        stash = progress_read(b);
    result = run_stage(b, st);
    if (result == HS_STAGE_COMPLETE || result == HS_STAGE_SKIP) {
        if (stash)
            progress_restore(b, stash);
        if (progress_append(b, st->id) != 0)
            hs_log(HS_LOG_WARN, "boot: cannot record %s in %s: %s", st->id,
                   PROGRESS_FILE, strerror(errno));
        hs_log(HS_LOG_INFO, "boot %s %s: done", st->id, st->name);
    }
    free(stash);
    return result;
}

/*
 * The record, read back from the file and printed as one line.
 *
 * S4 mounts a fresh tmpfs over the filesystem this file lives on, so the
 * entries for S0..S3 are only still there because they were carried across by
 * hand (see replaces_progress_fs). "It survived" is a claim about /run after a
 * mount, which no unit test can make: the kernel is the only witness. One line
 * per boot, and tools/qemu-boot.sh asserts on its prefix -- a boot that lost
 * the first four stages shows up as a missing prefix rather than as a warning
 * nobody greps for.
 */
static void progress_report(const struct hs_boot *b)
{
    char path[256];
    char line[512];
    char *text;
    const char *p;
    size_t len = 0;
    size_t used = 0;

    if (root_path(path, sizeof(path), b, PROGRESS_FILE) != 0)
        return;
    text = hs_file_read(path, PROGRESS_MAX, &len);
    if (!text)
        return;
    p = text;
    while (*p) {
        const char *start;
        size_t n;

        while (*p && isspace((unsigned char)*p))
            p++;
        if (!*p)
            break;
        start = p;
        while (*p && !isspace((unsigned char)*p))
            p++;
        n = (size_t)(p - start);
        if (used + n + 2 > sizeof(line))
            break;
        if (used > 0)
            line[used++] = ' ';
        memcpy(line + used, start, n);
        used += n;
    }
    line[used] = '\0';
    hs_log(HS_LOG_INFO, "boot progress: %s", line);
    free(text);
}

int hs_boot_run(struct hs_boot *b, const struct hs_stage *stages, size_t n)
{
    char path[256];
    char *progress = NULL;
    /* One entry per stage, not a fixed guess: the table is the bound, and a
     * stage that wanted to defer must not be dropped because someone added a
     * ninth one. */
    size_t *deferred = NULL;
    size_t ndeferred = 0;
    size_t len = 0;
    size_t i;

    if (!b || !stages)
        return -EINVAL;
    if (n > 0) {
        deferred = malloc(n * sizeof(*deferred));
        if (!deferred)
            return -ENOMEM;
    }
    b->failure.stage[0] = '\0';
    b->failure.error = 0;
    b->failure.reason[0] = '\0';

    /* The directory is ours to create: on a real boot /run is a fresh tmpfs
     * that S4 may not have mounted yet when --early-boot forces this path.
     * Both levels, because a test tree (and a system whose /run failed to
     * mount) has no /run at all, and progress reporting must not be the thing
     * that turns a mount failure into a crash. */
    (void)mkdir_root(b, "/run");
    if (root_path(path, sizeof(path), b, BOOT_DIR) == 0)
        (void)mkdir(path, 0755);

    if (root_path(path, sizeof(path), b, PROGRESS_FILE) == 0)
        progress = hs_file_read(path, PROGRESS_MAX, &len);

    for (i = 0; i < n; i++) {
        const struct hs_stage *st = &stages[i];
        int result;

        if (progress && progress_has(progress, st->id)) {
            hs_log(HS_LOG_INFO, "boot %s %s: already done", st->id, st->name);
            continue;
        }
        result = run_and_record(b, st);
        if (result == HS_STAGE_FATAL) {
            free(progress);
            free(deferred);
            return -1;
        }
        if (result == HS_STAGE_DEFER) {
            hs_log(HS_LOG_INFO, "boot %s %s: cannot run yet, will retry", st->id,
                   st->name);
            deferred[ndeferred++] = i;
        }
    }
    free(progress);

    /* The second pass exists for one real case: S0 wants the console and S3
     * provides it. A stage still impossible now stays unrecorded, so a later
     * boot tries it again instead of inheriting a "done" it never did. */
    for (i = 0; i < ndeferred; i++) {
        const struct hs_stage *st = &stages[deferred[i]];
        int result = run_and_record(b, st);

        if (result == HS_STAGE_FATAL) {
            free(deferred);
            return -1;
        }
        if (result == HS_STAGE_DEFER)
            hs_log(HS_LOG_WARN, "boot %s %s: still cannot run; not recorded",
                   st->id, st->name);
    }
    free(deferred);
    progress_report(b);
    return 0;
}

int hs_boot_record_failure(const struct hs_boot *b)
{
    char path[256];
    char line[256];
    int fd;
    int n;

    if (!b || b->failure.stage[0] == '\0')
        return -EINVAL;
    if (root_path(path, sizeof(path), b, FAILURE_FILE) != 0)
        return -1;
    fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0)
        return -1;
    n = snprintf(line, sizeof(line), "%s: %s, errno %d\n", b->failure.stage,
                 b->failure.reason, b->failure.error);
    if (n > 0) {
        ssize_t wrote;

        do {
            wrote = write(fd, line, (size_t)n);
        } while (wrote < 0 && errno == EINTR);
    }
    (void)close(fd);
    /* The errno goes to the console too, not just to the file: the console is
     * what a person sees when a machine stops before the log is writable
     * anywhere else, and "the stage itself failed" alone helps nobody. */
    hs_log(HS_LOG_ERR, "boot failed at %s: %s (errno %d: %s)",
           b->failure.stage, b->failure.reason, b->failure.error,
           strerror(b->failure.error > 0 ? b->failure.error : EIO));
    return 0;
}
