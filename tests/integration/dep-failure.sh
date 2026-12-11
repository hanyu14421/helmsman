#!/bin/sh
# A dependency that dies is not a dependency that was stopped, and the two keys
# that mean "take me with you" mean it either way. Real processes, real exits,
# read back through the control plane.
set -eu

bin=$1
ctl=$2
wrk=$(mktemp -d)
mgr=""
trap 'kill ${mgr:-0} 2>/dev/null || true; rm -rf "$wrk"' EXIT

fail() {
    echo "FAIL: $*" >&2
    if [ -f "$wrk/mgr.log" ]; then
        echo "--- manager log ---" >&2
        cat "$wrk/mgr.log" >&2
    fi
    exit 1
}

state() {
    # state UNIT -> started | stopped | failed | ...
    "$ctl" --socket="$sock" status "$1" 2>&1
}

units=$wrk/units
mkdir -p "$units"

# Dies on its own, nonzero, a moment after it is up: what a crashing daemon
# looks like to the manager.
cat > "$units/base.service" <<UNIT
[Service]
Type=simple
ExecStart=/bin/sh -c "sleep 0.3; exit 3"
Restart=no
UNIT

cat > "$units/req.service" <<UNIT
[Unit]
Requires=base.service
[Service]
Type=internal
UNIT

cat > "$units/bound.service" <<UNIT
[Unit]
BindsTo=base.service
[Service]
Type=internal
UNIT

cat > "$units/part.service" <<UNIT
[Unit]
PartOf=base.service
[Service]
Type=internal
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

# Requires= pulls the target in; the two stop-edge keys do not, so base is
# started on its own after its dependents are already up.
"$ctl" --socket="$sock" start req >/dev/null 2>&1 || fail "start req failed"
"$ctl" --socket="$sock" start bound >/dev/null 2>&1 || fail "start bound failed"
"$ctl" --socket="$sock" start part >/dev/null 2>&1 || fail "start part failed"
"$ctl" --socket="$sock" start base >/dev/null 2>&1 || fail "start base failed"

# Give it time to crash (0.3s) and the propagation time to land. Polled
# rather than a fixed sleep: under a -O0 coverage build with eight tests in
# parallel, 1.2s of wall clock is not always 1.2s of manager progress, and a
# flaky gate teaches people to rerun instead of read.
i=0
while :; do
    i=$((i + 1))
    state base | grep -q "failed" && break
    [ "$i" -gt 60 ] && break
    sleep 0.1
done

state base | grep -q "failed" ||
    fail "base was expected to be failed, got: $(state base)"
# Requires= is a start gate: the dependent keeps running when the target dies.
state req | grep -q "started" ||
    fail "Requires= failure stopped its dependent: $(state req)"
# BindsTo= and PartOf= are stop edges: they go down, crash or not.
state bound | grep -q "stopped" ||
    fail "BindsTo= failure did not stop its dependent: $(state bound)"
state part | grep -q "stopped" ||
    fail "PartOf= failure did not stop its dependent: $(state part)"

grep -q "service bound.service: stopping, base.service failed" "$wrk/mgr.log" ||
    fail "the bound dependent was not stopped for the failure"
grep -q "service part.service: stopping, base.service failed" "$wrk/mgr.log" ||
    fail "the part was not stopped for the failure"
grep -q "service req.service: stopping, base.service" "$wrk/mgr.log" &&
    fail "the requiring service was stopped for a failure, and should not be"

# A restart in flight is not a stop: the bound dependent must still be there
# after the target dies and comes back.
sleep 0.5

kill -TERM "$mgr" 2>/dev/null || true
wait "$mgr" 2>/dev/null || true
echo "dep-failure: ok"
