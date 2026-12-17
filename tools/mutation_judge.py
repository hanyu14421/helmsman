#!/usr/bin/env python3
"""One judge, one verdict, and three ways to read one.

A judge is a command, and its exit status has to mean exactly one of three
things:

  0    the suite stayed green        -> the mutation survived
  77   this machine cannot ask       -> the judge has not judged (automake's
                                        "skipped", which meson reports as SKIP)
  else the suite went red           -> the mutation was caught

Two readings are lies, and both were told. Reading 77 as "not zero, so caught"
is how a machine without a mount namespace reports a perfect mutation score:
`mount-stop-borrows-the-start-reason` survived a CI job whose judge had quietly
skipped. Reading 77 as "green" is the same lie in the other direction: a skipped
judge would let a real hole through. A skip is neither, so a mutation whose
judges all skipped is reported as `n/a` -- not caught, not survived -- and
`MUTATION_STRICT=1` (what CI sets) makes an `n/a` a failure of the harness, not
of the mutation: in CI every judge is supposed to be able to run.

A "+" script is several judges for one mutation. They are joined with AND over
the ones that can run: the mutation is caught if any of them goes red, and it is
`n/a` only when every one of them skipped. The judges are all run, so a skip in
front does not hide a red behind it -- the mutation that started this file was
reported `n/a` by a judge that stopped at the first skip.
"""

import os
import signal
import subprocess
import sys

PASS, RED, SKIP = "pass", "red", "skip"


def run(cmd, cwd=None):
    return subprocess.run(cmd, capture_output=True, text=True, cwd=cwd)


def why_red(res):
    """The first line that says what went red, or the last thing it said.

    A judge that fails without printing `FAIL` is still a red; the exit status
    is the verdict, and the stream is only the explanation. Returning "" here
    would leave a caught mutation with no reason at all, which is how a report
    ends up saying "SURVIVED" next to a blank column.
    """
    for stream in (res.stdout, res.stderr):
        for line in (stream or "").splitlines():
            if line.startswith("FAIL"):
                return line.strip()
    for stream in (res.stderr, res.stdout):
        said = [line.strip() for line in (stream or "").splitlines() if line.strip()]
        if said:
            return f"exit {res.returncode}: {said[-1]}"
    return f"exit {res.returncode} and no output"


def judge(cmd):
    """(PASS|RED|SKIP, why). One command, the three readings above."""
    res = run([str(part) for part in cmd])
    if res.returncode == 0:
        return PASS, ""
    if res.returncode == 77:
        return SKIP, " ".join(str(part) for part in cmd[2:]) or " ".join(map(str, cmd))
    return RED, why_red(res)


def judge_all(judges):
    """AND over the judges that can run: [(label, cmd), ...] -> (verdict, why).

    Every judge is run. A red anywhere is a catch; all-skipped is `n/a`; and a
    mix of skips and greens is a pass, because the judges that ran said green.
    """
    reds, skips = [], []
    for label, cmd in judges:
        verdict, why = judge(cmd)
        if verdict == RED:
            reds.append(f"{label}: {why}")
        elif verdict == SKIP:
            skips.append(label)
    if reds:
        return RED, "; ".join(reds)
    if len(skips) == len(judges):
        return SKIP, "every judge skipped here: " + ", ".join(skips)
    return PASS, ""


def guard_sources(originals):
    """Put the sources back even when this process is told to go away.

    `finally` is for exceptions. A `timeout` or a CI cancellation sends
    SIGTERM, which by default ends the process without unwinding -- and a
    source file left mutated makes the *next* run report "source text is gone"
    and judge a binary built from someone else's edit. Twice in one afternoon.
    SIGKILL cannot be caught, which is what `dirty_tree()` is for.
    """

    def put_back():
        for path, text in originals.items():
            try:
                with open(path, "w", encoding="utf-8") as handle:
                    handle.write(text)
            except OSError:
                pass

    def bye(signum, _frame):
        put_back()
        raise SystemExit(128 + signum)

    for sig in (signal.SIGTERM, signal.SIGINT, signal.SIGHUP):
        try:
            signal.signal(sig, bye)
        except (OSError, ValueError):
            pass


def dirty_tree():
    """The words when src/ or include/ has edits that are not a commit.

    A mutation run writes source, builds, and puts it back. If the tree was
    already dirty when it started, the run cannot tell its own edit from
    someone else's -- and an interrupted earlier run leaves exactly that: a
    mutated line that the next run reports as "source text is gone" while every
    judge reads a binary built from it. The check is cheap and the failure it
    prevents reads like a test bug, which is the worst kind. Returns "" when
    the tree is clean or when this is not a git checkout at all.
    """
    res = run(["git", "status", "--porcelain", "--", "src", "include"])
    if res.returncode != 0:
        return ""
    edits = [line for line in res.stdout.splitlines() if line.strip()]
    if not edits:
        return ""
    return (
        "the tree is not clean, so this run cannot tell its own edits from "
        "someone else's: " + ", ".join(line[3:] for line in edits[:4])
    )


def restored(build, targets, judges):
    """Prove the tree the script leaves behind is the tree it read.

    Restoring the sources is not enough. The last mutation's binary is still
    what the next command would run, and a build that fails after the restore
    would be discovered by the *next* job, blamed on whatever it was doing. So:
    rebuild, check that the rebuild worked, and then run the unmutated judges
    once. Returns "" when the tree is clean and the words when it is not.
    """
    built = run(["ninja", "-C", build, *targets])
    if built.returncode != 0:
        return f"the rebuild after restoring the sources failed: {why_red(built)}"
    verdict, why = judge_all(judges)
    if verdict == RED:
        return f"the unmutated suite is red: {why}"
    return ""


def selftest():
    """Judge the judge.

    Every lie this module exists to fix is a line here: 77 read as "caught",
    77 read as "green", a red behind a skip never seen because the loop
    stopped, and a red reported with no reason at all. It runs in CI before any
    mutation does, so a change to the harness cannot quietly make the seven
    suites below say what they were asked to say.
    """
    bad = []

    def expect(name, got, want):
        if got != want:
            bad.append(f"{name}: {got!r}, want {want!r}")

    def fake(code, text=""):
        return [sys.executable, "-c",
                f"import sys; sys.stdout.write({text!r}); sys.exit({code})"]

    expect("green", judge(fake(0))[0], PASS)
    expect("skip", judge(fake(77, "skipped"))[0], SKIP)
    verdict, why = judge(fake(1, "FAIL: the rule is gone\n"))
    expect("red", verdict, RED)
    expect("red says why", why, "FAIL: the rule is gone")
    verdict, why = judge(fake(2, ""))
    expect("red without a word is still red", verdict, RED)
    expect("and it says what it can", "exit 2" in why, True)

    # A skip in front of a red must not hide the red: the old scripts stopped
    # at the first judge that skipped and called the mutation caught.
    expect("skip then red", judge_all([("a", fake(77)), ("b", fake(1, "FAIL: x"))])[0], RED)
    expect("skip then green", judge_all([("a", fake(77)), ("b", fake(0))])[0], PASS)
    expect("all skipped", judge_all([("a", fake(77)), ("b", fake(77))])[0], SKIP)
    expect("red wins over skip", judge_all([("a", fake(1, "FAIL: y")), ("b", fake(77))])[0], RED)

    # And the last lie: a run where a judge could not run, reported as a
    # score. Under MUTATION_STRICT -- what CI sets -- that is a failure of the
    # harness, because CI is where every judge is supposed to be able to run.
    import contextlib
    import io

    quiet = io.StringIO()
    with contextlib.redirect_stdout(quiet), contextlib.redirect_stderr(quiet):
        saved = os.environ.pop("MUTATION_STRICT", None)
        expect("not judged, lenient", finish(["a"], [], [], [], [("a", "skipped")]), 0)
        os.environ["MUTATION_STRICT"] = "1"
        expect("not judged, strict", finish(["a"], [], [], [], [("a", "skipped")]), 1)
        expect("caught, strict", finish(["a"], ["a"], [], [], []), 0)
        expect("survived, strict", finish(["a"], [], ["a"], [], []), 1)
        if saved is None:
            os.environ.pop("MUTATION_STRICT", None)
        else:
            os.environ["MUTATION_STRICT"] = saved

    if bad:
        for line in bad:
            print(f"selftest: {line}", file=sys.stderr)
        return 1
    print("selftest: the judge reads 0, 77 and everything else the way it says")
    return 0


def finish(names, caught, survived, broke, unknown):
    """Print the count and return the exit status.

    `n/a` is a hole in the harness rather than a hole in the code, so it is
    reported and, under MUTATION_STRICT, fatal: CI promises every judge can run
    on the machine it uses.
    """
    strict = os.environ.get("MUTATION_STRICT", "") not in ("", "0")
    total = len(names)
    print()
    print(
        f"{total} mutations, {len(caught)} caught, {len(survived)} survived, "
        f"{len(broke)} broke, {len(unknown)} not judged"
    )
    for name, why in broke:
        print(f"  broke:      {name}: {why}", file=sys.stderr)
    for name in survived:
        print(f"  survived:   {name}", file=sys.stderr)
    for name, why in unknown:
        print(f"  not judged: {name}: {why}", file=sys.stderr)
    if survived or broke:
        return 1
    if unknown and strict:
        print(
            "MUTATION_STRICT is set and a mutation was not judged: the judges "
            "have to be able to run where this suite claims to check them",
            file=sys.stderr,
        )
        return 1
    return 0


if __name__ == "__main__":
    import argparse as _argparse

    _ap = _argparse.ArgumentParser(description="read one judge's exit status")
    _ap.add_argument("--selftest", action="store_true",
                     help="check that 0, 77 and the rest are read as documented")
    _args = _ap.parse_args()
    if _args.selftest:
        sys.exit(selftest())
    _ap.print_help()
    sys.exit(2)
