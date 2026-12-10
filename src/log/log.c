#include "helmsman/compat.h"
#include "helmsman/clock.h"
#include "helmsman/log.h"
#include "helmsman/strerror.h"

#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define HS_LOG_LINE_MAX 2048

static enum hs_log_level log_level = HS_LOG_INFO;
static FILE *log_stream;
static const char *log_ident = "helmsman";
static long log_pid_override;

static FILE *stream_or_stderr(void)
{
    return log_stream ? log_stream : stderr;
}

static long effective_pid(void)
{
    return log_pid_override > 0 ? log_pid_override : (long)getpid();
}

void hs_log_set_level(enum hs_log_level level)
{
    log_level = level;
}

enum hs_log_level hs_log_get_level(void)
{
    return log_level;
}

void hs_log_set_stream(FILE *stream)
{
    log_stream = stream;
}

void hs_log_set_ident(const char *ident)
{
    log_ident = (ident && *ident) ? ident : "helmsman";
}

void hs_log_set_pid(long pid)
{
    log_pid_override = pid;
}

/*
 * Keys are field names from our own tables (UNIT, MESSAGE, ...), never input.
 * They still get sanitized: a key is the one part of a record that is emitted
 * unquoted, so a stray control character there would inject a line break and
 * forge a log record. libFuzzer found exactly that hole.
 */
#define HS_LOG_KEY_MAX 32

static const char *sanitize_key(const char *key, char *buf, size_t cap)
{
    size_t i;

    if (!key || !*key)
        return "INVALID";
    for (i = 0; key[i] != '\0'; i++) {
        const char c = key[i];

        if (i + 1 >= cap)
            return "INVALID";
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9') || c == '_' || c == '.' || c == '-') {
            buf[i] = c;
        } else {
            buf[i] = '_';
        }
    }
    buf[i] = '\0';
    return buf;
}

/*
 * Values are only quoted when they would otherwise be ambiguous. The console
 * consumer is a human with grep, not a parser, so this stays minimal.
 */
static size_t append_field(char *buf, size_t cap, size_t used,
                           const char *key, const char *value)
{
    char key_buf[HS_LOG_KEY_MAX];
    bool needs_quote;
    const char *p;
    int n;

    key = sanitize_key(key, key_buf, sizeof(key_buf));
    needs_quote = (value == NULL || *value == '\0');

    if (!value)
        value = "";
    for (p = value; *p; p++) {
        if (*p == ' ' || *p == '"' || *p == '\\' || *p == '=' || *p < 0x20) {
            needs_quote = true;
            break;
        }
    }

    if (!needs_quote) {
        n = snprintf(buf + used, cap - used, " %s=%s", key, value);
    } else {
        n = snprintf(buf + used, cap - used, " %s=\"", key);
        if (n > 0)
            used += (size_t)n;
        for (p = value; *p && used + 3 < cap; p++) {
            char c = *p;

            if (c == '"' || c == '\\')
                buf[used++] = '\\';
            if (c < 0x20) {
                buf[used++] = '?';
                continue;
            }
            buf[used++] = c;
        }
        if (used + 2 >= cap)
            return cap;
        buf[used++] = '"';
        buf[used] = '\0';
        return used;
    }
    if (n < 0)
        return used;
    if ((size_t)n >= cap - used)
        return cap;
    return used + (size_t)n;
}

static void emit(enum hs_log_level level, const char *message,
                 const struct hs_log_field *fields, size_t nfields)
{
    char stamp[HS_CLOCK_STAMP_SIZE];
    char line[HS_LOG_LINE_MAX];
    size_t used;
    size_t i;
    int n;

    if (level > log_level)
        return;
    if (!message)
        message = "";

    if (hs_clock_format_realtime(hs_clock_realtime_usec(), stamp, sizeof(stamp)) == 0)
        stamp[0] = '\0';

    n = snprintf(line, sizeof(line), "%s [%3d] %s[%ld]: %s",
                 stamp, (int)level, log_ident, effective_pid(), message);
    if (n < 0)
        return;
    used = ((size_t)n >= sizeof(line)) ? sizeof(line) - 1 : (size_t)n;

    for (i = 0; fields && i < nfields && used < sizeof(line); i++) {
        if (!fields[i].key)
            continue;
        used = append_field(line, sizeof(line), used, fields[i].key,
                            fields[i].value);
    }
    if (used >= sizeof(line))
        used = sizeof(line) - 1;

    line[used++] = '\n';

    {
        FILE *out = stream_or_stderr();

        (void)fwrite(line, 1, used, out);
        (void)fflush(out);
    }
}

void hs_log(enum hs_log_level level, const char *fmt, ...)
{
    char message[HS_LOG_LINE_MAX];
    va_list ap;

    if (level > log_level)
        return;

    va_start(ap, fmt);
    (void)vsnprintf(message, sizeof(message), fmt, ap);
    va_end(ap);

    emit(level, message, NULL, 0);
}

void hs_log_errno(enum hs_log_level level, int err, const char *fmt, ...)
{
    char message[HS_LOG_LINE_MAX];
    char errbuf[192];
    char combined[HS_LOG_LINE_MAX + 192];
    va_list ap;

    if (level > log_level)
        return;

    va_start(ap, fmt);
    (void)vsnprintf(message, sizeof(message), fmt, ap);
    va_end(ap);

    (void)snprintf(combined, sizeof(combined), "%s: %s", message,
                   hs_strerror(err, errbuf, sizeof(errbuf)));
    emit(level, combined, NULL, 0);
}

void hs_log_fields(enum hs_log_level level, const char *message,
                   const struct hs_log_field *fields, size_t nfields)
{
    if (level > log_level)
        return;
    emit(level, message, fields, nfields);
}
