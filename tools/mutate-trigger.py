#!/usr/bin/env python3
"""Break the failure triggers on purpose and check that the suite notices.

Conflicts= / OnFailure= / OnSuccess= have no unit-level surface: every one of
their decisions is made while a live service is coming up or going down, so the
judges that can see them are `tests/integration/trigger.sh` (what fires) and
`tests/integration/trigger-cascade.sh` (what happens when the named unit cannot
simply start). A mutation that compiles but changes an answer must make one of
those cells fail in at least one of the two.

Every mutation must be killed. Two kinds of failure are reported differently,
because they mean opposite things:

  survived   the suite stayed green. The mutation is a hole in the tests.
  broke      the mutation did not compile, or its source text is gone. The
             mutation is stale -- fix the mutation, not the test.

Sources are restored in a `finally` and the unmutated script is run once at the
end, so an interrupted run cannot leave a mutated tree looking green.

Usage:
  tools/mutate-trigger.py [--build DIR] [--only NAME] [--list]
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
        "onfailure-ignored",
        "src/service/after-stop.c",
        "    if (hs_state_is_failed(&svc->rt)) {",
        "    if (false && hs_state_is_failed(&svc->rt)) {",
    ),
    (
        "onfailure-fires-on-requested-stop",
        "src/service/after-stop.c",
        "    if (sup->shutting_down || svc->stop_requested || was_triggered)",
        "    if (sup->shutting_down || was_triggered)",
    ),
    (
        "triggered-fires-its-own",
        "src/service/after-stop.c",
        "    if (sup->shutting_down || svc->stop_requested || was_triggered)",
        "    if (sup->shutting_down || svc->stop_requested || (false && was_triggered))",
    ),
    (
        "conflicts-one-way",
        "src/service/deps.c",
        "            svc->con[svc->ncon++] = other;\n"
        "            other->con[other->ncon++] = svc;",
        "            svc->con[svc->ncon++] = other;\n"
        "            (void)other;",
    ),
    (
        # The wait is the key, not the stop: sending SIGTERM and proceeding is
        # exactly the window tests/integration/conflict.sh exists to catch, and
        # this suite's own cell 5 reads the answer the second starter gets.
        "conflicts-not-waited-for",
        "src/service/gate.c",
        "    if (hs_conflicts_hold(sup, svc)) {\n"
        "        svc->waiting_conflicts = true;\n"
        "        return -EAGAIN;\n"
        "    }\n",
        "    (void)hs_conflicts_hold(sup, svc);\n",
    ),
    (
        # The named unit is started through the same gate a client's start
        # goes through. Starting it directly skips both the "already up" answer
        # and the conflict hold, so a rescue unit lands on top of a stop.
        "trigger-target-skips-the-gate",
        "src/service/after-stop.c",
        "        hs_log(HS_LOG_NOTICE, \"service %s: %s %s\", svc->name, key, t->name);\n"
        "        t->triggered = true;\n"
        "        (void)hs_supervisor_activate(sup, t, HS_ACT_TRIGGER);",
        "        hs_log(HS_LOG_NOTICE, \"service %s: %s %s\", svc->name, key, t->name);\n"
        "        t->triggered = true;\n"
        "        (void)hs_supervisor_start(sup, t);",
    ),
    (
        # The `triggered` bit is set when the name is read, not when the target
        # runs. A start that is taken back before it happens must not keep the
        # bit: the target's next failure would then never fire its own trigger.
        "cancelled-trigger-keeps-its-bit",
        "src/service/supervise.c",
        "    svc->triggered = false;\n",
        "    (void)0;\n",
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
    judges = [
        ("trigger.sh", ["sh", "tests/integration/trigger.sh",
                  manager, ctl]),
        ("trigger-cascade.sh", ["sh", "tests/integration/trigger-cascade.sh",
                  manager, ctl]),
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

            built = mj.run(["ninja", "-C", args.build, "src/helmsman",
                            "src/helmsmanctl"])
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
                    print(f"{name:44s} SURVIVED the suite stayed green", flush=True)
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
