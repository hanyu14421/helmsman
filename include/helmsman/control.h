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
    HS_CTL_LOAD,
    HS_CTL_UNLOAD,
    HS_CTL_ENABLE,
    HS_CTL_DISABLE,
    HS_CTL_MASK,
    HS_CTL_UNMASK,
    HS_CTL_RELOAD,
    HS_CTL_CATLOG,
    HS_CTL_SHUTDOWN,
    HS_CTL_VERSION,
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
bool hs_ctl_verb_needs_arg(enum hs_ctl_verb verb);
bool hs_ctl_verb_needs_rest(enum hs_ctl_verb verb);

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
int hs_ctl_reply_failed(char *buf, size_t cap, unsigned long id, const char *reason);

/*
 * `DATA <id> <chunk>`: one piece of a reply that does not fit on one line.
 * `catlog` sends as many as it needs and then a DONE line carrying the total.
 * The chunk is escaped (see hs_ctl_escape) so a newline inside a service's
 * output never breaks the line framing.
 */
int hs_ctl_reply_data(char *buf, size_t cap, unsigned long id, const char *chunk);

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

#endif /* HELMSMAN_CONTROL_H */
