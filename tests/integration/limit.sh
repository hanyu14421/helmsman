#!/bin/sh
# LimitNOFILE=: both limits, before exec, and inherited by every command the
# unit runs -- including ExecStartPre=, which is a different fork.
set -eu

bin=$1
ctl=$2
show=$3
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

cat >"$units/capped.service" <<UNIT
[Service]
Type=simple
LimitNOFILE=64
TimeoutStopSec=5s
StandardOutput=append:$wrk/capped.log
ExecStart=$show NOFILE
UNIT

# The control: no key, so the manager's own limit passes through untouched.
cat >"$units/plain.service" <<UNIT
[Service]
Type=simple
TimeoutStopSec=5s
StandardOutput=append:$wrk/plain.log
ExecStart=$show NOFILE
UNIT

# ExecStartPre= is a fork of its own; the limit must be set there too.
cat >"$units/pre.service" <<UNIT
[Service]
Type=simple
LimitNOFILE=32
TimeoutStopSec=5s
StandardOutput=append:$wrk/pre.log
ExecStartPre=$show NOFILE
ExecStart=/bin/sh -c 'sleep 300'
UNIT

# Zero is a value, not "unset": the ordinary way to say "no core file".
cat >"$units/core.service" <<UNIT
[Service]
Type=simple
LimitCORE=0
LimitNPROC=777
TimeoutStopSec=5s
StandardOutput=append:$wrk/core.log
ExecStart=/bin/sh -c '$show CORE; $show NPROC; sleep 300'
UNIT

before=$($show NOFILE)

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
    # Fifteen seconds, not five: `start` returns when the service is handed to
    # the kernel, and the first write can still land later -- a coverage build
    # on a loaded machine hit that gap and reported "nothing was written" for a
    # unit that was running. What is asserted below is still the content.
    i=0
    while [ ! -s "$1" ]; do
        i=$((i + 1))
        [ "$i" -gt 300 ] && fail "nothing was written to $1"
        sleep 0.05
    done
}

for unit in capped plain pre core; do
    "$ctl" --socket="$ctl_sock" start "$unit.service" >/dev/null 2>&1 ||
        fail "starting $unit.service failed"
done

wait_log "$wrk/capped.log"
# Soft and hard both, so the program cannot raise the limit back.
[ "$(sed -n 1p "$wrk/capped.log")" = "64 64" ] ||
    fail "LimitNOFILE= was not both limits: $(cat "$wrk/capped.log")"

wait_log "$wrk/plain.log"
# The manager inherits this script's limits, so "unconfigured" means "the same
# numbers this shell has".
[ "$(sed -n 1p "$wrk/plain.log")" = "$before" ] ||
    fail "an unconfigured unit did not inherit the manager's limit: $(cat "$wrk/plain.log") vs $before"

wait_log "$wrk/pre.log"
[ "$(sed -n 1p "$wrk/pre.log")" = "32 32" ] ||
    fail "ExecStartPre= ran without the limit: $(cat "$wrk/pre.log")"

wait_log "$wrk/core.log"
[ "$(sed -n 1p "$wrk/core.log")" = "0 0" ] ||
    fail "LimitCORE=0 did not reach the program: $(cat "$wrk/core.log")"
[ "$(sed -n 2p "$wrk/core.log")" = "777 777" ] ||
    fail "LimitNPROC= did not reach the program: $(cat "$wrk/core.log")"

for unit in capped plain pre core; do
    "$ctl" --socket="$ctl_sock" stop "$unit.service" >/dev/null 2>&1 || true
done

echo "limit: ok"
