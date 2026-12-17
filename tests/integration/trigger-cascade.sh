#!/bin/sh
# OnFailure= / OnSuccess= against the edges: a target that is not free, a target
# that is already failed, several targets, and a trigger whose start is taken
# back before it happens.
#
#   trigger.sh asks what fires. This asks what happens when the thing named
#   cannot simply start, which is where a trigger stops being a notification
#   and starts being a start request like any other:
#
#   1. a target on its way down is queued, not started on top of its own stop
#   2. a target that is already down but failed is asked again
#   3. more than one target is more than one start -- one line each, and all of
#      them happen
#   4. a trigger's start that is cancelled leaves nothing behind: the target
#      did not run, so its own end is still an end that fires its own triggers
#
# Cell 4 is the one a wrong implementation gets wrong quietly: the `triggered`
# bit is set when the trigger is read, not when the target runs, so a start
# cancelled in between would silence the target's next failure forever.
#
# Usage: tests/integration/trigger-cascade.sh <helmsman> <helmsmanctl>
set -u

bin=${1:?the manager binary}
ctl=${2:?the client binary}

wrk=$(mktemp -d)
units=$wrk/units
mgr=""

fail() {
    echo "FAIL: $*" >&2
    echo "--- manager log ---" >&2
    sed -n '1,200p' "$wrk/mgr.log" >&2 2>/dev/null
    exit 1
}

cleanup() {
    if [ -n "$mgr" ]; then
        kill -TERM "$mgr" 2>/dev/null
        wait "$mgr" 2>/dev/null
    fi
    rm -rf "$wrk"
}
trap cleanup EXIT

mkdir -p "$units" || fail "cannot create $units"

# 1/2/4. A target that ignores SIGTERM: its stop is a window that a trigger
# must not start through, and a queue that must be cancellable inside.
cat >"$units/stub.service" <<UNIT
[Service]
Type=simple
AutoStart=false
ExecStart=/bin/sh -c 'trap "" TERM; echo \$\$ > $wrk/stub.pid; while :; do sleep 0.2; done'
TimeoutStopSec=3
UNIT

# 1. A failing unit whose rescue is busy going down. The rescue must arrive
# after the stub is gone, not next to it.
cat >"$units/fail1.service" <<UNIT
[Unit]
OnFailure=held.service

[Service]
Type=simple
AutoStart=false
ExecStart=/bin/sh -c 'exit 3'
UNIT
cat >"$units/held.service" <<UNIT
[Unit]
Conflicts=stub.service

[Service]
Type=simple
AutoStart=false
ExecStart=/bin/sh -c 'while :; do sleep 0.2; done'
TimeoutStopSec=3
UNIT

# 2. A target that has already failed is down but not healthy: a trigger is a
# start request, and a failed unit is exactly what a start request can revive.
cat >"$units/fail2.service" <<UNIT
[Unit]
OnFailure=revive.service

[Service]
Type=simple
AutoStart=false
ExecStart=/bin/sh -c 'exit 3'
UNIT
cat >"$units/revive.service" <<UNIT
[Service]
Type=simple
AutoStart=false
ExecStart=/bin/sh -c 'test -e @WRK@/revived && exec sleep 300; touch @WRK@/revived; exit 7'
UNIT

# 3. Two names, two lines, two starts. A parser that keeps one is what this
# cell is for.
cat >"$units/fail3.service" <<UNIT
[Unit]
OnFailure=one.service
OnFailure=two.service

[Service]
Type=simple
AutoStart=false
ExecStart=/bin/sh -c 'exit 3'
UNIT
cat >"$units/one.service" <<UNIT
[Service]
Type=simple
AutoStart=false
ExecStart=/bin/sh -c 'sleep 300'
UNIT
cat >"$units/two.service" <<UNIT
[Service]
Type=simple
AutoStart=false
ExecStart=/bin/sh -c 'sleep 300'
UNIT

# 4. The trigger's start is taken back: fail4 fails, `cancelled.service` is held
# by the stub, and a `stop` arrives while it waits. Nothing ran, so it must be
# as if the trigger was never read -- which only shows on its next failure.
cat >"$units/fail4.service" <<UNIT
[Unit]
OnFailure=cancelled.service

[Service]
Type=simple
AutoStart=false
ExecStart=/bin/sh -c 'exit 3'
UNIT
cat >"$units/cancelled.service" <<UNIT
[Unit]
Conflicts=stub.service
OnFailure=witness.service

[Service]
Type=simple
AutoStart=false
ExecStart=/bin/sh -c 'exit 5'
UNIT
cat >"$units/witness.service" <<UNIT
[Service]
Type=simple
AutoStart=false
ExecStart=/bin/sh -c 'sleep 300'
UNIT

# No `sed -i`: BSD sed reads the suffix straight after -i as the backup suffix
# and then takes the file name for the script, so the same line that works on
# GNU sed edits nothing on chimera and prints "undefined label" instead.
sed "s|@WRK@|$wrk|g" "$units/revive.service" >"$units/revive.tmp"
mv "$units/revive.tmp" "$units/revive.service"

sock=$wrk/control
"$bin" --allow-non-pid1 --unit-dir="$units" --control="$sock" \
    >"$wrk/mgr.log" 2>&1 &
mgr=$!
log=$wrk/mgr.log

i=0
while [ ! -S "$sock" ]; do
    i=$((i + 1))
    [ "$i" -gt 100 ] && fail "the control socket never appeared"
    sleep 0.05
done

state_of() {
    "$ctl" --socket="$sock" status "${1%%=*}" >"$wrk/one" 2>&1 || true
    grep -q "^${1%%=*} ${1#*=} " "$wrk/one"
}

wait_state() {
    i=0
    while ! state_of "$1"; do
        i=$((i + 1))
        [ "$i" -gt 300 ] && fail "$1 never appeared: $(cat "$wrk/one" 2>/dev/null)"
        sleep 0.05
    done
}

start() {
    "$ctl" --socket="$sock" start "$1" >/dev/null 2>&1 || true
}

# `started` means the manager has a process; the shell inside has not yet
# installed its SIGTERM trap, and a stop sent in that gap kills it before the
# handler exists -- the window this file is about would collapse to nothing and
# the test would sometimes pass for the wrong reason. The pid file is written
# after the trap, so it is the only readiness signal that means anything here.
stub_ready() {
    rm -f "$wrk/stub.pid"
    start stub.service
    wait_state "stub.service=started"
    i=0
    while [ ! -s "$wrk/stub.pid" ]; do
        i=$((i + 1))
        [ "$i" -gt 200 ] && fail "stub.service never installed its trap"
        sleep 0.05
    done
}

# 1. Rescue queued behind a stop: the failure lands while stub.service is still
# in it, and held.service must not come up until stub is gone.
stub_ready
"$ctl" --socket="$sock" stop stub.service >/dev/null 2>&1
wait_state "stub.service=stopping"
start fail1.service
wait_state "fail1.service=failed"
sleep 0.2
state_of "held.service=stopped" ||
    fail "a trigger started next to the stop it was waiting for: $(cat "$wrk/one")"
wait_state "stub.service=failed"
wait_state "held.service=started"

# 2. A failed target is a start request that must land. The target fails once,
# and its own OnSuccess= does not fire (that is trigger.sh's cell); the point
# here is only that the second start happens at all.
start revive.service
wait_state "revive.service=failed"
start fail2.service
wait_state "fail2.service=failed"
wait_state "revive.service=started"
[ -e "$wrk/revived" ] || fail "the revived unit never ran a second generation"

# 3. Two names in two lines are two names.
start fail3.service
wait_state "fail3.service=failed"
wait_state "one.service=started"
wait_state "two.service=started"

# 4. Cancel a trigger's queued start, then let the same unit fail for real: its
# own OnFailure= must still work.
stub_ready
"$ctl" --socket="$sock" stop stub.service >/dev/null 2>&1
wait_state "stub.service=stopping"
start fail4.service
wait_state "fail4.service=failed"
sleep 0.1
"$ctl" --socket="$sock" stop cancelled.service >/dev/null 2>&1
wait_state "stub.service=failed"
sleep 0.3
state_of "cancelled.service=stopped" ||
    fail "a cancelled trigger start came up anyway: $(cat "$wrk/one")"
state_of "witness.service=stopped" ||
    fail "the cancelled unit ran and fired its own trigger: $(cat "$wrk/one")"
# Now it runs of its own accord and fails: the bit that says "a trigger started
# me" belongs to the start that was taken back, not to this one.
start cancelled.service
wait_state "cancelled.service=failed"
wait_state "witness.service=started"

"$ctl" --socket="$sock" status >"$wrk/all" 2>&1 ||
    fail "the manager stopped answering"
kill -0 "$mgr" 2>/dev/null || fail "the manager is gone"

kill -TERM "$mgr" 2>/dev/null || true
i=0
while kill -0 "$mgr" 2>/dev/null; do
    i=$((i + 1))
    [ "$i" -gt 200 ] && fail "the manager did not exit"
    sleep 0.05
done
mgr=""

echo "trigger-cascade: ok"
