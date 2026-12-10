/*
 * Unit loader under arbitrary bytes.
 *
 * The loader is the only place untrusted-ish text turns into typed config, so
 * the interesting property is not "does it crash" but "does it ever hand back
 * a config that violates its own contract": a service with no program, a
 * program that is not absolute, or a string that is not terminated.
 */
#include "helmsman/compat.h"
#include "helmsman/unit.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    struct hs_service_config cfg;
    struct hs_diag_list diags;
    int rc;

    hs_service_config_init(&cfg);
    rc = hs_unit_load((const char *)data, size, &cfg, &diags);
    if (rc == 0 && cfg.type != HS_SVC_TYPE_INTERNAL) {
        if (cfg.exec_start == NULL)
            abort();
        if (cfg.exec_start[0] != '/')
            abort();
        if (strlen(cfg.exec_start) > size)
            abort();
    }
    hs_service_config_free(&cfg);
    return 0;
}
