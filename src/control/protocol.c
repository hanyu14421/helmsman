/*
 * Control protocol parsing and formatting. See include/helmsman/control.h.
 *
 * The parser takes an explicit length and never reads past it: the same code
 * is driven by a fuzz target, and a client that sends a half line must produce
 * a refusal, not a read of whatever follows in the buffer.
 */
#include "helmsman/compat.h"
#include "helmsman/control.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>

static const struct {
    const char *name;
    enum hs_ctl_verb verb;
    bool needs_arg;
} verbs[] = {
    { "list", HS_CTL_LIST, false },
    { "status", HS_CTL_STATUS, true },
    { "start", HS_CTL_START, true },
    { "stop", HS_CTL_STOP, true },
    { "restart", HS_CTL_RESTART, true },
    { "shutdown", HS_CTL_SHUTDOWN, false },
    { "version", HS_CTL_VERSION, false },
};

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
        if (!next_token(&p, end, &tok, &tok_len)) {
            if (verbs[i].needs_arg) {
                set_err(err, errcap, "command needs a unit name");
                return -EINVAL;
            }
            return 0;
        }
        if (!verbs[i].needs_arg) {
            set_err(err, errcap, "unexpected extra arguments");
            return -EINVAL;
        }
        if (tok_len >= sizeof(req->arg)) {
            set_err(err, errcap, "unit name too long");
            return -ENOSPC;
        }
        memcpy(req->arg, tok, tok_len);
        req->arg[tok_len] = '\0';
        /* Trailing junk after the single argument is a client bug we would
         * rather report than ignore. */
        if (next_token(&p, end, &tok, &tok_len)) {
            set_err(err, errcap, "unexpected extra arguments");
            return -EINVAL;
        }
        if (verbs[i].needs_arg && req->arg[0] == '\0')
            return -EINVAL;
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
