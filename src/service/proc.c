#include "helmsman/compat.h"
#include "helmsman/log.h"
#include "helmsman/proc.h"
#include "helmsman/unit.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <signal.h>
#include <string.h>
#include <unistd.h>

#include <sys/types.h>
#include <sys/wait.h>

int hs_proc_split(const char *command, char *buf, size_t cap,
                  const char *argv[], size_t max_args)
{
    size_t len;
    size_t i;
    size_t n = 0;

    if (!command || !buf || !argv || max_args == 0)
        return -EINVAL;
    len = strlen(command);
    if (len == 0 || len >= cap)
        return -EINVAL;
    memcpy(buf, command, len + 1);

    i = 0;
    while (i < len) {
        while (i < len && (buf[i] == ' ' || buf[i] == '\t'))
            buf[i++] = '\0';
        if (i == len)
            break;
        if (n + 1 >= max_args)
            return -EINVAL; /* leave room for the terminating NULL */
        argv[n++] = buf + i;
        while (i < len && buf[i] != ' ' && buf[i] != '\t')
            i++;
    }
    if (n == 0)
        return -EINVAL; /* whitespace only: not a command */
    argv[n] = NULL;
    return (int)n;
}

/*
 * Everything from here to hs_proc_spawn() runs only in the child, between
 * fork and exec, where gcov counters are discarded by execve. It is excluded
 * from the coverage report for that reason, not because it is unimportant;
 * the parts worth testing (argument splitting, the loader) live outside.
 */
/* GCOVR_EXCL_START */
static void child_fail(int err_fd, int err)
{
    ssize_t wrote;

    do {
        wrote = write(err_fd, &err, sizeof(err));
    } while (wrote < 0 && errno == EINTR);
    _exit(127);
}

/*
 * A forked child inherits the parent's signal mask, and that mask is never
 * reset by execve. PID 1 blocks SIGTERM/SIGINT/SIGHUP for its signalfd, so
 * without this every service would start with SIGTERM blocked and could only
 * ever be killed with SIGKILL -- which is exactly the bug this project would
 * otherwise ship.
 */
static void child_signals(void)
{
    static const int reset[] = { SIGTERM, SIGINT, SIGHUP, SIGCHLD,
                                 SIGQUIT, SIGPIPE };
    struct sigaction sa;
    sigset_t empty;
    size_t i;

    (void)sigemptyset(&empty);
    (void)sigprocmask(SIG_SETMASK, &empty, NULL);
    (void)memset(&sa, 0, sizeof(sa));
    sa.sa_handler = SIG_DFL;
    (void)sigemptyset(&sa.sa_mask);
    for (i = 0; i < HS_ARRAY_LEN(reset); i++)
        (void)sigaction(reset[i], &sa, NULL);
}

/*
 * Point stdout and stderr at `path`.
 *
 * The descriptor is moved out of the 0..2 range before it is closed, so the
 * close at the end is unconditional: there is no path where a freshly opened
 * descriptor is left open, which is both what we want and what the analyzer
 * wants to see.
 */
static void child_redirect_to(const char *path, int flags)
{
    int fd = open(path, flags, 0644);

    if (fd < 0)
        return; /* nothing sane to do; keep the inherited descriptors */
    if (fd <= STDERR_FILENO) {
        int high = fcntl(fd, F_DUPFD, STDERR_FILENO + 1);

        if (high >= 0) {
            (void)close(fd);
            fd = high;
        }
    }
    (void)dup2(fd, STDOUT_FILENO);
    (void)dup2(fd, STDERR_FILENO);
    (void)close(fd);
}

static void child_redirect(const struct hs_service_config *cfg)
{
    switch (cfg->log_type) {
    case HS_LOG_NONE:
        child_redirect_to("/dev/null", O_WRONLY);
        return;
    case HS_LOG_FILE:
        child_redirect_to(cfg->log_file, O_WRONLY | O_CREAT | O_APPEND);
        return;
    case HS_LOG_FILE_TRUNC:
        child_redirect_to(cfg->log_file, O_WRONLY | O_CREAT | O_TRUNC);
        return;
    case HS_LOG_CONSOLE:
        return;
    }
}

/* Applies one NAME=VALUE layer. Both layers were validated when they were
 * stored, so a malformed entry here is a corrupted in-memory state: fail the
 * exec rather than start the service with a half-applied environment. */
static void child_env_layer(const struct hs_strvec *vec, int err_fd)
{
    size_t i;

    if (!vec)
        return;
    for (i = 0; i < vec->len; i++) {
        const char *entry = vec->items[i];
        const char *eq = strchr(entry, '=');
        char key[128];
        size_t key_len;

        if (!eq) {
            child_fail(err_fd, EINVAL);
            return;
        }
        key_len = (size_t)(eq - entry);
        if (key_len == 0 || key_len >= sizeof(key))
            child_fail(err_fd, EINVAL);
        else {
            memcpy(key, entry, key_len);
            key[key_len] = '\0';
            if (setenv(key, eq + 1, 1) != 0)
                child_fail(err_fd, errno);
        }
    }
}

static void child_env(const struct hs_service_config *cfg,
                      const struct hs_strvec *manager_env, int err_fd)
{
    child_env_layer(manager_env, err_fd);
    child_env_layer(&cfg->environment, err_fd);
}

/* GCOVR_EXCL_STOP */
int hs_proc_spawn(const struct hs_service_config *cfg, const char *name,
                  const struct hs_strvec *manager_env, pid_t *pid_out)
{
    int err[2];
    pid_t pid;
    ssize_t got;
    int child_errno = 0;

    if (!cfg || !cfg->exec_start || !pid_out)
        return -EINVAL;
    /* pipe2() is Linux-only and would need _GNU_SOURCE, which we do not take;
     * two fcntl calls are the portable spelling. */
    if (pipe(err) != 0)
        return -errno;
    (void)fcntl(err[0], F_SETFD, FD_CLOEXEC);
    (void)fcntl(err[1], F_SETFD, FD_CLOEXEC);

    pid = fork();
    if (pid < 0) {
        int err_save = errno;

        (void)close(err[0]);
        (void)close(err[1]);
        return -err_save;
    }

    if (pid == 0) {
        /*
         * Nothing between fork and exec can be measured: the child's counters
         * are a private copy of the parent's, and exec (or _exit from the
         * error path) discards them. The logic that can be tested lives in
         * hs_proc_split() and the integration tests; this block is glue.
         */
        char cmd_buf[1024];
        const char *argv[HS_EXEC_MAX_ARGS];

        (void)close(err[0]);
        child_signals();
        child_redirect(cfg);
        if (cfg->working_directory && cfg->working_directory[0] != '\0' &&
            chdir(cfg->working_directory) != 0)
            child_fail(err[1], errno);
        child_env(cfg, manager_env, err[1]);

        if (hs_proc_split(cfg->exec_start, cmd_buf, sizeof(cmd_buf), argv,
                          HS_EXEC_MAX_ARGS) <= 0)
            child_fail(err[1], EINVAL);

        execv(argv[0], (char *const *)(void *)argv);
        child_fail(err[1], errno);
        _exit(127); /* not reached */
    }

    (void)close(err[1]);
    do {
        got = read(err[0], &child_errno, sizeof(child_errno));
    } while (got < 0 && errno == EINTR);
    (void)close(err[0]);

    if (got == (ssize_t)sizeof(child_errno)) {
        int status = 0;

        (void)waitpid(pid, &status, 0);
        hs_log_errno(HS_LOG_ERR, child_errno, "service %s: exec failed: %s",
                     name ? name : "?", cfg->exec_start);
        return -child_errno;
    }
    if (got < 0) {
        int err_save = errno;

        (void)kill(pid, SIGKILL);
        (void)waitpid(pid, NULL, 0);
        return -err_save;
    }

    *pid_out = pid;
    return 0;
}
