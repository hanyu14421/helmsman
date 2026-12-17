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
import subprocess
import sys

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
        res = run(["sh", "tests/integration/" + script, manager, ctl])
        if res.returncode != 0:
            why = first_failure(res.stdout, res.stderr)
            return True, f"{script}: {why}"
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
