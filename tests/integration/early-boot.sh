#!/bin/sh
# Early boot against a root that cannot be mounted into: the point is not the
# mounts (those need namespaces and are exercised where they are available)
# but that a failed stage is recorded, is not marked done, and does not take
# the manager down with it.
set -eu

bin=$1
wrk=$(mktemp -d)
wrk2=$wrk-console
wrk3=$wrk-refused
trap 'rm -rf "$wrk" "$wrk2" "$wrk3"' EXIT

fail() {
    echo "FAIL: $*" >&2
    if [ -f "$wrk/log" ]; then
        echo "--- log ---" >&2
        cat "$wrk/log" >&2
    fi
    exit 1
}

# A tree with no /proc, no /dev, no /run: every mount target is missing, so
# S1 is the first stage that can actually fail.
mkdir -p "$wrk/etc"

"$bin" --allow-non-pid1 --early-boot --root="$wrk" --once >"$wrk/log" 2>&1 ||
    fail "the manager exited non-zero on a failed boot"

grep -q "boot failed at S1" "$wrk/log" ||
    fail "no failure was reported for S1"

[ -f "$wrk/run/helmsman/boot-failure.log" ] ||
    fail "boot-failure.log was not written"

grep -q "^S1:" "$wrk/run/helmsman/boot-failure.log" ||
    fail "boot-failure.log does not name the stage"

# S0 has no console to reach in this tree: it must NOT be recorded, because the
# console may appear later (S3's devtmpfs provides it on a real boot) and an
# "S0 done" written now would be a lie no later run could undo.
grep -q "S0 console: cannot run yet, will retry" "$wrk/log" ||
    fail "S0 was not deferred"
if [ -f "$wrk/run/helmsman/boot-stage" ]; then
    if grep -qx "S0" "$wrk/run/helmsman/boot-stage"; then
        fail "a deferred S0 was recorded as done"
    fi
    if grep -qx "S1" "$wrk/run/helmsman/boot-stage"; then
        fail "a failed stage was recorded as done"
    fi
fi

# Re-running must retry S0 again (it is not on the list) and fail again on S1.
"$bin" --allow-non-pid1 --early-boot --root="$wrk" --once >"$wrk/log2" 2>&1 ||
    fail "the second run exited non-zero"
grep -q "S0 console: cannot run yet, will retry" "$wrk/log2" ||
    fail "the second run did not retry S0"
grep -q "S0 console: already done" "$wrk/log2" &&     fail "the second run treated S0 as done"
grep -q "boot failed at S1" "$wrk/log2" ||
    fail "the second run did not retry S1"

# A tree that does have a console: S0 runs, records itself, and the manager's
# own later output goes to that console -- that is what a console is for.
mkdir -p "$wrk2/dev"
: >"$wrk2/dev/console"
"$bin" --allow-non-pid1 --early-boot --root="$wrk2" --once >"$wrk2/out" 2>&1 ||
    fail "the console run exited non-zero"
grep -qx "S0" "$wrk2/run/helmsman/boot-stage" ||
    fail "S0 was not recorded when the console existed"
grep -q "boot S0 console: done" "$wrk2/dev/console" ||
    fail "S0 did not point our output at the console"

# A non-PID-1 process without the development flag is refused before it can
# touch anything: no stage runs, no file is created.
mkdir -p "$wrk3"
if "$bin" --early-boot --root="$wrk3" --once >"$wrk3/out" 2>&1; then
    fail "a non-PID-1 process was allowed to run the early boot"
fi
grep -q "PID 1 only" "$wrk3/out" || fail "the PID 1 refusal was not reported"
grep -q "boot S0" "$wrk3/out" && fail "stages ran before the PID 1 check"
[ -e "$wrk3/run" ] && fail "the refused run created files"

# And the environment line has to say what we are, since every stage above
# depends on that answer.
grep -q "^.*environment: none" "$wrk/log" ||
    fail "the detected environment was not logged"

echo "ok"
