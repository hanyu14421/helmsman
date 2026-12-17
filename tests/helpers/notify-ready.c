/*
 * A Ready=notify service that can be told what to do.
 *
 * Usage: notify-ready [delay-ms] [status-text]
 *
 * Sends READY=1 (and STATUS= when given) to $NOTIFY_SOCKET after the delay,
 * then waits to be killed. With no $NOTIFY_SOCKET it exits 2: a test that
 * forgets the channel should fail loudly rather than pass by saying nothing.
 */
#include "helmsman/compat.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

int main(int argc, char **argv)
{
    const char *path = getenv("NOTIFY_SOCKET");
    const char *status = argc > 2 ? argv[2] : NULL;
    struct sockaddr_un addr;
    struct timespec nap;
    long delay = argc > 1 ? strtol(argv[1], NULL, 10) : 0;
    char msg[256];
    size_t len;
    int fd;

    if (!path || path[0] == '\0')
        return 2;
    if (delay > 0) {
        nap.tv_sec = delay / 1000;
        nap.tv_nsec = (delay % 1000) * 1000000L;
        (void)nanosleep(&nap, NULL);
    }
    if (status)
        len = (size_t)snprintf(msg, sizeof(msg), "READY=1\nSTATUS=%s\n",
                               status);
    else
        len = (size_t)snprintf(msg, sizeof(msg), "READY=1\n");

    (void)memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    if (strlen(path) >= sizeof(addr.sun_path))
        return 3;
    (void)memcpy(addr.sun_path, path, strlen(path) + 1);

    fd = socket(AF_UNIX, SOCK_DGRAM, 0);
    if (fd < 0)
        return 4;
    if (sendto(fd, msg, len, 0, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        (void)close(fd);
        return 5;
    }
    /* NOTIFY_TWICE: the same message again. A daemon that notifies twice is
     * behaving normally, so the manager is expected to stay quiet. */
    if (getenv("NOTIFY_TWICE") != NULL &&
        sendto(fd, msg, len, 0, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        (void)close(fd);
        return 5;
    }
    (void)close(fd);
    for (;;)
        pause();
}
