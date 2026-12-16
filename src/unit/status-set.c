/*
 * Exit status sets: parsing, membership, and what the two sets mean.
 *
 * The names are the ones systemd documents, because the point of the keys is
 * that a unit file written for systemd behaves the same here: a bare number is
 * an exit status, a signal may be written with or without `SIG`, and the
 * real-time signals may be named by offset (`RTMIN+3`) instead of by a number
 * that differs between libcs.
 */
#include "helmsman/compat.h"
#include "helmsman/status-set.h"
#include "helmsman/unit.h"

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>

static const struct {
    const char *name;
    int sig;
} signal_names[] = {
    { "HUP", SIGHUP },     { "INT", SIGINT },     { "QUIT", SIGQUIT },
    { "ILL", SIGILL },     { "TRAP", SIGTRAP },   { "ABRT", SIGABRT },
    { "BUS", SIGBUS },     { "FPE", SIGFPE },     { "KILL", SIGKILL },
    { "USR1", SIGUSR1 },   { "SEGV", SIGSEGV },   { "USR2", SIGUSR2 },
    { "PIPE", SIGPIPE },   { "ALRM", SIGALRM },   { "TERM", SIGTERM },
    { "CHLD", SIGCHLD },   { "CONT", SIGCONT },   { "STOP", SIGSTOP },
    { "TSTP", SIGTSTP },   { "TTIN", SIGTTIN },   { "TTOU", SIGTTOU },
    { "URG", SIGURG },     { "XCPU", SIGXCPU },   { "XFSZ", SIGXFSZ },
    { "VTALRM", SIGVTALRM }, { "PROF", SIGPROF }, { "WINCH", SIGWINCH },
    { "IO", SIGIO },       { "PWR", SIGPWR },     { "SYS", SIGSYS },
};

static int signal_named(const char *word);

int hs_signal_by_name(const char *word)
{
    if (!word || word[0] == '\0')
        return -1;
    {
        char *end = NULL;
        long v;

        if (word[0] >= '0' && word[0] <= '9') {
            errno = 0;
            v = strtol(word, &end, 10);
            if (errno == 0 && end != word && *end == '\0' && v >= 1 &&
                v <= 64)
                return (int)v;
            return -1;
        }
    }
    return signal_named(word);
}

/* A small ring, because one log line may name the signal twice (what was sent
 * and what the unit wanted) and a single static buffer would print the same
 * name twice. */
const char *hs_signal_name(int sig)
{
    static char ring[4][24];
    static unsigned turn;
    char *buf = ring[turn++ % 4];
    size_t i;

    for (i = 0; i < sizeof(signal_names) / sizeof(signal_names[0]); i++) {
        if (signal_names[i].sig == sig) {
            (void)snprintf(buf, sizeof(ring[0]), "SIG%s",
                           signal_names[i].name);
            return buf;
        }
    }
    if (sig == SIGRTMIN)
        return "SIGRTMIN";
    if (sig == SIGRTMAX)
        return "SIGRTMAX";
    (void)snprintf(buf, sizeof(ring[0]), "signal %d", sig);
    return buf;
}

static int signal_named(const char *word)
{
    const char *name = word;
    size_t i;

    if (strncmp(name, "SIG", 3) == 0)
        name += 3;
    for (i = 0; i < sizeof(signal_names) / sizeof(signal_names[0]); i++) {
        if (strcmp(name, signal_names[i].name) == 0)
            return signal_names[i].sig;
    }
    /* RTMIN / RTMAX, each optionally offset: the numeric values differ
     * between glibc and musl, so a unit file cannot name them directly. */
    if (strncmp(name, "RTMIN", 5) == 0 || strncmp(name, "RTMAX", 5) == 0) {
        int base = name[3] == 'I' ? SIGRTMIN : SIGRTMAX;
        const char *rest = name + 5;
        char *end = NULL;
        long off;

        if (*rest == '\0')
            return base;
        if (*rest != '+' && *rest != '-')
            return -1;
        errno = 0;
        off = strtol(rest + 1, &end, 10);
        if (errno != 0 || end == rest + 1 || *end != '\0' || off > 64)
            return -1;
        if (*rest == '-')
            off = -off;
        base += (int)off;
        if (base < SIGRTMIN || base > SIGRTMAX)
            return -1;
        return base;
    }
    return -1;
}

static void set_code(struct hs_status_set *set, int code)
{
    set->code[code / 8] |= (unsigned char)(1u << (code % 8));
}

/* Decimal, because that is how a status is written in every other place a
 * status appears (a log line, `$?`, systemd's own parser): `08` and `010` are
 * eight and ten, not a failed octal read. `0x` is still taken as hex -- a
 * unit that wrote it meant a number, and refusing it would only produce a
 * diagnostic about a spelling nobody needed to learn. */
static bool parse_code(const char *word, int *out)
{
    char *end = NULL;
    long v;
    int base = 10;

    if (word[0] == '0' && (word[1] == 'x' || word[1] == 'X'))
        base = 16;
    else if (!(word[0] >= '0' && word[0] <= '9'))
        return false;
    errno = 0;
    v = strtol(word, &end, base);
    if (errno != 0 || end == word || *end != '\0' || v > 255)
        return false;
    *out = (int)v;
    return true;
}

int hs_status_set_parse(struct hs_status_set *set, const char *value,
                        char *err, size_t cap)
{
    struct hs_status_set out;
    const char *p = value;

    if (!set || !value)
        return -EINVAL;
    memset(&out, 0, sizeof(out));
    while (*p) {
        const char *start;
        char word[32];
        size_t len;
        int code;
        int sig;

        if (*p == ' ' || *p == '\t') {
            p++;
            continue;
        }
        start = p;
        while (*p && *p != ' ' && *p != '\t')
            p++;
        len = (size_t)(p - start);
        if (len >= sizeof(word)) {
            if (err && cap > 0)
                (void)snprintf(err, cap,
                               "\"%.*s\" is too long to be a status",
                               (int)len, start);
            return -EINVAL;
        }
        memcpy(word, start, len);
        word[len] = '\0';
        if (parse_code(word, &code)) {
            set_code(&out, code);
            continue;
        }
        sig = hs_signal_by_name(word);
        if (sig > 0 && sig <= 64) {
            out.signal |= UINT64_C(1) << (unsigned)(sig - 1);
            continue;
        }
        if (err && cap > 0)
            (void)snprintf(err, cap,
                           "expected an exit status (0..255) or a signal "
                           "name such as SIGSEGV, not \"%s\"",
                           word);
        return -EINVAL;
    }
    *set = out;
    return 0;
}

bool hs_status_set_has_code(const struct hs_status_set *set, int code)
{
    if (!set || code < 0 || code > 255)
        return false;
    return (set->code[code / 8] & (unsigned char)(1u << (code % 8))) != 0;
}

bool hs_status_set_has_signal(const struct hs_status_set *set, int sig)
{
    if (!set || sig <= 0 || sig > 64)
        return false;
    return (set->signal & (UINT64_C(1) << (unsigned)(sig - 1))) != 0;
}

bool hs_unit_status_is_clean(const struct hs_service_config *cfg, int status)
{
    if (!cfg)
        return false;
    if (WIFEXITED(status)) {
        int code = WEXITSTATUS(status);

        return code == 0 || hs_status_set_has_code(&cfg->success_status, code);
    }
    if (WIFSIGNALED(status)) {
        int sig = WTERMSIG(status);

        if (sig == SIGTERM)
            return true;
        return hs_status_set_has_signal(&cfg->success_status, sig);
    }
    return false;
}

bool hs_unit_status_is_declared_clean(const struct hs_service_config *cfg,
                                      int status)
{
    if (!cfg)
        return false;
    if (WIFEXITED(status))
        return hs_status_set_has_code(&cfg->success_status,
                                      WEXITSTATUS(status));
    if (WIFSIGNALED(status))
        return hs_status_set_has_signal(&cfg->success_status,
                                        WTERMSIG(status));
    return false;
}

bool hs_unit_status_prevents_restart(const struct hs_service_config *cfg,
                                     int status)
{
    if (!cfg)
        return false;
    if (WIFEXITED(status))
        return hs_status_set_has_code(&cfg->restart_prevent_status,
                                      WEXITSTATUS(status));
    if (WIFSIGNALED(status))
        return hs_status_set_has_signal(&cfg->restart_prevent_status,
                                        WTERMSIG(status));
    return false;
}

bool hs_unit_status_forces_restart(const struct hs_service_config *cfg,
                                   int status)
{
    if (!cfg)
        return false;
    if (WIFEXITED(status))
        return hs_status_set_has_code(&cfg->restart_force_status,
                                      WEXITSTATUS(status));
    if (WIFSIGNALED(status))
        return hs_status_set_has_signal(&cfg->restart_force_status,
                                        WTERMSIG(status));
    return false;
}
