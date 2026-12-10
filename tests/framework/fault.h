/*
 * Allocation fault injection.
 *
 * Linked into selected test binaries with -Wl,--wrap=calloc, so the failure
 * path of every allocation in the loop is exercised without touching
 * production code. A PID 1 that dies because calloc returned NULL on a full
 * /run is not acceptable, and that path is otherwise never executed.
 */
#ifndef HELMSMAN_TEST_FAULT_H
#define HELMSMAN_TEST_FAULT_H

#include "helmsman/compat.h"

/* Fail the n-th calloc from now (1 = the very next one), then disarm. */
void hs_fault_fail_calloc_on(int nth);

/* Fail every calloc until re-armed or cleared. */
void hs_fault_fail_all_calloc(bool enable);

void hs_fault_disarm(void);

/* Number of calloc calls observed since the last disarm. */
int hs_fault_callocs_seen(void);

#endif /* HELMSMAN_TEST_FAULT_H */
