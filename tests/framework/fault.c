#include "fault.h"

#include <errno.h>

/* Provided by the linker (--wrap=calloc): the real allocation. */
void *__real_calloc(size_t nmemb, size_t size);

/* Definition of the wrapper itself; declared here so -Wmissing-prototypes
 * is satisfied without exposing test plumbing in a public header. */
void *__wrap_calloc(size_t nmemb, size_t size);

static int fail_on_call;
static bool fail_all;
static int calls;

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

void *__wrap_calloc(size_t nmemb, size_t size)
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
    return __real_calloc(nmemb, size);
}
