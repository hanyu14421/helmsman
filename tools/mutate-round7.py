#!/usr/bin/env python3
"""Break the seventh round and check that the suite notices.

Three rules that only exist when more than one unit is waiting:

  - a template's Requires=/After= belong to the template, not to the first
    instance that happens to be cloned from it
  - a requirement that failed fails everyone who waited on it
  - a unit held back by After= is not started by the same notify pass that
    releases it

  survived   the suite stayed green, so the rule is not pinned.
  broke      the mutation did not compile, or its source text is gone; fix the
             mutation, not the test.

Sources are restored in a `finally` and the unmutated scripts are run at the
end, so an interrupted run cannot leave a mutated tree looking green.

Usage:
  tools/mutate-round7.py [--build DIR] [--only NAME] [--list]
"""

import argparse
import os
import subprocess
import sys

# (name, path, original text, mutated text, integration script to judge it).
# Each original must occur exactly once: a refactor that moves the code makes
# this script fail loudly instead of quietly mutating nothing.
MUTATIONS = [
    (
        # The service table walked, the template table not: the dependency is
        # on disk, unloaded, and the first connection reports it missing.
        "template-refs-not-walked",
        "src/service/units.c",
        "            grew += pull_in_cfg(sup, dirs, &sup->templates[i].cfg);",
        "            grew += 0;",
        "template-deps.sh+template-storm.sh",
    ),
    (
        # A dependency that failed leaves its waiters waiting forever instead
        # of failing them: eight units sit in "waiting" and never answer.
        "dep-failure-not-propagated",
        "src/service/gate.c",
        "            } else if (rc == -HS_EDEPFAILED) {\n"
        "                mark_failed(sup, svc);",
        "            } else if (false) {\n"
        "                mark_failed(sup, svc);",
        "gate-stress.sh",
    ),
    (
        # After= read and ignored: the ordering hold never parks anybody.
        "ordering-hold-ignored",
        "src/service/gate.c",
        "        if (ordering_hold(svc->ord[i]))",
        "        if (ordering_hold(svc->ord[i]) && false)",
        "gate-stress.sh",
    ),
    (
        # The window a stop opens, announced to nobody: the transition happens,
        # `status` reads the runtime state and looks right, and a subscriber
        # jumps from started to stopped with no way to tell a stop that took
        # three seconds from one that never got going.
        "stop-does-not-announce-the-window",
        "src/service/supervise.c",
        "    if (svc->cfg.kind != HS_UNIT_MOUNT)\n"
        "        hs_supervisor_report_state(svc);",
        "    if (false)\n"
        "        hs_supervisor_report_state(svc);",
        "subscribe.sh",
    ),
    (
        # A mount's state word with a service's reason: "unmounting (ok)" about
        # a file system that is still mounted, because the only reason that
        # exists before the kernel answers is the one from its own start.
        "mount-stop-borrows-the-start-reason",
        "src/service/supervise.c",
        "    if (svc->cfg.kind != HS_UNIT_MOUNT)\n"
        "        hs_supervisor_report_state(svc);",
        "    hs_supervisor_report_state(svc);",
        "mount-unit.sh",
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
        for name, _, _, _, _ in MUTATIONS:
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
    for _, path, _, _, _ in chosen:
        if path not in originals:
            with open(path, encoding="utf-8") as f:
                originals[path] = f.read()

    manager = os.path.join(args.build, "src/helmsman")
    ctl = os.path.join(args.build, "src/helmsmanctl")
    survived = []
    broke = []

    def judge(script):
        built = run(["ninja", "-C", args.build, "src/helmsman", "src/helmsmanctl"])
        if built.returncode != 0:
            return None, "does not compile"
        if script == "unit":
            # The unit tests that own these two rules, built by name so the
            # whole suite does not have to run twelve times.
            for test in ("tests/unit/test-loading", "tests/unit/test-sections",
                         "tests/unit/test-accept"):
                built = run(["ninja", "-C", args.build, test])
                if built.returncode != 0:
                    return None, "does not compile"
                res = run([os.path.join(args.build, test)])
                if res.returncode != 0:
                    why = first_failure(res.stdout, res.stderr)
                    return True, f"{os.path.basename(test)}: {why}"
            return False, ""
        # A "+" joins several judges: the shape of one instance's closure and
        # what eight instances do with the same missing dependency are two
        # facts, and a mutation that hides the dependency has to fail both.
        for one in script.split("+"):
            res = run(["sh", "tests/integration/" + one, manager, ctl])
            if res.returncode != 0:
                why = first_failure(res.stdout, res.stderr)
                return True, f"{one}: {why}"
        return False, ""

    try:
        for name, path, old, new, script in chosen:
            source = originals[path]
            hits = source.count(old)
            if hits != 1:
                broke.append((name, f"source text found {hits} times, want 1"))
                print(f"{name:44s} broke    source text is gone", flush=True)
                continue

            with open(path, "w", encoding="utf-8") as f:
                f.write(source.replace(old, new, 1))

            red, why = judge(script)
            if red is None:
                broke.append((name, why))
                print(f"{name:44s} broke    {why}", flush=True)
            elif red:
                print(f"{name:44s} caught   {why}", flush=True)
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

    for name, why in broke:
        print(f"  broke:    {name}: {why}", file=sys.stderr)
    for name in survived:
        print(f"  survived: {name}", file=sys.stderr)
    return 1 if (survived or broke) else 0


if __name__ == "__main__":
    sys.exit(main())
