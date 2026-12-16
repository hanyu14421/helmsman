/*
 * Type=forking, as far as it can be read on paper: the key is only meaningful
 * with a pid file, and the pid file is only meaningful with the key.
 *
 * The live half -- which process the file names, and whether it is still the
 * one this start produced -- is tests/integration/forking.sh; here is the half
 * a file can be rejected for, plus the two readings the live half is built on.
 */
#include "helmsman/compat.h"
#include "helmsman/proc.h"
#include "helmsman/supervise.h"
#include "helmsman/unit.h"

#include "supervisor-internal.h"

#include "framework/hs_test.h"

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

/* Parse and then check: the "needs a pid file" rule is a combination rule, and
 * combination rules live in the kind check, not in the parser. */
static int load(struct hs_service_config *cfg, struct hs_diag_list *diags,
                const char *text)
{
    int rc = hs_unit_load(text, strlen(text), cfg, diags);

    hs_unit_check_kind(cfg, diags);
    return rc;
}

static bool has_error(struct hs_diag_list *diags, const char *needle)
{
    size_t i;

    for (i = 0; i < diags->count; i++) {
        if (diags->items[i].severity == HS_DIAG_ERROR &&
            strstr(diags->items[i].message, needle) != NULL)
            return true;
    }
    return false;
}

static bool has_warning(struct hs_diag_list *diags, const char *needle)
{
    size_t i;

    for (i = 0; i < diags->count; i++) {
        if (diags->items[i].severity == HS_DIAG_WARN &&
            strstr(diags->items[i].message, needle) != NULL)
            return true;
    }
    return false;
}

static void test_forking_parses(void)
{
    struct hs_service_config cfg;
    struct hs_diag_list diags;

    hs_service_config_init(&cfg);
    HS_EQ_I64(load(&cfg, &diags,
                   "[Service]\nType=forking\nPIDFile=/run/d.pid\n"
                   "ExecStart=/usr/sbin/d\n"),
              0);
    HS_EQ_I64(cfg.type, HS_SVC_TYPE_FORKING);
    HS_EQ_STR(cfg.pid_file, "/run/d.pid");
    HS_EQ_U64(diags.count, 0);
    hs_service_config_free(&cfg);
}

static void test_forking_needs_pidfile(void)
{
    struct hs_service_config cfg;
    struct hs_diag_list diags;

    hs_service_config_init(&cfg);
    HS_EQ_I64(load(&cfg, &diags,
                   "[Service]\nType=forking\nExecStart=/usr/sbin/d\n"),
              0);
    HS_CHECK_MSG(diags.errors > 0, "a forking unit without PIDFile= was taken");
    HS_CHECK_MSG(has_error(&diags, "Type=forking needs PIDFile="),
                 "the refusal does not name the missing key");
    hs_service_config_free(&cfg);
}

static void test_pidfile_must_be_absolute(void)
{
    struct hs_service_config cfg;
    struct hs_diag_list diags;

    hs_service_config_init(&cfg);
    HS_EQ_I64(load(&cfg, &diags,
                   "[Service]\nType=forking\nPIDFile=d.pid\n"
                   "ExecStart=/usr/sbin/d\n"),
              0);
    HS_CHECK_MSG(has_error(&diags, "absolute"),
                 "a relative PIDFile= was accepted: it is resolved by whoever "
                 "chdir()s, not by the unit");
    hs_service_config_free(&cfg);
}

static void test_pidfile_without_forking_warns(void)
{
    struct hs_service_config cfg;
    struct hs_diag_list diags;

    hs_service_config_init(&cfg);
    /* Legal, and useless here: naming it is not the same as reading it, and a
     * unit that expects the file to be honoured should be told it is not. */
    HS_EQ_I64(load(&cfg, &diags,
                   "[Service]\nType=simple\nPIDFile=/run/d.pid\n"
                   "ExecStart=/usr/sbin/d\n"),
              0);
    HS_CHECK_MSG(has_warning(&diags, "PIDFile= is read only for Type=forking"),
                 "a PIDFile= nobody reads was accepted in silence");
    hs_service_config_free(&cfg);
}

static void test_start_ticks(void)
{
    unsigned long long now = 0;
    unsigned long long one = 0;

    /* Our own start time, and the one of a process older than us: pid 1 is
     * never younger than the test, so the two numbers must hold that order.
     * This is the comparison the forking guard is made of. */
    HS_EQ_I64(hs_proc_start_ticks(getpid(), &now), 0);
    HS_CHECK_MSG(now > 0, "no start time for our own pid");
    if (hs_proc_start_ticks(1, &one) == 0)
        HS_CHECK_MSG(one <= now, "pid 1 is not older than the test");
    HS_EQ_I64(hs_proc_start_ticks(0, &one), -EINVAL);
}

/* A process that has exited and has not been reaped is still a process with a
 * start time: /proc/<pid>/stat is there until the parent collects it, and a
 * launcher that exits 0 is forking's normal shape -- it is a zombie by design,
 * and its start time is the bound everything else is compared against. So this
 * call must answer for a zombie, and a caller that must not adopt a dead
 * process has to look at the state itself (see the header). A "zombie is not a
 * process" rule here turned eight concurrent runs of the integration script
 * into five, which is how this test came to exist. */
static void test_a_zombie_still_answers(void)
{
    unsigned long long ticks = 0;
    int status = 0;
    pid_t child;

    child = fork();
    if (child < 0)
        HS_SKIP("could not fork");
    if (child == 0) {
        _exit(0);
    }
    /* Wait for it to be gone without collecting it: waitpid(WNOWAIT) leaves
     * the zombie in place, which is exactly the state being asked about. */
    if (waitpid(child, &status, WNOWAIT) != child)
        HS_SKIP("could not wait without reaping");
    HS_EQ_I64(hs_proc_start_ticks(child, &ticks), 0);
    HS_CHECK_MSG(ticks > 0, "the zombie's start time read as zero");
    HS_EQ_I64(waitpid(child, &status, 0), child);
    /* Collected: now the same number names nobody. */
    HS_CHECK(hs_proc_start_ticks(child, &ticks) != 0);
}

static void test_start_ticks_of_a_dead_pid(void)
{
    unsigned long long ticks = 0;

    /* No process has this number, and the answer must be a refusal rather than
     * a zero some caller mistakes for "began at boot". */
    HS_CHECK(hs_proc_start_ticks(0x7ffffff0, &ticks) != 0);
}

/* The start-side decision, without a process: a generation that could not read
 * its own start time has nothing to bind a pid file to, and the fallback it
 * must not take is "the pid exists, so it is mine" -- that is precisely the
 * earlier generation's file being adopted. */
static void test_bind_needs_a_start_time(void)
{
    HS_EQ_I64(hs_forking_bind(0, 12345), HS_FORKING_PID_UNBOUND);
    HS_EQ_I64(hs_forking_bind(0, 0), HS_FORKING_PID_UNBOUND);
    HS_EQ_I64(hs_forking_bind(500, 499), HS_FORKING_PID_OTHER);
    HS_EQ_I64(hs_forking_bind(500, 500), HS_FORKING_PID_MAIN);
    HS_EQ_I64(hs_forking_bind(500, 501), HS_FORKING_PID_MAIN);
    /* A pid that began at the first tick of the boot is older than every
     * launcher this manager will ever fork, so it is a stranger even though
     * its number is nonzero. */
    HS_EQ_I64(hs_forking_bind(1, 0), HS_FORKING_PID_OTHER);
}

static void test_check_main_without_a_process(void)
{
    struct hs_service svc;

    /* "The unit has no process" is a state the stop path asks about, and the
     * answer is the same one a dead pid gets: nobody to signal. */
    memset(&svc, 0, sizeof(svc));
    HS_EQ_I64(hs_forking_check_main(NULL), HS_FORKING_PID_GONE);
    HS_EQ_I64(hs_forking_check_main(&svc), HS_FORKING_PID_GONE);
    hs_forking_forget(NULL); /* a service that never had a generation */
}

/* Write `text` to a file of our own and read it back the way a start would:
 * one answer per shape of file, because "not yet" and "wrong" have to be told
 * apart before anybody is signalled. */
static int read_back(const char *text, pid_t *out)
{
    char path[] = "/tmp/hs-pidfile-XXXXXX";
    int fd = mkstemp(path);
    int rc;

    if (fd < 0)
        return -errno;
    if (text && *text != '\0' && write(fd, text, strlen(text)) < 0) {
        int e = errno;

        close(fd);
        unlink(path);
        return -e;
    }
    close(fd);
    rc = hs_forking_read_pid(path, out);
    unlink(path);
    return rc;
}

static void test_pidfile_parsing(void)
{
    pid_t pid = -1;

    HS_EQ_I64(read_back("12345\n", &pid), 0);
    HS_EQ_I64(pid, 12345);
    HS_EQ_I64(read_back("  42  \n", &pid), 0);
    HS_EQ_I64(pid, 42);
    /* Created and not yet written: a moment away from an answer. */
    HS_EQ_I64(read_back("", &pid), -EAGAIN);
    HS_EQ_I64(read_back("\n ", &pid), -EAGAIN);
    /* Not pids: zero, negative, above what the kernel can hand out, a word,
     * and two numbers -- the last one because picking the first is guessing. */
    HS_EQ_I64(read_back("0\n", &pid), -EINVAL);
    HS_EQ_I64(read_back("-5\n", &pid), -EINVAL);
    HS_EQ_I64(read_back("99999999\n", &pid), -EINVAL);
    HS_EQ_I64(read_back("abc\n", &pid), -EINVAL);
    HS_EQ_I64(read_back("12 34\n", &pid), -EINVAL);
    HS_EQ_I64(hs_forking_read_pid("/nonexistent/pid", &pid), -ENOENT);
}

/* The same rules, at the edges a daemon can actually land on: the shapes a
 * writer produces by accident (no newline, CRLF, a stray tab) are accepted,
 * and the shapes that mean somebody else wrote the file are not. */
static void test_pidfile_parsing_edges(void)
{
    char big[201];
    pid_t pid = -1;
    size_t i;

    /* No trailing newline at all: a `printf %d` into the file, not `echo`. */
    HS_EQ_I64(read_back("4321", &pid), 0);
    HS_EQ_I64(pid, 4321);
    /* A file written on the wrong line ending still holds one number. */
    HS_EQ_I64(read_back("4321\r\n", &pid), 0);
    HS_EQ_I64(pid, 4321);
    HS_EQ_I64(read_back("\t4321\t\n", &pid), 0);
    HS_EQ_I64(pid, 4321);
    /* Leading zeros are padding, not a different number. */
    HS_EQ_I64(read_back("00004321\n", &pid), 0);
    HS_EQ_I64(pid, 4321);
    /* The two ends of pid_max: the value itself is a pid the kernel can hand
     * out, one above it is a number no process can have. */
    HS_EQ_I64(read_back("4194304\n", &pid), 0);
    HS_EQ_I64(pid, 4194304);
    HS_EQ_I64(read_back("4194305\n", &pid), -EINVAL);
    /* A number glued to a word is not a pid: `123abc` must not read as 123. */
    HS_EQ_I64(read_back("123abc\n", &pid), -EINVAL);
    HS_EQ_I64(read_back("42\n43\n", &pid), -EINVAL);
    /* Longer than the read bound: the manager must stop reading, and what it
     * stopped at is not a pid. */
    for (i = 0; i < sizeof(big) - 2; i++)
        big[i] = '9';
    big[sizeof(big) - 2] = '\n';
    big[sizeof(big) - 1] = '\0';
    HS_EQ_I64(read_back(big, &pid), -EFBIG);
    /* Not a file at all, a device, and a FIFO: none of them can ever hold a
     * pid, and the two that a reader could wait on (a FIFO with no writer, a
     * device that answers slowly) are refused before any read. /dev/zero is
     * the one that would read forever without a bound. */
    HS_EQ_I64(hs_forking_read_pid("/tmp", &pid), -ENOTSUP);
    HS_EQ_I64(hs_forking_read_pid("/dev/zero", &pid), -ENOTSUP);
    {
        char fifo[] = "/tmp/hs-pidfile-fifo-XXXXXX";

        if (mkstemp(fifo) < 0)
            HS_SKIP("could not make a temporary name");
        unlink(fifo);
        if (mkfifo(fifo, 0600) != 0) {
            HS_SKIP("could not make a FIFO");
        } else {
            /* If this call blocks, the suite times out: that is the failure,
             * and it is the one the manager would take with it. */
            HS_EQ_I64(hs_forking_read_pid(fifo, &pid), -ENOTSUP);
            unlink(fifo);
        }
    }
}

/* A symlink is where the file is, not what it is: the check is on the thing
 * the open landed on, so a unit that keeps its pid file behind a stable name
 * and repoints it is served, and a link to /dev/zero is still refused. */
static void test_a_symlink_is_read_through(void)
{
    char target[] = "/tmp/hs-pidfile-target-XXXXXX";
    char link[] = "/tmp/hs-pidfile-link-XXXXXX";
    pid_t pid = -1;
    int fd;

    fd = mkstemp(target);
    if (fd < 0)
        HS_SKIP("could not make a temporary file");
    if (write(fd, "4321\n", 5) < 0) {
        close(fd);
        unlink(target);
        HS_SKIP("could not write the temporary file");
    }
    close(fd);
    /* mkstemp makes the name; the link needs a name of its own that does not
     * exist yet, so take one and remove it again. */
    fd = mkstemp(link);
    if (fd < 0) {
        unlink(target);
        HS_SKIP("could not make a temporary name");
    }
    close(fd);
    unlink(link);
    if (symlink(target, link) != 0) {
        unlink(target);
        HS_SKIP("could not make a symlink");
    }
    HS_EQ_I64(hs_forking_read_pid(link, &pid), 0);
    HS_EQ_I64(pid, 4321);
    unlink(link);
    /* The same link, pointing at something that can never hold a pid. */
    if (symlink("/dev/zero", link) == 0) {
        HS_EQ_I64(hs_forking_read_pid(link, &pid), -ENOTSUP);
        unlink(link);
    }
    unlink(target);
}

/* A socket cannot even be opened: open(2) answers ENXIO, one step before the
 * fstat that would have called it a socket. What matters is that the answer is
 * final -- not in the set the start waits on -- and that it arrives without
 * blocking, because this runs on the manager's loop. */
static void test_a_socket_is_refused(void)
{
    struct sockaddr_un addr;
    char path[] = "/tmp/hs-pidfile-sock-XXXXXX";
    pid_t pid = -1;
    int fd;
    int rc;

    fd = mkstemp(path);
    if (fd < 0)
        HS_SKIP("could not make a temporary name");
    close(fd);
    unlink(path);
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    if (strlen(path) >= sizeof(addr.sun_path))
        HS_SKIP("temporary path too long for a socket");
    strcpy(addr.sun_path, path);
    fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0)
        HS_SKIP("could not make a socket");
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        close(fd);
        HS_SKIP("could not bind the socket");
    }
    rc = hs_forking_read_pid(path, &pid);
    close(fd);
    unlink(path);
    HS_CHECK_MSG(rc != 0, "a socket was read as a pid file");
    HS_CHECK_MSG(rc != -ENOENT && rc != -EACCES && rc != -EAGAIN,
                 "a socket answered 'not yet': the start would wait for it");
}

/* "Cannot read it yet" and "cannot read it ever" are different answers, and
 * only the first one is a start that may keep waiting. */
static void test_pidfile_unreadable_is_not_a_wait(void)
{
    char dir[] = "/tmp/hs-pidfile-dir-XXXXXX";
    pid_t pid = -1;
    int rc;

    if (!mkdtemp(dir))
        HS_SKIP("could not make a directory");
    rc = hs_forking_read_pid(dir, &pid);
    rmdir(dir);
    HS_CHECK_MSG(rc != -ENOENT && rc != -EACCES && rc != -EAGAIN,
                 "a path that can never hold a pid answered 'not yet'");
}

/* The identity comparison, against a real process: the number is read from the
 * same field both times, so "the same process" is equality and nothing else. */
static void test_check_main_is_exact(void)
{
    struct hs_service svc;
    unsigned long long ticks = 0;
    pid_t child;

    child = fork();
    if (child < 0)
        HS_SKIP("could not fork");
    if (child == 0) {
        for (;;)
            pause();
    }
    HS_EQ_I64(hs_proc_start_ticks(child, &ticks), 0);
    memset(&svc, 0, sizeof(svc));
    svc.pid = child;
    svc.main_start_ticks = ticks;
    HS_EQ_I64(hs_forking_check_main(&svc), HS_FORKING_PID_MAIN);
    /* One tick younger than the process that holds the number: the number was
     * handed out again, or the file is from another run. */
    svc.main_start_ticks = ticks + 1;
    HS_EQ_I64(hs_forking_check_main(&svc), HS_FORKING_PID_OTHER);
    /* No recorded identity: forking is still STARTING, and the pid is the
     * launcher this manager forked, so the stop is asking for it to be ended. */
    svc.main_start_ticks = 0;
    HS_EQ_I64(hs_forking_check_main(&svc), HS_FORKING_PID_MAIN);
    /* Reaped: the number names nobody, whatever it was recorded as. */
    kill(child, SIGKILL);
    waitpid(child, NULL, 0);
    svc.main_start_ticks = ticks;
    HS_EQ_I64(hs_forking_check_main(&svc), HS_FORKING_PID_GONE);
}

/* A new generation is not the old one: the identity of the process that took
 * over must not survive into the next start, or that start's own daemon would
 * be refused at stop time. */
static void test_forget_clears_generation(void)
{
    struct hs_service svc;

    memset(&svc, 0, sizeof(svc));
    svc.main_start_ticks = 12345;
    hs_forking_forget(&svc);
    HS_EQ_U64(svc.main_start_ticks, 0);
    HS_NULL(svc.pidfile_timer);
}

/* Accept=yes hands the instance a connection and calls that the unit; a
 * forking unit's unit is a daemon behind a pid file. The two cannot both be
 * true, and the refusal is at load time rather than at the first connection. */
static void test_accept_yes_is_refused(void)
{
    struct hs_service_config cfg;
    struct hs_diag_list diags;

    hs_service_config_init(&cfg);
    HS_EQ_I64(load(&cfg, &diags,
                   "[Service]\nType=forking\nPIDFile=/run/d.pid\n"
                   "ExecStart=/usr/sbin/d\n"),
              0);
    /* Accept= is a .socket key; what reaches the service is the loader's
     * decision to hand an accepted connection to it, which this test sets by
     * hand rather than by inventing a .socket unit. */
    cfg.accept_connections = true;
    hs_unit_check_kind(&cfg, &diags);
    HS_CHECK_MSG(has_error(&diags, "Accept=yes"),
                 "a forking unit with Accept=yes was taken");
    hs_service_config_free(&cfg);
}

int main(int argc, char **argv)
{
    static const struct hs_test_case cases[] = {
        { "forking parses", test_forking_parses },
        { "forking needs pidfile", test_forking_needs_pidfile },
        { "pidfile absolute", test_pidfile_must_be_absolute },
        { "pidfile without forking", test_pidfile_without_forking_warns },
        { "start ticks", test_start_ticks },
        { "start ticks dead pid", test_start_ticks_of_a_dead_pid },
        { "bind needs a start time", test_bind_needs_a_start_time },
        { "a symlink is read through", test_a_symlink_is_read_through },
        { "a socket is refused", test_a_socket_is_refused },
        { "a zombie still answers", test_a_zombie_still_answers },
        { "pidfile parsing", test_pidfile_parsing },
        { "pidfile parsing edges", test_pidfile_parsing_edges },
        { "pidfile unreadable", test_pidfile_unreadable_is_not_a_wait },
        { "check main is exact", test_check_main_is_exact },
        { "forget clears generation", test_forget_clears_generation },
        { "accept=yes refused", test_accept_yes_is_refused },
        { "check main without a process", test_check_main_without_a_process },
    };

    return hs_test_run(cases, sizeof(cases) / sizeof(cases[0]), argc, argv);
}
