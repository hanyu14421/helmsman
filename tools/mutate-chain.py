#!/usr/bin/env python3
"""Break the chain on purpose and check that the suite notices.

Chain-to= has no unit-level surface either: what it decides happens while a live
service is coming down, and the load-time refusal only exists once units are
linked. The judge is `tests/integration/chain.sh` -- six cells, a rebuilt
manager each time.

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
        "chain-ignored",
        "src/service/after-stop.c",
        "    if (svc->chain && svc->chain->rt.state != HS_SVC_STARTED &&",
        "    if (false && svc->chain && svc->chain->rt.state != HS_SVC_STARTED &&",
    ),
    (
        "chain-only-on-success",
        "src/service/after-stop.c",
        "    if (svc->chain && svc->chain->rt.state != HS_SVC_STARTED &&",
        "    if (svc->chain && !hs_state_is_failed(&svc->rt) &&\n"
        "        svc->chain->rt.state != HS_SVC_STARTED &&",
    ),
    (
        "chain-fires-on-requested-stop",
        "src/service/after-stop.c",
        "    if (sup->shutting_down || svc->stop_requested || was_triggered)",
        "    if (sup->shutting_down || was_triggered)",
    ),
    (
        "chain-restarts-a-unit-that-is-up",
        "src/service/after-stop.c",
        "    if (svc->chain && svc->chain->rt.state != HS_SVC_STARTED &&\n"
        "        svc->chain->rt.state != HS_SVC_STARTING)",
        "    if (svc->chain)",
    ),
    (
        "chain-cycle-allowed",
        "src/service/chain.c",
        "                    last->chain = NULL;",
        "                    (void)last;",
    ),
    (
        "chain-hare-moves-one-step",
        "src/service/chain.c",
        "            b = b->chain->chain;",
        "            b = b->chain;",
    ),
    (
        "chain-ring-cut-one-edge-only",
        "src/service/chain.c",
        "                do {\n"
        "                    p = last->chain;\n"
        "                    last->chain = NULL;\n"
        "                    last = p;\n"
        "                } while (last && last != entry);",
        "                (void)p;\n"
        "                (void)last;\n"
        "                entry->chain = NULL;",
    ),
    (
        "chain-self-allowed",
        "src/service/chain.c",
        "        if (t == svc) {",
        "        if (false && t == svc) {",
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
    judges = [("integration", ["sh", "tests/integration/chain.sh",
                              manager, ctl])]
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
