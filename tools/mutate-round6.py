#!/usr/bin/env python3
"""Break the sixth review round and check that the suite notices.

The mutations here target the six defects another reviewer found on 5ae9799,
plus the three defects this round had to fix along the way: the reserve that
keeps a busy socket from eating the unit table, the streamed `list`, the console
key, the environment file, self-reference, and the bounds of RestartLimit.

  survived   the suite stayed green, so the rule is not pinned.
  broke      the mutation did not compile, or its source text is gone; fix the
             mutation, not the test.

Sources are restored in a `finally` and the unmutated script is run at the end,
so an interrupted run cannot leave a mutated tree looking green.

Usage:
  tools/mutate-round6.py [--build DIR] [--only NAME] [--list]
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
        # The reserve itself: without the check every slot goes to a
        # connection and the next `load` answers "too many units".
        "no-instance-reserve",
        "src/service/instance.c",
        "    if (live_instances(sup) >= HS_SUPERVISOR_MAX_INSTANCES) {\n"
        "        (void)make_room(sup);",
        "    if (false) {\n"
        "        (void)make_room(sup);",
        "slots.sh",
    ),
    (
        # A limit the table cannot hold was accepted in silence.
        "max-connections-not-clamped",
        "src/unit/kind.c",
        "        else if (cfg->max_connections > HS_SUPERVISOR_MAX_INSTANCES)",
        "        else if (false)",
        "unit",
    ),
    (
        # A streamed list that does not end with ";": the answer no longer
        # joins back into one string, and a consumer sees "startedu09".
        "list-drops-the-separator",
        "src/control/list.c",
        "    if (!last && (*used == 0 || chunk[*used - 1] != ';')) {",
        "    if (false) {",
        "list-shape.sh",
    ),
    (
        # The old shape: stop at the first chunk and call it the whole table.
        "list-stops-at-one-chunk",
        "src/control/list.c",
        "        if (used + (size_t)n + 3 > sizeof(chunk)) {",
        "        if (false) {",
        "list-shape.sh",
    ),
    (
        # RunAsConsole= parsed and read by nobody: the service gets /dev/null.
        "console-never-claimed",
        "src/service/proc.c",
        "        if (cfg->run_as_console)\n"
        "            hs_child_console(err[1]);",
        "        if (false)\n"
        "            hs_child_console(err[1]);",
        "run-as-console.sh",
    ),
    (
        # The console key must not be ignored when the machine has none.
        "console-failure-silent",
        "src/service/proc.c",
        "    if (cfg->run_as_console && access(hs_console_path(), F_OK) != 0) {",
        "    if (false) {",
        "run-as-console.sh",
    ),
    (
        # EnvironmentFile= read but not applied: the service starts with the
        # unit's own value, which is the defect the reviewer found.
        "env-file-not-applied",
        "src/service/supervise.c",
        "    if (rc == 0)\n        rc = hs_env_file_apply(&svc->cfg);",
        "    if (rc == 0)\n        rc = 0;",
        "env-file.sh",
    ),
    (
        # A missing required file that is treated like an empty one.
        "env-file-error-ignored",
        "src/service/env-file.c",
        "        hs_strerror(-rc, why, sizeof(why)));\n        free(buf);\n        return rc;",
        "        hs_strerror(-rc, why, sizeof(why)));\n        free(buf);\n        return 0;",
        "env-file.sh",
    ),
    (
        # A file that is not KEY=value cut at the first line instead of refused.
        "env-file-line-unchecked",
        "src/service/env-file.c",
        "    if (!eq) {\n"
        "        hs_log(HS_LOG_ERR, \"%s:%u: not a KEY=value line\", path, lineno);\n"
        "        return -EINVAL;\n"
        "    }",
        "    if (!eq)\n"
        "        return 0;",
        "env-file.sh",
    ),
    (
        # A unit that names itself, accepted: the typo silently does nothing.
        "self-reference-allowed",
        "src/service/loading.c",
        "            if (strcmp(lists[i].vec->items[j], name) != 0)\n                continue;",
        "            if (true)\n                continue;",
        "unit",
    ),
    (
        # RestartLimit=-5 read as "never" again.
        "restart-limit-below-floor",
        "src/unit/kind.c",
        "    if (cfg->restart_limit < -1)",
        "    if (false)",
        "unit",
    ),
    (
        # Chain-to= with a path in it, accepted at load and broken at handover.
        "chain-to-path-accepted",
        "src/unit/load.c",
        "    if (cfg->chain_to &&\n"
        "        !hs_value_unit_name_ok(cfg->chain_to))",
        "    if (false)",
        "unit",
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
