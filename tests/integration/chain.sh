#!/bin/sh
# Chain-to=: dinit's chain, the one edge a unit leaves behind it.
#
# OnSuccess= and OnFailure= answer "who is next" twice, once per verdict.
# Chain-to= answers it once: whatever ended the unit, the next one starts. That
# makes it the wrong key for a rescue unit and the right one for a sequence --
# `login` ends, the machine goes down; a one-shot migration ends, the service
# it fed starts.
#
# Every cell below is a rule a wrong manager gets wrong:
#
#   1. a clean end hands over
#   2. a failure hands over too -- one key, both verdicts
#   3. a stop someone asked for hands over to nobody: `stop` then Chain-to=
#      would make the next unit part of every orderly shutdown
#   4. a chain that names a unit already up is a no-op, not a second start
#   5. a chain that comes back to where it started is refused at load, and the
#      refusal is visible: the ring does not spin
#   6. a chain that names itself is refused the same way
#   7. a tail into a ring -- a -> b -> c -> b -- is refused too: the ring is not
#      reachable from its own head, only from outside it
#
# Usage: tests/integration/chain.sh <helmsman> <helmsmanctl>
set -u

bin=${1:?the manager binary}
ctl=${2:?the client binary}

wrk=$(mktemp -d)
units=$wrk/units
mgr=""

fail() {
    echo "FAIL: $*" >&2
    echo "--- manager log ---" >&2
    sed -n '1,200p' "$wrk/mgr.log" >&2 2>/dev/null
    exit 1
}

cleanup() {
    if [ -n "$mgr" ]; then
        kill -TERM "$mgr" 2>/dev/null
        wait "$mgr" 2>/dev/null
    fi
    rm -rf "$wrk"
}
trap cleanup EXIT

mkdir -p "$units" || fail "cannot create $units"

# 1 and 2. One key, two verdicts. `ok` exits 0, `bad` exits 7; each names a
# different successor, so a manager that only knows one verdict leaves exactly
# one of them down.
cat >"$units/ok.service" <<UNIT
[Unit]
Chain-to=after-ok.service

[Service]
Type=oneshot
AutoStart=false
ExecStart=/bin/sh -c 'exit 0'
UNIT
cat >"$units/after-ok.service" <<UNIT
[Service]
Type=simple
AutoStart=false
ExecStart=/bin/sh -c 'sleep 300'
UNIT
cat >"$units/bad.service" <<UNIT
[Unit]
Chain-to=after-bad.service

[Service]
Type=oneshot
AutoStart=false
ExecStart=/bin/sh -c 'exit 7'
UNIT
cat >"$units/after-bad.service" <<UNIT
[Service]
Type=simple
AutoStart=false
ExecStart=/bin/sh -c 'sleep 300'
UNIT

# 3. Ended by request: names a unit nobody else names, and started first, so a
# chain that fired would be the only reason it ever came up.
cat >"$units/keep.service" <<UNIT
[Unit]
Chain-to=never.service

[Service]
Type=simple
AutoStart=false
ExecStart=/bin/sh -c 'sleep 300'
UNIT
cat >"$units/never.service" <<UNIT
[Service]
Type=simple
AutoStart=false
ExecStart=/bin/sh -c 'sleep 300'
UNIT

# 4. The successor is already up: the chain is a no-op, and the count of
# "starting" lines for it stays one.
cat >"$units/already.service" <<UNIT
[Service]
Type=simple
AutoStart=false
ExecStart=/bin/sh -c 'sleep 300'
UNIT
cat >"$units/hand.service" <<UNIT
[Unit]
Chain-to=already.service

[Service]
Type=oneshot
AutoStart=false
ExecStart=/bin/sh -c 'exit 0'
UNIT

# 5. A ring, written as a ring: x hands to y, y hands back to x. The loader
# refuses it, and the proof is that it does not spin -- each side runs once, and
# the run count is a file, not a log line: how many times a command ran is the
# fact; how many lines a log has is a spelling.
cat >"$units/x.service" <<UNIT
[Unit]
Chain-to=y.service

[Service]
Type=oneshot
AutoStart=false
ExecStart=/bin/sh -c 'echo x >>$wrk/x-runs; exit 0'
UNIT
cat >"$units/y.service" <<UNIT
[Unit]
Chain-to=x.service

[Service]
Type=oneshot
AutoStart=false
ExecStart=/bin/sh -c 'echo y >>$wrk/y-runs; exit 0'
UNIT

# 6. A chain to itself.
cat >"$units/self.service" <<UNIT
[Unit]
Chain-to=self.service

[Service]
Type=oneshot
AutoStart=false
ExecStart=/bin/sh -c 'exit 0'
UNIT

# 7. A tail into a ring: `tain` hands to `ring1`, which hands to `ring2`, which
# hands back to `ring1`. Nothing here ever returns to `tain`, so a check that
# only asks "does the walk come back to me" sees a clean chain; the ring is real
# all the same. The head's own edge must survive -- a manager that cuts every
# chain in sight passes the spin tests and breaks the working ones.
cat >"$units/tain.service" <<UNIT
[Unit]
Chain-to=ring1.service

[Service]
Type=oneshot
AutoStart=false
ExecStart=/bin/sh -c 'echo t >>$wrk/tain-runs; exit 0'
UNIT
cat >"$units/ring1.service" <<UNIT
[Unit]
Chain-to=ring2.service

[Service]
Type=oneshot
AutoStart=false
ExecStart=/bin/sh -c 'echo 1 >>$wrk/ring1-runs; exit 0'
UNIT
cat >"$units/ring2.service" <<UNIT
[Unit]
Chain-to=ring1.service

[Service]
Type=oneshot
AutoStart=false
ExecStart=/bin/sh -c 'echo 2 >>$wrk/ring2-runs; exit 0'
UNIT

sock=$wrk/control
"$bin" --allow-non-pid1 --unit-dir="$units" --control="$sock" \
    >"$wrk/mgr.log" 2>&1 &
mgr=$!
log=$wrk/mgr.log

i=0
while [ ! -S "$sock" ]; do
    i=$((i + 1))
    [ "$i" -gt 100 ] && fail "the control socket never appeared"
    sleep 0.05
done

state_of() {
    "$ctl" --socket="$sock" status "${1%%=*}" >"$wrk/one" 2>&1 || true
    grep -q "^${1%%=*} ${1#*=} " "$wrk/one"
}

wait_state() {
    i=0
    while ! state_of "$1"; do
        i=$((i + 1))
        [ "$i" -gt 300 ] && fail "$1 never appeared: $(cat "$wrk/one" 2>/dev/null)"
        sleep 0.05
    done
}

start() {
    "$ctl" --socket="$sock" start "$1" >/dev/null 2>&1 ||
        fail "could not start $1"
}

stop() {
    "$ctl" --socket="$sock" stop "$1" >/dev/null 2>&1 ||
        fail "could not stop $1"
}

# 5 and 6 first: the loader says so before anything runs, and a manager that
# missed it would spin these two forever.
grep -q "chain cycle: " "$log" ||
    fail "a chain that comes back to its start was not refused"
grep -q "service self.service: Chain-to= names itself" "$log" ||
    fail "a chain to itself was not refused"
grep -q "chain cycle: ring2.service: Chain-to= ring1.service closes it" "$log" ||
    fail "a tail into a ring was not refused"

# 1. A clean end hands over.
start ok.service
wait_state "ok.service=stopped"
wait_state "after-ok.service=started"
grep -q "service ok.service: Chain-to= after-ok.service" "$log" ||
    fail "a clean end did not hand over"

# 2. A failure hands over as well -- the same key, the other verdict.
start bad.service
wait_state "bad.service=failed"
wait_state "after-bad.service=started"
grep -q "service bad.service: Chain-to= after-bad.service" "$log" ||
    fail "a failure did not hand over: Chain-to= is not a verdict"

# 3. A stop that was asked for hands over to nobody.
start keep.service
wait_state "keep.service=started"
stop keep.service
wait_state "keep.service=stopped"
sleep 0.2
state_of "never.service=stopped" ||
    fail "a requested stop handed over: $(cat "$wrk/one")"
grep -q "service keep.service: Chain-to=" "$log" &&
    fail "a requested stop handed over"

# 4. A successor that is already up is a no-op, not a second start. The fact is
# the absent hand-over line plus a successor that never left `started`: a
# manager that restarted it would have logged the chain and moved the unit.
start already.service
wait_state "already.service=started"
start hand.service
wait_state "hand.service=stopped"
sleep 0.2
grep -q "service hand.service: Chain-to=" "$log" &&
    fail "a chain handed over to a unit that was already up"
state_of "already.service=started" ||
    fail "a chain moved a unit that was already up: $(cat "$wrk/one")"

# 5. The ring does not spin, and the refusal cuts every edge in it rather than
# only printing. Both members are started by hand, one after the other, because
# a manager that cut only one edge would leave the other one live: which one it
# cut would decide whether this cell saw anything, and a test that passes on the
# lucky ordering is the same as no test.
start x.service
wait_state "x.service=stopped"
sleep 0.3
start y.service
wait_state "y.service=stopped"
sleep 0.3
x_runs=$(grep -c . "$wrk/x-runs" 2>/dev/null || echo 0)
y_runs=$(grep -c . "$wrk/y-runs" 2>/dev/null || echo 0)
[ "$x_runs" -eq 1 ] || fail "x ran $x_runs times: the ring spins"
[ "$y_runs" -eq 1 ] || fail "y ran $y_runs times: a cut ring still handed over"
grep -q "service x.service: Chain-to=" "$log" &&
    fail "a refused chain still fired: the edge was reported, not cut"
grep -q "service y.service: Chain-to=" "$log" &&
    fail "a refused chain still fired: the edge was reported, not cut"

# 7. The tail into the ring: `tain` may hand over to `ring1` -- that edge is not
# in the ring -- but the ring itself must be dead, so `ring2` never runs, and
# `ring1` runs once (started by `tain`) and not again.
start tain.service
wait_state "tain.service=stopped"
sleep 0.3
tain_runs=$(grep -c . "$wrk/tain-runs" 2>/dev/null || echo 0)
ring1_runs=$(grep -c . "$wrk/ring1-runs" 2>/dev/null || echo 0)
ring2_runs=$(grep -c . "$wrk/ring2-runs" 2>/dev/null || echo 0)
[ "$tain_runs" -eq 1 ] || fail "tain ran $tain_runs times"
[ "$ring1_runs" -eq 1 ] || fail "ring1 ran $ring1_runs times: the head edge was cut too"
[ "$ring2_runs" -eq 0 ] || fail "ring2 ran $ring2_runs times: a tail into a ring still spun"
grep -q "service tain.service: Chain-to= ring1.service" "$log" ||
    fail "the head's own edge was cut along with the ring"

# The manager is still answering, which is what a spinning ring would end.
"$ctl" --socket="$sock" status >/dev/null 2>&1 ||
    fail "the manager stopped answering"

kill -TERM "$mgr" 2>/dev/null || true
i=0
while kill -0 "$mgr" 2>/dev/null; do
    i=$((i + 1))
    [ "$i" -gt 200 ] && fail "the manager did not exit"
    sleep 0.05
done
mgr=""

echo "chain: ok"
