#!/bin/sh
# Early boot against a root that cannot be mounted into: the point is not the
# mounts (those need namespaces and are exercised where they are available)
# but that a failed stage is recorded, is not marked done, and does not take
# the manager down with it.
set -eu

bin=$1
wrk=$(mktemp -d)
trap 'rm -rf "$wrk"' EXIT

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

# S0 has no console to reach, so it is skipped and recorded as done; S1 failed
# and must not be on the list, or a re-exec would skip the retry.
[ -f "$wrk/run/helmsman/boot-stage" ] ||
    fail "no progress file was written"
grep -qx "S0" "$wrk/run/helmsman/boot-stage" ||
    fail "S0 was not recorded"
if grep -qx "S1" "$wrk/run/helmsman/boot-stage"; then
    fail "a failed stage was recorded as done"
fi

# Re-running must not redo S0 (it is on the list) and must fail again on S1.
"$bin" --allow-non-pid1 --early-boot --root="$wrk" --once >"$wrk/log2" 2>&1 ||
    fail "the second run exited non-zero"
grep -q "S0 console: already done" "$wrk/log2" ||
    fail "the second run redid S0"
grep -q "boot failed at S1" "$wrk/log2" ||
    fail "the second run did not retry S1"

# And the environment line has to say what we are, since every stage above
# depends on that answer.
grep -q "^.*environment: none" "$wrk/log" ||
    fail "the detected environment was not logged"

echo "ok"
