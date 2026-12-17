# helmsman

A PID 1 service manager in C. Single-threaded, no locks, no sandbox, no binary
log format.

Status: **M4 in progress** — what is in the tree and tested:

- **Core**: build skeleton, C18 compatibility layer, event loop, logging, the
  unit loader with its checker (`helmsman-check`), the four-state machine with
  its derived `failed`, and process supervision: fork/exec, reaping, the
  TERM→KILL escalation, `KillMode=`/`KillSignal=`, restart policy with its
  budget, `Ready=spawn|exec|notify|exit|pid|none`.
- **Dependencies**: `Gate=` `Ask=` `Bound=` `Follow=` `Reach=`
  `Order=after … before …` `GatePath=`, cycle detection, stop propagation,
  and failure propagation: `Conflicts=` (both directions), `OnFailure=`,
  `OnSuccess=`, and dinit's `Chain-to=` (one edge, both verdicts).
- **Stop lifecycle**: `RunBefore=` `RunAfter=` `RunStop=` `RunStopPost=`,
  stop budgets, `Stay=`, `Runtime/State/Cache/LogsDirectory=`.
- **Activation**: `.socket` (stream, datagram, `Accept=`, the three sockopts,
  backoff on failed activation) and `.timer` (monotonic and calendar, persistent,
  accuracy and random delay).
- **Four kinds of unit**: `.service`, `.socket`, `.timer`, `.mount`.
- **Identity and limits**: `User=`/`Group=` with the NSS path, `UMask=`,
  `Nice=`/`OOMScoreAdjust=`, the `Limit*` family, `StandardInput=`.
- **Early boot**: the staged boot (S0–S8) with fstab mounting, root fsck,
  recovery, seed write-back and the shutdown pass that unmounts in reverse.
- **Control socket** with `helmsmanctl`: `list`, `list-sockets`, `status`,
  `start`, `stop`, `restart`, `signal`, `setenv`, `unsetenv`, `env`, `load`,
  `unload`, `enable`, `disable`, `mask`, `unmask`, `reload`, `catlog`,
  `subscribe`, `shutdown`, `poweroff`, `reboot`, `halt`, `version`.
  `subscribe` keeps the connection open and prints one `EVENT` line per state
  change, so nothing has to poll.

- **fstab → `.mount` units** (`--fstab=PATH`, and `/etc/fstab` on a real PID 1
  boot): one unit per line, the dinit shape, not autofs. The boot pass mounts;
  the generated units adopt what is already there (`docs/DESIGN.md` §10.5.1).
- **Console and configuration files**: `RunAsConsole=yes` gives a getty the
  controlling terminal, and `EnvironmentFile=` reads its keys at start.

Not in the tree yet: the `.target` kind, RT-signal shutdown, D-Bus activation.

## Build

```sh
meson setup build --buildtype=debug -Dwerror=true
meson compile -C build
meson test -C build --print-errorlogs
```

Options (see `meson_options.txt`):

| Option | Default | Meaning |
|---|---|---|
| `tests` | `true` | build the test suite |
| `c23` | `true` | use the newest supported C standard; `false` pins C18 |
| `capabilities` | `auto` | libcap support |
| `static_link` | `false` | static link, required for musl targets |

The same source builds against glibc and musl, with GCC and Clang. There are no
libc branches: anything glibc-only is banned by policy and by a CI check.

Booting for real, without root: `tools/qemu-boot.sh` runs the static binary as
PID 1 under QEMU (TCG, no KVM) on a 64 MB ext4 image and a small initramfs it
builds itself, then checks that S0 through S8 finish, that fstab mounts parents
before children, that a root fsck rejects stops the boot at S5.1, and that the
machine comes down again: no mounts left, the seed saved for the next boot, `/`
back to read-only. It needs
`qemu-system-x86_64` and downloads an Alpine kernel plus a static busybox once
(about 45 MB, cached in `.qemu-boot/`); with no root, unpack the qemu debs and
set `QEMU_ROOT`. CI runs it.

## Layout

```
include/helmsman/   public headers: the module contracts
src/core/           event loop, clock
src/log/            logging, console
src/unit/           unit files: INI reader, field table, loader, diagnostics, graph
src/service/        state machine, process spawning, supervisor, dependencies
src/control/        control protocol and its Unix socket server
src/boot/           early boot: container detection, stage machine, the root and fstab
src/util/           small wrappers (strings, strerror, the bounded ring behind catlog)
src/main/           entry point, PID 1 bootstrap
tools/              helmsman-check, build-time line-limit checker
tests/unit/         pure functions and modules
tests/integration/  real processes, real signals
tests/helpers/      small programs the tests need (e.g. one that ignores SIGTERM)
```

Any source file over 700 lines fails the build.

## Running

`helmsman` refuses to start unless it is PID 1. For development:

```sh
./build/src/helmsman --allow-non-pid1 --log-level=debug
```

Send `SIGTERM` to exit cleanly.

Run the early-boot stages (S0..S8: console, /proc, /sys, /dev, /dev/pts,
/dev/shm, /run, root read-only for the fsck and writable again, cgroup2,
/etc/fstab, machine-id, random seed, hostname) without being PID 1:

```sh
./build/src/helmsman --allow-non-pid1 --early-boot --root=/tmp/tree --once
```

`--root` treats that directory as `/` for the stages, which is how the tests
drive them without mounting anything on the machine.

Supervise units (development mode; the real manager scans /etc/helmsman once
early boot lands):

```sh
./build/src/helmsman --allow-non-pid1 --once \
    --unit=/etc/helmsman/base.service --unit=/etc/helmsman/sshd.service
```

`--unit` may repeat; dependencies are resolved between whatever was given, and
anything they `Gate=` is started first. `--once` exits as soon as startup
has settled. Without it the manager runs until every service has stopped. The
exit status is nonzero when any unit ended failed.

## Control socket

```sh
./build/src/helmsman --allow-non-pid1 --control=/run/helmsman/control \
    --unit=/etc/helmsman/base.service
./build/src/helmsmanctl --socket=/run/helmsman/control list
./build/src/helmsmanctl --socket=/run/helmsman/control status base
./build/src/helmsmanctl --socket=/run/helmsman/control stop base
./build/src/helmsmanctl --socket=/run/helmsman/control signal base HUP
./build/src/helmsmanctl --socket=/run/helmsman/control setenv HELMSMAN_LOG=debug
./build/src/helmsmanctl --socket=/run/helmsman/control load /etc/helmsman/sshd.service
./build/src/helmsmanctl --socket=/run/helmsman/control start sshd
./build/src/helmsmanctl --socket=/run/helmsman/control unload sshd
./build/src/helmsmanctl --socket=/run/helmsman/control shutdown
```

The socket is created 0600: commanding the manager is a root operation.
`setenv`/`unsetenv` change the manager's environment for services started from
then on; a unit's own `Environment=` still wins over it. With a
control socket the manager no longer exits when the last service stops — that
is a state a client can start again from.

## A unit file

An INI dialect whose state words come from the four-state machine (`Ready=`,
`Gate=`, `Order=`), and whose resource words are systemd's (`Environment=`,
`Limit*`): one spelling per thing, and nothing that silently does nothing.
The pre-dialect keys (`Type=`, `Requires=`, `ExecStart=`) are refused by name;
`helmsman-check --migrate` rewrites a file that still uses them.

```ini
[Unit]
Description=OpenSSH server
Order=after local-fs
Gate=local-fs
Bound=network

[Service]
Ready=spawn
Run=/usr/sbin/sshd -D -e "LogLevel VERBOSE"
Environment=PATH=/usr/sbin:/bin
Restart=on-failure
RuntimeDirectory=sshd
RunBefore=/bin/sh -c 'sshd -t || exit 1'
RunAfter=/bin/sh -c 'echo started >> /run/sshd.state'
RunStop=/usr/sbin/sshd -T -t
RunStopPost=/bin/rm -f /run/sshd.pid
RestartSec=1s
TimeoutStopSec=10s
StandardOutput=append:/var/log/sshd.log

[Install]
WantedBy=multi-user
```

`RunBefore=` runs one command per line, in the order written, before
`Run=`. Each is a child of its own, waited for without blocking the
manager; the main process is spawned only after the last one has exited
successfully. The first non-zero exit (or signal) ends the start there: the
unit goes to `failed` and `Run=` never runs. They share `Run=`'s
quoting, environment, `WorkingDirectory=` and `StandardOutput=`, and
`TimeoutStartSec=` covers them -- a preparation step that hangs holds the
start budget, not the boot, and the budget ends the moment a `Ready=spawn`
service is up, so the stop timeout that comes later gets its own clock.
A unit with no process of its own (`Ready=none`, a `.socket`, a
`.timer`) cannot run them: the loader warns instead of ignoring the lines.

`RuntimeDirectory=`, `StateDirectory=`, `CacheDirectory=` and `LogsDirectory=`
name directories the manager makes for the unit instead: `/run/<name>`,
`/var/lib/<name>`, `/var/cache/<name>` and `/var/log/<name>` before
`RunBefore=` runs, with the absolute paths in `$RUNTIME_DIRECTORY`,
`$STATE_DIRECTORY`, `$CACHE_DIRECTORY` and `$LOGS_DIRECTORY` (`a:b` when there
are several, and `a/b` in a name makes both levels). The runtime ones are
removed when the unit finally stops -- after `RunStopPost=`, so a cleanup
script still sees its own directory -- and kept across a `Restart=`, because
the unit never went down. The other three are never removed by us: state has
to survive, a cache is worth keeping even though it can be rebuilt, and logs
are the record of what happened. `RuntimeDirectoryMode=` and its three
siblings set the mode of the directory the unit named (default 0755); the
parents the manager had to invent are 0755 plumbing. Names must be relative,
with no `.` or `..` component and no `:` -- the loader refuses the rest with a
line number, and `.` is refused for a reason of its own: it names the runtime
root itself, and the teardown walks down from there. The levels are opened one
by one with `openat`/`O_NOFOLLOW`, never re-joined into a path: a name whose
middle component is a symlink fails instead of building its directory on the
other side of the root, and the teardown unlinks such a link rather than
walking through it.
There is no `User=` yet, so nothing is chowned: the directory belongs to
whoever the manager is. `--runtime-dir=`, `--state-dir=`, `--cache-dir=` and
`--log-dir=` move the roots for tests and containers.

`RunAfter=` runs once the main process is up: after the fork for
`Ready=spawn`, after `READY=1` for `Ready=notify`, and after a successful
`Run=` for `Ready=exit`. One command per line, in order, same
environment and `WorkingDirectory=`. A `Ready=exit` unit is not reported
started until the list is spent -- the commands are part of the start. A
failing command fails the start: the oneshot unit goes to `failed` without ever
running, and a `simple`/`notify` service that is already up is stopped, with
its reason recorded as `exec-failed` rather than as a stop somebody asked for.
`TimeoutStartSec=` covers them too: a start-up command that never returns is
killed when the budget that covered the start runs out, and the unit goes to
`failed` as timed out -- for a oneshot, that budget continues through its own
process's exit rather than starting over. A unit with no process of its own
cannot run them either, and is warned about.

`Stay=yes` keeps a `Ready=exit` unit `started` after its process
has exited 0: the unit is a record that the work is done, not a process.
Stopping it runs its `RunStop=` -- the only thing left that can undo what it
did -- and then it is `stopped`, `exec-stop` skipped only when there is no
command to run. A failed run still fails: staying up is a way to keep a
success, never to hide a failure. A stop that arrives while the process is
still finishing ends it as a stop, not as a start that completed after the
fact; and an `RunStop=` that outlives its budget is closed by the manager,
because there is no process left whose exit could close it. The key is
meaningful only for `oneshot`, and the loader warns on any other type.

`RunReload=` is what `helmsmanctl reload <unit>` runs: the service keeps
running, the command is a child of ours whose exit is a message and not a
verdict. A failed reload leaves the service as up as it was -- that is the
difference between reloading and restarting, and the reason the key exists.

`RunStopPost=` runs after the unit has stopped, however it stopped: a clean
exit, a crash, a requested stop, or a start that failed before the main
process existed. One command per line, in order, with the service's
environment and `WorkingDirectory=`; a failing one is logged and changes
neither the state nor whether the next one runs. Nothing waits on it -- a
restart may already be on its way -- but the manager does not call itself
idle while one is still running. Because nobody waits for it, it is also
bounded by what is left of the unit's `TimeoutStopSec=` -- the cleanup is the
last step of the stop, not a fresh window: a cleanup that hangs is killed, or a
machine would refuse to power off because of a script nobody was waiting for.

`Gate=` is a start gate: if the dependency stops, this service keeps
running. `Bound=` is the same plus "stop with it". `Follow=` only stops.
`RunStop=` runs first when the service is asked to stop, and the process is
signalled only after it exits; it takes the same quoting as `Run=` (the
two keys are split by the same code, so they cannot drift apart).
`TimeoutStopSec=` is the budget for the whole stop, not for each step in it: a
shutdown script that uses all of it leaves the process nothing and the
process is killed at once. `0` means no deadline at all. `Run`
quotes group arguments the way systemd's do (`"..."`, `'...'`,
`\` before a quote, a backslash or a space); an unclosed quote is a load-time
error.

## Starting on demand

Two unit kinds run nothing themselves: they exist to start the service of the
same name, one when a connection arrives, one when a deadline passes.

```ini
# sshd.socket -- the service starts on the first connection
[Socket]
ListenStream=*:22
SocketMode=0660
SocketGroup=sshd
```

```ini
# git.socket -- an address with a service that is not named after it
[Socket]
ListenStream=/run/git.sock
Service=git-daemon.service
PassCredentials=true
```

`SocketMode=` is octal and defaults to `0600`: a listener the manager creates is
a privileged object. `SocketUser=`/`SocketGroup=` give a Unix socket file its
owner, by name or number, before the service starts -- that is how a service
that dropped privileges can still reach its own socket. `Service=` names the
service explicitly, so one socket may start a service with a different name and
a bare name gets `.service` appended. `ReusePort=` (SO_REUSEPORT) lets several
processes bind one port and the kernel spread connections between them;
`FreeBind=` (IP_FREEBIND) binds an address that is not up yet; and
`PassCredentials=` (SO_PASSCRED) lets the service read the uid, gid and pid of
whoever connected.

```sh
helmsmanctl list-sockets
# /run/git.sock   git.socket   git-daemon.service   0660   root:git   started
# *:22            sshd.socket  sshd.service         0600   -:-        started
```

One line per address, showing what is configured to listen, which unit owns it,
which service a connection starts, and the mode and owner of the socket file.

### One process per connection

`Accept=yes` turns a socket into a factory: the listener stays in the manager
and every connection is handed to a process of its own, an instance of a
template unit. The template is spelled `foo@.service`; the instances are
`foo@1`, `foo@2`, ... in arrival order.

```ini
# echo.socket -- every connection gets its own process
[Socket]
ListenStream=/run/echo.sock
Accept=yes
MaxConnections=8
```

```ini
# echo@.service -- the template; nothing starts it at boot
[Service]
Ready=spawn
Run=/bin/sh -c 'cat; echo bye'
```

The instance's stdin and stdout are the connection itself, and nothing else is
inherited -- in particular not the listener, which belongs to the manager. A
template is not a service: it is never started at boot, does not appear in
`list` until an instance exists, and has no restart policy of its own; an
instance ends when its process does, because the connection it was made for is
gone. `MaxConnections=` (default 64, `0` means no limit) caps the number of
instances running at once: at the cap the manager stops accepting and leaves
further peers in the backlog until one instance exits. `Accept=yes` requires a
`ListenStream=` (a datagram socket has no connections to accept) and a
template in `Service=`.

```ini
# backup.timer -- a calendar trigger
[Timer]
OnCalendar=Mon..Fri *-*-* 03:30:00
OnCalendar=Sat,Sun *-*-* 05:00:00
Persistent=true
AccuracySec=1min
RandomizedDelaySec=5min
```

A calendar trigger follows the wall clock rather than being frozen into a
monotonic deadline: the timer re-asks the calendar at least once a second, so
`date -s` moves the trigger. Stepping the clock forward over several instants
runs the job once, not once per instant; stepping it back onto an instant
already served runs nothing, because those instants have been served.
A clock that falls back repeats an hour, and a calendar that names an instant
inside it fires at both, because both are real readings of the wall clock; a
clock that springs forward deletes an hour, and an instant inside it never
fires. `Persistent=true` runs a calendar trigger that fell due while the
machine was off -- once, on the next boot -- instead of waiting a whole period
for the next one; the record it resumes from is the instant itself (decimal
microseconds in the stamp file), written atomically before the service
starts, so a restart at an already-served instant stays quiet and a failed
record costs one deduplication, never a step backwards. `AccuracySec=` coarsens the wake-up so timers armed for the same
window are served by a single wake-up; it defaults to 0 (exact), unlike
systemd's one minute, because a one-second trigger that quietly becomes sixty
is a surprise. `RandomizedDelaySec=` scatters the result so a fleet with the
same unit does not wake all at once. `Unit=` points the timer at a service
with a different name.

The calendar grammar is systemd.time's, whole:

```ini
OnCalendar=hourly                     # aliases: minutely, daily, weekly,
OnCalendar=Mon..Fri 09:00             #   monthly, quarterly, semiannually,
OnCalendar=*-*-1,15 02:00:00          #   yearly
OnCalendar=Sat,Sun *-*-* 04:00        # weekday lists and ranges
OnCalendar=Mon *-05~07/1 12:00        # last Monday of May
OnCalendar=*-02~03 23:59:59.5         # third-to-last day of February
OnCalendar=Thu,Fri 2012-*-1,5 11:12:13 UTC
```

## Installing units

Units live in `/etc/helmsman` (yours) and `/usr/lib/helmsman` (packages'); a
name in `/etc` shadows the same name in `/usr/lib`.

```sh
helmsmanctl enable sshd     # link it into every WantedBy= directory
helmsmanctl disable sshd    # remove those links
helmsmanctl mask sshd       # switch it off: /etc/helmsman/sshd.service -> /dev/null
helmsmanctl unmask sshd
```

`enable` writes nothing into the unit: it creates
`/etc/helmsman/<owner>.wants/<unit>` (a relative link for a unit in `/etc`, an
absolute one for a vendor unit), and the boot loader reads those directories as
`Ask=` entries. Masking creates the one file that shadows a vendor unit
without touching it, and a unit that is a real file in `/etc` is refused rather
than replaced. These verbs change the tree on disk; the running graph changes
at the next load, the same as systemd needs a `daemon-reload` for this.

The manager loads both directories at boot. `--unit-dir=DIR` does the same
against one directory, which is what the tests use:

```sh
./build/src/helmsman --allow-non-pid1 --unit-dir=/tmp/tree --once
```

## Reading a service's output

`StandardOutput=pipe` sends a service's stdout and stderr into a bounded ring in
the manager (32 KiB per service, oldest bytes dropped and counted), and
`catlog` hands them back:

```sh
helmsmanctl catlog sshd            # the last 4096 bytes
helmsmanctl catlog sshd 200        # the last 200
```

The bytes are written to stdout unchanged; the `N bytes, M dropped` summary goes
to stderr, so `helmsmanctl catlog sshd > log` gives you exactly what the service
wrote. Output stays readable after the service exits: the last thing a crashed
service said is kept on purpose.

`helmsmanctl reload` re-reads the unit directories without restarting anything:
new files are added, deleted ones are unloaded, a quiet service picks up its
edited definition, and a running one is only counted (`N active`) — restart it
to apply the change. With a unit name the verb does something else:
`helmsmanctl reload sshd` runs that unit's `RunReload=`, which is the way a
running service re-reads its own configuration without being restarted.

## Checking unit files

```sh
./build/src/helmsman-check /etc/helmsman/*.service
./build/src/helmsman-check --fields      # every key, with its help text
```

Exit status is 0 when every file loads, 1 when any diagnostic is an error, 2 on
usage or I/O problems. The checker runs the same loader PID 1 runs, so there is
no second opinion to disagree with:

```
sshd.service:12: error: unknown key "ExeStart" (Run)
sshd.service:14: error: expected a duration such as 200ms, 1s or 1min 30s
```

Design document: `docs/DESIGN.md`. Testing rules and the dinit comparison:
`docs/TESTING.md`.

## CI

| Workflow | Trigger | What |
|---|---|---|
| `ci` | every push | 8 build/test cells, sanitizers, static analysers, coverage floor, fuzz targets compile |
| `distro-ci` | PR / manual | glibc (ubuntu, arch) and musl (alpine static, chimera clang-only) |
| `fuzz` | manual only | libFuzzer with ASan, 60–3600 s per target |
