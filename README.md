# helmsman

A PID 1 service manager in C. Single-threaded, no locks, no sandbox, no binary
log format.

Status: **M1 done** — build skeleton, compatibility layer, event loop, logging,
unit loader with its checker, four-state state machine, and process supervision
(fork/exec, reaping, TERM→KILL escalation, restart policy). Dependency graph
and multi-service scheduling are M2.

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

## Layout

```
include/helmsman/   public headers: the module contracts
src/core/           event loop, clock
src/log/            logging, console
src/unit/           unit files: INI reader, field table, loader, diagnostics
src/service/        state machine, process spawning, supervisor
src/util/           small wrappers (strings, strerror)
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

Supervise a single unit (development mode; the real manager arrives with the
dependency graph in M2):

```sh
./build/src/helmsman --allow-non-pid1 --unit=/etc/helmsman/sshd.service
```

The process exits when the unit is done, and its exit status is nonzero when
the unit ended failed.

## Checking unit files

```sh
./build/src/helmsman-check /etc/helmsman/*.service
./build/src/helmsman-check --fields      # every key, with its help text
```

Exit status is 0 when every file loads, 1 when any diagnostic is an error, 2 on
usage or I/O problems. The checker runs the same loader PID 1 runs, so there is
no second opinion to disagree with:

```
sshd.service:12: error: unknown key "ExeStart" (ExecStart)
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
