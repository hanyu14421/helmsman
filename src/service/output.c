/*
 * Capturing a service's output, for `StandardOutput=pipe` and `catlog`.
 *
 * The pipe is created by hs_proc_spawn_fd() in proc.c; this file owns the read
 * end from then on. Bytes are read by the loop when the descriptor is readable
 * and kept in a bounded ring per service (DESIGN 14.1). A service that writes
 * faster than anyone reads costs a bounded amount of memory and a number in
 * "N bytes dropped", never the machine.
 *
 * Nothing is parsed here. `catlog` hands the bytes back the way they were
 * written -- if a service split a line, the reader sees a split line, which is
 * the truth of what it wrote.
 */
#include "helmsman/compat.h"
#include "helmsman/loop.h"
#include "helmsman/log.h"
#include "helmsman/service.h"
#include "helmsman/str.h"
#include "helmsman/supervise.h"

#include "supervisor-internal.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* Per service, small enough that a hundred chatty units stay in a few MiB and
 * large enough to hold a boot's worth of a normal daemon's output. */
#define HS_CAPTURE_BYTES (32u * 1024u)
#define HS_CAPTURE_READ  4096

/* Reads whatever is available without blocking. Returns false when the pipe is
 * finished (EOF or a real error), which the caller takes as "close it". */
static bool drain_once(struct hs_service *svc)
{
    char buf[HS_CAPTURE_READ];
    ssize_t got;

    if (svc->out_fd < 0)
        return false;
    for (;;) {
        got = read(svc->out_fd, buf, sizeof(buf));
        if (got > 0) {
            hs_ring_push(&svc->out, buf, (size_t)got);
            continue;
        }
        if (got == 0)
            return false; /* the writer side is gone */
        if (errno == EINTR)
            continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK)
            return true;
        return false;
    }
}

static void close_fd(struct hs_service *svc)
{
    if (svc->out_src) {
        hs_loop_del_fd(svc->out_src);
        svc->out_src = NULL;
    }
    if (svc->out_fd >= 0) {
        (void)close(svc->out_fd);
        svc->out_fd = -1;
    }
}

static void on_output(struct hs_loop *loop, int fd, uint32_t events,
                      void *user)
{
    struct hs_service *svc = user;

    (void)loop;
    (void)fd;
    if (!(events & HS_EV_IN))
        return;
    if (!drain_once(svc))
        close_fd(svc);
}

int hs_capture_attach(struct hs_service *svc, int fd)
{
    if (!svc || fd < 0)
        return -EINVAL;
    if (!svc->out.buf && hs_ring_init(&svc->out, HS_CAPTURE_BYTES) != 0)
        return -ENOMEM;
    close_fd(svc);
    svc->out_fd = fd;
    if (hs_loop_add_fd(svc->sup->loop, fd, HS_EV_IN, on_output, svc,
                       &svc->out_src) != 0) {
        svc->out_src = NULL;
        svc->out_fd = -1;
        (void)close(fd);
        return -ENOMEM;
    }
    return 0;
}

/* Stop watching and close. The bytes already read stay available: the last
 * thing a crashed service said is exactly what `catlog` is for. */
void hs_capture_close(struct hs_service *svc)
{
    if (!svc)
        return;
    (void)drain_once(svc);
    close_fd(svc);
}

size_t hs_capture_tail(struct hs_service *svc, char *buf, size_t cap)
{
    if (!svc)
        return 0;
    /* Read whatever is waiting first: a client asking "what did it just say"
     * should not be told "nothing" because the loop has not run yet. */
    (void)drain_once(svc);
    return hs_ring_tail(&svc->out, buf, cap);
}

size_t hs_supervisor_catlog(struct hs_supervisor *sup, const char *name,
                            char *buf, size_t cap, uint64_t *dropped)
{
    struct hs_service *svc;

    if (dropped)
        *dropped = 0;
    if (!sup || !name || !buf || cap == 0)
        return 0;
    svc = hs_supervisor_find(sup, name);
    if (!svc)
        return 0;
    if (dropped)
        *dropped = hs_ring_dropped(&svc->out);
    return hs_capture_tail(svc, buf, cap);
}
