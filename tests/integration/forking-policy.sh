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

# 7. The case the clock cannot see: a launcher that is already running when
# another unit's daemon starts. The daemon in the file is newer than this
# launcher's own start, so every time-based rule says "yours"; only the rule
# that asks the other units can say no.
cat >"$units/late-a.service" <<UNIT
[Service]
Type=forking
PIDFile=$wrk/late.pid
AutoStart=false
ExecStart=/bin/sh -c 'sleep 300 & echo \$! >$wrk/late.pid; exit 0'
UNIT
cat >"$units/late-b.service" <<UNIT
[Service]
Type=forking
PIDFile=$wrk/late.pid
AutoStart=false
TimeoutStartSec=30
ExecStart=/bin/sh -c 'touch $wrk/b-late; while [ ! -f $wrk/go ]; do sleep 0.02; done; exit 0'
UNIT
cat >"$units/late-c.service" <<UNIT
[Service]
Type=forking
PIDFile=$wrk/late.pid
AutoStart=false
ExecStart=/bin/sh -c 'sleep 300 & echo \$! >$wrk/late.pid; exit 0'
UNIT

# 8. The other half of ownership: a unit whose main process the manager forked
# itself. A simple unit never records a start time for it -- there is nothing to
# compare -- so a rule that asks for both numbers can never see that unit as the
# owner, and the file's pid falls through to the clock and is adopted.
cat >"$units/plain.service" <<UNIT
[Service]
Type=simple
AutoStart=false
ExecStart=/bin/sh -c 'echo \$\$ >$wrk/plain.pid; exec sleep 300'
UNIT
cat >"$units/forker.service" <<UNIT
[Service]
Type=forking
PIDFile=$wrk/plain.pid
AutoStart=false
TimeoutStartSec=30
ExecStart=/bin/sh -c 'touch $wrk/f-late; while [ ! -f $wrk/go8 ]; do sleep 0.02; done; exit 0'
UNIT

# 9. A stop that is still in flight is still an owner. The signal has been
# sent and this process ignores it, so the unit sits in `stopping` with its main
# process alive: the number has an owner who is on the way out, and a start that
# takes it over has taken over a process its own stop will signal a second time.
cat >"$units/stubborn.service" <<UNIT
[Service]
Type=simple
AutoStart=false
TimeoutStopSec=15
ExecStart=/bin/sh -c 'trap "" TERM; echo \$\$ >$wrk/stub.pid; while :; do sleep 0.05; done'
UNIT
cat >"$units/stoper.service" <<UNIT
[Service]
Type=forking
PIDFile=$wrk/stub.pid
AutoStart=false
TimeoutStartSec=30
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

wait_path() {
    i=0
    while [ ! -e "$1" ]; do
        i=$((i + 1))
        [ "$i" -gt 200 ] && fail "$1 never appeared: $(tail -3 "$log")"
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

# 5. Two units, one file. Which rule refuses depends on the clock: on a slow
# machine the daemon the file names began before this start, on a fast one both
# land in the same tick and only ownership can tell. Both are refusals, and the
# cell asks for a refusal -- the sentence that pins ownership to the clock-free
# rule is cell 7, which puts the clock on the wrong side on purpose.
"$ctl" --socket="$sock" start shared-a.service >/dev/null 2>&1 ||
    fail "could not start shared-a.service"
wait_state "shared-a.service=started"
wait_file "$wrk/shared.pid"
shared=$(cat "$wrk/shared.pid")
kill -0 "$shared" 2>/dev/null || fail "shared-a's daemon is not running"
"$ctl" --socket="$sock" start shared-b.service >/dev/null 2>&1 ||
    fail "could not start shared-b.service"
wait_state "shared-b.service=failed"
grep -qE "names pid $shared, which (began before this start did|is already the main process of shared-a.service)" \
    "$log" ||
    fail "a pid file written by another unit was adopted: $(grep "names pid $shared" "$log" | tail -1)"
kill -0 "$shared" 2>/dev/null ||
    fail "the refusal signalled the other unit's daemon"
"$ctl" --socket="$sock" stop shared-a.service >/dev/null 2>&1 ||
    fail "stopping shared-a.service failed"
wait_gone "$shared"
wait_state "shared-a.service=stopped"

# 7. Ownership is the rule the clock cannot replace. b is already waiting when
# a's daemon is born, so a's pid is younger than b's own start -- time says it is
# b's child. It is not: a holds it, and the refusal has to come from that.
"$ctl" --socket="$sock" start late-b.service >/dev/null 2>&1 ||
    fail "could not start late-b.service"
wait_path "$wrk/b-late"
wait_state "late-b.service=starting"
"$ctl" --socket="$sock" start late-a.service >/dev/null 2>&1 ||
    fail "could not start late-a.service"
wait_state "late-a.service=started"
wait_file "$wrk/late.pid"
late=$(cat "$wrk/late.pid")
kill -0 "$late" 2>/dev/null || fail "late-a's daemon is not running"
# a's daemon is younger than b's launcher: only ownership can refuse this one.
: >"$wrk/go"
wait_state "late-b.service=failed"
grep -q "names pid $late, which is already the main process of late-a.service" "$log" ||
    fail "a daemon that began after the launcher was adopted as its child: $(grep "names pid $late" "$log" | tail -1)"
grep -q "one process cannot be two units" "$log" ||
    fail "the refusal did not say what the rule is"
kill -0 "$late" 2>/dev/null ||
    fail "the refusal signalled the other unit's daemon"

# Ownership ends with the unit: once a is gone, the number it held belongs to
# nobody, and a third unit may take it. A check that outlived the stop would
# make the file unusable for everyone afterwards.
"$ctl" --socket="$sock" stop late-a.service >/dev/null 2>&1 ||
    fail "stopping late-a.service failed"
wait_gone "$late"
wait_state "late-a.service=stopped"
"$ctl" --socket="$sock" start late-c.service >/dev/null 2>&1 ||
    fail "could not start late-c.service"
wait_state "late-c.service=started"
wait_file "$wrk/late.pid"
late2=$(cat "$wrk/late.pid")
kill -0 "$late2" 2>/dev/null || fail "late-c's daemon is not running"
"$ctl" --socket="$sock" stop late-c.service >/dev/null 2>&1 ||
    fail "stopping late-c.service failed"
wait_gone "$late2"
wait_state "late-c.service=stopped"

# 8. A forking unit whose file names a simple unit's main process. The simple
# unit recorded no start time, so "same pid and same ticks" cannot see it; the
# pid is also younger than the forking unit's own launcher, so the clock says
# "yours" too. Only a rule that compares numbers where there is a number and
# names where there is not can refuse this -- and refusing it is the difference
# between a failed start and a stop that ends another unit's service.
"$ctl" --socket="$sock" start forker.service >/dev/null 2>&1 ||
    fail "could not start forker.service"
wait_path "$wrk/f-late"
wait_state "forker.service=starting"
"$ctl" --socket="$sock" start plain.service >/dev/null 2>&1 ||
    fail "could not start plain.service"
wait_state "plain.service=started"
wait_file "$wrk/plain.pid"
plain=$(cat "$wrk/plain.pid")
kill -0 "$plain" 2>/dev/null || fail "plain.service has no process"
: >"$wrk/go8"
wait_state "forker.service=failed"
grep -q "names pid $plain, which is already the main process of plain.service" "$log" ||
    fail "a simple unit's main process was adopted as a forking unit's daemon: $(grep "names pid $plain" "$log" | tail -1)"
state_of "plain.service=started" ||
    fail "the refusal moved plain.service out of started: $(cat "$wrk/one")"
kill -0 "$plain" 2>/dev/null ||
    fail "the refusal ended the other unit's service"
"$ctl" --socket="$sock" stop plain.service >/dev/null 2>&1 ||
    fail "stopping plain.service failed"
wait_gone "$plain"
wait_state "plain.service=stopped"

# 9. The owner is in `stopping`: the signal is out, the process is alive, and
# the number is still its. The clock cannot say this -- the pid is older than
# this start, so every time-based rule refuses it for the wrong reason -- and
# only the ownership question answers with the owner's name.
"$ctl" --socket="$sock" start stubborn.service >/dev/null 2>&1 ||
    fail "could not start stubborn.service"
wait_state "stubborn.service=started"
wait_file "$wrk/stub.pid"
stub=$(cat "$wrk/stub.pid")
"$ctl" --socket="$sock" stop stubborn.service >/dev/null 2>&1 &
stubborn_stop=$!
wait_state "stubborn.service=stopping"
kill -0 "$stub" 2>/dev/null ||
    fail "the window closed before it could be observed: $stub is gone"
"$ctl" --socket="$sock" start stoper.service >/dev/null 2>&1 ||
    fail "could not start stoper.service"
wait_state "stoper.service=failed"
grep -q "names pid $stub, which is already the main process of stubborn.service" "$log" ||
    fail "a stopping unit stopped owning its pid -- refused as: $(grep "names pid $stub" "$log" | tail -1)"
kill -0 "$stub" 2>/dev/null ||
    fail "the refusal ended a process the stop already owns"
# The window is closed from this side, not by waiting out a budget: the answer
# has been read, and a 15 s TimeoutStopSec= is only there so that a loaded
# machine cannot close it first. Whether the unit then settles as `stopped` or
# `failed` depends on which side the SIGKILL came from, and neither is this
# cell's question.
kill -9 "$stub" 2>/dev/null || true
wait "$stubborn_stop" 2>/dev/null || true
wait_gone "$stub"
i=0
while ! state_of "stubborn.service=failed" &&
      ! state_of "stubborn.service=stopped"; do
    i=$((i + 1))
    [ "$i" -gt 200 ] && fail "stubborn.service never settled: $(cat "$wrk/one")"
    sleep 0.05
done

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
