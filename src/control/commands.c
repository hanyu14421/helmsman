/*
 * What a command means.
 *
 * Kept apart from server.c so that neither file has to know everything: here
 * the union of verbs, the supervisor calls behind them and the formatting of
 * their answers; there the descriptor, the buffer and the loop.
 *
 * Every verb answers with exactly one DONE or FAILED, except `catlog` (DATA
 * lines first) and `shutdown` (answers, then tears the manager down).
 */
#include "helmsman/compat.h"
#include "helmsman/control.h"
#include "helmsman/install.h"
#include "helmsman/log.h"
#include "helmsman/mount.h"
#include "helmsman/service.h"
#include "helmsman/strerror.h"
#include "helmsman/supervise.h"
#include "helmsman/version.h"

#include "core/alloc.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "internal.h"
#include "service/supervisor-internal.h"

/* One decoded chunk per DATA line; 96 raw bytes is at most 384 escaped ones,
 * which leaves room for "DATA <id> " and the newline inside the line buffer. */
#define HS_CATLOG_CHUNK 96
/* What a client gets when it does not ask for a size: enough to see a crash,
 * not enough to fill a terminal. */
#define HS_CATLOG_DEFAULT 4096
/* The most anyone can ask for: one whole capture ring. Asking for more than
 * this is not an error, it is just a larger number than there is anything to
 * give -- the ring is the limit, and it is 32 KiB (DESIGN 9.3). */
#define HS_CATLOG_MAX 32768

/* Appends without ever writing past the end; returns false when full. */
static bool append(char *buf, size_t cap, size_t *used, const char *text)
{
    size_t n = strlen(text);

    if (*used + n + 1 > cap)
        return false;
    memcpy(buf + *used, text, n);
    *used += n;
    buf[*used] = '\0';
    return true;
}

static void format_env(struct hs_control *ctl, char *out, size_t cap)
{
    size_t used = 0;
    size_t i;
    size_t written = 0;

    out[0] = '\0';
    for (i = 0; i < hs_supervisor_env_count(ctl->sup); i++) {
        const char *entry = hs_supervisor_env_at(ctl->sup, i);
        char item[HS_ENV_NAME_MAX + HS_ENV_VALUE_MAX + 4];
        int n;

        if (!entry)
            continue;
        n = snprintf(item, sizeof(item), "%s%s", written ? ";" : "", entry);
        if (n < 0)
            break;
        if (!append(out, cap, &used, item))
            break;
        written++;
    }
    if (written == 0)
        (void)snprintf(out, cap, "none");
}

/*
 * `list-sockets`: one DATA line per listening address, `<address> <unit>
 * <service> <mode> <owner> <state>`. Streamed rather than packed into one
 * reply because a unit may hold eight addresses of sixty-four characters, and
 * because `systemctl list-sockets` shows one address per line for the same
 * reason: that is how an operator asks "is *:22 there and who does it start?".
 *
 * Returns the number of lines sent, or (size_t)-1 when the connection went
 * away mid-answer -- every further send would be a use-after-free.
 */
static size_t send_list_sockets(struct hs_control *ctl, struct conn *c,
                                unsigned long id, char *reply, size_t cap)
{
    size_t rows = 0;
    /* -1: nothing to send, the caller only has to write DONE. */
    int failed = 0;
    size_t i;

    for (i = 0; i < hs_supervisor_service_count(ctl->sup) && !failed; i++) {
        const struct hs_service *svc = hs_supervisor_service_at(ctl->sup, i);
        const struct hs_strvec *vecs[2];
        char target[HS_SERVICE_NAME_MAX];
        size_t v;
        size_t a;

        if (!svc || svc->cfg.kind != HS_UNIT_SOCKET)
            continue;
        hs_socket_target_name(svc, target, sizeof(target));
        vecs[0] = &svc->cfg.listen_stream;
        vecs[1] = &svc->cfg.listen_datagram;
        for (v = 0; v < 2 && !failed; v++) {
            for (a = 0; a < vecs[v]->len && !failed; a++) {
                char line[HS_CTL_LINE_MAX];
                char esc[HS_CTL_LINE_MAX * 2];
                /* The newline is part of the line: a DATA chunk carries bytes
                 * to stdout as they are, and the client adds nothing. */
                int n = snprintf(line, sizeof(line),
                                 "%s\t%s\t%s\t0%o\t%s:%s\t%s\n",
                                 vecs[v]->items[a], svc->name, target,
                                 svc->cfg.socket_mode,
                                 svc->cfg.socket_user ? svc->cfg.socket_user
                                                      : "-",
                                 svc->cfg.socket_group ? svc->cfg.socket_group
                                                       : "-",
                                 hs_ctl_state_word(svc));

                if (n < 0 || (size_t)n >= sizeof(line))
                    continue; /* one address too long to print, not the rest */
                if (hs_ctl_escape(esc, sizeof(esc), line, (size_t)n) == 0)
                    continue;
                n = hs_ctl_reply_data(reply, cap, id, esc);
                if (n <= 0)
                    continue;
                if (hs_ctl_conn_send(ctl, c, reply, (size_t)n) < 0)
                    failed = 1;
                else
                    rows++;
            }
        }
    }
    return failed ? (size_t)-1 : rows;
}

/* The words a start that did not take deserves, in one place: a .mount start
 * answers long after the request was read, and the held reply must describe the
 * same failure the same way the immediate one would. True when the unit is up. */
bool hs_ctl_start_ok(const struct hs_service *svc, int rc, char *why,
                     size_t whycap)
{
    if (rc == -EAGAIN) {
        /* The three waits have different fixes: a dependency is a unit that
         * has to come up, a conflict is a unit that has to go down, and a stop
         * in front of this start is a stop that has to finish. Saying the
         * first for any of them sends the reader to the wrong file. */
        enum hs_wait wait = hs_service_wait(svc);

        if (wait == HS_WAIT_NONE)
            wait = HS_WAIT_DEPS; /* the gate is the only other park */
        (void)snprintf(why, whycap, "%s", hs_service_wait_word(wait));
        return false;
    }
    /* Queued behind a stop: the request is kept (start_pending) and will run
     * when the stop settles, but this client has not started anything yet, and
     * saying "ok" for it was a promise made on someone else's behalf -- the
     * queued start can still fail on its own gate, and then the answer "ok"
     * was already given. The word says what is happening; the exit status says
     * the request is not done. Holding the reply until the queued start lands
     * is the job layer's second half, not this function's. */
    if (rc == -EBUSY && svc->start_pending) {
        (void)snprintf(why, whycap, "%s", hs_service_wait_word(HS_WAIT_STOP));
        return false;
    }
    /* "A requirement did not come up" and "this unit did not come up" are
     * different facts, and only the first is the dependencies' fault. Saying
     * the first in the second's words sends the reader to the wrong file: a
     * mount that mount(2) refused came back as "dependency failed". */
    if (svc->rt.reason == HS_STOP_DEPFAILED) {
        (void)snprintf(why, whycap, "dependency failed");
        return false;
    }
    if (hs_state_is_failed(&svc->rt)) {
        /* The unit's own word, the one `status` prints: mount(2)'s errno for a
         * .mount, the stop reason for a process. One word for one fact. */
        const char *word = svc->cfg.kind == HS_UNIT_MOUNT
                               ? hs_mount_reason_name(svc->mount_reason)
                               : hs_stop_reason_name(svc->rt.reason);

        (void)snprintf(why, whycap, "%s", word);
        return false;
    }
    if (rc < 0 && rc != -EBUSY) {
        (void)hs_strerror(-rc, why, whycap);
        return false;
    }
    return true;
}

/* 0 = the unit is up, -EINPROGRESS = the answer is still coming, <0 = it never
 * will be. On a negative return `why` holds the reason. */
int hs_ctl_do_start(struct hs_control *ctl, const char *name, char *why,
                    size_t whycap)
{
    struct hs_service *svc = hs_supervisor_find(ctl->sup, name);
    size_t added;
    int rc;

    /* Read the disk before answering: a name this manager has not read is not
     * the same as a name that is not there (DESIGN 7.5). */
    if (!svc)
        svc = hs_supervisor_pull_in(ctl->sup, &ctl->dirs, name);
    /* And then read what it names, whether or not this manager had already read
     * it. This used to happen only for a name that was not loaded yet, which
     * made the whole rule apply once, at the worst possible moment: `app` is
     * loaded at boot with Gate=database.service, database.service is
     * installed an hour later, and `ctl start app` then failed on a dependency
     * that is sitting on disk because the closure had already been "done". */
    added = hs_supervisor_pull_in_refs(ctl->sup, &ctl->dirs);
    if (added > 0) {
        /* New units are new edges: without this the requirement stays a
         * "missing" verdict from boot and the start is refused anyway. */
        (void)hs_supervisor_link_deps(ctl->sup);
        hs_deps_notify(ctl->sup);
    }
    if (!svc)
        svc = hs_supervisor_find(ctl->sup, name);
    if (!svc) {
        (void)snprintf(why, whycap, "no such unit");
        return -ENOENT;
    }
    rc = hs_supervisor_start_with_deps(ctl->sup, svc);
    if (rc == -EINPROGRESS)
        return -EINPROGRESS;
    /* Queued behind a stop. The request exists and will run by itself when the
     * generation in front of it is gone -- but nothing has been attempted yet,
     * so there is no answer to give. Holding the connection is what makes
     * `start` mean "it is up" instead of "somebody wrote it down": the reply
     * arrives from hs_ctl_on_state_word() when the queued start lands, fails,
     * or is cancelled by a stop that came after it. */
    if (rc == -EBUSY && svc->start_pending)
        return -EINPROGRESS;
    if (!hs_ctl_start_ok(svc, rc, why, whycap))
        return rc < 0 ? rc : -EPERM;
    return 0;
}

void hs_ctl_handle(struct hs_control *ctl, struct conn *c, const char *line,
                   size_t len)
{
    struct hs_ctl_request req;
    char err[96];
    char reply[HS_CTL_LINE_MAX];
    char payload[HS_CTL_LINE_MAX];
    int n = 0;
    int rc;

    rc = hs_ctl_parse(line, len, &req, err, sizeof(err));
    if (rc < 0) {
        n = hs_ctl_reply_failed(reply, sizeof(reply), 0, err);
        if (n > 0)
            (void)hs_ctl_conn_send(ctl, c, reply, (size_t)n);
        return;
    }

    if (req.verb == HS_CTL_HELLO) {
        if (req.id != HS_CTL_PROTOCOL) {
            n = hs_ctl_reply_failed(reply, sizeof(reply), 0,
                                    "unsupported protocol version");
        } else {
            n = hs_ctl_reply_hello(reply, sizeof(reply));
        }
        if (n > 0)
            (void)hs_ctl_conn_send(ctl, c, reply, (size_t)n);
        return;
    }

    switch (req.verb) {
    case HS_CTL_LIST: {
        size_t rows = hs_ctl_send_list(ctl, c, req.id, reply, sizeof(reply));

        if (rows == (size_t)-1)
            return; /* the connection is gone, nothing left to answer */
        /* The answer itself went out as DATA; this line is the count, and a
         * client that streamed it prints it to stderr beside the names. */
        n = hs_ctl_reply_done(reply, sizeof(reply), req.id,
                              rows == 0 ? "none" : "units listed");
        break;
    }
    case HS_CTL_STATUS: {
        struct hs_service *svc;

        /*
         * No unit named: the machine. The word is computed, not stored --
         * `maintenance` when the early boot did not finish (a machine without
         * /proc is being repaired, not running), `degraded` when the boot is
         * fine but something failed to start, `running` otherwise.
         */
        if (req.arg[0] == '\0') {
            struct hs_supervisor_counts counts = { 0, 0, 0 };
            const char *word;

            hs_supervisor_counts(ctl->sup, &counts);
            if (ctl->boot_ran && ctl->boot_failure[0] != '\0')
                word = "maintenance";
            else if (counts.failed > 0)
                word = "degraded";
            else
                word = "running";
            (void)snprintf(payload, sizeof(payload),
                           "%s units=%zu started=%zu failed=%zu boot=%s", word,
                           counts.total, counts.started, counts.failed,
                           !ctl->boot_ran ? "dev"
                                          : (ctl->boot_failure[0] != '\0'
                                                 ? ctl->boot_failure
                                                 : "ok"));
            n = hs_ctl_reply_done(reply, sizeof(reply), req.id, payload);
            break;
        }
        svc = hs_supervisor_find(ctl->sup, req.arg);
        if (!svc) {
            n = hs_ctl_reply_failed(reply, sizeof(reply), req.id, "no such unit");
            break;
        }
        char install[16];

        hs_unit_install_state(&ctl->dirs, svc->name, install, sizeof(install));
        /* For a .mount the question "why is it not up" is answered by an
         * errno from mount(2), not by the way a process ended -- which is why
         * the line for one carries a reason and no process fields at all. */
        hs_ctl_unit_line(svc, install, payload, sizeof(payload));
        n = hs_ctl_reply_done(reply, sizeof(reply), req.id, payload);
        break;
    }
    case HS_CTL_LIST_SOCKETS: {
        size_t rows = send_list_sockets(ctl, c, req.id, reply, sizeof(reply));

        if (rows == (size_t)-1)
            return; /* the connection is gone, nothing left to answer */
        (void)snprintf(payload, sizeof(payload), "%zu address%s", rows,
                       rows == 1 ? "" : "es");
        n = hs_ctl_reply_done(reply, sizeof(reply), req.id, payload);
        break;
    }
    case HS_CTL_START: {
        int src;

        src = hs_ctl_do_start(ctl, req.arg, payload, sizeof(payload));

        if (src == -EINPROGRESS) {
            /* Either the kernel call is in a child -- hold the connection and
             * answer from the settle callback -- or the request was queued
             * behind a stop, and is answered from the unit's words. Which one
             * it is has to be recorded now: by the time the answer exists,
             * start_pending is gone either way. */
            struct hs_service *held = hs_supervisor_find(ctl->sup, req.arg);

            if (!hs_ctl_wait_hold(ctl, c, req.id, req.arg, HS_CTL_WAIT_START,
                                  held && held->start_pending))
                n = hs_ctl_reply_failed(reply, sizeof(reply), req.id,
                                        "too many waits in flight");
            break;
        }
        if (src != 0 && src != -EINPROGRESS) {
            /* "dependency failed" is the honest verdict and a useless one: the
             * operator needs the ring, and the ring is already spelled. */
            struct hs_service *svc = hs_supervisor_find(ctl->sup, req.arg);
            const char *cycle = hs_supervisor_cycle(ctl->sup);
            size_t used = strlen(payload);

            if (svc && svc->dep_missing && cycle[0] != '\0' &&
                used < sizeof(payload))
                (void)snprintf(payload + used, sizeof(payload) - used,
                               " (dependency cycle: %s)", cycle);
        }
        n = src == 0
                ? hs_ctl_reply_done(reply, sizeof(reply), req.id, "ok")
                : hs_ctl_reply_failed(reply, sizeof(reply), req.id, payload);
        break;
    }
    case HS_CTL_STOP:
    case HS_CTL_RESTART: {
        struct hs_service *svc = hs_supervisor_find(ctl->sup, req.arg);
        int src;

        if (!svc) {
            n = hs_ctl_reply_failed(reply, sizeof(reply), req.id, "no such unit");
            break;
        }
        src = hs_supervisor_stop(ctl->sup, svc);
        if (src == -EINPROGRESS) {
            enum hs_ctl_wait_want want = req.verb == HS_CTL_RESTART
                                             ? HS_CTL_WAIT_RESTART
                                             : HS_CTL_WAIT_STOP;

            if (!hs_ctl_wait_hold(ctl, c, req.id, req.arg, want, false))
                n = hs_ctl_reply_failed(reply, sizeof(reply), req.id,
                                        "too many waits in flight");
            break;
        }
        if (req.verb == HS_CTL_RESTART) {
            int drc = hs_ctl_do_start(ctl, req.arg, payload, sizeof(payload));

            if (drc == -EINPROGRESS) {
                if (!hs_ctl_wait_hold(ctl, c, req.id, req.arg,
                                      HS_CTL_WAIT_START,
                                      svc->start_pending))
                    n = hs_ctl_reply_failed(reply, sizeof(reply), req.id,
                                            "too many waits in flight");
                break;
            }
            if (drc != 0) {
                n = hs_ctl_reply_failed(reply, sizeof(reply), req.id, payload);
                break;
            }
        }
        n = hs_ctl_reply_done(reply, sizeof(reply), req.id, "ok");
        break;
    }
    case HS_CTL_SIGNAL: {
        struct hs_service *svc = hs_supervisor_find(ctl->sup, req.arg);
        int sig = hs_ctl_signal_number(req.rest);
        int src;

        if (!svc) {
            n = hs_ctl_reply_failed(reply, sizeof(reply), req.id, "no such unit");
            break;
        }
        if (sig == 0) {
            n = hs_ctl_reply_failed(reply, sizeof(reply), req.id,
                                    "unknown signal");
            break;
        }
        src = hs_supervisor_signal(ctl->sup, svc, sig);
        if (src == -ESRCH) {
            n = hs_ctl_reply_failed(reply, sizeof(reply), req.id,
                                    "not running");
            break;
        }
        if (src < 0) {
            (void)hs_strerror(-src, payload, sizeof(payload));
            n = hs_ctl_reply_failed(reply, sizeof(reply), req.id, payload);
            break;
        }
        (void)snprintf(payload, sizeof(payload), "%s signal %d", svc->name, sig);
        n = hs_ctl_reply_done(reply, sizeof(reply), req.id, payload);
        break;
    }
    case HS_CTL_SETENV: {
        int src = hs_supervisor_setenv(ctl->sup, req.rest);

        if (src < 0) {
            (void)hs_strerror(-src, payload, sizeof(payload));
            n = hs_ctl_reply_failed(reply, sizeof(reply), req.id, payload);
            break;
        }
        n = hs_ctl_reply_done(reply, sizeof(reply), req.id, "ok");
        break;
    }
    case HS_CTL_UNSETENV: {
        int src = hs_supervisor_unsetenv(ctl->sup, req.arg);

        if (src < 0) {
            (void)hs_strerror(-src, payload, sizeof(payload));
            n = hs_ctl_reply_failed(reply, sizeof(reply), req.id, payload);
            break;
        }
        n = hs_ctl_reply_done(reply, sizeof(reply), req.id, "ok");
        break;
    }
    case HS_CTL_ENV:
        format_env(ctl, payload, sizeof(payload));
        n = hs_ctl_reply_done(reply, sizeof(reply), req.id, payload);
        break;
    case HS_CTL_LOAD: {
        struct hs_diag_list diags;
        char name[HS_SERVICE_NAME_MAX];

        hs_diag_init(&diags);
        if (hs_supervisor_load_file(ctl->sup, req.arg, &diags, payload,
                                    sizeof(payload)) != 0) {
            n = hs_ctl_reply_failed(reply, sizeof(reply), req.id, payload);
            break;
        }
        /* The file may name neighbours the manager has never seen; a name in a
         * file the operator just loaded is still worth a read. */
        (void)hs_supervisor_pull_in_refs(ctl->sup, &ctl->dirs);
        hs_unit_name_from_path(req.arg, name, sizeof(name));
        hs_ctl_format_load_reply(ctl->sup, &diags, payload,
                                 sizeof(payload), name);
        n = hs_ctl_reply_done(reply, sizeof(reply), req.id, payload);
        break;
    }
    case HS_CTL_UNLOAD: {
        int src = hs_supervisor_unload(ctl->sup, req.arg, payload,
                                       sizeof(payload));

        if (src < 0) {
            n = hs_ctl_reply_failed(reply, sizeof(reply), req.id, payload);
            break;
        }
        n = hs_ctl_reply_done(reply, sizeof(reply), req.id, "ok");
        break;
    }
    case HS_CTL_ENABLE: {
        struct hs_service *svc = hs_supervisor_find(ctl->sup, req.arg);
        int src;

        if (!svc) {
            /* Enable reads WantedBy= from the unit, so the unit has to be
             * loaded: a name we do not know is not an install request we can
             * fulfil half way. */
            n = hs_ctl_reply_failed(reply, sizeof(reply), req.id,
                                    "no such unit (load it first)");
            break;
        }
        src = hs_unit_enable(&ctl->dirs, svc->name, &svc->cfg.wanted_by, payload,
                             sizeof(payload));
        n = src == 0 ? hs_ctl_reply_done(reply, sizeof(reply), req.id, payload)
                     : hs_ctl_reply_failed(reply, sizeof(reply), req.id, payload);
        break;
    }
    case HS_CTL_DISABLE:
    case HS_CTL_MASK:
    case HS_CTL_UNMASK: {
        int src;

        if (req.verb == HS_CTL_DISABLE)
            src = hs_unit_disable(&ctl->dirs, req.arg, payload, sizeof(payload));
        else if (req.verb == HS_CTL_MASK)
            src = hs_unit_mask(&ctl->dirs, req.arg, payload, sizeof(payload));
        else
            src = hs_unit_unmask(&ctl->dirs, req.arg, payload, sizeof(payload));
        n = src == 0 ? hs_ctl_reply_done(reply, sizeof(reply), req.id, payload)
                     : hs_ctl_reply_failed(reply, sizeof(reply), req.id, payload);
        break;
    }
    case HS_CTL_RELOAD: {
        char summary[192] = "";

        if (req.arg[0] != '\0') {
            struct hs_service *svc = hs_supervisor_find(ctl->sup, req.arg);
            char whybuf[160];
            int rrc;

            if (!svc) {
                n = hs_ctl_reply_failed(reply, sizeof(reply), req.id,
                                        "no such unit");
                break;
            }
            rrc = hs_supervisor_reload_unit(ctl->sup, svc);
            if (rrc != 0) {
                const char *why =
                    rrc == -EOPNOTSUPP ? "no RunReload="
                    : rrc == -EBUSY    ? "not running"
                    : rrc == -EALREADY ? "already reloading"
                                       : hs_strerror(-rrc, whybuf,
                                                     sizeof(whybuf));
                n = hs_ctl_reply_failed(reply, sizeof(reply), req.id, why);
                break;
            }
            n = hs_ctl_reply_done(reply, sizeof(reply), req.id, "ok");
            break;
        }
        /* A rescan that could not happen is not a rescan that found nothing:
         * answering "ok" over an unreadable unit directory told the operator
         * the tree had been read. */
        if (hs_supervisor_reload_dirs(ctl->sup, &ctl->dirs, summary,
                                      sizeof(summary)) != 0) {
            n = hs_ctl_reply_failed(reply, sizeof(reply), req.id,
                                    summary[0] ? summary : "reload failed");
            break;
        }
        n = hs_ctl_reply_done(reply, sizeof(reply), req.id, summary);
        break;
    }
    case HS_CTL_CATLOG: {
        struct hs_service *svc = hs_supervisor_find(ctl->sup, req.arg);
        char raw[HS_CATLOG_MAX + 1];
        char esc[HS_CTL_LINE_MAX];
        char dline[HS_CTL_LINE_MAX];
        char summary[128];
        uint64_t dropped = 0;
        size_t limit;
        unsigned long want = HS_CATLOG_DEFAULT;
        size_t got;
        size_t off;

        if (!svc) {
            n = hs_ctl_reply_failed(reply, sizeof(reply), req.id, "no such unit");
            break;
        }
        if (req.rest[0] != '\0') {
            char *endp = NULL;
            unsigned long asked = strtoul(req.rest, &endp, 10);

            if (!endp || *endp != '\0' || asked == 0) {
                n = hs_ctl_reply_failed(reply, sizeof(reply), req.id,
                                        "byte count must be a positive number");
                break;
            }
            /* Bigger is allowed, up to one ring; the answer is streamed, so
             * a large one does not have to fit in the queue at once. */
            want = asked > HS_CATLOG_MAX ? HS_CATLOG_MAX : asked;
        }
        /* One spare byte: the tail is always terminated, so asking for N bytes
         * has to give the ring N + 1 to write one of them as the terminator. */
        limit = want + 1 <= sizeof(raw) ? want + 1 : sizeof(raw);
        got = hs_supervisor_catlog(ctl->sup, svc->name, raw, limit, &dropped);
        /* Always at least one DATA line, even an empty one: it is how the
         * client knows this answer is a stream and that its tail summary is
         * not the log itself. */
        if (got == 0) {
            int rc2 = hs_ctl_reply_data(dline, sizeof(dline), req.id, "");

            /* A failed send has already dropped the connection: from here on
             * `c` is gone and every further send would be a use-after-free. */
            if (rc2 > 0 && hs_ctl_conn_send(ctl, c, dline, (size_t)rc2) < 0)
                return;
        }
        for (off = 0; off < got; off += HS_CATLOG_CHUNK) {
            size_t take = got - off < HS_CATLOG_CHUNK ? got - off : HS_CATLOG_CHUNK;
            int rc2;

            if (hs_ctl_escape(esc, sizeof(esc), raw + off, take) == 0)
                break;
            rc2 = hs_ctl_reply_data(dline, sizeof(dline), req.id, esc);
            if (rc2 <= 0)
                break;
            if (hs_ctl_conn_send(ctl, c, dline, (size_t)rc2) < 0)
                return;
        }
        (void)snprintf(summary, sizeof(summary), "%zu bytes, %llu dropped", got,
                       (unsigned long long)dropped);
        n = hs_ctl_reply_done(reply, sizeof(reply), req.id, summary);
        break;
    }
    case HS_CTL_VERSION:
        (void)snprintf(payload, sizeof(payload), "helmsman %s protocol %u",
                       HS_VERSION, HS_CTL_PROTOCOL);
        n = hs_ctl_reply_done(reply, sizeof(reply), req.id, payload);
        break;
    case HS_CTL_SUBSCRIBE:
        /* From here on this connection also receives EVENT lines. The DONE
         * below is queued in the same buffer, so a transition that happens
         * while the client is still reading it lands after it. */
        hs_ctl_conn_subscribe(ctl, c);
        n = hs_ctl_reply_done(reply, sizeof(reply), req.id, "subscribed");
        break;
    case HS_CTL_UNSUBSCRIBE:
        hs_ctl_conn_unsubscribe(ctl, c);
        n = hs_ctl_reply_done(reply, sizeof(reply), req.id, "unsubscribed");
        break;
    case HS_CTL_SHUTDOWN:
    case HS_CTL_POWEROFF:
    case HS_CTL_REBOOT:
    case HS_CTL_HALT: {
        char say[32] = "";

        if (req.verb == HS_CTL_SHUTDOWN) {
            /* No power state: the services stop and the manager is done. What
             * the machine does then is the program's business, not a verb's. */
            (void)snprintf(say, sizeof(say), "shutting down");
        } else {
            enum hs_final_action action = req.verb == HS_CTL_POWEROFF
                                              ? HS_FINAL_POWEROFF
                                          : req.verb == HS_CTL_REBOOT
                                              ? HS_FINAL_REBOOT
                                              : HS_FINAL_HALT;

            /* The first verb wins, and this one says so out loud when it
             * loses: a client that asked for a reboot and watched the machine
             * power off deserves the line that explains it. */
            if (ctl->final_p) {
                if (hs_final_latch(ctl->final_p, action, "the control socket") ==
                    HS_FINAL_IGNORED)
                    hs_log(HS_LOG_NOTICE,
                           "shutdown: already %s (asked by %s), ignoring %s "
                           "from the control socket",
                           hs_final_verb(ctl->final_p->action),
                           ctl->final_p->by, hs_final_verb(action));
                action = ctl->final_p->action;
            }
            (void)snprintf(say, sizeof(say), "%s", hs_final_gerund(action));
        }
        n = hs_ctl_reply_done(reply, sizeof(reply), req.id, say);
        if (n > 0)
            (void)hs_ctl_conn_send(ctl, c, reply, (size_t)n);
        /* The loop stops as soon as the services do, so this is the last
         * chance to get the answer onto the wire. */
        hs_ctl_flush_all(ctl);
        hs_supervisor_set_quit_when_idle(ctl->sup, true);
        hs_supervisor_shutdown(ctl->sup);
        return;
    }
    case HS_CTL_HELLO:
    case HS_CTL_UNKNOWN:
        n = hs_ctl_reply_failed(reply, sizeof(reply), req.id, "unknown command");
        break;
    }
    if (n > 0)
        (void)hs_ctl_conn_send(ctl, c, reply, (size_t)n);
}
