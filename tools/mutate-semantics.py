#!/usr/bin/env python3
"""Break the dialect rules and the "somebody hears it" half, one at a time.

Each mutation removes exactly one rule from the running binary. The judge is
the test that claims to pin that rule, and it must be the *named* case that
goes red: `tests/integration/semantics.sh` numbers its blocks, and the unit
matrix names its cases, so "the suite went red somewhere" is not accepted here.
A red anywhere else means the mutation is being caught by an accident.

  - the rules themselves: leading '-', '%%', a single '%x', a '$x'
  - the cross-key verdict: Restart=always on Type=oneshot
  - the last value of a repeated single-value key
  - the ring: kept by the link pass, and carried into the reply of load/start
  - the visibility of warnings: the boot log, and "line 0" never being printed
  - the hint travelling with an error reply

Sources are restored in a `finally` and the unmutated judges are run at the
end, so an interrupted run cannot leave a mutated tree looking green.

Usage:
  tools/mutate-semantics.py [--build DIR] [--only NAME] [--list]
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
        # The infinite loop is back: a finished one-shot that restarts itself.
        "oneshot-restarts-forever",
        "src/unit/kind.c",
        'hs_diag_add(diags, 0, HS_DIAG_ERROR,\n'
        '                    "Restart=always on Type=oneshot:',
        'hs_diag_add(diags, 0, HS_DIAG_WARN,\n'
        '                    "Restart=always on Type=oneshot:',
        "semantics.sh",
    ),
    (
        # The prefix is not refused: "ExecStart=-/bin/false" is accepted, and
        # the program is told to run a file called "-/bin/false".
        "dash-prefix-accepted",
        "src/unit/dialect.c",
        'dialect_note(diags, 0, HS_DIAG_ERROR, msg,\n'
        '                     "drop the',
        'dialect_note(diags, 0, HS_DIAG_WARN, msg,\n'
        '                     "drop the',
        "semantics.sh",
    ),
    (
        # '%%' passes as if it were a single percent sign, silently.
        "percent-pair-silent",
        "src/unit/dialect.c",
        'dialect_note(diags, 0, HS_DIAG_WARN, msg,\n'
        '                             "write a single',
        'if (0) dialect_note(diags, 0, HS_DIAG_WARN, msg,\n'
        '                             "write a single',
        "semantics.sh",
    ),
    (
        # A specifier is expanded by nobody and mentioned by nobody.
        "specifier-silent",
        "src/unit/dialect.c",
        'dialect_note(diags, 0, HS_DIAG_WARN, msg,\n'
        '                         "quote it in a shell',
        'if (0) dialect_note(diags, 0, HS_DIAG_WARN, msg,\n'
        '                         "quote it in a shell',
        "semantics.sh",
    ),
    (
        # A dollar sign is passed through with no comment.
        "dollar-silent",
        "src/unit/dialect.c",
        'dialect_note(diags, 0, HS_DIAG_WARN, msg,\n'
        '                         "Environment= reaches',
        'if (0) dialect_note(diags, 0, HS_DIAG_WARN, msg,\n'
        '                         "Environment= reaches',
        "semantics.sh",
    ),
    (
        # One mistake reported twice: "%%%" earns two lines of the same advice.
        "percent-pair-counted-twice",
        "src/unit/dialect.c",
        '                i++;\n                continue;',
        '                continue;',
        "unit:test-dialect:percent-edges",
    ),
    (
        # '$1' and a trailing '$' become warnings: noise on ordinary text.
        "dollar-follows-anything",
        "src/unit/dialect.c",
        "        if (line[i] == '$' && line[i + 1] != '\\0' &&\n"
        "            (line[i + 1] == '{' || line[i + 1] == '_' || line[i + 1] == '$' ||\n"
        "             (line[i + 1] >= 'A' && line[i + 1] <= 'Z') ||\n"
        "             (line[i + 1] >= 'a' && line[i + 1] <= 'z'))) {",
        "        if (line[i] == '$' && line[i + 1] != '\\0') {",
        "unit:test-dialect:dollar-shapes",
    ),
    (
        # The repeated-key warning is dropped: the last value still wins, so
        # only the reply can notice, and only the warning is gone.
        "repeated-key-silent",
        "src/unit/load.c",
        "        if (dup)\n            hs_diag_add(diags, e->lineno, HS_DIAG_WARN,",
        "        if (0 && dup)\n            hs_diag_add(diags, e->lineno, HS_DIAG_WARN,",
        "semantics.sh",
    ),
    (
        # The ring is found, logged once, and forgotten: `load` answers
        # "loaded" and `start` answers "dependency failed" with no names.
        "ring-not-kept",
        "src/service/deps.c",
        'return sup ? sup->cycle_names : "";',
        'return "";',
        "semantics.sh",
    ),
    (
        # The names are kept but the load reply does not carry them.
        "ring-missing-from-reply",
        "src/control/list.c",
        "if (cycle[0] != '\\0')",
        "if (0 && cycle[0] != '\\0')",
        "semantics.sh",
    ),
    (
        # A boot scan refuses what it must and says nothing about what it
        # merely warns about -- the state this batch exists to end.
        "warnings-not-logged",
        "src/service/loading.c",
        "    log_warnings(name, diags);",
        "    if (0) log_warnings(name, diags);",
        "semantics.sh",
    ),
    (
        # A verdict with no line of its own claims line 0.
        "line-zero-printed",
        "src/service/loading.c",
        'if (d->lineno == 0)\n'
        '                n = snprintf(err, cap, "%s", d->message);\n'
        '            else\n'
        '                n = snprintf(err, cap, "line %u: %s", d->lineno, d->message);',
        'n = snprintf(err, cap, "line %u: %s", d->lineno, d->message);',
        "semantics.sh",
    ),
    (
        # The reply drops the hint: the message says what is wrong and the fix
        # is in another tool.
        "hint-left-out",
        "src/service/loading.c",
        "if (n > 0 && (size_t)n < cap && d->hint[0] != '\\0')",
        "if (0 && n > 0 && (size_t)n < cap && d->hint[0] != '\\0')",
        "semantics.sh",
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

    def judges_for(spec):
        """The judge a mutation names, as [(label, argv)]."""
        parts = spec.split(":")
        if parts[0] == "unit":
            return [(spec, [os.path.join(args.build, "tests/unit", parts[1]),
                            *parts[2:]])]
        return [(spec, ["sh", "tests/integration/" + spec, manager, ctl])]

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
    every = ["src/helmsman", "src/helmsmanctl"]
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
