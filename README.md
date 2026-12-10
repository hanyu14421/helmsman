# helmsman

A PID 1 service manager in C. Single-threaded, no locks, no sandbox, no binary
log format.

Status: **M0** — build skeleton, C23/C18 compatibility layer, event loop,
logging, argument handling. Units, supervision and early boot land in M1+.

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
src/util/           small wrappers (strerror)
src/main/           entry point, PID 1 bootstrap
tests/unit/         pure functions and modules
tests/integration/  real processes, real signals
```

Any source file over 700 lines fails the build.

## Running

`helmsman` refuses to start unless it is PID 1. For development:

```sh
./build/src/helmsman --allow-non-pid1 --log-level=debug
```

Send `SIGTERM` to exit cleanly.

Design document: `docs/DESIGN.md`. Testing rules and the dinit comparison:
`docs/TESTING.md`.

## CI

| Workflow | Trigger | What |
|---|---|---|
| `ci` | every push | 8 build/test cells, sanitizers, static analysers, coverage floor, fuzz targets compile |
| `distro-ci` | PR / manual | glibc (ubuntu, arch) and musl (alpine static, chimera clang-only) |
| `fuzz` | manual only | libFuzzer with ASan, 60–3600 s per target |
