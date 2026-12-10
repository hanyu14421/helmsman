/*
 * Allocation fault injection, on top of the hs_alloc() seam in src/core.
 *
 * The seam is production code on purpose: -Wl,--wrap=calloc is defeated by LTO
 * and by the optimiser folding a constant-size calloc into malloc+memset, and
 * a test that cannot make allocation fail says nothing about the -ENOMEM path.
 * A PID 1 that dies because calloc returned NULL on a full /run is not
 * acceptable, so that path is executed on every CI run.
 */
#ifndef HELMSMAN_TEST_FAULT_H
#define HELMSMAN_TEST_FAULT_H

#include "helmsman/compat.h"

/* Take over hs_alloc(); call once at the start of a binary that needs it. */
void hs_fault_install(void);

/* Fail the n-th allocation from now (1 = the very next one), then disarm. */
void hs_fault_fail_calloc_on(int nth);

/* Fail every allocation until re-armed or cleared. */
void hs_fault_fail_all_calloc(bool enable);

void hs_fault_disarm(void);

/* Number of allocations observed since the last disarm. */
int hs_fault_callocs_seen(void);

#endif /* HELMSMAN_TEST_FAULT_H */
