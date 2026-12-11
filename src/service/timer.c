/*
 * Timer units: when a trigger comes due, the service of the same name starts.
 *
 * A timer owns exactly one loop timer. Every path that could change the next
 * trigger -- the timer unit starting or stopping, the service starting or
 * stopping -- recomputes it from scratch instead of patching a deadline. That
 * costs a few arithmetic operations per event and removes the class of bug
 * where a stale deadline fires on an idle unit.
 *
 * Time references, as in systemd:
 *   OnBootSec=         manager start
 *   OnActiveSec=       this timer unit was activated
 *   OnUnitActiveSec=   the service was last started
 *   OnUnitInactiveSec= the service was last stopped
 *   OnCalendar=        wall clock, converted to a monotonic deadline once
 *
 * The first two fire once. The calendar and the two unit-relative triggers
 * repeat: a timer that fires once and then goes quiet is a footgun, and the
 * repeating forms are the ones people write.
 */
#include "helmsman/compat.h"
#include "helmsman/calendar.h"
#include "helmsman/clock.h"
#include "helmsman/log.h"
#include "helmsman/loop.h"
#include "helmsman/service.h"
#include "helmsman/supervise.h"
#include "helmsman/unit.h"

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "supervisor-internal.h"

#define HS_TIMER_SUFFIX ".timer"
#define HS_TIMER_SERVICE_SUFFIX ".service"

/* Where the record of the last fire lives. The default is the FHS place for
 * a daemon's persistent state; the override exists so an integration test can
 * point it at a scratch directory and run as an ordinary user. */
#define HS_STATE_DEFAULT "/var/lib/helmsman"

static const char *state_root(void)
{
    const char *env = getenv("HELMSMAN_STATE_DIR");

    return (env && env[0]) ? env : HS_STATE_DEFAULT;
}

/* mkdir -p, best effort: a stamp that cannot be written costs the next boot
 * one catch-up run, which is the same as having no record at all. */
static void mkdir_parents(const char *path)
{
    char buf[256];
    size_t i;

    if (strlen(path) >= sizeof(buf))
        return;
    (void)snprintf(buf, sizeof(buf), "%s", path);
    for (i = 1; buf[i]; i++) {
        if (buf[i] != '/')
            continue;
        buf[i] = '\0';
        (void)mkdir(buf, 0755);
        buf[i] = '/';
    }
    (void)mkdir(buf, 0755);
}

/* Unit names carry no slash, so the name is safe as a file name component. */
static void stamp_path(const char *unit, char *buf, size_t cap)
{
    (void)snprintf(buf, cap, "%s/timers/stamp-%s", state_root(), unit);
}

/* The mtime of the stamp, as microseconds since the epoch. Returns false when
 * there is no record: the timer has never fired on this machine. */
static bool stamp_read(const char *unit, uint64_t *usec)
{
    char path[320];
    struct stat st;

    stamp_path(unit, path, sizeof(path));
    if (stat(path, &st) != 0)
        return false;
    *usec = (uint64_t)st.st_mtim.tv_sec * 1000000u +
            (uint64_t)st.st_mtim.tv_nsec / 1000u;
    return true;
}

static void stamp_write(const char *unit)
{
    char dir[256];
    char path[320];
    int fd;

    (void)snprintf(dir, sizeof(dir), "%s/timers", state_root());
    mkdir_parents(dir);
    stamp_path(unit, path, sizeof(path));
    fd = open(path, O_WRONLY | O_CREAT | O_CLOEXEC, 0644);
    if (fd < 0)
        return;
    (void)close(fd);
    (void)utimensat(AT_FDCWD, path, NULL, 0);
}

/* True when a calendar trigger has come and gone without firing: either there
 * is no record at all, or the moment after the last fire has already passed.
 * Asking from the last fire rather than from now is what separates "we are
 * late" from "we are merely between two triggers". */
static bool calendar_missed(struct hs_service *svc, uint64_t now_real_usec)
{
    uint64_t stamp = 0;
    bool known = stamp_read(svc->name, &stamp);
    size_t i;

    for (i = 0; i < svc->cfg.on_calendar.len; i++) {
        struct hs_calendar cal;
        char err[HS_CAL_ERR_MAX];
        int64_t nxt;

        err[0] = '\0';
        if (hs_calendar_parse(svc->cfg.on_calendar.items[i], &cal, err,
                              sizeof(err)) != 0)
            continue;
        if (!known)
            return true;
        nxt = hs_calendar_next(&cal, (int64_t)stamp);
        if (nxt > 0 && (uint64_t)nxt <= now_real_usec)
            return true;
    }
    return false;
}

/* foo.timer -> foo.service */
void hs_timer_service_name(const char *timer, char *buf, size_t cap)
{
    size_t len = strlen(timer);
    size_t suffix = strlen(HS_TIMER_SUFFIX);

    if (len > suffix && strcmp(timer + len - suffix, HS_TIMER_SUFFIX) == 0 &&
        len - suffix + strlen(HS_TIMER_SERVICE_SUFFIX) < cap) {
        (void)snprintf(buf, cap, "%.*s%s", (int)(len - suffix), timer,
                       HS_TIMER_SERVICE_SUFFIX);
        return;
    }
    (void)snprintf(buf, cap, "%s%s", timer, HS_TIMER_SERVICE_SUFFIX);
}

/* foo.service -> foo.timer */
void hs_timer_unit_name(const char *service, char *buf, size_t cap)
{
    size_t len = strlen(service);
    size_t suffix = strlen(HS_TIMER_SERVICE_SUFFIX);

    if (len > strlen(HS_TIMER_SUFFIX) &&
        strcmp(service + len - strlen(HS_TIMER_SUFFIX), HS_TIMER_SUFFIX) ==
            0) {
        (void)snprintf(buf, cap, "%s", service);
        return;
    }
    if (len > suffix &&
        strcmp(service + len - suffix, HS_TIMER_SERVICE_SUFFIX) == 0 &&
        len - suffix + strlen(HS_TIMER_SUFFIX) < cap) {
        (void)snprintf(buf, cap, "%.*s%s", (int)(len - suffix), service,
                       HS_TIMER_SUFFIX);
        return;
    }
    (void)snprintf(buf, cap, "%s%s", service, HS_TIMER_SUFFIX);
}

static struct hs_service *target_of(struct hs_service *svc)
{
    char name[HS_SERVICE_NAME_MAX];

    hs_timer_service_name(svc->name, name, sizeof(name));
    return hs_supervisor_find(svc->sup, name);
}

/* The earliest candidate strictly in the future, or UINT64_MAX. */
static uint64_t consider(uint64_t best, uint64_t cand, uint64_t now)
{
    if (cand > now && cand < best)
        return cand;
    return best;
}

static uint64_t calendar_due(const char *text, uint64_t now_mono,
                             uint64_t now_real_usec)
{
    struct hs_calendar cal;
    char err[HS_CAL_ERR_MAX];
    int64_t next;

    err[0] = '\0';
    if (hs_calendar_parse(text, &cal, err, sizeof(err)) != 0)
        return UINT64_MAX;
    next = hs_calendar_next(&cal, (int64_t)now_real_usec);
    if (next <= 0)
        return UINT64_MAX;
    /* Wall clock to monotonic once, here: the deadline must not move when the
     * clock is stepped while it is armed. */
    return now_mono + (uint64_t)((next - (int64_t)now_real_usec) / 1000) + 1;
}

static uint64_t next_due(struct hs_service *svc, uint64_t now,
                         uint64_t now_real_usec)
{
    const struct hs_service_config *c = &svc->cfg;
    struct hs_service *target = target_of(svc);
    uint64_t best = UINT64_MAX;
    size_t i;

    if (c->on_boot_ms != UINT64_MAX && !svc->timer_boot_done)
        best = consider(best, svc->sup->boot_ms + c->on_boot_ms, now);
    if (c->on_active_ms != UINT64_MAX && !svc->timer_active_done)
        best = consider(best, svc->active_since_ms + c->on_active_ms, now);
    if (target && c->on_unit_active_ms != UINT64_MAX && target->started_ms != 0)
        best = consider(best, target->started_ms + c->on_unit_active_ms, now);
    if (target && c->on_unit_inactive_ms != UINT64_MAX &&
        target->stopped_ms != 0)
        best = consider(best, target->stopped_ms + c->on_unit_inactive_ms, now);
    for (i = 0; i < c->on_calendar.len; i++)
        best = consider(best, calendar_due(c->on_calendar.items[i], now,
                                           now_real_usec),
                        now);
    return best;
}

static void on_timer_due(struct hs_loop *loop, void *user)
{
    struct hs_service *svc = user;
    struct hs_service *target;
    char name[HS_SERVICE_NAME_MAX];

    (void)loop;
    if (svc->timer) {
        hs_loop_timer_del(svc->timer);
        svc->timer = NULL;
    }
    /* The record goes down before the service starts: if the start fails the
     * trigger was still consumed, and retrying it on every boot would turn a
     * broken unit into a reboot loop. */
    if (svc->cfg.persistent && svc->cfg.on_calendar.len > 0)
        stamp_write(svc->name);
    /* Both one-shot triggers are spent by the first fire; the repeating ones
     * are recomputed below from a fresh reference point. */
    svc->timer_boot_done = true;
    svc->timer_active_done = true;

    hs_timer_service_name(svc->name, name, sizeof(name));
    target = hs_supervisor_find(svc->sup, name);
    if (!target) {
        hs_log(HS_LOG_WARN, "timer %s: no %s to start", svc->name, name);
        return;
    }
    hs_log(HS_LOG_INFO, "timer %s: due, starting %s", svc->name, name);
    if (hs_supervisor_start(svc->sup, target) != 0)
        hs_log(HS_LOG_WARN, "timer %s: %s did not start", svc->name, name);
    hs_timer_arm(svc);
}

void hs_timer_arm(struct hs_service *svc)
{
    uint64_t now;
    uint64_t now_real;
    uint64_t due;

    if (!svc || svc->cfg.kind != HS_UNIT_TIMER)
        return;
    if (svc->sup->shutting_down)
        return;
    now = hs_clock_monotonic_msec();
    now_real = hs_clock_realtime_usec();
    if (svc->active_since_ms == 0)
        svc->active_since_ms = now;
    if (svc->timer) {
        hs_loop_timer_del(svc->timer);
        svc->timer = NULL;
    }
    due = next_due(svc, now, now_real);
    if (svc->cfg.persistent && svc->cfg.on_calendar.len > 0 &&
        calendar_missed(svc, now_real)) {
        hs_log(HS_LOG_NOTICE,
               "timer %s: a calendar trigger was missed while this manager was "
               "down, running now",
               svc->name);
        due = now + 1;
    }
    if (due == UINT64_MAX) {
        svc->timer_due_ms = 0;
        return;
    }
    if (hs_loop_timer_add(svc->sup->loop, due, on_timer_due, svc,
                          &svc->timer) != 0) {
        svc->timer = NULL;
        svc->timer_due_ms = 0;
        return;
    }
    svc->timer_due_ms = due;
}

/* A timer unit stopped: nothing it armed may outlive it. Returns true when
 * this was a timer unit and the stop is complete, the way the socket path
 * reports "handled, no process to signal". */
bool hs_timer_unit_stop(struct hs_service *svc)
{
    if (!svc || svc->cfg.kind != HS_UNIT_TIMER)
        return false;
    if (svc->timer) {
        hs_loop_timer_del(svc->timer);
        svc->timer = NULL;
    }
    svc->timer_due_ms = 0;
    svc->active_since_ms = 0;
    svc->timer_boot_done = false;
    svc->timer_active_done = false;
    (void)hs_state_apply(&svc->rt, HS_EV_STOPPED, NULL);
    hs_supervisor_report_state(svc);
    hs_supervisor_maybe_quit(svc->sup);
    return true;
}

/* A service started or stopped: any timer watching it may have a new answer. */
void hs_timer_notify(struct hs_service *svc)
{
    struct hs_service *timer;
    char name[HS_SERVICE_NAME_MAX];

    if (!svc || svc->sup->shutting_down)
        return;
    hs_timer_unit_name(svc->name, name, sizeof(name));
    timer = hs_supervisor_find(svc->sup, name);
    if (!timer || timer->cfg.kind != HS_UNIT_TIMER)
        return;
    if (timer->rt.state != HS_SVC_STARTED)
        return;
    hs_timer_arm(timer);
}
