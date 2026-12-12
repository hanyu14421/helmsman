/*
 * --test-clock=FILE: a wall clock a test can move.
 *
 * The one thing a calendar trigger depends on is the one thing an ordinary
 * process cannot touch: CLOCK_REALTIME. No capability, no time namespace (that
 * one only moves the monotonic side), no libfaketime. So the realtime seam
 * exists, and this reads the instant from a file.
 *
 * The file holds a decimal microsecond count on the first line and, on the
 * second, optionally a POSIX TZ string ("TZ=GMT-2" or just "GMT-2"). A change
 * of zone is applied with setenv + tzset, so the calendar's localtime() sees
 * it. Absent or half-written, the last known value stands: a supervisor tick
 * that caught the writer mid-write must not fire anything. The first line is
 * accepted only when it is one complete decimal number and nothing else; a
 * line that ran past the buffer, carried a suffix, or came back empty keeps
 * the previous instant.
 */
#include "internal.h"

#include "helmsman/clock.h"

#include <errno.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

static const char *clock_path;
static uint64_t last_usec;
static char last_tz[64];

static void apply_tz(char *line)
{
    char *p = line;
    size_t n;

    while (*p == ' ' || *p == '\t')
        p++;
    if (strncmp(p, "TZ=", 3) == 0)
        p += 3;
    n = strcspn(p, "\r\n");
    p[n] = '\0';
    if (p[0] == '\0' || strlen(p) >= sizeof(last_tz))
        return;
    if (strcmp(p, last_tz) == 0)
        return;
    if (setenv("TZ", p, 1) != 0)
        return;
    tzset();
    (void)snprintf(last_tz, sizeof(last_tz), "%s", p);
}

/* One complete decimal line, nothing before or after it. The caller has
 * already established that the line ended inside the buffer. */
static bool parse_usec(char *line, uint64_t *out)
{
    char *end = NULL;
    unsigned long long v;

    while (*line == ' ' || *line == '\t')
        line++;
    if (*line < '0' || *line > '9')
        return false;
    errno = 0;
    v = strtoull(line, &end, 10);
    if (errno != 0 || end == line)
        return false;
    while (*end == '\r' || *end == '\n')
        end++;
    if (*end != '\0' || v == 0)
        return false;
    *out = (uint64_t)v;
    return true;
}

static uint64_t read_clock(void)
{
    char line[128];
    FILE *f;

    f = fopen(clock_path, "r");
    if (!f)
        return last_usec;
    if (fgets(line, sizeof(line), f) != NULL) {
        uint64_t v;

        /* A line without its newline that is not the end of the file is a
         * line the writer has not finished: the value is not accepted. */
        if (strchr(line, '\n') != NULL || feof(f)) {
            if (parse_usec(line, &v))
                last_usec = v;
        }
    }
    if (fgets(line, sizeof(line), f) != NULL)
        apply_tz(line);
    (void)fclose(f);
    return last_usec;
}

bool hs_main_test_clock(const char *path)
{
    struct stat st;

    if (stat(path, &st) != 0)
        return false;
    clock_path = path;
    hs_clock_set_realtime_hook(read_clock);
    return true;
}
