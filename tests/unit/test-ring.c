/*
 * The bounded byte ring behind `catlog`. The cases that matter are the ones a
 * chatty service creates: exactly full, one byte over, far over, and wrap.
 */
#include "helmsman/compat.h"
#include "helmsman/ring.h"

#include "framework/hs_test.h"

#include <errno.h>
#include <string.h>

static void test_init_and_guards(void)
{
    struct hs_ring r;

    HS_EQ_I64(hs_ring_init(NULL, 16), -EINVAL);
    HS_EQ_I64(hs_ring_init(&r, 0), -EINVAL);
    hs_ring_free(NULL);
    HS_EQ_U64(hs_ring_len(NULL), 0);
    HS_EQ_U64(hs_ring_dropped(NULL), 0);
    HS_EQ_U64(hs_ring_tail(NULL, NULL, 0), 0);

    HS_EQ_I64(hs_ring_init(&r, 8), 0);
    HS_EQ_U64(hs_ring_len(&r), 0);
    hs_ring_push(&r, NULL, 3);
    hs_ring_push(&r, "abc", 0);
    HS_EQ_U64(hs_ring_len(&r), 0);
    hs_ring_discard(&r, 0);
    hs_ring_free(&r);
}

/* Push more than fits: the newest bytes stay, the rest is counted. */
static void test_overflow(void)
{
    struct hs_ring r;
    char out[16];

    HS_EQ_I64(hs_ring_init(&r, 8), 0);
    hs_ring_push(&r, "abcdefgh", 8);
    HS_EQ_U64(hs_ring_len(&r), 8);
    HS_EQ_U64(hs_ring_dropped(&r), 0);
    HS_EQ_U64(hs_ring_tail(&r, out, sizeof(out)), 8);
    HS_EQ_STR(out, "abcdefgh");

    hs_ring_push(&r, "ij", 2);
    HS_EQ_U64(hs_ring_len(&r), 8);
    HS_EQ_U64(hs_ring_dropped(&r), 2);
    HS_EQ_U64(hs_ring_tail(&r, out, sizeof(out)), 8);
    HS_EQ_STR(out, "cdefghij");

    /* One push larger than the whole ring keeps only its tail, and every byte
     * that did not fit counts as dropped, including its own prefix. */
    hs_ring_push(&r, "0123456789AB", 12);
    HS_EQ_U64(hs_ring_dropped(&r), 2 + 12);
    HS_EQ_U64(hs_ring_tail(&r, out, sizeof(out)), 8);
    HS_EQ_STR(out, "456789AB");
    hs_ring_free(&r);
}

/* A short read buffer gets the newest part, which is what `catlog` wants when
 * the client asks for a tail. */
static void test_tail_and_discard(void)
{
    struct hs_ring r;
    char out[5];

    HS_EQ_I64(hs_ring_init(&r, 16), 0);
    hs_ring_push(&r, "hello world", 11);
    HS_EQ_U64(hs_ring_tail(&r, out, sizeof(out)), 4);
    HS_EQ_STR(out, "orld");

    hs_ring_discard(&r, 2);
    HS_EQ_U64(hs_ring_len(&r), 9);
    HS_EQ_U64(hs_ring_tail(&r, out, sizeof(out)), 4);
    HS_EQ_STR(out, "orld");

    hs_ring_discard(&r, 100);
    HS_EQ_U64(hs_ring_len(&r), 0);
    HS_EQ_U64(hs_ring_tail(&r, out, sizeof(out)), 0);

    /* Wrapping still works after everything was discarded. */
    hs_ring_push(&r, "xy", 2);
    HS_EQ_U64(hs_ring_tail(&r, out, sizeof(out) - 1), 2);
    HS_EQ_STR(out, "xy");
    hs_ring_free(&r);
}

/* Many small writes that wrap the buffer repeatedly must still read back in
 * order: that is the whole reason the head/tail arithmetic is worth a test. */
static void test_wrap_in_order(void)
{
    struct hs_ring r;
    char out[64];
    char expect[256];
    size_t i;

    HS_EQ_I64(hs_ring_init(&r, 32), 0);
    memset(expect, 0, sizeof(expect));
    for (i = 0; i < 100; i++) {
        char item[3];

        item[0] = (char)('a' + (i % 26));
        item[1] = (char)('0' + (i % 10));
        item[2] = '\0';
        hs_ring_push(&r, item, 2);
        if (i >= 84)
            memcpy(expect + (i - 84) * 2, item, 2);
    }
    HS_EQ_U64(hs_ring_len(&r), 32);
    HS_EQ_U64(hs_ring_tail(&r, out, sizeof(out)), 32);
    HS_EQ_STR(out, expect);
    hs_ring_free(&r);
}

int main(int argc, char **argv)
{
    static const struct hs_test_case cases[] = {
        { "init-and-guards", test_init_and_guards },
        { "overflow", test_overflow },
        { "tail-and-discard", test_tail_and_discard },
        { "wrap-in-order", test_wrap_in_order },
    };

    return hs_test_run(cases, HS_ARRAY_LEN(cases), argc, argv);
}
