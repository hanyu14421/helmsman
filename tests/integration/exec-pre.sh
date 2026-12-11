#!/bin/sh
# ExecStartPre= runs in order, and a failure stops the start before the main
# process exists.
#
# The three things this asserts are the three things that can go wrong:
#   - the list runs in the order it was written;
#   - the last one finishing is what lets the service start (nothing races);
#   - a non-zero exit leaves a failed unit and no main process at all.
set -eu

bin=$1
ctl=$2
wrk=$(mktemp -d)
mgr=""
cleanup() {
    [ -n "$mgr" ] && kill "$mgr" 2>/dev/null || true
    rm -rf "$wrk"
}
trap cleanup EXIT

fail() {
    echo "FAIL: $*" >&2
    if [ -f "$wrk/mgr.log" ]; then
        echo "--- manager log ---" >&2
        cat "$wrk/mgr.log" >&2
    fi
    exit 1
}

units=$wrk/units
mkdir -p "$units"
mark=$wrk/mark

# Two steps: the second only succeeds if the first one ran, and the main
# process only starts if both did.
cat >"$units/prep.service" <<UNIT
[Service]
Type=oneshot
ExecStartPre=/bin/sh -c 'echo one >>$mark'
ExecStartPre=/bin/sh -c 'grep -q one $mark && echo two >>$mark'
ExecStart=/bin/sh -c 'echo main >>$mark'
UNIT

# The start budget is over once the main process is up: a later stop must
# get the *stop* clock. When both budgets shared one handle and the handle
# kept its first callback, the stop timeout was delivered to the start
# handler, which returned without escalating -- and a service that ignores
# SIGTERM sat in STOPPING forever.
cat >"$units/stubborn.service" <<UNIT4
[Service]
Type=simple
ExecStartPre=/bin/sh -c 'echo pre >>$wrk/mark4'
ExecStart=/bin/sh -c 'trap "" TERM; while :; do :; done'
TimeoutStopSec=1s
UNIT4

# The preparation fails; the main process must never run.
cat >"$units/broken.service" <<UNIT
[Service]
Type=simple
ExecStartPre=/bin/false
ExecStart=/bin/sh -c 'echo leaked >>$mark'
UNIT

# A stop that arrives while the preparation is still running ends the
# command and the unit together: the stop is not "done" with a child of ours
# still alive behind it.
cat >"$units/slowpre.service" <<UNIT2
[Service]
Type=simple
ExecStartPre=/bin/sh -c 'sleep 30'
ExecStart=/bin/sh -c 'echo leaked >>$wrk/mark2'
UNIT2

# The start budget covers the preparation too: a command that never returns
# must not hold STARTING forever, and the service it was preparing for must
# never appear.
cat >"$units/latepre.service" <<UNIT3
[Service]
Type=simple
TimeoutStartSec=1s
ExecStartPre=/bin/sh -c 'sleep 30'
ExecStart=/bin/sh -c 'echo leaked >>$wrk/mark3'
UNIT3

ctl_sock=$wrk/control
"$bin" --allow-non-pid1 --unit-dir="$units" --control="$ctl_sock" \
    >"$wrk/mgr.log" 2>&1 &
mgr=$!

i=0
while [ ! -S "$ctl_sock" ]; do
    i=$((i + 1))
    [ "$i" -gt 100 ] && fail "the control socket never appeared"
    sleep 0.05
done

wait_state() {
    want=$1
    i=0
    while :; do
        "$ctl" --socket="$ctl_sock" list >"$wrk/list" 2>&1 ||
            fail "list failed"
        grep -q "$want" "$wrk/list" && return 0
        i=$((i + 1))
        [ "$i" -gt 100 ] && fail "$want never appeared: $(cat "$wrk/list")"
        sleep 0.05
    done
}

wait_state "prep.service=stopped"
wait_state "broken.service=failed"

# Order, all of it, exactly once.
grep -qx one "$mark" || fail "the first ExecStartPre= did not run"
sed -n '2p' "$mark" | grep -qx two ||
    fail "the second ExecStartPre= did not run second: $(cat "$mark")"
sed -n '3p' "$mark" | grep -qx main ||
    fail "the main process did not run last: $(cat "$mark")"
[ "$(wc -l <"$mark")" -eq 3 ] ||
    fail "a step ran more than once: $(cat "$mark")"
grep -qx leaked "$mark" && fail "the main process ran after a failed step"

"$ctl" --socket="$ctl_sock" start slowpre.service >/dev/null 2>&1 ||
    fail "starting slowpre failed"
"$ctl" --socket="$ctl_sock" stop slowpre.service >/dev/null 2>&1 ||
    fail "stopping slowpre failed"
wait_state "slowpre.service=stopped"

"$ctl" --socket="$ctl_sock" start latepre.service >/dev/null 2>&1 ||
    fail "starting latepre failed"
wait_state "latepre.service=failed"
ls "$wrk/mark3" >/dev/null 2>&1 && fail "latepre ran its main process"
grep -q "still starting" "$wrk/mgr.log" ||
    fail "the preparation was not covered by the start budget"

# Started with the start budget spent, then stopped: the SIGKILL escalation
# has to happen, and the unit has to reach a settled state.
wait_state "stubborn.service=started"
grep -qx pre "$wrk/mark4" || fail "stubborn's preparation did not run"
"$ctl" --socket="$ctl_sock" stop stubborn.service >/dev/null 2>&1 ||
    fail "stopping stubborn failed"
i=0
while :; do
    "$ctl" --socket="$ctl_sock" list >"$wrk/list" 2>&1 || fail "list failed"
    grep -qE "stubborn.service=(stopped|failed)" "$wrk/list" && break
    i=$((i + 1))
    [ "$i" -gt 100 ] && fail "stubborn never left STOPPING: $(cat "$wrk/list")"
    sleep 0.1
done
grep -q "ignored SIGTERM" "$wrk/mgr.log" ||
    fail "the stop timeout did not escalate to SIGKILL"

# The record names the reason rather than a bare failure.
grep -q "ExecStartPre exited" "$wrk/mgr.log" ||
    fail "the failed preparation was not reported"

echo "exec-pre: ok"
