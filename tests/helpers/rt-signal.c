/* Send SIGRTMIN+n to a pid.
 *
 * The realtime base differs by libc -- 34 on glibc, 35 on musl -- so a shell
 * test cannot write the number down and expect it to mean the same thing in
 * every distribution we run on. This asks the libc the test is running under,
 * which is the only libc that matters to the process being signalled. */
#include "helmsman/compat.h"

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>

int main(int argc, char **argv)
{
    long pid;
    long off;
    char *end;

    if (argc != 3)
        return 2;
    pid = strtol(argv[1], &end, 10);
    if (*end != '\0' || pid <= 0)
        return 2;
    off = strtol(argv[2], &end, 10);
    if (*end != '\0' || off < 0 || off > SIGRTMAX - SIGRTMIN)
        return 2;
    if (kill((pid_t)pid, (int)(SIGRTMIN + off)) != 0) {
        (void)fprintf(stderr, "rt-signal: %ld: cannot signal %ld\n", off, pid);
        return 1;
    }
    return 0;
}
