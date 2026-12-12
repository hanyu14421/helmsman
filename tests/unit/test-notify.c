/* Readiness is accepted from the service itself and from nobody else. The
 * kernel supplies the pid (SO_PASSCRED); the message only supplies its own
 * claim. The judgement is separated from the socket so it can be tested
 * without a loop and without forging credentials. */
#include "helmsman/compat.h"

#include "supervisor-internal.h"

#include "framework/hs_test.h"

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

int main(int argc, char **argv)
{
    static const struct hs_test_case cases[] = {
        { "peer", test_peer },
    };

    return hs_test_run(cases, HS_ARRAY_LEN(cases), argc, argv);
}
