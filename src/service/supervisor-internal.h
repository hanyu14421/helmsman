/*
 * The supervisor's private shape. Public users see an opaque pointer; the
 * dependency module needs the service array, so it lives here rather than in
 * the installed header.
 */
#ifndef HELMSMAN_SUPERVISOR_INTERNAL_H
#define HELMSMAN_SUPERVISOR_INTERNAL_H

#include "helmsman/str.h"
#include "helmsman/unit.h"
#include "helmsman/supervise.h"

/* Not an errno: "a requirement failed", distinct from a fork failure so the
 * caller can report the right reason. */
#define HS_EDEPFAILED 2000

struct hs_supervisor {
    struct hs_loop *loop;
    struct hs_service *services[HS_SUPERVISOR_MAX_SERVICES];
    /* NAME=VALUE entries set through the control socket: the outer layer of
     * the environment every child inherits (DESIGN 9.4). */
    struct hs_strvec env;
    size_t count;
    int signal_fd;
    bool shutting_down;
    bool quit_when_idle;
    bool quit_when_settled;
    bool deps_linked;
    bool notifying; /* re-entry guard for hs_deps_notify() */
};

/* Defined in deps.c. Gates a start on its dependencies:
 * 0 = go, -EAGAIN = queued (waiting_deps set), -HS_EDEPFAILED = a hard one failed. */
int hs_deps_gate(struct hs_supervisor *sup, struct hs_service *svc);

/* Defined in loading.c: nothing running, nothing pending, nothing armed. */
bool hs_service_is_quiescent(const struct hs_service *svc);

/* Defined in loading.c: swap a quiescent service's config from a file. */
int hs_supervisor_replace_file(struct hs_supervisor *sup,
                               struct hs_service *svc, const char *path,
                               struct hs_diag_list *diags, char *err,
                               size_t cap);

/* Defined in output.c: the StandardOutput=pipe capture. */
int hs_capture_attach(struct hs_service *svc, int fd);
void hs_capture_close(struct hs_service *svc);
size_t hs_capture_tail(struct hs_service *svc, char *buf, size_t cap);

/* Re-examine every service that is waiting on dependencies. Called after any
 * state change that a dependency could be waiting for. */
void hs_deps_notify(struct hs_supervisor *sup);

#endif /* HELMSMAN_SUPERVISOR_INTERNAL_H */
