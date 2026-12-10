/*
 * Virtual monotonic clock for tests.
 *
 * Timer behaviour is asserted by advancing this clock and stepping the loop,
 * so the suite never sleeps: a 30-minute timeout costs nothing, and there is
 * no flakiness from scheduler jitter.
 */
#ifndef HELMSMAN_TEST_VCLOCK_H
#define HELMSMAN_TEST_VCLOCK_H

#include "helmsman/compat.h"

void hs_vclock_reset(uint64_t start_msec);
void hs_vclock_set(uint64_t now_msec);
void hs_vclock_advance(uint64_t delta_msec);
uint64_t hs_vclock_now(void);

#endif /* HELMSMAN_TEST_VCLOCK_H */
