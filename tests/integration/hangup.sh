#!/bin/sh
# A client that hangs up in the middle of a reply. The manager writes into a
# socket whose peer is gone, which raises SIGPIPE -- the one thing an init must
# never die of. Repeat it, then ask a fresh client: the manager has to still be
# there, and the log has to show it kept its promises (a warning, not a crash
# and not a silent wedge).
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

cat > "$units/idle.service" <<UNIT
[Service]
Type=internal
AutoStart=false
UNIT

cat > "$units/noisy.service" <<UNIT
[Service]
Type=oneshot
AutoStart=false
StandardOutput=pipe
ExecStart=/bin/sh -c "dd if=/dev/urandom bs=1024 count=32 2>/dev/null"
UNIT

sock=$wrk/control
"$bin" --allow-non-pid1 --unit-dir="$units" --control="$sock" \
    >"$wrk/mgr.log" 2>&1 &
mgr=$!

i=0
while [ ! -S "$sock" ]; do
    i=$((i + 1))
    [ "$i" -gt 100 ] && fail "the control socket never appeared"
    sleep 0.05
done

"$ctl" --socket="$sock" start noisy >/dev/null 2>&1 || fail "start noisy failed"
i=0
while [ "$i" -lt 40 ]; do
    i=$((i + 1))
    sleep 0.05
done

"$(dirname "$0")/hangup.py" "$sock" 5 >"$wrk/hangup.log" 2>&1 ||
    fail "the manager did not survive the hangups: $(cat "$wrk/hangup.log")"

kill -0 "$mgr" 2>/dev/null || fail "the manager died on a client hangup"

# The connection is dropped by name, once per hangup: silence would mean we
# never noticed the peer was gone and are still holding its bytes.
# Which of the two drop paths catches a hangup depends on whether the RST lands
# between two send() calls or while the manager is back in the loop; both are
# correct, and the point is that neither is a way to die.
grep -qE "control: (send to a client failed|dropping a client that does not read its replies)" \
    "$wrk/mgr.log" ||
    fail "the hangups were not reported: $(grep -c 'control:' "$wrk/mgr.log" || true) control lines"

echo "hangup: ok"
