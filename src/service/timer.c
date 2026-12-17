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
#include "helmsman/install.h"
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
#include <sys/random.h>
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

/* The record holds the mark itself -- decimal microseconds since the epoch --
 * rather than the file's mtime. The mtime is a second clock, kept by a second
 * mechanism, and a timer that fired under a moved clock must resume from the
 * same clock it fired under.
 *
 * The running mark (`cal_last_usec`) and this record are the same number at
 * every fire, and the record is only ever written at a fire. A failed write
 * therefore loses one deduplication -- the next manager may fire the same
 * instant again -- but can never move the mark backwards: nothing reads a
 * record over a mark that is already later. */
static bool stamp_read(const char *unit, uint64_t *usec)
{
    char path[320];
    char line[64];
    struct stat st;
    FILE *f;
    char *end = NULL;
    unsigned long long v;

    stamp_path(unit, path, sizeof(path));
    f = fopen(path, "r");
    if (f) {
        if (fgets(line, sizeof(line), f) != NULL) {
            errno = 0;
            v = strtoull(line, &end, 10);
            if (end != line && errno == 0 && v > 0) {
                (void)fclose(f);
                *usec = (uint64_t)v;
                return true;
            }
        }
        (void)fclose(f);
    }
    /* A stamp written before the record carried its own number: its mtime was
     * the mark, and it is still the best answer for that file. */
    if (stat(path, &st) != 0)
        return false;
    *usec = (uint64_t)st.st_mtim.tv_sec * 1000000u +
            (uint64_t)st.st_mtim.tv_nsec / 1000u;
    return *usec > 0;
}

static void stamp_write(const char *unit, uint64_t usec)
{
    char dir[256];
    char path[320];
    char tmp[340];
    int fd;
    int rc;

    (void)snprintf(dir, sizeof(dir), "%s/timers", state_root());
    mkdir_parents(dir);
    stamp_path(unit, path, sizeof(path));
    (void)snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) {
        hs_log(HS_LOG_WARN, "timer %s: cannot record the calendar mark: %s",
               unit, strerror(errno));
        return;
    }
    rc = dprintf(fd, "%llu\n", (unsigned long long)usec);
    if (rc < 0 || fsync(fd) != 0) {
        hs_log(HS_LOG_WARN, "timer %s: cannot write the calendar mark: %s",
               unit, strerror(errno));
        (void)close(fd);
        (void)unlink(tmp);
        return;
    }
    (void)close(fd);
    /* Rename is the commit: a crash leaves the old record or the new one. */
    if (rename(tmp, path) != 0) {
        hs_log(HS_LOG_WARN, "timer %s: cannot record the calendar mark: %s",
               unit, strerror(errno));
        (void)unlink(tmp);
    }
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

/* What this timer starts: Unit= if it was written, otherwise the service of
 * the same name. */
static void target_name(const struct hs_service *svc, char *buf, size_t cap)
{
    if (svc->cfg.unit && svc->cfg.unit[0]) {
        /* A bare name means the service of that name, the same rule every
         * other place that takes a unit name follows. */
        if (!hs_unit_name_normalize(svc->cfg.unit, buf, cap))
            (void)snprintf(buf, cap, "%s", svc->cfg.unit);
        return;
    }
    hs_timer_service_name(svc->name, buf, cap);
}

static struct hs_service *target_of(struct hs_service *svc)
{
    char name[HS_SERVICE_NAME_MAX];

    target_name(svc, name, sizeof(name));
    return hs_supervisor_find(svc->sup, name);
}

/* Does this timer start that unit? Asked the long way because Unit= breaks
 * the name mapping: the timer that watches `backup.service` may be called
 * anything at all. */
static bool starts(const struct hs_service *timer, const char *name)
{
    char target[HS_SERVICE_NAME_MAX];

    if (timer->cfg.kind != HS_UNIT_TIMER)
        return false;
    target_name(timer, target, sizeof(target));
    return strcmp(target, name) == 0;
}

/* The earliest candidate, or UINT64_MAX when there is none.
 *
 * A deadline that has already passed is not a candidate that expired, it is a
 * trigger that is owed: clamping it to now fires it on the next pass of the
 * loop. Both shapes that reach this are ordinary -- `OnBootSec=` whose instant
 * came before the timer was armed, and `OnActiveSec=0`, which is how "as soon
 * as it is active" is spelled. Dropping them made the first never run and the
 * second never arm at all, and nothing armed it later. */
static uint64_t consider(uint64_t best, uint64_t cand, uint64_t now)
{
    if (cand < now)
        cand = now;
    return cand < best ? cand : best;
}

/* Monotonic milliseconds never approach the top of the type, but a deadline
 * is arithmetic on configuration, and a wrapped deadline is a timer that fires
 * immediately and forever. Saturating costs one branch. */
static uint64_t sat_add(uint64_t a, uint64_t b)
{
    return a > UINT64_MAX - b ? UINT64_MAX : a + b;
}

/* A number in [0, bound]. Jitter does not need to be unpredictable, only
 * different on every boot and every machine: getrandom when the kernel has
 * it, the clock and the pid otherwise. GRND_NONBLOCK because this runs in
 * PID 1 during early boot: blocking on an uninitialised pool would stop the
 * whole manager, and a slightly predictable delay is not worth that. */
static uint64_t rand_up_to(uint64_t bound)
{
    uint64_t v;

    if (bound == 0)
        return 0;
    if (getrandom(&v, sizeof(v), GRND_NONBLOCK) != (ssize_t)sizeof(v))
        v = hs_clock_monotonic_msec() * 1103515245u + (uint64_t)getpid();
    return v % (bound + 1);
}

/*
 * The wake-up window. AccuracySec= pushes the deadline to the next multiple
 * of itself, so timers armed for the same window come due at the same
 * instant; the loop then serves all of them in one epoll_wait instead of
 * waking the machine once per timer. RandomizedDelaySec= scatters the result
 * inside a further delay, which is about a fleet of machines rather than one.
 *
 * Rounding up never makes a timer early, and a deadline that rounds to
 * exactly now fires now: the arithmetic stays monotonic.
 */
static uint64_t grain(const struct hs_service *svc, uint64_t due)
{
    uint64_t acc = svc->cfg.accuracy_ms;

    if (due == UINT64_MAX)
        return due;
    if (acc > 1) {
        /* Round up without `(due + acc - 1)`: that sum is the one place the
         * two numbers could overflow into a deadline in the past. */
        uint64_t over = due % acc;

        if (over != 0)
            due = sat_add(due, acc - over);
    }
    return due;
}

/* ------------------------------------------------------------------ *
 * OnCalendar= follows the wall clock.
 *
 * Every other trigger counts from a monotonic instant and cannot be moved by
 * stepping the clock; a calendar trigger must be moveable, because what it
 * promises is a wall-clock moment. So it is never converted once into a
 * monotonic deadline: the timer looks at the wall clock at least once a
 * second and asks the calendar again. `cal_last_usec` makes that safe -- the
 * search always starts strictly after it, so a clock stepped backwards cannot
 * hand out an instant that was already served, and every instant a forward
 * jump skipped is folded into the single fire that catches up.
 * ------------------------------------------------------------------ */

/* The last microsecond of the second `t` falls in. A calendar instant is
 * named to the second; the fraction is not a promise anyone writes, so a fire
 * consumes the whole second and the next search starts after it. Counting
 * skipped instants one at a time would spend a jump of years inside the loop
 * and still leave the mark behind. */
static uint64_t second_end(uint64_t t)
{
    return t / 1000000u * 1000000u + 999999u;
}

/* The longest a calendar trigger goes unwatched. This is also how long a
 * clock jump waits before it is noticed. */
#define HS_CAL_TICK_MS 1000u

static int64_t calendar_next_after(const struct hs_service_config *c,
                                   uint64_t after_usec)
{
    int64_t best = 0;
    size_t i;

    for (i = 0; i < c->on_calendar.len; i++) {
        struct hs_calendar cal;
        char err[HS_CAL_ERR_MAX];
        int64_t n;

        err[0] = '\0';
        if (hs_calendar_parse(c->on_calendar.items[i], &cal, err,
                              sizeof(err)) != 0)
            continue;
        n = hs_calendar_next(&cal, (int64_t)after_usec);
        if (n > 0 && (best == 0 || n < best))
            best = n;
    }
    return best;
}

/* Where the calendar stands, in wall-clock microseconds. Returns the instant
 * to fire at, or 0 when nothing is armed. */
static uint64_t calendar_step(struct hs_service *svc, uint64_t now_real)
{
    const struct hs_service_config *c = &svc->cfg;
    bool resumed = false;
    bool force = false;
    uint64_t point;
    int64_t nxt;

    if (c->on_calendar.len == 0)
        return 0;
    if (svc->cal_last_usec == 0) {
        uint64_t stamp;

        /* Activation is the one moment the record decides the starting mark.
         * Persistent= means "a trigger that came while no manager was
         * running still counts": the search starts from the stamp, and a
         * machine with no record at all counts as never having run it. Both
         * end in a fire now. Without Persistent= the search starts now,
         * which is what "only future triggers" means. */
        if (c->persistent) {
            if (stamp_read(svc->name, &stamp) && stamp > 0) {
                svc->cal_last_usec = stamp;
            } else {
                svc->cal_last_usec = now_real;
                force = true;
            }
            resumed = true;
        } else {
            svc->cal_last_usec = now_real;
        }
    }
    /* A clock stepped back leaves the mark in the future. Nothing fires --
     * those instants were served -- and the wait lasts until the wall clock
     * comes back to the mark. */
    nxt = calendar_next_after(c, svc->cal_last_usec);
    if (nxt <= 0) {
        svc->cal_fire_usec = 0;
        return 0;
    }
    if (force || (uint64_t)nxt <= now_real) {
        /* However many instants a jump skipped, they are one fire: the mark
         * moves to the end of the second now falls in, and the next search
         * asks for what comes after it. */
        if (resumed)
            hs_log(HS_LOG_NOTICE,
                   "timer %s: a calendar trigger was missed while this "
                   "manager was down, running now",
                   svc->name);
        svc->cal_last_usec = second_end(now_real);
        svc->cal_point_usec = svc->cal_last_usec;
        svc->cal_jitter_us = 0;
        svc->cal_fire_usec = now_real;
        return svc->cal_fire_usec;
    }
    point = (uint64_t)nxt;
    /* The draw belongs to the point, not to the arm: a supervision tick that
     * rolled a new one every second would walk the deadline forward. */
    if (svc->cal_point_usec != point) {
        svc->cal_point_usec = point;
        svc->cal_jitter_us = rand_up_to(c->randomized_delay_ms) * 1000u;
    }
    {
        uint64_t acc = (uint64_t)c->accuracy_ms * 1000u;
        uint64_t at = point;

        if (acc > 1 && at % acc != 0)
            at += acc - (at % acc);
        svc->cal_fire_usec = sat_add(at, svc->cal_jitter_us);
    }
    return svc->cal_fire_usec;
}

/* Is this unit up, on its way up, or on its way down? OnUnitInactiveSec=
 * means "after it became inactive", and none of these three is inactive: a
 * service that is running has not been inactive since it started. */
static bool active(const struct hs_service *svc)
{
    return svc->rt.state == HS_SVC_STARTING ||
           svc->rt.state == HS_SVC_STARTED ||
           svc->rt.state == HS_SVC_STOPPING;
}

/* The monotonic triggers only. OnCalendar= is not a monotonic deadline and
 * is planned by calendar_step(). */
static uint64_t next_due(struct hs_service *svc, uint64_t now)
{
    const struct hs_service_config *c = &svc->cfg;
    struct hs_service *target = target_of(svc);
    uint64_t best = UINT64_MAX;

    if (c->on_boot_ms != UINT64_MAX && !svc->timer_boot_done)
        best = consider(best, sat_add(svc->sup->boot_ms, c->on_boot_ms), now);
    if (c->on_active_ms != UINT64_MAX && !svc->timer_active_done)
        best = consider(best, sat_add(svc->active_since_ms, c->on_active_ms),
                        now);
    if (target && c->on_unit_active_ms != UINT64_MAX && target->started_ms != 0)
        best = consider(best,
                        sat_add(target->started_ms, c->on_unit_active_ms), now);
    if (target && c->on_unit_inactive_ms != UINT64_MAX && !active(target)) {
        /* Only while it is inactive. A service that has been running for an
         * hour has not been inactive for an hour: its old stopped_ms (or the
         * boot fallback) is in the past, so the arithmetic would happily
         * produce a deadline five seconds after boot and fire into a service
         * that never stopped. Nothing is armed here; hs_timer_notify() arms
         * this timer when the service really stops.
         *
         * A service that has never stopped since boot counts as having been
         * inactive at boot: `OnUnitInactiveSec=5min` alone has to fire five
         * minutes after the machine comes up, not wait for a first run that
         * nothing would ever ask for. */
        uint64_t base = target->stopped_ms ? target->stopped_ms
                                          : svc->sup->boot_ms;

        best = consider(best, sat_add(base, c->on_unit_inactive_ms), now);
    }
    return best;
}

static void on_timer_due(struct hs_loop *loop, void *user)
{
    struct hs_service *svc = user;
    struct hs_service *target;
    char name[HS_SERVICE_NAME_MAX];
    uint64_t now;
    uint64_t now_real;
    bool fired = false;

    (void)loop;
    if (svc->timer) {
        hs_loop_timer_del(svc->timer);
        svc->timer = NULL;
    }
    now = hs_clock_monotonic_msec();
    now_real = hs_clock_realtime_usec();
    /* A supervision tick reaches this callback too -- that is how a clock
     * jump is noticed. It is a fire only when something was really due. */
    if (svc->other_point_ms != 0 && svc->other_point_ms <= now) {
        svc->other_point_ms = 0;
        svc->other_due_ms = 0;
        fired = true;
    }
    if (svc->cal_fire_usec != 0 && now_real >= svc->cal_fire_usec) {
        /* Every instant this jump skipped folds into this one fire. */
        svc->cal_last_usec = second_end(now_real);
        svc->cal_fire_usec = 0;
        fired = true;
    }
    if (!fired) {
        hs_timer_arm(svc);
        return;
    }
    /* Each one-shot trigger is spent when *its own* deadline has passed, not
     * when this fire happens. A single fire may serve both (a shared
     * AccuracySec= window), but OnBootSec=10s and OnActiveSec=30s must not
     * cancel each other just because the first one fired. */
    if (svc->cfg.on_boot_ms != UINT64_MAX &&
        sat_add(svc->sup->boot_ms, svc->cfg.on_boot_ms) <= now)
        svc->timer_boot_done = true;
    if (svc->cfg.on_active_ms != UINT64_MAX &&
        sat_add(svc->active_since_ms, svc->cfg.on_active_ms) <= now)
        svc->timer_active_done = true;
    /* The record goes down before the service starts: if the start fails the
     * trigger was still consumed, and retrying it on every boot would turn a
     * broken unit into a reboot loop. */
    if (svc->cfg.persistent && svc->cfg.on_calendar.len > 0)
        stamp_write(svc->name, svc->cal_last_usec);

    target_name(svc, name, sizeof(name));
    target = hs_supervisor_find(svc->sup, name);
    if (!target) {
        /* A missing service is worth saying once per fire, but not worth
         * stopping the clock: a repeating timer whose service appears later
         * must still be armed when it does. */
        hs_log(HS_LOG_WARN, "timer %s: no %s to start", svc->name, name);
    } else {
        hs_log(HS_LOG_INFO, "timer %s: due, starting %s", svc->name, name);
        if (hs_supervisor_activate(svc->sup, target, HS_ACT_TIMER) != 0)
            hs_log(HS_LOG_WARN, "timer %s: %s did not start", svc->name, name);
    }
    hs_timer_arm(svc);
}

void hs_timer_arm(struct hs_service *svc)
{
    uint64_t now;
    uint64_t now_real;
    uint64_t due = 0;
    uint64_t other;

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
    other = next_due(svc, now);
    if (other == UINT64_MAX) {
        svc->other_point_ms = 0;
        svc->other_due_ms = 0;
    } else {
        /* The window is reapplied every arm -- AccuracySec= may have changed
         * -- but the draw belongs to the deadline, so a supervision tick
         * cannot walk it forward. */
        if (svc->other_point_ms != other) {
            svc->other_point_ms = other;
            svc->other_jitter_ms = rand_up_to(svc->cfg.randomized_delay_ms);
        }
        svc->other_due_ms =
            sat_add(grain(svc, other), svc->other_jitter_ms);
    }
    if (svc->other_due_ms != 0)
        due = svc->other_due_ms;
    {
        uint64_t fire = calendar_step(svc, now_real);

        if (fire != 0) {
            uint64_t at = fire > now_real
                              ? now + (fire - now_real) / 1000u + 1u
                              : now + 1u;

            if (due == 0 || at < due)
                due = at;
        }
    }
    if (due == 0) {
        svc->timer_due_ms = 0;
        return;
    }
    /* A calendar trigger is a wall-clock promise, so it is re-asked at least
     * once a second: that is how a step of the clock is noticed at all. */
    if (svc->cfg.on_calendar.len > 0 && due > sat_add(now, HS_CAL_TICK_MS))
        due = sat_add(now, HS_CAL_TICK_MS);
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
    svc->other_point_ms = 0;
    svc->other_due_ms = 0;
    /* The wall-clock mark goes too: a timer started again is a new activation
     * and takes its starting point from the record then, not from now. */
    svc->cal_last_usec = 0;
    svc->cal_point_usec = 0;
    svc->cal_fire_usec = 0;
    svc->cal_jitter_us = 0;
    (void)hs_state_apply(&svc->rt, HS_EV_STOPPED, NULL);
    hs_supervisor_report_state(svc);
    hs_supervisor_maybe_quit(svc->sup);
    return true;
}

/* A service started or stopped: any timer watching it may have a new answer. */
void hs_timer_notify(struct hs_service *svc)
{
    struct hs_supervisor *sup;
    size_t i;

    if (!svc || svc->sup->shutting_down)
        return;
    sup = svc->sup;
    for (i = 0; i < sup->count; i++) {
        struct hs_service *timer = sup->services[i];

        if (!starts(timer, svc->name))
            continue;
        if (timer->rt.state != HS_SVC_STARTED)
            continue;
        hs_timer_arm(timer);
    }
}
