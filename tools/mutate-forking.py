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
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import mutation_judge as mj  # noqa: E402  (tools/ is not a package)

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
        return 2

    dirty = mj.dirty_tree()
    if dirty:
        print(dirty, file=sys.stderr)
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

    mj.guard_sources(originals)

    manager = os.path.join(args.build, "src/helmsman")
    ctl = os.path.join(args.build, "src/helmsmanctl")
    unit_target = os.path.join(args.build, "tests/unit/test-forking")
    targets = ["tests/unit/test-forking", "src/helmsman", "src/helmsmanctl"]
    # Both judges, both run: the unit test answers for the parsers and the
    # identity comparison, and the integration scripts answer for what only a
    # manager start can show. All of them run, so a green unit test cannot
    # stand in for a mutation the integration side would have caught.
    judges = [
        ("unit", [unit_target]),
        ("forking", ["sh", "tests/integration/forking.sh", manager, ctl]),
        ("forking-policy",
         ["sh", "tests/integration/forking-policy.sh", manager, ctl]),
    ]
    caught, survived, broke, unknown = [], [], [], []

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

            built = mj.run(["ninja", "-C", args.build, *targets])
            if built.returncode != 0:
                broke.append((name, f"does not compile: {mj.why_red(built)}"))
                print(f"{name:44s} broke    does not compile", flush=True)
            else:
                verdict, why = mj.judge_all(judges)
                if verdict == mj.RED:
                    caught.append(name)
                    print(f"{name:44s} caught   {why}", flush=True)
                elif verdict == mj.SKIP:
                    unknown.append((name, why))
                    print(f"{name:44s} n/a      {why}", flush=True)
                else:
                    survived.append(name)
                    print(f"{name:44s} SURVIVED both judges stayed green", flush=True)

            with open(path, "w", encoding="utf-8") as f:
                f.write(source)
    finally:
        for path, text in originals.items():
            with open(path, "w", encoding="utf-8") as f:
                f.write(text)

    clean = mj.restored(args.build, targets, judges)
    if clean:
        print(clean, file=sys.stderr)
        return 2
    return mj.finish([m[0] for m in chosen], caught, survived, broke, unknown)


if __name__ == "__main__":
    sys.exit(main())
