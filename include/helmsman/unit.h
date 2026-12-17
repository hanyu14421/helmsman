/*
 * Unit files: systemd-style INI syntax, our own field set.
 *
 * One field table (src/unit/field.c) drives three consumers: the loader, the
 * checker's diagnostics, and the help text. A field that is not in the table
 * cannot be loaded, cannot be documented and cannot be suggested — they cannot
 * drift apart because there is only one list.
 */
#ifndef HELMSMAN_UNIT_H
#define HELMSMAN_UNIT_H

#include "helmsman/compat.h"
#include "helmsman/status-set.h"

/* mode_t: DirectoryMode= is a mode, not a string. */
#include <sys/types.h>
/* UINT64_MAX: HS_START_TIMEOUT_UNSET is one of the three answers. */
#include <stdint.h>

/* ---- INI -------------------------------------------------------------- */

struct hs_ini_entry {
    char *section;
    char *key;
    char *value;
    unsigned lineno;
    /* Where [section] was written. A section has no entry of its own, so
     * without this a diagnostic about the section can only point at the first
     * key under it -- the wrong line, and the wrong line is why people stop
     * trusting diagnostics. */
    unsigned section_lineno;
};

struct hs_ini {
    struct hs_ini_entry *entries;
    size_t count;
    size_t cap;
};

struct hs_ini_error {
    unsigned lineno;
    char message[192];
};

/*
 * Parse text into entries. Keys and values are copies; sections are copies too.
 * Returns 0 on success, or a negative errno with `err` filled in.
 * A parse error is -EINVAL; allocation failure is -ENOMEM.
 */
int hs_ini_parse(const char *text, size_t len, struct hs_ini *out,
                 struct hs_ini_error *err);
void hs_ini_free(struct hs_ini *ini);

/* ---- configuration ---------------------------------------------------- */

/*
 * What a unit file is. The suffix decides, exactly as the name implies:
 * "sshd.socket" is a socket unit, and there is no key inside a file that can
 * turn it into a service.
 */
/* One bit per section name the loader knows. */
#define HS_SECTION_UNIT (1u << 0)
#define HS_SECTION_SERVICE (1u << 1)
#define HS_SECTION_SOCKET (1u << 2)
#define HS_SECTION_TIMER (1u << 3)
#define HS_SECTION_MOUNT (1u << 4)
#define HS_SECTION_INSTALL (1u << 5)

enum hs_unit_kind {
    HS_UNIT_SERVICE = 0,
    HS_UNIT_SOCKET,
    /* No process of its own: it starts the service of the same name when a
     * trigger comes due. */
    HS_UNIT_TIMER,
    /* No process and no address: a mount(2) or swapon(2) the manager keeps
     * track of. .mount and .swap are the same kind (DESIGN 10.5). */
    HS_UNIT_MOUNT,
};

enum hs_service_type {
    HS_SVC_TYPE_SIMPLE = 0,
    /* Same contract as simple in this implementation: the spawn waits for
     * execve() to be confirmed before the unit is started, so "simple" was
     * already exec's meaning. Kept as its own value so units written for
     * systemd's distinction load unchanged and `cat` reports what was
     * written. */
    HS_SVC_TYPE_EXEC,
    HS_SVC_TYPE_ONESHOT,
    HS_SVC_TYPE_INTERNAL,
    /* STARTING until the process says READY=1 on $NOTIFY_SOCKET: the only
     * type whose "up" is the program's opinion rather than the fork's return. */
    HS_SVC_TYPE_NOTIFY,
    /* The program forks a daemon and the one it started exits: "up" is the
     * daemon the unit names in PIDFile=, verified by identity, not the exit of
     * the launcher. See docs/DESIGN.md 10.0.10. */
    HS_SVC_TYPE_FORKING,
};

/* StandardInput= values. `tty`, `data` and `socket` are not here: the first
 * needs the console handoff a later design owns, the other two are ways to
 * hand a process bytes the manager does not have. */
enum hs_stdin_target {
    /* /dev/null: the default, and the only safe one. A service that inherits
     * the manager's descriptor reads whatever the manager was reading --
     * a serial console line, a control client's pipe -- and steals it. */
    HS_STDIN_NULL = 0,
    /* The manager's own descriptor. Named rather than defaulted so the old
     * behavior stays reachable for the one unit that wants it. */
    HS_STDIN_INHERIT,
    /* A file, opened read-only. */
    HS_STDIN_FILE,
};

enum hs_restart_policy {
    HS_RESTART_NO = 0,
    HS_RESTART_ON_FAILURE,
    HS_RESTART_ALWAYS,
};

/* StandardOutput= values, with systemd's meaning: file: truncates, append:
 * appends. There is deliberately no LogFile= key -- one statement, one key. */
enum hs_log_target {
    HS_LOG_NONE = 0,
    HS_LOG_CONSOLE,
    HS_LOG_FILE,       /* append:/path */
    HS_LOG_FILE_TRUNC, /* file:/path */
    HS_LOG_PIPE,       /* the manager captures it, for `catlog` */
};

/* Growable string vector; every array field in a config is one of these. */
struct hs_strvec {
    char **items;
    size_t len;
};

/* Most arguments a single Run= may carry. */
#define HS_EXEC_MAX_ARGS 32

/* A command line split into argv. One allocation holds every argument; argv
 * is NULL-terminated, so it can go straight to execv(). */
struct hs_cmdline {
    char *buf;
    char *argv[HS_EXEC_MAX_ARGS + 1];
    size_t argc;
};

/* ---- kill mode -------------------------------------------------------- */

/* `control-group` is the process group the service leads. It is not a cgroup:
 * see kill-mode.h for why that distinction is not hidden. */
enum hs_kill_mode {
    HS_KILL_PROCESS = 0,   /* the main process only */
    HS_KILL_CONTROL_GROUP, /* the whole process group, from the first signal */
    HS_KILL_MIXED,         /* main process first, the group at the deadline */
    HS_KILL_NONE,          /* nothing at the first step, the group at the end */
};

#define HS_UMASK_UNSET 0xFFFFFFFFu

struct hs_service_config {
    /* [Unit] */
    char *description;
    struct hs_strvec after;
    struct hs_strvec before;
    struct hs_strvec requires;
    struct hs_strvec binds_to;
    struct hs_strvec part_of;
    struct hs_strvec wants;
    struct hs_strvec depends_ms;
    /* Not names but paths: resolved into units when the graph is built, by
     * escaping each path the way a mount unit's name escapes its Where=. */
    struct hs_strvec requires_mounts_for;
    /* A unit that may not run beside this one: starting either stops the
     * other. One declaration is enough -- the link is made both ways, because
     * "these two cannot both be up" is not a direction. */
    struct hs_strvec conflicts;
    /* What to start when this one ends: OnFailure= when the end was a failure,
     * OnSuccess= when it was not. Both are triggers, not dependencies: the
     * unit they name failing changes nothing about this one's own verdict. */
    struct hs_strvec on_failure;
    struct hs_strvec on_success;
    /* dinit's chain-to: the unit to start when this one ends, whichever way it
     * ended. One name and one edge, where OnSuccess= and OnFailure= answer the
     * same question in two keys. Not a dependency: the named unit failing
     * changes nothing about this one, which is already gone. */
    char *chain_to;

    /* [Service] */
    enum hs_service_type type;
    char *exec_start;      /* the line as written, for status */
    struct hs_cmdline cmd; /* exec_start split, built at load time */
    /* RunBefore=: one command per line, run in order before exec_start.
     * Kept as written and split at spawn time -- each line is a separate
     * short-lived child, so splitting early would buy nothing. */
    struct hs_strvec exec_start_pre;
    /* RunAfter=: one command per line, run in order after the main
     * process is up. For oneshot the unit is not reported started until the
     * list is spent, so "started" still means "everything it had to do at
     * start-up is done". For simple and notify the service is already
     * running, and a failing command takes it down -- the start's promise was
     * broken, and leaving it up would hide that. */
    struct hs_strvec exec_start_post;
    /* RunStopPost=: one command per line, run in order every time the unit
     * reaches stopped -- clean exit, crash, failed start, requested stop. It
     * is the tail of a stop, not part of the stop: nothing waits on it except
     * the manager's own decision that it has nothing left running. */
    struct hs_strvec exec_stop_post;
    char *exec_stop;       /* optional; run before the process is signalled */
    char *exec_reload;     /* optional; run instead of restarting the process */
    struct hs_cmdline cmd_reload;
    struct hs_cmdline cmd_stop;
    char *working_directory;
    /* Who the forked program becomes before exec. NULL is the manager's own
     * identity, which for PID 1 means root; naming them is the whole point of
     * the keys, so "set to root" and "not set" stay distinguishable. */
    char *exec_user;
    char *exec_group;
    /* KillMode=: which processes a stop reaches. `process` is dinit's
     * behavior and this manager's default; `control-group` is systemd's
     * default and means the process group the service leads. */
    enum hs_kill_mode kill_mode;
    /* Limit*: both the soft and the hard limit. HS_LIMIT_UNSET means "leave
     * the manager's alone" and HS_LIMIT_INFINITY is the keys' own `infinity`;
     * zero is a real value (no core file at all is the common use of
     * LimitCORE=), so it cannot also be the "unset" marker. The table in
     * rlimit.c walks them; a new key is one line there and one in the field
     * table. */
    int64_t limit_nofile;
    int64_t limit_nproc;
    int64_t limit_core;
    int64_t limit_as;
    int64_t limit_memlock;
    int64_t limit_stack;
    /* Nice= and OOMScoreAdjust=: where the kernel puts this process among the
     * others, and how willing it is to be the one killed under memory
     * pressure. HS_TUNE_UNSET because 0 is a meaningful nice (the default)
     * and a meaningful oom_score_adj. */
    long nice;
    long oom_score_adj;
    /* UMask=: the file-mode mask the service's own files are created under.
     * HS_UMASK_UNSET because 0000 is a real mask ("everything the program asks
     * for"), so zero cannot double as "not named". */
    unsigned umask_mode;
    char *log_file;
    /* PIDFile=: where a forking service's daemon writes its pid. Required by
     * Ready=pid and meaningless without it, because the launcher's exit
     * says nothing about which process is now the unit. */
    char *pid_file;
    /* StandardInput=: what the service reads on fd 0. Its own path, like
     * log_file, because `file:` names one file. */
    enum hs_stdin_target stdin_type;
    char *stdin_file;
    /* RuntimeDirectory= / StateDirectory=: directories the manager makes
     * before RunBefore= and, for the runtime ones, removes when the unit
     * finally stops. Names are relative and resolved under the manager's
     * runtime and state roots; the absolute paths also become $RUNTIME_DIRECTORY
     * and $STATE_DIRECTORY in the service's environment. */
    struct hs_strvec runtime_directory;
    struct hs_strvec state_directory;
    struct hs_strvec cache_directory;
    struct hs_strvec logs_directory;
    /* The modes of the directories above, octal, default 0755. The same mode
     * applies to every directory of the list, as in systemd. */
    unsigned runtime_directory_mode;
    unsigned state_directory_mode;
    unsigned cache_directory_mode;
    unsigned logs_directory_mode;
    struct hs_strvec environment;
    /* [Service] EnvironmentFile=: files of KEY=value lines, read at start and
     * applied after Environment= so a file can override a written default.
     * A leading "-" makes a missing file fine; without it, a start that cannot
     * read what the unit says it needs is a failed start. */
    struct hs_strvec environment_file;
    enum hs_unit_kind kind;
    enum hs_restart_policy restart;
    enum hs_log_target log_type;
    uint64_t restart_delay_ms;
    /* A run at least this long is not part of a restart burst: the counter
     * goes back to zero before the policy reads it. */
    uint64_t restart_interval_ms;
    /* TimeoutStartSec=, tri-state: UNSET means the default budget, 0 means no
     * deadline. The two are different answers and one shape cannot be allowed
     * to quietly turn the second into the first. */
    uint64_t start_timeout_ms;
    uint64_t stop_timeout_ms;
    /* KillSignal=: what a stop sends before the escalation. Default SIGTERM.
     * The escalation itself is always SIGKILL -- a stop that can be configured
     * to never end is a stop that hangs the machine. */
    int kill_signal;
    /* WatchdogSec=: how long a started service may go without WATCHDOG=1 on
     * its readiness socket before it is ended as not answering. 0 is off. */
    uint64_t watchdog_ms;
    /* SuccessExitStatus=: statuses that end the process cleanly on top of the
     * default (exit 0, death by SIGTERM). A clean end is not a failure, so
     * Restart=on-failure leaves it alone. */
    struct hs_status_set success_status;
    /* RestartPreventExitStatus=: statuses that veto a restart whatever
     * Restart= says. The unit asked for this end; coming back would undo it. */
    struct hs_status_set restart_prevent_status;
    /* RestartForceExitStatus=: statuses that ask for a restart even when the
     * end looks clean. It makes a chosen end read as a failure for Restart=;
     * it does not overrule Restart=no, and RestartPreventExitStatus= still
     * wins when a status is in both sets (see field.c). */
    struct hs_status_set restart_force_status;
    long restart_limit;
    bool auto_start;
    bool run_as_console;
    /* ExportPasswdVars=: hand the program the identity it was given -- USER,
     * LOGNAME, HOME, SHELL, UID, GID -- in the layer between the manager's
     * environment and the unit's own Environment=. On by default: a service
     * that reads $HOME to find its configuration must find the user's, and a
     * program that checks $UID must see the id it actually runs as. SHELL is
     * the one key that can also be taken away: an entry without a shell gets
     * the manager's inherited SHELL= removed rather than left in place. */
    bool export_passwd_vars;
    /* Stay=: a oneshot that exits 0 stays "started" with no
     * process, until it is stopped on purpose. Its RunStop= is then the
     * only thing that ever undoes what it did. */
    bool remain_after_exit;

    /* [Socket]: the addresses a socket unit listens on. Kept as written --
     * resolution happens at activation, so a name that does not resolve yet
     * does not poison the unit file. */
    struct hs_strvec listen_stream;
    struct hs_strvec listen_datagram;
    /* SocketMode= as a file mode, default 0600: a listener the manager
     * creates is a privileged object until the unit says otherwise. */
    unsigned socket_mode;
    /* Owner of a Unix socket file. Empty means "whoever the manager is". */
    char *socket_user;
    char *socket_group;
    /* [Socket] Service=: what to start on a connection. NULL means the
     * service of the same name. */
    char *service;
    /* SO_REUSEPORT, IP_FREEBIND, SO_PASSCRED. Each is meaningful on one
     * address family and silently inert on the other. */
    bool reuse_port;
    bool free_bind;
    bool pass_credentials;
    /* [Socket] Accept=: one instance of the service per connection, each
     * handed the connection on stdin and stdout, instead of one listener
     * inherited by the service. Two execution models, not one flag: a
     * connection is not "a reason to start the service", it is a unit. */
    bool accept_connections;
    /* [Socket] MaxConnections=: how many instances may run at once. 0 means
     * no limit. Ignored without Accept=yes. */
    long max_connections;
    /* Set when the file had a [Socket] section: what a unit of another kind
     * must not have, whatever keys it used. */
    bool socket_seen;

    /* [Timer]: offsets in milliseconds from their reference point, and the
     * calendar expressions. UINT64_MAX means "this trigger was not set",
     * because zero is a legal offset. */
    uint64_t on_boot_ms;
    uint64_t on_active_ms;
    uint64_t on_unit_active_ms;
    uint64_t on_unit_inactive_ms;
    struct hs_strvec on_calendar;

    /* Whether a calendar trigger missed while the manager was down is made up
     * for on the next start. Only meaningful with OnCalendar=: a monotonic
     * offset has no "while the machine was off" to speak of. */
    bool persistent;

    /* The wake-up window. Zero accuracy means "wake exactly when due", which
     * is deliberately not systemd's default: a `OnActiveSec=1` that quietly
     * becomes sixty seconds is a surprise nobody asked for. */
    uint64_t accuracy_ms;
    uint64_t randomized_delay_ms;

    /* [Timer] Unit=: what to start when the trigger fires. NULL means the
     * service of the same name, which is the case worth optimizing because it
     * is almost all of them. */
    char *unit;

    /* [Mount] (and [Mount] of a .swap unit, which is the same section).
     * `where` is the mount point and the unit's identity; a swap unit has no
     * mount point and is named after `what`. */
    char *mount_what;
    char *mount_where;
    char *mount_type;
    char *mount_options;
    /* EBUSY on stop may be answered with MNT_DETACH. Only stop: a shutdown
     * that honored "no" would let one unit strand the whole machine. */
    bool mount_lazy_unmount;
    /* MNT_FORCE, which only NFS honours; elsewhere the kernel answers EINVAL
     * and that is recorded as it happened. */
    bool mount_force_unmount;
    /* An option we do not know, without '=', is refused unless this is set:
     * dropping `nosymfollow` silently mounts something wider than asked. */
    bool mount_sloppy;
    /* The mode of a mount point this unit creates, not of the mounts it finds. */
    mode_t mount_directory_mode;
    /* How long to keep retrying while `what` resolves to nothing, in
     * milliseconds, 100ms at a time. Zero means ask once. */
    uint64_t mount_device_wait_ms;
    /* Set when the file had a [Mount] section, like socket_seen: the section
     * is the file's claim about what it is, whatever keys it ended up with. */
    bool mount_seen;

    /* Which sections the file actually had. socket_seen answers the one
     * question the socket rules ask; a mount unit has to reject [Service]
     * keys that a service unit would never mention, so it needs the set. */
    unsigned sections;

    /* [Install] */
    struct hs_strvec wanted_by;
};

/* Split a command line into arguments the way systemd mostly does: double
 * quotes group, single quotes group literally, and a backslash escapes the
 * next character. Returns 0, -EINVAL with a message for an unterminated
 * quote or a missing program. */
int hs_cmdline_split(const char *command, struct hs_cmdline *out,
                     char *err, size_t cap);

void hs_service_config_init(struct hs_service_config *cfg);
void hs_service_config_free(struct hs_service_config *cfg);
/* Deep copy: every string, vector and split command line is duplicated. On
 * failure `dst` is left freed-and-empty, never half aliasing `src`. */
int hs_service_config_clone(struct hs_service_config *dst,
                            const struct hs_service_config *src);

/* ---- resource limits -------------------------------------------------- */

/* A limit that was not named: the key is absent, the manager's value stays. */
#define HS_LIMIT_UNSET    (-1)
/* TimeoutStartSec= has three answers, and 0 is one of them. The value nobody
 * wrote is this one. */
#define HS_START_TIMEOUT_UNSET UINT64_MAX
/* `infinity`: stored as a marker, turned into RLIM_INFINITY at setrlimit(). */
#define HS_LIMIT_INFINITY (-2)

/* ---- field table ------------------------------------------------------ */

enum hs_field_kind {
    HS_FIELD_STRING = 0,
    HS_FIELD_BOOL,
    HS_FIELD_INT,
    HS_FIELD_DURATION,
    HS_FIELD_STDOUT,
    /* StandardInput=: its own kind because the values are its own, and
     * `file:` carries a path the target field stores beside the enum. */
    HS_FIELD_STDIN,
    HS_FIELD_ENUM,
    HS_FIELD_STRVEC,
    /* A file mode: octal, with the two words the earlier boolean spelling
     * used still understood. */
    HS_FIELD_MODE,
    /* A set of wait statuses: numbers and signal names, applied into a
     * struct hs_status_set rather than a scalar. */
    HS_FIELD_STATUS_SET,
    /* One signal, by the same names a status set takes. */
    HS_FIELD_SIGNAL,
    /* A resource limit: a number, or the word "infinity". */
    HS_FIELD_LIMIT,
    /* Order=after a, before b: one key, two directions, its own grammar. */
    HS_FIELD_ORDER,
};

struct hs_field_choice {
    const char *name;
    int value;
};

/* Which dialect the key's *semantics* come from. The spelling is always
 * systemd's; this says whose meaning the name carries here. `diverges` is the
 * one sentence a systemd user must read before trusting the name, and it is
 * printed by `helmsman-check --fields` next to the key -- the same text the
 * difference table in DESIGN restates, so the two cannot drift apart unnoticed
 * (tools/check-semantics-doc.py compares them). */
enum hs_field_origin {
    HS_FIELD_FROM_SYSTEMD = 0,
    HS_FIELD_FROM_DINIT,
    HS_FIELD_OWN,
};

struct hs_field {
    const char *section;
    const char *name;
    enum hs_field_kind kind;
    size_t offset;                        /* offsetof(struct hs_service_config, x) */
    const struct hs_field_choice *choices; /* NULL-terminated, for HS_FIELD_ENUM */
    const char *help;
    enum hs_field_origin origin;
    const char *diverges;                 /* NULL: same meaning as systemd's key */
};

extern const struct hs_field hs_service_fields[];
extern const size_t hs_service_field_count;

const struct hs_field *hs_field_find(const char *section, const char *name);

/* A key this dialect renamed, or NULL. `*why` is set to a sentence about the
 * value side (Type= is mostly a value rename) when there is one, else NULL.
 * The table lives beside the field table because a rename that is not there is
 * a rename the loader cannot explain. */
const char *hs_field_rename(const char *section, const char *name,
                            const char **why);

/* ---- diagnostics ------------------------------------------------------ */

enum hs_diag_severity {
    HS_DIAG_WARN = 0,
    HS_DIAG_ERROR,
};

#define HS_DIAG_MAX 32

struct hs_diag {
    unsigned lineno;
    enum hs_diag_severity severity;
    char message[192];
    char hint[128];
};

struct hs_diag_list {
    struct hs_diag items[HS_DIAG_MAX];
    size_t count;
    size_t errors;
    size_t warnings;
};

void hs_diag_init(struct hs_diag_list *diags);
void hs_diag_add(struct hs_diag_list *diags, unsigned lineno,
                 enum hs_diag_severity severity, const char *message,
                 const char *hint);

/* ---- loading ---------------------------------------------------------- */

/*
 * Parse and validate one unit's text into `cfg`. Diagnostics go to `diags`.
 * Returns 0 when the unit is loadable (warnings allowed), -EINVAL when a
 * diagnostic is fatal, -ENOMEM on allocation failure.
 */
int hs_unit_load(const char *text, size_t len, struct hs_service_config *cfg,
                 struct hs_diag_list *diags);

/* Display name for diagnostics: "foo.service" from "/etc/helmsman/foo.service". */
void hs_unit_name_from_path(const char *path, char *buf, size_t cap);

/* The suffix decides the kind: ".socket" is a socket unit, everything else
 * this loader accepts is a service. */
enum hs_unit_kind hs_unit_kind_of_name(const char *name);

/* "foo@.service" -- a template: a file with no generation of its own, from
 * which `foo@<something>.service` instances are made. An instance name
 * ("foo@1.service") is not a template. */
bool hs_unit_name_is_template(const char *name);

/* "foo@3.service" -> "foo@.service". False when the name is not an instance
 * (or the buffer is too small for the template's name). */
bool hs_unit_template_of_instance(const char *name, char *buf, size_t cap);

/* "foo@.service" + 3 -> "foo@3.service". False when `tmpl` is not a template
 * or the result would not fit. */
bool hs_unit_instance_name(const char *tmpl, unsigned long id, char *buf,
                           size_t cap);

/* Load a unit file whose kind is already known (the suffix decided it), and
 * check that the keys and the kind agree. */
int hs_unit_load_kind(const char *text, size_t len,
                      struct hs_service_config *cfg, enum hs_unit_kind kind,
                      struct hs_diag_list *diags);

/* Set cfg->kind from the name, then check that the keys and the kind agree. */
void hs_unit_check_kind(const struct hs_service_config *cfg,
                        struct hs_diag_list *diags);

/* Is this one of the sections a unit file may have? [X-...] is a section a
 * file may carry and the manager ignores; anything else is a typo whose whole
 * content would vanish. */
bool hs_unit_section_known(const char *section);
bool hs_unit_section_extension(const char *section);

/* The HS_SECTION_* bit a section name sets, 0 for a name no section has. */
unsigned hs_unit_section_bit(const char *section);

/* "did you mean [Unit]?" for a section that differs by case only, else NULL. */
const char *hs_unit_suggest_section(const char *section);

/* The rules that are about a .mount/.swap unit as a whole: What= is required,
 * Where= is required unless Type=swap, Options= carries no `remount`, and the
 * keys of the other kinds are refused. Called by hs_unit_check_kind(). */
void hs_unit_check_mount(const struct hs_service_config *cfg,
                         struct hs_diag_list *diags);

/* The same rules that need the unit's name: the file name must be `Where=`
 * (or, for a swap unit, `What=`) spelled the way a unit name spells a path,
 * because the name is what Gate=/Ask= refer to. Separated from
 * hs_unit_check_mount() so a config built in code can be checked without one. */
void hs_unit_check_mount_name(const struct hs_service_config *cfg,
                              const char *name, struct hs_diag_list *diags);

/* The spelling one path gets as a unit name, without the suffix:
 * "/srv/data" -> "srv-data", "/mnt/my data" -> "mnt-my%20data". The same
 * percent-escapes the cgroup leaf name uses, hence one implementation and two
 * callers (DESIGN 10.5). False when the result would not fit. */
bool hs_unit_name_escape(const char *path, char *buf, size_t cap);

/* The unit name a mount unit must have: hs_unit_name_escape() plus the suffix
 * the section implies (".swap" when Type=swap, ".mount" otherwise). */
bool hs_unit_mount_name(const struct hs_service_config *cfg, char *buf,
                        size_t cap);

#endif /* HELMSMAN_UNIT_H */
