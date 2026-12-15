#!/bin/sh
# The notify channel is a file in a directory this manager owns, and it is
# still removed by identity, not by name.
#
# The rest of the tree already works that way (socket-file.c, and the listener
# close path): between "this is ours" and "delete it" the name can be replaced,
# and deleting the replacement destroys a file the manager never made.
#
# Two moments. Before bind: a name holding something that is not a socket of
# ours is a collision to report, not a thing for PID 1 to clear out of the way.
# After close: only the inode this generation bound is removed.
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
        tail -30 "$wrk/mgr.log" >&2
    fi
    exit 1
}

units=$wrk/units
mkdir -p "$units" "$wrk/notify"

# Never ready: the point is that the channel exists while the unit runs, not
# that the unit comes up.
cat >"$units/rep.service" <<UNIT
[Service]
Type=notify
AutoStart=no
TimeoutStartSec=30s
ExecStart=/bin/sh -c 'while :; do :; done'
UNIT

# The name this one wants is already taken by a plain file.
cat >"$units/taken.service" <<UNIT
[Service]
Type=notify
AutoStart=no
TimeoutStartSec=5s
ExecStart=/bin/sh -c 'while :; do :; done'
UNIT
: >"$wrk/notify/taken.service"
echo "not a socket" >"$wrk/notify/taken.service"

ctl_sock=$wrk/control
"$bin" --allow-non-pid1 --unit-dir="$units" --control="$ctl_sock" \
    --notify-dir="$wrk/notify" >"$wrk/mgr.log" 2>&1 &
mgr=$!

i=0
while [ ! -S "$ctl_sock" ]; do
    i=$((i + 1))
    [ "$i" -gt 100 ] && fail "the control socket never appeared"
    sleep 0.05
done

"$ctl" --socket="$ctl_sock" start rep.service >/dev/null 2>&1 ||
    fail "starting rep.service failed"

i=0
while [ ! -S "$wrk/notify/rep.service" ]; do
    i=$((i + 1))
    [ "$i" -gt 100 ] && fail "the notify channel never appeared"
    sleep 0.05
done

# Somebody replaces the name while the unit runs.
rm -f "$wrk/notify/rep.service"
echo "replacement" >"$wrk/notify/rep.service"

"$ctl" --socket="$ctl_sock" stop rep.service >/dev/null 2>&1 ||
    fail "stopping rep.service failed"

i=0
while :; do
    "$ctl" --socket="$ctl_sock" list >"$wrk/list" 2>&1 || fail "list failed"
    grep -q "rep.service=stopped" "$wrk/list" && break
    i=$((i + 1))
    [ "$i" -gt 100 ] && fail "rep.service never stopped: $(cat "$wrk/list")"
    sleep 0.05
done

[ -f "$wrk/notify/rep.service" ] ||
    fail "closing the channel deleted the file that replaced it"
[ "$(cat "$wrk/notify/rep.service")" = "replacement" ] ||
    fail "the replacement was replaced by something else"

# Before bind: a plain file under the name is a collision. The start fails and
# says why, and the file is still there afterwards.
"$ctl" --socket="$ctl_sock" start taken.service >/dev/null 2>&1 &&
    fail "a notify name held by a plain file was accepted"
[ -f "$wrk/notify/taken.service" ] ||
    fail "the pre-bind cleanup deleted a plain file"
[ "$(cat "$wrk/notify/taken.service")" = "not a socket" ] ||
    fail "the pre-bind cleanup rewrote a plain file"
grep -q "refusing to replace it" "$wrk/mgr.log" ||
    fail "the collision was not reported: $(tail -5 "$wrk/mgr.log")"

echo "notify-replacement: ok"
