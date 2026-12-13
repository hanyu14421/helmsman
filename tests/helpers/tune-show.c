/*
 * Print what the kernel thinks of this process: "nice oom_score_adj". Used by
 * the integration tests because neither number can be read from the shell
 * portably -- nice(1) prints a priority derived from the nice value, and
 * /proc/self/oom_score_adj is this process's own entry, not the child's.
 */
#include "helmsman/compat.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include <sys/resource.h>

int main(void)
{
    char buf[32];
    ssize_t n;
    int fd;

    errno = 0;
    /* getpriority() returns -1 both for "nice -1" and for an error, so the
     * errno dance is the only correct way to read it. */
    int prio = getpriority(PRIO_PROCESS, 0);

    if (prio == -1 && errno != 0) {
        fprintf(stderr, "getpriority: %s\n", strerror(errno));
        return 1;
    }
    fd = open("/proc/self/oom_score_adj", O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        fprintf(stderr, "open: %s\n", strerror(errno));
        return 1;
    }
    n = read(fd, buf, sizeof(buf) - 1);
    if (n <= 0) {
        fprintf(stderr, "read: %s\n", n == 0 ? "empty" : strerror(errno));
        return 1;
    }
    (void)close(fd);
    buf[n] = '\0';
    if (buf[n - 1] == '\n')
        buf[n - 1] = '\0';
    printf("%d %s\n", prio, buf);
    return 0;
}
