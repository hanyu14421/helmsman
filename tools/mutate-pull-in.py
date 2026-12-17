#!/usr/bin/env python3
"""Break "a name is worth a file read" and check that the suite notices.

The loading rule has one judge: `tests/integration/pull-in.sh`. It boots with an
empty unit directory, puts the files there afterwards, and asks for starts --
which is the only shape in which "on disk but not loaded" can exist while the
boot scan is still eager.

Every mutation must be killed:

  survived   the suite stayed green, so the rule is not pinned.
  broke      the mutation did not compile, or its source text is gone; fix the
             mutation, not the test.

Sources are restored in a `finally` and the unmutated script is run at the end,
so an interrupted run cannot leave a mutated tree looking green.

Usage:
  tools/mutate-pull-in.py [--build DIR] [--only NAME] [--list]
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
        # The whole point: the file is never read, so a required name that is
        # on disk is judged missing and the dependent start fails.
        "pull-in-never-reads",
        "src/service/units.c",
        "    if (hs_unit_resolve(dirs, name, path, sizeof(path)) != 0)\n"
        "        return NULL;",
        "    if (hs_unit_resolve(dirs, name, path, sizeof(path)) != 0)\n"
        "        return NULL;\n"
        "    return NULL;",
    ),
    (
        # Masking is the operator's decision; a reference is not allowed to
        # undo it by naming the unit, and the log has to say so.
        "pull-in-ignores-the-mask",
        "src/service/units.c",
        "        /* An empty file and a mask both end in \"not loaded\", but only one of\n"
        "         * them is the operator talking. Say which, or the name looks broken. */\n"
        "        hs_log(HS_LOG_NOTICE, \"unit %s: masked, not read by name\", name);\n"
        "        return NULL;\n"
        "    }",
        "        /* An empty file and a mask both end in \"not loaded\", but only one of\n"
        "         * them is the operator talking. Say which, or the name looks broken. */\n"
        "        hs_log(HS_LOG_NOTICE, \"unit %s: masked, not read by name\", name);\n"
        "    }",
    ),
    (
        # A pulled-in unit may point further. One round is not the closure:
        # the head of a chain would find its neighbour and stop.
        "pull-in-one-round-only",
        "src/service/units.c",
        "    for (round = 0; round < HS_PULL_IN_ROUNDS; round++) {",
        "    for (round = 0; round < 1; round++) {",
    ),
    (
        # `start` on a name nobody read is a file read, not "no such unit".
        "start-does-not-pull-in",
        "src/control/commands.c",
        "        svc = hs_supervisor_pull_in(ctl->sup, &ctl->dirs, name);",
        "        svc = NULL;",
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
        ("pull-in.sh", ["sh", "tests/integration/pull-in.sh",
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
