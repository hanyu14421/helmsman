#include "helmsman/compat.h"
#include "helmsman/cred.h"
#include "helmsman/log.h"
#include "helmsman/proc.h"
#include "helmsman/scope.h"
#include "helmsman/rlimit.h"
#include "helmsman/tune.h"
#include "helmsman/unit.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <signal.h>
#include <string.h>
#include <sys/prctl.h>
#include <unistd.h>

#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>

/*
 * Everything from here to hs_proc_spawn() runs only in the child, between
 * fork and exec, where gcov counters are discarded by execve. It is excluded
 * from the coverage report for that reason, not because it is unimportant;
 * the parts worth testing (argument splitting, the loader) live outside.
 */
/* GCOVR_EXCL_START */
void hs_child_fail(int err_fd, int err)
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

/* Point fd 0 at what StandardInput= says. Separate from child_redirect()
 * because its failure rules are the opposite: a log file that cannot be
 * opened leaves the inherited descriptor (the output still has somewhere to
 * go), while an input file that cannot be opened must fail the start -- the
 * service would otherwise read the manager's own descriptor, which is the
 * exact thing the key exists to stop. */
static void child_standard_input(const struct hs_service_config *cfg,
                                 int err_fd)
{
    const char *path;
    int fd;

    switch (cfg->stdin_type) {
    case HS_STDIN_INHERIT:
        return;
    case HS_STDIN_NULL:
        path = "/dev/null";
        break;
    case HS_STDIN_FILE:
        path = cfg->stdin_file;
        if (!path)
            hs_child_fail(err_fd, EINVAL);
        break;
    default:
        hs_child_fail(err_fd, EINVAL);
        return;
    }
    fd = open(path, O_RDONLY);
    if (fd < 0)
        hs_child_fail(err_fd, errno);
    /* gcc-13's analyzer calls this a leak at both steps: the open, because it
     * cannot see that dup2() keeps the descriptor, and the dup2, because the
     * descriptor it creates is exactly the one the child is meant to keep and
     * never close. Same note as the conn_fd block in hs_proc_spawn_fd(). */
#if defined(__GNUC__) && __GNUC__ >= 12
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wanalyzer-fd-leak"
#endif
    if (fd != STDIN_FILENO) {
        if (dup2(fd, STDIN_FILENO) < 0)
            hs_child_fail(err_fd, errno);
        (void)close(fd);
    }
#if defined(__GNUC__) && __GNUC__ >= 12
#pragma GCC diagnostic pop
#endif
}

static void child_redirect(const struct hs_service_config *cfg)
{
    switch (cfg->log_type) {
    case HS_LOG_NONE:
        child_redirect_to("/dev/null", O_WRONLY);
        return;
    case HS_LOG_PIPE:
        /* With a capture pipe the descriptors are already pointing at it; a
         * stop command has none, and its output is not worth keeping. */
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
            hs_child_fail(err_fd, EINVAL);
            return;
        }
        key_len = (size_t)(eq - entry);
        if (key_len == 0 || key_len >= sizeof(key))
            hs_child_fail(err_fd, EINVAL);
        else {
            memcpy(key, entry, key_len);
            key[key_len] = '\0';
            if (setenv(key, eq + 1, 1) != 0)
                hs_child_fail(err_fd, errno);
        }
    }
}

static void child_env_extra(const char *extra, int err_fd)
{
    const char *eq;

    if (!extra)
        return;
    eq = strchr(extra, '=');
    if (!eq || eq == extra)
        hs_child_fail(err_fd, EINVAL);
    else {
        char key[128];
        size_t key_len = (size_t)(eq - extra);

        if (key_len >= sizeof(key))
            hs_child_fail(err_fd, EINVAL);
        else {
            (void)memcpy(key, extra, key_len);
            key[key_len] = '\0';
            if (setenv(key, eq + 1, 1) != 0)
                hs_child_fail(err_fd, errno);
        }
    }
}

/* HOME=, USER=, LOGNAME=, SHELL=, UID= and GID= as the user the program will
 * be: a service that reads $HOME to find its configuration must find the
 * user's, not the manager's, and a program that tests $UID must see the id it
 * actually runs as. Called after the manager's environment (which exports
 * root's HOME to every child) and before Environment=, whose values win: what
 * the unit writes is the last word. ExportPasswdVars=no skips the whole layer
 * rather than half of it. */
static void child_cred_env(const struct hs_cred *cred, bool export_vars,
                           int err_fd)
{
    char uid_s[16];
    char gid_s[16];
    const char *who;

    if (!cred || !cred->drop_user || !export_vars)
        return;
    (void)snprintf(uid_s, sizeof(uid_s), "%lu", (unsigned long)cred->uid);
    (void)snprintf(gid_s, sizeof(gid_s), "%lu", (unsigned long)cred->gid);
    /* An empty name is a numeric id with no passwd entry. The environment
     * still has to say something, and the digits are the only true answer --
     * but they are used here and nowhere else, because USER= is a label while
     * initgroups() is a lookup. */
    who = cred->name[0] ? cred->name : uid_s;
    if (setenv("HOME", cred->home, 1) != 0 || setenv("USER", who, 1) != 0 ||
        setenv("LOGNAME", who, 1) != 0 || setenv("UID", uid_s, 1) != 0 ||
        setenv("GID", gid_s, 1) != 0)
        hs_child_fail(err_fd, errno);
    /* The account's shell, and only when the entry has one: exporting an empty
     * SHELL= would be a claim the passwd entry never made, and inventing a
     * default would pick a shell for a service account that has none. With no
     * shell to report the inherited one is removed rather than left: the
     * manager's SHELL is root's shell, and a program that reads it would
     * believe it is somebody it is not. */
    if (cred->shell[0]) {
        if (setenv("SHELL", cred->shell, 1) != 0)
            hs_child_fail(err_fd, errno);
    } else if (unsetenv("SHELL") != 0) {
        hs_child_fail(err_fd, errno);
    }
}

static void child_env(const struct hs_cred *cred,
                      const struct hs_service_config *cfg,
                      const struct hs_strvec *manager_env, const char *extra,
                      int err_fd)
{
    child_env_layer(manager_env, err_fd);
    child_cred_env(cred, cfg->export_passwd_vars, err_fd);
    child_env_layer(&cfg->environment, err_fd);
    child_env_extra(extra, err_fd);
}

/* GCOVR_EXCL_STOP */
/*
 * Give the child the descriptors a socket unit listened on, numbered from 3
 * exactly as systemd's contract says, and describe them in the environment the
 * program expects. Called after child_env(): a unit's own Environment= must not
 * be able to claim these names.
 */
static void child_listen_fds(const int *listen, size_t nlisten, int err_fd)
{
    char buf[32];
    size_t i;

    if (!listen || nlisten == 0)
        return;
    for (i = 0; i < nlisten; i++) {
        int target = 3 + (int)i;

        if (listen[i] != target) {
            if (dup2(listen[i], target) < 0)
                hs_child_fail(err_fd, errno);
        }
        /* Inherited on purpose: this is the whole point of $LISTEN_FDS. */
        if (fcntl(target, F_SETFD, 0) != 0)
            hs_child_fail(err_fd, errno);
    }
    (void)snprintf(buf, sizeof(buf), "%zu", nlisten);
    if (setenv("LISTEN_FDS", buf, 1) != 0)
        hs_child_fail(err_fd, errno);
    (void)snprintf(buf, sizeof(buf), "%ld", (long)getpid());
    if (setenv("LISTEN_PID", buf, 1) != 0)
        hs_child_fail(err_fd, errno);
}

static int spawn_cmd(const struct hs_service_config *cfg,
                     const struct hs_cmdline *declared, const char *line,
                     const char *name, const struct hs_strvec *manager_env,
                     const char *extra_env, const int *listen,
                     size_t nlisten, pid_t *pid_out, int *capture_fd,
                     int conn_fd, const char *cgroup)
{
    struct hs_cmdline local;
    const struct hs_cmdline *cmd;
    int err[2];
    int out[2] = { -1, -1 };
    bool want_pipe = capture_fd != NULL && cfg->log_type == HS_LOG_PIPE;
    pid_t pid;
    ssize_t got;
    int child_errno = 0;

    struct hs_cred cred;
    char cerr[200];

    if (!cfg || !line || !pid_out)
        return -EINVAL;
    /* Resolved before the fork, where a bad name is a log line naming the
     * unit instead of an errno from a child that has already lost its voice. */
    if (hs_cred_resolve(cfg->exec_user, cfg->exec_group, &cred, cerr,
                        sizeof(cerr)) != 0) {
        hs_log(HS_LOG_ERR, "service %s: %s", name ? name : "?", cerr);
        return -EINVAL;
    }

    /* Said before the fork, where the unit's name is still attached to the
     * message: the child can only hand back an errno, and "exec failed: No
     * such file or directory" pointed at the command line rather than at the
     * console the unit asked for. */
    if (cfg->run_as_console && access(hs_console_path(), F_OK) != 0) {
        hs_log(HS_LOG_ERR,
               "service %s: RunAsConsole=yes, but %s is not there",
               name ? name : "?", hs_console_path());
        return -ENOENT;
    }
    /* The loader splits the command line while it still has line numbers to
     * report against. A config built in code (tests, and any future caller)
     * has not been through the loader, so split here rather than exec with an
     * empty argv and blame the program. */
    cmd = declared;
    if (!declared || !declared->buf) {
        if (hs_cmdline_split(line, &local, NULL, 0) != 0)
            return -EINVAL;
        cmd = &local;
    }
    /* pipe2() is Linux-only and would need _GNU_SOURCE, which we do not take;
     * two fcntl calls are the portable spelling. */
    if (pipe(err) != 0) {
        if (cmd == &local)
            free(local.buf);
        return -errno;
    }
    (void)fcntl(err[0], F_SETFD, FD_CLOEXEC);
    (void)fcntl(err[1], F_SETFD, FD_CLOEXEC);

    if (want_pipe) {
        if (pipe(out) != 0) {
            int err_save = errno;

            (void)close(err[0]);
            (void)close(err[1]);
            if (cmd == &local)
                free(local.buf);
            return -err_save;
        }
    }

    pid = fork();
    if (pid < 0) {
        int err_save = errno;

        (void)close(err[0]);
        (void)close(err[1]);
        if (want_pipe) {
            (void)close(out[0]);
            (void)close(out[1]);
        }
        if (cmd == &local)
            free(local.buf);
        return -err_save;
    }

    if (pid == 0) {
        /*
         * Nothing between fork and exec can be measured: the child's counters
         * are a private copy of the parent's, and exec (or _exit from the
         * error path) discards them. The logic that can be tested lives in
         * hs_cmdline_split() and the integration tests; this block is glue.
         */
        (void)close(err[0]);
        child_signals();
        /* First thing after the fork, before anything else can fork in turn
         * and before the credential drop: joining a scope is one write of our
         * own pid, it needs the privilege the child is about to give away, and
         * everything born later inherits the membership without being told.
         * A failure is left alone on purpose -- the directory is then empty for
         * this unit, the stop has nothing to miss, and anything that did escape
         * is named at release time. */
        if (cgroup != NULL && cgroup[0] != '\0')
            (void)hs_scope_join_path(cgroup);
        /* A stop that reaches the group needs a group of its own: without
         * this the service would share the manager's, and -pid would signal
         * the manager itself. Only the modes that use it pay for it. */
        /* A unit on the console makes its own session in child_console();
         * joining a group first would make setsid() fail with EPERM. */
        if (cfg->kill_mode != HS_KILL_PROCESS && !cfg->run_as_console &&
            setpgid(0, 0) != 0)
            hs_child_fail(err[1], errno);
        /* The pipe wins over StandardOutput=: child_redirect() is what would
         * otherwise point stdout at /dev/null for HS_LOG_PIPE, so it runs
         * first and the dup2 below replaces the result. */
        child_redirect(cfg);
        /* Accept=yes already has an input: the connection. Asking for a file
         * as well would be a second, unread descriptor at best and a failed
         * instance start at worst. */
        if (conn_fd < 0 && !cfg->run_as_console)
            child_standard_input(cfg, err[1]);
        /* After the redirects: the console is stdin, stdout and stderr, and a
         * StandardOutput= that pointed them elsewhere is overridden by what
         * the unit asked for in the first place. */
        if (cfg->run_as_console)
            hs_child_console(err[1]);
        if (want_pipe) {
            (void)close(out[0]);
            (void)dup2(out[1], STDOUT_FILENO);
            (void)dup2(out[1], STDERR_FILENO);
            if (out[1] > STDERR_FILENO)
                (void)close(out[1]);
        }
        if (conn_fd >= 0) {
            /* Accept=yes: one connection is the whole world this process
             * serves, so it arrives as stdin and stdout. stderr stays what
             * the unit's StandardError= says -- the conversation and the
             * complaints about it are different channels. */
            /* gcc-13's analyzer calls dup2(conn_fd, 0/1) a leak: the
             * result is the descriptor the child should keep. Same note as
             * boot/sys.c. */
#if defined(__GNUC__) && __GNUC__ >= 12
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wanalyzer-fd-leak"
#endif
            if (dup2(conn_fd, STDIN_FILENO) < 0 ||
                dup2(conn_fd, STDOUT_FILENO) < 0)
                hs_child_fail(err[1], errno);
#if defined(__GNUC__) && __GNUC__ >= 12
#pragma GCC diagnostic pop
#endif
            if (conn_fd > STDERR_FILENO)
                (void)close(conn_fd);
        }
        if (cfg->working_directory && cfg->working_directory[0] != '\0' &&
            chdir(cfg->working_directory) != 0)
            hs_child_fail(err[1], errno);
        /* The mask belongs to the process, not to the exec: set it while the
         * child is still the only thing that exists, so every file the
         * service creates -- including the ones ExecStartPre= makes -- is
         * created under it. */
        if (cfg->umask_mode != HS_UMASK_UNSET)
            (void)umask((mode_t)cfg->umask_mode);
        /* After chdir(): the working directory is the manager's to enter,
         * and a service that could not reach it would fail a start for a
         * permission reason the unit file never mentioned. */
        /* Before the drop: raising a hard limit needs a privilege the child
         * is about to give away. rlimit.c sets both halves of every key the
         * unit named. */
        if (hs_rlimit_apply(cfg) != 0)
            hs_child_fail(err[1], errno);
        /* Same privilege argument as the limits, one step further: a nice
         * below zero or an oom_score_adj below zero is refused to an
         * unprivileged process, so both are set while the child can still
         * ask. */
        if (hs_tune_apply(cfg) != 0)
            hs_child_fail(err[1], errno);
        if (hs_cred_apply(&cred) != 0)
            hs_child_fail(err[1], errno);
        child_env(&cred, cfg, manager_env, extra_env, err[1]);
        child_listen_fds(listen, nlisten, err[1]);

        execv(cmd->argv[0], cmd->argv);
        hs_child_fail(err[1], errno);
        _exit(127); /* not reached */
    }

    /* The child sets its own group a few instructions after the fork; doing
     * it here too closes the window where a stop could still see the
     * manager's group. EACCES means the exec won that race, which is fine. */
    if (cfg->kill_mode != HS_KILL_PROCESS && !cfg->run_as_console)
        (void)setpgid(pid, pid);

    (void)close(err[1]);
    if (want_pipe)
        (void)close(out[1]);
    if (cmd == &local)
        free(local.buf);
    do {
        got = read(err[0], &child_errno, sizeof(child_errno));
    } while (got < 0 && errno == EINTR);
    (void)close(err[0]);

    if (got == (ssize_t)sizeof(child_errno)) {
        int status = 0;

        if (want_pipe)
            (void)close(out[0]);
        (void)waitpid(pid, &status, 0);
        hs_log_errno(HS_LOG_ERR, child_errno, "service %s: exec failed: %s",
                     name ? name : "?", line);
        return -child_errno;
    }
    if (got < 0) {
        int err_save = errno;

        if (want_pipe)
            (void)close(out[0]);
        (void)kill(pid, SIGKILL);
        (void)waitpid(pid, NULL, 0);
        return -err_save;
    }

    *pid_out = pid;
    if (want_pipe) {
        /* Non-blocking on the read side: the loop must never stall on a
         * service that is quiet, and a full pipe is the writer's problem. */
        int flags = fcntl(out[0], F_GETFL);

        if (flags >= 0)
            (void)fcntl(out[0], F_SETFL, flags | O_NONBLOCK);
        *capture_fd = out[0];
    }
    return 0;
}

int hs_proc_spawn_fd(const struct hs_service_config *cfg, const char *name,
                     const struct hs_strvec *manager_env,
                     const char *extra_env, const int *listen, size_t nlisten,
                     pid_t *pid_out, int *capture_fd, const char *cgroup)
{
    if (!cfg || !capture_fd)
        return -EINVAL;
    *capture_fd = -1;
    return spawn_cmd(cfg, &cfg->cmd, cfg->exec_start, name, manager_env,
                     extra_env, listen, nlisten, pid_out, capture_fd, -1,
                     cgroup);
}

int hs_proc_start_ticks(pid_t pid, unsigned long long *ticks)
{
    char path[64];
    char buf[1024];
    ssize_t n;
    int fd;
    char *p;

    if (!ticks || pid <= 0)
        return -EINVAL;
    (void)snprintf(path, sizeof(path), "/proc/%ld/stat", (long)pid);
    fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return -errno;
    n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0)
        return -EIO;
    buf[n] = '\0';
    /* The command name is in parentheses and may contain spaces and even
     * parentheses of its own: the fields are counted from the LAST ')'. */
    p = strrchr(buf, ')');
    if (!p)
        return -EINVAL;
    p++;
    /* After ')' comes field 3 (state); start time is field 22, so it is the
     * twentieth token after the closing parenthesis. */
    {
        int field;

        for (field = 3; field < 22; field++) {
            while (*p == ' ')
                p++;
            if (!*p)
                return -EINVAL;
            while (*p && *p != ' ')
                p++;
        }
    }
    while (*p == ' ')
        p++;
    if (*p < '0' || *p > '9')
        return -EINVAL;
    {
        char *end;

        errno = 0;
        *ticks = strtoull(p, &end, 10);
        if (end == p || errno != 0)
            return -EINVAL;
    }
    return 0;
}

int hs_proc_become_subreaper(void)
{
    if (prctl(PR_SET_CHILD_SUBREAPER, 1, 0, 0, 0) != 0)
        return -errno;
    return 0;
}

int hs_proc_spawn(const struct hs_service_config *cfg, const char *name,
                  const struct hs_strvec *manager_env, pid_t *pid_out)
{
    if (!cfg)
        return -EINVAL;
    return spawn_cmd(cfg, &cfg->cmd, cfg->exec_start, name, manager_env, NULL,
                     NULL, 0, pid_out, NULL, -1, NULL);
}

/* ExecStop= and ExecReload= run outside the unit's scope on purpose: they are
 * the manager's own hands, and a scope that is about to be killed must not
 * hold them. */
int hs_proc_spawn_stop(const struct hs_service_config *cfg, const char *name,
                       const struct hs_strvec *manager_env, pid_t *pid_out)
{
    if (!cfg || !cfg->exec_stop)
        return -EINVAL;
    return spawn_cmd(cfg, &cfg->cmd_stop, cfg->exec_stop, name, manager_env,
                     NULL, NULL, 0, pid_out, NULL, -1, NULL);
}

int hs_proc_spawn_reload(const struct hs_service_config *cfg, const char *name,
                         const struct hs_strvec *manager_env, pid_t *pid_out)
{
    if (!cfg || !cfg->exec_reload)
        return -EINVAL;
    return spawn_cmd(cfg, &cfg->cmd_reload, cfg->exec_reload, name, manager_env,
                     NULL, NULL, 0, pid_out, NULL, -1, NULL);
}

/*
 * One ExecStartPre= line, split here because the list is a plain string
 * vector and a command that never runs has no reason to hold an argv. Same
 * environment, working directory and StandardOutput= as the service: a
 * preparation step that could not see the world the service sees would be a
 * different world.
 */
int hs_proc_spawn_conn(const struct hs_service_config *cfg, const char *name,
                       const struct hs_strvec *manager_env,
                       const char *extra_env, int conn_fd, pid_t *pid_out,
                       int *capture_fd, const char *cgroup)
{
    if (!cfg || !capture_fd || conn_fd < 0)
        return -EINVAL;
    *capture_fd = -1;
    return spawn_cmd(cfg, &cfg->cmd, cfg->exec_start, name, manager_env,
                     extra_env, NULL, 0, pid_out, capture_fd, conn_fd, cgroup);
}

int hs_proc_spawn_line(const struct hs_service_config *cfg, const char *line,
                       const char *name, const struct hs_strvec *manager_env,
                       pid_t *pid_out, const char *cgroup)
{
    if (!cfg || !line)
        return -EINVAL;
    return spawn_cmd(cfg, NULL, line, name, manager_env, NULL, NULL, 0,
                     pid_out, NULL, -1, cgroup);
}

int hs_proc_spawn_pre(const struct hs_service_config *cfg, const char *line,
                      const char *name, const struct hs_strvec *manager_env,
                      pid_t *pid_out, const char *cgroup)
{
    return hs_proc_spawn_line(cfg, line, name, manager_env, pid_out, cgroup);
}
