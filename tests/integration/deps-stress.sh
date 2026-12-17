#!/bin/sh
# hs_deps_notify(), under load: the one function that now carries both "waiting
# for a dependency" and "waiting for the order".
#
# It re-scans the waiting units until a pass makes no progress, and every pass
# is a chance to start something twice, to forget to wake something, or to mark
# a failure that a later pass would have avoided. The cells below are the shapes
# that make those mistakes visible, each asserted from the inside -- every unit
# writes its own name once, so "started twice" is a line count rather than a
# sample that happened to miss:
#
#   1. ordering and dependencies interleave: D runs, C requires D and runs
#      after it, B is ordered after C, A requires B and after it. Four layers,
#      both edges, one pass per layer.
#   2. a requirement that fails takes its waiters with it, transitively: z
#      fails, y requires+after z, x requires+after y, and all three end failed
#      instead of two of them sitting "waiting" forever.
#   3. twelve units parked on the same requirement start once each when it
#      lands: no duplicate start, no missed wakeup.
#   4. Requires= without After= is not a reason to refuse a start once the
#      requirement has failed -- it is a requirement, not an order. Pinned here
#      so that changing it is a decision with a test in the way.
#
# Usage: tests/integration/deps-stress.sh <helmsman> <helmsmanctl>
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
marks=$wrk/marks

# One unit: an [Unit] body, and a shell line that records the start and stays
# up. `sleep 300` rather than a loop, so the process says nothing and the
# manager has nothing to read from it.
unit() {
    cat >"$units/$1.service" <<UNIT
[Unit]
${2:-}

[Service]
Type=simple
AutoStart=true
ExecStart=/bin/sh -c 'echo $1 >> $marks; sleep 300'
TimeoutStopSec=1
UNIT
}

start_manager() {
    : >"$marks"
    sock=$wrk/control
    "$bin" --allow-non-pid1 --unit-dir="$units" --control="$sock" \
        >"$wrk/mgr.log" 2>&1 &
    mgr=$!
    log=$wrk/mgr.log
    waited=0
    while [ ! -S "$sock" ]; do
        waited=$((waited + 1))
        [ "$waited" -gt 100 ] && fail "the control socket never appeared"
        sleep 0.05
    done
}

stop_manager() {
    [ -n "$mgr" ] || return 0
    kill -TERM "$mgr" 2>/dev/null
    wait "$mgr" 2>/dev/null
    mgr=""
}

state_of() {
    "$ctl" --socket="$sock" status "$1" >"$wrk/one" 2>&1 || true
    awk -v n="$1" '$1 == n { print $2; exit }' "$wrk/one"
}

# Waits for a state, and says which one was seen instead when it never gets
# there: "waiting for a dependency" and "failed" are both answers.
settle() {
    want=$2
    tries=0
    while :; do
        now=$(state_of "$1")
        [ "$now" = "$want" ] && return 0
        tries=$((tries + 1))
        [ "$tries" -gt 200 ] &&
            fail "$1 never reached $want (saw '${now:-nothing}')"
        sleep 0.05
    done
}

# How many times a unit's shell began running, from the file the units
# themselves write. This is the only honest source for "started twice": a
# sample of the manager's view can miss a second start that happened between
# two reads.
count() {
    awk -v n="$1" '$0 == n { c++ } END { print c + 0 }' "$marks"
}

# Where the *manager* put a unit's start, in its own log. Ordering is a promise
# about this line and nothing else: `After=` says the manager will not start
# this unit until the other one is started, so the order of the two `started`
# lines is the claim being tested. It is *not* a promise about which payload ran
# first -- between the manager's fork and the child's first write there is an
# exec and a shell to schedule, so on a fast machine two layers can swap places
# in `marks` while the manager did exactly what it promised. That is not a bug
# in the manager, and a test that reads it as one fails on somebody else's CPU
# (it did, on the 24.04 cell: marks said d, c, a, b while the log said d, c, b, a).
started_at() {
    awk -v n="service $1.service: started" 'index($0, n) { print NR; exit }' "$log"
}

# ---- 1. four layers, both kinds of edge -------------------------------------
unit layer_d ""
unit layer_c "Requires=layer_d.service
After=layer_d.service"
unit layer_b "After=layer_c.service"
unit layer_a "Requires=layer_b.service
After=layer_b.service"
start_manager
settle layer_a.service started
settle layer_d.service started
for u in layer_a layer_b layer_c layer_d; do
    [ "$(count "$u")" = 1 ] || fail "$u started $(count "$u") times: $(cat "$marks")"
done
pos_d=$(started_at layer_d)
pos_c=$(started_at layer_c)
pos_b=$(started_at layer_b)
pos_a=$(started_at layer_a)
[ -n "$pos_d" ] && [ -n "$pos_c" ] && [ -n "$pos_b" ] && [ -n "$pos_a" ] ||
    fail "a layer was never started: $(cat "$marks")"
grep -q "which is not defined" "$log" &&
    fail "a name that is loaded was reported as undefined: $(grep "is not defined" "$log" | head -3)"
[ "$pos_d" -lt "$pos_c" ] ||
    fail "the requirement was started after the unit that requires it (d $pos_d, c $pos_c): $(cat "$marks")"
[ "$pos_c" -lt "$pos_b" ] ||
    fail "After= did not hold: c at $pos_c, b at $pos_b: $(cat "$marks")"
[ "$pos_b" -lt "$pos_a" ] ||
    fail "the second edge did not hold (b $pos_b, a $pos_a): $(cat "$marks")"
stop_manager

# ---- 2. failure travels up the requirement chain ----------------------------
# The failure has to happen *before* the unit reports started, or it is a
# service that ran and then died -- a different question, and one Requires=
# does not answer (cell 4 pins that side). ExecStartPre= failing is a start
# that never happened.
rm -f "$units"/*.service
cat >"$units/z.service" <<UNIT
[Service]
Type=exec
AutoStart=true
ExecStartPre=/bin/false
ExecStart=/bin/sh -c 'sleep 300'
UNIT
unit y "Requires=z.service
After=z.service"
unit x "Requires=y.service
After=y.service"
start_manager
settle z.service failed
settle y.service failed
settle x.service failed
for u in x y; do
    [ "$(count "$u")" = 0 ] ||
        fail "$u ran even though its requirement failed: $(cat "$marks")"
done
stop_manager

# ---- 3. twelve waiters on one requirement ----------------------------------
rm -f "$units"/*.service
unit slow ""
i=0
while [ "$i" -lt 12 ]; do
    unit "w$i" "Requires=slow.service
After=slow.service"
    i=$((i + 1))
done
start_manager
i=0
while [ "$i" -lt 12 ]; do
    settle "w$i.service" started
    i=$((i + 1))
done
settle slow.service started
[ "$(count slow)" = 1 ] ||
    fail "the requirement ran $(count slow) times: $(cat "$marks")"
i=0
while [ "$i" -lt 12 ]; do
    [ "$(count "w$i")" = 1 ] ||
        fail "w$i started $(count "w$i") times: $(cat "$marks")"
    i=$((i + 1))
done
# Same reading as cell 1: the manager's own start line, not the payload's.
pos_slow=$(started_at slow)
i=0
while [ "$i" -lt 12 ]; do
    pos_w=$(started_at "w$i")
    [ -n "$pos_slow" ] && [ -n "$pos_w" ] ||
        fail "a waiter or the requirement was never started: $(cat "$marks")"
    [ "$pos_slow" -lt "$pos_w" ] ||
        fail "w$i was started before the requirement it waits for: $(cat "$marks")"
    i=$((i + 1))
done
stop_manager

# ---- 4. Requires= alone does not refuse a start after a failure ------------
rm -f "$units"/*.service
cat >"$units/z.service" <<UNIT
[Service]
Type=simple
AutoStart=true
ExecStart=/bin/sh -c 'exit 7'
UNIT
unit y "Requires=z.service"
start_manager
settle z.service failed
settle y.service started
[ "$(count y)" = 1 ] ||
    fail "y did not start once: $(cat "$marks")"
stop_manager

echo "deps-stress: ok"
