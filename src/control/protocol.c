/*
 * Control protocol parsing and formatting. See include/helmsman/control.h.
 *
 * The parser takes an explicit length and never reads past it: the same code
 * is driven by a fuzz target, and a client that sends a half line must produce
 * a refusal, not a read of whatever follows in the buffer.
 */
#include "helmsman/compat.h"
#include "helmsman/control.h"
#include "helmsman/event.h"

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>

/* sig is the short name a client may type; the long spelling with SIG is
 * accepted too. Kept a table rather than a map so the accepted set is a
 * written-down decision: sending SIGKILL to a service is useful, sending
 * SIGSEGV is an accident. */
static const struct {
    const char *name;
    int sig;
} signals[] = {
    { "HUP", SIGHUP },     { "INT", SIGINT },   { "QUIT", SIGQUIT },
    { "KILL", SIGKILL },   { "TERM", SIGTERM }, { "USR1", SIGUSR1 },
    { "USR2", SIGUSR2 },   { "CONT", SIGCONT }, { "STOP", SIGSTOP },
    { "ALRM", SIGALRM },   { "PIPE", SIGPIPE },
};

static const struct {
    const char *name;
    enum hs_ctl_verb verb;
    bool needs_arg;
    bool needs_rest;
    bool rest_optional; /* the rest may be absent: `catlog` with no count */
    /* The argument may be absent: `status` alone asks about the machine,
     * `status <unit>` about one unit. Missing trailing fields keep their
     * zero value, so only the rows that need this say anything. */
    bool arg_optional;
} verbs[] = {
    { "list", HS_CTL_LIST, false, false, false, false },
    { "list-jobs", HS_CTL_LIST_JOBS, false, false, false, false },
    /* `list-done` shows what has ended; the count is optional and means "the
     * last N", because the ring keeps 16 and most readers want fewer. */
    { "list-done", HS_CTL_LIST_DONE, true, false, false, true },
    { "cancel", HS_CTL_CANCEL, true, false, false, false },
    { "list-sockets", HS_CTL_LIST_SOCKETS, false, false, false, false },
    { "status", HS_CTL_STATUS, true, false, false, true },
    { "start", HS_CTL_START, true, false, false, false },
    { "stop", HS_CTL_STOP, true, false, false, false },
    { "restart", HS_CTL_RESTART, true, false, false, false },
    { "signal", HS_CTL_SIGNAL, true, true, false, false },
    { "setenv", HS_CTL_SETENV, false, true, false, false },
    { "unsetenv", HS_CTL_UNSETENV, true, false, false, false },
    { "env", HS_CTL_ENV, false, false, false, false },
    { "load", HS_CTL_LOAD, true, false, false, false },
    { "unload", HS_CTL_UNLOAD, true, false, false, false },
    { "enable", HS_CTL_ENABLE, true, false, false, false },
    { "disable", HS_CTL_DISABLE, true, false, false, false },
    { "mask", HS_CTL_MASK, true, false, false, false },
    { "unmask", HS_CTL_UNMASK, true, false, false, false },
    /* With a unit it reloads that unit (RunReload=); without one it re-reads
     * the unit directories, which is the older meaning of the verb. */
    { "reload", HS_CTL_RELOAD, true, false, false, true },
    { "catlog", HS_CTL_CATLOG, true, true, true, false },
    { "subscribe", HS_CTL_SUBSCRIBE, false, false, false, false },
    { "unsubscribe", HS_CTL_UNSUBSCRIBE, false, false, false, false },
    { "shutdown", HS_CTL_SHUTDOWN, false, false, false, false },
    { "poweroff", HS_CTL_POWEROFF, false, false, false, false },
    { "reboot", HS_CTL_REBOOT, false, false, false, false },
    { "halt", HS_CTL_HALT, false, false, false, false },
    { "version", HS_CTL_VERSION, false, false, false, false },
};

static bool parse_ulong(const char *s, size_t len, unsigned long *out);

static bool is_space(char c)
{
    return c == ' ' || c == '\t';
}

static bool is_digit(char c)
{
    return c >= '0' && c <= '9';
}

const char *hs_ctl_verb_name(enum hs_ctl_verb verb)
{
    size_t i;

    if (verb == HS_CTL_HELLO)
        return "HELMSMAN";
    if (verb == HS_CTL_UNKNOWN)
        return "?";
    for (i = 0; i < HS_ARRAY_LEN(verbs); i++) {
        if (verbs[i].verb == verb)
            return verbs[i].name;
    }
    return "?";
}

bool hs_ctl_verb_needs_arg(enum hs_ctl_verb verb)
{
    size_t i;

    for (i = 0; i < HS_ARRAY_LEN(verbs); i++) {
        if (verbs[i].verb == verb)
            return verbs[i].needs_arg;
    }
    return false;
}

bool hs_ctl_verb_arg_optional(enum hs_ctl_verb verb)
{
    size_t i;

    for (i = 0; i < HS_ARRAY_LEN(verbs); i++) {
        if (verbs[i].verb == verb)
            return verbs[i].arg_optional;
    }
    return false;
}

bool hs_ctl_verb_needs_rest(enum hs_ctl_verb verb)
{
    size_t i;

    for (i = 0; i < HS_ARRAY_LEN(verbs); i++) {
        if (verbs[i].verb == verb)
            return verbs[i].needs_rest;
    }
    return false;
}

bool hs_ctl_verb_rest_optional(enum hs_ctl_verb verb)
{
    size_t i;

    for (i = 0; i < HS_ARRAY_LEN(verbs); i++) {
        if (verbs[i].verb == verb)
            return verbs[i].rest_optional;
    }
    return false;
}

static bool ascii_upper_eq(const char *a, size_t alen, const char *b)
{
    size_t i;

    if (alen != strlen(b))
        return false;
    for (i = 0; i < alen; i++) {
        char c = a[i];

        if (c >= 'a' && c <= 'z')
            c = (char)(c - 'a' + 'A');
        if (c != b[i])
            return false;
    }
    return true;
}

int hs_ctl_signal_number(const char *name)
{
    size_t i;
    size_t len;

    if (!name || name[0] == '\0')
        return 0;
    len = strlen(name);
    if (len > 3 && ascii_upper_eq(name, 3, "SIG")) {
        name += 3;
        len -= 3;
    }
    for (i = 0; i < HS_ARRAY_LEN(signals); i++) {
        if (ascii_upper_eq(name, len, signals[i].name))
            return signals[i].sig;
    }
    {
        unsigned long v = 0;

        if (parse_ulong(name, len, &v) && v >= 1 && v <= 64)
            return (int)v;
    }
    return 0;
}

/* Splits off one whitespace-delimited token, advancing *p. */
static bool next_token(const char **p, const char *end, const char **start,
                       size_t *len)
{
    const char *s = *p;

    while (s < end && is_space(*s))
        s++;
    if (s == end) {
        *p = s;
        return false;
    }
    *start = s;
    while (s < end && !is_space(*s))
        s++;
    *len = (size_t)(s - *start);
    *p = s;
    return true;
}

/* Takes everything left on the line, trimmed. 0, -EINVAL when empty,
 * -ENOSPC when it does not fit -- the caller turns those into words. */
static int take_rest(const char **p, const char *end, char *out, size_t cap)
{
    const char *s = *p;
    const char *e = end;
    size_t len;

    while (s < e && is_space(*s))
        s++;
    while (e > s && is_space(e[-1]))
        e--;
    *p = end;
    len = (size_t)(e - s);
    if (len == 0)
        return -EINVAL;
    if (len >= cap)
        return -ENOSPC;
    memcpy(out, s, len);
    out[len] = '\0';
    return 0;
}

static bool parse_ulong(const char *s, size_t len, unsigned long *out)
{
    unsigned long v = 0;
    size_t i;

    if (len == 0 || len > 9)
        return false;
    for (i = 0; i < len; i++) {
        if (!is_digit(s[i]))
            return false;
        v = v * 10 + (unsigned long)(s[i] - '0');
    }
    *out = v;
    return true;
}

static void set_err(char *err, size_t errcap, const char *text)
{
    if (err && errcap > 0)
        (void)snprintf(err, errcap, "%s", text);
}

int hs_ctl_parse(const char *line, size_t len, struct hs_ctl_request *req,
                 char *err, size_t errcap)
{
    const char *p = line;
    const char *end = line + len;
    const char *tok;
    size_t tok_len;

    if (!line || !req)
        return -EINVAL;
    memset(req, 0, sizeof(*req));

    if (!next_token(&p, end, &tok, &tok_len)) {
        set_err(err, errcap, "empty command");
        return -EINVAL;
    }

    /* Handshake: "HELMSMAN <version>". */
    if (tok_len == 8 && strncmp(tok, "HELMSMAN", 8) == 0) {
        unsigned long version;

        req->verb = HS_CTL_HELLO;
        if (!next_token(&p, end, &tok, &tok_len)) {
            set_err(err, errcap, "handshake without a version");
            return -EPROTO;
        }
        if (!parse_ulong(tok, tok_len, &version)) {
            set_err(err, errcap, "handshake version is not a number");
            return -EPROTO;
        }
        req->id = version;
        return 0;
    }

    /* Optional leading id: "<id> <verb> ...". */
    if (parse_ulong(tok, tok_len, &req->id)) {
        if (!next_token(&p, end, &tok, &tok_len)) {
            set_err(err, errcap, "request id without a command");
            return -EINVAL;
        }
    }

    {
        size_t i;

        for (i = 0; i < HS_ARRAY_LEN(verbs); i++) {
            if (strlen(verbs[i].name) != tok_len ||
                strncmp(verbs[i].name, tok, tok_len) != 0)
                continue;
            req->verb = verbs[i].verb;
            break;
        }
        if (i == HS_ARRAY_LEN(verbs)) {
            set_err(err, errcap, "unknown command");
            return -EPROTO;
        }
        if (!verbs[i].needs_arg) {
            if (verbs[i].needs_rest) {
                int rrc = take_rest(&p, end, req->rest, sizeof(req->rest));

                if (rrc == -EINVAL) {
                    set_err(err, errcap, "command needs a value");
                    return -EINVAL;
                }
                if (rrc < 0) {
                    set_err(err, errcap, "value too long");
                    return -ENOSPC;
                }
                return 0;
            }
            if (next_token(&p, end, &tok, &tok_len)) {
                set_err(err, errcap, "unexpected extra arguments");
                return -EINVAL;
            }
            return 0;
        }
        if (!next_token(&p, end, &tok, &tok_len)) {
            if (verbs[i].arg_optional)
                return 0; /* req->arg stays empty: the "whole machine" form */
            set_err(err, errcap, "command needs a unit name");
            return -EINVAL;
        }
        if (tok_len >= sizeof(req->arg)) {
            set_err(err, errcap, "unit name too long");
            return -ENOSPC;
        }
        memcpy(req->arg, tok, tok_len);
        req->arg[tok_len] = '\0';
        if (verbs[i].needs_rest) {
            int rrc = take_rest(&p, end, req->rest, sizeof(req->rest));

            if (rrc == -EINVAL && verbs[i].rest_optional) {
                req->rest[0] = '\0';
                return 0;
            }
            if (rrc == -EINVAL) {
                set_err(err, errcap, "command needs a second field");
                return -EINVAL;
            }
            if (rrc < 0) {
                set_err(err, errcap, "second field too long");
                return -ENOSPC;
            }
            return 0;
        }
        /* Trailing junk after the single argument is a client bug we would
         * rather report than ignore. */
        if (next_token(&p, end, &tok, &tok_len)) {
            set_err(err, errcap, "unexpected extra arguments");
            return -EINVAL;
        }
    }
    return 0;
}

static int format_reply(char *buf, size_t cap, const char *tag, unsigned long id,
                        const char *text)
{
    size_t used;
    int n = snprintf(buf, cap, "%s %lu ", tag, id);

    if (n < 0 || (size_t)n >= cap)
        return -ENOSPC;
    used = (size_t)n;
    n = snprintf(buf + used, cap - used, "%s\n", text);
    if (n < 0 || (size_t)(used + (size_t)n) >= cap)
        return -ENOSPC;
    return (int)(used + (size_t)n);
}

int hs_ctl_reply_hello(char *buf, size_t cap)
{
    int n = snprintf(buf, cap, "OK %u\n", HS_CTL_PROTOCOL);

    if (n < 0 || (size_t)n >= cap)
        return -ENOSPC;
    return n;
}

int hs_ctl_reply_done(char *buf, size_t cap, unsigned long id, const char *payload)
{
    return format_reply(buf, cap, "DONE", id, payload ? payload : "ok");
}

int hs_ctl_reply_failed(char *buf, size_t cap, unsigned long id, const char *reason)
{
    return format_reply(buf, cap, "FAILED", id, reason ? reason : "failed");
}

int hs_ctl_reply_data(char *buf, size_t cap, unsigned long id, const char *chunk)
{
    return format_reply(buf, cap, "DATA", id, chunk ? chunk : "");
}

int hs_ctl_reply_event(char *buf, size_t cap, const struct hs_event *ev)
{
    int n;

    if (!buf || !ev || cap == 0)
        return -ENOSPC;
    if (!ev->unit || !ev->state || !ev->reason)
        return -ENOSPC;
    /* A .mount unit has no process, so exit=/signal= would be two fields
     * saying "-1, 0" about something that does not exist. The line ends at the
     * reason, as `status` ends at the install state. */
    if (ev->has_process)
        n = snprintf(buf, cap, "EVENT %s %s reason=%s exit=%d signal=%d\n",
                     ev->unit, ev->state, ev->reason, ev->exit_code,
                     ev->term_signal);
    else
        n = snprintf(buf, cap, "EVENT %s %s reason=%s\n", ev->unit, ev->state,
                     ev->reason);
    if (n < 0 || (size_t)n >= cap)
        return -ENOSPC;
    return n;
}

void hs_ctl_out_reset(struct hs_ctl_out *out)
{
    out->len = 0;
    out->off = 0;
}

size_t hs_ctl_out_pending(const struct hs_ctl_out *out)
{
    return out->len - out->off;
}

const char *hs_ctl_out_data(const struct hs_ctl_out *out)
{
    return out->buf + out->off;
}

void hs_ctl_out_consume(struct hs_ctl_out *out, size_t n)
{
    out->off += n;
    if (out->off >= out->len)
        hs_ctl_out_reset(out);
}

/*
 * Appends a whole reply or nothing: a half-written line would be worse than a
 * dropped client, because the next append would complete it with someone
 * else's bytes. When the space at the tail is short but the space at the
 * front (already sent) is not, move the remainder down first.
 */
bool hs_ctl_out_append(struct hs_ctl_out *out, const char *s, size_t n)
{
    size_t pending;

    if (!s || n == 0)
        return true;
    if (out->off > 0 && out->len + n > sizeof(out->buf)) {
        pending = out->len - out->off;
        memmove(out->buf, out->buf + out->off, pending);
        out->len = pending;
        out->off = 0;
    }
    if (out->len + n > sizeof(out->buf))
        return false;
    memcpy(out->buf + out->len, s, n);
    out->len += n;
    return true;
}

size_t hs_ctl_escape(char *out, size_t cap, const char *in, size_t n)
{
    static const char hex[] = "0123456789abcdef";
    size_t o = 0;
    size_t i;

    if (!out || !in || cap == 0)
        return 0;
    out[0] = '\0';
    for (i = 0; i < n; i++) {
        unsigned char c = (unsigned char)in[i];
        /* Every byte of `piece` is written before it is copied: the analyzer
         * cannot see that plen bounds the read, and a partial struct copied
         * out would be exactly the kind of leak worth ruling out by shape. */
        char piece[4] = { '\\', '\\', '\\', '\\' };
        size_t plen;

        if (c == '\\') {
            plen = 2;
        } else if (c == '\n') {
            piece[1] = 'n';
            plen = 2;
        } else if (c == '\r') {
            piece[1] = 'r';
            plen = 2;
        } else if (c >= 0x20 && c < 0x7f) {
            piece[0] = (char)c;
            plen = 1;
        } else {
            piece[1] = 'x';
            piece[2] = hex[c >> 4];
            piece[3] = hex[c & 0xf];
            plen = 4;
        }
        if (o + plen + 1 > cap) {
            out[o] = '\0';
            return 0; /* does not fit: the caller sends a smaller chunk */
        }
        memcpy(out + o, piece, plen);
        o += plen;
    }
    out[o] = '\0';
    return o;
}

static int hex_digit(char c)
{
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}

size_t hs_ctl_unescape(char *out, size_t cap, const char *in, size_t n)
{
    size_t o = 0;
    size_t i = 0;

    if (!out || !in || cap == 0)
        return 0;
    while (i < n) {
        char c = in[i];

        if (c == '\\' && i + 1 < n) {
            char esc = in[i + 1];

            if (esc == '\\' || esc == 'n' || esc == 'r') {
                if (o + 1 >= cap)
                    return o;
                out[o++] = esc == 'n' ? '\n' : (esc == 'r' ? '\r' : '\\');
                i += 2;
                continue;
            }
            if (esc == 'x' && i + 3 < n) {
                int hi = hex_digit(in[i + 2]);
                int lo = hex_digit(in[i + 3]);

                if (hi >= 0 && lo >= 0) {
                    if (o + 1 >= cap)
                        return o;
                    out[o++] = (char)((hi << 4) | lo);
                    i += 4;
                    continue;
                }
            }
        }
        if (o + 1 >= cap)
            return o;
        out[o++] = c;
        i++;
    }
    out[o] = '\0';
    return o;
}
