#!/usr/bin/env python3
"""Break the seventh round and check that the suite notices.

Three rules that only exist when more than one unit is waiting:

  - a template's Gate=/Order=after  belong to the template, not to the first
    instance that happens to be cloned from it
  - a requirement that failed fails everyone who waited on it
  - a unit held back by Order=after  is not started by the same notify pass that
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
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import mutation_judge as mj  # noqa: E402  (tools/ is not a package)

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
        "gate-stress.sh+deps-stress.sh",
    ),
    (
        # Order=after  read and ignored: the ordering hold never parks anybody.
        "ordering-hold-ignored",
        "src/service/gate.c",
        "        if (ordering_hold(svc->ord[i]))",
        "        if (ordering_hold(svc->ord[i]) && false)",
        "gate-stress.sh+deps-stress.sh",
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
        # Two files deleted together: the required one is asked first, refused
        # by an edge whose owner is still in the table, and never asked again.
        # One unit whose file is gone survives the rescan.
        "vanish-batch-stops-at-the-first-refusal",
        "src/service/units.c",
        "            if (strcmp(why, \"still required by another unit\") == 0 &&\n"
        "                hs_strvec_push_dup(&again, batch.items[i]) == 0)\n"
        "                continue;",
        "            if (false)\n"
        "                continue;",
        "mask-lifecycle.sh",
    ),
    (
        # The rounds stop at two, which is exactly the bug a fixed number of
        # passes has: a three-node chain loses its tail and its middle and
        # keeps its head.
        "vanish-batch-stops-after-two-rounds",
        "src/service/units.c",
        "    struct hs_strvec batch = gone; /* the collection's ownership moves here */\n"
        "\n"
        "    while (batch.len) {",
        "    size_t rounds = 0;\n"
        "    struct hs_strvec batch = gone; /* the collection's ownership moves here */\n"
        "\n"
        "    while (batch.len && rounds++ < 2) {",
        "mask-lifecycle.sh",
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
        "unit:test-announce:mount-stop-window",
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

    UNIT_BUNDLE = (
        "tests/unit/test-loading",
        "tests/unit/test-sections",
        "tests/unit/test-accept",
    )


    def build_for(spec):
        """Build what this mutation's judges need; the words when that fails."""
        targets = ["src/helmsman", "src/helmsmanctl"]
        if spec == "unit":
            return "" if mj.run(["ninja", "-C", args.build, *targets,
                                *UNIT_BUNDLE]).returncode == 0 else "does not compile"
        for one in spec.split("+"):
            parts = one.split(":")
            if parts[0] == "unit":
                targets.append("tests/unit/" + parts[1])
        built = mj.run(["ninja", "-C", args.build, *targets])
        if built.returncode != 0:
            return "does not compile: " + mj.why_red(built)
        return ""


    def judges_for(spec):
        """One mutation may need several judges, joined with '+'.

        They are ANDed over the ones that can run: a red anywhere catches, and only
        every judge skipping makes the mutation unjudged. They are all run, so a
        skip in front cannot hide a red behind it.
        """
        out = []
        if spec == "unit":
            return [(os.path.basename(test),
                     [os.path.join(args.build, test)]) for test in UNIT_BUNDLE]
        for one in spec.split("+"):
            parts = one.split(":")
            if parts[0] == "unit":
                binary = os.path.join(args.build, "tests/unit", parts[1])
                out.append((one, [binary, *parts[2:]]))
            else:
                out.append((one, ["sh", "tests/integration/" + one, manager, ctl]))
        return out
    caught, survived, broke, unknown = [], [], [], []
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

            err = build_for(script)
            if err:
                broke.append((name, err))
                print(f"{name:44s} broke    {err}", flush=True)
            else:
                verdict, why = mj.judge_all(judges_for(script))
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

    # Prove the tree is clean: rebuild everything these judges use, then run
    # each of them once, unmutated. "n/a" here is not a failure -- a judge that
    # cannot run has not called anything red either.
    targets = ["src/helmsman", "src/helmsmanctl"]
    verify, seen = [], set()
    for mutation in chosen:
        spec = mutation[4]
        if spec == "unit":
            targets.extend(UNIT_BUNDLE)
        else:
            for one in spec.split("+"):
                parts = one.split(":")
                if parts[0] == "unit":
                    targets.append("tests/unit/" + parts[1])
        if spec in seen:
            continue
        seen.add(spec)
        verify.extend(judges_for(spec))
    clean = mj.restored(args.build, targets, verify)
    if clean:
        print(clean, file=sys.stderr)
        return 2
    return mj.finish([m[0] for m in chosen], caught, survived, broke, unknown)


if __name__ == "__main__":
    sys.exit(main())
