#!/bin/sh
# A stop that was asked for is final, whatever the exit looked like.
#
# Two failures used to hide behind one line of code:
#   - a service that exits nonzero after SIGTERM was recorded as a plain
#     TERMREQUEST stop, losing the failure;
#   - and with Restart=on-failure it was restarted -- so `stop` started it.
#
# The state machine now keeps the real reason (exited-nonzero) and the
# restart policy is told that this stop was requested, so the record says
# "failed" while the process stays down.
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

# Ignores SIGTERM for a moment, then exits 3: the exit arrives *because* the
# stop asked it to, but it is still a failure.
cat >"$units/grumpy.service" <<UNIT
[Service]
Ready=spawn
Restart=on-failure
RestartSec=50ms
Run=/bin/sh -c 'trap "exit 3" TERM; while :; do :; done'
TimeoutStopSec=5s
UNIT

# The same shape but exits 0: a clean stop, and nothing may bring it back
# either -- Restart=always must still respect the request.
cat >"$units/polite.service" <<UNIT
[Service]
Ready=spawn
Restart=always
RestartSec=50ms
Run=/bin/sh -c 'trap "exit 0" TERM; while :; do :; done'
TimeoutStopSec=5s
UNIT

# A stop that takes its time, so a start can arrive while the unit is still
# going down and the queue behind the stop can be watched from outside.
cat >"$units/patient.service" <<UNIT
[Service]
Ready=spawn
Run=/bin/sh -c 'trap "sleep 1.5; exit 0" TERM; while :; do :; done'
TimeoutStopSec=10s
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

wait_state "grumpy.service=started"
wait_state "polite.service=started"

"$ctl" --socket="$ctl_sock" stop grumpy.service >/dev/null 2>&1 ||
    fail "stopping grumpy failed"
"$ctl" --socket="$ctl_sock" stop polite.service >/dev/null 2>&1 ||
    fail "stopping polite failed"

# Well past RestartSec: if the policy were going to fight the request, this
# is where it would.
sleep 1

"$ctl" --socket="$ctl_sock" list >"$wrk/list" 2>&1 || fail "list failed"
# `failed`, not `stopped`: the process is down because it was told to, and the
# record still names the nonzero exit. Losing that word would turn every hard
# kill into a tidy stop.
grep -q "grumpy.service=failed" "$wrk/list" ||
    fail "the stop reason was lost: $(cat "$wrk/list")"
grep -q "polite.service=stopped" "$wrk/list" ||
    fail "Restart=always undid a requested stop: $(cat "$wrk/list")"

# The record still says the stop was a failure, because it was one.
grep -q "stopped (exited-nonzero)" "$wrk/mgr.log" ||
    fail "the nonzero exit after SIGTERM was not recorded as a failure"
grep -q "grumpy.service: restarting" "$wrk/mgr.log" &&
    fail "a requested stop was restarted"

# A start that arrives while the unit is still going down is a request that
# has not happened yet: the flag start_pending keeps it, the stop finishes, and
# then the start runs. What it must not be is a reply of "ok" -- that answer was
# given on behalf of a start that had not been attempted, and if the queued
# start failed on its own gate the client had already been told it worked.
"$ctl" --socket="$ctl_sock" start patient.service >/dev/null 2>&1 ||
    fail "starting patient failed"
wait_state "patient.service=started"
"$ctl" --socket="$ctl_sock" stop patient.service >/dev/null 2>&1 ||
    fail "stopping patient failed"
wait_state "patient.service=stopping"
if out=$("$ctl" --socket="$ctl_sock" start patient.service 2>&1); then
    fail "a start behind a stop was answered ok: $out"
fi
case $out in
*"waiting for a stop to finish"*) ;;
*) fail "the queue behind a stop has no word of its own: $out" ;;
esac
# And it is a queue, not a refusal: the start runs when the stop it is behind
# has finished, without anyone asking twice.
wait_state "patient.service=started"

echo "stop-restart: ok"
