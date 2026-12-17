#!/usr/bin/env python3
"""Break the rename and the migration, one at a time.

The rename has two halves and each half has a failure mode that a green suite
would not notice on its own: the refusal can name the wrong word (or no word),
and the migration can change the meaning while keeping the shape. Every
mutation below removes exactly one of those and names the case that must go
red -- including the one that only an operator would notice, the missing
`--migrate` in the reply of `ctl load`.

  - the value table: `oneshot` may not become `spawn`
  - the direction word: `After=` may not become `Order=before`
  - the section test: `[Mount] Type=` is a filesystem, not a readiness state
  - the length test: a migration that truncates is a migration that lies
  - the pointer: a refusal that does not say how to fix it

Usage:
  tools/mutate-migrate.py [--build DIR] [--only NAME] [--list]
"""

import argparse
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import mutation_judge as mj  # noqa: E402  (tools/ is not a package)

# (name, path, original text, mutated text, judge).
# Each original must occur exactly once: a refactor that moves the code makes
# this script fail loudly instead of quietly mutating nothing.
MUTATIONS = [
    (
        # The migration keeps the shape of a oneshot and loses what it meant:
        # a service that runs once becomes one that is "started at spawn",
        # which is the outcome this half of the rename exists to prevent.
        "oneshot-becomes-spawn",
        "src/unit/migrate.c",
        '{ "oneshot", "exit" },',
        '{ "oneshot", "spawn" },',
        "unit:test-migrate",
    ),
    (
        # The direction word is dropped: `After=` migrates to `Order=before`,
        # which reverses the order instead of refusing to guess.
        "order-direction-flipped",
        "src/unit/migrate.c",
        '{ "Unit", "After", "Order=after" },',
        '{ "Unit", "After", "Order=before" },',
        "unit:test-migrate",
    ),
    (
        # The section test goes: `[Mount] Type=tmpfs` becomes `Ready=tmpfs`,
        # turning a working fstab unit into one the loader refuses.
        "mount-type-renamed",
        "src/unit/migrate.c",
        "        if (strcmp(rows[i].section, section) != 0)\n            continue;",
        "        if (0)\n            continue;",
        "unit:test-migrate",
    ),
    (
        # A short buffer returns "migrated" with a truncated line: the file
        # then loads and says something nobody wrote.
        "truncation-reports-success",
        "src/unit/migrate.c",
        "return n > 0 && (size_t)n < cap;",
        "return n != 0;",
        "unit:test-migrate",
    ),
    (
        # The refusal names the word and not the tool: the reader is left to
        # find `--migrate` in a help text, which is where the old spelling went
        # to die quietly.
        "migrate-pointer-dropped",
        "src/unit/load.c",
        '"this dialect renamed the key; `helmsman-check "\n'
        '                            "--migrate` rewrites a unit file");',
        '"this dialect renamed the key");',
        "migrate.sh",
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
    check = os.path.join(args.build, "src/helmsman-check")

    def judges_for(spec):
        """The judge a mutation names, as [(label, argv)]."""
        parts = spec.split(":")
        if parts[0] == "unit":
            return [(spec, [os.path.join(args.build, "tests/unit", parts[1]),
                            *parts[2:]])]
        argv = ["sh", "tests/integration/" + spec, manager, ctl]
        # migrate.sh skips its migration block without a checker, which would
        # hide the half of the rename the mutation is about.
        if spec == "migrate.sh":
            argv.append(check)
        return [(spec, argv)]

    def targets_for(spec):
        """Everything this mutation's judge runs, and nothing more.

        A unit judge reads a binary this script has to build: rebuilding only
        the manager leaves the old test executable in place, and the judgement
        is then about the previous mutation's code -- which reads as SURVIVED.
        """
        targets = ["src/helmsman", "src/helmsmanctl"]
        parts = spec.split(":")
        if parts[0] == "unit":
            targets.append("tests/unit/" + parts[1])
        else:
            targets.append("src/helmsman-check")
        return targets

    caught, survived, broke, unknown = [], [], [], []
    try:
        for name, path, old, new, spec in chosen:
            source = originals[path]
            hits = source.count(old)
            if hits != 1:
                broke.append((name, f"source text found {hits} times, want 1"))
                print(f"{name:32s} broke    source text is gone", flush=True)
                continue

            with open(path, "w", encoding="utf-8") as f:
                f.write(source.replace(old, new, 1))
            built = mj.run(["ninja", "-C", args.build, *targets_for(spec)])
            if built.returncode != 0:
                broke.append((name, "does not compile: " + mj.why_red(built)))
                print(f"{name:32s} broke    does not compile", flush=True)
            else:
                verdict, why = mj.judge_all(judges_for(spec))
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

    # Prove the tree is clean: rebuild, then run every judge once, unmutated.
    verify, seen = [], set()
    for mutation in chosen:
        if mutation[4] in seen:
            continue
        seen.add(mutation[4])
        verify.extend(judges_for(mutation[4]))
    every = ["src/helmsman", "src/helmsmanctl", "src/helmsman-check"]
    for mutation in chosen:
        for one in targets_for(mutation[4]):
            if one not in every:
                every.append(one)
    clean = mj.restored(args.build, every, verify)
    if clean:
        print(clean, file=sys.stderr)
        return 2
    return mj.finish([m[0] for m in chosen], caught, survived, broke, unknown)


if __name__ == "__main__":
    sys.exit(main())
