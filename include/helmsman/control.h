/*
 * The control protocol: one request per line, one reply per line, plain text.
 *
 * Kept free of sockets and of the supervisor on purpose. Parsing and formatting
 * are the parts that get fuzzed and unit-tested; the transport is a thin layer
 * on top.
 *
 * Requests look like:
 *
 *     HELMSMAN 1            handshake, first line of every connection
 *     <id> <verb> [arg [rest]]   a command; <id> is optional and echoed back
 *
 * `rest` is the remainder of the line, trimmed: that is how `signal <unit>
 * <sig>` and `setenv <NAME=VALUE>` carry a second field, and it lets a value
 * that contains spaces travel without any quoting scheme.
 *
 * Replies:
 *
 *     OK 1                  handshake accepted
 *     DONE <id> <payload>   command completed
 *     FAILED <id> <reason>  command refused
 *
 * Numbers are decimal and bounded; payloads never contain a newline, so a
 * client can read one line per reply without escaping anything.
 */
#ifndef HELMSMAN_CONTROL_H
#define HELMSMAN_CONTROL_H

#include "helmsman/compat.h"
#include "helmsman/final.h"

/* The unit a command names, and the supervisor that holds them: this header
 * talks about both without owning either. */
struct hs_service;
struct hs_supervisor;

#define HS_CTL_PROTOCOL 1u
#define HS_CTL_LINE_MAX 512
#define HS_CTL_ARG_MAX 64

enum hs_ctl_verb {
    HS_CTL_LIST = 0,
    HS_CTL_STATUS,
    HS_CTL_START,
    HS_CTL_STOP,
    HS_CTL_RESTART,
    HS_CTL_SIGNAL,
    HS_CTL_SETENV,
    HS_CTL_UNSETENV,
    HS_CTL_ENV,
    HS_CTL_LIST_SOCKETS,
    HS_CTL_LOAD,
    HS_CTL_UNLOAD,
    HS_CTL_ENABLE,
    HS_CTL_DISABLE,
    HS_CTL_MASK,
    HS_CTL_UNMASK,
    HS_CTL_RELOAD,
    HS_CTL_CATLOG,
    HS_CTL_SUBSCRIBE,
    HS_CTL_UNSUBSCRIBE,
    HS_CTL_SHUTDOWN,
    HS_CTL_POWEROFF,
    HS_CTL_REBOOT,
    HS_CTL_HALT,
    HS_CTL_VERSION,
    /* Appended rather than placed beside `list`: the number is not on the wire,
     * but every verb before this one keeps the value it had. */
    HS_CTL_LIST_JOBS,
    HS_CTL_CANCEL,
    HS_CTL_LIST_DONE,
    HS_CTL_HELLO,   /* the HELMSMAN <n> line */
    HS_CTL_UNKNOWN,
};

struct hs_ctl_request {
    unsigned long id;
    enum hs_ctl_verb verb;
    char arg[HS_CTL_ARG_MAX];
    char rest[HS_CTL_ARG_MAX]; /* empty when the verb takes one field */
};

/*
 * Parse one line (no trailing newline). Returns 0, -EINVAL for a malformed
 * line, -EPROTO for an unknown verb, -ENOSPC when the line is too long or the
 * argument is empty where one is required. `err` receives a short explanation
 * on any negative return.
 */
int hs_ctl_parse(const char *line, size_t len, struct hs_ctl_request *req,
                 char *err, size_t errcap);

const char *hs_ctl_verb_name(enum hs_ctl_verb verb);
/* Whether the verb takes an argument at all. `status` and `reload` do, but
 * accept a bare form too -- the whole machine instead of one unit -- so
 * "needs an argument" is not the same question as "cannot be sent alone":
 * use hs_ctl_verb_arg_optional() for the second one. */
bool hs_ctl_verb_needs_arg(enum hs_ctl_verb verb);
bool hs_ctl_verb_needs_rest(enum hs_ctl_verb verb);
/* True when a verb that takes an argument is still legal without one. */
bool hs_ctl_verb_arg_optional(enum hs_ctl_verb verb);
/* The same question for the second field: `catlog <unit>` without a byte
 * count is legal, `signal <unit>` without a signal is not. */
bool hs_ctl_verb_rest_optional(enum hs_ctl_verb verb);

/*
 * Map a signal name to its number: "TERM", "SIGTERM", "term" and a bare
 * decimal in 1..64 all work. Returns 0 when the name is not a signal we are
 * willing to send, so a typo becomes a refusal instead of signal 0.
 */
int hs_ctl_signal_number(const char *name);

/* Each returns the number of bytes written, or -ENOSPC. Never truncates
 * mid-line silently: a reply that does not fit is reported as too long. */
int hs_ctl_reply_hello(char *buf, size_t cap);
int hs_ctl_reply_done(char *buf, size_t cap, unsigned long id, const char *payload);

/* The line `status <unit>` answers with, without the reply framing: the state
 * word, why, and how the unit is installed. A .mount says its reason and no
 * pid -- a file system is not a process. */
void hs_ctl_unit_line(const struct hs_service *svc, const char *install,
                      char *buf, size_t cap);
int hs_ctl_reply_failed(char *buf, size_t cap, unsigned long id, const char *reason);

/* The word a list answer's DONE line carries, given how many rows were sent.
 * Part of the wire, which is why it is here and not in the private header: a
 * client that prints `no jobs` is quoting the manager, not inventing a phrase. */
const char *hs_ctl_list_done_word(bool jobs, size_t rows);

/*
 * `DATA <id> <chunk>`: one piece of a reply that does not fit on one line.
 * `catlog` sends as many as it needs and then a DONE line carrying the total.
 * The chunk is escaped (see hs_ctl_escape) so a newline inside a service's
 * output never breaks the line framing.
 */
int hs_ctl_reply_data(char *buf, size_t cap, unsigned long id, const char *chunk);

/*
 * `EVENT ...`: one state transition for a subscribed connection. No id: these
 * do not answer anything, they just happen. The unit, state and reason fields
 * come from a fixed vocabulary (unit names cannot contain a space; the others
 * are literals from hs_state_name()/hs_stop_reason_name()), so they travel
 * unescaped and a client can split on spaces.
 */
struct hs_event;
int hs_ctl_reply_event(char *buf, size_t cap, const struct hs_event *ev);

/*
 * The outgoing side of a connection.
 *
 * A client that stops reading must never be able to stop the manager, so
 * nothing here writes to the socket directly: replies are appended to this
 * buffer and the loop flushes it when the descriptor reports writable. The
 * buffer is small on purpose -- a client that falls 8 KiB behind has stopped
 * caring, and the connection is dropped rather than made to hold memory.
 */
#define HS_CTL_OUT_MAX 8192

struct hs_ctl_out {
    char buf[HS_CTL_OUT_MAX];
    size_t len; /* bytes stored */
    size_t off; /* bytes already sent */
};

void hs_ctl_out_reset(struct hs_ctl_out *out);
bool hs_ctl_out_append(struct hs_ctl_out *out, const char *s, size_t n);
size_t hs_ctl_out_pending(const struct hs_ctl_out *out);
const char *hs_ctl_out_data(const struct hs_ctl_out *out);
void hs_ctl_out_consume(struct hs_ctl_out *out, size_t n);

/*
 * Escaping for DATA chunks: a backslash, a newline and a carriage return are
 * the only bytes that need it, and any byte outside printable ASCII is written
 * as \xNN so a service that emits binary cannot forge a line ending.
 * hs_ctl_escape() returns the length written (0 when it does not fit),
 * hs_ctl_unescape() the length decoded.
 */
size_t hs_ctl_escape(char *out, size_t cap, const char *in, size_t n);
size_t hs_ctl_unescape(char *out, size_t cap, const char *in, size_t n);

/* ---- server ------------------------------------------------------------ */

struct hs_control;
struct hs_loop;
struct hs_unit_dirs;
struct hs_supervisor;

#define HS_CTL_DEFAULT_PATH "/run/helmsman/control"

/*
 * Listen on a Unix socket and serve commands against `sup`. The socket is
 * created 0600: commanding the manager is a root-only operation.
 * Returns 0, or -errno when the socket cannot be set up (in that case the
 * manager keeps running without a control plane and says so).
 */
int hs_control_open(struct hs_loop *loop, struct hs_supervisor *sup,
                    const char *path, struct hs_control **out);
void hs_control_close(struct hs_control *ctl);

/*
 * Directories the enable/disable/mask verbs operate on. Defaults are
 * /etc/helmsman and /usr/lib/helmsman; a test (or a --unit-dir run) points
 * them at a temporary tree instead.
 */
void hs_control_set_unit_dirs(struct hs_control *ctl, const char *etc,
                              const char *lib);

/*
 * What the early boot did, for `status` without a unit name. The control plane
 * cannot ask the boot machine afterwards -- it has finished and its state is
 * gone -- so the answer is handed over once, at open. `failed_stage` is NULL
 * when every stage ran.
 */
void hs_control_set_boot_state(struct hs_control *ctl, bool ran,
                               const char *failed_stage);

/*
 * Where `poweroff` / `reboot` / `halt` leave their answer: the verbs stop the
 * services and return, and the program's last act is the syscall. The control
 * plane never calls reboot(2) itself -- there is one reader of the request.
 */
void hs_control_set_final_target(struct hs_control *ctl,
                                 struct hs_final_request *target);

#endif /* HELMSMAN_CONTROL_H */
