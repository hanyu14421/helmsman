/*
 * Descriptor sources: dispatch, deletion from callbacks, readiness masks,
 * hangup delivery, and the error paths.
 */
#include "helmsman/compat.h"
#include "helmsman/loop.h"

#include "framework/hs_test.h"

#include <errno.h>
#include <unistd.h>

static void close_pair(int pair[2])
{
    if (pair[0] >= 0)
        (void)close(pair[0]);
    if (pair[1] >= 0)
        (void)close(pair[1]);
    pair[0] = -1;
    pair[1] = -1;
}

struct pipe_state {
    struct hs_loop_source *self;
    uint32_t last_events;
    int hits;
    bool read_ok;
};

static void read_one(struct hs_loop *loop, int fd, uint32_t events, void *user)
{
    struct pipe_state *st = user;
    char byte = 0;

    (void)loop;
    st->hits++;
    st->last_events = events;
    if ((events & HS_EV_IN) != 0 && read(fd, &byte, 1) == 1)
        st->read_ok = true;
}

static void test_in_event_dispatch(void)
{
    struct hs_loop *loop = hs_loop_new();
    struct pipe_state st = { .self = NULL, .hits = 0, .read_ok = false };
    int fds[2] = { -1, -1 };

    HS_REQUIRE(loop != NULL);
    if (pipe(fds) != 0)
        HS_SKIP("pipe() unavailable");

    HS_EQ_ERR(hs_loop_add_fd(loop, fds[0], HS_EV_IN, read_one, &st, &st.self), 0);
    HS_EQ_U64(hs_loop_source_count(loop), 1);

    HS_EQ_I64(write(fds[1], "x", 1), 1);
    HS_EQ_ERR(hs_loop_run_once(loop), 0);

    HS_EQ_I64(st.hits, 1);
    HS_CHECK((st.last_events & HS_EV_IN) != 0);
    HS_CHECK(st.read_ok);

    close_pair(fds);
    hs_loop_destroy(loop);
}

struct hup_state {
    uint32_t events;
    int hits;
};

static void hup_only(struct hs_loop *loop, int fd, uint32_t events, void *user)
{
    struct hup_state *st = user;

    (void)loop;
    (void)fd;
    st->hits++;
    st->events = events;
}

static void test_hangup_is_delivered(void)
{
    struct hs_loop *loop = hs_loop_new();
    struct hup_state st = { .events = 0, .hits = 0 };
    int fds[2] = { -1, -1 };

    HS_REQUIRE(loop != NULL);
    if (pipe(fds) != 0)
        HS_SKIP("pipe() unavailable");

    HS_EQ_ERR(hs_loop_add_fd(loop, fds[0], HS_EV_IN, hup_only, &st, NULL), 0);
    /* Close the writer: the reader must be told HUP, not left waiting. */
    (void)close(fds[1]);
    fds[1] = -1;

    HS_EQ_ERR(hs_loop_run_once(loop), 0);
    HS_EQ_I64(st.hits, 1);
    HS_CHECK((st.events & HS_EV_HUP) != 0);

    close_pair(fds);
    hs_loop_destroy(loop);
}

struct self_delete {
    struct hs_loop_source *self;
    bool deleted;
    int hits;
};

static void delete_self(struct hs_loop *loop, int fd, uint32_t events, void *user)
{
    struct self_delete *sd = user;
    char byte;

    (void)events;
    if (read(fd, &byte, 1) == 1)
        sd->hits++;
    hs_loop_del_fd(sd->self);
    sd->self = NULL;
    sd->deleted = true;
    hs_loop_quit(loop);
}

static void test_delete_self_from_handler(void)
{
    struct hs_loop *loop = hs_loop_new();
    struct self_delete sd = { .self = NULL, .deleted = false, .hits = 0 };
    int fds[2] = { -1, -1 };

    HS_REQUIRE(loop != NULL);
    if (pipe(fds) != 0)
        HS_SKIP("pipe() unavailable");

    HS_EQ_ERR(hs_loop_add_fd(loop, fds[0], HS_EV_IN, delete_self, &sd, &sd.self), 0);
    HS_EQ_I64(write(fds[1], "y", 1), 1);
    HS_EQ_ERR(hs_loop_run(loop), 0);

    HS_CHECK(sd.deleted);
    HS_EQ_I64(sd.hits, 1);
    HS_EQ_U64(hs_loop_source_count(loop), 0);

    close_pair(fds);
    hs_loop_destroy(loop);
}

struct pair_state {
    struct hs_loop_source *other;
    int survivor_hits;
    int victim_hits;
};

static void victim(struct hs_loop *loop, int fd, uint32_t events, void *user)
{
    struct pair_state *ps = user;
    char byte;

    (void)loop;
    (void)events;
    if (read(fd, &byte, 1) == 1)
        ps->victim_hits++;
}

static void survivor(struct hs_loop *loop, int fd, uint32_t events, void *user)
{
    struct pair_state *ps = user;
    char byte;

    (void)events;
    if (read(fd, &byte, 1) == 1)
        ps->survivor_hits++;
    if (ps->other) {
        hs_loop_del_fd(ps->other);
        ps->other = NULL;
    }
    hs_loop_quit(loop);
}

static void test_delete_sibling_source(void)
{
    struct hs_loop *loop = hs_loop_new();
    struct pair_state ps = { .other = NULL, .survivor_hits = 0, .victim_hits = 0 };
    int a[2] = { -1, -1 };
    int b[2] = { -1, -1 };

    HS_REQUIRE(loop != NULL);
    if (pipe(a) != 0 || pipe(b) != 0) {
        close_pair(a);
        close_pair(b);
        HS_SKIP("pipe() unavailable");
    }

    HS_EQ_ERR(hs_loop_add_fd(loop, a[0], HS_EV_IN, survivor, &ps, NULL), 0);
    HS_EQ_ERR(hs_loop_add_fd(loop, b[0], HS_EV_IN, victim, &ps, &ps.other), 0);
    HS_EQ_U64(hs_loop_source_count(loop), 2);

    HS_EQ_I64(write(a[1], "a", 1), 1);
    HS_EQ_ERR(hs_loop_run(loop), 0);

    HS_EQ_I64(ps.survivor_hits, 1);
    HS_EQ_U64(hs_loop_source_count(loop), 1);

    close_pair(a);
    close_pair(b);
    hs_loop_destroy(loop);
}

struct out_state {
    int hits;
};

static void on_writable(struct hs_loop *loop, int fd, uint32_t events, void *user)
{
    struct out_state *st = user;

    (void)fd;
    st->hits++;
    HS_CHECK((events & HS_EV_OUT) != 0);
    hs_loop_quit(loop);
}

static void test_out_event_and_toggle(void)
{
    struct hs_loop *loop = hs_loop_new();
    struct out_state st = { .hits = 0 };
    struct hs_loop_source *src = NULL;
    int fds[2] = { -1, -1 };

    HS_REQUIRE(loop != NULL);
    if (pipe(fds) != 0)
        HS_SKIP("pipe() unavailable");

    HS_EQ_ERR(hs_loop_add_fd(loop, fds[1], HS_EV_IN, on_writable, &st, &src), 0);
    /* Switch to writability: an empty pipe is always writable, so the next
     * iteration must dispatch immediately. */
    HS_EQ_ERR(hs_loop_set_fd_events(src, HS_EV_OUT), 0);
    HS_EQ_ERR(hs_loop_run(loop), 0);
    HS_EQ_I64(st.hits, 1);

    close_pair(fds);
    hs_loop_destroy(loop);
}

static void test_invalid_arguments(void)
{
    struct hs_loop *loop = hs_loop_new();

    HS_REQUIRE(loop != NULL);
    HS_EQ_ERR(hs_loop_add_fd(loop, -1, HS_EV_IN, on_writable, NULL, NULL), EINVAL);
    HS_EQ_ERR(hs_loop_add_fd(loop, 0, HS_EV_IN, NULL, NULL, NULL), EINVAL);
    HS_EQ_ERR(hs_loop_add_fd(NULL, 0, HS_EV_IN, on_writable, NULL, NULL), EINVAL);

    hs_loop_del_fd(NULL);
    hs_loop_destroy(loop);
}

int main(int argc, char **argv)
{
    static const struct hs_test_case cases[] = {
        { "in_event_dispatch", test_in_event_dispatch },
        { "hangup_is_delivered", test_hangup_is_delivered },
        { "delete_self_from_handler", test_delete_self_from_handler },
        { "delete_sibling_source", test_delete_sibling_source },
        { "out_event_and_toggle", test_out_event_and_toggle },
        { "invalid_arguments", test_invalid_arguments },
    };

    return hs_test_run(cases, HS_ARRAY_LEN(cases), argc, argv);
}
