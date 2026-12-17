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
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import mutation_judge as mj  # noqa: E402  (tools/ is not a package)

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
        "src/service/gate.c",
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




def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--build", default="build", help="meson build directory")
    ap.add_argument("--only", help="run a single mutation by name")
    ap.add_argument("--list", action="store_true", help="list the mutations")
    args = ap.parse_args()

    if args.list:
        for mutation in MUTATIONS:
            print(mutation[0])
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
    for mutation in chosen:
        path = mutation[1]
        if path not in originals:
            with open(path, encoding="utf-8") as f:
                originals[path] = f.read()

    mj.guard_sources(originals)

    manager = os.path.join(args.build, "src/helmsman")
    ctl = os.path.join(args.build, "src/helmsmanctl")
    judges = [("integration", ["sh", "tests/integration/conflict.sh",
                              manager, ctl])]
    caught, survived, broke, unknown = [], [], [], []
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

            built = mj.run(["ninja", "-C", args.build, "src/helmsman",
                            "src/helmsmanctl"])
            if built.returncode != 0:
                broke.append((name, f"does not compile: {mj.why_red(built)}"))
                print(f"{name:32s} broke    does not compile", flush=True)
            else:
                verdict, why = mj.judge_all(judges)
                if verdict == mj.RED:
                    caught.append(name)
                    print(f"{name:32s} caught   {why}", flush=True)
                elif verdict == mj.SKIP:
                    unknown.append((name, why))
                    print(f"{name:32s} n/a      {why}", flush=True)
                else:
                    survived.append(name)
                    print(f"{name:32s} SURVIVED the suite stayed green", flush=True)
            with open(path, "w", encoding="utf-8") as f:
                f.write(source)
    finally:
        for path, text in originals.items():
            with open(path, "w", encoding="utf-8") as f:
                f.write(text)

    clean = mj.restored(args.build, ['src/helmsman', 'src/helmsmanctl'], judges)
    if clean:
        print(clean, file=sys.stderr)
        return 2
    return mj.finish([m[0] for m in chosen], caught, survived, broke, unknown)


if __name__ == "__main__":
    sys.exit(main())
