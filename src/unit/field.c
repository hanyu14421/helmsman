/*
 * The field table. This file is a data table, and is allowed by DESIGN 18 to
 * exceed the usual density of code: every line here is one documented field.
 *
 * Adding a key means adding one line here and nothing else — the loader, the
 * checker's suggestions and `helmsman-check --fields` are all driven by it.
 */
#include "helmsman/compat.h"
#include "helmsman/unit.h"

#include <stddef.h>
#include <string.h>

/* What "started" means, one word per answer. The six Type= values were six
 * different answers to one question, and two of them (simple/exec) differ only
 * in whether the spawn reports execve(). This key asks the question. */
static const struct hs_field_choice ready_states[] = {
    { "spawn", HS_SVC_TYPE_SIMPLE },     /* the fork succeeded */
    { "exec", HS_SVC_TYPE_EXEC },        /* execve() returned */
    { "notify", HS_SVC_TYPE_NOTIFY },    /* the program said READY=1 */
    { "exit", HS_SVC_TYPE_ONESHOT },     /* it ran to completion */
    { "pid", HS_SVC_TYPE_FORKING },      /* the pid in PidFile= answers */
    { "none", HS_SVC_TYPE_INTERNAL },    /* there is no process */
    { NULL, 0 },
};

static const struct hs_field_choice kill_modes[] = {
    { "process", HS_KILL_PROCESS },
    { "control-group", HS_KILL_CONTROL_GROUP },
    { "mixed", HS_KILL_MIXED },
    { "none", HS_KILL_NONE },
    { NULL, 0 },
};

static const struct hs_field_choice restart_policies[] = {
    { "no", HS_RESTART_NO },
    { "on-failure", HS_RESTART_ON_FAILURE },
    { "always", HS_RESTART_ALWAYS },
    { NULL, 0 },
};



/* Two forms: F() is a key whose meaning is systemd's, FD() is one that carries
 * a sentence a systemd user has to read. Keeping the plain form for the ~80
 * shared keys is what makes the divergent ~15 visible in this table. */
#define F(section, name, kind, member, choices, help) \
    { section, name, kind, offsetof(struct hs_service_config, member), \
      choices, help, HS_FIELD_FROM_SYSTEMD, NULL }
#define FD(section, name, kind, member, choices, help, origin, diverges) \
    { section, name, kind, offsetof(struct hs_service_config, member), \
      choices, help, origin, diverges }

const struct hs_field hs_service_fields[] = {
    F("Unit", "Description", HS_FIELD_STRING, description, NULL,
      "One line shown by `helmsman status`."),
    FD("Unit", "Order", HS_FIELD_ORDER, after, NULL,
      "Ordering only: `Order=after a, before b`. Neither direction makes a "
      "dependency, neither may gate a start, and a ring of them is a ring of "
      "preferences rather than a start that can never happen. The key "
      "accumulates, and each word keeps its own list, so one line may name "
      "both directions.",
      HS_FIELD_OWN,
      "systemd spells this as two keys, After= and Before=; here it is one, "
      "because ordering is one relation read in two directions"),
    FD("Unit", "Gate", HS_FIELD_STRVEC, requires, NULL,
      "A guard on the leaving of `starting`: this unit does not become "
      "started until that one is started, and if that one fails this one "
      "fails too. Nothing is sent backwards: stopping the gate leaves this "
      "unit running. It is the only key that can gate a start, which is why "
      "it is also the only place a ring is a real problem.",
      HS_FIELD_OWN,
      "systemd's Requires= is the same guard but also stops this unit when "
      "that one stops, and orders nothing; here a ring is refused at load "
      "time. dinit's depends-on is Bound= in this vocabulary"),
    FD("Unit", "Bound", HS_FIELD_STRVEC, binds_to, NULL,
      "A gate plus a stop edge: as Gate=, and when that one reaches stopped "
      "this unit stops too.",
      HS_FIELD_FROM_SYSTEMD,
      "this is also what dinit's depends-on means: the guard, the ordering "
      "and the stop edge in one key"),
    F("Unit", "Follow", HS_FIELD_STRVEC, part_of, NULL,
      "A stop edge with no gate: when that one stops, this one stops. It does "
      "not start it and does not wait for it."),
    FD("Unit", "Ask", HS_FIELD_STRVEC, wants, NULL,
      "A request, not a wait: that unit is asked to start and this one goes "
      "on. Its failure is not this unit's.",
      HS_FIELD_FROM_SYSTEMD,
      "no waiting, where dinit's waits-for waits for that attempt to end; "
      "systemd's Wants= does not wait either"),
    F("Unit", "GatePath", HS_FIELD_STRVEC, requires_mounts_for, NULL,
      "A gate whose subject is a path: it does not open until something "
      "mounts this path or any of its parents -- /srv/data walks through "
      "/srv. A path no unit mounts is ignored, not refused."),
    F("Unit", "Conflicts", HS_FIELD_STRVEC, conflicts, NULL,
      "Two units that may not both be up: starting either one stops the other."),
    F("Unit", "OnFailure", HS_FIELD_STRVEC, on_failure, NULL,
      "Start these units when this one ends in failure. A trigger, not a "
      "dependency."),
    F("Unit", "OnSuccess", HS_FIELD_STRVEC, on_success, NULL,
      "Start these units when this one ends without failing."),
    FD("Unit", "Chain-to", HS_FIELD_STRING, chain_to, NULL,
      "Start this unit when this one ends, whichever way it ended (dinit's "
      "chain-to). Fires where OnFailure=/OnSuccess= do: once the restart "
      "policy has said this unit is not coming back.",
      HS_FIELD_FROM_DINIT,
      "a stop asked for over the control socket does not chain; dinit follows "
      "the chain there too. A generation nobody asked to end always chains"),
    FD("Unit", "Reach", HS_FIELD_STRVEC, depends_ms, NULL,
      "A gate that is spent once met: it must have reached started before "
      "this unit leaves starting, and after that it is forgotten -- its later "
      "failure is not this unit's.",
      HS_FIELD_OWN,
      "dinit spells the same idea depends-ms; systemd has no equivalent at "
      "all"),

    FD("Service", "Ready", HS_FIELD_ENUM, type, ready_states,
      "What the word `started` means for this unit: spawn (the fork\n"
      "succeeded), exec (execve() returned), notify (the program sent "
      "READY=1), exit (it ran to completion), pid (the pid named in PidFile= "
      "answers), none (there is no process; the unit is a barrier).",
      HS_FIELD_OWN,
      "systemd answers the same question with six Type= values, and its "
      "internal type does not exist (it would use a target, and there are "
      "none here). Ready=exit refuses Restart=always, where systemd's "
      "Type=oneshot allows it once RemainAfterExit= is set"),
    FD("Service", "Run", HS_FIELD_STRING, exec_start, NULL,
      "Absolute path to the program, followed by its arguments.",
      HS_FIELD_OWN,
      "systemd's ExecStart= waits for a shell this manager does not have: no "
      "expansion, and a leading '-' is an error, not \"ignore the failure\" "
      "(6.5)"),
    F("Service", "RunBefore", HS_FIELD_STRVEC, exec_start_pre, NULL,
      "One command per line; run in order before Run=. The first one to "
      "exit non-zero aborts the start: the main process is never spawned and "
      "the unit goes to failed."),
    F("Service", "RunAfter", HS_FIELD_STRVEC, exec_start_post, NULL,
      "One command per line; run in order once the main process is up. A "
      "failure fails the start: for oneshot the unit never reaches started, "
      "for a running service it is stopped."),
    F("Service", "RunStop", HS_FIELD_STRING, exec_stop, NULL,
      "Command run when the service is asked to stop, before any signal is "
      "sent. Same quoting rules as Run=."),
    F("Service", "RunReload", HS_FIELD_STRING, exec_reload, NULL,
      "Command run when the running service is asked to reload its "
      "configuration, instead of restarting it. Same quoting rules as "
      "Run=. Its exit does not change the unit's state: a service that "
      "is still up after a failed reload is still up."),
    F("Service", "RunStopPost", HS_FIELD_STRVEC, exec_stop_post, NULL,
      "One command per line; run in order after the unit has stopped, whether "
      "it exited cleanly, crashed, or never started. Failure is logged and "
      "does not change the unit's state."),
    F("Service", "RuntimeDirectory", HS_FIELD_STRVEC, runtime_directory, NULL,
      "Directories the manager creates under /run before RunBefore=, as "
      "$RUNTIME_DIRECTORY, and removes when the unit stops. Names are "
      "relative; \"a/b\" makes both levels."),
    F("Service", "RuntimeDirectoryMode", HS_FIELD_MODE, runtime_directory_mode,
      NULL, "Mode of the RuntimeDirectory= directories, octal. Default 0755."),
    F("Service", "StateDirectory", HS_FIELD_STRVEC, state_directory, NULL,
      "Directories the manager creates under /var/lib before RunBefore=, "
      "as $STATE_DIRECTORY. They outlive the unit: state is meant to."),
    F("Service", "StateDirectoryMode", HS_FIELD_MODE, state_directory_mode,
      NULL, "Mode of the StateDirectory= directories, octal. Default 0755."),
    F("Service", "CacheDirectory", HS_FIELD_STRVEC, cache_directory, NULL,
      "Directories the manager creates under /var/cache before RunBefore=, "
      "as $CACHE_DIRECTORY. Never removed: a cache is worth keeping across "
      "restarts even though it can be rebuilt."),
    F("Service", "CacheDirectoryMode", HS_FIELD_MODE, cache_directory_mode,
      NULL, "Mode of the CacheDirectory= directories, octal. Default 0755."),
    F("Service", "LogsDirectory", HS_FIELD_STRVEC, logs_directory, NULL,
      "Directories the manager creates under /var/log before RunBefore=, "
      "as $LOGS_DIRECTORY. Never removed: logs are the record of what happened."),
    F("Service", "LogsDirectoryMode", HS_FIELD_MODE, logs_directory_mode,
      NULL, "Mode of the LogsDirectory= directories, octal. Default 0755."),
    F("Service", "WorkingDirectory", HS_FIELD_STRING, working_directory, NULL,
      "Directory the program starts in. Empty means /."),
    F("Service", "Environment", HS_FIELD_STRVEC, environment, NULL,
      "One KEY=value per line; may repeat. Inherited by the program."),
    F("Service", "EnvironmentFile", HS_FIELD_STRVEC, environment_file, NULL,
      "A file of KEY=value lines, read when the unit starts and applied after "
      "Environment=, so the file wins. Read in order, one line per key, "
      "#comments and blank lines allowed. A leading - makes a missing file "
      "acceptable; without it the start fails, because a service that asked "
      "for its configuration and did not get it is not the service the unit "
      "described."),
    FD("Service", "KillMode", HS_FIELD_ENUM, kill_mode, kill_modes,
      "Which processes a stop reaches: process (default, only the one this "
      "manager started), control-group (the process group it leads), mixed "
      "(process first, group at the deadline), or none (nothing until the "
      "deadline). The group is a process group, not a cgroup.",
      HS_FIELD_FROM_DINIT,
      "the default is process, which is dinit's rule; systemd's default is "
      "control-group, so children of a service survive a stop here"),
    FD("Service", "Restart", HS_FIELD_ENUM, restart, restart_policies,
      "Restart policy after the process exits.",
      HS_FIELD_OWN,
      "only no, on-failure and always: there is no on-abnormal or "
      "on-watchdog, a watchdog trip already ends in failure, and Ready=exit "
      "refuses always"),
    F("Service", "RestartSec", HS_FIELD_DURATION, restart_delay_ms, NULL,
      "Delay before a restart, e.g. 200ms or 1s. Default 200ms."),
    F("Service", "RestartLimit", HS_FIELD_INT, restart_limit, NULL,
      "Give up after this many consecutive restarts. -1 means never. "
      "Our own key: systemd's StartLimit* have different semantics."),
    F("Service", "RestartLimitInterval", HS_FIELD_DURATION, restart_interval_ms,
      NULL,
      "A run this long ends the restart burst: the count goes back to zero. "
      "Our own key: systemd's StartLimitIntervalSec is a window around the "
      "failures, not around the uptime. Default 60s."),
    F("Timer", "OnBootSec", HS_FIELD_DURATION, on_boot_ms, NULL,
      "... after the manager started"),
    F("Timer", "OnActiveSec", HS_FIELD_DURATION, on_active_ms, NULL,
      "... after the timer unit was activated"),
    F("Timer", "OnUnitActiveSec", HS_FIELD_DURATION, on_unit_active_ms, NULL,
      "... after the service it starts was last activated"),
    F("Timer", "OnUnitInactiveSec", HS_FIELD_DURATION, on_unit_inactive_ms,
      NULL, "... after the service it starts was last stopped"),
    F("Timer", "OnCalendar", HS_FIELD_STRVEC, on_calendar, NULL,
      "calendar expression such as \"Mon..Fri 09:00\""),
    F("Timer", "Persistent", HS_FIELD_BOOL, persistent, NULL,
      "run a calendar trigger that fell due while the manager was down, as "
      "soon as the machine is back. The record is the mtime of a stamp file "
      "under the state directory."),
    F("Timer", "AccuracySec", HS_FIELD_DURATION, accuracy_ms, NULL,
      "how coarse the wake-up may be: the deadline moves to the next multiple "
      "of this, so timers armed for the same window are served by one wake-up. "
      "Default 0, meaning exact."),
    F("Timer", "RandomizedDelaySec", HS_FIELD_DURATION, randomized_delay_ms,
      NULL, "scatter the deadline by up to this much, so a thousand machines "
      "with the same unit do not all wake at once."),
    F("Timer", "Unit", HS_FIELD_STRING, unit, NULL,
      "the service to start. Default: the service of the same name."),
    F("Socket", "ListenStream", HS_FIELD_STRVEC, listen_stream, NULL,
      "An address to listen on: \"host:port\" for TCP, \"/path\" for a Unix "
      "socket, \"@name\" for the abstract namespace. Repeatable."),
    F("Socket", "ListenDatagram", HS_FIELD_STRVEC, listen_datagram, NULL,
      "Same spellings as ListenStream=, for a datagram socket."),
    F("Socket", "SocketMode", HS_FIELD_MODE, socket_mode, NULL,
      "The mode of a Unix socket file, octal (0660). Default 0600: a listener "
      "the manager creates is a privileged object. `true` and `false` are "
      "still accepted and mean 0666 and 0600."),
    F("Service", "LimitNOFILE", HS_FIELD_LIMIT, limit_nofile, NULL,
      "How many descriptors the program may hold: soft and hard limit both, "
      "or the word infinity. Default: inherited from the manager."),
    F("Service", "LimitNPROC", HS_FIELD_LIMIT, limit_nproc, NULL,
      "How many processes and threads the program may have, soft and hard. "
      "Default: inherited."),
    F("Service", "LimitCORE", HS_FIELD_LIMIT, limit_core, NULL,
      "Largest core file the program may write, in bytes, soft and hard. "
      "Zero is not a way to say \"no core\": use infinity or leave it to the "
      "manager."),
    F("Service", "LimitAS", HS_FIELD_LIMIT, limit_as, NULL,
      "Address space the program may map, in bytes, soft and hard."),
    F("Service", "LimitMEMLOCK", HS_FIELD_LIMIT, limit_memlock, NULL,
      "Locked (mlock) memory the program may hold, in bytes, soft and hard."),
    F("Service", "LimitSTACK", HS_FIELD_LIMIT, limit_stack, NULL,
      "Stack the program may grow to, in bytes, soft and hard."),
    F("Service", "User", HS_FIELD_STRING, exec_user, NULL,
      "Who the program runs as: a name or a numeric uid. The manager drops to "
      "that user and its primary group before exec. Default: the manager's "
      "own identity."),
    F("Service", "Group", HS_FIELD_STRING, exec_group, NULL,
      "The group the program runs as: a name or a numeric gid. Default: the "
      "primary group of User=, or the manager's when neither is set."),
    F("Service", "ExportPasswdVars", HS_FIELD_BOOL, export_passwd_vars, NULL,
      "Give the program USER=, LOGNAME=, HOME=, SHELL=, UID= and GID= of the "
      "account User= names, in the layer between the manager's environment and "
      "the unit's own Environment=, which still wins. A numeric User= with no "
      "passwd entry exports the digits and HOME=/, and removes an inherited "
      "SHELL= because there is no shell entry to read. Default yes. Our own key: "
      "systemd sets these unconditionally and offers no way to say no."),
    F("Socket", "SocketUser", HS_FIELD_STRING, socket_user, NULL,
      "Owner of a Unix socket file, by name or uid. Default: the manager's."),
    F("Socket", "SocketGroup", HS_FIELD_STRING, socket_group, NULL,
      "Group of a Unix socket file, by name or gid."),
    F("Socket", "Service", HS_FIELD_STRING, service, NULL,
      "The service to start on a connection. Default: the service of the same "
      "name."),
    F("Socket", "Accept", HS_FIELD_BOOL, accept_connections, NULL,
      "One instance of the service per connection, the connection handed over "
      "on stdin and stdout. Default no: the listener itself is passed and the "
      "service accepts in its own loop."),
    F("Socket", "MaxConnections", HS_FIELD_INT, max_connections, NULL,
      "How many connections may be served at once with Accept=yes. Default "
      "64; 0 means no limit. Ignored without Accept=yes."),
    F("Socket", "ReusePort", HS_FIELD_BOOL, reuse_port, NULL,
      "Set SO_REUSEPORT, so several processes can bind the same port and the "
      "kernel spreads connections between them. Inert on Unix sockets."),
    F("Socket", "FreeBind", HS_FIELD_BOOL, free_bind, NULL,
      "Set IP_FREEBIND: bind an address that is not up yet. Inert on Unix "
      "sockets."),
    F("Socket", "PassCredentials", HS_FIELD_BOOL, pass_credentials, NULL,
      "Set SO_PASSCRED, so the service can read the credentials of whoever "
      "connected. Inert on IP sockets."),
    F("Service", "SuccessExitStatus", HS_FIELD_STATUS_SET, success_status,
      NULL,
      "Exit statuses and signal names that count as a clean end, on top of "
      "exit 0 and SIGTERM. `3 SIGSEGV RTMIN+3`."),
    F("Service", "RestartPreventExitStatus", HS_FIELD_STATUS_SET,
      restart_prevent_status, NULL,
      "Statuses that are never restarted whatever Restart= says, and are not "
      "counted as failures. Same spellings as SuccessExitStatus=."),
    F("Service", "RestartForceExitStatus", HS_FIELD_STATUS_SET,
      restart_force_status, NULL,
      "Statuses that ask for a restart even when the end looks clean -- the "
      "key for a service that reports trouble by exiting 0. Restart=on-failure "
      "then restarts it, Restart=always already would, and Restart=no still "
      "wins: a manager that overrules `never` cannot be read off the file. A "
      "status named by both this and RestartPreventExitStatus= is prevented."),
    F("Service", "TimeoutStartSec", HS_FIELD_DURATION, start_timeout_ms, NULL,
      "How long the unit may stay starting, whichever shape it is: a oneshot "
      "running to its end, a notify unit that has not sent READY=1, a forking "
      "one whose pid file has not appeared, or a RunBefore=/RunAfter= command. "
      "Default 90s. 0 means no deadline at all, for every shape."),
    F("Service", "KillSignal", HS_FIELD_SIGNAL, kill_signal, NULL,
      "The signal a stop sends first. Default SIGTERM. The escalation after "
      "TimeoutStopSec= is always SIGKILL: a stop has to be able to end, so "
      "there is no FinalKillSignal=."),
    F("Service", "TimeoutStopSec", HS_FIELD_DURATION, stop_timeout_ms, NULL,
      "How long SIGTERM may be ignored before SIGKILL. Default 10s."),
    F("Service", "WatchdogSec", HS_FIELD_DURATION, watchdog_ms, NULL,
      "A started service must send WATCHDOG=1 on $NOTIFY_SOCKET at least this "
      "often. Silence past the interval ends it with SIGABRT and counts as a "
      "failure, so Restart= applies. Default 0: no watchdog."),
    F("Service", "UMask", HS_FIELD_MODE, umask_mode, NULL,
      "The file-mode mask for the files the service creates, octal, such as "
      "0022 or 0007. Not named: whatever the manager was started with."),
    F("Service", "Nice", HS_FIELD_INT, nice, NULL,
      "Scheduling priority, -20 (most) to 19 (least). Negative values need a "
      "privilege the manager has and the service does not; a refusal fails "
      "the start. Out-of-range values are clamped."),
    F("Service", "OOMScoreAdjust", HS_FIELD_INT, oom_score_adj, NULL,
      "How likely the kernel is to kill this process under memory pressure: "
      "-1000 never, 1000 first. Written to /proc/self/oom_score_adj before "
      "exec; lowering it needs a privilege."),
    FD("Service", "StandardOutput", HS_FIELD_STDOUT, log_type, NULL,
      "none, console, pipe, file:PATH (truncate) or append:PATH.",
      HS_FIELD_OWN,
      "systemd's StandardOutput= takes journal, tty and socket; those are "
      "refused here rather than quietly mapped onto none"),
    FD("Service", "StandardInput", HS_FIELD_STDIN, stdin_type, NULL,
      "null (default), inherit, or file:PATH. `inherit` reads the manager's "
      "own descriptor and is ours, not systemd's: nothing should need it, and "
      "a unit that has it is the only one that can. An Accept=yes instance "
      "always gets its connection as fd 0, and a template that names a file "
      "is warned about at load; tty is RunAsConsole='s job; data and socket "
      "are channel handoffs this manager does not do.",
      HS_FIELD_OWN,
      "inherit is ours; systemd's tty, data and socket are refused rather "
      "than guessed at"),
    F("Service", "PIDFile", HS_FIELD_STRING, pid_file, NULL,
      "Absolute path to a file holding the daemon's pid. Required by "
      "Ready=pid: the launcher's exit tells the manager that the fork "
      "happened, never which process took over. The pid is checked by start "
      "time, so a file left behind by a previous boot, or a pid the kernel has "
      "since given to somebody else, fails the start instead of adopting a "
      "stranger."),
    FD("Service", "AtBoot", HS_FIELD_BOOL, auto_start, NULL,
      "Start this service when the manager starts, whether or not anything "
      "wants it. Default yes. Our own key: systemd's boot is driven by "
      "targets and enable links, ours also has a plain start flag.",
      HS_FIELD_OWN,
      "systemd has no AutoStart=: there, boot is driven by targets and enable "
      "links. Here every unit in the directory starts at boot unless it says "
      "otherwise, so a unit file alone is enough"),
    F("Service", "Stay", HS_FIELD_BOOL, remain_after_exit, NULL,
      "A oneshot that exits 0 stays started with no process of its own, until "
      "it is stopped: the unit is a record that the work is done, not a "
      "process. Only meaningful for Ready=exit."),
    F("Service", "RunAsConsole", HS_FIELD_BOOL, run_as_console, NULL,
      "Attach the service to the console for interactive input. "
      "Our own key: systemd spells this StandardInput=tty."),

    F("Mount", "What", HS_FIELD_STRING, mount_what, NULL,
      "What to mount: a device (/dev/disk/by-uuid/...), a filesystem name "
      "(tmpfs, proc, sysfs), a path to bind, or a swap area. Required."),
    F("Mount", "Where", HS_FIELD_STRING, mount_where, NULL,
      "The mount point. Must be absolute, already simplified, and spelled by "
      "the file name. Required unless Type=swap: a swap area has no mount "
      "point."),
    F("Mount", "Type", HS_FIELD_STRING, mount_type, NULL,
      "The filesystem type, or swap. Empty hands mount(2) a NULL type and the "
      "kernel decides from What=."),
    F("Mount", "Options", HS_FIELD_STRING, mount_options, NULL,
      "Comma-separated. Known spelling of each option becomes a mount(2) "
      "flag; mode=1777 and friends are passed through as data. remount is "
      "refused here: reload is the only way to remount."),
    F("Mount", "LazyUnmount", HS_FIELD_BOOL, mount_lazy_unmount, NULL,
      "Answer EBUSY on stop with MNT_DETACH instead of failing. Default no. "
      "A shutdown always detaches, whatever this says."),
    F("Mount", "ForceUnmount", HS_FIELD_BOOL, mount_force_unmount, NULL,
      "Add MNT_FORCE to the unmount. Only NFS honours it. Default no."),
    F("Mount", "SloppyOptions", HS_FIELD_BOOL, mount_sloppy, NULL,
      "Keep options that are not recognised instead of refusing the mount. "
      "Default no: silently ignoring `nosymfollow` mounts something wider "
      "than was asked for."),
    F("Mount", "DirectoryMode", HS_FIELD_MODE, mount_directory_mode, NULL,
      "The mode of a mount point this unit creates, octal. Default 0755. "
      "Never applied to a point that already exists."),
    F("Mount", "DeviceWait", HS_FIELD_DURATION, mount_device_wait_ms, NULL,
      "Keep retrying, 100ms at a time, while What= resolves to nothing. Only "
      "ENOENT is retried. Default 0: ask once."),

    FD("Install", "WantedBy", HS_FIELD_STRVEC, wanted_by, NULL,
      "Services that should start this one: `enable` links this unit into "
      "each one's .wants/ directory, which is read at boot as Ask=.",
      HS_FIELD_FROM_SYSTEMD,
      "there are no targets here: the loader accepts a *.target name and does "
      "nothing with it, and `enable` refuses it outright -- a unit in the "
      "directory starts at boot on its own (AtBoot=), so the link systemd "
      "would write is one nothing reads"),
};

const size_t hs_service_field_count =
    sizeof(hs_service_fields) / sizeof(hs_service_fields[0]);

const struct hs_field *hs_field_find(const char *section, const char *name)
{
    size_t i;

    for (i = 0; i < hs_service_field_count; i++) {
        const struct hs_field *f = &hs_service_fields[i];

        if (strcmp(f->section, section) != 0)
            continue;
        if (strcmp(f->name, name) == 0)
            return f;
    }
    return NULL;
}

/*
 * The words that used to be right.
 *
 * These are not aliases and never will be: a file that says Type= is not read
 * with a shrug and a default, it is refused with the sentence that names the
 * word to write instead. The table exists so the refusal can be specific --
 * "unknown key" would send a reader hunting for a typo in a spelling that was
 * correct in the previous release.
 *
 * Order= is the one row that needs a value to go with it, so its replacement
 * names the direction: the old key's direction is in the old key.
 */
static const struct hs_rename {
    const char *section;
    const char *from;
    const char *to;
    const char *why; /* the value side, when the key was mostly a value */
} hs_renames[] = {
    { "Unit", "After", "Order=after <unit>", NULL },
    { "Unit", "Before", "Order=before <unit>", NULL },
    { "Unit", "Requires", "Gate=<unit>", NULL },
    { "Unit", "BindsTo", "Bound=<unit>", NULL },
    { "Unit", "PartOf", "Follow=<unit>", NULL },
    { "Unit", "Wants", "Ask=<unit>", NULL },
    { "Unit", "Depends-ms", "Reach=<unit>", NULL },
    { "Unit", "RequiresMountsFor", "GatePath=<path>", NULL },
    /* The one row whose value changed too, so the message carries the value
     * table: "write Ready=" alone would leave the reader guessing which of six
     * words replaces oneshot. */
    { "Service", "Type", "Ready=<spawn|exec|notify|exit|pid|none>", NULL },
    { "Service", "RemainAfterExit", "Stay=", NULL },
    { "Service", "AutoStart", "AtBoot=", NULL },
    { "Service", "Run", "Run=", NULL },
    { "Service", "RunBefore", "RunBefore=", NULL },
    { "Service", "RunAfter", "RunAfter=", NULL },
    { "Service", "RunStop", "RunStop=", NULL },
    { "Service", "RunStopPost", "RunStopPost=", NULL },
    { "Service", "RunReload", "RunReload=", NULL },
};

const char *hs_field_rename(const char *section, const char *name,
                            const char **why)
{
    /* `why` is kept in the signature for the table's value-side rows; the
     * loader prints the migration pointer in every case, because a refusal
     * nobody can act on is a broken machine. */
    size_t i;

    if (why)
        *why = NULL;
    for (i = 0; i < HS_ARRAY_LEN(hs_renames); i++) {
        if (strcmp(hs_renames[i].section, section) != 0 ||
            strcmp(hs_renames[i].from, name) != 0)
            continue;
        if (why)
            *why = hs_renames[i].why;
        return hs_renames[i].to;
    }
    return NULL;
}
