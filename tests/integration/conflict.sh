#!/bin/sh
# Conflicts= against a slow stop: the promise is about a window, not a state.
#
# "These two are never both up" is easy to keep for the two states a unit is
# visibly in -- and easy to break for the one in between. A unit in `stopping`
# still has a process; a start that sends the stop and then proceeds has both of
# them running for as long as the stop takes. Each cell below makes that window
# long enough to see, and asks a different question about it:
#
#   1. a conflicting unit that is stopping is waited for, not merely told to stop
#   2. the same rule when the other side is STARTED: sending SIGTERM is not
#      waiting for the process to be gone
#   3. the wait is a queue: the start happens by itself when the other side is
#      down, and it is not attempted before that
#   4. a start cancelled while it waits stays cancelled
#   5. three conflicts are three waits: the start goes when the last one is down
#   6. the wait is per-unit: an unrelated start is not held behind it
#   7. conflicts are read before the dependency gate and do not replace it
#   8. shutdown ends the wait instead of waiting for it
#
# The units check the promise from the inside: the one that starts writes a
# marker if the other side's pid is still alive at that moment, so "never both
# up" is a fact in the log rather than a sample that happened to miss.
#
# Usage: tests/integration/conflict.sh <helmsman> <helmsmanctl>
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

# A unit that ignores SIGTERM, so its stop is as long as TimeoutStopSec= says.
# The pid file is written by the unit itself, and `$$` stays literal here.
stubborn() {
    cat >"$units/$1.service" <<UNIT
[Unit]
${3:-}

[Service]
Type=simple
AutoStart=false
ExecStart=/bin/sh -c 'trap "" TERM; echo \$\$ > $wrk/$1.pid; while :; do sleep 0.2; done'
TimeoutStopSec=3
UNIT
}

# A unit that will not run while `$2` is alive: if it finds that pid, it says so
# in the marker and refuses. The check is the promise, read at the one moment
# that matters.
waiter() {
    cat >"$units/$1.service" <<UNIT
[Unit]
${2:-}

[Service]
Type=simple
AutoStart=false
ExecStart=/bin/sh -c 'o=\$(cat $wrk/$3.pid 2>/dev/null); if [ -n "\$o" ] && kill -0 "\$o" 2>/dev/null; then echo "\$o" > $wrk/both-up; fi; echo \$\$ > $wrk/$1.pid; while :; do sleep 0.2; done'
TimeoutStopSec=3
UNIT
}

# An ordinary unit, for the cells that need something that is not part of the
# conflict at all.
plain() {
    cat >"$units/$1.service" <<UNIT
[Unit]
${2:-}

[Service]
Type=simple
AutoStart=false
ExecStart=/bin/sh -c 'while :; do sleep 0.2; done'
TimeoutStopSec=3
UNIT
}

stubborn slow ""
stubborn slow2 ""
stubborn slow3 ""
waiter quick "Conflicts=slow.service" slow
plain unrelated ""
plain dep ""

# Held against three units at once, and checks all three before it runs.
cat >"$units/third.service" <<UNIT
[Unit]
Conflicts=slow.service
Conflicts=slow2.service
Conflicts=slow3.service

[Service]
Type=simple
AutoStart=false
ExecStart=/bin/sh -c 'for f in $wrk/slow.pid $wrk/slow2.pid $wrk/slow3.pid; do o=\$(cat \$f 2>/dev/null); if [ -n "\$o" ] && kill -0 "\$o" 2>/dev/null; then echo "\$o" > $wrk/both-up; fi; done; echo \$\$ > $wrk/third.pid; while :; do sleep 0.2; done'
TimeoutStopSec=3
UNIT

# Needs a requirement and conflicts with one unit; both rules apply, and in that
# order.
cat >"$units/both.service" <<UNIT
[Unit]
Conflicts=slow.service
Requires=dep.service

[Service]
Type=simple
AutoStart=false
ExecStart=/bin/sh -c 'echo \$\$ > $wrk/both.pid; while :; do sleep 0.2; done'
TimeoutStopSec=3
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
    "$ctl" --socket="$sock" start "$1" >"$wrk/out" 2>&1
}

# "started" is when the manager has a main process, not when that process has
# installed its SIGTERM trap and settled: the two are milliseconds apart, and a
# stop sent inside that window kills the shell before `trap "" TERM` runs, so
# the unit goes straight to a terminal state and `stopping` is never seen. Arch
# x86_64 / Clang Debug lost exactly that race. Each `stubborn` unit writes its
# pid after the trap is installed, so that file is the only readiness signal
# here -- waited for on this generation's file, never on the previous one's.
pid_ready() {
    i=0
    while [ ! -s "$wrk/${1%.service}.pid" ]; do
        i=$((i + 1))
        [ "$i" -gt 200 ] && fail "$1 never wrote its pid file"
        sleep 0.05
    done
    kill -0 "$(cat "$wrk/${1%.service}.pid")" 2>/dev/null ||
        fail "$1's pid file names a process that is already gone"
}

begin() {
    rm -f "$wrk/${1%.service}.pid"
    # The reply may legitimately be "waiting for conflicts": the state that
    # matters is the one wait_state reads next, not the exit status here.
    start "$1" || true
    wait_state "$1=started"
    pid_ready "$1"
}

stop() {
    "$ctl" --socket="$sock" stop "$1" >/dev/null 2>&1 || true
}

# 1. The window this key is about: the other side is already on its way down.
# `start` must say it is waiting, must not say it started, and the unit that
# does come up later must not find the other one alive.
begin slow.service
stop slow.service
wait_state "slow.service=stopping"
start quick.service
[ $? -eq 0 ] && fail "a start went ahead while its conflict was still up"
grep -q "waiting for conflicts" "$wrk/out" ||
    fail "the start did not say what it was waiting for: $(cat "$wrk/out")"
sleep 0.3
state_of "quick.service=stopped" ||
    fail "the start ran during the stop window: $(cat "$wrk/one")"
wait_state "slow.service=failed"
wait_state "quick.service=started"
[ -e "$wrk/both-up" ] &&
    fail "quick.service started with slow.service's pid still alive"

# 2. The same rule without the stop being asked for separately: slow.service is
# STARTED and stubborn, and starting quick.service is what ends it. Sending the
# stop is not waiting for it, so the start must not be immediate -- and it must
# still happen, once, by itself.
begin slow.service
wait_state "quick.service=stopped"
start quick.service
[ $? -eq 0 ] && fail "a start went ahead of the stop it just asked for"
sleep 0.3
state_of "quick.service=stopped" ||
    fail "the start ran while the stop it asked for was in flight: $(cat "$wrk/one")"
wait_state "quick.service=started"
[ -e "$wrk/both-up" ] && fail "quick.service started next to slow.service"
[ "$(grep -c 'service quick.service: started' "$log")" -eq 2 ] ||
    fail "the queued start did not happen exactly once per request"

# 3. A wait that is cancelled stays cancelled. slow.service is stopping,
# quick.service asks to start and is held, and then `stop` arrives for it: the
# end of slow.service must not bring up a unit that was just told to stand
# down. `stop` on a unit that never started is allowed to be a no-op.
stop quick.service
begin slow.service
stop slow.service
wait_state "slow.service=stopping"
start quick.service
sleep 0.1
stop quick.service
wait_state "slow.service=failed"
sleep 0.5
state_of "quick.service=stopped" ||
    fail "a cancelled start came up when its conflict went down: $(cat "$wrk/one")"

# 4. Three units, two of them on their way down: the start goes when the last
# one is gone, and the marker proves neither was alive at that moment.
begin slow2.service
stop slow2.service
wait_state "slow2.service=stopping"
begin slow3.service
stop slow3.service
wait_state "slow3.service=stopping"
start third.service
[ $? -eq 0 ] && fail "a start went ahead with two conflicts still stopping"
sleep 0.3
state_of "third.service=stopped" ||
    fail "the start ran with two conflicts still stopping: $(cat "$wrk/one")"
wait_state "slow2.service=failed"
wait_state "slow3.service=failed"
i=0
while ! state_of "third.service=started"; do
    i=$((i + 1))
    [ "$i" -gt 300 ] && fail "third.service never started: $(cat "$wrk/one" 2>/dev/null)"
    sleep 0.05
done
[ -e "$wrk/both-up" ] && fail "third.service started next to a unit it conflicts with"

# 5. The wait belongs to the unit that is waiting. slow.service is stopping and
# third.service is held behind it; an unrelated start must not be.
stop third.service
begin slow.service
stop slow.service
wait_state "slow.service=stopping"
start third.service
start unrelated.service
sleep 0.2
state_of "unrelated.service=started" ||
    fail "an unrelated start was held behind a conflict: $(cat "$wrk/one")"
state_of "third.service=stopped" ||
    fail "the conflicting start ran during the stop window: $(cat "$wrk/one")"
wait_state "slow.service=failed"
wait_state "third.service=started"

# 6. Conflicts are read before the gate, but the gate still runs: both.service
# needs dep.service and conflicts with slow.service. The conflict is waited out
# first, and then the requirement comes up before the unit that needs it.
begin slow.service
stop slow.service
wait_state "slow.service=stopping"
start both.service
sleep 0.3
state_of "both.service=stopped" ||
    fail "the start ran while its conflict was stopping: $(cat "$wrk/one")"
wait_state "slow.service=failed"
wait_state "dep.service=started"
wait_state "both.service=started"
awk '/service dep.service: started/{d=NR}
     /service both.service: started/{b=NR}
     END{exit !(d && b && d < b)}' "$log" ||
    fail "the requirement did not come up before the unit that needs it"

# 7. Going down is not a reason to wait: shutdown must end the wait, not let it
# run to its own deadline. slow.service is stubborn, third.service is held.
stop both.service
stop unrelated.service
stop third.service
begin slow.service
stop slow.service
wait_state "slow.service=stopping"
start third.service
kill -TERM "$mgr" 2>/dev/null || fail "could not signal the manager"
i=0
while kill -0 "$mgr" 2>/dev/null; do
    i=$((i + 1))
    [ "$i" -gt 200 ] && fail "shutdown waited for a conflict"
    sleep 0.05
done
wait "$mgr" 2>/dev/null
mgr=""

echo "conflict: ok"
