/*
 * The `list` answer, in as many lines as the table needs.
 *
 * It used to be one line, formatted into a 512-byte payload and cut off when
 * that filled up: a machine with twenty-two units got a list that stopped at
 * the thirteenth and looked complete, because nothing in the answer said "and
 * more". Every grep for a name then depended on where in the table it sat,
 * which is the sort of failure that sends a reader to the wrong file.
 *
 * The shape of the text is unchanged -- `name=state;name=state` -- it is only
 * allowed to continue on the next DATA line, always broken at a `;` and always
 * starting a line with a name. So `grep '(^\\|;)foo.service='` keeps working,
 * and so does anything that reads the whole answer as one string.
 */
#include "internal.h"

#include "helmsman/control.h"
#include "helmsman/log.h"
#include "helmsman/service.h"
#include "helmsman/supervise.h"

#include <stdio.h>
#include <string.h>

/* What a successful `load` owes the operator besides "loaded".
 *
 * Two things were invisible here: the warnings a unit produced (a repeated
 * single-value key is a WARN, and the last value silently wins), and a
 * dependency ring the link pass found (the log line is written once, and the
 * reply said only "loaded"). Both fit in the same line as the verdict, because
 * a control client prints it verbatim. */
void hs_ctl_format_load_reply(const struct hs_supervisor *sup,
                              const struct hs_diag_list *diags, char *buf,
                              size_t cap, const char *name)
{
    const char *cycle = hs_supervisor_cycle(sup);
    size_t warn = 0;
    size_t more = 0;
    size_t i;
    int n;

    n = snprintf(buf, cap, "loaded %s", name);
    if (n < 0 || (size_t)n >= cap)
        return;
    for (i = 0; i < diags->count; i++) {
        const struct hs_diag *d = &diags->items[i];

        if (d->severity != HS_DIAG_WARN)
            continue;
        if (warn++ > 0) {
            more++;
            continue;
        }
        n += snprintf(buf + n, cap - (size_t)n, " (warning: %s", d->message);
        if (d->hint[0] != '\0')
            n += snprintf(buf + n, cap - (size_t)n, " (%s)", d->hint);
        n += snprintf(buf + n, cap - (size_t)n, ")");
    }
    if (more > 0)
        n += snprintf(buf + n, cap - (size_t)n, " and %zu more warning(s)",
                      more);
    if (cycle[0] != '\0')
        (void)snprintf(buf + n, cap - (size_t)n,
                       " (dependency cycle: %s)", cycle);
}


const char *hs_ctl_state_word(const struct hs_service *svc)
{
    if (svc->rt.state == HS_SVC_STOPPED && hs_state_is_failed(&svc->rt))
        return "failed";
    return hs_unit_state_name(svc->cfg.kind, svc->rt.state);
}

/* One field value, quoted: whitespace inside a field would break the shape of
 * the line, and a quote inside a quote would need an escaping rule no reader
 * of this line implements. A space and a single quote keep both promises. */
static size_t quote_into(char *out, size_t cap, const char *text)
{
    size_t j = 0;
    const char *p;

    for (p = text; *p && j + 1 < cap; p++)
        if (*p == '"')
            out[j++] = '\'';
        else if (*p == '\n' || *p == '\t')
            out[j++] = ' ';
        else
            out[j++] = *p;
    out[j] = '\0';
    return j;
}

/* The one line `status` answers with for a single unit. A file system has no
 * pid and no restart count, so printing them as -1 and 0 says "not running"
 * in the words of a process -- which is the one thing a mount is not. Kept as
 * a function of the unit rather than of the connection so the two shapes can
 * be read side by side in a test. */
void hs_ctl_unit_line(const struct hs_service *svc, const char *install,
                      char *buf, size_t cap)
{
    size_t used;
    enum hs_wait wait = hs_service_wait(svc);
    char field[96] = "";
    char word[64];

    /* A unit that is stopped because it is waiting says nothing about why:
     * "stopped" is the same word whether the gate is unmet, a conflict is up,
     * or the previous generation is still going down. Appended only when there
     * is something to say, so every field before it keeps its position. */
    if (wait != HS_WAIT_NONE &&
        quote_into(word, sizeof(word), hs_service_wait_word(wait)) > 0)
        (void)snprintf(field, sizeof(field), " wait=\"%s\"", word);

    if (svc->cfg.kind == HS_UNIT_MOUNT) {
        (void)snprintf(buf, cap, "%s %s %s install=%s%s", svc->name,
                       hs_ctl_state_word(svc),
                       hs_mount_reason_name(svc->mount_reason),
                       install ? install : "unknown", field);
        return;
    }
    used = (size_t)snprintf(buf, cap,
                            "%s %s %s pid=%ld restarts=%u install=%s%s",
                            svc->name, hs_ctl_state_word(svc),
                            hs_stop_reason_name(svc->rt.reason), (long)svc->pid,
                            svc->rt.restarts, install ? install : "unknown",
                            field);
    /* Description= is the one line the unit file wrote for a human, and until
     * now nothing ever read it: the help text promised `status` would show it
     * and the line had no place for it. Appended, so every field before it
     * keeps its position. */
    if (svc->cfg.description && used < cap) {
        char desc[HS_SERVICE_NAME_MAX * 2];

        if (quote_into(desc, sizeof(desc), svc->cfg.description) > 0)
            (void)snprintf(buf + used, cap - used, " desc=\"%s\"", desc);
    }
}

/* One DATA line per chunk. `last` adds the trailing newline the single-line
 * answer used to end with, so a small table is byte-for-byte what it was. */
static int flush(struct hs_control *ctl, struct conn *c, unsigned long id,
                 char *reply, size_t cap, char *chunk, size_t *used, bool last)
{
    char esc[HS_CTL_LINE_MAX * 2];
    size_t n;

    /* A line that stops in the middle of the answer ends with the ";": the
     * rows on either side of a break must still read as one string, or a
     * consumer that joins the DATA lines gets "startedu09" where the answer
     * said "started;u09". */
    if (!last && (*used == 0 || chunk[*used - 1] != ';')) {
        chunk[(*used)++] = ';';
        chunk[*used] = '\0';
    }
    if (last) {
        chunk[(*used)++] = '\n';
        chunk[*used] = '\0';
    }
    if (hs_ctl_escape(esc, sizeof(esc), chunk, *used) == 0)
        return -1;
    n = hs_ctl_reply_data(reply, cap, id, esc);
    if (n <= 0)
        return -1;
    if (hs_ctl_conn_send(ctl, c, reply, (size_t)n) < 0)
        return -1;
    *used = 0;
    chunk[0] = '\0';
    return 0;
}

size_t hs_ctl_send_list(struct hs_control *ctl, struct conn *c, unsigned long id,
                        char *reply, size_t cap)
{
    /* Half the line budget: the escape above can double a chunk, and a chunk
     * that does not fit would drop units silently -- the defect this file is. */
    char chunk[HS_CTL_LINE_MAX / 2];
    size_t used = 0;
    size_t rows = 0;
    size_t i;

    chunk[0] = '\0';
    for (i = 0; i < hs_supervisor_service_count(ctl->sup); i++) {
        const struct hs_service *svc = hs_supervisor_service_at(ctl->sup, i);
        /* Sized from the name limit, not from a guess: a 63-character name
         * plus "=state" did not fit in 160 in the first draft of this file,
         * and a unit that did not fit was dropped in silence -- the same
         * defect this file exists to remove, one buffer smaller. */
        char item[HS_SERVICE_NAME_MAX + 16];
        int n;

        if (!svc)
            continue;
        n = snprintf(item, sizeof(item), "%s%s=%s", used ? ";" : "", svc->name,
                     hs_ctl_state_word(svc));
        if (n < 0 || (size_t)n >= sizeof(item)) {
            /* Cannot happen with the sizes above; if it ever does, a name in
             * the log beats a row that quietly vanished from the answer. */
            hs_log(HS_LOG_ERR, "list: %s does not fit a row", svc->name);
            continue;
        }
        if (used + (size_t)n + 3 > sizeof(chunk)) {
            if (flush(ctl, c, id, reply, cap, chunk, &used, false) != 0)
                return (size_t)-1;
            /* The new line starts with this unit, so no separator. */
            n = snprintf(item, sizeof(item), "%s=%s", svc->name,
                         hs_ctl_state_word(svc));
            if (n < 0 || (size_t)n >= sizeof(item))
                continue;
        }
        (void)memcpy(chunk + used, item, (size_t)n);
        used += (size_t)n;
        chunk[used] = '\0';
        rows++;
    }
    if (used > 0 && flush(ctl, c, id, reply, cap, chunk, &used, true) != 0)
        return (size_t)-1;
    return rows;
}

/* The word the count of a list answer ends with. An empty job table is not an
 * empty unit table: "none" means nothing is installed, "no jobs" means nothing
 * is owed -- and a machine that is idle is not a machine that is empty. */
const char *hs_ctl_list_done_word(bool jobs, size_t rows)
{
    if (jobs)
        return rows == 0 ? "no jobs" : "jobs listed";
    return rows == 0 ? "none" : "units listed";
}
