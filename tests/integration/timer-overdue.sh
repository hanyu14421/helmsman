#!/bin/sh
# A trigger whose instant has already gone by is owed, not lost.
#
# `OnBootSec=` small enough that the deadline passes before the timer is armed,
# `OnActiveSec=0` -- the way "as soon as it is active" is spelled -- and
# `OnUnitInactiveSec=` for a service that has not run since boot all put a
# candidate at or before "now". The deadline arithmetic used to keep only
# candidates strictly in the future, so all three fell out of the plan with
# nothing left to arm, and no other path ever asked again: the trigger simply
# never ran, silently.
#
# The target of each timer has AutoStart=no, so "started" can only have come
# from the trigger. If the triggers are dropped, nothing starts and this test
# says so.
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

service() {
    cat >"$units/$1.service" <<UNIT
[Service]
Type=simple
AutoStart=no
ExecStart=/bin/sh -c 'while :; do :; done'
UNIT
}

timer() {
    cat >"$units/$1.timer" <<UNIT
[Timer]
$2
UNIT
}

# Due the moment it is active.
service active
timer active "OnActiveSec=0"

# Due at boot, which has already happened by the time this loads.
service booted
timer booted "OnBootSec=0"

# Due a moment after the target became inactive -- and it has never run since
# boot, which counts as having been inactive at boot.
service idle
timer idle "OnUnitInactiveSec=0"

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

wait_state "active.service=started"
wait_state "booted.service=started"
wait_state "idle.service=started"

# Fired once, not repeatedly: a clue left at "now" that is re-evaluated every
# pass of the loop would restart the target forever without anything to say
# so.
"$ctl" --socket="$ctl_sock" list >"$wrk/list" 2>&1 || fail "list failed"
sleep 1
"$ctl" --socket="$ctl_sock" list >"$wrk/list2" 2>&1 || fail "list failed"
grep -q "restarting" "$wrk/mgr.log" && fail "an overdue trigger re-fired"

echo "timer-overdue: ok"
