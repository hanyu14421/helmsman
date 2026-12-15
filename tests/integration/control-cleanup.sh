#!/bin/sh
# Taking the control plane down removes its socket, not whatever is there now.
#
# The bind path already checks what it is replacing -- a plain file or another
# owner's socket is a collision, not something to unlink. The close path did
# not: it removed the name, which is a different statement from "remove the
# object I made". Between bind and close the name belongs to whoever holds it.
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
    [ -f "$wrk/mgr.log" ] && tail -20 "$wrk/mgr.log" >&2
    exit 1
}

mkdir -p "$wrk/units"
cat >"$wrk/units/idle.service" <<UNIT
[Service]
Type=internal
UNIT

sock=$wrk/control
"$bin" --allow-non-pid1 --unit-dir="$wrk/units" --control="$sock" \
    >"$wrk/mgr.log" 2>&1 &
mgr=$!

i=0
while [ ! -S "$sock" ]; do
    i=$((i + 1))
    [ "$i" -gt 100 ] && fail "the control socket never appeared"
    sleep 0.05
done
"$ctl" --socket="$sock" version >/dev/null 2>&1 ||
    fail "the control socket does not answer"

# The name is taken over while the manager runs: the socket itself is moved
# aside (so this is not a rename of the manager's own object) and a plain file
# is put in its place.
mv "$sock" "$wrk/socket-away"
echo "replacement" >"$sock"

kill -TERM "$mgr" 2>/dev/null || true
i=0
while kill -0 "$mgr" 2>/dev/null; do
    i=$((i + 1))
    [ "$i" -gt 200 ] && fail "the manager did not exit on SIGTERM"
    sleep 0.05
done
mgr=""

[ -f "$sock" ] || fail "closing the control plane deleted the file that replaced it"
[ "$(cat "$sock")" = "replacement" ] || fail "the replacement was overwritten"

echo "control-cleanup: ok"
