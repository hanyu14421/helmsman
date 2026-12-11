#!/bin/sh
# ExecStopPost= is the one hook that sees every way a generation can end.
#
# Four ends, one tail: a oneshot that finished, a service that crashed, a
# service somebody stopped, and a start that failed before its main process
# ever existed. The commands run in order, and a failing one is a message --
# it changes neither the unit's state nor whether the next one runs.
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

# A oneshot that finishes: two commands, in order.
cat >"$units/finisher.service" <<UNIT
[Service]
Type=oneshot
AutoStart=no
ExecStart=/bin/sh -c 'echo run >>$mark'
ExecStopPost=/bin/sh -c 'echo first >>$mark'
ExecStopPost=/bin/sh -c 'echo second >>$mark'
UNIT

# A crash. Same tail.
cat >"$units/crasher.service" <<UNIT
[Service]
Type=oneshot
AutoStart=no
ExecStart=/bin/sh -c 'exit 5'
ExecStopPost=/bin/sh -c 'echo crashed >>$mark'
UNIT

# A requested stop, with the cleanup failing: the unit is stopped, and the
# failure is only said out loud.
cat >"$units/stopper.service" <<UNIT
[Service]
Type=simple
AutoStart=no
ExecStart=/bin/sh -c 'trap "exit 0" TERM; while :; do sleep 1; done'
ExecStopPost=/bin/sh -c 'echo stopped >>$mark'
ExecStopPost=/bin/false
TimeoutStopSec=5s
UNIT

# A start that never reached the main process: the preparation failed.
cat >"$units/never.service" <<UNIT
[Service]
Type=simple
AutoStart=no
ExecStartPre=/bin/false
ExecStart=/bin/true
ExecStopPost=/bin/sh -c 'echo never-ran >>$mark'
UNIT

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

start() {
    "$ctl" --socket="$ctl_sock" start "$1" >/dev/null 2>&1 ||
        fail "starting $1 failed"
}

start finisher.service
start crasher.service
start never.service

i=0
while :; do
    "$ctl" --socket="$ctl_sock" list >"$wrk/list" 2>&1 || fail "list failed"
    grep -qE "(^|;)never.service=failed(;|$)" "$wrk/list" && break
    i=$((i + 1))
    [ "$i" -gt 100 ] && fail "never.service never failed: $(cat "$wrk/list")"
    sleep 0.05
done

start stopper.service
i=0
while :; do
    "$ctl" --socket="$ctl_sock" list >"$wrk/list" 2>&1 || fail "list failed"
    grep -qE "(^|;)stopper.service=started(;|$)" "$wrk/list" && break
    i=$((i + 1))
    [ "$i" -gt 100 ] && fail "stopper never started: $(cat "$wrk/list")"
    sleep 0.05
done
"$ctl" --socket="$ctl_sock" stop stopper.service >/dev/null 2>&1 ||
    fail "stopping stopper failed"

i=0
while :; do
    "$ctl" --socket="$ctl_sock" list >"$wrk/list" 2>&1 || fail "list failed"
    grep -qE "(^|;)stopper.service=stopped(;|$)" "$wrk/list" && break
    i=$((i + 1))
    [ "$i" -gt 100 ] && fail "stopper never stopped: $(cat "$wrk/list")"
    sleep 0.05
done

# The tail runs after the state has settled, so wait for the file rather than
# for the state machine.
i=0
while [ ! -f "$mark" ] || [ "$(wc -l <"$mark")" -lt 6 ]; do
    i=$((i + 1))
    [ "$i" -gt 100 ] && fail "the tails never all ran: $(cat "$mark" 2>/dev/null)"
    sleep 0.05
done

grep -qx run "$mark" || fail "finisher's own run is missing"
[ "$(sed -n '1p' "$mark")" = run ] || fail "order: $(cat "$mark")"
[ "$(sed -n '2p' "$mark")" = first ] || fail "order: $(cat "$mark")"
[ "$(sed -n '3p' "$mark")" = second ] || fail "order: $(cat "$mark")"
grep -qx crashed "$mark" || fail "a crash did not run its tail"
grep -qx stopped "$mark" || fail "a requested stop did not run its tail"
grep -qx never-ran "$mark" || fail "a failed start did not run its tail"

# The failing cleanup changed nothing: the unit is stopped, not failed.
grep -qE "(^|;)stopper.service=stopped(;|$)" "$wrk/list" ||
    fail "a failing ExecStopPost changed the state: $(cat "$wrk/list")"
grep -q "ExecStopPost exited (status 1)" "$wrk/mgr.log" ||
    fail "the failing cleanup was not reported"

echo "stop-post: ok"
