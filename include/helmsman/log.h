/*
 * Logging: journald capabilities, text storage (docs/DESIGN.md 14).
 *
 * The line format is an external interface. Once someone greps it, it is
 * frozen; new fields may only be appended.
 *
 *   2026-12-10T17:43:02.123456+08:00 [  6] helmsman[1]: message KEY=value
 *
 * Structured fields are carried here for the console/file path, and over the
 * control protocol for tools. The file never gets a binary format.
 */
#ifndef HELMSMAN_LOG_H
#define HELMSMAN_LOG_H

#include "helmsman/compat.h"

#include <stdio.h>

/* Numerically equal to syslog priorities: err=3 .. debug=7. */
enum hs_log_level {
    HS_LOG_ERR = 3,
    HS_LOG_WARN = 4,
    HS_LOG_NOTICE = 5,
    HS_LOG_INFO = 6,
    HS_LOG_DEBUG = 7,
};

struct hs_log_field {
    const char *key;
    const char *value;
};

void hs_log_set_level(enum hs_log_level level);
enum hs_log_level hs_log_get_level(void);

/* Where records go. NULL restores stderr. The stream is not owned. */
void hs_log_set_stream(FILE *stream);

/* Identifier in `ident[pid]:`. NULL restores "helmsman". */
void hs_log_set_ident(const char *ident);

/* Override the pid shown in brackets; 0 restores the real one. Tests use it. */
void hs_log_set_pid(long pid);

void hs_log(enum hs_log_level level, const char *fmt, ...) HS_PRINTF(2, 3);

/* Same, with `: strerror(err)` appended to the message. */
void hs_log_errno(enum hs_log_level level, int err, const char *fmt, ...) HS_PRINTF(3, 4);

void hs_log_fields(enum hs_log_level level, const char *message,
                   const struct hs_log_field *fields, size_t nfields);

#endif /* HELMSMAN_LOG_H */
