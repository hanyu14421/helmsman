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

/* What a held command is waiting for. A restart is two waits in one: the
 * unmount settles first, and only then does the mount start. */
enum hs_ctl_wait_want {
    HS_CTL_WAIT_STOP,
    HS_CTL_WAIT_START,
    HS_CTL_WAIT_RESTART
};

/* One command whose answer is not ready yet. The unit's kernel call runs in a
 * helper child; the connection is held open until that child reports, and the
 * manager keeps running in the meantime. */
struct hs_ctl_wait {
    bool used;
    struct conn *c;
    unsigned long id;
    /* The request's own name, printed by `list-jobs` and never reused. Not the
     * protocol's `id`, which belongs to the connection and is chosen by the
     * client: a job is what the manager still owes, and only the manager can
     * number that. */
    unsigned long job;
    /* When the hold began, so the table can say how long. */
    uint64_t held_ms;
    char unit[HS_CTL_ARG_MAX];
    enum hs_ctl_wait_want want;
    /* What was asked. Kept separate from `want`, which a restart changes when
     * its unmount hands over to its mount: the row must go on saying
     * `verb=restart` while the same request is now waiting for a start. */
    enum hs_ctl_wait_want verb;
    /* A client asked for this request to be cancelled. The answer is still
     * written where it would have been written -- a request does not stop
     * existing by being refused -- but what it says is now fixed: the request
     * was cancelled, whatever the unit went on to do. */
    bool cancelled;
    /* This start was queued behind a stop when it was held: nothing had been
     * attempted yet, so the word that ends the hold is not the answer to an
     * attempt -- and a stop that arrives after it cancels the request rather
     * than being part of it. A start that was already inside its mount(2) has
     * this false: its answer is whatever the attempt ended with. */
    bool queued;
};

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
    /* Starts and stops waiting on a unit to settle. A client that goes away
     * frees its slot; the operation it asked for keeps running. */
    struct hs_ctl_wait waits[HS_CTL_MAX_CONNS];
    /* The last job number handed out. Ascending, never reset, never zero: an
     * id is quoted in a log line and in `list-jobs`, so reusing one would make
     * two different requests look like the same one. */
    unsigned long next_job;
};

/*
 * Append to a connection's outgoing buffer and make sure the loop will flush
 * it. Returns 0, or -ENOSPC after dropping the connection: the caller must
 * not touch `c` again on a negative return.
 */
/* Defined in commands.c: a connection is gone, so its held commands have
 * nobody left to answer. The operations themselves are not cancelled. */
void hs_ctl_drop_waits(struct hs_control *ctl, const struct conn *c);

/* Defined in waits.c, beside the held reply that uses it as much as the
 * immediate one does: the same decisions a start makes, in the same words. */
struct hs_service;
bool hs_ctl_start_ok(const struct hs_service *svc, int rc, char *why,
                     size_t whycap);
int hs_ctl_do_start(struct hs_control *ctl, const char *name, char *why,
                    size_t whycap);

/* Defined in waits.c: hold this command until the unit settles. False when the
 * table is full, which is a refusal, not a silence. */
struct hs_ctl_wait *hs_ctl_wait_hold(struct hs_control *ctl, struct conn *c,
                                     unsigned long id, const char *unit,
                                     enum hs_ctl_wait_want want, bool queued);

/* Defined in waits.c: the supervisor's settled sink, registered while the
 * control plane is open. */
void hs_ctl_on_settled(struct hs_supervisor *sup, struct hs_service *svc,
                       void *user);

/* Defined in waits.c: the state sink, for the answer a start behind a stop is
 * owed. Fires on every word a unit says and answers only the ones that are an
 * answer. */
void hs_ctl_on_state_word(struct hs_supervisor *sup, struct hs_service *svc,
                          void *user);

int hs_ctl_conn_send(struct hs_control *ctl, struct conn *c, const char *buf,
                     size_t len);

/* Turn event delivery on or off for one connection. */
void hs_ctl_conn_subscribe(struct hs_control *ctl, struct conn *c);
void hs_ctl_conn_unsubscribe(struct hs_control *ctl, struct conn *c);

/* Defined in list.c: the `list` answer, streamed when the table is larger than
 * one line, and the one word that names a unit's state. */
size_t hs_ctl_send_list(struct hs_control *ctl, struct conn *c, unsigned long id,
                        char *reply, size_t cap);
const char *hs_ctl_state_word(const struct hs_service *svc);
/* Defined in waits.c: the `list-jobs` answer, one DATA line per request the
 * manager still owes. A job is a row in the wait table, not an object of its
 * own -- so this is a view, and cancelling by number is not here yet. */
size_t hs_ctl_send_jobs(struct hs_control *ctl, struct conn *c, unsigned long id,
                        char *reply, size_t cap);
/* `cancel <id>`: refuse the answer this request is owed. 0 when the request is
 * now marked, -ENOENT when there is no such job, -EPERM when the request is a
 * stop (nothing to undo), and `why` carries the reason either way. */
int hs_ctl_cancel_job(struct hs_control *ctl, unsigned long job, char *why,
                      size_t cap);
/* The `load` verdict plus what the operator still has to know: warnings the
 * unit produced and a dependency ring the link pass found. Defined in list.c
 * because it is text, and because commands.c is at the line limit. */
void hs_ctl_format_load_reply(const struct hs_supervisor *sup,
                              const struct hs_diag_list *diags, char *buf,
                              size_t cap, const char *name);

/* Push every pending byte once, bounded; for the shutdown path. */
void hs_ctl_flush_all(struct hs_control *ctl);

/* Defined in commands.c: run one already-parsed line. */
void hs_ctl_handle(struct hs_control *ctl, struct conn *c, const char *line,
                   size_t len);

#endif /* HELMSMAN_CONTROL_INTERNAL_H */
