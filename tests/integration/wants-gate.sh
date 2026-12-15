#!/bin/sh
# Wants= is attempted through the gate, not around it.
#
# A wanted unit whose own Requires= cannot be met used to be started anyway:
# the gate called hs_supervisor_start(), which skips the gate, so the unit came
# up in a state that says "running" about a service with no ground under it --
# and every Requires=/PartOf= conclusion after that was built on the false
# state.
#
# And the reason it was written that way: a gate that starts its targets
# through the gate can be re-entered. The load-time cycle check covers the hard
# edges and milestones, not Wants=, so a ring of Wants= would recurse without
# end. That is what the second half of this test is for: the ring must settle
# with both units up and the manager still answering.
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

# The wanted unit asks for something that is not there: it must not come up.
cat >"$units/a.service" <<UNIT
[Unit]
Description=a wants a broken b
Wants=b.service

[Service]
Type=simple
AutoStart=no
ExecStart=/bin/sh -c 'while :; do :; done'
UNIT

cat >"$units/b.service" <<UNIT
[Unit]
Requires=missing.service

[Service]
Type=simple
AutoStart=no
ExecStart=/bin/sh -c 'while :; do :; done'
UNIT

# Two units that want each other: a gate that re-enters itself here has no
# bottom, and the manager either spins or dies.
cat >"$units/r1.service" <<UNIT
[Unit]
Wants=r2.service

[Service]
Type=simple
AutoStart=no
ExecStart=/bin/sh -c 'while :; do :; done'
UNIT

cat >"$units/r2.service" <<UNIT
[Unit]
Wants=r1.service

[Service]
Type=simple
AutoStart=no
ExecStart=/bin/sh -c 'while :; do :; done'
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

wait_state() {
    want=$1
    i=0
    while :; do
        "$ctl" --socket="$ctl_sock" list >"$wrk/list" 2>&1 ||
            fail "list failed"
        grep -q "$want" "$wrk/list" && return 0
        i=$((i + 1))
        [ "$i" -gt 100 ] && fail "$want never appeared: $(cat "$wrk/list")"
        sleep 0.05
    done
}

"$ctl" --socket="$ctl_sock" start a.service >/dev/null 2>&1 ||
    fail "starting a.service failed"
wait_state "a.service=started"

sleep 0.2
"$ctl" --socket="$ctl_sock" list >"$wrk/list" 2>&1 || fail "list failed"
grep -q "b.service=failed" "$wrk/list" ||
    fail "a want with an unsatisfiable Requires= was started anyway: $(cat "$wrk/list")"
grep -q "b.service=started" "$wrk/list" &&
    fail "a service with a missing requirement is running"

# The ring: both come up, and the manager is still there to say so.
"$ctl" --socket="$ctl_sock" start r1.service >/dev/null 2>&1 ||
    fail "starting the Wants= ring failed"
wait_state "r1.service=started"
wait_state "r2.service=started"
"$ctl" --socket="$ctl_sock" status >"$wrk/status" 2>&1 ||
    fail "the manager stopped answering after a Wants= ring"

echo "wants-gate: ok"
