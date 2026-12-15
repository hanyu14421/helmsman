#!/bin/sh
# A socket activation that cannot even exec must not be a fork loop.
#
# Nothing consumed the connection, so the listener is still readable and a
# level-triggered watch fires again the moment it is armed. Arming it straight
# away after every failed start is a loop at the speed of the event loop --
# hundreds of forks and log lines a second, from one unit file naming a binary
# that is not installed.
#
# The delay doubles from 100ms, and after six tries the socket stops asking.
# The bounds below are wide enough not to be a stopwatch and narrow enough to
# fail on the old behaviour by three orders of magnitude.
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
        tail -40 "$wrk/mgr.log" >&2
    fi
    exit 1
}

units=$wrk/units
mkdir -p "$units"

cat >"$units/bad.service" <<UNIT
[Service]
Type=simple
AutoStart=no
ExecStart=/nonexistent/helmsman-not-here
UNIT

cat >"$units/bad.socket" <<UNIT
[Socket]
ListenStream=$wrk/bad.sock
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

# The listener is bound by the socket unit; the service it names does not
# exist as a program, which is the whole point.
i=0
while [ ! -S "$wrk/bad.sock" ]; do
    i=$((i + 1))
    [ "$i" -gt 100 ] && fail "the socket unit never bound its address"
    sleep 0.05
done

python3 -c 'import socket,sys
s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
s.connect(sys.argv[1])' "$wrk/bad.sock" 2>/dev/null ||
    fail "connecting to the socket unit failed"

# One attempt, then the backoff. In 1.2s the delays 100/200/400 add up to four
# attempts; the old behaviour produced one per loop iteration.
sleep 1.2
during=$(grep -c "exec failed" "$wrk/mgr.log" || true)
[ "$during" -ge 2 ] ||
    fail "the target was tried only $during time(s): no retry survived the backoff"
[ "$during" -le 8 ] ||
    fail "$during exec attempts in 1.2s: the backoff is not working"

# Six tries, then it gives up -- once, in words.
i=0
while ! grep -q "giving up on activating" "$wrk/mgr.log"; do
    i=$((i + 1))
    [ "$i" -gt 200 ] && fail "the socket never gave up: $(tail -5 "$wrk/mgr.log")"
    sleep 0.05
done
[ "$(grep -c "giving up on activating" "$wrk/mgr.log")" -eq 1 ] ||
    fail "giving up was reported more than once"

# And then it is quiet: no timer, no watch, nothing to fork.
settled=$(grep -c "exec failed" "$wrk/mgr.log" || true)
sleep 1
[ "$(grep -c "exec failed" "$wrk/mgr.log" || true)" -eq "$settled" ] ||
    fail "the socket kept activating after giving up"

# The manager is still answering, which is the difference between a storm and
# a log line.
"$ctl" --socket="$ctl_sock" status >/dev/null 2>&1 ||
    fail "the manager stopped answering"

echo "socket-exec-failure: ok"
