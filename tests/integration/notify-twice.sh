#!/bin/sh
# A daemon may notify twice, and the manager must say nothing about it.
#
# sd_notify is not a promise to send READY=1 exactly once: libraries retry it,
# a program may report ready again after reloading, a wrapper may forward a
# message it did not originate. The unit is already in the state the message
# asks for, so there is nothing to do -- and, the point of this test, nothing
# to warn about. A warning here teaches whoever reads the log to ignore it,
# and then the one that matters goes unread too.
set -eu

bin=$1
ctl=$2
ready=$3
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

cat >"$units/twice.service" <<UNIT
[Service]
Type=notify
AutoStart=no
Environment=NOTIFY_TWICE=1
ExecStart=$ready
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

"$ctl" --socket="$ctl_sock" start twice.service >/dev/null 2>&1 ||
    fail "starting the service failed"

i=0
while :; do
    st=$("$ctl" --socket="$ctl_sock" list 2>/dev/null |
        grep -o "twice\.service=[a-z]*" | head -n 1 | cut -d= -f2)
    [ "$st" = started ] && break
    i=$((i + 1))
    [ "$i" -gt 100 ] && fail "the service never reached started: ${st:-none}"
    sleep 0.05
done

# Time for the second datagram to be read, and (wrongly) logged.
sleep 0.3

grep -q "READY=1 while" "$wrk/mgr.log" &&
    fail "a second READY=1 was reported as a problem"

# One ready line, not two: the second message must not re-run the transition,
# which would also run ExecStartPost= a second time.
n=$(grep -c "service twice\.service: ready" "$wrk/mgr.log" || true)
[ "$n" = 1 ] || fail "expected exactly one ready line, found $n"

echo "notify-twice: ok"
