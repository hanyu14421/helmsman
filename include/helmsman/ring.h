/*
 * A bounded byte ring: the last N bytes a service wrote, kept in memory.
 *
 * `StandardOutput=pipe` means "the manager reads your output". Reading it into
 * an unbounded buffer would make a chatty service a memory leak with a
 * schedule, so the buffer is fixed and the oldest bytes go first. What was
 * dropped is counted, not hidden: a reader can say "and 128 KiB before this".
 *
 * Nothing here allocates per push, and nothing here parses: it is a byte
 * queue, and a line boundary in the middle of it is the reader's problem.
 */
#ifndef HELMSMAN_RING_H
#define HELMSMAN_RING_H

#include "helmsman/compat.h"

struct hs_ring {
    char *buf;
    size_t cap;      /* capacity in bytes, or 0 when never initialised */
    size_t head;     /* index of the oldest kept byte */
    size_t len;      /* bytes kept */
    uint64_t dropped; /* bytes discarded because the ring was full */
};

/* Allocates `cap` bytes. 0, -EINVAL for cap 0, -ENOMEM. */
int hs_ring_init(struct hs_ring *r, size_t cap);
void hs_ring_free(struct hs_ring *r);

/* Keeps the newest bytes; when `n` exceeds the capacity the oldest of `n` are
 * never stored and are counted as dropped. */
void hs_ring_push(struct hs_ring *r, const char *data, size_t n);

size_t hs_ring_len(const struct hs_ring *r);
uint64_t hs_ring_dropped(const struct hs_ring *r);

/* Copies the newest data into `out`, oldest first, always terminated: at most
 * `cap - 1` bytes, so a full `cap`-sized buffer still holds a C string.
 * Returns the number of bytes copied, not counting the terminator; a short
 * buffer yields the newest part. */
size_t hs_ring_tail(const struct hs_ring *r, char *out, size_t cap);

/* Forgets the oldest `n` bytes. */
void hs_ring_discard(struct hs_ring *r, size_t n);

#endif /* HELMSMAN_RING_H */
