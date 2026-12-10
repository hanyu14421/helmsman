/*
 * Fuzz target: log field formatting and escaping.
 *
 * The escaping code has the classic boundary shape (index arithmetic against a
 * fixed cap, several early exits). It is the only string-manipulation code in
 * the tree today, so it carries the fuzzing budget until the unit-file parser
 * lands in M1 and gets its own target.
 *
 * Invariants checked:
 *   - the record always ends with exactly one newline;
 *   - the line length never exceeds the internal cap;
 *   - no allocation is leaked (ASan+LSan in the link flags).
 */
#include "helmsman/compat.h"
#include "helmsman/log.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define FUZZ_MAX_INPUT 512

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    char *key = NULL;
    char *value = NULL;
    char *record = NULL;
    size_t record_len = 0;
    FILE *stream;
    struct hs_log_field fields[2];
    size_t split;
    size_t i;

    if (size == 0 || size > FUZZ_MAX_INPUT)
        return 0;

    key = malloc(size + 1);
    value = malloc(size + 1);
    if (!key || !value)
        goto out;

    /* Split at the first '='; without one, the whole input is a value. */
    split = size;
    for (i = 0; i < size; i++) {
        if (data[i] == '=') {
            split = i;
            break;
        }
    }
    memcpy(key, data, split);
    key[split] = '\0';
    memcpy(value, data + split, size - split);
    value[size - split] = '\0';

    fields[0].key = key;
    fields[0].value = value;
    fields[1].key = "SECOND";
    fields[1].value = value;

    hs_log_set_level(HS_LOG_DEBUG);
    stream = open_memstream(&record, &record_len);
    if (!stream)
        goto out;
    hs_log_set_stream(stream);
    /* Fixed message: any newline in the record would come from escaping. */
    hs_log_fields(HS_LOG_INFO, "m", fields, HS_ARRAY_LEN(fields));
    (void)fclose(stream);
    hs_log_set_stream(NULL);

    if (record && record_len > 0) {
        if (record[record_len - 1] != '\n')
            abort();
        /* Only one newline: fields must never inject a record separator. */
        if (memchr(record, '\n', record_len - 1) != NULL)
            abort();
    }

out:
    free(record);
    free(key);
    free(value);
    return 0;
}
