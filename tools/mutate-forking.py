#!/usr/bin/env python3
"""Break Type=forking on purpose and check that the suite notices.

The unit suite can only be said to cover a decision if a wrong decision fails
it. `mutate-state.py` does this for the transition table with a single binary;
forking is spread across four files and its hard half is only reachable from a
live start, so this tool has two judges and keeps the order that costs least:

  1. `tests/unit/test-forking` -- the parsers, the identity comparison, the
     load-time rules. Cheap, and it answers first.
  2. `tests/integration/forking.sh` and `tests/integration/forking-policy.sh`
     -- the live cells, rebuilt manager and all. Only run when the unit judge
     let the mutation through, so a mutation the unit suite already kills never
     pays for a manager start.

Every mutation must be killed by one of them. Two kinds of failure are
reported differently, because they mean opposite things:

  survived   both judges stayed green. The mutation is a hole in the tests.
  broke      the mutation did not compile, or its source text is gone. The
             mutation is stale -- fix the mutation, not the test.

Sources are restored in a `finally` and the unmutated suite is rebuilt and run
once at the end, so an interrupted run cannot leave a mutated tree looking
green. Unlike mutate-state.py this tool keeps no backup file on disk: the
originals are held in memory and rewritten, and a `SIGKILL` in the middle is
answered by `git diff` saying so.

Usage:
  tools/mutate-forking.py [--build DIR] [--only NAME] [--list]
"""

import argparse
import os
import subprocess
import sys

# (name, path, original text, mutated text). Each original must occur exactly
# once: a refactor that moves the code makes this script fail loudly instead of
# quietly mutating nothing.
MUTATIONS = [
    (
        "identity-never-refuses",
        "src/service/forking.c",
        "    return pid_ticks < launcher_ticks ? HS_FORKING_PID_OTHER\n"
        "                                      : HS_FORKING_PID_MAIN;",
        "    return HS_FORKING_PID_MAIN;",
    ),
    (
        "unbound-adopts-anyway",
        "src/service/forking.c",
        "    if (launcher_ticks == 0)\n        return HS_FORKING_PID_UNBOUND;",
        "    if (launcher_ticks == 0)\n        return HS_FORKING_PID_MAIN;",
    ),
    (
        "not-a-regular-file-anyway",
        "src/service/forking.c",
        "    if (!S_ISREG(st.st_mode)) {",
        "    if (0 && !S_ISREG(st.st_mode)) {",
    ),
    (
        "empty-pidfile-rejected",
        "src/service/forking.c",
        "    if (rc == -ENOENT || rc == -EACCES || rc == -EAGAIN) {",
        "    if (rc == -ENOENT || rc == -EACCES) {",
    ),
    (
        "missing-pidfile-rejected",
        "src/service/forking.c",
        "    if (rc == -ENOENT || rc == -EACCES || rc == -EAGAIN) {",
        "    if (rc == -EACCES || rc == -EAGAIN) {",
    ),
    (
        "launcher-exit-status-ignored",
        "src/service/forking.c",
        "    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {",
        "    if (!WIFEXITED(status)) {",
    ),
    (
        "forking-timeout-branch-dropped",
        "src/service/deadlines.c",
        "    } else if (svc->pidfile_timer) {",
        "    } else if (0) {",
    ),
    (
        "zero-is-a-pid",
        "src/service/forking.c",
        "    if (end == p || errno != 0 || v <= 0 || v > HS_PID_MAX_VALUE) {",
        "    if (end == p || errno != 0 || v > HS_PID_MAX_VALUE) {",
    ),
    (
        "trailing-junk-accepted",
        "src/service/forking.c",
        "        if (*p != ' ' && *p != '\\t' && *p != '\\n' && *p != '\\r') {",
        "        if (0) {",
    ),
    (
        "stop-never-checks-identity",
        "src/service/forking.c",
        "    return ticks == svc->main_start_ticks ? HS_FORKING_PID_MAIN\n"
        "                                          : HS_FORKING_PID_OTHER;",
        "    return HS_FORKING_PID_MAIN;",
    ),
    (
        "adopted-start-skips-exec-start-post",
        "src/service/forking.c",
        "    if (hs_start_post_begin(svc) < 0)",
        "    if (0)",
    ),
    (
        "launcher-exit-read-as-the-unit's",
        "src/service/reap.c",
        "        if (hs_forking_launcher_exit(svc, status))\n            continue;",
        "        if (0)\n            continue;",
    ),
    (
        "forget-keeps-the-old-identity",
        "src/service/after-stop.c",
        "    hs_forking_forget(svc);",
        "    (void)0;",
    ),
    (
        "stop-side-zero-is-unbound",
        "src/service/forking.c",
        "    if (svc->main_start_ticks == 0)\n        return HS_FORKING_PID_MAIN;",
        "    if (svc->main_start_ticks == 0)\n        return HS_FORKING_PID_UNBOUND;",
    ),
    # Ownership is a question about the other units, not about time. Flip the
    # state test so that no unit can ever answer it, and the file's pid is taken
    # by whichever start happens to be running -- including one that is already
    # another unit's main process.
    (
        "one-process-two-units",
        "src/service/forking.c",
        "        if (o->rt.state == HS_SVC_STARTED || o->rt.state == HS_SVC_STARTING ||\n"
        "            o->rt.state == HS_SVC_STOPPING)\n"
        "            return o;",
        "        if (0)\n"
        "            return o;",
    ),
    # The other half of ownership: units whose main process the manager forked
    # itself record no start time. Ask for one anyway and those units are
    # invisible -- the file's pid falls through to the clock, which is on the
    # wrong side of it here, and a forking unit adopts a simple unit's main
    # process.
    (
        "owner-with-no-clock",
        "src/service/forking.c",
        "        if (o->main_start_ticks != 0 && o->main_start_ticks != ticks)",
        "        if (o->main_start_ticks != ticks)",
    ),
    (
        "self-guard-dropped",
        "src/service/forking.c",
        "    if (pid == getpid())\n        return HSF_SELF;",
        "    if (0)\n        return HSF_SELF;",
    ),
    # A request to stop is held final twice -- by the decision (a TERMREQUEST
    # reason is not a failure) and by the caller (a stop_requested flag) -- so
    # disabling one of them changes nothing any test can see. This mutation
    # takes the rule itself: a clean exit that starts to read as a failure.
    (
        "a-clean-exit-is-a-failure",
        "src/service/state.c",
        "    case HS_STOP_NORMAL:\n"
        "    case HS_STOP_TERMREQUEST:\n"
        "    case HS_STOP_UNKNOWN:\n"
        "        return false;",
        "    case HS_STOP_NORMAL:\n"
        "    case HS_STOP_TERMREQUEST:\n"
        "    case HS_STOP_UNKNOWN:\n"
        "        return true;",
    ),
    (
        "stopping-owner-is-not-an-owner",
        "src/service/forking.c",
        "        if (o->rt.state == HS_SVC_STARTED || o->rt.state == HS_SVC_STARTING ||\n"
        "            o->rt.state == HS_SVC_STOPPING)\n"
        "            return o;",
        "        if (o->rt.state == HS_SVC_STARTED || o->rt.state == HS_SVC_STARTING)\n"
        "            return o;",
    ),
]


def run(cmd):
    return subprocess.run(cmd, capture_output=True, text=True)


def first_failure(stdout, stderr):
    for line in (stdout or "").splitlines():
        if line.startswith("FAIL"):
            return line.strip()
    for line in (stderr or "").splitlines():
        if line.startswith("FAIL"):
            return line.strip()
    return ""


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--build", default="build", help="meson build directory")
    ap.add_argument("--only", help="run a single mutation by name")
    ap.add_argument("--list", action="store_true", help="list the mutations")
    args = ap.parse_args()

    if args.list:
        for name, _, _, _ in MUTATIONS:
            print(name)
        return 0

    if not os.path.isfile(os.path.join(args.build, "build.ninja")):
        print(f"{args.build}: no build.ninja; run meson setup first", file=sys.stderr)
        return 2

    chosen = [m for m in MUTATIONS if args.only is None or m[0] == args.only]
    if not chosen:
        print(f"no mutation named {args.only}", file=sys.stderr)
        return 2

    originals = {}
    for _, path, _, _ in chosen:
        if path not in originals:
            with open(path, encoding="utf-8") as f:
                originals[path] = f.read()

    unit_target = os.path.join(args.build, "tests/unit/test-forking")
    manager = os.path.join(args.build, "src/helmsman")
    ctl = os.path.join(args.build, "src/helmsmanctl")
    survived = []
    broke = []

    def kill_by_unit():
        built = run(["ninja", "-C", args.build, "tests/unit/test-forking"])
        if built.returncode != 0:
            return None, "does not compile"
        res = run([unit_target])
        return res.returncode != 0, first_failure(res.stdout, res.stderr)

    def kill_by_integration():
        built = run(["ninja", "-C", args.build, "src/helmsman", "src/helmsmanctl"])
        if built.returncode != 0:
            return None, "does not compile"
        for script in ("tests/integration/forking.sh",
                       "tests/integration/forking-policy.sh"):
            res = run(["sh", script, manager, ctl])
            if res.returncode != 0:
                return True, first_failure(res.stdout, res.stderr)
        return False, ""

    try:
        for name, path, old, new in chosen:
            source = originals[path]
            hits = source.count(old)
            if hits != 1:
                broke.append((name, f"source text found {hits} times, want 1"))
                print(f"{name:44s} broke    source text is gone", flush=True)
                continue

            with open(path, "w", encoding="utf-8") as f:
                f.write(source.replace(old, new, 1))

            red, why = kill_by_unit()
            if red is None:
                broke.append((name, why))
                print(f"{name:44s} broke    {why}", flush=True)
                with open(path, "w", encoding="utf-8") as f:
                    f.write(source)
                continue
            if red:
                print(f"{name:44s} caught   unit: {why}", flush=True)
                with open(path, "w", encoding="utf-8") as f:
                    f.write(source)
                continue

            red, why = kill_by_integration()
            if red is None:
                broke.append((name, why))
                print(f"{name:44s} broke    {why}", flush=True)
            elif red:
                print(f"{name:44s} caught   integration: {why}", flush=True)
            else:
                survived.append(name)
                print(f"{name:44s} SURVIVED both judges stayed green", flush=True)

            with open(path, "w", encoding="utf-8") as f:
                f.write(source)
    finally:
        for path, text in originals.items():
            with open(path, "w", encoding="utf-8") as f:
                f.write(text)

    print()
    total = len(chosen)
    print(f"{total} mutations, {total - len(survived) - len(broke)} caught, "
          f"{len(survived)} survived, {len(broke)} broke")

    # The tree is clean again; prove it by running both judges once.
    green = True
    if run(["ninja", "-C", args.build, "tests/unit/test-forking",
            "src/helmsman", "src/helmsmanctl"]).returncode != 0:
        green = False
    elif run([unit_target]).returncode != 0:
        green = False
    elif run(["sh", "tests/integration/forking.sh", manager, ctl]).returncode != 0:
        green = False
    elif run(["sh", "tests/integration/forking-policy.sh",
              manager, ctl]).returncode != 0:
        green = False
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
