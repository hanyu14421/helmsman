#include "helmsman/compat.h"
#include "helmsman/ring.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>

int hs_ring_init(struct hs_ring *r, size_t cap)
{
    if (!r || cap == 0)
        return -EINVAL;
    r->buf = malloc(cap);
    if (!r->buf)
        return -ENOMEM;
    r->cap = cap;
    r->head = 0;
    r->len = 0;
    r->dropped = 0;
    return 0;
}

void hs_ring_free(struct hs_ring *r)
{
    if (!r)
        return;
    free(r->buf);
    r->buf = NULL;
    r->cap = 0;
    r->head = 0;
    r->len = 0;
    r->dropped = 0;
}

size_t hs_ring_len(const struct hs_ring *r)
{
    return r ? r->len : 0;
}

uint64_t hs_ring_dropped(const struct hs_ring *r)
{
    return r ? r->dropped : 0;
}

void hs_ring_push(struct hs_ring *r, const char *data, size_t n)
{
    const char *src = data;

    if (!r || !r->buf || !data || n == 0)
        return;
    if (n > r->cap) {
        /* More than the ring can hold: the oldest part is never stored. */
        r->dropped += (uint64_t)(n - r->cap);
        src += n - r->cap;
        n = r->cap;
    }
    if (r->len + n > r->cap) {
        size_t drop = r->len + n - r->cap;

        r->head = (r->head + drop) % r->cap;
        r->len -= drop;
        r->dropped += (uint64_t)drop;
    }
    {
        size_t tail = (r->head + r->len) % r->cap;
        size_t first = r->cap - tail;

        if (first > n)
            first = n;
        memcpy(r->buf + tail, src, first);
        if (n > first)
            memcpy(r->buf, src + first, n - first);
        r->len += n;
    }
}

size_t hs_ring_tail(const struct hs_ring *r, char *out, size_t cap)
{
    size_t take;
    size_t start;
    size_t first;

    if (!r || !r->buf || !out || cap == 0)
        return 0;
    /* Always one byte short of the buffer: the result is a C string, never a
     * run of bytes whose end the caller has to be told about separately. */
    take = r->len < cap - 1 ? r->len : cap - 1;
    /* The newest `take` bytes, which end at head + len. */
    start = (r->head + r->len - take) % r->cap;
    first = r->cap - start;
    if (first > take)
        first = take;
    memcpy(out, r->buf + start, first);
    if (take > first)
        memcpy(out + first, r->buf, take - first);
    out[take] = '\0';
    return take;
}

void hs_ring_discard(struct hs_ring *r, size_t n)
{
    if (!r || n == 0)
        return;
    if (n >= r->len) {
        r->head = 0;
        r->len = 0;
        return;
    }
    r->head = (r->head + n) % r->cap;
    r->len -= n;
}
