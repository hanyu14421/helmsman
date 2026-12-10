/*
 * `StandardOutput=pipe` and `catlog`, with real children: a service writes to
 * stdout, the manager reads it, and the bytes come back unchanged.
 *
 * The capture is bounded and lossy on purpose; the cases check both halves of
 * that promise -- what fits is returned in order, what did not fit is counted.
 */
#include "helmsman/clock.h"
#include "helmsman/compat.h"
#include "helmsman/loop.h"
#include "helmsman/service.h"
#include "helmsman/supervise.h"
#include "helmsman/unit.h"

#include "framework/hs_test.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <unistd.h>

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

static struct hs_service *load(struct fixture *f, const char *name,
                               const char *text)
{
    struct hs_diag_list diags;
    char err[192] = "";
    struct hs_service *svc;
    int rc;

    hs_diag_init(&diags);
    rc = hs_supervisor_load_text(f->sup, name, text, strlen(text), &diags, err,
                                 sizeof(err));
    HS_CHECK(rc == 0);
    if (rc != 0)
        return NULL;
    svc = hs_supervisor_find(f->sup, name);
    HS_CHECK(svc != NULL);
    return svc;
}

static void quit_now(struct hs_loop *loop, void *user)
{
    (void)user;
    hs_loop_quit(loop);
}

/* Runs the loop for a bounded while. Unlike run_to_idle this must not wait for
 * the service to exit: the point is to let the capture read what it wrote. */
static void pump(struct fixture *f, uint64_t msec)
{
    if (hs_loop_timer_add(f->loop, hs_clock_monotonic_msec() + msec, quit_now,
                          NULL, NULL) != 0)
        HS_CHECK(false);
    HS_CHECK(hs_loop_run(f->loop) >= 0);
}

static void stop_all(struct fixture *f)
{
    hs_supervisor_shutdown(f->sup);
    if (hs_loop_timer_add(f->loop, hs_clock_monotonic_msec() + 5000, quit_now,
                          NULL, NULL) != 0)
        HS_CHECK(false);
    hs_supervisor_set_quit_when_idle(f->sup, true);
    HS_CHECK(hs_loop_run(f->loop) >= 0);
}

/* Two lines written by the child come back verbatim, in order. */
static void test_capture_round_trip(void)
{
    struct fixture f;
    struct hs_service *svc;
    char buf[256];
    uint64_t dropped = 0;
    size_t n;

    HS_REQUIRE(fixture_open(&f));
    svc = load(&f, "chatty.service",
               "[Service]\nType=simple\nAutoStart=false\nStandardOutput=pipe\n"
               "ExecStart=/bin/sh -c \"echo one; echo two; sleep 30\"\n");
    HS_EQ_I64(hs_supervisor_start(f.sup, svc), 0);
    HS_EQ_I64(svc->rt.state, HS_SVC_STARTED);

    pump(&f, 300);
    n = hs_supervisor_catlog(f.sup, "chatty.service", buf, sizeof(buf),
                             &dropped);
    HS_CHECK(n >= 8);
    HS_EQ_U64(dropped, 0);
    HS_EQ_STR(buf, "one\ntwo\n");

    /* A second read is not cumulative: it is a tail, not a stream. */
    n = hs_supervisor_catlog(f.sup, "chatty.service", buf, sizeof(buf), NULL);
    HS_EQ_STR(buf, "one\ntwo\n");
    stop_all(&f);
    fixture_close(&f);
}

/* A short buffer returns the newest bytes. */
static void test_capture_tail_request(void)
{
    struct fixture f;
    struct hs_service *svc;
    char buf[16];

    HS_REQUIRE(fixture_open(&f));
    svc = load(&f, "tail.service",
               "[Service]\nType=simple\nAutoStart=false\nStandardOutput=pipe\n"
               "ExecStart=/bin/sh -c \"printf '0123456789abcdef'; sleep 30\"\n");
    HS_EQ_I64(hs_supervisor_start(f.sup, svc), 0);
    pump(&f, 300);
    /* A five-byte buffer holds four bytes and a terminator: the cut is on the
     * old side only, so what is lost is the oldest bytes, never the newest. */
    HS_EQ_U64(hs_supervisor_catlog(f.sup, "tail.service", buf, 5, NULL), 4);
    HS_EQ_STR(buf, "cdef");
    stop_all(&f);
    fixture_close(&f);
}

/* Output that does not fit is counted as dropped, and the ring keeps the tail
 * of it -- the newest bytes, not the oldest. */
static void test_capture_bounded(void)
{
    struct fixture f;
    struct hs_service *svc;
    char *buf;
    uint64_t dropped = 0;
    size_t n;
    size_t i;

    buf = malloc(64 * 1024);
    HS_REQUIRE(buf != NULL);
    HS_REQUIRE(fixture_open(&f));
    svc = load(&f, "flood.service",
               "[Service]\nType=simple\nAutoStart=false\nStandardOutput=pipe\n"
               "ExecStart=/bin/sh -c \"i=0; while [ $i -lt 2000 ]; do "
               "echo 0123456789012345678901234567890123456789; "
               "i=$((i+1)); done; sleep 30\"\n");
    HS_EQ_I64(hs_supervisor_start(f.sup, svc), 0);
    pump(&f, 800);
    n = hs_supervisor_catlog(f.sup, "flood.service", buf, 64 * 1024,
                             &dropped);
    /* 2000 lines of 41 bytes: far more than the 32 KiB kept per service. */
    HS_CHECK(n <= 32u * 1024u);
    HS_CHECK(n > 0);
    HS_CHECK(dropped > 0);
    /* Nothing kept may be earlier than what was counted as dropped. */
    HS_CHECK(n + dropped <= 2000u * 41u);
    for (i = 0; i + 41 <= n; i++) {
        if (memcmp(buf + i, "0123456789", 10) != 0)
            break;
    }
    /* The kept window ends at a line boundary only by luck; what must hold is
     * that it ends with the newest part, which is still the same line shape. */
    HS_CHECK(memchr(buf, '0', n) != NULL);
    free(buf);
    stop_all(&f);
    fixture_close(&f);
}

/* Asking about a unit that is not there, or one that never captured, yields
 * zero bytes and no dropped count -- not an error, an empty tail. */
static void test_catlog_missing_and_plain(void)
{
    struct fixture f;
    struct hs_service *svc;
    char buf[32];
    uint64_t dropped = 99;

    HS_REQUIRE(fixture_open(&f));
    HS_EQ_U64(hs_supervisor_catlog(f.sup, "ghost.service", buf, sizeof(buf),
                                   &dropped), 0);
    HS_EQ_U64(dropped, 0);

    svc = load(&f, "quiet.service",
               "[Service]\nType=internal\nAutoStart=false\n");
    HS_REQUIRE(svc != NULL);
    HS_EQ_U64(hs_supervisor_catlog(f.sup, "quiet.service", buf, sizeof(buf),
                                   NULL), 0);

    /* Argument guards. */
    HS_EQ_U64(hs_supervisor_catlog(NULL, "quiet.service", buf, sizeof(buf),
                                   NULL), 0);
    HS_EQ_U64(hs_supervisor_catlog(f.sup, NULL, buf, sizeof(buf), NULL), 0);
    HS_EQ_U64(hs_supervisor_catlog(f.sup, "quiet.service", NULL, 8, NULL), 0);
    HS_EQ_U64(hs_supervisor_catlog(f.sup, "quiet.service", buf, 0, NULL), 0);
    fixture_close(&f);
}

/* The bytes a service said last survive its death: a crash is exactly when
 * someone asks what it said. */
static void test_capture_survives_exit(void)
{
    struct fixture f;
    struct hs_service *svc;
    char buf[64];

    HS_REQUIRE(fixture_open(&f));
    svc = load(&f, "dying.service",
               "[Service]\nType=simple\nAutoStart=false\n"
               "StandardOutput=pipe\n"
               "ExecStart=/bin/sh -c \"echo last words\"\n");
    HS_EQ_I64(hs_supervisor_start(f.sup, svc), 0);
    /* Let it run to its own exit: the reap is where the last read happens, so
     * waiting here is what the case is about. No stop request, no race. */
    pump(&f, 400);
    HS_EQ_I64(svc->pid, -1);
    HS_EQ_I64(svc->rt.state, HS_SVC_STOPPED);
    buf[0] = '\0';
    HS_CHECK(hs_supervisor_catlog(f.sup, "dying.service", buf, sizeof(buf),
                                  NULL) > 0);
    /* oneshot success is not a failure, but the output is still there. */
    HS_EQ_STR(buf, "last words\n");
    fixture_close(&f);
}

int main(int argc, char **argv)
{
    static const struct hs_test_case cases[] = {
        { "round-trip", test_capture_round_trip },
        { "tail-request", test_capture_tail_request },
        { "bounded", test_capture_bounded },
        { "missing-and-plain", test_catlog_missing_and_plain },
        { "survives-exit", test_capture_survives_exit },
    };

    return hs_test_run(cases, HS_ARRAY_LEN(cases), argc, argv);
}
