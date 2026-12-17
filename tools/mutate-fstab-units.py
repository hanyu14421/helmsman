#!/usr/bin/env python3
"""Break the fstab generator on purpose and check that the suite notices.

The generator has one judge: `tests/integration/fstab-units.sh`. It asserts what
a wrong generator gets wrong -- the unit's name comes from Where, a mount point
that is already there is adopted rather than mounted twice, `noauto` and the
boot's own paths never become units -- and it mounts nothing, so a mutation
that changes an answer cannot change the machine.

  survived   the suite stayed green. The mutation is a hole in the test.
  broke      the mutation did not compile, or its source text is gone.

Sources are restored in a `finally`, and the unmutated suite is run once at the
end, so an interrupted run cannot leave a mutated tree looking green.

Usage:
  tools/mutate-fstab-units.py [--build DIR] [--only NAME] [--list]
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
        "unit-name-not-derived-from-where",
        "src/boot/fstab-units.c",
        '    n = snprintf(name, name_cap, "%s.mount", base);',
        '    n = snprintf(name, name_cap, "mount-%s.mount", base);',
    ),
    (
        "child-does-not-require-its-parent",
        "src/boot/fstab-units.c",
        '                 parent ? "Requires=" : "", parent ? parent : "",',
        '                 "", "",',
    ),
    (
        "generator-ignores-the-skip-reasons",
        "src/boot/fstab-units.c",
        "        if (hs_fstab_skip_reason(e) != HS_FSTAB_MOUNT) {",
        "        if (hs_fstab_skip_reason(e) == HS_FSTAB_SKIP_NETWORK) {",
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
        res = run(["sh", "tests/integration/fstab-units.sh", manager, ctl])
        return res.returncode != 0, first_failure(res.stdout, res.stderr)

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

            red, why = kill_by_integration()
            if red is None:
                broke.append((name, why))
                print(f"{name:44s} broke    {why}", flush=True)
            elif red:
                print(f"{name:44s} caught   integration: {why}", flush=True)
            else:
                survived.append(name)
                print(f"{name:44s} SURVIVED the suite stayed green", flush=True)

            with open(path, "w", encoding="utf-8") as f:
                f.write(source)
    finally:
        for path, text in originals.items():
            with open(path, "w", encoding="utf-8") as f:
                f.write(text)

    # Restoring the sources is not enough: the last mutation's binary is still
    # what the next command would run, and an unrelated red in the suite one
    # step later is a confusing way to learn that. Rebuild what this script
    # judged, so the tree it leaves behind is the tree it read.
    run(["ninja", "-C", args.build, "src/helmsman", "src/helmsmanctl"])

    print()
    total = len(chosen)
    print(f"{total} mutations, {total - len(survived) - len(broke)} caught, "
          f"{len(survived)} survived, {len(broke)} broke")

    # The tree is clean again; prove it by running the suite once.
    green = run(["ninja", "-C", args.build, "src/helmsman",
                 "src/helmsmanctl"]).returncode == 0
    if green:
        green = run(["sh", "tests/integration/fstab-units.sh",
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

