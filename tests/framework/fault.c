#include "fault.h"

#include "core/alloc.h"

#include <errno.h>
#include <stdlib.h>

static int fail_on_call;
static bool fail_all;
static int calls;

static void *fault_alloc(size_t size)
{
    calls++;
    if (fail_all) {
        errno = ENOMEM;
        return NULL;
    }
    if (fail_on_call > 0 && calls >= fail_on_call) {
        fail_on_call = 0;
        errno = ENOMEM;
        return NULL;
    }
    return calloc(1, size);
}

void hs_fault_install(void)
{
    hs_alloc_set_override(fault_alloc);
}

void hs_fault_fail_calloc_on(int nth)
{
    fail_on_call = nth;
    fail_all = false;
    calls = 0;
}

void hs_fault_fail_all_calloc(bool enable)
{
    fail_all = enable;
    fail_on_call = 0;
}

void hs_fault_disarm(void)
{
    fail_on_call = 0;
    fail_all = false;
    calls = 0;
}

int hs_fault_callocs_seen(void)
{
    return calls;
}
