/*
 * Shared between the two halves of the control plane: server.c owns the
 * connections and the byte stream, commands.c owns what a command means.
 * Neither half is useful without the other, so this header is private to
 * src/control/ and not installed.
 */
#ifndef HELMSMAN_CONTROL_INTERNAL_H
#define HELMSMAN_CONTROL_INTERNAL_H

#include "helmsman/compat.h"
#include "helmsman/control.h"
#include "helmsman/install.h"
#include "helmsman/loop.h"

#include <sys/stat.h>

#define HS_CTL_MAX_CONNS 8

/* One accepted connection; defined in server.c. */
struct conn;

struct hs_control {
    struct hs_loop *loop;
    struct hs_supervisor *sup;
    int listen_fd;
    struct conn *conns[HS_CTL_MAX_CONNS];
    size_t nconns;
    char path[108];
    /* What bind() created. The name can be replaced while the manager runs,
     * and taking the control plane down must remove only this object. */
    struct stat bound;
    struct hs_unit_dirs dirs;
    /* The early boot's verdict, handed over at open: `status` without a unit
     * is the only place it is needed, and nothing else can answer for it. */
    bool boot_ran;
    char boot_failure[16];
    /* Written by the power verbs, read once at the end of main(). NULL when
     * the caller did not ask: a control plane with nobody to tell. */
    struct hs_final_request *final_p;
};

/*
 * Append to a connection's outgoing buffer and make sure the loop will flush
 * it. Returns 0, or -ENOSPC after dropping the connection: the caller must
 * not touch `c` again on a negative return.
 */
int hs_ctl_conn_send(struct hs_control *ctl, struct conn *c, const char *buf,
                     size_t len);

/* Turn event delivery on or off for one connection. */
void hs_ctl_conn_subscribe(struct hs_control *ctl, struct conn *c);
void hs_ctl_conn_unsubscribe(struct hs_control *ctl, struct conn *c);

/* Push every pending byte once, bounded; for the shutdown path. */
void hs_ctl_flush_all(struct hs_control *ctl);

/* Defined in commands.c: run one already-parsed line. */
void hs_ctl_handle(struct hs_control *ctl, struct conn *c, const char *line,
                   size_t len);

#endif /* HELMSMAN_CONTROL_INTERNAL_H */
