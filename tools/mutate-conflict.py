#!/usr/bin/env python3
"""Break the conflict wait on purpose and check that the suite notices.

Conflicts= has one promise -- "these two are never both up" -- and its whole
difficulty is the window between sending a stop and the process being gone.
`tests/integration/conflict.sh` is the only judge that can see that window, so
each mutation here removes one part of the hold or of the wake and expects a
cell to go red.

Every mutation must be killed. Two kinds of failure are reported differently,
because they mean opposite things:

  survived   the suite stayed green. The mutation is a hole in the tests.
  broke      the mutation did not compile, or its source text is gone. The
             mutation is stale -- fix the mutation, not the test.

Sources are restored in a `finally` and the unmutated script is run once at the
end, so an interrupted run cannot leave a mutated tree looking green.

Usage:
  tools/mutate-conflict.py [--build DIR] [--only NAME] [--list]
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
        # A unit in `stopping` still has a process. Treating it as free is the
        # bug the hold was written for: cell 1 starts the conflicting unit and
        # finds it up next to a stop that has not finished.
        "stopping-is-not-a-window",
        "src/service/conflicts.c",
        "        if (c->rt.state == HS_SVC_STOPPING) {\n"
        "            held = true;\n"
        "            continue;\n"
        "        }\n",
        "        (void)0;\n",
    ),
    (
        # Waiting without recording it: the stop completes, but nothing knows
        # who was passed over, so the start never happens and the caller is told
        # the wrong reason.
        "wait-not-recorded",
        "src/service/deps.c",
        "    if (hs_conflicts_hold(sup, svc)) {\n"
        "        svc->waiting_conflicts = true;\n"
        "        return -EAGAIN;\n"
        "    }\n",
        "    if (hs_conflicts_hold(sup, svc))\n"
        "        return -EAGAIN;\n",
    ),
    (
        # The wake must re-ask every gate, not just start: a unit held by a
        # conflict may also need a requirement, and cell 6 checks that the
        # requirement comes up first.
        "wake-skips-the-gate",
        "src/service/conflicts.c",
        "        (void)hs_supervisor_start_with_deps(sup, c);",
        "        (void)hs_supervisor_start(sup, c);",
    ),
    (
        # Waking everyone who ever conflicted with this unit -- not only the
        # ones that are waiting right now -- brings up a start that was
        # cancelled. Cell 3 stops a waiting unit and expects it to stay down.
        "wake-on-any-stop",
        "src/service/conflicts.c",
        "        if (!c->waiting_conflicts)\n"
        "            continue;\n"
        "        c->waiting_conflicts = false;",
        "        c->waiting_conflicts = false;",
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

    manager = os.path.join(args.build, "src/helmsman")
    ctl = os.path.join(args.build, "src/helmsmanctl")
    survived = []
    broke = []

    def kill_by_integration():
        built = run(["ninja", "-C", args.build, "src/helmsman", "src/helmsmanctl"])
        if built.returncode != 0:
            return None, "does not compile"
        res = run(["sh", "tests/integration/conflict.sh", manager, ctl])
        return res.returncode != 0, first_failure(res.stdout, res.stderr)

    try:
        for name, path, old, new in chosen:
            source = originals[path]
            hits = source.count(old)
            if hits != 1:
                broke.append((name, f"source text found {hits} times, want 1"))
                print(f"{name:32s} broke    source text is gone", flush=True)
                continue

            with open(path, "w", encoding="utf-8") as f:
                f.write(source.replace(old, new, 1))

            red, why = kill_by_integration()
            if red is None:
                broke.append((name, why))
                print(f"{name:32s} broke    {why}", flush=True)
            elif red:
                print(f"{name:32s} caught   integration: {why}", flush=True)
            else:
                survived.append(name)
                print(f"{name:32s} SURVIVED the suite stayed green", flush=True)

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

    # The tree is clean again; prove it by running the suite once.
    green = run(["ninja", "-C", args.build, "src/helmsman",
                 "src/helmsmanctl"]).returncode == 0
    if green:
        green = run(["sh", "tests/integration/conflict.sh",
                     manager, ctl]).returncode == 0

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
