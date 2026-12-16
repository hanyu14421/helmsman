#!/bin/sh
# Type=notify and User= together: the channel belongs to the unit's identity.
#
# The socket was created root-owned 0600 and never handed over, so a service
# running as somebody else could not send to the door that says "I am up": every
# READY=1 came back EACCES and the unit sat in STARTING until TimeoutStartSec=
# killed it. Not a protocol question -- a permission that no configuration could
# satisfy.
#
# Needs root: without setuid() there is no second identity and nothing to test.
set -eu

bin=$1
ctl=$2
ready=$3

if [ "$(id -u)" -ne 0 ]; then
    echo "SKIP notify-user: the test gives a service its own uid, which needs root"
    exit 77
fi

wrk=$(mktemp -d)
mgr=""
cleanup() {
    [ -n "$mgr" ] && kill "$mgr" 2>/dev/null || true
    rm -rf "$wrk"
}
trap cleanup EXIT

fail() {
    echo "FAIL: $*" >&2
    [ -f "$wrk/mgr.log" ] && tail -30 "$wrk/mgr.log" >&2
    exit 1
}

uid=$(id -u nobody 2>/dev/null || echo 65534)

chmod 0755 "$wrk"
mkdir -p "$wrk/units"
cat >"$wrk/units/drop.service" <<UNIT
[Service]
Type=notify
User=$uid
TimeoutStartSec=10s
ExecStart=$ready 0
UNIT

sock=$wrk/control
"$bin" --allow-non-pid1 --unit-dir="$wrk/units" --control="$sock" \
    --notify-dir="$wrk/notify" >"$wrk/mgr.log" 2>&1 &
mgr=$!

i=0
while [ ! -S "$sock" ]; do
    i=$((i + 1))
    [ "$i" -gt 100 ] && fail "the control socket never appeared"
    sleep 0.05
done

"$ctl" --socket="$sock" start drop.service >/dev/null 2>&1 ||
    fail "starting the service failed"

i=0
while :; do
    "$ctl" --socket="$sock" list >"$wrk/list" 2>&1 || fail "list failed"
    grep -q "drop.service=started" "$wrk/list" && break
    i=$((i + 1))
    [ "$i" -gt 100 ] && fail "the unit never became ready: $(cat "$wrk/list")"
    sleep 0.05
done

# The channel is the unit's, not root's: that is what made the READY reachable.
# python3 rather than stat: chimera's stat has no -c, and a test that cannot read
# an owner must not be the thing that decides the run is red.
owner=$(python3 -c 'import os,sys; print(os.stat(sys.argv[1]).st_uid)' \
    "$wrk/notify/drop.service" 2>/dev/null ||
    echo "unreadable")
[ "$owner" = "$uid" ] ||
    fail "the notify channel is owned by $owner, not by the unit's $uid"

echo "notify-user: ok"
