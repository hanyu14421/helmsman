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
/* Jobs the manager may be holding at once. Deliberately not the number of
 * connections: a job belongs to the manager, and it keeps running after the
 * client that asked for it has gone (there is then nobody to answer, which is
 * a smaller fact than "the job did not exist"). */
#define HS_CTL_MAX_JOBS 32

/* One accepted connection; defined in server.c. */
struct conn;

/* What a held command is waiting for. A restart is two waits in one: the
 * unmount settles first, and only then does the mount start. */
enum hs_job_want {
    HS_JOB_STOP,
    HS_JOB_START,
    HS_JOB_RESTART
};

/* A job: one operation the manager owes, and everything the manager knows
 * about who is waiting for it.
 *
 * The job is the manager's, not the connection's. A client may close its socket
 * while its mount(2) is still in the helper -- that is not a cancellation, it
 * is a client that stopped listening (DESIGN 10.0.3) -- and the job goes on
 * until the operation it names ends, at which point the outcome is written to
 * the log whether or not anybody is left to read it. `listener` is therefore
 * allowed to be NULL, and only `hs_ctl_detach_jobs()` sets it so.
 *
 * What a job does *not* carry is the state of the unit. `phase` in `list-jobs`
 * is read from the unit every time it is printed, so there is no second
 * opinion to disagree with the state machine.
 */
struct hs_job {
    bool used;
    /* Who to answer, and the number that connection chose for its own request.
     * Both are the listener's business: the manager's number for this job is
     * `id` below, and a client that reconnects cannot claim it. */
    struct conn *listener;
    unsigned long proto_id;
    /* The job's own number, printed by `list-jobs`, quoted in the log, what
     * `cancel` takes. Never reused: a client may still be holding one. */
    unsigned long id;
    /* When the job began, so the table can say how long. */
    uint64_t held_ms;
    char unit[HS_CTL_ARG_MAX];
    enum hs_job_want want;
    /* What was asked. Kept separate from `want`, which a restart changes when
     * its unmount hands over to its mount: the row must go on saying
     * `verb=restart` while the same request is now waiting for a start. */
    enum hs_job_want verb;
    /* A client asked for this request to be cancelled. The answer is still
     * written where it would have been written -- a request does not stop
     * existing by being refused -- but what it says is now fixed: the request
     * was cancelled, whatever the unit went on to do. */
    bool cancelled;
    /* The slot is taken before the operation, so for a moment the job exists
     * while the command still holds the answer in its own hand. Until it is
     * handed over, no settle callback may answer: the operation can finish
     * inside the call that started it, and a job answered by the sink and then
     * again by the command would tell the client two different endings. */
    bool handed;
    /* The intent generation this request is waiting on (DESIGN 9.1.3). A job
     * is `queued` exactly while the manager has not yet accepted a start for
     * this generation and later ones; the answer is a comparison, not a stored
     * flag, so nothing has to remember to keep it true. Zero means the job was
     * never tied to a unit's intent -- a stop, or a request for a unit that
     * does not exist -- and such a job is never queued. */
    unsigned long gen;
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
     * stops being a listener; the job keeps its slot until the operation it
     * names ends, and then says so in the log. */
    struct hs_job jobs[HS_CTL_MAX_JOBS];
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
/* Defined in waits.c: a connection is gone. Its jobs lose their listener and
 * keep running; nothing is cancelled. */
void hs_ctl_detach_jobs(struct hs_control *ctl, const struct conn *c);

/* Defined in waits.c, beside the held reply that uses it as much as the
 * immediate one does: the same decisions a start makes, in the same words. */
struct hs_service;
bool hs_ctl_start_ok(const struct hs_service *svc, int rc, char *why,
                     size_t whycap);
int hs_ctl_do_start(struct hs_control *ctl, const char *name, char *why,
                    size_t whycap);

/* Defined in waits.c: hold this command until the unit settles. False when the
 * table is full, which is a refusal, not a silence. */
struct hs_job *hs_ctl_job_open(struct hs_control *ctl, struct conn *c,
                               unsigned long id, const char *unit,
                               enum hs_job_want want);

/* Is this request still waiting for the manager to do anything at all? Only a
 * start can wait: a stop that has not begun is a stop nobody attempted, and it
 * is answered by the same settle as an attempted one. */
bool hs_ctl_job_queued(struct hs_control *ctl, const struct hs_job *j);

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
/* Defined in waits.c: the whole `list-done` answer -- the optional count, the
 * rows, the word. Nothing comes back: the answer is the answer. */
void hs_ctl_list_done(struct hs_control *ctl, struct conn *c,
                      const struct hs_ctl_request *req, char *reply,
                      size_t cap);
/* Defined in waits.c: the `list-done` rows, one DATA line per finish the ring
 * still holds, oldest first. */
size_t hs_ctl_send_done(struct hs_control *ctl, struct conn *c, unsigned long id,
                        size_t want, char *reply, size_t cap);
/* Defined in waits.c: the `list-jobs` answer, one DATA line per request the
 * manager still owes. The table is the manager's, not the connection's: a job
 * outlives the socket it arrived on, so this is a snapshot of operations, and
 * `unattended` marks the ones whose answer has nowhere to go. */
size_t hs_ctl_send_jobs(struct hs_control *ctl, struct conn *c, unsigned long id,
                        char *reply, size_t cap);
/* End a job: write its outcome line, free the slot, and answer the listener if
 * there is still one. Every job ends through here -- including the ones whose
 * operation finished before the command returned, which is why the slot is
 * taken before the operation and not after it. */
void hs_ctl_job_end(struct hs_control *ctl, struct hs_job *job, bool ok,
                    const char *text);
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
