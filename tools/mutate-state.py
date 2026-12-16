#!/usr/bin/env python3
"""Break the state machine on purpose and check that the suite notices.

The unit suite can only be said to cover the transition table if a wrong table
fails it. This runs a fixed list of semantic mutations against
`src/service/state.c`, rebuilds `tests/unit/test-state`, and requires every one
of them to turn the suite red. A mutation that survives is a hole: some cell is
being walked without its answer being checked.

Two kinds of failure are reported differently, because they mean opposite
things:

  survived   the suite stayed green. The mutation is a real hole in the tests.
  broke      the mutation did not compile, or its source text is gone. The
             mutation itself is stale -- fix the mutation, not the test.

The source is restored in a `finally`, and the run ends by rebuilding and
running the unmutated suite once, so a crash mid-run cannot leave the tree
holding a mutated file without saying so. If a `SIGKILL` does, the original
text is left in `BUILD/mutate-state.orig` and the next run says so.

Usage:
  tools/mutate-state.py [--build DIR] [--only NAME] [--list]
"""

import argparse
import os
import shutil
import subprocess
import sys

SOURCE = "src/service/state.c"
TARGET = "tests/unit/test-state"

# (name, original text, mutated text). The original must occur exactly once, so
# a refactor that moves the code makes this script fail loudly instead of
# quietly mutating nothing.
MUTATIONS = [
    (
        "dep-failed-records-no-reason",
        "            if (rt->reason == HS_STOP_UNKNOWN)\n"
        "                rt->reason = HS_STOP_DEPFAILED;",
        "            (void)rt->reason;",
    ),
    (
        "dep-failed-overwrites-a-real-reason",
        "            if (rt->reason == HS_STOP_UNKNOWN)\n"
        "                rt->reason = HS_STOP_DEPFAILED;",
        "            rt->reason = HS_STOP_DEPFAILED;",
    ),
    (
        "exec-failed-called-start-failed",
        "            enter_stopped(rt, HS_STOP_EXECFAILED, status);",
        "            enter_stopped(rt, HS_STOP_STARTFAILED, status);",
    ),
    (
        "aborted-called-exec-failed",
        "            enter_stopped(rt, HS_STOP_STARTFAILED, status);",
        "            enter_stopped(rt, HS_STOP_EXECFAILED, status);",
    ),
    (
        "restarting-a-starting-unit-is-refused",
        "            return -EALREADY;\n        case HS_EV_STOP_TIMEOUT:",
        "            return -EPERM;\n        case HS_EV_STOP_TIMEOUT:",
    ),
    (
        "ready-twice-is-refused",
        "            return -EALREADY;\n        case HS_EV_START_FAILED:",
        "            return -EPERM;\n        case HS_EV_START_FAILED:",
    ),
    (
        "stopping-a-stopped-unit-is-refused",
        "            return 0; /* stopping what is already stopped is not an error */",
        "            return -EPERM;",
    ),
    (
        "overdue-stop-recorded-as-requested",
        """            enter_stopped(rt, rt->watchdog_fired ? HS_STOP_WATCHDOG
                          : rt->stop_overdue     ? HS_STOP_TIMEDOUT
                                                 : HS_STOP_TERMREQUEST,
                          status);""",
        "            enter_stopped(rt, HS_STOP_TERMREQUEST, status);",
    ),
    (
        "watchdog-exit-recorded-as-signal",
        """            enter_stopped(rt, rt->watchdog_fired ? HS_STOP_WATCHDOG
                                                 : reason_from_status(status),
                          status);""",
        "            enter_stopped(rt, reason_from_status(status), status);",
    ),
    (
        "start-mid-stop-is-not-busy",
        "            return -EBUSY; /* the caller queues this; we cannot start mid-stop */",
        "            return -EALREADY;",
    ),
    (
        "escalation-does-not-mark-overdue",
        "            rt->stop_escalated = true;\n            rt->stop_overdue = true;",
        "            rt->stop_escalated = true;",
    ),
    (
        "stop-request-still-restarts",
        "    if (rt->reason == HS_STOP_TERMREQUEST)\n        return HS_RESTART_NONE;",
        "    if (0)\n        return HS_RESTART_NONE;",
    ),
    (
        "watchdog-flag-not-set",
        "            rt->watchdog_fired = true;\n            rt->state = HS_SVC_STOPPING;",
        "            rt->state = HS_SVC_STOPPING;",
    ),
]


def run(cmd):
    return subprocess.run(cmd, capture_output=True, text=True)


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--build", default="build", help="meson build directory")
    ap.add_argument("--only", help="run a single mutation by name")
    ap.add_argument("--list", action="store_true", help="list the mutations")
    args = ap.parse_args()

    if args.list:
        for name, _, _ in MUTATIONS:
            print(name)
        return 0

    if not os.path.isfile(os.path.join(args.build, "build.ninja")):
        print(f"{args.build}: no build.ninja; run meson setup first", file=sys.stderr)
        return 2

    chosen = [m for m in MUTATIONS if args.only is None or m[0] == args.only]
    if not chosen:
        print(f"no mutation named {args.only}", file=sys.stderr)
        return 2

    # Everything that can return early has to happen above this line: the tool
    # owns a backup file from here on. A typo in --only once left
    # mutate-state.orig behind, and the next run refused to start.
    backup = os.path.join(args.build, "mutate-state.orig")
    if os.path.exists(backup):
        print(
            f"{backup} exists: a previous run was killed and {SOURCE} may be "
            "mutated. Restore it from git, then delete that file.",
            file=sys.stderr,
        )
        return 2

    with open(SOURCE, encoding="utf-8") as f:
        original = f.read()
    shutil.copyfile(SOURCE, backup)

    survived = []
    broke = []
    try:
        for name, old, new in chosen:
            hits = original.count(old)
            if hits != 1:
                broke.append((name, f"source text found {hits} times, want 1"))
                print(f"{name:42s} broke    source text is gone", flush=True)
                continue

            with open(SOURCE, "w", encoding="utf-8") as f:
                f.write(original.replace(old, new, 1))

            built = run(["ninja", "-C", args.build, TARGET])
            if built.returncode != 0:
                tail = (built.stderr or built.stdout).strip().splitlines()[-3:]
                broke.append((name, " | ".join(tail)))
                print(f"{name:42s} broke    does not compile", flush=True)
                continue

            test = run([os.path.join(args.build, TARGET)])
            if test.returncode == 0:
                survived.append(name)
                print(f"{name:42s} SURVIVED suite stayed green", flush=True)
            else:
                first = ""
                for line in (test.stdout or "").splitlines():
                    if line.startswith("FAIL"):
                        first = line
                        break
                print(f"{name:42s} caught   {first}", flush=True)
    finally:
        with open(SOURCE, "w", encoding="utf-8") as f:
            f.write(original)
        os.remove(backup)
        run(["ninja", "-C", args.build, TARGET])
        green = run([os.path.join(args.build, TARGET)]).returncode == 0

    print()
    total = len(chosen)
    print(f"{total} mutations, {total - len(survived) - len(broke)} caught, "
          f"{len(survived)} survived, {len(broke)} broke")
    if not green:
        print("the unmutated suite is red: restore the tree before reading this",
              file=sys.stderr)
        return 2
    for name, why in broke:
        print(f"  broke:    {name}: {why}", file=sys.stderr)
    for name in survived:
        print(f"  survived: {name}", file=sys.stderr)
    return 1 if (survived or broke) else 0


if __name__ == "__main__":
    sys.exit(main())
