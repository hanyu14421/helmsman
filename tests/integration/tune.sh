#!/bin/sh
# Nice= and OOMScoreAdjust=: set in the child, before exec, and visible to the
# program as the kernel's own numbers. Also: what an out-of-range value does
# (clamp, with a warning) and what a refused privilege does (fail the start).
set -eu

bin=$1
ctl=$2
show=$3
check=$4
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

cat >"$units/nice.service" <<UNIT
[Service]
Type=simple
Nice=7
OOMScoreAdjust=500
TimeoutStopSec=5s
StandardOutput=append:$wrk/nice.log
ExecStart=$show
UNIT

# An unconfigured unit inherits the manager's numbers, which are this script's
# numbers: the manager does not reset what the unit never mentioned.
cat >"$units/plain.service" <<UNIT
[Service]
Type=simple
TimeoutStopSec=5s
StandardOutput=append:$wrk/plain.log
ExecStart=$show
UNIT

# Out of range is clamped rather than rejected: the kernel has no nice 99, and
# a unit that asks for the most it can get means 19.
cat >"$units/clamped.service" <<UNIT
[Service]
Type=simple
Nice=99
OOMScoreAdjust=4000
TimeoutStopSec=5s
StandardOutput=append:$wrk/clamped.log
ExecStart=$show
UNIT

before=$($show)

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

wait_log() {
    i=0
    while [ ! -s "$1" ]; do
        i=$((i + 1))
        [ "$i" -gt 100 ] && fail "nothing was written to $1"
        sleep 0.05
    done
}

for unit in nice plain clamped; do
    "$ctl" --socket="$ctl_sock" start "$unit.service" >/dev/null 2>&1 ||
        fail "starting $unit.service failed"
done

wait_log "$wrk/nice.log"
[ "$(sed -n 1p "$wrk/nice.log")" = "7 500" ] ||
    fail "Nice= / OOMScoreAdjust= did not reach the program: $(cat "$wrk/nice.log")"

wait_log "$wrk/plain.log"
[ "$(sed -n 1p "$wrk/plain.log")" = "$before" ] ||
    fail "an unconfigured unit did not inherit the manager's numbers: $(cat "$wrk/plain.log") vs $before"

wait_log "$wrk/clamped.log"
[ "$(sed -n 1p "$wrk/clamped.log")" = "19 1000" ] ||
    fail "out-of-range values were not clamped: $(cat "$wrk/clamped.log")"

# The warning is the point of clamping quietly instead of failing: the unit
# file says 99, the process is at 19, and only the check knows both.
"$check" "$units/clamped.service" 2>/dev/null |
    grep -q "Nice= outside -20..19" ||
    fail "the clamp was not reported by the checker"

if [ "$(id -u)" = 0 ]; then
    # Negative values need the privilege the manager has and the service does
    # not: drop the service's identity and the write must be refused, and the
    # refusal must fail the start rather than leave a process at nice 0.
    cat >"$units/denied.service" <<UNIT
[Service]
Type=simple
User=nobody
Nice=-5
TimeoutStopSec=5s
StandardOutput=append:$wrk/denied.log
ExecStart=$show
UNIT
    "$ctl" --socket="$ctl_sock" reload >/dev/null 2>&1 || true
    if "$ctl" --socket="$ctl_sock" start denied.service >/dev/null 2>&1; then
        fail "a start that could not set Nice=-5 reported success"
    fi
    grep -q "exec failed" "$wrk/mgr.log" ||
        fail "the refused nice did not fail the child before exec"
fi

for unit in nice plain clamped; do
    "$ctl" --socket="$ctl_sock" stop "$unit.service" >/dev/null 2>&1 || true
done

echo "tune: ok"
