/*
 * KillMode=: which processes a stop reaches, and when.
 *
 * The control group here is the process group the service leads, not a cgroup:
 * this manager does not put each service in one, and a stop that pretended
 * otherwise would be claiming isolation it does not have. A service that
 * escapes its process group (setsid) escapes this mode too, which is the
 * honest limit of the mechanism.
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
