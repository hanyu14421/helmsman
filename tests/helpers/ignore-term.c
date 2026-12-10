/* A child that ignores SIGTERM, so the stop escalation path can be tested.
 * Nothing more: it must be killable by SIGKILL from outside. */
#include "helmsman/compat.h"

#include <signal.h>
#include <string.h>
#include <unistd.h>

int main(void)
{
    struct sigaction sa;

    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = SIG_IGN;
    sigemptyset(&sa.sa_mask);
    if (sigaction(SIGTERM, &sa, NULL) != 0)
        return 1;
    for (;;)
        pause();
}
