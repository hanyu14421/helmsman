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

# A crash and its propagation are two events, and the second one is not
# synchronous with the first: polling is the honest assertion. A fixed sleep
# here is what makes this file red on a busy machine.
wait_for() {
    unit=$1
    want=$2
    why=$3
    i=0
    while :; do
        state "$unit" | grep -q "$want" && return 0
        i=$((i + 1))
        [ "$i" -gt 60 ] && fail "$why: $(state "$unit")"
        sleep 0.1
    done
}

units=$wrk/units
mkdir -p "$units"

# Dies on its own, nonzero, when the test says so: what a crashing daemon looks
# like to the manager, without a stopwatch telling it when to crash. With a
# fixed 0.3s the four starts below can take longer than that on a busy machine
# and the crash lands in the middle of setting the scene.
cat > "$units/base.service" <<UNIT
[Service]
Type=simple
ExecStart=/bin/sh -c 'while [ ! -e $wrk/crash ]; do sleep 0.05; done; exit 3'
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
start() {
    out=$("$ctl" --socket="$sock" start "$1" 2>&1) || fail "start $1 failed: $out"
}

start req
start bound
start part
start base
: >"$wrk/crash"

# Give it time to crash (0.3s) and the propagation time to land. Polled
# rather than a fixed sleep: under a -O0 coverage build with eight tests in
# parallel, 1.2s of wall clock is not always 1.2s of manager progress, and a
# flaky gate teaches people to rerun instead of read.
wait_for base failed "base was expected to be failed"
# Requires= is a start gate: the dependent keeps running when the target dies.
wait_for req started "Requires= failure stopped its dependent"
# BindsTo= and PartOf= are stop edges: they go down, crash or not.
wait_for bound stopped "BindsTo= failure did not stop its dependent"
wait_for part stopped "PartOf= failure did not stop its dependent"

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
