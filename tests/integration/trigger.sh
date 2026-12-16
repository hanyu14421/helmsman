#!/bin/sh
# OnFailure=, OnSuccess= and Conflicts=: what a unit's end starts, and what a
# unit's start ends.
#
# These are triggers, not dependencies: they have no say in whether the unit
# itself may start, and one of them failing changes nothing about the verdict
# that is already final. Every cell below is a rule a wrong manager gets wrong:
#
#   1. a failure starts OnFailure=, and the policy that would restart it comes
#      first -- a unit that is coming back did not fail in the sense this key
#      means
#   2. an ending that did not fail starts OnSuccess=
#   3. a stop someone asked for starts nothing: `stop` then OnFailure= would
#      make the rescue unit part of every orderly shutdown
#   4. a unit that a trigger started does not fire its own -- A fails, B comes
#      up, B fails, A comes up is a ring with no exit
#   5. two units that conflict are never both up, whichever of them is started
#      second, and the one that stays is the one that was asked for
#
# Usage: tests/integration/trigger.sh <helmsman> <helmsmanctl>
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

# 1 and 4. A failure hands itself to the rescue unit; the rescue unit's own
# failure does not hand itself to a third, because it was started by a trigger.
cat >"$units/crash.service" <<UNIT
[Unit]
OnFailure=rescue.service

[Service]
Type=simple
AutoStart=false
ExecStart=/bin/sh -c 'exit 3'
UNIT
cat >"$units/rescue.service" <<UNIT
[Service]
Type=simple
AutoStart=false
ExecStart=/bin/sh -c 'sleep 300'
UNIT
cat >"$units/crash2.service" <<UNIT
[Unit]
OnFailure=doomed.service

[Service]
Type=simple
AutoStart=false
ExecStart=/bin/sh -c 'exit 4'
UNIT
cat >"$units/doomed.service" <<UNIT
[Unit]
OnFailure=third.service

[Service]
Type=simple
AutoStart=false
ExecStart=/bin/sh -c 'exit 5'
UNIT
cat >"$units/third.service" <<UNIT
[Service]
Type=simple
AutoStart=false
ExecStart=/bin/sh -c 'sleep 300'
UNIT

# 2 and 3. A clean exit hands itself to the follow-up unit; a stop that was
# asked for does not.
cat >"$units/ok.service" <<UNIT
[Unit]
OnSuccess=after.service

[Service]
Type=simple
AutoStart=false
ExecStart=/bin/sh -c 'exit 0'
UNIT
cat >"$units/after.service" <<UNIT
[Service]
Type=simple
AutoStart=false
ExecStart=/bin/sh -c 'sleep 300'
UNIT
cat >"$units/sleeper.service" <<UNIT
[Service]
Type=simple
AutoStart=false
ExecStart=/bin/sh -c 'sleep 300'
UNIT
cat >"$units/keep.service" <<UNIT
[Unit]
OnSuccess=sleeper.service
OnFailure=sleeper.service

[Service]
Type=simple
AutoStart=false
ExecStart=/bin/sh -c 'sleep 300'
UNIT

# 5. Two units that may not both be up. Only one of them says so: the other
# direction is the same fact read backwards.
cat >"$units/x.service" <<UNIT
[Unit]
Conflicts=y.service

[Service]
Type=simple
AutoStart=false
ExecStart=/bin/sh -c 'sleep 300'
UNIT
cat >"$units/y.service" <<UNIT
[Service]
Type=simple
AutoStart=false
ExecStart=/bin/sh -c 'sleep 300'
UNIT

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
    "$ctl" --socket="$sock" start "$1" >/dev/null 2>&1 ||
        fail "could not start $1"
}

stop() {
    "$ctl" --socket="$sock" stop "$1" >/dev/null 2>&1 ||
        fail "could not stop $1"
}

# 1. A failure starts what it named.
start crash.service
wait_state "crash.service=failed"
wait_state "rescue.service=started"
grep -q "service crash.service: OnFailure= rescue.service" "$log" ||
    fail "the failure did not say what it handed itself to"

# 4. The rescue unit was started by a trigger, so its own OnFailure= is not
# asked. `doomed.service` is that case made to fail on purpose.
start crash2.service
wait_state "crash2.service=failed"
# doomed.service is started by that failure and fails on its own. The unit it
# names in OnFailure= must never come up: the ring has one level.
wait_state "doomed.service=failed"
sleep 0.2
state_of "third.service=stopped" ||
    fail "a unit a trigger started fired its own: $(cat "$wrk/one")"
grep -q "service doomed.service: OnFailure=" "$log" &&
    fail "a unit a trigger started fired its own"

# 2. An ending that did not fail starts what it named.
start ok.service
wait_state "ok.service=stopped"
wait_state "after.service=started"
grep -q "service ok.service: OnSuccess= after.service" "$log" ||
    fail "a clean exit did not hand itself to OnSuccess="

# 3. A stop that was asked for starts nothing. `keep.service` ends by request,
# and the unit it names is `sleeper.service`: down, and named by nobody else, so
# a trigger that fired would be the only reason it ever came up. Both lists name
# it, because a service killed by a request is recorded as failed -- a test that
# names only OnSuccess= would be asking the wrong list and would pass for the
# wrong reason. (Naming a unit that is already running hides this too: a trigger
# that fires into a started unit is skipped downstream.)
# Started first: a stop aimed at a unit that never ran is a no-op, and a no-op
# that "does not fire anything" would pass this cell while proving nothing.
start keep.service
wait_state "keep.service=started"
stop keep.service
wait_state "keep.service=stopped"
sleep 0.2
"$ctl" --socket="$sock" status sleeper.service >"$wrk/sleeper" 2>&1
grep -q " started " "$wrk/sleeper" &&
    fail "a requested stop fired OnSuccess=: $(cat "$wrk/sleeper")"
grep -q "service keep.service: OnSuccess=" "$log" &&
    fail "a requested stop fired OnSuccess="
grep -q "service keep.service: OnFailure=" "$log" &&
    fail "a requested stop fired OnFailure="

# 5. Conflicting units. y starts first and stays; x starts second and stops it.
start y.service
wait_state "y.service=started"
# x is the unit asked for and y is the one that has to go; x is held until y is
# gone, so the answer is "waiting" and the state arrives a moment later. The
# second half below reads that answer.
"$ctl" --socket="$sock" start x.service >/dev/null 2>&1 || true
wait_state "x.service=started"
wait_state "y.service=stopped"
grep -q "service x.service: conflicts with y.service, stopping it" "$log" ||
    fail "the conflict was not reported from the side that started"
# And the other way round: y is declared nowhere, the edge is the same fact.
# Starting y is what ends x, and the start is held until x is gone -- so the
# answer is "waiting", not "done". A start that returned here would have run
# next to x, which is the one thing the key promises never happens.
"$ctl" --socket="$sock" start y.service >"$wrk/out" 2>&1 &&
    fail "a start that has to stop its conflict answered as if it were up"
grep -q "waiting for conflicts" "$wrk/out" ||
    fail "the start did not say what it was waiting for: $(cat "$wrk/out")"
wait_state "y.service=started"
wait_state "x.service=stopped"

# The manager is still answering after all of it.
"$ctl" --socket="$sock" status >"$wrk/all" 2>&1 ||
    fail "the manager stopped answering"
kill -0 "$mgr" 2>/dev/null || fail "the manager is gone"

stop rescue.service
stop after.service
stop third.service

kill -TERM "$mgr" 2>/dev/null || true
i=0
while kill -0 "$mgr" 2>/dev/null; do
    i=$((i + 1))
    [ "$i" -gt 200 ] && fail "the manager did not exit"
    sleep 0.05
done
mgr=""

echo "trigger: ok"
