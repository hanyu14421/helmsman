/* Readiness is accepted from the service itself and from nobody else. The
 * kernel supplies the pid (SO_PASSCRED); the message only supplies its own
 * claim. The judgement is separated from the socket so it can be tested
 * without a loop and without forging credentials. */
#include "helmsman/compat.h"

#include "supervisor-internal.h"

#include "framework/hs_test.h"

#include <string.h>

static void test_peer(void)
{
    HS_EQ_I64(hs_notify_peer_ok(true, 42, 42), true);
    HS_EQ_I64(hs_notify_peer_ok(true, 41, 42), false);
    HS_EQ_I64(hs_notify_peer_ok(true, 0, 42), false);
    HS_EQ_I64(hs_notify_peer_ok(true, -1, 42), false);
    /* No credentials at all is a refusal even when the number happens to
     * match what the pid would have been: the claim is not the proof. */
    HS_EQ_I64(hs_notify_peer_ok(false, 42, 42), false);
}

/*
 * Splitting a datagram. The dangerous shape is a \r at the very end with no
 * newline after it: the line has one byte stripped from its length, and if the
 * offset advances by that stripped length, it moves back to the same byte and
 * the caller's `while` never ends. That is a hang in PID 1, not a wrong answer
 * somewhere else, so the termination check below is the point of these cases.
 */
static void test_next_line(void)
{
    static const char *const inputs[] = {
        "READY=1\r", "READY=1\r\n", "READY=1\n", "\r", "\r\r\r",
        "a\rb\n", "\n\r\n", "STATUS=up\r",
    };
    size_t i;

    for (i = 0; i < HS_ARRAY_LEN(inputs); i++) {
        const char *in = inputs[i];
        size_t len = strlen(in);
        const char *line;
        size_t line_len;
        size_t off = 0;
        unsigned steps = 0;

        while (hs_notify_next_line(in, len, &off, &line, &line_len)) {
            /* One \r is the line ending; a second one is content, and content
             * that means nothing is ignored by the line handler rather than
             * rewritten here. What must hold is that the offset always
             * advances -- that is what the step bound below checks. */
            if (++steps > len + 1) {
                HS_CHECK_MSG(false, "does not terminate: %s", in);
                break;
            }
        }
        HS_CHECK_MSG(off == len, "left %zu of %zu bytes: %s", off, len, in);
        /* Every byte is consumed, and no input produces more lines than it has
         * bytes. */
        HS_CHECK_MSG(steps <= len, "%u lines out of %zu bytes: %s", steps, len,
                     in);
    }

    /* End of buffer is a refusal, not an empty line. */
    {
        const char *line;
        size_t line_len;
        size_t off = 5;

        HS_CHECK(!hs_notify_next_line("abcde", 5, &off, &line, &line_len));
    }
    /* A \r\n pair costs two bytes and yields an empty line only when it is
     * the whole datagram: an empty line is legal (the client had nothing to
     * say), and it must not be mistaken for the end of the buffer. */
    {
        const char *line;
        size_t line_len;
        size_t off = 0;

        HS_CHECK(hs_notify_next_line("\r\nX", 3, &off, &line, &line_len));
        HS_EQ_U64(line_len, 0);
        HS_EQ_U64(off, 2);
        HS_CHECK(hs_notify_next_line("\r\nX", 3, &off, &line, &line_len));
        HS_EQ_U64(line_len, 1);
        HS_EQ_U64(off, 3);
    }
}

int main(int argc, char **argv)
{
    static const struct hs_test_case cases[] = {
        { "peer", test_peer },
        { "next-line", test_next_line },
    };

    return hs_test_run(cases, HS_ARRAY_LEN(cases), argc, argv);
}
