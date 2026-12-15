/*
 * KillMode=: which processes a stop reaches, and when.
 *
 * "Control group" reaches the service's own cgroup when the machine delegated
 * the hierarchy, and the process group it leads when it did not. The difference
 * is not hidden because it decides whether the promise can be kept: a service
 * that calls setsid() leaves its process group and is still in its cgroup, so
 * with a cgroup the mode means what it says. cgroup.h owns that half; this file
 * only decides when a signal is sent.
 */
#ifndef HELMSMAN_KILL_MODE_H
#define HELMSMAN_KILL_MODE_H

#include <stdbool.h>
#include <sys/types.h>

struct hs_service;

/*
 * Send `sig` for a stop of `svc`.
 *
 * `escalation` is the SIGKILL at the deadline rather than the first request:
 * mixed sends the first signal to the main process and only the escalation to
 * the group; none sends nothing at all at the first step. Returns 0 when the
 * signal was sent or there was no process to send it to, or -errno.
 */
int hs_service_send_stop_signal(struct hs_service *svc, int sig,
                                bool escalation);

#endif
