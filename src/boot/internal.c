/*
 * The small shared bits of early boot (see internal.h).
 */
#include "internal.h"

#include "helmsman/log.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

int hs_boot_path(const struct hs_boot *b, char *buf, size_t cap,
                 const char *path)
{
    const char *root = (b && b->root) ? b->root : "/";
    int n;

    const char *rel = path ? path : "";

    if (strcmp(root, "/") == 0) {
        while (*rel == '/')
            rel++;
        n = snprintf(buf, cap, "/%s", rel);
    } else if (*rel == '/') {
        /* One slash, not two: "//etc/machine-id" is a different path from
         * "/etc/machine-id" on paper and looks like a bug in every log. */
        n = snprintf(buf, cap, "%s%s", root, rel);
    } else {
        n = snprintf(buf, cap, "%s/%s", root, rel);
    }
    if (n < 0 || (size_t)n >= cap)
        return -ENAMETOOLONG;
    return 0;
}

bool hs_boot_is_dir(const char *path)
{
    struct stat st;

    return path && stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

int hs_boot_mkdir_p(const char *path)
{
    char buf[BOOT_PATH_MAX];
    size_t i;
    size_t len;

    if (!path)
        return -EINVAL;
    len = strlen(path);
    if (len == 0)
        return -EINVAL;
    if (len >= sizeof(buf))
        return -ENAMETOOLONG;
    (void)snprintf(buf, sizeof(buf), "%s", path);
    for (i = 1; i <= len; i++) {
        if (buf[i] != '/' && buf[i] != '\0')
            continue;
        buf[i] = '\0';
        if (mkdir(buf, 0755) != 0 && errno != EEXIST)
            return -errno;
        buf[i] = (i == len) ? '\0' : '/';
    }
    return 0;
}

static void sleep_ms(long ms)
{
    struct timespec ts;

    ts.tv_sec = ms / 1000;
    ts.tv_nsec = (ms % 1000) * 1000000L;
    (void)nanosleep(&ts, NULL);
}

int hs_boot_run_child(char *const argv[], int timeout_ms)
{
    pid_t pid;
    long waited = 0;
    int status = 0;

    if (!argv || !argv[0])
        return -EINVAL;
    pid = fork();
    if (pid < 0)
        return -errno;
    if (pid == 0) {
        execvp(argv[0], argv);
        _exit(127);
    }
    for (;;) {
        pid_t got = waitpid(pid, &status, WNOHANG);

        if (got == pid)
            break;
        if (got < 0 && errno != EINTR)
            return -errno;
        if (timeout_ms >= 0 && waited >= timeout_ms) {
            (void)kill(pid, SIGKILL);
            (void)waitpid(pid, &status, 0);
            hs_log(HS_LOG_ERR, "boot: %s did not finish in %d ms", argv[0],
                   timeout_ms);
            return -ETIMEDOUT;
        }
        sleep_ms(20);
        waited += 20;
    }
    if (WIFEXITED(status))
        return WEXITSTATUS(status);
    if (WIFSIGNALED(status))
        return -EINTR;
    return -EIO;
}
