#!/bin/sh
# The control socket, end to end: handshake, list, status, stop/start,
# restart, a bad command, and shutdown taking the manager down.
set -eu

bin=$1
ctl=$2
wrk=$(mktemp -d)
trap 'kill "$mgr" 2>/dev/null || true; rm -rf "$wrk"' EXIT

fail() {
    echo "FAIL: $*" >&2
    exit 1
}

sock=$wrk/control
cat > "$wrk/base.service" <<UNIT
[Service]
Type=internal
UNIT
cat > "$wrk/second.service" <<UNIT
[Unit]
Requires=base
[Service]
Type=internal
UNIT

"$bin" --allow-non-pid1 --control="$sock" \
    --unit="$wrk/base.service" --unit="$wrk/second.service" >"$wrk/mgr.log" 2>&1 &
mgr=$!

i=0
while [ ! -S "$sock" ]; do
    i=$((i + 1))
    [ "$i" -lt 100 ] || fail "the control socket never appeared"
    sleep 0.05
done

# --- list and status --------------------------------------------------------
out=$("$ctl" --socket="$sock" list) || fail "list failed"
case $out in
*base.service=started*) ;;
*) fail "list did not report the base service: $out" ;;
esac
case $out in
*second.service=started*) ;;
*) fail "list did not report the dependent: $out" ;;
esac

out=$("$ctl" --socket="$sock" status base) || fail "status failed"
case $out in
*"base.service started"*) ;;
*) fail "status did not report started: $out" ;;
esac
case $out in
*"pid=-1"*) ;;
*) fail "an internal service should have no pid: $out" ;;
esac

out=$("$ctl" --socket="$sock" version) || fail "version failed"
case $out in
*"protocol 1"*) ;;
*) fail "version did not name the protocol: $out" ;;
esac

# --- stop takes the dependent, start brings it back -------------------------
"$ctl" --socket="$sock" stop base >/dev/null || fail "stop failed"
out=$("$ctl" --socket="$sock" status second)
case $out in
*"second.service stopped"*) ;;
*) fail "stopping the base did not stop the dependent: $out" ;;
esac

"$ctl" --socket="$sock" start second >/dev/null || fail "start failed"
out=$("$ctl" --socket="$sock" status base)
case $out in
*"base.service started"*) ;;
*) fail "starting the dependent did not start the requirement: $out" ;;
esac

# --- errors are errors ------------------------------------------------------
if "$ctl" --socket="$sock" status ghost >/dev/null 2>&1; then
    fail "status of a missing unit reported success"
fi
if "$ctl" --socket="$sock" frobnicate >/dev/null 2>&1; then
    fail "an unknown command reported success"
fi

# --- shutdown ---------------------------------------------------------------
"$ctl" --socket="$sock" shutdown >/dev/null || fail "shutdown failed"
i=0
while kill -0 "$mgr" 2>/dev/null; do
    i=$((i + 1))
    [ "$i" -lt 100 ] || fail "the manager did not exit after shutdown"
    sleep 0.05
done
wait "$mgr" || true
grep -q "control socket listening" "$wrk/mgr.log" || fail "the socket was never logged"

echo "control: all cases passed"
