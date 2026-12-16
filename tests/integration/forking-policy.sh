#!/bin/sh
# Type=forking seen through the policies around it: restart, reload, and a pid
# file two units name at once.
#
# forking.sh asks "who is the unit now"; this file asks what the rest of the
# manager does with that answer:
#   1. Restart=on-failure and a daemon that exits 0: the unit stops, and stays
#      stopped -- the adopted process's own status feeds the decision
#   2. the same shape with exit 7: a second generation, with a number of its own
#   3. a device that answers end-of-file at once: refused in the time an open
#      takes, not after a start budget
#   4. Restart=always and a stop: the policy does not argue with a request, and
#      the generation it would have brought back is the one the stop reaches
#   5. two units naming one pid file: the second one's launcher produces
#      nothing, so all it can see is a process older than its own start
#   6. a reload in flight: a third kind of child, and the identity survives it
#
# Every unit here says AutoStart=false: the cells drive the starts themselves,
# so a generation that came from boot would be a second handover in the log.
set -eu

bin=$1
ctl=$2
wrk=$(mktemp -d)
mgr=""
trap 'if [ -n "$mgr" ]; then kill "$mgr" 2>/dev/null || true; fi
      rm -rf "$wrk"' EXIT

fail() {
    echo "FAIL: $*" >&2
    if [ -f "$wrk/mgr.log" ]; then
        echo "--- manager log ---" >&2
        cat "$wrk/mgr.log" >&2
    fi
    exit 1
}

units=$wrk/units
mkdir -p "$units" "$wrk/rel"

# 1 and 2. One shape, two exits: the daemon's own status is the input to the
# restart policy, and a start that succeeded does not hide it.
cat >"$units/cleanexit.service" <<UNIT
[Service]
Type=forking
PIDFile=$wrk/clean.pid
AutoStart=false
Restart=on-failure
ExecStart=/bin/sh -c 'sleep 0.3 & echo \$! >$wrk/clean.pid; exit 0'
UNIT

cat >"$units/crashexit.service" <<UNIT
[Service]
Type=forking
PIDFile=$wrk/crash.pid
AutoStart=false
Restart=on-failure
RestartSec=50ms
ExecStart=/bin/sh -c 'sh -c "sleep 0.4; exit 7" & echo \$! >$wrk/crash.pid; exit 0'
UNIT

# 3. A device whose read answers end-of-file at once. The old reader called
# that "not written yet" and waited out a budget for an answer already given.
cat >"$units/devnull.service" <<UNIT
[Service]
Type=forking
PIDFile=/dev/null
AutoStart=false
TimeoutStartSec=30
ExecStart=/bin/sh -c 'exit 0'
UNIT

# 4. A unit the policy wants back whatever its exit looked like.
cat >"$units/always.service" <<UNIT
[Service]
Type=forking
PIDFile=$wrk/always.pid
AutoStart=false
Restart=always
RestartSec=50ms
ExecStart=/bin/sh -c 'sleep 0.5 & echo \$! >$wrk/always.pid; exit 0'
UNIT

# 5. Two units, one pid file. The second launcher writes nothing at all.
cat >"$units/shared-a.service" <<UNIT
[Service]
Type=forking
PIDFile=$wrk/shared.pid
AutoStart=false
ExecStart=/bin/sh -c 'sleep 300 & echo \$! >$wrk/shared.pid; exit 0'
UNIT
cat >"$units/shared-b.service" <<UNIT
[Service]
Type=forking
PIDFile=$wrk/shared.pid
AutoStart=false
ExecStart=/bin/sh -c 'exit 0'
UNIT

# 6. A reload command that takes a moment, so the cell can look at the unit
# while it runs.
cat >"$units/reload.service" <<UNIT
[Service]
Type=forking
PIDFile=$wrk/rel/pidfile
AutoStart=false
ExecStart=/bin/sh -c 'sleep 300 & echo \$! >$wrk/rel/pidfile; exit 0'
ExecReload=/bin/sh -c 'sleep 0.2; exit 0'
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

wait_file() {
    i=0
    while [ ! -s "$1" ]; do
        i=$((i + 1))
        [ "$i" -gt 200 ] && fail "no pid in $1: $(tail -3 "$log")"
        sleep 0.05
    done
}

# `status` answers for one unit by name: this file is small enough for `list`,
# but the question here is always about one unit, and asking it that way cannot
# be answered by a neighbour's line.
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

wait_gone() {
    i=0
    while kill -0 "$1" 2>/dev/null; do
        i=$((i + 1))
        [ "$i" -gt 200 ] && fail "process $1 is still running"
        sleep 0.05
    done
}

# 1. A clean exit is not a failure, so the unit that exits 0 is not restarted.
# The handover count is the assertion: a policy that restarted anyway would have
# logged a second one.
"$ctl" --socket="$sock" start cleanexit.service >/dev/null 2>&1 ||
    fail "could not start cleanexit.service"
wait_state "cleanexit.service=started"
wait_file "$wrk/clean.pid"
wait_state "cleanexit.service=stopped"
sleep 0.4
[ "$(grep -c "took over ($wrk/clean.pid)" "$log")" = 1 ] ||
    fail "a clean exit was restarted under Restart=on-failure"
grep -q "cleanexit.service: restarting" "$log" &&
    fail "a clean exit was restarted under Restart=on-failure"

# 2. The same shape that fails: the daemon exits 7, so the unit comes back as a
# second generation with a different number. A restart that reused the old
# number would be an adoption of a corpse.
"$ctl" --socket="$sock" start crashexit.service >/dev/null 2>&1 ||
    fail "could not start crashexit.service"
wait_state "crashexit.service=started"
wait_file "$wrk/crash.pid"
crash1=$(cat "$wrk/crash.pid")
i=0
while :; do
    crash2=$(cat "$wrk/crash.pid" 2>/dev/null || echo "")
    if [ -n "$crash2" ] && [ "$crash2" != "$crash1" ] &&
        kill -0 "$crash2" 2>/dev/null; then
        break
    fi
    i=$((i + 1))
    [ "$i" -gt 300 ] && fail "a failing daemon was not restarted: $(tail -5 "$log")"
    sleep 0.05
done
grep -q "crashexit.service: restarting (attempt 1)" "$log" ||
    fail "the restart was not reported as one"
"$ctl" --socket="$sock" stop crashexit.service >/dev/null 2>&1 ||
    fail "stopping crashexit.service failed"
wait_state "crashexit.service=stopped"
last=$(cat "$wrk/crash.pid" 2>/dev/null || echo "")
[ -z "$last" ] || wait_gone "$last"

# 3. /dev/null answers end-of-file at once; waiting for it would be waiting out
# a budget for an answer that is already there.
before=$(date +%s)
"$ctl" --socket="$sock" start devnull.service >/dev/null 2>&1 ||
    fail "could not start devnull.service"
wait_state "devnull.service=failed"
after=$(date +%s)
[ $((after - before)) -lt 10 ] ||
    fail "/dev/null as a pid file was waited out for $((after - before))s"
grep -q "PIDFile= /dev/null is not a regular file" "$log" ||
    fail "/dev/null as a pid file was not refused as not a regular file"

# 4. Restart=always wants the unit back whatever its exit looked like, so the
# stop is what the policy must not argue with. The last generation's number is
# read after the stop and has to be gone: a stop that only clears the state
# leaves a daemon running under the name "stopped".
"$ctl" --socket="$sock" start always.service >/dev/null 2>&1 ||
    fail "could not start always.service"
wait_state "always.service=started"
wait_file "$wrk/always.pid"
i=0
while ! grep -q "always.service: restarting (attempt 1)" "$log"; do
    i=$((i + 1))
    [ "$i" -gt 300 ] && fail "Restart=always did not bring the unit back"
    sleep 0.05
done
# Stop a generation that is up, not one that is between generations: a stop
# that lands on a start in progress is answered by the start, and the policy
# would never be asked its question.
i=0
while :; do
    if state_of "always.service=started"; then
        a=$(cat "$wrk/always.pid" 2>/dev/null || echo "")
        if [ -n "$a" ] && kill -0 "$a" 2>/dev/null; then
            break
        fi
    fi
    i=$((i + 1))
    [ "$i" -gt 300 ] && fail "never caught always.service between restarts"
    sleep 0.02
done
"$ctl" --socket="$sock" stop always.service >/dev/null 2>&1 ||
    fail "stopping always.service failed"
wait_state "always.service=stopped"
gen=$(cat "$wrk/always.pid" 2>/dev/null || echo "")
[ -n "$gen" ] && wait_gone "$gen"
sleep 0.5
state_of "always.service=stopped" ||
    fail "a stop was turned back into a start by Restart=always"
grep -q "always.service: restarting (attempt" "$log" || true
[ "$(grep -c "always.service: starting" "$log")" -le 12 ] ||
    fail "the unit kept restarting after it was stopped"

# 5. Two units, one file. The second launcher's own start is newer than the
# daemon the file names, so that pid cannot be its child: refused, and the first
# unit's daemon is not signalled on the way out.
"$ctl" --socket="$sock" start shared-a.service >/dev/null 2>&1 ||
    fail "could not start shared-a.service"
wait_state "shared-a.service=started"
wait_file "$wrk/shared.pid"
shared=$(cat "$wrk/shared.pid")
kill -0 "$shared" 2>/dev/null || fail "shared-a's daemon is not running"
"$ctl" --socket="$sock" start shared-b.service >/dev/null 2>&1 ||
    fail "could not start shared-b.service"
wait_state "shared-b.service=failed"
grep -q "names pid $shared, which began before this start did" "$log" ||
    fail "a pid file written by another unit was adopted"
kill -0 "$shared" 2>/dev/null ||
    fail "the refusal signalled the other unit's daemon"
"$ctl" --socket="$sock" stop shared-a.service >/dev/null 2>&1 ||
    fail "stopping shared-a.service failed"
wait_gone "$shared"
wait_state "shared-a.service=stopped"

# 6. A reload in flight is not a new generation: the unit stays started while
# the command runs, and the stop that follows still reaches the daemon the unit
# was adopted from.
"$ctl" --socket="$sock" start reload.service >/dev/null 2>&1 ||
    fail "could not start reload.service"
wait_state "reload.service=started"
wait_file "$wrk/rel/pidfile"
rel=$(cat "$wrk/rel/pidfile")
"$ctl" --socket="$sock" reload reload.service >/dev/null 2>&1 ||
    fail "reloading a forking unit failed"
i=0
while ! grep -q "reload.service: reloaded" "$log"; do
    i=$((i + 1))
    [ "$i" -gt 200 ] && fail "the reload was never reported as done"
    sleep 0.05
done
kill -0 "$rel" 2>/dev/null || fail "the reload ended the daemon"
state_of "reload.service=started" ||
    fail "a reload moved the unit out of started: $(cat "$wrk/one")"
"$ctl" --socket="$sock" stop reload.service >/dev/null 2>&1 ||
    fail "stopping reload.service failed"
wait_gone "$rel"
wait_state "reload.service=stopped"

# The manager exits on request with nothing left behind it.
kill -TERM "$mgr" 2>/dev/null || true
i=0
while kill -0 "$mgr" 2>/dev/null; do
    i=$((i + 1))
    [ "$i" -gt 200 ] && fail "the manager did not exit"
    sleep 0.05
done
mgr=""

echo "forking-policy: ok"
