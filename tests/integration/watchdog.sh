#!/bin/sh
# WatchdogSec=: a started service that stops saying WATCHDOG=1 is ended.
#
# Three shapes: a service that keeps pinging stays up; one that goes silent is
# killed and recorded as failed with the watchdog's reason; and with
# Restart=on-failure the same silence brings it back.
set -eu

bin=$1
ctl=$2
ping=$3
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

# Pings every 200 ms against a 1 s window: five times the margin.
cat >"$units/up.service" <<UNIT
[Service]
Type=notify
AutoStart=no
WatchdogSec=1s
ExecStart=$ping 200
UNIT

# Two pings, then silence while the process stays alive -- a wedged program.
cat >"$units/quiet.service" <<UNIT
[Service]
Type=notify
AutoStart=no
WatchdogSec=1s
ExecStart=$ping 200 2
UNIT

# The same silence with a restart policy: the watchdog failure counts.
cat >"$units/back.service" <<UNIT
[Service]
Type=notify
AutoStart=no
WatchdogSec=1s
Restart=on-failure
RestartSec=1s
ExecStart=$ping 200 2
UNIT

ctl_sock=$wrk/control
"$bin" --allow-non-pid1 --unit-dir="$units" --control="$ctl_sock" \
    --notify-dir="$wrk/notify" \
    >"$wrk/mgr.log" 2>&1 &
mgr=$!

i=0
while [ ! -S "$ctl_sock" ]; do
    i=$((i + 1))
    [ "$i" -gt 100 ] && fail "the control socket never appeared"
    sleep 0.05
done

start() {
    out=$("$ctl" --socket="$ctl_sock" start "$1" 2>&1) ||
        fail "starting $1 failed: $out"
}

state_of() {
    "$ctl" --socket="$ctl_sock" list >"$wrk/list" 2>&1 || fail "list failed"
    grep -o "$1=[a-z]*" "$wrk/list" | head -n 1 | cut -d= -f2
}

wait_state() {
    i=0
    while :; do
        [ "$(state_of "$1")" = "$2" ] && return 0
        i=$((i + 1))
        [ "$i" -gt 200 ] && fail "$1 never reached $2: $(cat "$wrk/list")"
        sleep 0.05
    done
}

# 1: pings keep it up past several windows.
start up.service
wait_state up.service started
sleep 3
[ "$(state_of up.service)" = started ] ||
    fail "1: a pinging service was ended: $(cat "$wrk/list")"
"$ctl" --socket="$ctl_sock" stop up.service >/dev/null || fail "1: stop"

# 2: silence past the window is a failure, and the reason says whose.
start quiet.service
wait_state quiet.service started
wait_state quiet.service failed
grep -q "no WATCHDOG=1" "$wrk/mgr.log" ||
    fail "2: the log does not name the watchdog"
"$ctl" --socket="$ctl_sock" status quiet.service >"$wrk/status" 2>&1 ||
    fail "2: status failed"
grep -q "watchdog" "$wrk/status" ||
    fail "2: status does not show the watchdog reason: $(cat "$wrk/status")"

# 3: the same failure restarts, because Restart=on-failure counts it.
start back.service
wait_state back.service started
# The restarted run is watched again, so it is killed again: the point is that
# the watchdog failure counts as a failure to restart, not that the silent unit
# ever settles.
i=0
while ! grep -q "back.service: restarting (attempt" "$wrk/mgr.log"; do
    i=$((i + 1))
    [ "$i" -gt 200 ] && fail "3: the watchdog failure did not restart"
    sleep 0.05
done
i=0
while [ "$(grep -c 'back.service: starting' "$wrk/mgr.log")" -lt 2 ]; do
    i=$((i + 1))
    [ "$i" -gt 200 ] && fail "3: the restarted service never started again"
    sleep 0.05
done

echo "watchdog: ok"
