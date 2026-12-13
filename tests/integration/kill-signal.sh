#!/bin/sh
# KillSignal=: the signal a stop sends first, and the two things it changes.
#
# A unit that asks for SIGQUIT gets SIGQUIT -- a service trapping it sees its
# trap run. A service that does not trap it dies by it, and that death is a
# stop that worked, not a failure: the signal was ours and the unit named it.
# The control is the same trap with the default signal, which must not fire.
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

# Traps the signal it asked for and leaves cleanly through the trap.
cat >"$units/quit.service" <<UNIT
[Service]
Type=simple
KillSignal=SIGQUIT
TimeoutStopSec=5s
ExecStart=/bin/sh -c 'trap "echo quit > $wrk/quit.flag; exit 0" QUIT; while :; do :; done'
UNIT

# Does not trap it: the signal ends the process, and the unit called it the
# stop signal, so the record says stopped. The shell execs away first: bash
# ignores SIGQUIT itself, and a shell that survives the signal would only
# reach the SIGKILL escalation and turn this case into a timeout test.
cat >"$units/dies.service" <<UNIT
[Service]
Type=simple
KillSignal=SIGQUIT
TimeoutStopSec=5s
ExecStart=/bin/sh -c 'exec sleep 300'
UNIT

# The control: the same trap, the default signal. Its flag must not appear,
# or the other flag proves nothing about which signal was sent.
cat >"$units/default.service" <<UNIT
[Service]
Type=simple
TimeoutStopSec=5s
ExecStart=/bin/sh -c 'trap "echo quit > $wrk/default.flag; exit 0" QUIT; while :; do :; done'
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

wait_state "quit.service=started"
wait_state "dies.service=started"
wait_state "default.service=started"

"$ctl" --socket="$ctl_sock" stop quit.service >/dev/null 2>&1 ||
    fail "stopping quit failed"
"$ctl" --socket="$ctl_sock" stop dies.service >/dev/null 2>&1 ||
    fail "stopping dies failed"
"$ctl" --socket="$ctl_sock" stop default.service >/dev/null 2>&1 ||
    fail "stopping default failed"

wait_state "quit.service=stopped"
wait_state "dies.service=stopped"
wait_state "default.service=stopped"

[ -f "$wrk/quit.flag" ] ||
    fail "the trap on the configured signal never ran"
[ -f "$wrk/default.flag" ] &&
    fail "SIGQUIT arrived on a unit that never asked for it"

grep -q "dies.service=failed" "$wrk/list" &&
    fail "death by the configured stop signal was recorded as a failure"
grep -q "quit.service: SIGQUIT failed" "$wrk/mgr.log" &&
    fail "sending SIGQUIT was reported as failing"

echo "kill-signal: ok"
