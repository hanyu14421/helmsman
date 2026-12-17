#!/bin/sh
# `subscribe` turns one connection into a stream: after its DONE, every state
# change arrives as an EVENT line, in the order it happened. What matters here
# is that the order is the transition order (not the order the pipe drained),
# that a failed service is distinguishable from a stopped one, that two
# subscribers both hear it, and that a normal command on another connection is
# not polluted by them.
set -eu

bin=$1
ctl=$2
wrk=$(mktemp -d)
mgr=""
sub1=""
sub2=""
# Only kill what is still running: an empty variable must not become "0",
# which would signal this whole process group including the test itself.
cleanup() {
    for p in $sub1 $sub2 $mgr; do
        kill "$p" 2>/dev/null || true
    done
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

cat > "$units/idle.service" <<UNIT
[Service]
Type=internal
AutoStart=false
UNIT

# The stop itself takes time: SIGTERM is ignored until TimeoutStopSec runs out.
# That window is where "stopping" lives, and a subscriber that is never told
# about it cannot tell a stop that was asked for from one that fell over.
cat > "$units/slow.service" <<UNIT
[Service]
Type=simple
AutoStart=false
ExecStart=/bin/sh -c 'trap "" TERM; echo \$\$ > $wrk/slow.pid; while :; do sleep 0.05; done'
TimeoutStopSec=1
UNIT

cat > "$units/boom.service" <<UNIT
[Service]
Type=simple
AutoStart=false
ExecStart=/bin/sh -c "exit 3"
UNIT

sock=$wrk/control
"$bin" --allow-non-pid1 --unit-dir="$units" --control="$sock" \
    >"$wrk/mgr.log" 2>&1 &
mgr=$!

i=0
while [ ! -S "$sock" ]; do
    i=$((i + 1))
    [ "$i" -gt 100 ] && fail "the control socket never appeared"
    sleep 0.05
done

# Wait for a line to show up, so no sleep is long enough to be flaky and none
# is short enough to race.
wait_for_line() {
    file=$1
    text=$2
    why=${3:-"never saw '$text' in $file"}
    n=0
    while ! grep -qF "$text" "$file" 2>/dev/null; do
        n=$((n + 1))
        [ "$n" -gt 200 ] && fail "$why"
        sleep 0.05
    done
}

"$ctl" --socket="$sock" subscribe >"$wrk/events1" 2>&1 &
sub1=$!
"$ctl" --socket="$sock" subscribe >"$wrk/events2" 2>&1 &
sub2=$!

# Both must be subscribed before anything is started, or the first transition
# is legitimately missed. subscribe prints "subscribed" as its DONE payload.
wait_for_line "$wrk/events1" "subscribed"
wait_for_line "$wrk/events2" "subscribed"

"$ctl" --socket="$sock" start idle >/dev/null 2>&1 || fail "start idle failed"
wait_for_line "$wrk/events1" "EVENT idle.service started"
"$ctl" --socket="$sock" stop idle >/dev/null 2>&1 || fail "stop idle failed"
wait_for_line "$wrk/events1" "EVENT idle.service stopped reason=stop-requested"

# Order is the transition order, and nothing in between was invented.
started=$(grep -n "EVENT idle.service started" "$wrk/events1" | cut -d: -f1)
stopped=$(grep -n "EVENT idle.service stopped" "$wrk/events1" | cut -d: -f1)
[ "$started" -lt "$stopped" ] || fail "the events arrived out of order"

# The window between "stop asked" and "process gone" is a state of its own.
# Both subscribers must hear it, in order, and the log must say the same thing
# as the socket (DESIGN 10.5): the two used to agree by both being silent.
rm -f "$wrk/slow.pid"
"$ctl" --socket="$sock" start slow >/dev/null 2>&1 || true
wait_for_line "$wrk/events1" "EVENT slow.service started"
i=0
while [ ! -s "$wrk/slow.pid" ] && [ "$i" -lt 200 ]; do
    i=$((i + 1))
    sleep 0.05
done
[ -s "$wrk/slow.pid" ] ||
    fail "slow.service never wrote its pid file, so its trap was never installed"
"$ctl" --socket="$sock" stop slow >/dev/null 2>&1 || true
wait_for_line "$wrk/events1" "EVENT slow.service stopping"
wait_for_line "$wrk/events2" "EVENT slow.service stopping" \
    "the second subscriber missed the stop window"
wait_for_line "$wrk/events1" \
    "EVENT slow.service failed reason=timed-out exit=-1 signal=9" \
    "the stop did not end as a kill after the timeout"
slow_started=$(grep -n "EVENT slow.service started" "$wrk/events1" | cut -d: -f1)
slow_stopping=$(grep -n "EVENT slow.service stopping" "$wrk/events1" | cut -d: -f1)
[ "$slow_started" -lt "$slow_stopping" ] ||
    fail "stopping arrived before started"
grep -q "service slow.service: stopping" "$wrk/mgr.log" ||
    fail "the log does not say stopping: $(grep "slow.service" "$wrk/mgr.log")"

# A crash is a failure, with the exit status the service actually had.
"$ctl" --socket="$sock" start boom >/dev/null 2>&1 || true
wait_for_line "$wrk/events1" "EVENT boom.service failed reason=exited-nonzero exit=3 signal=0"

# Both subscribers heard every line: this is a fan-out, not a single slot.
# Waited for, not sampled: the two `helmsmanctl` processes write their files on
# their own schedules, so events1 having the line says nothing yet about
# events2 -- a single grep here was a race that a slow machine lost.
wait_for_line "$wrk/events2" "EVENT boom.service failed" \
    "the second subscriber missed the event"

# A command on another connection gets its own answer and no events.
out=$("$ctl" --socket="$sock" list 2>&1) || fail "list failed"
echo "$out" | grep -q "EVENT " && fail "a plain command received events: $out"

# A subscriber that goes away is just a disconnect: the manager keeps working.
kill "$sub1" 2>/dev/null || true
wait "$sub1" 2>/dev/null || true
sub1=""
"$ctl" --socket="$sock" start idle >/dev/null 2>&1 || fail "start after disconnect failed"
wait_for_line "$wrk/events2" "EVENT idle.service started"
"$ctl" --socket="$sock" stop idle >/dev/null 2>&1 || fail "stop after disconnect failed"

# unsubscribe is only meaningful on the connection that subscribed, and
# helmsmanctl cannot hold one: a script does it, and the shell drives the
# manager around it.
if command -v python3 >/dev/null 2>&1; then
    "$(dirname "$0")/subscribe_toggle.py" "$sock" "$wrk/round1" "$wrk/round2" \
        >"$wrk/toggle.log" 2>&1 &
    toggle=$!
    # Wait for the subscription itself, not for a sleep that assumes one:
    # under a parallel test run the script can take longer to start than any
    # fixed moment would allow for, and then it misses the event entirely.
    i=0
    while [ ! -f "$wrk/round1.ready" ] && [ "$i" -lt 200 ]; do
        i=$((i + 1)); sleep 0.05
    done
    [ -f "$wrk/round1.ready" ] || fail "the toggle script never subscribed"
    "$ctl" --socket="$sock" start idle >/dev/null 2>&1 || fail "start for toggle failed"
    "$ctl" --socket="$sock" stop idle >/dev/null 2>&1 || fail "stop for toggle failed"
    : >"$wrk/round1"
    i=0
    while [ ! -f "$wrk/round2" ] && [ "$i" -lt 200 ]; do i=$((i + 1)); sleep 0.05; done
    [ -f "$wrk/round2" ] || fail "the toggle script never unsubscribed"
    # News after the unsubscribe must not reach it.
    "$ctl" --socket="$sock" start idle >/dev/null 2>&1 || fail "start after toggle failed"
    "$ctl" --socket="$sock" stop idle >/dev/null 2>&1 || fail "stop after toggle failed"
    : >"$wrk/round2.done"
    wait "$toggle" || fail "unsubscribe did not stop the stream: $(cat "$wrk/toggle.log")"
    grep -q "after unsubscribe: 0" "$wrk/toggle.log" ||
        fail "events kept coming after unsubscribe: $(cat "$wrk/toggle.log")"
fi

# A subscriber that stops reading must not be able to stall the manager: the
# queue is bounded, the connection is dropped when it fills, and every other
# command still gets an answer while it sits there.
if command -v python3 >/dev/null 2>&1; then
    "$(dirname "$0")/slow_subscriber.py" "$sock" 6 >"$wrk/slow.log" 2>&1 &
    slow=$!
    # Give it time to subscribe before the storm starts.
    i=0
    while [ ! -s "$wrk/slow.log" ] && [ "$i" -lt 20 ]; do
        i=$((i + 1))
        sleep 0.05
    done
    n=0
    while [ "$n" -lt 200 ]; do
        n=$((n + 1))
        "$ctl" --socket="$sock" start idle >/dev/null 2>&1 || fail "start during storm failed"
        "$ctl" --socket="$sock" stop idle >/dev/null 2>&1 || fail "stop during storm failed"
        [ "$n" -eq 40 ] && {
            # Mid-storm the manager must still answer promptly.
            out=$("$ctl" --socket="$sock" list 2>&1) || fail "list during storm failed"
            echo "$out" | grep -q "idle.service=" || fail "list during storm was wrong"
        }
    done
    wait "$slow" || fail "the slow subscriber crashed: $(cat "$wrk/slow.log")"
    # Either outcome is fine; what must not happen is the manager waiting on
    # it. The `list` above, mid-storm, is the real assertion.
    grep -qE "dropped after|still connected after" "$wrk/slow.log" ||
        fail "the slow subscriber said nothing useful: $(cat "$wrk/slow.log")"
else
    echo "subscribe: python3 missing, slow-subscriber case skipped" >&2
fi

# A `catlog` nobody reads is the other way to fill the queue: 32 KiB of binary
# escapes to ~128 KiB, well past both buffers. The manager must cut us off,
# and keep serving.
if command -v python3 >/dev/null 2>&1; then
    cat > "$units/noisy.service" <<UNIT
[Service]
Type=oneshot
AutoStart=false
StandardOutput=pipe
ExecStart=/bin/sh -c "dd if=/dev/urandom bs=1024 count=32 2>/dev/null"
UNIT
    "$ctl" --socket="$sock" reload >/dev/null 2>&1 || fail "reload noisy failed"
    "$ctl" --socket="$sock" start noisy >/dev/null 2>&1 || fail "start noisy failed"
    i=0
    while [ "$i" -lt 40 ]; do i=$((i + 1)); sleep 0.05; done
    "$(dirname "$0")/catlog_stuck.py" "$sock" >"$wrk/stuck.log" 2>&1 ||
        fail "a stuck catlog was not cut off: $(cat "$wrk/stuck.log")"
    out=$("$ctl" --socket="$sock" list 2>&1) || fail "list after the stuck catlog failed"
    echo "$out" | grep -q "idle.service=" || fail "list after the stuck catlog was wrong"
fi

# Shutdown while a subscriber is still attached must answer the command it was
# given, not die with the queue half written.
out=$("$ctl" --socket="$sock" shutdown 2>&1) || fail "shutdown failed: $out"
wait "$mgr" 2>/dev/null || true
mgr=""
kill "$sub2" 2>/dev/null || true
sub2=""

echo "subscribe: ok"
