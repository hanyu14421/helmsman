#include "vclock.h"

#include "helmsman/clock.h"

static uint64_t virtual_now = 1000;
static bool installed;

uint64_t hs_vclock_now(void)
{
    return virtual_now;
}

static void ensure_installed(void)
{
    if (!installed) {
        hs_clock_set_monotonic_hook(hs_vclock_now);
        installed = true;
    }
}

void hs_vclock_reset(uint64_t start_msec)
{
    ensure_installed();
    virtual_now = start_msec;
}

void hs_vclock_set(uint64_t now_msec)
{
    ensure_installed();
    virtual_now = now_msec;
}

void hs_vclock_advance(uint64_t delta_msec)
{
    ensure_installed();
    virtual_now += delta_msec;
}
