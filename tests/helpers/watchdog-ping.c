/*
 * A Ready=notify service that also answers the watchdog.
 *
 * Usage: watchdog-ping <interval-ms> [pings]
 *
 * Sends READY=1, then WATCHDOG=1 every <interval-ms> until either it is
 * killed or it has sent <pings> of them; with a ping count it then stays
 * alive and silent, which is exactly the wedged process WatchdogSec= exists
 * to catch. No $NOTIFY_SOCKET exits 2: a test that forgets the channel should
 * fail loudly rather than pass by saying nothing.
 */
#include "helmsman/compat.h"

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

static int send_msg(int fd, const struct sockaddr_un *addr, const char *msg,
                    size_t len)
{
    if (sendto(fd, msg, len, 0, (const struct sockaddr *)addr,
               sizeof(*addr)) < 0)
        return 5;
    return 0;
}

static void nap_ms(long ms)
{
    struct timespec ts;

    ts.tv_sec = ms / 1000;
    ts.tv_nsec = (ms % 1000) * 1000000L;
    (void)nanosleep(&ts, NULL);
}

int main(int argc, char **argv)
{
    const char *path = getenv("NOTIFY_SOCKET");
    long interval = argc > 1 ? strtol(argv[1], NULL, 10) : 200;
    long limit = argc > 2 ? strtol(argv[2], NULL, 10) : -1;
    struct sockaddr_un addr;
    int fd;
    long sent = 0;

    if (!path || path[0] == '\0')
        return 2;
    if (interval <= 0)
        interval = 200;
    (void)memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    if (strlen(path) >= sizeof(addr.sun_path))
        return 3;
    (void)memcpy(addr.sun_path, path, strlen(path) + 1);

    fd = socket(AF_UNIX, SOCK_DGRAM, 0);
    if (fd < 0)
        return 4;
    if (send_msg(fd, &addr, "READY=1\n", 8) != 0)
        return 5;
    for (;;) {
        if (limit >= 0 && sent >= limit) {
            /* Silent but alive: the state a wedge leaves behind. */
            for (;;)
                pause();
        }
        nap_ms(interval);
        if (send_msg(fd, &addr, "WATCHDOG=1\n", 11) != 0)
            return 5;
        sent++;
    }
}
