/*
 * What goes out on the event stream: one line per transition, and the words
 * each kind of unit publishes its state under.
 *
 * Split from test-supervise.c because it answers a different question: that
 * file is about the supervisor's bookkeeping (limits, idle, latch, timeouts)
 * without real children, while this one is the contract a subscriber reads --
 * the derived "failed", the mount's four words, and the reason the unit's kind
 * supplies (DESIGN 10.5). Both need the same three-line supervisor fixture,
 * and each test file keeps its own copy of it.
 */
#include "helmsman/compat.h"
#include "helmsman/event.h"
#include "helmsman/loop.h"
#include "helmsman/mount.h"
#include "helmsman/service.h"
#include "helmsman/supervise.h"
#include "helmsman/unit.h"

#include "supervisor-internal.h"

#include "framework/hs_test.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct fixture {
    struct hs_loop *loop;
    struct hs_supervisor *sup;
};

static bool fixture_open(struct fixture *f)
{
    f->loop = hs_loop_new();
    if (!f->loop)
        return false;
    if (hs_supervisor_new(f->loop, &f->sup) != 0) {
        hs_loop_destroy(f->loop);
        return false;
    }
    return true;
}

static void fixture_close(struct fixture *f)
{
    hs_supervisor_free(f->sup);
    hs_loop_destroy(f->loop);
}

struct recorder {
    int calls;
    char unit[HS_SERVICE_NAME_MAX];
    /* Every state word in the order it was published: the assertion that
     * matters for a stop is that "stopping" came between "started" and
     * "stopped", not merely that "stopped" arrived. */
    char history[8][16];
    char state[16];
    char reason[32];
    bool has_process;
    int exit_code;
    int term_signal;
};

static void record_event(void *user, const struct hs_event *ev)
{
    struct recorder *r = user;

    if (r->calls < (int)HS_ARRAY_LEN(r->history))
        (void)snprintf(r->history[r->calls], sizeof(r->history[0]), "%s",
                       ev->state);
    r->calls++;
    (void)snprintf(r->unit, sizeof(r->unit), "%s", ev->unit);
    (void)snprintf(r->state, sizeof(r->state), "%s", ev->state);
    (void)snprintf(r->reason, sizeof(r->reason), "%s", ev->reason);
    r->has_process = ev->has_process;
    r->exit_code = ev->exit_code;
    r->term_signal = ev->term_signal;
}

/*
 * One line per transition, and the derived "failed" word: a subscriber must
 * not have to know the stop-reason table to tell "it finished" from "it fell
 * over". Without a sink the same transitions must be silent (and not crash) --
 * the manager is expected to run with no control plane at all.
 */
static void test_events(void)
{
    struct fixture f;
    struct recorder r;
    struct hs_service *svc;

    (void)memset(&r, 0, sizeof(r));
    HS_REQUIRE(fixture_open(&f));
    hs_supervisor_set_event_sink(f.sup, record_event, &r);
    svc = hs_service_create(f.sup, "announced");
    HS_REQUIRE(svc != NULL);
    svc->cfg.type = HS_SVC_TYPE_INTERNAL;

    HS_EQ_I64(hs_supervisor_start(f.sup, svc), 0);
    HS_EQ_I64(r.calls, 1);
    HS_EQ_STR(r.unit, "announced");
    HS_EQ_STR(r.state, "started");
    /* It has never stopped, so there is no reason yet: "unknown", not a
     * lie dressed up as "normal". */
    HS_EQ_STR(r.reason, "unknown");
    /* A service has a process, so its exit code and signal mean something. */
    HS_CHECK(r.has_process);

    /* An internal service has no process, so the stop goes through STOPPING to
     * STOPPED in one call -- and a subscriber hears all three. The middle word
     * used to be missing: the transition happened and nobody was told, which is
     * the difference between "a stop was asked for and took a while" and "the
     * unit was stopped" that a client cannot reconstruct afterwards. */
    HS_EQ_I64(hs_supervisor_stop(f.sup, svc), 0);
    HS_EQ_I64(r.calls, 3);
    HS_EQ_STR(r.history[0], "started");
    HS_EQ_STR(r.history[1], "stopping");
    HS_EQ_STR(r.history[2], "stopped");
    HS_EQ_STR(r.state, "stopped");
    HS_EQ_STR(r.reason, "stop-requested");
    HS_EQ_I64(r.exit_code, -1);
    HS_EQ_I64(r.term_signal, 0);

    /* A start that never got as far as exec is a failure, and is told apart
     * from a stop by the word "failed" alone. */
    {
        struct hs_service *bad = hs_service_create(f.sup, "bad-exec");

        HS_REQUIRE(bad != NULL);
        bad->cfg.type = HS_SVC_TYPE_SIMPLE;
        /* Owned by the config (freed with it), so it cannot be a literal. */
        bad->cfg.exec_start = strdup("/nonexistent/helmsman-test-command");
        HS_REQUIRE(bad->cfg.exec_start != NULL);
        r.calls = 0;
        (void)hs_supervisor_start(f.sup, bad);
        HS_EQ_I64(r.calls, 1);
        HS_EQ_STR(r.unit, "bad-exec");
        HS_EQ_STR(r.state, "failed");
        HS_EQ_STR(r.reason, "exec-failed");
    }

    /* Sink removed: the same calls say nothing and touch nothing. */
    hs_supervisor_set_event_sink(f.sup, NULL, NULL);
    svc->rt.reason = HS_STOP_NORMAL;
    svc->rt.state = HS_SVC_STOPPED;
    HS_EQ_I64(hs_supervisor_start(f.sup, svc), 0);
    HS_EQ_I64(r.calls, 1); /* still 1: the "failed" event above */

    fixture_close(&f);
}

/* What a .mount unit says on the socket: the mount's words for the four
 * states, and the mount's reason. The transition table is untouched -- the
 * states are still the table's four -- but "mounted" is what a subscriber
 * reads (DESIGN 10.5), and a busy umount is not a fifth state. */
static void test_mount_words(void)
{
    struct fixture f;
    struct recorder r;
    struct hs_service *mnt;

    (void)memset(&r, 0, sizeof(r));
    HS_REQUIRE(fixture_open(&f));
    hs_supervisor_set_event_sink(f.sup, record_event, &r);
    mnt = hs_service_create(f.sup, "mnt-data");
    HS_REQUIRE(mnt != NULL);
    mnt->cfg.kind = HS_UNIT_MOUNT;

    mnt->rt.state = HS_SVC_STARTED;
    mnt->mount_reason = HS_MOUNT_ALREADY;
    hs_service_announce(mnt, hs_state_is_failed(&mnt->rt));
    HS_EQ_I64(r.calls, 1);
    HS_EQ_STR(r.state, "mounted");
    HS_EQ_STR(r.reason, "already");
    /* No process, so nothing is published that only a process could have. */
    HS_CHECK(!r.has_process);

    /* "Nothing to add" is `ok`, not a second `mounted`: the state word is
     * already the mount's, and a reason repeating it says nothing. */
    mnt->mount_reason = HS_MOUNT_OK;
    hs_service_announce(mnt, hs_state_is_failed(&mnt->rt));
    HS_EQ_STR(r.reason, "ok");

    mnt->rt.state = HS_SVC_STOPPED;
    mnt->rt.reason = HS_STOP_TERMREQUEST;
    mnt->mount_reason = HS_MOUNT_EBUSY;
    hs_service_announce(mnt, hs_state_is_failed(&mnt->rt));
    HS_EQ_STR(r.state, "unmounted");
    HS_EQ_STR(r.reason, "ebusy");

    /* It never came up: "failed" is the one word a subscriber must not have to
     * derive from the errno, and "eperm" says which step refused. */
    mnt->rt.reason = HS_STOP_STARTFAILED;
    mnt->mount_reason = HS_MOUNT_EPERM;
    hs_service_announce(mnt, hs_state_is_failed(&mnt->rt));
    HS_EQ_STR(r.state, "failed");
    HS_EQ_STR(r.reason, "eperm");

    fixture_close(&f);
}

/* The stop window is a service's word, not a mount's. A subscriber that reads
 * "unmounting" from a mount has been told the unit is on its way down in a word
 * that also carries "the reason from a moment ago" -- and a mount's reason is
 * the start's (`ok`), so the line says "unmounting (ok)" before anything has
 * been unmounted. This is the same assertion mount-unit.sh makes over the wire,
 * kept here because that script needs a mount namespace, and a machine without
 * one must not be able to pass the mutation by skipping. */
static void test_mount_stop_window(void)
{
    struct fixture f;
    struct recorder r;
    struct hs_service *mnt;

    (void)memset(&r, 0, sizeof(r));
    HS_REQUIRE(fixture_open(&f));
    hs_supervisor_set_event_sink(f.sup, record_event, &r);
    mnt = hs_service_create(f.sup, "mnt-window");
    HS_REQUIRE(mnt != NULL);
    mnt->cfg.kind = HS_UNIT_MOUNT;
    mnt->cfg.mount_where = hs_strdup("/nonexistent-helmsman-window");
    HS_REQUIRE(mnt->cfg.mount_where != NULL);

    mnt->rt.state = HS_SVC_STARTED;
    mnt->mount_reason = HS_MOUNT_OK;
    HS_EQ_I64(hs_supervisor_stop(f.sup, mnt), 0);

    /* Nothing is mounted at that path, so the unmount is a no-op and the one
     * event is the landing: `unmounted`. A second event before it is the guard
     * gone. */
    HS_EQ_I64(r.calls, 1);
    HS_EQ_STR(r.state, "unmounted");
    HS_CHECK(strcmp(r.history[0], "unmounting") != 0);

    fixture_close(&f);
}

int main(int argc, char **argv)
{
    static const struct hs_test_case cases[] = {
        { "events", test_events },
        { "mount-words", test_mount_words },
        { "mount-stop-window", test_mount_stop_window },
    };

    return hs_test_run(cases, HS_ARRAY_LEN(cases), argc, argv);
}
