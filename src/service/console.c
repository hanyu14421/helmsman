/*
 * RunAsConsole=: the console a unit claims, and the one a test hands it.
 *
 * A getty started by init has to own the terminal, or the shell it spawns has
 * no controlling tty and job control, ^C and `stty` all stop working. That is a
 * session and a tty in one step -- setsid() first, because only a session
 * leader may claim a terminal, and TIOCSCTTY to make this one the controlling
 * terminal rather than "a tty I happen to hold".
 *
 * The key was parsed and documented from the first day and nothing ever read
 * it: a unit asking for the console got /dev/null on stdin and no complaint.
 */
#include "helmsman/compat.h"
#include "helmsman/log.h"
#include "helmsman/proc.h"

#include "supervisor-internal.h"

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>

/* Where RunAsConsole= points. PID 1 always uses /dev/console; a test manager
 * may be handed a pty with --console=, because a container has no console and
 * "the key works" is not a claim to leave unproven. */
static const char *console_path = "/dev/console";

const char *hs_console_path(void)
{
    return console_path;
}

void hs_proc_set_console_path(const char *path)
{
    console_path = (path && path[0] != '\0') ? path : "/dev/console";
}

/* RunAsConsole=: the service gets the machine's console, not a pipe.
 *
 * A getty started by init has to own the terminal, or the shell it spawns has
 * no controlling tty and job control, ^C and `stty` all stop working. That is
 * a session and a tty in one step -- setsid() first, because a session leader
 * is the only process allowed to claim a terminal, and TIOCSCTTY to make this
 * one the controlling terminal rather than "a tty I happen to hold".
 *
 * The key was parsed and documented from the first day and nothing ever read
 * it: a unit asking for the console got /dev/null on stdin and no complaint.
 */
void hs_child_console(int err_fd)
{
    /* No O_NOCTTY: claiming the terminal is the point of this call. */
    int fd = open(console_path, O_RDWR);

    if (fd < 0)
        hs_child_fail(err_fd, errno);
    if (setsid() < 0)
        hs_child_fail(err_fd, errno);
    if (ioctl(fd, TIOCSCTTY, 0) != 0)
        hs_child_fail(err_fd, errno);
    /* gcc-13's analyzer reports "leak of descriptor dup2(fd, 0)": leaving 0/1/2
     * open for the exec is the whole point of these three calls. */
#if defined(__GNUC__) && __GNUC__ >= 12
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wanalyzer-fd-leak"
#endif
    if (dup2(fd, STDIN_FILENO) < 0 || dup2(fd, STDOUT_FILENO) < 0 ||
        dup2(fd, STDERR_FILENO) < 0)
        hs_child_fail(err_fd, errno);
#if defined(__GNUC__) && __GNUC__ >= 12
#pragma GCC diagnostic pop
#endif
    if (fd > STDERR_FILENO)
        (void)close(fd);
}

